// CPU-directed reuseport and per-worker placement observations.
#include "napi.h"
#include "../base/geometry.h"
#include "../core/hw_facts.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tomokv_hw { const Facts& facts() __attribute__((weak)); }

namespace tomo {
namespace {
struct alignas(64) IoStats {
    std::atomic<int> cpu{-1};
    std::atomic<uint64_t> same_cpu{0}, same_l3{0}, other{0};
    std::atomic<uint64_t> incoming_cpu_errors{0}, incoming_napi_errors{0}, with_napi{0};
    std::atomic<int> last_cpu{-1};
    std::atomic<uint32_t> last_napi{0};
};
std::array<IoStats, kMaxThreads> io_stats;

// Include incoming NIC CPUs outside taskset. The hardware facts keep the original shared
// lists, in addition to the intersection used to place each worker.
const std::vector<int>& full_l3() {
    static const auto result = [] {
        std::vector<int> domains;
        if (!hw::facts) return domains;
        const auto& facts = hw::facts();
        if (!facts.usable.empty()) domains.resize(size_t(facts.usable.back()) + 1, -1);
        if (facts.locality_known()) {
            for (const auto& cpu : facts.cpus) {
                const auto& peers = cpu.l3()->shared;
                if (domains.size() <= size_t(peers.back())) domains.resize(size_t(peers.back()) + 1, -1);
                for (int peer : peers) domains[peer] = peers.front();
            }
        }
        return domains;
    }();
    return result;
}

struct Member { int fd, cpu; };
struct Group {
    uint32_t address;
    uint16_t port;
    std::vector<Member> members;
};
// Empty vectors allocate nothing when placement is off. This mutex protects
// lifecycle only; INFO takes it, accepts and normal IO never do.
std::mutex groups_mutex;
std::vector<Group> groups;
uint64_t selector_updates = 0, selector_failures = 0;
int selector_errno = 0;

bool attach(int fd, std::span<sock_filter> instructions) {
    sock_fprog program{static_cast<unsigned short>(instructions.size()), instructions.data()};
    if (::setsockopt(fd, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &program, sizeof(program)) == 0) {
        ++selector_updates;
        selector_errno = 0;
        return true;
    }
    selector_errno = errno;
    ++selector_failures;
    std::fprintf(stderr, "net-incoming-cpu: selector attach failed: %s (%d)\n",
                 std::strerror(errno), errno);
    return false;
}

void rebuild(Group& group) {
    if (group.members.empty()) return;
    try {
        std::vector<int> cpus;
        for (const auto& member : group.members) cpus.push_back(member.cpu);
        auto instructions = napi_selector(napi_cpu_map(cpus, full_l3()));
        attach(group.members.front().fd, instructions);
    } catch (const std::bad_alloc&) {
        selector_errno = ENOMEM;
        ++selector_failures;
        std::fprintf(stderr, "net-incoming-cpu: selector allocation failed\n");
    }
}

// Stop using positive indices before a close can move the last group member
// into its slot. Hash fallback during this cold window preserves admission.
void hash_only(Group& group) {
    sock_filter fallback[] = {BPF_STMT(BPF_RET | BPF_K, UINT32_MAX)};
    if (!attach(group.members.front().fd, fallback)) {
        // Continuing with stale positive indices would silently misroute. No
        // owner/descriptor changes have happened yet; fail closed on this rare
        // unrecoverable lifecycle error rather than violate the group contract.
        std::abort();
    }
}
}  // namespace

std::vector<int> napi_cpu_map(std::span<const int> listeners, std::span<const int> l3) {
    std::vector<int> result(l3.size(), -1);
    for (size_t cpu = 0; cpu < l3.size(); ++cpu) {
        for (size_t i = 0; i < listeners.size(); ++i) {
            if (listeners[i] == static_cast<int>(cpu)) { result[cpu] = i; break; }
            if (result[cpu] < 0 && l3[cpu] >= 0 && listeners[i] >= 0 &&
                static_cast<size_t>(listeners[i]) < l3.size() && l3[listeners[i]] == l3[cpu])
                result[cpu] = i;
        }
    }
    return result;
}

std::vector<sock_filter> napi_selector(std::span<const int> mapping) {
    std::vector<sock_filter> code;
    code.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                           static_cast<uint32_t>(SKF_AD_OFF + SKF_AD_CPU)));
    for (size_t cpu = 0; cpu < mapping.size(); ++cpu) {
        if (mapping[cpu] < 0) continue;
        code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(cpu), 0, 1));
        code.push_back(BPF_STMT(BPF_RET | BPF_K, static_cast<uint32_t>(mapping[cpu])));
    }
    code.push_back(BPF_STMT(BPF_RET | BPF_K, UINT32_MAX));
    return code;
}

int napi_listen(int fd, int backlog, int cpu) {
    std::lock_guard lock(groups_mutex);
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) return -1;
    auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& g) {
        return g.address == address.sin_addr.s_addr && g.port == address.sin_port;
    });
    // Reserve all bookkeeping before listen exposes a SYN/accept queue. Once
    // listen succeeds it is retained even if attaching the selector fails.
    try {
        if (group == groups.end()) {
            groups.push_back({address.sin_addr.s_addr, address.sin_port, {}});
            group = groups.end() - 1;
        }
        group->members.reserve(group->members.size() + 1);
    } catch (const std::bad_alloc&) { errno = ENOMEM; return -1; }
    if (::listen(fd, backlog) != 0) return -1;
    group->members.push_back({fd, cpu});
    rebuild(*group);
    return 0;
}

void napi_close_listener(int fd) {
    std::lock_guard lock(groups_mutex);
    for (auto group = groups.begin(); group != groups.end(); ++group) {
        auto& members = group->members;
        auto member = std::find_if(members.begin(), members.end(),
                                   [fd](const auto& m) { return m.fd == fd; });
        if (member == members.end()) continue;
        hash_only(*group);
        ::close(fd);  // caller has already fenced accept requests and fixed-file references
        *member = members.back();
        members.pop_back();
        if (members.empty()) groups.erase(group);
        else rebuild(*group);
        return;
    }
    ::close(fd);  // failure before listen, or a non-placement listener
}

void napi_reassign_listeners(std::span<const NapiListenerOwner> owners) {
    std::lock_guard lock(groups_mutex);
    for (auto& group : groups) {
        for (auto& member : group.members)
            for (const auto& owner : owners)
                if (member.fd == owner.fd) member.cpu = owner.cpu;
        rebuild(group);
    }
}

void napi_init_io(unsigned tid, int cpu) {
    (void)full_l3();
    io_stats.at(tid).cpu.store(cpu);
}

NapiIncoming napi_incoming(int fd, bool tcp) {
    NapiIncoming incoming{-1, 0, 0, 0};
    if (!tcp) return incoming;
    socklen_t size = sizeof(incoming.cpu);
    if (::getsockopt(fd, SOL_SOCKET, SO_INCOMING_CPU, &incoming.cpu, &size) != 0)
        incoming.cpu_error = errno;
    size = sizeof(incoming.napi_id);
    if (::getsockopt(fd, SOL_SOCKET, SO_INCOMING_NAPI_ID, &incoming.napi_id, &size) != 0)
        incoming.napi_error = errno;
    return incoming;
}

NapiAccept::NapiAccept(int fd, unsigned tid, bool tcp, const NapiIncoming* retained)
    : tid_(tid), incoming_(retained ? *retained : napi_incoming(fd, tcp)), tcp_(tcp) {}

NapiLocality napi_locality(unsigned tid, int incoming) {
    if (incoming < 0) return NapiLocality::Other;
    const int cpu = io_stats.at(tid).cpu.load(std::memory_order_relaxed);
    if (cpu < 0) return NapiLocality::Other;
    if (incoming == cpu) return NapiLocality::Exact;
    const auto& l3 = full_l3();
    return size_t(incoming) < l3.size() && size_t(cpu) < l3.size() &&
           l3[incoming] >= 0 && l3[incoming] == l3[cpu]
        ? NapiLocality::SharedL3 : NapiLocality::Other;
}

NapiAccept::~NapiAccept() {
    if (!tcp_) return;
    auto& stats = io_stats.at(tid_);
    const auto& in = incoming_;
    switch (napi_locality(tid_, cpu())) {
    case NapiLocality::Exact: ++stats.same_cpu; break;
    case NapiLocality::SharedL3: ++stats.same_l3; break;
    case NapiLocality::Other: ++stats.other; break;
    }
    if (in.cpu_error) ++stats.incoming_cpu_errors;
    if (in.napi_error) ++stats.incoming_napi_errors;
    if (!in.napi_error && in.napi_id) ++stats.with_napi;
    stats.last_cpu.store(in.cpu, std::memory_order_relaxed);
    stats.last_napi.store(in.napi_id, std::memory_order_relaxed);
}

void napi_info(std::string& body, unsigned tid, bool active) {
    const auto& s = io_stats.at(tid);
    char line[768];
    std::snprintf(line, sizeof(line),
        "net_napi_thread_%u:cpu=%d,active=%u,placed_same_cpu=%llu,placed_same_l3=%llu,placed_other=%llu,"
        "incoming_cpu_errors=%llu,incoming_napi_errors=%llu,with_napi=%llu,"
        "last_incoming_cpu=%d,last_napi_id=%u\r\n", tid, s.cpu.load(), active,
        (unsigned long long)s.same_cpu.load(), (unsigned long long)s.same_l3.load(),
        (unsigned long long)s.other.load(), (unsigned long long)s.incoming_cpu_errors.load(),
        (unsigned long long)s.incoming_napi_errors.load(), (unsigned long long)s.with_napi.load(),
        s.last_cpu.load(), s.last_napi.load());
    body += line;
}

void napi_selector_info(std::string& body) {
    std::lock_guard lock(groups_mutex);
    char line[256];
    std::snprintf(line, sizeof(line),
        "net_incoming_cpu_selector_updates:%llu\r\nnet_incoming_cpu_selector_failures:%llu\r\n"
        "net_incoming_cpu_selector_errno:%d\r\n",
        (unsigned long long)selector_updates, (unsigned long long)selector_failures, selector_errno);
    body += line;
    uint64_t same_cpu = 0, same_l3 = 0, other = 0;
    for (const auto& stats : io_stats) {
        same_cpu += stats.same_cpu.load(std::memory_order_relaxed);
        same_l3 += stats.same_l3.load(std::memory_order_relaxed);
        other += stats.other.load(std::memory_order_relaxed);
    }
    std::snprintf(line, sizeof(line),
        "placed_same_cpu:%llu\r\nplaced_same_l3:%llu\r\nplaced_other:%llu\r\n",
        (unsigned long long)same_cpu, (unsigned long long)same_l3, (unsigned long long)other);
    body += line;
}
}  // namespace tomo
