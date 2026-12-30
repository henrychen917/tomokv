// Exercise the shipping allocation, identity, enable, readiness and INFO paths.
// Keep the mapped words alive across ownership transfer exactly as liburing does.
#include "src/net/uring.h"
#include "src/core/genthread_pipeline.h"
#include <array>
#include <cassert>
#include <string>

namespace tomo {
static std::string info() {
    return ring_boot_info;
}
}
using namespace tomo;

namespace {
// An owner sends messages only, so its ring is the small one. The other build asks for twice the entries for the
// connections (tests/v13_t0.mk): no size may be taken for granted.
constexpr unsigned owner_entries = owner_ring_entries(2);
#ifdef T0_EQUAL
constexpr unsigned twice = 1;
#else
constexpr unsigned twice = 2;
#endif
constexpr unsigned io_entries = twice * worker_ring_entries(2,UINT32_MAX);
static_assert(owner_entries < io_entries && owner_ring_entries(1) == 4 && owner_ring_entries(128) == 256);
constexpr unsigned taskrun = IORING_SETUP_TASKRUN_FLAG;
constexpr unsigned disabled = IORING_SETUP_R_DISABLED;
struct Mapping {
    int fd = -1;
    unsigned flags = 0, head = 0, tail = 0, sq_head = 0;
    bool enabled = false;
};
std::array<Mapping, 8> mappings;
unsigned allocated, attempts, enabled, live, errors, checks;
int fail_slot, fail_enable;
enum class Fault { None, Reduce, Unsupported, Stripped, Exhaust };
Fault fault;
const char* label;

void check(bool success, const char* what) {
    ++checks;
    if (!success) {
        ++errors;
        std::printf("FAIL %s %s\n", label, what);
    }
}

void reset(const char* test, Fault mode = Fault::None, int slot = -1) {
    check(!live && g_boot_rings.rings.empty(), "all descriptors released");
    g_boot_rings.clear();
    assert(live == 0);
    mappings = {};
    allocated = attempts = enabled = 0;
    fail_slot = slot;
    fail_enable = -1;
    fault = mode;
    label = test;
}

bool reserve(unsigned count, const int* cpus = nullptr) {
    unsigned worker = ~0u;
    const char* role = nullptr;
    bool ok = ring_reserve_boot(count, worker, role, cpus);
    if (!ok) {
        check(worker == unsigned(fail_slot / 2) && role &&
              !std::strcmp(role, fail_slot % 2 ? "IO" : "EX"), "failure identity");
    }
    return ok;
}
void bind(Ring& r, unsigned worker, bool owner, bool track) {
    r.bind_entry_counters(worker, owner);
    if (track) r.track_owned_completions();
}

void visibility(Ring& r, bool tracked) {
    auto* raw = r.raw();
    unsigned& flags = *raw->sq.kflags;
    unsigned& tail = *raw->cq.ktail;
    check(!r.buffered_completion_ready() && !r.completion_service_needed(), "empty");
    ++tail;
    check(r.long_yield_completion_ready() && r.buffered_completion_ready(), "visible CQ");
    --tail;
    for (unsigned bit : {IORING_SQ_TASKRUN, IORING_SQ_CQ_OVERFLOW}) {
        flags = bit;
        check(r.long_yield_completion_ready() && r.buffered_completion_ready() &&
              r.completion_service_needed(), bit == IORING_SQ_TASKRUN ? "task-run" : "overflow");
        flags = 0;
    }
    r.note_owned_completion();
    check(r.owned_completions() == unsigned(tracked) &&
          r.completion_service_needed() == tracked, "independent completion accounting");
}

void pair(Fault mode, int slot, const char* name, const int* cpus = nullptr) {
    reset(name, mode, slot);
    if (!reserve(2, cpus)) {
        check(false, "reservation failed");
        return;
    }
    check(live == 4 && allocated == 4, "two per worker");
    const auto before = attempts;
    std::array<Ring, 4> rings;
    // Reverse both workers and issuers. No dependence on launch order or pinning.
    for (int i : {3, 2, 1, 0}) {
        Ring& r = rings[i];
        const bool owner = i % 2 == 0;
        unsigned entries = owner ? owner_entries : io_entries;
        bind(r, i / 2, owner, owner);
        if (!r.init(entries)) {
            check(false, "matched init");
            continue;
        }
        const auto& got = *r.raw();
        check(got.ring_fd == mappings[i].fd && mappings[i].enabled, "issuer consumed own slot");
        check((got.flags & disabled) != 0, "disabled through transfer");
        const bool compat = i == slot && (mode == Fault::Unsupported || mode == Fault::Stripped);
        check(r.deferred() == bool(got.flags & IORING_SETUP_DEFER_TASKRUN), "effective defer");
        check(compat ? !r.deferred() : r.deferred() && (got.flags & taskrun),
              owner ? "owner capability" : "IO capability");
        check(!r.deferred() || (got.flags & taskrun), "no invisible deferred work");
        if (i == slot && mode == Fault::Reduce) entries /= 2;
        check(got.sq.ring_entries == entries && got.cq.ring_entries == 2 * entries, "actual sizes");
        visibility(r, owner);
    }
    check(g_boot_rings.rings.empty() && attempts == before && enabled == 4 && live == 4,
          "one enable per reservation, no new allocation");
    const std::string rows = tomo::info();
    for (unsigned i = 0; i < 4; ++i) {
        std::string key = "uring_ring_" + std::to_string(i / 2) + (i % 2 ? "_io:" : "_ex:");
        auto at = rows.find(key);
        check(at != std::string::npos && rows.find(key, at + 1) == std::string::npos, "one INFO row");
        if (at == std::string::npos) continue;
        const std::string row = rows.substr(at, rows.find("\r\n", at) - at) + ",";
        auto field = [&](std::string k, unsigned n) {
            check(row.find(k + "=" + std::to_string(n) + ",") != std::string::npos, k.c_str());
        };
        const bool retried = int(i) == slot;
        const bool plain = retried && mode != Fault::Reduce;
        field("slot", 2 * (i / 2) + (i % 2 == 0));
        field("track", i % 2 == 0);
        field("worker", i / 2);
        field("reserved", 1);
        field("consumed", 1);
        field("enabled", 1);
        field("requested_entries", i % 2 ? io_entries : owner_entries);
        auto& ring = *rings[i].raw();
        field("allocated_entries", ring.sq.ring_entries);
        field("requested_flags", disabled | taskrun | IORING_SETUP_SINGLE_ISSUER |
                                 IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SUBMIT_ALL);
        field("attempts", 1 + retried);
        field("compat_errno", plain ? (mode == Fault::Stripped ? EOPNOTSUPP : EINVAL) : 0);
        check(row.find(plain ? ",fallback=plain," : ",fallback=none,") != std::string::npos, "per-slot fallback");
        field("effective_flags", ring.flags);
        field("sq_entries", ring.sq.ring_entries);
        field("cq_entries", ring.cq.ring_entries);
        field("taskrun", !!(ring.flags & taskrun));
    }
}

void miss(const char* name, unsigned worker, bool ex, bool track, unsigned entries) {
    reset(name);
    assert(reserve(1));
    if (entries == owner_entries) entries = owner_ring_entries(1);
    Ring wrong;
    bind(wrong, worker, ex, track);
    check(!wrong.init(entries), "reject unmatched key");
    check(attempts == 2 && enabled == 0, "no extra init or transfer");
    g_boot_rings.clear();
}
}  // namespace

extern "C" int __wrap_io_uring_queue_init_params(unsigned n, io_uring* r, io_uring_params* p) {
    ++attempts;
    if (int(allocated) == fail_slot) {
        if (fault == Fault::Exhaust) return -ENOMEM;
        if (fault == Fault::Reduce && attempts == allocated + 1) return -ENOMEM;
        if ((p->flags & taskrun) && fault == Fault::Unsupported) return -EINVAL;
        if (fault == Fault::Stripped) p->flags &= ~taskrun;
    }
    assert(allocated < mappings.size());
    auto& m = mappings[allocated++];
    m.fd = eventfd(0, EFD_CLOEXEC);
    assert(m.fd >= 0);
    ++live;
    r->ring_fd = m.fd;
    r->flags = p->flags;
    r->features = p->features = IORING_FEAT_NODROP;
    r->sq.ring_entries = p->sq_entries = n;
    r->cq.ring_entries = p->cq_entries = 2 * n;
    r->sq.kflags = &m.flags;
    r->sq.khead = &m.sq_head;
    r->cq.khead = &m.head;
    r->cq.ktail = &m.tail;
    return 0;
}

extern "C" int __wrap_io_uring_enable_rings(io_uring* r) {
    assert(r->flags & disabled);
    for (auto& m : mappings) if (m.fd == r->ring_fd) {
        assert(!m.enabled);
        if (fail_enable == int(&m - mappings.data())) return -EIO;
        m.enabled = true;
        ++enabled;
        return 0;
    }
    std::abort();
}

extern "C" void __wrap_io_uring_queue_exit(io_uring* r) {
    for (auto& m : mappings) if (m.fd == r->ring_fd) {
        assert(live && close(m.fd) == 0);
        m.fd = -1;
        --live;
        // A stripped capability must be discarded before advancing the slot.
        if (!m.enabled && fault == Fault::Stripped) --allocated;
        return;
    }
    std::abort();
}

int main() {
    label = "initial";
    pair(Fault::None, -1, "unpinned");
    const int cpu = sched_getcpu();
    const int cpus[] = {cpu, cpu};
    cpu_set_t saved, one, restored;
    assert(sched_getaffinity(0, sizeof(saved), &saved) == 0);
    CPU_ZERO(&one);
    CPU_SET(cpu, &one);
    assert(sched_setaffinity(0, sizeof(one), &one) == 0);
    pair(Fault::None, -1, "same-cpu", cpus);
    assert(sched_setaffinity(0, sizeof(saved), &saved) == 0);
    for (int i = 0; i < 4; ++i) {
        pair(Fault::Reduce, i, "ENOMEM");
        pair(Fault::Unsupported, i, "unsupported");
        pair(Fault::Stripped, i, "delayed");
        reset("fallback", Fault::Exhaust, i);
        check(!reserve(2, cpus) && !live && g_boot_rings.rings.empty() &&
              g_ring_boot_errno == ENOMEM && g_ring_boot_fallback, "full rollback");
        assert(sched_getaffinity(0, sizeof(restored), &restored) == 0 && CPU_EQUAL(&saved, &restored));
        reset("enable");
        assert(reserve(2));
        fail_enable = i;
        Ring r;
        bind(r, i / 2, i % 2 == 0, i % 2 == 0);
        check(!r.init(i % 2 ? io_entries : owner_entries), "enable failure");
        check(!live && g_boot_rings.rings.empty(), "enable failure frees unmatched");
    }
    miss("worker", 1, true, true, owner_entries);
    miss("issuer", 0, false, true, owner_entries);
    miss("tracking", 0, true, false, owner_entries);
    miss("size", 0, false, false, io_entries + 1);
    reset("duplicate");
    assert(reserve(1));
    Ring first, second, duplicate;
    bind(first, 0, true, true);
    bind(second, 0, false, false);
    bind(duplicate, 0, false, false);
    const auto single_entries = owner_ring_entries(1);
    const auto other = twice * worker_ring_entries(1,UINT32_MAX);
    check(first.init(single_entries) && second.init(other), "first pair");
    check(!duplicate.init(other) && attempts == 2 && live == 2, "duplicate rejected");
    first.shutdown();
    second.shutdown();
    duplicate.shutdown();
    reset("done");
    std::printf("%s entries %u checks %u failures\n",
                twice == 1 ? "as built" : "twice the entries", checks, errors);
    return errors != 0;
}
