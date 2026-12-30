#include "order_watermark.h"
#if TOMO_STRICT_BUILD
#include <algorithm>
#include "../base/tomo_assert.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include "../exec/op.h"
#include "../cmd/command.h"
#include "../net/conn.h"
#ifndef TOMO_ORDER_STANDALONE
#include "server.h"
#endif

namespace tomo::order {
thread_local constinit Op* current_op = nullptr;
thread_local constinit unsigned current_owner = kThreads;
ExecutionScope::ExecutionScope(unsigned owner, Op* op)
    : previous_op(current_op), previous_owner(current_owner) {
    current_op = op;
    current_owner = owner;
}
ExecutionScope::~ExecutionScope() { current_op = previous_op; current_owner = previous_owner; }
thread_local constinit RetireCut retire_cut;
// owner < kThreads: that owner recorded GatePassed (the executing owner of an
// install or draw). owner == kThreads: some owner did (an op-level draw site).
void assert_gate(const Op& op, unsigned owner, const char* site) {
#ifndef NDEBUG
    if (!(op.ord_flags & NB)) return;
    const bool passed = owner < kThreads
        ? (op.ord_gate_owners[owner / 64].load(relaxed) & (uint64_t{1} << (owner % 64))) != 0
        : (op.ord_gate_owners[0].load(relaxed) | op.ord_gate_owners[1].load(relaxed)) != 0;
    if (!passed) std::fprintf(stderr, "strict gate-before-install: %s\n", site);
    TOMO_ASSERT(passed && "strict gate-before-install");
#else
    (void)op; (void)owner; (void)site;
#endif
}
void assert_current_gate(const char* site) {
    if (current_op) assert_gate(*current_op, current_owner, site);
}
void assert_install(const char* site) {
#ifndef TOMO_STRICT3FIX_NC_NO_INSTALL_ASSERT
    assert_current_gate(site);
#else
    (void)site; // negative-control: isolates the later commit-draw detectors
#endif
}
void assert_draw(const char* site) {
#ifndef TOMO_STRICT3FIX_NC_NO_DRAW_ASSERT
    assert_current_gate(site);
#else
    (void)site; // negative-control: isolates the later candidate-install detector
#endif
}
// A reply of the NB class (a Write, or a ScriptRoute that is not *_RO) retires only as a
// barrier/IO-local completion or as an NB write that passed G (GatePassed on an owner), and
// only once its precise X is inside M. Only NB writes record GatePassed (F8), so a write
// published without NB classification, or an NB write that bypassed G, is detected here.
void assert_retired(const Op& op, uint64_t m) {
#ifndef NDEBUG
    if (is_nb_write(op)) {
        const bool passed = op.ord_gate_owners[0].load(acquire) || op.ord_gate_owners[1].load(acquire);
        const bool classified = (op.ord_flags & Barrier) || ((op.ord_flags & NB) && passed);
        if (!classified)
            std::fprintf(stderr, "strict retirement classification: %s %s\n", op.spec->name,
                         (op.ord_flags & NB) ? "NB without GatePassed" : "neither Barrier nor NB");
        TOMO_ASSERT(classified && "strict retirement requires Barrier or GatePassed");
    }
    const uint64_t x = op.ord_x.load(acquire);
    if (x > m)
        std::fprintf(stderr, "strict retirement watermark: X=%llu above M=%llu\n",
                     (unsigned long long)x, (unsigned long long)m);
    TOMO_ASSERT(x <= m && "strict retirement requires X <= M");
#else
    (void)op; (void)m;
#endif
}
void classify_local_completion(Op& op) {
    // A parser-local error/administrative result has no owner installation.
    // Classify it while IO still owns the unpublished slot, never at retirement.
    if (op.state.load(relaxed) == OpState::Done && op.spec &&
        (op.spec->flags & (CmdFlags::Write | CmdFlags::ScriptRoute))) op.ord_flags |= Barrier;
}
void record_current(uint64_t ticket) {
    if (!current_op) return;
    assert_draw("record X");
    current_op->ord_record_x(ticket);
}
void assert_read_context(uint64_t epoch) {
#ifndef NDEBUG
    if (!current_op || !current_op->spec) return; // maintenance, no command read
    const auto& spec = *current_op->spec;
    if ((spec.flags & CmdFlags::Readonly) || (strict_row_bits(spec) & kStrictRowPfcount))
        TOMO_ASSERT(epoch != UINT64_MAX);
#endif
}
uint64_t clock_us() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}
Prefix::Prefix(std::atomic<uint64_t>& seq, std::atomic<uint64_t>& safe, unsigned bits,
               [[maybe_unused]] bool commit_prefix)
    : size_(uint64_t{1} << bits), mask_(size_ - 1), ring_(new Line[(size_ + 7) / 8]),
#ifdef TOMO_ORDER_COUNT_M
      count_control_(commit_prefix),
#endif
      sequence(seq), value(safe) { TOMO_ASSERT(bits >= 3 && bits <= 20); }
bool Prefix::present(uint64_t t) {
    if (at(t).load(acquire) == t) return true;
    if (!has_overflow_.load(acquire)) return false;
    std::lock_guard guard(mutex_);
    return overflow_.contains(t);
}
void Prefix::mark(uint64_t t) {
    if (t - value.load(acquire) >= size_) {
        std::lock_guard guard(mutex_);
        overflow_.insert(t);
        has_overflow_.store(true, release);
        overflows.fetch_add(1, relaxed);
    } else at(t).store(t, release);
}
bool Prefix::advance() {
#ifndef TOMO_ORDER_NO_FENCE
    // A pair of completers must not both miss the other's preceding slot store.
    std::atomic_thread_fence(sc);
#endif
    uint64_t old = value.load(sc);
    for (;;) {
        uint64_t next = old;
        while (present(next + 1)) ++next;
        if (next == old) {
            uint64_t latest = value.load(sc);
            if (latest != old) { old = latest; continue; }
            return false;
        }
        if (value.compare_exchange_weak(old, next, sc, sc)) {
            if (has_overflow_.load(acquire)) {
                std::lock_guard guard(mutex_);
                overflow_.erase(overflow_.begin(), overflow_.upper_bound(value.load(sc)));
                has_overflow_.store(!overflow_.empty(), release);
            }
            return true;
        }
    }
}
bool Prefix::publish(uint64_t first, uint64_t n) {
#ifdef TOMO_ORDER_COUNT_M
    if (count_control_) {
        uint64_t drawn = sequence.load(sc);
        if (inflight_.fetch_sub(1, std::memory_order_acq_rel) != 1) return false;
        for (;;) {
            uint64_t safe = value.load(relaxed);
            while (safe < drawn && !value.compare_exchange_weak(safe, drawn, sc)) {}
            const auto newer = sequence.load(sc);
            if (newer <= drawn || inflight_.load(sc)) return true;
            drawn = newer;
        }
    }
#endif
    for (uint64_t i = 0; i < n; ++i) mark(first + i);
    return advance();
}
bool MWaiters::arm(unsigned owner, uint64_t target, const std::atomic<uint64_t>& m) {
    if (!target || m.load(sc) >= target) return false;
    auto& oldest = targets_[owner];
    if (!oldest || target < oldest) oldest = target;
    bits_.set(owner);
    // N3: set bit SC -> recheck M SC, paired with publish M SC -> scan bits SC.
    return m.load(sc) < target;
}
bool MWaiters::ready(unsigned owner, const std::atomic<uint64_t>& m) {
    if (!targets_[owner] || m.load(sc) < targets_[owner]) return false;
    disarm(owner);
    return true;
}
bool MWaiters::prepare_park(unsigned owner, const std::atomic<uint64_t>& m) {
    if (!targets_[owner]) return false;
    bits_.set(owner);
    return ready(owner, m);
}
bool is_nb_write(const Op& op) {
    // A Write, or a ScriptRoute that is not *_RO; never PFCOUNT (N11). Precomputed per
    // registry row (strict_row_bits), the original comparisons for any other spec.
    return op.spec && (strict_row_bits(*op.spec) & kStrictRowNbWrite);
}
void mark_barrier(Op& op) {
    op.ord_flags |= Barrier;
    op.ord_dispatch_us = static_cast<uint32_t>(clock_us());
}
uint64_t publish_nb(Client& client, Op& op, bool barrier, uint64_t m) {
    const uint64_t saved = client.strict_last_nb();
    if (barrier) { mark_barrier(op); return saved; }
    if (!is_nb_write(op)) return saved;
#ifdef TOMO_STRICT4GATE_NC_UNCLASSIFIED
    // negative-control: one Write (DEL) is published without NB classification.
    if (!std::strcmp(op.spec->name, "DEL")) return saved;
#endif
    op.ord_prev = saved != none && saved >= client.rob().flush_id() ? saved : none;
    if (op.ord_prev != none) {
        const Op& previous = client.rob().at(saved);
        // OPT-a: a Done predecessor is already performed at publication.
        if (previous.state.load(acquire) == OpState::Done && previous.ord_x.load(acquire) <= m)
            op.ord_prev = none;
    }
    // The owner evaluates G from ord_prev and the pipeline's progress word (strict_poll.inc):
    // publication writes no successor link, waiter slot or parked bit.
    op.ord_flags |= NB;
    op.ord_dispatch_us = static_cast<uint32_t>(clock_us());
    client.strict_last_nb() = client.rob().dispatch_id();
    return saved;
}
namespace {
// STRICT5POLL: ring exactly the owners that registered as sleepers on this connection. A busy
// owner never registers (it re-evaluates its deferred heads every pass), so it gets nothing.
void wake_sleepers(Iop& iop, Client& client, unsigned from, Counter source) {
    for (unsigned word = 0; word != 2; ++word) {
        uint64_t bits = client.strict_sleepers(word).load(acquire);
        while (bits) {
            const unsigned bit = __builtin_ctzll(bits);
            bits &= bits - 1;
            iop.ring_sleeper(from, word * 64 + bit, source);
        }
    }
}
}
// The progress publication of an applied (Done or AofWait) NB write: one exchange on the
// connection's progress word (a single read-for-ownership of its line, no message). It
// publishes the write, clears the sleeper flag and returns it, so the sleeper handshake needs
// no separate fence: a sleeper sets the flag with an RMW on the same word, so either its
// re-check sees this progress or this exchange sees its flag. A completer that lost a race
// against an early retirement and a younger write's publication restores the larger value
// (pollers in between saw a smaller one, which is only conservative).
void wake_successor(Iop& iop, Client& client, uint64_t completed, unsigned from) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
    if (test_strict_before_progress) test_strict_before_progress();
#endif
    auto& word = client.strict_progress();
    const uint64_t mine = (completed + 1) << 1;
    const uint64_t old = word.exchange(mine, sc);
    bool ring = old & 1;
    if (__builtin_expect((old >> 1) > (mine >> 1), false)) {
        uint64_t cur = mine;
        while ((cur >> 1) < (old >> 1) &&
               !word.compare_exchange_weak(cur, (old & ~uint64_t{1}) | (cur & 1), sc, relaxed)) {}
        ring |= cur & 1;  // a sleeper registered in between: ring it now, not at retirement
    }
#ifndef TOMO_STRICT3_NO_COMPLETER_WAKE
    if (ring) wake_sleepers(iop, client, from, Counter::WakeCompleter);
#else
    (void)iop; (void)from; (void)ring;
#endif
}
void wake_retired(Iop& iop, Client& client, unsigned from) {
#ifndef TOMO_STRICT3_NO_IO_WAKE
    // AFTER flush_ advances: a sleeper whose predecessor completed at a Done site without the
    // progress hook (or retired before its completer published) learns it from the flush;
    // flush release -> SC fence -> flag load against the sleeper's flag RMW -> flush load.
    std::atomic_thread_fence(sc);
    if (client.strict_progress().load(sc) & 1) wake_sleepers(iop, client, from, Counter::WakeIo);
#else
    (void)iop; (void)client; (void)from;
#endif
}
void rollback_nb(Client& client, Op& op, uint64_t saved) {
    if (!(op.ord_flags & NB)) return;
    client.strict_last_nb() = saved;
    op.ord_prev = none;
    op.ord_flags = 0;
    op.ord_dispatch_us = 0;
}
void Iop::configure(unsigned threads, Wake wake, void* arg) {
    TOMO_ASSERT(threads && threads <= kThreads);
    threads_ = threads; wake_ = wake; wake_arg_ = arg;
}
void Iop::wake(unsigned from, unsigned to) {
    if (wake_flags_[to]) wake_flags_[to]->store(true, sc);
    if (wake_) wake_(wake_arg_, from, to);
}
void Iop::note(unsigned owner, Counter counter) {
    if (owner >= kThreads) return;
    auto& value = owners_[owner].counters[unsigned(counter)];
    value.store(value.load(relaxed) + 1, relaxed); // one physical writer
}
void Iop::note_n(unsigned owner, Counter counter, uint64_t n) {
    if (owner >= kThreads || !n) return;
    auto& value = owners_[owner].counters[unsigned(counter)];
    value.store(value.load(relaxed) + n, relaxed); // one physical writer
}
void Iop::ring(unsigned from, unsigned to, Counter source) {
    note(from, source);
    wake(from, to);
}
void Iop::m_advanced(unsigned from) {
    m_waiters_.each([&](unsigned to) { ring(from, to, Counter::WakeM); });
}
void Iop::poll(unsigned owner, const std::atomic<uint64_t>& m) {
    if (m_waiters_.ready(owner, m) && wake_flags_[owner]) wake_flags_[owner]->store(true, sc);
}
bool Iop::prepare_park(unsigned owner, const std::atomic<uint64_t>& m) {
    // Called AFTER arm_blocked on every park path (split owner, fused IO, R7 IO). An owner with
    // deferred writes registers on their connections and on M here, then re-checks (Dekker).
    if (const auto& hook = sleepers_[owner]; hook.fn && hook.fn(hook.ctx)) return true;
    const bool ready = m_waiters_.prepare_park(owner, m);
    if (ready && wake_flags_[owner]) wake_flags_[owner]->store(true, sc);
    return ready || (wake_flags_[owner] && wake_flags_[owner]->load(sc));
}
void Iop::note_wait(unsigned owner, uint64_t us) {
    const unsigned bucket = us ? std::min(31u, 64u - unsigned(__builtin_clzll(us))) : 0;
    auto& value = owners_[owner].wait_us[bucket];
    value.store(value.load(relaxed) + 1, relaxed);
}
void Iop::parked(unsigned owner, size_t count, uint64_t client, uint64_t op,
                 uint64_t dispatched, const char* command) {
    auto& row = owners_[owner];
    {
        std::lock_guard guard(row.mutex);
        row.oldest = {client, op, dispatched, command};
    }
    // Publish the count after the record: info() loads gated before taking the
    // mutex, so a reader that sees this count also sees the task it names.
    gated(owner, count);
}
void Iop::gated(unsigned owner, size_t count) {
    auto& row = owners_[owner];
    row.gated.store(count, relaxed);
    if (count > row.peak.load(relaxed)) row.peak.store(count, relaxed);
}
void Iop::watchdog(unsigned owner) {
    auto& row = owners_[owner];
    if (!row.gated.load(relaxed)) return;
    const auto now = clock_us();
    if (now - row.last_log_us < 1000000) return;
    std::lock_guard guard(row.mutex);
    const auto& oldest = row.oldest;
    const auto age = now - std::min(now, oldest.dispatched);
    if (oldest.op == none || age < 100000) return;
    row.last_log_us = now;
    std::fprintf(stderr, "strict IOP stall: age_us=%llu client=%llu op=%llu command=%s owner=%u\n",
        (unsigned long long)age, (unsigned long long)oldest.client, (unsigned long long)oldest.op,
        oldest.command ? oldest.command : "none", owner);
}
bool Iop::held(uint64_t client, uint32_t shard) const {
    if (!holds_armed_.load(acquire)) return false;
    // Only explicit DEBUG holds take this mutex; the disabled path allocates nothing.
    std::lock_guard guard(debug_mutex_);
    return holds_.contains({client, shard});
}
void Iop::hold(uint64_t client, uint32_t shard, bool on, unsigned from) {
    {
        std::lock_guard guard(debug_mutex_);
        if (on) holds_.emplace(client, shard); else holds_.erase({client, shard});
        holds_armed_.store(!holds_.empty(), release);
    }
    // A released hold can unblock a deferred task on any owner: wake every owner (its next
    // pass polls every chain; a sleeping owner may have registered only on progress).
    if (!on) for (unsigned to = 0; to < threads_; ++to) wake(from, to);
}
void Iop::hold_m(bool on, Prefix& prefix, unsigned from) {
    std::lock_guard guard(debug_mutex_);
    const auto ticket = m_hold_.load(relaxed);
    if (on && !ticket) m_hold_.store(prefix.reserve(), relaxed);
    if (!on && ticket) {
        if (prefix.publish(ticket)) m_advanced(from);
        m_hold_.store(0, relaxed);
    }
}
std::string Iop::info() const {
    std::string out;
    auto add = [&](const std::string& key, uint64_t value) {
        out += "strict_" + key + ':' + std::to_string(value) + "\r\n";
    };
    constexpr const char* names[] = {"gate_checks", "gate_parks", "wakes_completer", "wakes_io", "wakes_m",
                                     "gate_polls", "sleep_registrations"};
    static_assert(std::size(names) == unsigned(Counter::Count));
    for (unsigned c = 0; c < unsigned(Counter::Count); ++c) {
        uint64_t sum = 0;
        for (const auto& row : owners_) sum += row.counters[c].load(relaxed);
        add(names[c], sum);
    }
    uint64_t gated = 0, peak = 0, max_age = 0, client = 0, op = none, owner = 0;
    const char* command = "none";
    const auto now = clock_us();
    for (unsigned id = 0; id < threads_; ++id) {
        const auto& row = owners_[id];
        gated += row.gated.load(relaxed); peak += row.peak.load(relaxed);
        std::lock_guard guard(row.mutex);
        const auto& oldest = row.oldest;
        const auto age = now - std::min(now, oldest.dispatched);
        if (row.gated.load(relaxed) && oldest.op != none && (op == none || age > max_age)) {
            max_age = age; client = oldest.client; op = oldest.op; owner = id;
            command = oldest.command ? oldest.command : "none";
        }
    }
    add("gated_tasks", gated); add("peak_gated_tasks", peak); // sum of owner peaks
    for (unsigned b = 0; b < 32; ++b) {
        uint64_t sum = 0;
        for (const auto& row : owners_) sum += row.wait_us[b].load(relaxed);
        add("gate_wait_us_bucket_" + std::to_string(b), sum);
    }
    add("stall_age_us", max_age); add("stall_client", client); add("stall_op", op);
    add("stall_owner", owner); out += "strict_stall_cmd:" + std::string(command) + "\r\n";
    add("m_hold_ticket", m_hold_.load(relaxed));
    return out;
}
} // namespace tomo::order

#ifndef TOMO_ORDER_STANDALONE
namespace tomo {
void Server::ord_configure(unsigned count) {
    order::retire_cut = {}; // no retirement authorization survives into a new server
    CommandClock::bind(commit_seq_, atomic_commit_safe_, strict_iop_.m_hold());
    strict_iop_.configure(count, [](void* arg, unsigned from, unsigned to) {
        auto& server = *static_cast<Server*>(arg);
        if (from >= server.nthreads() || to >= server.nthreads() || from == to) return;
        auto& producer = server.thread(from);
        if (auto* ring = producer.ring()) server.thread(to).tell(producer, *ring);
    }, this);
}
void append_strict_iop_info(std::string& body, const Server& server) {
    body += server.strict_iop().info();
    body += "strict_order_m:" + std::to_string(server.atomic_snapshot()) + "\r\n";
    body += "strict_order_m_drawn:" + std::to_string(server.atomic_commit_drawn()) + "\r\n";
    body += "strict_order_m_ring_overflows:" + std::to_string(server.order_commit_overflows()) + "\r\n";
}
}
#endif
#endif
