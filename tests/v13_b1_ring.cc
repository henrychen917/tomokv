// Only the kernel allocation boundary is synthetic. Each successful mapping
// owns a real eventfd. Exercise both epoll waits against the kernel itself.
#include "src/net/uring.h"
#include "src/net/epoll.h"
#include <array>
#include <bit>
#include <limits>
#include <cassert>
#include <string>

namespace tomo {
void ring_explicit_epoll(unsigned);
}
using namespace tomo;
namespace {
std::string test;
struct Mapping {
    int fd = -1;
    unsigned flags = 0, head = 0, tail = 0;
    bool enabled = false;
};
std::array<Mapping, 4> map;
unsigned live, allocations, calls, enables;
std::vector<unsigned> requested;
bool failed;
void check(bool ok, const char* msg) {
    if (!ok) { failed = true; std::printf("FAIL %s %s\n", test.c_str(), msg); }
}
Mapping& mapping(io_uring* r) {
    for (auto& m : map) if (m.fd == r->ring_fd && m.fd >= 0) return m;
    std::abort();
}
void epoll_edges() {
    constexpr unsigned clients = 4096;
    EpollSet ep;
    assert(ep.init());
    std::vector<int> fds(clients + 1);
    for (unsigned i = 0; i != fds.size(); ++i) {
        fds[i] = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
        assert(fds[i] >= 0 && ep.add(fds[i], EPOLLIN | EPOLLET, i));
    }
    for (int round : {0, 1}) {
        std::vector<bool> seen(fds.size());
        int n = round ? ep.wait_ns(0) : ep.wait(0);
        std::printf("epoll round=%d ready=%d live=%zu\n", round, n, fds.size());
        check(size_t(n) == fds.size(), "one ready event per live descriptor including control");
        for (; n; n = ep.wait(0))
            for (int i = 0; i < n; ++i) {
                const auto id = ep.event(i).data.u64;
                assert(id < seen.size() && !seen[id]);
                seen[id] = true;
                eventfd_t value;
                assert(!eventfd_read(fds[id], &value));
            }
        assert(std::count(seen.begin(), seen.end(), true) == int(fds.size()));
        for (auto fd : fds) assert(!eventfd_write(fd, 1));
    }
    for (auto fd : fds) { assert(ep.del(fd)); close(fd); }
    assert(ep.wait(0) == 0);
}

void reservations() {
    unsigned worker = ~0u;
    const char* issuer = nullptr;
    if (test == "explicit") {
        ring_explicit_epoll(2);
        g_ring_epoll_mode = true;
        Ring io;
        io.bind_entry_counters(0, false);
        assert(io.init(0) && !calls && !live && g_boot_rings.rings.empty());
        assert(std::count(ring_boot_info.begin(), ring_boot_info.end(), '\n') == 4);
        assert(ring_boot_info.find("fallback=explicit,sq_cq_bytes=0") != std::string::npos);
        return;
    }
    const int cpu = sched_getcpu();
    const int cpus[] = {cpu, cpu};
    bool ok = ring_reserve_boot(2, worker, issuer, test == "pinned" ? cpus : nullptr,
                                test == "small" ? 1u : UINT32_MAX);
    std::printf("requests");
    for (auto n : requested) std::printf(" %u", n);
    std::printf(" live=%u errno=%d\n", live, g_ring_boot_errno);
    if (test == "lossy" || test == "fallback") {
        check(!ok && g_ring_boot_fallback && live == 0 &&
              g_ring_boot_errno == (test == "lossy" ? EOPNOTSUPP : ENOMEM),
              "reject unsupported mapping and release earlier reservations");
        g_boot_rings.clear();
        return;
    }
    if (!ok) { check(false, "permanent polls plus one progress slot"); return; }
    assert(live == 4 && calls == requested.size());
    const unsigned entries = test == "small" ? 4u : std::bit_ceil(2u * (2 * std::numeric_limits<uint32_t>::digits) + 2);
    std::array<Ring, 4> rings;
    if (test == "wrongtrack" || test == "wrongsize" || test == "enable") {
        auto& r = rings[0];
        r.bind_entry_counters(0, true);
        if (test != "wrongtrack") r.track_owned_completions();
        const auto before = calls;
        check(!r.init(test == "wrongsize" ? entries / 2 : entries) &&
              before == calls && !live && g_boot_rings.rings.empty(), "claim fails closed");
        return;
    }
    // Reservation order is EX0 IO0 EX1 IO1. Claim without pinning in reverse.
    for (unsigned i : {3, 2, 1, 0}) {
        auto& r = rings[i];
        bool owner = !(i & 1);
        r.bind_entry_counters(i / 2, owner);
        if (owner) r.track_owned_completions();
        const auto attempts = calls;
#ifdef B1_UNEQUAL
        const unsigned req = owner ? 1024u : 4096u;
#else
        const unsigned req = entries;
#endif
        if (!r.init(req)) { check(false, "matched request and issuer"); break; }
        auto* raw = r.raw();
        check(calls == attempts && raw->ring_fd == map[i].fd && map[i].enabled, "one matching enable");
        const auto sq = test == "floor" ? 4u : test == "reduced" && i == 1 ? 128u : req;
        check(raw->sq.ring_entries == sq && raw->cq.ring_entries == 2 * sq, "actual SQ/CQ");
        check(r.deferred() == (i != 2), "task-run independent of tracking");
        map[i].flags |= IORING_SQ_CQ_OVERFLOW;
        check(r.completion_service_needed() && r.long_yield_completion_ready(), "overflow visible");
        map[i].flags = 0;
    }
    check(enables == 4 && g_boot_rings.rings.empty() && live == 4, "two live rings per worker");
    check(std::count(ring_boot_info.begin(), ring_boot_info.end(), '\n') == 4 &&
          ring_boot_info.find("sq_cq_bytes=0") == std::string::npos, "actual footprint per issuer");
    if (test == "duplicate") {
        const auto before = calls;
        Ring other;
        other.bind_entry_counters(1, false);
        check(!other.init(entries) && before == calls && live == 4, "no opportunistic allocation");
    }
    if (test == "reduced") check(g_ring_boot_reduced_rings == 1, "one reduced issuer");
}

} // namespace

extern "C" int __wrap_io_uring_queue_init_params(unsigned n, io_uring* ring, io_uring_params* p) {
    ++calls;
    requested.push_back(n);
    if (test == "fallback" && allocations == 2) return -ENOMEM;
    if (test == "floor" && n > 3) return -ENOMEM;
    if (test == "reduced" && allocations == 1 && n > 128) return -ENOMEM;
    if (allocations == 2 && (p->flags & IORING_SETUP_TASKRUN_FLAG)) return -EINVAL;
    assert(allocations < map.size());
    auto& m = map[allocations++];
    m.fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(m.fd >= 0);
    ring->ring_fd = m.fd;
    ring->flags = p->flags;
    ring->features = p->features = test == "lossy" && allocations >= 2 ? 0 : IORING_FEAT_NODROP;
    ring->sq.ring_entries = p->sq_entries = std::bit_ceil(n);
    ring->cq.ring_entries = p->cq_entries = p->sq_entries * 2;
    ring->sq.kflags = &m.flags;
    ring->sq.khead = ring->cq.khead = &m.head;
    ring->cq.ktail = &m.tail;
    ++live;
    return 0;
}
extern "C" int __wrap_io_uring_enable_rings(io_uring* r) {
    auto& m = mapping(r);
    assert(!m.enabled && (r->flags & IORING_SETUP_R_DISABLED));
    if (test == "enable") return -ENOMEM;
    m.enabled = true;
    ++enables;
    return 0;
}
extern "C" void __wrap_io_uring_queue_exit(io_uring* r) {
    auto& m = mapping(r);
    close(m.fd);
    m.fd = -1;
    --live;
}
int main(int argc, char** argv) {
    assert(argc == 2);
    test = argv[1];
    if (test == "epoll") epoll_edges(); else reservations();
    assert(!live);
    if (!failed) std::printf("PASS %s\n", test.c_str());
    return failed;
}
