// Prefix M, precise X and IOP plumbing. Strict executable only.
#pragma once
#if TOMO_STRICT_BUILD
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace tomo {
struct Op;
class Server;
class Client;
namespace order {
constexpr auto sc = std::memory_order_seq_cst;
constexpr auto acquire = std::memory_order_acquire;
constexpr auto release = std::memory_order_release;
constexpr auto relaxed = std::memory_order_relaxed;
constexpr unsigned kThreads = 128;
inline constexpr uint64_t none = UINT64_MAX;
enum Flag : uint8_t { NB = 1, Barrier = 2, GatePassed = 4 };
// Nested owner execution (AOF draining, scripts) restores the outer command.
// constinit: no weak TLS-init hook (_ZTH) references, which would add dynamic symbols and GOT
// slots to the one executable that also holds the default engine.
extern thread_local constinit Op* current_op;
extern thread_local constinit unsigned current_owner;
struct ExecutionScope {
    Op* previous_op;
    unsigned previous_owner;
    ExecutionScope(unsigned owner, Op* op);
    ~ExecutionScope();
};
void assert_gate(const Op&, unsigned owner, const char* site);
void assert_current_gate(const char* site);
// Candidate/claim/intent installation by the executing op on this owner.
void assert_install(const char* site);
// Commit-ticket draw by the executing op on this owner (every draw funnels here).
void assert_draw(const char* site);
void assert_retired(const Op&, uint64_t m);
void classify_local_completion(Op&);
// IO-thread retirement authorization: strict_retire_limit admits ops below
// `end` of `rob` with every X <= m; one drain of that ROB consumes it.
struct RetireCut { const void* rob = nullptr; uint64_t end = 0, m = 0; };
extern thread_local constinit RetireCut retire_cut;
void record_current(uint64_t ticket);
#ifdef TOMO_CORE_CONCURRENCY_TEST
// > 0 while the owner runs park/release bookkeeping (test allocation counter scope).
inline thread_local unsigned test_strict_alloc_scope = 0;
// STRICT5POLL test seam: an applied NB write's completer, after its Done/AofWait store and
// before its progress publication (the window an early retirement can race).
inline void (*test_strict_before_progress)() = nullptr;
#endif
void assert_read_context(uint64_t epoch);
uint64_t clock_us();

class Waiters {
    std::array<std::atomic<uint64_t>, 2> bits_{};
public:
    void set(unsigned id) { bits_[id / 64].fetch_or(uint64_t{1} << (id % 64), sc); }
    void clear(unsigned id) { bits_[id / 64].fetch_and(~(uint64_t{1} << (id % 64)), sc); }
    template<class F> void each(F visit) const {
        for (unsigned word = 0; word != 2; ++word) {
            uint64_t bits = bits_[word].load(sc);
            while (bits) {
                unsigned bit = __builtin_ctzll(bits);
                bits &= bits - 1;
                visit(word * 64 + bit);
            }
        }
    }
};

// Prefix M uses the cold overflow set. Slot values are full commit tickets,
// not boolean flags, so reuse cannot turn a gap into a publication.
class Prefix {
    struct alignas(64) Line { std::atomic<uint64_t> slots[8]{}; };
    uint64_t size_, mask_;
    std::unique_ptr<Line[]> ring_;
    std::mutex mutex_;
    std::set<uint64_t> overflow_;
    std::atomic<bool> has_overflow_{false};
#ifdef TOMO_ORDER_COUNT_M
    std::atomic<uint64_t> inflight_{0};
    bool count_control_;
#endif
    std::atomic<uint64_t>& at(uint64_t t) { return ring_[(t & mask_) / 8].slots[t & 7]; }
    bool present(uint64_t t);
public:
    std::atomic<uint64_t>& sequence;
    std::atomic<uint64_t>& value;
    std::atomic<uint64_t> overflows{0};
    Prefix(std::atomic<uint64_t>& seq, std::atomic<uint64_t>& safe, unsigned bits,
           bool commit_prefix = false);
    uint64_t capacity() const { return size_; }
    uint64_t reserve(uint64_t n = 1) {
#ifdef TOMO_ORDER_COUNT_M
        if (count_control_) inflight_.fetch_add(1, sc);
#endif
        return sequence.fetch_add(n, sc) + 1;
    }
    void mark(uint64_t ticket);
    bool advance();
    bool publish(uint64_t first, uint64_t n = 1);
};

// One physical thread may wait on several gates/replies: remember the earliest
// target, then re-evaluate all its consumers when that target is covered. Only
// that thread arms/disarms its bit; committers never erase registrations.
class MWaiters {
    Waiters bits_;
    std::array<uint64_t, kThreads> targets_{}; // physical-owner-only
public:
    bool arm(unsigned owner, uint64_t target, const std::atomic<uint64_t>& m);
    bool ready(unsigned owner, const std::atomic<uint64_t>& m);
    // Called AFTER transport arm_blocked. True means work became runnable.
    bool prepare_park(unsigned owner, const std::atomic<uint64_t>& m);
    void disarm(unsigned owner) { targets_[owner] = 0; bits_.clear(owner); }
    template<class F> void each(F visit) const { bits_.each(visit); }
};

// IO-only publication helpers; return the saved connection head for rollback.
// Classification is deliberately restricted to the two owner-publication sites.
bool is_nb_write(const Op& op);
void mark_barrier(Op& op);
uint64_t publish_nb(Client& client, Op& op, bool barrier = false, uint64_t m = 0);
void rollback_nb(Client& client, Op& op, uint64_t saved);

using Wake = void (*)(void*, unsigned from, unsigned to);
// STRICT5POLL: an owner's pre-sleep hook (registered by its executor). It registers the owner
// on every connection it holds deferred writes for (and on M), then re-checks; true: runnable.
using Sleeper = bool (*)(void*);
enum class Counter : unsigned { GateChecks, GateParks, WakeCompleter, WakeIo, WakeM, GatePolls,
                                SleepRegistrations, Count };
class Iop {
    struct Oldest { uint64_t client = 0, op = none; uint64_t dispatched = 0; const char* command = nullptr; };
    struct alignas(64) Owner {
        std::atomic<uint64_t> counters[unsigned(Counter::Count)]{};
        std::atomic<uint64_t> wait_us[32]{}; // log2 buckets; index 0 includes zero
        std::atomic<uint64_t> gated{0}, peak{0};
        mutable std::mutex mutex;
        Oldest oldest; // diagnostic snapshot; no pointer into a reusable ROB
        uint64_t last_log_us = 0;
    };
    std::array<Owner, kThreads> owners_;
    std::array<std::atomic<bool>*, kThreads> wake_flags_{}; // bound before boot gate
    struct SleepHook { Sleeper fn = nullptr; void* ctx = nullptr; };
    std::array<SleepHook, kThreads> sleepers_{}; // bound before boot gate, like wake_flags_
    MWaiters m_waiters_;
    unsigned threads_ = 0;
    Wake wake_ = nullptr;
    void* wake_arg_ = nullptr;
    mutable std::mutex debug_mutex_;
    std::set<std::pair<uint64_t, uint32_t>> holds_;
    std::atomic<bool> holds_armed_{false};
    std::atomic<uint64_t> m_hold_{0};
    void wake(unsigned from, unsigned to);
public:
    void configure(unsigned threads, Wake wake, void* arg);
    void bind(unsigned owner, std::atomic<bool>* flag) { wake_flags_[owner] = flag; }
    void bind_sleeper(unsigned owner, Sleeper fn, void* ctx) { sleepers_[owner] = {fn, ctx}; }
    // Rings one owner that registered itself as a sleeper (flag, then ThreadCtx::tell).
    void ring_sleeper(unsigned from, unsigned to, Counter source) { ring(from, to, source); }
    MWaiters& m_waiters() { return m_waiters_; }
    void m_advanced(unsigned from);
    void poll(unsigned owner, const std::atomic<uint64_t>& m);
    bool prepare_park(unsigned owner, const std::atomic<uint64_t>& m);
    void ring(unsigned from, unsigned to, Counter source);
    void gated(unsigned owner, size_t count);
    void note(unsigned owner, Counter counter);
    void note_n(unsigned owner, Counter counter, uint64_t n);
    void note_wait(unsigned owner, uint64_t us);
    void parked(unsigned owner, size_t count, uint64_t client = 0, uint64_t op = none,
                uint64_t dispatched = 0, const char* command = nullptr);
    void watchdog(unsigned owner);
    bool held(uint64_t client, uint32_t shard) const;
    // The gate fast path's only global load: true while any DEBUG hold exists.
    bool holds_armed() const { return holds_armed_.load(acquire); }
    void hold(uint64_t client, uint32_t shard, bool on, unsigned from);
    void hold_m(bool on, Prefix& prefix, unsigned from);
    const std::atomic<uint64_t>& m_hold() const { return m_hold_; }
    bool m_held() const { return m_hold_.load(relaxed) != 0; }
    std::string info() const;
};
void wake_successor(Iop&, Client&, uint64_t predecessor, unsigned from);
void wake_retired(Iop&, Client&, unsigned from);
} // namespace order
void append_strict_iop_info(std::string&, const Server&);
} // namespace tomo
#endif
