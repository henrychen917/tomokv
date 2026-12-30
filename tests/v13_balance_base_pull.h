// src/core/pull.h, pull_measure.h and connection_pull.h of commit 6441c827c4: the two rules that
// tests/v13_balance_model.cc has to see fail. Only the include paths differ, and the other two are set in.
// A fixture: nothing in the server includes it.
// Paid movement of a whole shard. All times are cumulative monotonic nanoseconds.
// The only evidence a reader sees is a completed, immutable owner publication.
#pragma once
// ---- src/core/pull_measure.h ----
// The physical worker owns every counter. Shard and connection observations
// are evidence for a particular watch, never state for the next owner to inherit.
#include "src/core/round.h"
#include "src/core/signal.h"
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
    unsigned missing() const { return remaining_ ? rounds::width - remaining_ : 0; }
};

struct Charge {
    uint64_t exact = 0, sample = 0, hits = 0;
    uint64_t estimate() const {
        return rounds::add(exact, rounds::multiply<uint64_t>(rounds::width, sample));
    }
};
struct ClientCharge : Charge {
    uint64_t id = 0, visit = 0, route = 0;
    unsigned cell = UINT32_MAX;
};

// The price of a move before anybody has measured one: it takes every worker through four steps,
// about a pass each, and holds up a gather of commands meanwhile. Priced at a single pass, the first
// move went to whoever was idle for a moment while a load came up, and a worker with one pass of work
// asked the others for relief.
inline uint64_t unmeasured(uint64_t pass) {
    return rounds::multiply<uint64_t>(pass, 4 * (1 + uint64_t{rounds::width}));
}

struct Snapshot {
    uint64_t stamp = 0, route = 0, generation = 0, passes = 0;
    uint64_t owner_ns = 0, io_ns = 0, control_ns = 0, idle_ns = 0, park_ns = 0;
    uint64_t longest = 0, previous_longest = 0, last_pass = 0, continuous = 0;
    uint64_t starts = 0, owner_tickets = 0, member_clocks = 0, censored = 0;
    uint64_t owner_exact = 0, owner_mixed = 0, owner_sample = 0;
    uint64_t visits = 0, io_tickets = 0, io_clocks = 0, io_censored = 0, io_sample = 0;
    uint64_t parse_paused_ns = 0, moves = 0, plans = 0, pause_ns = 0, pause_ns_max = 0;
    uint64_t refusals = 0, refusal_ns = 0, refusal_ns_max = 0;
    uint64_t owner_clocks = 0, service_clocks = 0, publications = 0;
    unsigned owner_missing = 0, io_missing = 0;
    bool valid = true, idle = false, saturated = false;
    std::vector<Charge> shards;
    std::vector<ClientCharge> clients;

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
    std::unique_ptr<Selector> visits_;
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
    const std::atomic<uint64_t>* price_ = nullptr;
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
    struct Seeds { uint32_t member, visit; };
    Account(unsigned shards, unsigned clients, Seeds seed) {
        replay_seed_ = seed.member;
        if (clients) visits_ = std::make_unique<Selector>(seed.visit);
        s_.shards.resize(shards);
        s_.clients.resize(clients);
        published_ = s_;
    }
    const Snapshot& data() const { return s_; } // owner only
    bool measuring() const { return unit_ != nullptr; }
    void invalidate() { s_.valid = s_.saturated = false; }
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

    void observe(void* host, unsigned worker, const std::atomic<uint64_t>& price,
                 void (*fn)(void*,unsigned,const Snapshot&)) {
        observer_ = host;
        worker_ = worker;
        price_ = &price;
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
    uint64_t pending_owner() const { return owner_; }

    // Close exactly one disjoint interval. The first audited empty sweep closes
    // the episode even when the following blocked recheck prevents sleeping.
    void pass(uint64_t cut, Pass kind, uint64_t route, uint64_t price = 0) {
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
            s.longest = std::max(s.longest, elapsed);
            s.last_pass = elapsed;
            s.continuous += elapsed;
            if (price_) price = price_->load(std::memory_order_relaxed);
            const uint64_t cost = price ? price : unmeasured(s.last_pass);
            s.saturated = cost && s.continuous >= cost;
        } else if (kind == Pass::Control) {
            s.control_ns += elapsed;
        } else {
            if (!s.idle) {
                s.idle = true;
                s.saturated = false;
                add(s.generation, 1);
                s.previous_longest = s.longest;
                s.longest = s.continuous = 0;
            }
            s.idle_ns += elapsed;
            if (kind == Pass::Park) s.park_ns += elapsed;
        }
        owner_ = 0;
        s.owner_missing = s.starts % rounds::width;
        s.io_missing = visits_ ? visits_->missing() : 0;
        if (s.owner_exact > s.owner_ns || s.owner_mixed > s.owner_ns - s.owner_exact ||
            s.owner_sample > s.owner_mixed || s.io_sample > s.io_ns) invalidate();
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
    bool visit() {
        ++s_.visits;
        if (!visits_->take()) return false;
        ++s_.io_tickets;
        s_.io_clocks += 2;
        return true;
    }
    void io_sample(unsigned slot, uint64_t id, uint64_t ns, bool valid = true,
                   unsigned cell = UINT32_MAX) {
        if (!valid || !id || slot >= s_.clients.size()) { ++s_.io_censored; return; }
        active = true;
        auto& row = s_.clients[slot];
        if (row.id != id) {
            row = {};
            row.id = id;
        }
        ++row.hits;
        row.cell = cell;
        row.visit = ns;
        row.route = s_.route;
        add(row.sample, ns);
        add(s_.io_sample, ns);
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
    OwnerSpan() {
        if (a && !a->owner_depth++) start = now_ns();
    }
    ~OwnerSpan() {
        if (a && !--a->owner_depth) {
            a->owner(duration(*a, start, now_ns()));
            a->owner_clocks(2);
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

// Sample parse and serve visits on one stream. Store the connection identity
// before a visit can close it. A visit crossing an owner callback has unknown
// attribution and spends its ticket without charging nested owner service.
struct Visit {
    Account* a = local;
    const uint32_t* work;
    uint32_t before, slot;
    uint64_t id, start, owner, ops;
    template<class Client>
    explicit Visit(Client& c, const uint32_t* progress = nullptr) : work(progress) {
        if (!a || !a->signals || a->data().clients.empty() || a->owner_depth || !a->visit()) {
            a = nullptr;
            return;
        }
        id = c.id();
        slot = c.wb_slot();
        before = work ? *work : 0;
        owner = a->pending_owner();
        ops = a->signals->ops;
        start = now_ns();
    }
    ~Visit() {
        if (!a) return;
        const auto ns = duration(*a, start, now_ns());
        const bool progress = (work && *work != before) || a->signals->ops != ops;
        // Matching samples compare the same client, direction (parse
        // or serve) and number of units. Only a selected visit pays.
        const uint64_t units = work ? *work - before : a->signals->ops - ops;
        const auto cell = units && units < UINT32_MAX/2 ?
                          unsigned(2*units + (work != nullptr)) : UINT32_MAX;
        a->io_sample(slot, id, ns, progress && a->pending_owner() == owner, cell);
    }
    Visit(const Visit&) = delete;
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

// Only known service gives a floor. The full unobserved remainder can belong
// to this candidate or none of it. Never redistribute the sampling residual.
struct Bounds {
    uint64_t lower = 0, estimate = 0, upper = 0;
    bool valid = false;
};
inline Bounds bounds(const Snapshot& from, const Snapshot& to, bool io,
                     size_t first, size_t count) {
    if (!from.valid || !to.valid || from.route != to.route || from.generation != to.generation ||
        to.stamp <= from.stamp || !count || from.idle || to.idle) return {};
    const auto size = io ? to.clients.size() : to.shards.size();
    if (first >= size || count > size-first ||
        size != (io ? from.clients.size() : from.shards.size())) return {};
    uint64_t exact = 0, sampled = 0;
    for (size_t i = first; i < first+count; ++i) {
        if (io && (!to.clients[i].id || to.clients[i].hits <= from.clients[i].hits ||
                   (from.clients[i].id && from.clients[i].id != to.clients[i].id))) return {};
        const Charge& a = io ? static_cast<const Charge&>(from.clients[i]) : from.shards[i];
        const Charge& b = io ? static_cast<const Charge&>(to.clients[i]) : to.shards[i];
        if (b.exact < a.exact || b.sample < a.sample) return {};
        exact = rounds::add(exact, b.exact - a.exact);
        sampled = rounds::add(sampled, b.sample - a.sample);
    }
    const auto total = io ? to.io_ns - from.io_ns : to.owner_ns - from.owner_ns;
    const auto observed = io ? to.io_sample - from.io_sample :
        (to.owner_exact - from.owner_exact) + (to.owner_sample - from.owner_sample);
    const auto lower = rounds::add(exact, sampled);
    if (observed > total || lower > observed || total > to.stamp-from.stamp) return {};
    return {lower, rounds::add(exact, rounds::multiply<uint64_t>(rounds::width, sampled)),
            lower + (total-observed), true};
}

// k is a measured post/pre ratio (identity before measurement). Both arms of
// min(L,I-kL) must pay the full price for every L in the interval.
inline bool paid(Bounds b, uint64_t idle, uint64_t post, uint64_t pre, uint64_t price) {
    using Wide = unsigned __int128;
    return b.valid && b.lower <= b.upper && post && pre && price &&
           b.lower > price && idle > price &&
           Wide(post)*b.upper <= Wide(idle-price-1)*pre;
}

} // namespace tomo::pull
// ---- end of pull_measure.h ----
// ---- src/core/connection_pull.h ----
// The source publishes only transferable sampled identities. Unknown IO
// can all belong to the selected set, but cannot be counted as relief.

namespace tomo::pull {

struct Connections {
    struct Item {
        uint64_t id, ns;
        uint64_t visit;
        unsigned cell;
    };
    std::vector<Item> order;
    uint64_t gain = 0, price = 0;
    unsigned count = 0;

    // Both endpoints are ordered by client id. A recycled ready slot,
    // a disconnect and a missing observation confer no service credit.
    void choose(const Snapshot& a, const Snapshot& b, uint64_t idle,
                uint64_t prefix, uint64_t post, uint64_t pre, uint64_t unit) {
        order.clear();
        count = 0;
        gain = price = 0;
        if (!a.valid || !b.valid || a.idle || b.idle || a.route != b.route ||
            a.generation != b.generation || b.stamp <= a.stamp ||
            prefix >= b.stamp-a.stamp || idle > b.stamp-a.stamp-prefix ||
            b.passes <= a.passes || b.io_ns < a.io_ns || b.io_sample < a.io_sample ||
            !post || !pre || !unit) return;
        const auto total = b.io_ns-a.io_ns, measured = b.io_sample-a.io_sample;
        if (measured > total || total > b.stamp-a.stamp) return;
        auto old = a.clients.begin();
        for (const auto& row : b.clients) {
            while (old != a.clients.end() && old->id < row.id) ++old;
            if (old == a.clients.end()) break;
            if (old->id == row.id && row.id && row.hits > old->hits && row.sample > old->sample)
                order.push_back({row.id, row.sample-old->sample, row.visit, row.cell});
        }
        // Hot first. A single oversized connection cannot hide a smaller
        // profitable one. Compare every prefix and each singleton.
        std::sort(order.begin(), order.end(), [](const Item& x, const Item& y) {
            return x.ns != y.ns ? x.ns > y.ns : x.id < y.id;
        });
        unsigned first = 0;
        auto bid = [&](unsigned at, unsigned size, uint64_t load) {
            if (load <= prefix || load > measured) return;
            const auto quote = rounds::multiply<uint64_t>(unit,size);
            Bounds range{load-prefix,0,load+(total-measured),true};
            if (!paid(range,idle,post,pre,quote)) return;
            using Wide = unsigned __int128;
            const uint64_t debit = (Wide(range.upper)*post + pre-1)/pre;
            const auto relief = std::min(range.lower,idle-debit);
            if (relief > gain) {
                gain = relief;
                price = quote;
                count = size;
                first = at;
            }
        };
        uint64_t sum = 0;
        for (unsigned i=0; i<order.size(); ++i) {
            sum = rounds::add(sum,order[i].ns);
            bid(0,i+1,sum);
            if (i) bid(i,1,order[i].ns);
        }
        if (first) std::swap(order.front(),order[first]);
    }
};

} // namespace tomo::pull
// ---- end of connection_pull.h ----
#include "src/core/handoff.h"
#include <bit>
#include <cmath>
#include <limits>
#include <mutex>

namespace tomo::pull {

struct Ratio {
    uint64_t post = 1, pre = 1;
};

struct Choice {
    uint32_t sid = UINT32_MAX;
    uint64_t gain = 0;
};

// The giver posts first at each end. Clip the *start* skew from every lower
// bound and the *end* skew from idle. The upper bound may conservatively
// include the entire prefix. No synchronization of the workers' passes.
template<class Eligible>
inline Choice best(const Snapshot& start, const Snapshot& stop, uint64_t idle,
                   uint64_t prefix, Ratio k, uint64_t price, Eligible eligible) {
    Choice winner;
    if (!k.pre || !k.post || !price || stop.owner_ns < start.owner_ns ||
        stop.owner_exact < start.owner_exact || stop.owner_sample < start.owner_sample ||
        stop.owner_mixed < start.owner_mixed || stop.passes <= start.passes ||
        stop.stamp <= start.stamp || prefix >= stop.stamp - start.stamp ||
        idle > stop.stamp - start.stamp - prefix) return winner;
    for (unsigned i = 0; i < stop.shards.size(); ++i) {
        if (!eligible(i)) continue;
        auto b = bounds(start, stop, false, i, 1);
        if (!b.valid || b.lower <= prefix) continue;
        b.lower -= prefix;
        if (!paid(b, idle, k.post, k.pre, price)) continue;
        // paid() proved the ceiling fits, including for a wide product.
        using Wide = unsigned __int128;
        const uint64_t debit = (Wide(b.upper) * k.post + k.pre - 1) / k.pre;
        const uint64_t gain = std::min(b.lower, idle - debit);
        if (gain > winner.gain) winner = {i, gain};
    }
    return winner;
}

inline Choice best(const Snapshot& start, const Snapshot& stop, uint64_t idle,
                   uint64_t prefix, Ratio k, uint64_t price) {
    return best(start,stop,idle,prefix,k,price,[](unsigned) { return true; });
}

// LEVELLING. Under full load nobody has the time to spare that a shard takes, so nobody would ever
// take one back that moved for a passing reason, and the connections of the worker that lost out
// get fewer turns for good. So there the owner work of two workers is levelled: a shard moves if
// the giver has the longer passes and more to do, and if what is left of the difference is at most
// half of it when the move turns it round. Both by the time the work takes and by the number of
// commands. Time alone swings: a worker that falls behind keeps more old versions and pays up to 15%
// more per command, for seconds. That is more than a shard in eight. The number of commands holds
// still within 1 to 3%, but does not know what a command costs.
struct Share {
    double owner = 0, begun = 0;  // owner work as a part of the time, and commands per ns
    double spare = 0;             // pauses, as a part of the time
    double pass = 0;              // mean ns at work in a pass
    double time = 0;
    bool valid = false;
};
struct Mark {
    uint64_t stamp = 0, owner = 0, own = 0, idle = 0, begun = 0, passes = 0, route = 0;
    Mark() = default;
    explicit Mark(const Snapshot& s)
        : stamp(s.stamp), owner(s.owner_ns), own(s.io_ns + s.control_ns), idle(s.idle_ns),
          begun(s.starts), passes(s.passes), route(s.route) {}
};
inline Share share(const Mark& start, const Mark& stop) {
    if (!start.stamp || stop.stamp <= start.stamp || stop.passes <= start.passes ||
        stop.owner < start.owner || stop.own < start.own || stop.idle < start.idle ||
        stop.begun < start.begun || stop.route != start.route) return {};
    const double time = double(stop.stamp - start.stamp), owner = double(stop.owner - start.owner);
    return {owner / time, double(stop.begun - start.begun) / time,
            double(stop.idle - start.idle) / time,
            (owner + double(stop.own - start.own)) / double(stop.passes - start.passes), time, true};
}
// The shard whose move leaves the least difference, and the service it takes in the interval. A
// giver that could spare the time for it needs no relief.
template<class Eligible>
inline Choice level(const Share& giver, const Share& taker, const std::vector<Charge>& start,
                    const std::vector<Charge>& stop, Eligible eligible) {
    Choice winner;
    const double time = giver.owner - taker.owner, commands = giver.begun - taker.begun;
    if (!giver.valid || !taker.valid || giver.pass <= taker.pass || time <= 0 || commands <= 0)
        return winner;
    auto took = [&](unsigned i) {
        return eligible(i) && stop[i].exact >= start[i].exact && stop[i].sample >= start[i].sample
                   ? double(stop[i].estimate() - start[i].estimate()) : 0.0;
    };
    double whole = 0, least = 1;
    for (unsigned i = 0; i < stop.size(); ++i) whole += took(i);
    for (unsigned i = 0; i < stop.size(); ++i) {
        const double part = took(i) / std::max(1.0, whole);  // of the giver's owner work
        if (!part || part * giver.owner <= giver.spare) continue;
        // What is left of either difference. Below zero, the taker has more to do afterwards.
        const double a = 1 - 2 * part * giver.owner / time;
        const double b = 1 - 2 * part * giver.begun / commands;
        const double left = std::max(std::abs(a), std::abs(b));
        if (std::min(a, b) < -0.5 || left >= least) continue;
        least = left;
        winner = {i, uint64_t(part * giver.owner * giver.time)};
    }
    return winner;
}

// One ledger per *unordered* pair of physical workers. Reversing direction
// must pay the doubling before attempting the move. Failure retains the
// unamortized cost in addition to the previous successful price. No idle,
// route or client edge forgives a debt of these same physical endpoints.
struct Debt {
    uint64_t factor = 1, failed = 0, floor = 0, cost[2]{};
    int last = 0;
    uint64_t multiplier(int direction) const {
        return last && direction != last ? rounds::add(factor, factor) : factor;
    }
    uint64_t price(uint64_t cold, int direction, uint64_t endpoint = 1) const {
        // The way back costs what the way there did, until somebody measures it.
        const auto measured = cost[direction > 0] ? cost[direction > 0] : cost[direction <= 0];
        const auto scaled = rounds::multiply(rounds::add(measured ? measured : cold, failed),
                                             std::max(endpoint, multiplier(direction)));
        return std::max(floor,scaled);
    }
    void finish(int direction, bool success, uint64_t ns, bool repaid, uint64_t quote = 0) {
        factor = multiplier(direction);
        if (!success) {
            // A later shorter pass must not erase the cost already bid.
            const auto incurred = rounds::add(quote,rounds::multiply(ns,factor));
            floor = rounds::add(incurred,incurred);
            failed = rounds::add(failed,ns);
            factor = rounds::add(factor,factor);
        } else {
            // A discount spends a second full charge, on a new matched
            // interval in the same direction. One payment cannot do both.
            if (last == direction && repaid && factor > 1) factor /= 2;
            cost[direction > 0] = ns;
            failed = floor = 0;
        }
        last = direction;
    }
};

// A cost observation is the completion of a sampled command, with all its
// continuations. Compare the same shard and cell of the cost table on both sides.
struct Service {
    uint64_t ns = 0, pass = 0, route = 0;
    unsigned cell = UINT32_MAX;
};

struct Proposal {
    unsigned from, to, sid;
    uint64_t level, source, target, topology, gain, price, started;
    Service before;
    uint64_t client = 0, allowance = 0;
    unsigned count = 0;
    bool levelling = false;  // needs no uninterrupted load of the giver
};

struct Counts {
    std::atomic<uint64_t> probes{}, notices{}, wakes{}, timers{}, visits{}, empty{},
        candidates{}, attempts{}, refusals{}, moves{}, writes{}, control_ns{}, cost_ns{},
        matches{}, last_price{}, last_gain{}, levels{};
    static void add(std::atomic<uint64_t>& counter, uint64_t n = 1) {
        counter.fetch_add(n, std::memory_order_relaxed);
    }
};

class Controller {
    using Word = shard_seal::Word;
    static constexpr unsigned bits = std::numeric_limits<uint64_t>::digits;
    static constexpr unsigned words = (Word::kWorkers + bits - 1) / bits;

    // One slot per *giver*, not per interested worker. A release of occupied
    // returns exclusive use to the giver. An observer takes its notice by RMW
    // after all payload stores. Never reclaim an offer by timeout.
    struct alignas(64) Offer {
        std::atomic<bool> occupied{false};
        bool levelling = false;  // to a busy peer with shorter passes, not to an idle one
        uint64_t level = 0, topology = 0, began = 0, next = 0, round = 0;
        uint64_t connections = 0;
        Snapshot cut;
        std::vector<Service> work;
    };
    struct Watch {
        Snapshot start;
        uint64_t level = 0, topology = 0, attempt = 0, target = 0, saturation = 0;
        uint64_t since = 0, idle = 0, giver_attempt = 0;
    };
    // Both ends of an interval, for one giver. The marks of its shards lie in Worker::marks.
    struct Levels {
        Mark giver, taker;
        uint64_t topology = 0;
        bool open = false;
    };
    struct alignas(64) Worker {
        std::atomic<uint64_t> idle_since{}, level{}, attempt{}, cheapest{};
        alignas(64) std::atomic<uint64_t> inbox[words]{};
        Offer offer;
        alignas(64) unsigned giver = 0, taker = 0, change = 0;
        uint64_t interest = 0, saturation = 0, passes = 0, route = 0, generation = 0;
        bool saturated = false;
        // Each physical shard has precisely one giver. A change of giver
        // invalidates both endpoints. One baseline per shard suffices for
        // all this taker's watches, even when their start times differ.
        std::vector<Charge> baselines, marks;
        std::vector<Watch> watches;
        std::vector<Levels> levels;
        Mark asked;                     // when this worker last thought of giving a shard away,
        uint64_t ask_next = 0, ask_wait = 0;  // when it will again, and after how many passes
        std::vector<Service> work;
        Counts stats;
        std::atomic<uint64_t> seal_cpu{};
        uint64_t cpu_cut = 0;
    };
    struct Ledger {
        Debt debt;
        Ratio k[2];
        uint64_t topology = 0;
        bool matching = false;
        // Keep only matching evidence. In particular the key-only pair
        // table need not store a connection plan or its timing budget.
        struct Prior {
            unsigned from, to, sid, count;
            uint64_t source, target, topology, client;
            Service before;
        } prior{};
    };
    struct Endpoint {
        int role = 0;
        uint64_t factor = 1;
        uint64_t price(int next) const {
            return role && role != next ? rounds::add(factor,factor) : factor;
        }
        void record(int next, bool moved, bool repaid) {
            factor = price(next);
            if (!moved) factor = rounds::add(factor,factor);
            else if (next == role && repaid && factor > 1) factor /= 2;
            role = next;
        }
    };
    unsigned n_;
    std::unique_ptr<Worker[]> workers_;
    std::vector<Endpoint> endpoints_;
    std::vector<Ledger> books_;
    // No second observer or timer. Only the optional bid scratch and
    // the prices for the second type of transferable unit are separate.
    struct ClientBooks {
        std::vector<Ledger> pairs;
        Connections bid;
    };
    std::unique_ptr<ClientBooks> clients_;
    // Only the idle decision path tries this lock. An outstanding installation
    // hands the books to the unique lift/adopt winner until release of flight_.
    std::mutex decision_;
    std::atomic<uint64_t> flight_{};
    Proposal pending_{};
    uint64_t held_cut_ = 0;
    Ledger& book(unsigned a, unsigned b, bool connection = false) {
        auto& ledger = connection ? clients_->pairs : books_;
        return ledger[std::max(a,b) * (std::max(a,b)-1) / 2 + std::min(a,b)];
    }

    static void copy(Snapshot& dst, const Snapshot& src) {
        // The source fills the sparse connection cut separately. Never
        // copy its live, ready-slot-indexed accounting table to a peer.
        dst.stamp = src.stamp;
        dst.passes = src.passes;
        dst.generation = src.generation;
        dst.route = src.route;
        dst.owner_ns = src.owner_ns;
        dst.starts = src.starts;
        dst.io_ns = src.io_ns;
        dst.control_ns = src.control_ns;
        dst.idle_ns = src.idle_ns;
        dst.owner_exact = src.owner_exact;
        dst.owner_mixed = src.owner_mixed;
        dst.owner_sample = src.owner_sample;
        dst.last_pass = src.last_pass;
        if (!dst.shards.empty()) dst.shards = src.shards;
    }

    static bool pending(const Worker& w) {
        for (auto& word : w.inbox)
            if (word.load(std::memory_order_acquire)) return true;
        return false;
    }

    // Only the recipient clears bits. Visit one assigned peer, in cyclic
    // order, even if that assignment has become useless or unaffordable.
    unsigned take(Worker& w) {
        const unsigned start = w.giver;
        for (unsigned i=0; i<=words; ++i) {
            const unsigned index = (start/bits+i)%words;
            auto& word = w.inbox[index];
            uint64_t set = word.load(std::memory_order_acquire);
            if (!i) set &= UINT64_MAX << (start%bits);
            if (!set) continue;
            const unsigned bit = std::countr_zero(set);
            word.fetch_and(~(uint64_t{1} << bit),std::memory_order_acquire);
            const unsigned id = index*bits+bit;
            w.giver = (id+1)%n_;
            return id;
        }
        return n_;
    }

    void settle(const Proposal& p, bool moved, uint64_t ns) {
        const int dir = p.from < p.to ? 1 : -1;
        auto& ledger = book(p.from,p.to,p.client != 0);
        // The preceding scan and the whole installation are included. A
        // failed installation has no credit, even if the worker stayed idle.
        const bool repaid = p.gain-p.price >= std::max(p.price,ns);
        // The next quote is per connection, rounded up. A partial
        // failure retains the entire failed interval as debt.
        const auto cost = moved && p.count ? 1+(ns-1)/p.count : ns;
        ledger.debt.finish(dir,moved,cost,repaid,p.price);
        endpoints_[p.from].record(1,moved,repaid);
        endpoints_[p.to].record(-1,moved,repaid);
        auto& stats = workers_[p.to].stats;
        Counts::add(stats.cost_ns,ns);
        Counts::add(moved ? stats.moves : stats.refusals);
        if (moved) {
            ledger.prior = {p.from,p.to,p.sid,p.count,p.source,p.target,p.topology,
                            p.client,p.before};
            ledger.matching = p.before.ns != 0;
            // Retire the cold estimate on the first measured move. Reprice
            // the minimum in either direction even when a new price rises.
            uint64_t least = cost;
            for (unsigned peer=0; peer<n_; ++peer) {
                if (peer==p.from) continue;
                const auto cost = book(p.from,peer).debt.cost[p.from<peer];
                if (cost) least = std::min(least,cost);
                if (clients_) {
                    const auto price = book(p.from,peer,true).debt.cost[p.from<peer];
                    if (price) least = std::min(least,price);
                }
            }
            workers_[p.from].cheapest.store(least,std::memory_order_relaxed);
        }
    }

    // For either direction, one endpoint is this idle worker, the other
    // supplied the immutable offer. Only their own completions count.
    void match(Ledger& ledger, const Offer& offer, unsigned from, const Snapshot& idle) {
        if (ledger.topology != offer.topology) {
            ledger.k[0] = ledger.k[1] = {};
            ledger.topology = offer.topology;
        }
        const auto& p = ledger.prior;
        if (!ledger.matching) return;
        const auto route = p.to == from ? offer.cut.route : idle.route;
        const auto other = p.to == from ? idle.route : offer.cut.route;
        const auto changes = p.client ? p.count : 1;
        if (route != p.target+changes || other != p.source+changes || p.topology != offer.topology) {
            ledger.matching = false;
            return;
        }
        if (p.client) {
            const auto& cut = p.to == from ? offer.cut : idle;
            for (const auto& row : cut.clients) {
                if (row.id != p.client || row.route != route || !row.visit ||
                    row.cell == UINT32_MAX || row.cell != p.before.cell) continue;
                ledger.k[p.from < p.to] = {row.visit,p.before.ns};
                ledger.matching = false;
                Counts::add(workers_[from].stats.matches);
                break;
            }
            return;
        }
        const auto& after = p.to == from ? offer.work[p.sid] : workers_[p.to].work[p.sid];
        if (!after.ns || after.route != route || after.cell != p.before.cell) return;
        ledger.k[p.from < p.to] = {after.ns,p.before.ns};
        ledger.matching = false;
        Counts::add(workers_[from].stats.matches);
    }

    template<class Host>
    void evaluate(Host& host, unsigned from, unsigned to, const Snapshot& idle,
                  Offer& offer) {
        auto& w = workers_[to];
        auto& giver = workers_[from];
        auto& a = w.watches[from];
        const auto& b = offer.cut;
        if (!idle.idle || !idle.valid || b.stamp > idle.stamp ||
            offer.level != giver.level.load(std::memory_order_acquire) ||
            offer.topology != host.topology() || b.route != host.route(from) ||
            idle.route != host.route(to)) return;
        const auto giver_attempt = giver.attempt.load(std::memory_order_acquire);
        const auto attempt = w.attempt.load(std::memory_order_acquire);
        if (!a.since || a.level != offer.level || a.target != idle.route ||
            a.saturation != w.saturation || a.topology != offer.topology ||
            a.attempt != attempt || a.giver_attempt != giver_attempt || a.start.route != b.route ||
            a.start.generation != b.generation) {
            // Cold saturation is priced by a measured *giver* pass.
            // Using the taker's latest short burst as its own price would
            // reset this watch on every burst, however much idle remained.
            uint64_t absent = 0;
            if (!w.cheapest.load(std::memory_order_relaxed))
                w.cheapest.compare_exchange_strong(absent,unmeasured(b.last_pass),std::memory_order_relaxed);
            copy(a.start,b);
            if (clients_) {
                a.start.io_ns = b.io_ns;
                a.start.io_sample = b.io_sample;
                try {
                    a.start.clients = b.clients;
                } catch (const std::bad_alloc&) {
                    a.since = 0;
                    return;
                }
            }
            for (unsigned i=0; i<b.shards.size(); ++i)
                if (host.owner(i)==from) w.baselines[i]=b.shards[i];
            a.since = idle.stamp;
            a.idle = idle.idle_ns;
            a.level = offer.level;
            a.topology = offer.topology;
            a.attempt = attempt;
            a.giver_attempt = giver_attempt;
            a.target = idle.route;
            a.saturation = w.saturation;
            return;
        }
        if (idle.idle_ns < a.idle || idle.stamp <= a.since ||
            b.stamp <= a.since || idle.idle_ns-a.idle <= idle.stamp-b.stamp) return;
        const uint64_t spare = idle.idle_ns-a.idle-(idle.stamp-b.stamp);
        std::unique_lock lock(decision_,std::try_to_lock);
        if (!lock || flight_.load(std::memory_order_acquire)) return;
        auto& ledger = book(from,to);
        match(ledger,offer,from,idle);
        const auto endpoint = std::max(endpoints_[from].price(1),endpoints_[to].price(-1));
        const auto cold = std::max(b.last_pass,offer.round);
        const uint64_t price = ledger.debt.price(unmeasured(cold),from < to ? 1 : -1,endpoint);
        a.start.shards.swap(w.baselines);
        auto c = best(a.start,b,spare,a.since-a.start.stamp,ledger.k[from < to],price,
                      [&](unsigned sid) { return host.owner(sid)==from; });
        a.start.shards.swap(w.baselines);
        Proposal proposal{from,to,c.sid,offer.level,b.route,idle.route,offer.topology,
                          c.gain,price,offer.began,{}};
        [[maybe_unused]] auto* selected = &ledger;
        if (clients_) {
            auto& io = book(from,to,true);
            match(io,offer,from,idle);
            auto& bid = clients_->bid;
            const auto k = io.k[from < to];
            const auto unit = io.debt.price(cold,from < to ? 1 : -1,endpoint);
            try {
                bid.choose(a.start,b,spare,a.since-a.start.stamp,k.post,k.pre,unit);
            } catch (const std::bad_alloc&) {
                bid.count = 0;
            }
            if (bid.count && bid.gain > c.gain) {
                selected = &io;
                const auto& first = bid.order.front();
                proposal.client = first.id;
                proposal.count = bid.count;
                proposal.gain = bid.gain;
                proposal.price = bid.price;
                proposal.before = {first.visit,b.passes,b.route,first.cell};
                const auto peer = std::max(idle.previous_longest,cold);
                const auto source = rounds::add(b.longest,cold);
                proposal.allowance = std::max({shard_seal::Board::kTickNs,
                    rounds::add(source,peer),io.debt.failed,io.debt.cost[from < to]});
            }
        }
        if (!proposal.client) {
            if (c.sid == UINT32_MAX) return;
            proposal.before = offer.work[c.sid];
            if (proposal.before.pass < a.start.passes || proposal.before.route != b.route)
                proposal.before = {};
        }
        Counts::add(w.stats.candidates);
        // A simultaneous decision may have consumed the evidence. Test
        // again after taking the decision lock and inside shape exclusion.
        if (attempt != w.attempt.load(std::memory_order_acquire) ||
            giver_attempt != giver.attempt.load(std::memory_order_acquire) ||
            !current(proposal,host)) return;
        // A replay can observe qualifications without executing movement.
        // The server has only the live instantiation.
        if constexpr (requires { host.qualification(proposal,Ratio{},endpoint); }) {
            const auto factor = std::max(endpoint,selected->debt.multiplier(from < to ? 1 : -1));
            if (!host.qualification(proposal,selected->k[from < to],factor)) return;
        }
        a.since = 0;
        Counts::add(w.stats.attempts);
        w.stats.last_price.store(proposal.price,std::memory_order_relaxed);
        w.stats.last_gain.store(proposal.gain,std::memory_order_relaxed);
        w.attempt.fetch_add(1,std::memory_order_release);
        giver.attempt.fetch_add(1,std::memory_order_release);
        bool installed = false;
        if (proposal.client) {
            if constexpr (requires { host.install_clients(proposal,clients_->bid); })
                installed = host.install_clients(proposal,clients_->bid);
        } else installed = host.install(proposal);
        if (!installed) {
            const auto end = host.clock();
            settle(proposal,false,end >= offer.began ? std::max<uint64_t>(1,end-offer.began) : UINT64_MAX);
        }
    }

    // The first offer opens an interval, a later one closes it. As long as a shard would help but
    // does not pay yet, the interval goes on. If none helps, the next one starts afresh.
    template<class Host>
    void even(Host& host, unsigned from, unsigned to, const Snapshot& own, Offer& offer) {
        auto& w = workers_[to];
        auto& giver = workers_[from];
        auto& a = w.levels[from];
        const auto& b = offer.cut;
        if (!own.valid || !b.valid || offer.topology != host.topology() ||
            b.route != host.route(from) || own.route != host.route(to)) return;
        const Mark theirs(b), ours(own);
        const bool same = a.open && a.topology == offer.topology && a.giver.route == b.route &&
                          a.taker.route == own.route;
        Choice c;
        if (same)
            c = level(share(a.giver,theirs),share(a.taker,ours),w.marks,b.shards,
                      [&](unsigned sid) { return host.owner(sid)==from; });
        if (c.sid == UINT32_MAX) {
            a = {theirs,ours,offer.topology,true};
            for (unsigned i=0; i<b.shards.size(); ++i)
                if (host.owner(i)==from) w.marks[i]=b.shards[i];
            return;
        }
        std::unique_lock lock(decision_,std::try_to_lock);
        if (!lock || flight_.load(std::memory_order_acquire)) return;
        auto& ledger = book(from,to);
        const auto endpoint = std::max(endpoints_[from].price(1),endpoints_[to].price(-1));
        const uint64_t price = ledger.debt.price(unmeasured(std::max(b.last_pass,offer.round)),
                                                 from < to ? 1 : -1,endpoint);
        // A price counts the wait of everybody that the move holds up, and so does the gain: each
        // connection of the giver waits less. Twice the price, like every other move: once to pay
        // for it and once more to have something of it.
        const auto gain = rounds::multiply(c.gain,std::max<uint64_t>(1,offer.connections));
        if (gain <= rounds::add(price,price)) return;
        Proposal proposal{from,to,c.sid,offer.level,b.route,own.route,offer.topology,
                          gain,price,offer.began,{}};
        proposal.levelling = true;
        Counts::add(w.stats.candidates);
        if (!current(proposal,host)) return;
        a.open = false;
        Counts::add(w.stats.attempts);
        w.stats.last_price.store(price,std::memory_order_relaxed);
        w.stats.last_gain.store(gain,std::memory_order_relaxed);
        w.attempt.fetch_add(1,std::memory_order_release);
        giver.attempt.fetch_add(1,std::memory_order_release);
        if (host.install(proposal)) return;
        const auto end = host.clock();
        settle(proposal,false,end >= offer.began ? std::max<uint64_t>(1,end-offer.began) : UINT64_MAX);
    }

    // Nobody waits for work here. Is somebody through with it sooner? A question that leads to
    // nothing is asked again after twice as many passes, up to a gather of gathers.
    template<class Host>
    void ask(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        if (s.stamp < w.ask_next || w.offer.cut.shards.empty()) return;
        constexpr uint64_t most = uint64_t{rounds::width} * rounds::width;
        const Mark now(s);
        const auto before = std::exchange(w.asked,now);
        w.ask_wait = before.route == now.route ? std::min(most,2*w.ask_wait) : 0;
        w.ask_wait = std::max<uint64_t>(w.ask_wait,rounds::width);
        w.ask_next = rounds::add(s.stamp,rounds::multiply(std::max<uint64_t>(1,s.last_pass),w.ask_wait));
        // With as much time to spare as one of its shards takes, it needs no relief.
        const auto use = share(before,now);
        unsigned shards = 0;
        for (unsigned i=0; i<w.offer.cut.shards.size(); ++i) shards += host.owner(i)==id;
        if (!use.valid || !shards || use.spare*shards >= use.owner) return;
        uint64_t least = host.pace(id);
        unsigned to = n_;
        for (unsigned i=0; i<n_; ++i) {
            const auto pace = i == id ? 0 : host.pace(i);
            if (pace && pace < least) { least = pace; to = i; }
        }
        if (to == n_) return;
        Counts::add(w.stats.levels);
        w.offer.connections = host.connections(id);
        post(host,id,to,s,true);
    }

    template<class Host>
    void receive(Host& host, unsigned to, const Snapshot& s, bool willing) {
        auto& w = workers_[to];
        const auto from = take(w);
        if (from == n_) return;
        auto& source = workers_[from];
        auto& offer = source.offer;
        const auto now = host.clock();
        Counts::add(w.stats.visits);
        if (offer.levelling) even(host,from,to,s,offer);
        else if (willing) evaluate(host,from,to,s,offer);
        else Counts::add(w.stats.empty);
        const auto end = host.clock();
        const auto elapsed = end >= now ? end-now : UINT64_MAX;
        Counts::add(w.stats.control_ns,elapsed);
        host.control(to,elapsed);
        const auto transit = end > offer.began ? end-offer.began : 1;
        offer.round = std::max({transit,elapsed,offer.cut.last_pass});
        offer.next = rounds::add(end,std::max(offer.round,shard_seal::Board::kTickNs));
        Counts::add(w.stats.timers);
        offer.occupied.store(false,std::memory_order_release);
        Counts::add(w.stats.writes);
        if (!willing) host.wake(from);
    }

public:
    Controller(unsigned workers, unsigned shards, bool clients = false)
        : n_(workers), workers_(new Worker[workers]), endpoints_(workers),
          books_(workers*(workers-1)/2) {
        if (!workers || workers > Word::kWorkers || (!shards && !clients) ||
            shards > Word::kShards) std::abort();
        if (clients) {
            clients_ = std::make_unique<ClientBooks>();
            clients_->pairs.resize(books_.size());
        }
        for (unsigned i=0; i<n_; ++i) {
            auto& w = workers_[i];
            w.taker = w.change = (i+1)%n_;
            w.watches.resize(n_);
            w.levels.resize(n_);
            w.baselines.resize(shards);
            w.marks.resize(shards);
            w.offer.cut.shards.resize(shards);
            w.offer.work.resize(shards);
            w.work.resize(shards);
        }
    }

    const auto& threshold(unsigned id) const { return workers_[id].cheapest; }
    const Counts& counts(unsigned id) const { return workers_[id].stats; }
    uint64_t total(std::atomic<uint64_t> Counts::* what) const {
        uint64_t sum = 0;
        for (unsigned i = 0; i < n_; ++i)
            sum += (workers_[i].stats.*what).load(std::memory_order_relaxed);
        return sum;
    }
    bool ready(unsigned id) const { return pending(workers_[id]); }
    void sample(unsigned id, unsigned sid, Service s) {
        auto& v = workers_[id].work;
        if (sid < v.size()) v[sid] = s;
    }

    template<class Host>
    bool current(const Proposal& p, Host& host) const {
        return (p.levelling || p.level == workers_[p.from].level.load(std::memory_order_acquire)) &&
               p.source == host.route(p.from) && p.target == host.route(p.to) &&
               p.topology == host.topology() && (p.client || host.owner(p.sid) == p.from);
    }
    // Called under shape exclusion before publishing Round. The epoch
    // distinguishes a manual handoff from this paid install.
    void begin(const Proposal& p, uint64_t epoch, uint64_t held = 0) {
        pending_ = p;
        held_cut_ = held;
        for (unsigned i=0; i<n_; ++i)
            workers_[i].cpu_cut = workers_[i].seal_cpu.load(std::memory_order_acquire);
        flight_.store(epoch,std::memory_order_release);
    }
    bool paid(uint64_t epoch) const {
        return epoch && flight_.load(std::memory_order_acquire) == epoch;
    }
    void charged(unsigned id, uint64_t elapsed) {
        workers_[id].seal_cpu.fetch_add(elapsed,std::memory_order_release);
    }
    void finish(uint64_t epoch, bool moved, uint64_t now, uint64_t held = 0) {
        if (!paid(epoch)) return;
        const auto start = pending_.started;
        // Elapsed covers publication, scan, wake transit and the terminal
        // control visit. Add completed peer control visits and an upper
        // bound on refusal wait: each held start pays the whole interval.
        const auto elapsed = now >= start ? std::max<uint64_t>(1,now-start) : UINT64_MAX;
        auto cost = rounds::add(elapsed,rounds::multiply(elapsed,held-held_cut_));
        for (unsigned i=0; i<n_; ++i) {
            auto& w = workers_[i];
            cost = rounds::add(cost,w.seal_cpu.load(std::memory_order_acquire)-w.cpu_cut);
        }
        settle(pending_,moved,cost);
        flight_.store(0,std::memory_order_release);
    }

    // Useful passes are the giver's clock. A peer that has never parked
    // can invalidate a watch. A giver returning to idle cancels the clock.
    template<class Host>
    void pass(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        const bool demand = s.passes != w.passes;
        const bool changed = s.route != w.route || s.generation != w.generation;
        w.passes = s.passes;
        w.route = s.route;
        w.generation = s.generation;
        if ((!s.idle || !s.valid) && w.interest) {
            w.interest = 0;
            w.idle_since.store(0,std::memory_order_release);
        }
        const bool hot = s.valid && !s.idle && s.saturated && s.last_pass;
        if (hot != w.saturated || changed) {
            if (hot) ++w.saturation;
            w.saturated = hot;
            w.level.fetch_add(1,std::memory_order_release);
        }
        if ((!s.idle || !s.valid) && pending(w)) receive(host,id,s,false);
        if (!demand || n_ < 2) return;
        auto& offer = w.offer;
        if (offer.occupied.load(std::memory_order_acquire)) return;
        if (!hot) {
            // At work, but not for as long as a move takes without a pause.
            if constexpr (requires { host.pace(id); })
                if (s.valid && !s.idle) ask(host,id,s);
            return;
        }
        const auto level = w.level.load(std::memory_order_relaxed);
        const bool pacing = s.stamp < offer.next && level == offer.level &&
                            offer.topology == host.topology();
        // A change probe before the deadline cannot consume an ordinary
        // turn. Otherwise a period divisible by n-1 starves every other peer.
        unsigned& cursor = pacing ? w.change : w.taker;
        unsigned to = cursor;
        cursor = (to+1)%n_;
        if (cursor == id) cursor = (cursor+1)%n_;
        const auto interest = workers_[to].idle_since.load(std::memory_order_acquire);
        // Only this physical worker writes its probe count.
        w.stats.probes.store(w.stats.probes.load(std::memory_order_relaxed)+1,
                             std::memory_order_relaxed);
        if (!interest) {
            if constexpr (requires { host.pace(id); }) ask(host,id,s);
            return;
        }
        if (pacing && interest <= offer.began) return;
        post(host,id,to,s,false);
    }

private:
    template<class Host>
    void post(Host& host, unsigned id, unsigned to, const Snapshot& s, bool levelling) {
        auto& w = workers_[id];
        auto& offer = w.offer;
        auto& peer = workers_[to];
        offer.levelling = levelling;
        const auto level = w.level.load(std::memory_order_relaxed);
        offer.began = host.clock();
        offer.level = level;
        offer.topology = host.topology();
        copy(offer.cut,s);
        offer.work = w.work;
        if constexpr (requires { host.capture_clients(id,s,offer.cut); }) {
            if (clients_) {
                offer.cut.io_ns = s.io_ns;
                offer.cut.io_sample = s.io_sample;
                offer.cut.longest = s.longest;
                try {
                    host.capture_clients(id,s,offer.cut);
                } catch (const std::bad_alloc&) {
                    offer.cut.clients.clear();
                }
            }
        }
        offer.occupied.store(true,std::memory_order_relaxed);
        peer.inbox[id/bits].fetch_or(uint64_t{1} << (id%bits),std::memory_order_release);
        Counts::add(w.stats.notices);
        Counts::add(w.stats.writes);
        host.wake(to);
        Counts::add(w.stats.wakes);
        const auto end = host.clock();
        const auto elapsed = end >= offer.began ? end-offer.began : UINT64_MAX;
        Counts::add(w.stats.control_ns,elapsed);
        host.control(id,elapsed);
    }

public:
    template<class Host>
    void idle(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        if (!s.valid || !s.idle) {
            if (pending(w)) receive(host,id,s,false);
            return;
        }
        if (!w.interest) {
            w.interest = std::max<uint64_t>(1,s.stamp);
            w.idle_since.store(w.interest,std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        if (pending(w)) receive(host,id,s,true);
    }
};

} // namespace tomo::pull
