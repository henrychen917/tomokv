// CPU-directed reuseport and NAPI busy polling, opt-in at boot. All policy and
// kernel ABI compatibility live here; hot request/response paths are untouched.
#include "napi.h"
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
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace tomo {
namespace {
// Use private ABI types: liburing 2.5 lacks these declarations; the zeroed
// padding/resv also selects Linux 7.0's backwards-compatible dynamic tracking.
struct UringNapi {
    uint32_t busy_poll_to;
    uint8_t prefer_busy_poll, pad[3];
    uint64_t resv;
};
struct EpollParams {
    uint32_t busy_poll_usecs;
    uint16_t busy_poll_budget;
    uint8_t prefer_busy_poll, pad;
};
static_assert(sizeof(UringNapi) == 16 && sizeof(EpollParams) == 8);
constexpr unsigned kRegisterNapi = 27;
constexpr unsigned long kEpollSetParams = _IOW(0x8a, 1, EpollParams);
constexpr unsigned long kEpollGetParams = _IOR(0x8a, 2, EpollParams);

struct alignas(64) IoStats {
    std::atomic<int> cpu{-1}, registration_errno{0};
    std::atomic<uint32_t> busy_poll_us{0}, prefer{0}, registered{0};
    std::atomic<uint64_t> same_cpu{0}, same_l3{0}, other{0};
    std::atomic<uint64_t> incoming_cpu_errors{0}, incoming_napi_errors{0}, with_napi{0};
    std::atomic<int> last_cpu{-1};
    std::atomic<uint32_t> last_napi{0};
};
std::array<IoStats, 128> io_stats;

bool read_sysfs(const char* path, char* buffer, size_t capacity) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t size;
    do { size = ::read(fd, buffer, capacity - 1); } while (size < 0 && errno == EINTR);
    ::close(fd);
    if (size <= 0 || size == static_cast<ssize_t>(capacity - 1)) return false;
    buffer[size] = '\0';
    return true;
}

// Full machine topology, deliberately not intersected with server affinity:
// NIC CPUs and SMT siblings outside taskset still need a same-L3 fallback.
const std::array<int, CPU_SETSIZE>& full_l3() {
    static std::array<int, CPU_SETSIZE> result;
    static std::once_flag once;
    std::call_once(once, [] {
        result.fill(-1);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (result[cpu] >= 0) continue;
            for (unsigned index = 0; index < 16; ++index) {
                char path[160], list[8192];
                std::snprintf(path, sizeof(path),
                    "/sys/devices/system/cpu/cpu%d/cache/index%u/level", cpu, index);
                if (!read_sysfs(path, list, sizeof(list)) || std::strtol(list, nullptr, 10) != 3)
                    continue;
                std::snprintf(path, sizeof(path),
                    "/sys/devices/system/cpu/cpu%d/cache/index%u/shared_cpu_list", cpu, index);
                if (!read_sysfs(path, list, sizeof(list))) continue;
                const char* cursor = list;
                while (*cursor) {
                    char* end;
                    long first = std::strtol(cursor, &end, 10), last = first;
                    if (end == cursor) break;
                    if (*end == '-') {
                        cursor = end + 1;
                        last = std::strtol(cursor, &end, 10);
                        if (end == cursor) break;
                    }
                    if (first < 0 || last < first || last >= CPU_SETSIZE) break;
                    for (long peer = first; peer <= last; ++peer) result[peer] = cpu;
                    if (*end != ',') break;
                    cursor = end + 1;
                }
                break;
            }
        }
    });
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

void napi_init_io(unsigned tid, int cpu, int fd, bool epoll, uint32_t usecs, bool prefer) {
    (void)full_l3();  // telemetry needs full L3 membership even with all knobs off
    auto& stats = io_stats.at(tid);
    stats.cpu.store(cpu);
    stats.busy_poll_us.store(usecs);
    stats.prefer.store(prefer);
    if (!usecs) return;
    int error = 0;
    if (epoll) {
        EpollParams params{usecs, 0, static_cast<uint8_t>(prefer), 0};
        if (::ioctl(fd, kEpollSetParams, &params) != 0) error = errno;
        else if (::ioctl(fd, kEpollGetParams, &params) != 0) error = errno;
        else if (params.busy_poll_usecs != usecs || params.prefer_busy_poll != prefer)
            error = EIO;
    } else {
        UringNapi params{usecs, static_cast<uint8_t>(prefer), {}, 0};
        // register writes the PREVIOUS settings back to params; it is in/out.
        if (::syscall(SYS_io_uring_register, fd, kRegisterNapi, &params, 1) < 0) error = errno;
    }
    stats.registration_errno.store(error);
    stats.registered.store(!error);
    if (error) std::fprintf(stderr, "net-busy-poll: t%u cpu%d %s registration: %s (%d)\n",
                            tid, cpu, epoll ? "epoll" : "uring", std::strerror(error), error);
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

NapiAccept::~NapiAccept() {
    if (!tcp_) return;
    auto& stats = io_stats.at(tid_);
    const auto& in = incoming_;
    const int owner = stats.cpu.load(std::memory_order_relaxed);
    const auto& l3 = full_l3();
    if (!in.cpu_error && in.cpu >= 0 && in.cpu == owner) ++stats.same_cpu;
    else if (!in.cpu_error && in.cpu >= 0 && in.cpu < CPU_SETSIZE && owner >= 0 &&
             owner < CPU_SETSIZE && l3[in.cpu] >= 0 && l3[in.cpu] == l3[owner]) ++stats.same_l3;
    else ++stats.other;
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
        "net_napi_thread_%u:cpu=%d,active=%u,registered=%u,errno=%d,busy_poll_us=%u,"
        "prefer_busy_poll=%u,placed_same_cpu=%llu,placed_same_l3=%llu,placed_other=%llu,"
        "incoming_cpu_errors=%llu,incoming_napi_errors=%llu,with_napi=%llu,"
        "last_incoming_cpu=%d,last_napi_id=%u\r\n", tid, s.cpu.load(), active,
        s.registered.load(), s.registration_errno.load(), s.busy_poll_us.load(), s.prefer.load(),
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
