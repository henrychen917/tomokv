// The physical worker owns every counter. Shard observations
// are evidence for a particular watch, never state for the next owner to inherit.
#pragma once
#include "round.h"
#include "signal.h"
#include <atomic>
#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace tomo::pull {

enum class Pass { Demand, Control, Empty, Park };
enum class Ticket { None, Direct, Time };

// One independent offset per execution-mask width of starts. Neither a shape
// change nor a pass boundary discards the rest of a block.
class Selector {
    std::mt19937 random_;
    uint32_t remaining_ = 0, selected_ = 0;
public:
    explicit Selector(uint32_t seed) : random_(seed) {}
    bool take() {
        if (!remaining_) {
            remaining_ = rounds::width;
            selected_ = std::uniform_int_distribution<uint32_t>(1, remaining_)(random_);
        }
        return remaining_-- == selected_;
    }
};

struct Charge {
    uint64_t exact = 0, sample = 0, hits = 0;
    uint64_t estimate() const {
        return rounds::add(exact, rounds::multiply<uint64_t>(rounds::width, sample));
    }
};
struct Snapshot {
    uint64_t stamp = 0, route = 0, generation = 0, passes = 0;
    uint64_t owner_ns = 0, io_ns = 0, control_ns = 0, idle_ns = 0, park_ns = 0;
    uint64_t longest = 0, previous_longest = 0, last_pass = 0;
    uint64_t starts = 0, owner_tickets = 0, member_clocks = 0, censored = 0;
    uint64_t owner_exact = 0, owner_mixed = 0, owner_sample = 0;
    uint64_t parse_paused_ns = 0, moves = 0, plans = 0, pause_ns = 0, pause_ns_max = 0;
    uint64_t refusals = 0, refusal_ns = 0, refusal_ns_max = 0;
    uint64_t owner_clocks = 0, service_clocks = 0, publications = 0;
    unsigned owner_missing = 0;
    bool valid = true, idle = false;
    std::vector<Charge> shards;

    uint64_t busy() const { return owner_ns + io_ns + control_ns; }
    uint64_t unknown() const {
        return valid ? owner_ns - owner_exact - owner_mixed : 0;
    }
};

// One gather can intersect two selection blocks. Keep selected service apart
// until we know whether the entire unit names one shard. Never retain an Op.
struct Unit {
    Unit* parent;
    uint32_t fill, count, shard, tickets, used;
    bool mixed, split;
    struct Observation { uint32_t sid; uint64_t ns; } observations[2];
};

class alignas(alignof(Exec1sCounters)) Account {
    Snapshot s_;
    // Standalone accounting replays supply their own seed. The engine always
    // supplies the cost table's draw and never constructs a second owner selector.
    std::unique_ptr<Selector> replay_;
    uint32_t replay_seed_;
    bool replay_draw() {
        if (!replay_) replay_ = std::make_unique<Selector>(replay_seed_);
        return replay_->take();
    }
    Unit* unit_ = nullptr;
    // Optional paid placement hook. Runs only on this worker, after the
    // accounting cut. DEBUG snapshots use a separate publication slot.
    void* observer_ = nullptr;
    void (*observe_)(void*,unsigned,const Snapshot&) = nullptr;
    unsigned worker_ = 0;
    uint64_t owner_ = 0;
    bool paused_ = false;

    // Cold readers reserve a complete copy. No waiting, speculative reads or
    // reader accesses to the mutable tables. Space for the copy is funded at boot.
    enum class State { Free, Requested, Ready, Reading };
    alignas(alignof(Exec1sCounters)) std::atomic<State> state_{State::Free};
    // Written only in the transfer critical section on the two endpoints.
    alignas(alignof(Exec1sCounters)) std::atomic<uint64_t> route_{0};
    alignas(alignof(Exec1sCounters)) Snapshot published_;

    void add(uint64_t& counter, uint64_t n) {
        if (__builtin_expect(n > UINT64_MAX - counter, false)) {
            counter = UINT64_MAX;
            invalidate();
        } else counter += n;
    }
    void publish() {
        if (__builtin_expect(state_.load(std::memory_order_acquire) != State::Requested, true))
            return;
        ++s_.publications;
        published_ = s_;
        state_.store(State::Ready, std::memory_order_release);
    }

public:
    unsigned owner_depth = 0;
    LoopSignals* signals = nullptr;
    bool active = false, waiting = false, audited = false;
    const void* retry = nullptr;
    // Retries follow one another, and each begins where the one before it ended, with one reading
    // of the clock for both. 0 outside of such a row, 1 while none has ended or one is running.
    uint64_t row = 0;
    bool* standalone = nullptr;
    void owner_clocks(unsigned n) { s_.owner_clocks += n; }
    void service_clocks(unsigned n) { s_.service_clocks += n; }
    void split() { if (unit_) unit_->split = true; }
    bool direct_start(bool selected) {
        active = true;
        ++s_.starts;
        if (!selected) return false;
        ++s_.owner_tickets;
        return true;
    }
    explicit Account(unsigned shards, uint32_t replay_seed = 0) : replay_seed_(replay_seed) {
        s_.shards.resize(shards);
        published_ = s_;
    }
    const Snapshot& data() const { return s_; } // owner only
    bool measuring() const { return unit_ != nullptr; }
    void invalidate() { s_.valid = false; }
    uint64_t route() const { return route_.load(std::memory_order_acquire); }
    void transferred() {
        if (route_.fetch_add(1, std::memory_order_release) == UINT64_MAX) std::abort();
    }
    void request() {
        auto free = State::Free;
        state_.compare_exchange_strong(free, State::Requested, std::memory_order_release,
                                       std::memory_order_relaxed);
    }
    bool take(Snapshot& result) {
        auto ready = State::Ready;
        if (!state_.compare_exchange_strong(ready, State::Reading, std::memory_order_acquire,
                                            std::memory_order_relaxed)) return false;
        struct Release {
            std::atomic<State>& word;
            ~Release() { word.store(State::Free, std::memory_order_release); }
        } release{state_};
        result = published_;
        return true;
    }

    void observe(void* host, unsigned worker, void (*fn)(void*,unsigned,const Snapshot&)) {
        observer_ = host;
        worker_ = worker;
        observe_ = fn;
    }
    void control(uint64_t ns) {
        add(s_.control_ns,ns);
        add(s_.stamp,ns);
    }

    void start(uint64_t cut, uint64_t route) {
        s_.stamp = cut;
        s_.route = route;
    }
    void parse_gate(bool closed) { paused_ = closed; }
    void transfer(uint64_t ns, uint32_t count) {
        if (!count) return;
        ++s_.plans;
        add(s_.moves, count);
        add(s_.pause_ns, ns);
        s_.pause_ns_max = std::max(s_.pause_ns_max, ns);
    }
    void refusal(uint64_t deadline, uint64_t timeout, uint64_t now) {
        if (!deadline || deadline < timeout || now < deadline-timeout) return;
        const uint64_t elapsed = now - (deadline-timeout);
        ++s_.refusals;
        add(s_.refusal_ns, elapsed);
        s_.refusal_ns_max = std::max(s_.refusal_ns_max, elapsed);
    }
    void censor_direct() { ++s_.censored; }
    void owner(uint64_t ns) { add(owner_, ns); }

    // Close exactly one disjoint interval. The first audited empty sweep closes
    // the episode even when the following blocked recheck prevents sleeping.
    void pass(uint64_t cut, Pass kind, uint64_t route) {
        auto& s = s_;
        if (cut < s.stamp || owner_ > cut - s.stamp || unit_ || owner_depth) invalidate();
        if (!s.valid) {
            if (observe_) observe_(observer_,worker_,s);
            publish();
            return;
        }
        const bool was_idle = s.idle;
        const uint64_t elapsed = cut - s.stamp;
        s.stamp = cut;
        s.route = route;
        if (paused_) add(s.parse_paused_ns, elapsed);
        if (kind == Pass::Demand) {
            s.idle = false;
            ++s.passes;
            s.owner_ns += owner_;
            s.io_ns += elapsed - owner_;
            // A new period with every pause, and with every gather of passes: a worker that never pauses would tell the
            // longest pass of its life.
            if (s.passes % rounds::width == 0 && s.longest) {
                s.previous_longest = s.longest;
                s.longest = 0;
            }
            s.longest = std::max(s.longest, elapsed);
            s.last_pass = elapsed;
        } else if (kind == Pass::Control) {
            s.control_ns += elapsed;
        } else {
            if (!s.idle) {
                s.idle = true;
                add(s.generation, 1);
                s.previous_longest = s.longest;
                s.longest = 0;
            }
            s.idle_ns += elapsed;
            if (kind == Pass::Park) s.park_ns += elapsed;
        }
        owner_ = 0;
        s.owner_missing = s.starts % rounds::width;
        if (s.owner_exact > s.owner_ns || s.owner_mixed > s.owner_ns - s.owner_exact ||
            s.owner_sample > s.owner_mixed) invalidate();
        if (observe_ && (kind == Pass::Demand || was_idle != s.idle || !s.valid))
            observe_(observer_,worker_,s);
        publish();
    }

    void begin(Unit& u, uint32_t n) {
        if (standalone) *standalone = false;
        if (unit_) unit_->split = true;
        u.parent = unit_;
        u.fill = n;
        u.count = u.used = u.tickets = 0;
        u.mixed = u.split = false;
        unit_ = &u;
    }
    // Common ticket source for owner classification and attribution. Call
    // after route and dispatch parking checks, once per real first start.
    Ticket first(uint32_t sid) { return first(sid, replay_draw()); }
    bool direct_start() { return direct_start(replay_draw()); }
    [[gnu::always_inline]] void starts(uint32_t sid, uint32_t n, bool mixed) {
        active = true;
        auto& u = *unit_;
        if (!u.count) u.shard = sid;
        u.mixed |= mixed || u.shard != sid;
        u.count += n;
        s_.starts += n;
    }
    [[gnu::always_inline]] Ticket first(uint32_t sid, bool selected) {
        starts(sid, 1, false);
        if (!selected) return Ticket::None;
        auto& u = *unit_;
        ++s_.owner_tickets;
        ++u.tickets;
        if (u.fill == 1) return Ticket::Direct;
        s_.member_clocks += 2;
        return Ticket::Time;
    }
    void sample(uint32_t sid, uint64_t ns, bool valid = true) {
        auto& u = *unit_;
        if (valid && u.used < std::size(u.observations))
            u.observations[u.used++] = {sid, ns};
    }
    void end(Unit& u, uint64_t ns, bool valid = true) {
        unit_ = u.parent;
        if (u.split || !valid || u.count != u.fill || !u.count) {
            s_.censored += u.tickets;
            return;
        }
        if (!u.mixed) {
            slice(u.shard, ns);
            if (u.fill > 1) s_.censored += u.tickets - u.used;
            return;
        }
        add(s_.owner_mixed, ns);
        s_.censored += u.tickets - u.used;
        for (unsigned i = 0; i < u.used; ++i) {
            auto [sid, actual] = u.observations[i];
            if (sid >= s_.shards.size() || actual > ns) { invalidate(); return; }
            ns -= actual;
            auto& row = s_.shards[sid];
            add(row.sample, actual);
            ++row.hits;
            add(s_.owner_sample, actual);
        }
    }
    // Resumptions have their own mandatory service brackets and no new ticket.
    void slice(uint32_t sid, uint64_t ns) {
        if (sid >= s_.shards.size()) { invalidate(); return; }
        active = true;
        add(s_.shards[sid].exact, ns);
        add(s_.owner_exact, ns);
    }
};

// Bound once for a physical IO tenure, including its nested owner callbacks.
// The null binding has no tables, PRNG state or service clocks.
inline thread_local constinit Account* local = nullptr;
struct Binding {
    Account* previous = local;
    explicit Binding(Account* account) { local = account; }
    ~Binding() { local = previous; }
    Binding(const Binding&) = delete;
};

inline uint64_t duration(Account& a, uint64_t start, uint64_t finish) {
    if (__builtin_expect(finish < start, false)) { a.invalidate(); return 0; }
    return finish-start;
}

struct OwnerSpan {
    Account* a = local;
    uint64_t start = 0;
    // The end, if the owner read the clock where its service ended and nothing ran since. Then the
    // span has that reading and takes none of its own.
    uint64_t finish = 0;
    OwnerSpan() {
        if (a && !a->owner_depth++) start = now_ns();
    }
    void end_at(uint64_t ns) { finish = ns; }
    ~OwnerSpan() {
        if (a && !--a->owner_depth) {
            a->owner(duration(*a, start, finish ? finish : now_ns()));
            a->owner_clocks(finish ? 1 : 2);
        }
    }
    OwnerSpan(const OwnerSpan&) = delete;
};

struct Member {
    Account* a = local;
    uint64_t start = 0;
    uint32_t shard;
    bool single = false, valid = true, selected = false;
    bool* outer = nullptr;
    Member() : a(nullptr), shard(0) {}
    enum class Draw { Replay, Miss, Hit, Resume };
    [[gnu::always_inline]] explicit Member(uint32_t sid, const void* task = nullptr, Draw draw = Draw::Replay,
                    uint64_t shared_start = 0) : shard(sid) {
        if (a && !a->data().shards.empty()) {
            single = !a->measuring();
            if (draw == Draw::Resume || (task && task == a->retry)) {
                if (!single) { a->split(); a = nullptr; }
            } else if (single) {
                selected = draw == Draw::Replay ? a->direct_start() : a->direct_start(draw == Draw::Hit);
            } else {
                const auto ticket = draw == Draw::Replay ? a->first(sid) : a->first(sid, draw == Draw::Hit);
                if (ticket != Ticket::Time) a = nullptr;
            }
            if (single) {
                ++a->owner_depth;
                outer = a->standalone;
                if (outer) *outer = false;
                a->standalone = &valid;
            }
        } else a = nullptr;
        if (single && a->row > 1) shared_start = std::exchange(a->row, 1);
        if (a || draw == Draw::Hit) start = shared_start ? shared_start : now_ns();
    }
    void censor() {
        valid = false;
        if (local) local->split();
    }
    [[gnu::always_inline]] ~Member() { if (a) finish(now_ns()); }
    void finish(uint64_t end) {
        if (!a) return;
        const auto elapsed = duration(*a, start, end);
        if (single) {
            if (a->row) a->row = end;
            a->service_clocks(2);
            a->standalone = outer;
            if (!--a->owner_depth) a->owner(elapsed);
            if (valid) a->slice(shard, elapsed);
            else if (selected) a->censor_direct();
        } else a->sample(shard, elapsed, valid);
        a = nullptr;
    }
    Member(const Member&) = delete;
};

// The enqueue stamp belongs to the inbox and is consumed before dispatch.
// Only on the private parked copy reuse that word to distinguish a pre-start
// dependency from a scatter that actually ran. A new post stamps its own copy.
// Never inspect a fresh task's queue stamp as a retry flag.
template<class Task>
inline Task parked(Task task, bool started) {
    task.enqueue_us_low = started;
    return task;
}
template<class Task>
inline bool started(const Task& parked_task) {
    return parked_task.enqueue_us_low != 0;
}
template<class Queue>
struct RetryQueue : Queue {
    template<class Task>
    void push_back(const Task& task, bool ran = true) {
        Queue::push_back(parked(task, ran));
    }
};

// A nested command is an independent start even inside a resumed callback.
struct Retry {
    Account* a = local;
    const void* prior = a ? a->retry : nullptr;
    explicit Retry(const void* task, bool ran = true) {
        if (a) a->retry = ran ? task : nullptr;
    }
    ~Retry() { if (a) a->retry = prior; }
    Retry(const Retry&) = delete;
};

// One turn of retries (Account::row).
struct Row {
    Account* a = local;
    const uint64_t outer = a ? std::exchange(a->row, 1) : 0;
    Row() = default;
    ~Row() { if (a) a->row = outer != 0; }
    Row(const Row&) = delete;
};

struct Resumption {
    Account* a;
    uint32_t sid;
    uint64_t start;
    Resumption(uint32_t shard, uint64_t stamp, bool abandon)
        : a(!abandon && local && !local->data().shards.empty() ? local : nullptr),
          sid(shard), start(stamp) {}
    void finish(uint64_t end) {
        if (!a) return;
        if (a->standalone) *a->standalone = false;
        a->split();
        const auto ns = duration(*a, start, end);
        // Both stamps belong to the mandatory slice bracket.
        if (!a->owner_depth) a->owner(ns);
        a->slice(sid, ns);
    }
};

// C0's owner/IO cuts and parse latch, with empty passes charged at the audit
// instead of waiting for a successful park. No clock is sampled on the beat.
class Period {
    Account* a_;
    uint64_t ops_ = 0, input_ = 0, output_ = 0;
    bool started_ = false;
    void reset() {
        auto& sig = *a_->signals;
        ops_ = sig.ops;
        input_ = sig.net_input_bytes.load(std::memory_order_relaxed);
        output_ = sig.net_output_bytes.load(std::memory_order_relaxed);
        a_->active = false;
    }
    bool work() const {
        const auto& sig = *a_->signals;
        return a_->active || sig.ops != ops_ ||
            sig.net_input_bytes.load(std::memory_order_relaxed) != input_ ||
            sig.net_output_bytes.load(std::memory_order_relaxed) != output_;
    }
public:
    explicit Period(LoopSignals& sig) : a_(local) {
        if (a_) a_->signals = &sig;
    }
    void beat(uint64_t cut, uint64_t route) {
        if (!started_) {
            // The origin. IoTenure's first eager cut has booked the prologue.
            const auto busy = a_->signals->busy_ns;
            if (busy > cut) a_->invalidate();
            a_->start(cut - std::min(busy, cut), route);
            if (busy) a_->pass(cut, Pass::Control, route);
            started_ = true;
        } else {
            auto kind = work() ? Pass::Demand : a_->waiting ? Pass::Park :
                        a_->audited ? Pass::Empty : Pass::Control;
            a_->pass(cut, kind, route);
        }
        a_->waiting = a_->audited = false;
        reset();
    }
    void audit(uint64_t cut) {
        if (!a_) return;
        const auto route = a_->route();
        if (work()) a_->pass(cut, Pass::Demand, route);
        // A demand cut can itself have published a watch.
        a_->pass(std::max(cut,a_->data().stamp), Pass::Empty, route);
        a_->audited = true;
        reset();
    }
    static void park() { if (local) local->waiting = true; }
    static void epoll_ready() {
        if (!local || !local->waiting) return;
        // Epoll runs callbacks inside its wait wrapper. Exclude their service
        // from the sleep before the first callback can consume a client.
        local->pass(now_ns(), Pass::Park, local->route());
        local->service_clocks(1);
        local->waiting = local->audited = false;
    }
};

} // namespace tomo::pull
