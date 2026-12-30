// Deterministic service traces. The base has only the physical operation
// census and the old park span. Keep its two independent negative controls.
#include "src/core/round.h"
#include "src/core/signalacct.h"
#include <array>
#include <barrier>
#include <cassert>
#include <cstdio>
#include <thread>
#if __has_include("src/core/pull_measure.h")
#include "src/core/pull_measure.h"
#endif
using namespace tomo;
constexpr unsigned B = rounds::width;

struct Clock {
    static inline uint64_t tick;
    static uint64_t now() { return tick; }
};

static uint64_t old_idle() {
    LoopSignals s;
    Clock::tick = 0;
    IoTenure<Clock, 0> tenure(s);
    Clock::tick = 380'000'000;
    tenure.pass();
    Clock::tick += 7; // empty sweep and poll
    s.idle_ns += 11;  // parked
    Clock::tick += 11;
    auto r = tenure.finish(false, false);
    assert(r.idle_ns + r.busy_ns == Clock::tick);
    return r.idle_ns;
}

// A rotating cursor advances once per turn, then wraps at the fill.
static unsigned old_hits(bool fixed) {
    unsigned hits = 0;
    for (unsigned turn = 0; turn < B * B; ++turn) {
        unsigned fill = fixed || !(turn & 1) ? 2 : 1;
        unsigned expensive = fixed ? 1 - turn % 2 : 1;
        hits += turn % fill == expensive;
    }
    return hits;
}

#if !__has_include("src/core/pull_measure.h")
int main() {
    // c1 also has a subsampled operation count. Give that estimator every hit.
    LoopSignals work[2];
    for (unsigned i = 0; i < 100; ++i) ++work[i != 0].ops;
    std::printf("FAIL operation census %lu/%lu orders 300/99 service backwards\n",
                work[0].ops, work[1].ops);
    std::printf("FAIL empty + parked expected 18, booked %lu\n", old_idle());
    std::printf("FAIL rotating heavy hits variable=%u fixed=%u\n", old_hits(false), old_hits(true));
    return work[0].ops < work[1].ops && old_idle() == 11 && !old_hits(false) && !old_hits(true);
}
#else
using namespace tomo::pull;
struct Trace {
    Account a;
    uint64_t cost[2]{}, io[2]{}, now = 0;
    explicit Trace(unsigned seed = 1) : a(2, seed) { a.start(0, 1); }

    void unit(unsigned fill, unsigned expensive, uint64_t heavy = 300) {
        Unit u;
        a.begin(u, fill);
        uint64_t ns = 0;
        for (unsigned i = 0; i < fill; ++i) {
            unsigned sid = i != expensive;
            auto t = a.first(sid);
            uint64_t duration = sid ? 1 : heavy;
            cost[sid] += duration;
            ns += duration;
            if (t == Ticket::Time) a.sample(sid, duration);
            if (fill == 1) assert(t != Ticket::Time);
        }
        a.end(u, ns);
        a.owner(ns);
        now += ns;
    }
    void io_work(unsigned slot, uint64_t duration) {
        io[slot] += duration;
        now += duration;
    }
    void pass() { a.pass(now, Pass::Demand, 1); }
};

static void edges() {
    Trace t;
    auto& a = t.a;
    a.owner(380'000'000);
    a.pass(380'000'000, Pass::Demand, 1);
    assert(a.data().longest == 380'000'000);
    a.pass(380'000'007, Pass::Empty, 1);
    auto generation = a.data().generation;
    assert(a.data().idle && !a.data().longest);
    assert(a.data().previous_longest == 380'000'000);
    a.pass(380'000'018, Pass::Park, 1);
    a.pass(380'000'020, Pass::Control, 1);
    assert(a.data().idle_ns == 18 && a.data().park_ns == 11);
    a.pass(380'000'022, Pass::Empty, 1);
    assert(a.data().idle && a.data().generation == generation && a.data().control_ns == 2);
    assert(a.data().previous_longest == 380'000'000);
    a.pass(380'000'025, Pass::Demand, 1);
    assert(!a.data().idle);
    a.pass(380'000'028, Pass::Demand, 1);
    assert(a.data().longest == 3);
    auto begin = a.data();
    a.pass(380'000'029, Pass::Demand, 2);
    assert(a.data().route != begin.route);
    a.pass(380'000'030, Pass::Empty, 2);
    assert(a.data().previous_longest == 3);
    // One long pass of a worker that never pauses afterwards is forgotten after a gather of passes or two.
    uint64_t cut = 380'000'030;
    a.pass(cut += 7'000'000, Pass::Demand, 2);
    assert(a.data().longest == 7'000'000);
    for (unsigned i = 0; i < 2*rounds::width; ++i) a.pass(cut += 5, Pass::Demand, 2);
    assert(!a.data().idle && a.data().longest == 5 && a.data().previous_longest == 5);
    a.pass(1, Pass::Demand, 2);
    assert(!a.data().valid);
    assert(old_idle() == 11);
    std::puts("ok 380ms outlier, sweep/poll/park, control, route and clock");
}

static void block_boundaries() {
    for (unsigned cut = 1; cut <= B; ++cut) {
        Trace t(cut);
        for (unsigned i = 0; i < 2*B; ++i) {
            t.unit(1, 0, 1);
            t.io_work(0, 1);
            if (i+1 == cut) {
                t.pass();
                t.a.pass(++t.now, Pass::Empty, 1);
                t.a.pass(++t.now, Pass::Park, 2);
            }
            if ((i+1) % B == 0) {
                auto& s = t.a.data();
                assert(s.owner_tickets == (i+1)/B);
                assert(!s.member_clocks);
            }
        }
        t.pass();
        assert(t.a.data().valid);
    }
    Trace t;
    auto& a = t.a;
    Unit u;
    a.begin(u, B);
    for (unsigned i = 0; i < B; ++i)
        if (a.first(i % 2) == Ticket::Time) a.sample(i % 2, 1, false);
    a.end(u, B);
    a.owner(B);
    a.pass(B, Pass::Demand, 1);
    assert(a.data().censored == 1 && a.data().owner_tickets == 1 && !a.data().owner_sample);
    assert(a.data().owner_missing == 0);
    Unit outer, inner;
    a.begin(outer, 1);
    a.first(0);
    a.begin(inner, 1);
    a.first(1);
    a.end(inner, 5);
    a.end(outer, 12);
    a.owner(12);
    a.pass(B+12, Pass::Demand, 1);
    assert(a.data().shards[1].exact == 5 && !a.data().shards[0].exact);
    assert(a.data().owner_ns == B+12 && a.data().owner_missing == 2);
    a.slice(0, 7);
    a.slice(0, 9);
    a.owner(16);
    a.pass(B+28, Pass::Demand, 1);
    assert(a.data().shards[0].exact == 16 && a.data().starts == B+2);
    std::puts("ok all partial cuts and parks, no redraw, nested progress, no residence or resampling");
}

static void exact() {
    Trace t;
    for (unsigned i = 0; i < 100; ++i) t.unit(1, i ? 1 : 0);
    t.pass();
    const auto& s = t.a.data();
    assert(s.shards[0].exact == 300 && s.shards[1].exact == 99 && s.owner_ns == 399);
}

static void periodic(unsigned pattern, unsigned seed, bool print) {
    Trace t(seed);
    unsigned turns = 100 * B * B;
    for (unsigned turn = 0; turn < turns; ++turn) {
        unsigned n = pattern == 0 ? (turn % 2 ? 1 : 2) : pattern == 1 ? 2 : B;
        unsigned pos = pattern == 0 ? 1 : pattern == 1 ? 1-turn%2 : (100-(turn*B)%100)%100;
        t.unit(n, pos);
        for (unsigned j = 0; j < n; ++j) t.io_work(j != pos, j == pos ? 300 : 1);
    }
    t.pass();
    auto& s = t.a.data();
    assert(s.owner_ns == t.cost[0]+t.cost[1] && s.io_ns == t.io[0]+t.io[1]);
    assert(s.valid && s.member_clocks <= 2*((s.starts+B-1)/B));
    assert(s.owner_tickets == s.starts/B);
    assert(s.shards[0].sample);
    if (print) std::printf("census %u %u %lu %lu %lu %lu %lu %lu\n", pattern, seed,
        t.cost[0], t.cost[1], s.shards[0].estimate(), s.shards[1].estimate(),
        s.owner_ns, s.io_ns);
}

static void periods() {
    LoopSignals signals;
    Account a(2, 3);
    Binding binding(&a);
    Period p(signals);
    p.beat(10, a.route());
    a.owner(6);
    ++signals.ops;
    p.beat(20, a.route());
    a.parse_gate(true);
    assert(a.data().owner_ns == 6 && a.data().io_ns == 4);
    p.audit(27);
    assert(a.data().idle && a.data().idle_ns == 7);
    Period::park();
    p.beat(38, a.route());
    a.parse_gate(false);
    p.beat(41, a.route());
    assert(a.data().idle && a.data().park_ns == 11 && a.data().control_ns == 3);
    assert(a.data().parse_paused_ns == 18 && a.data().idle_ns == 18);
    assert(a.data().busy()+a.data().idle_ns == 31);
    signals.net_output_bytes.fetch_add(1);
    p.beat(45, a.route());
    assert(!a.data().idle && a.data().longest == 4);
    a.transfer(11, 2);
    a.transfer(7, 1);
    a.transfer(15, 0);
    a.refusal(30, 20, 26);
    a.refusal(50, 20, 39);
    a.refusal(0, 1, 2);
    assert(a.data().plans == 2 && a.data().moves == 3 && a.data().pause_ns == 18);
    assert(a.data().pause_ns_max == 11 && a.data().refusal_ns == 25);
    assert(a.data().refusals == 2 && a.data().refusal_ns_max == 16);

    // Real clocks only at the actual callback boundary, with no kernel wait.
    auto e = now_ns();
    p.audit(e);
    Period::park();
    Period::epoll_ready();
    auto idle = a.data().idle_ns;
    ++signals.ops;
    p.beat(now_ns(), a.route());
    assert(a.data().valid && a.data().idle_ns == idle && !a.data().idle);
    assert(a.data().busy()+idle == a.data().stamp-10);
    std::puts("ok C0 pauses, cancellation, transfer and exact fused poll/wake cuts");
}

static void exposure() {
    Trace t;
    auto& a = t.a;
    const auto begin = a.data();
    // A return from idle starts a new generation even when the route is unchanged.
    for (unsigned i = 0; i < B; ++i) {
        t.unit(B, i);
        t.io_work(i%2, 4);
    }
    t.pass();
    a.pass(++t.now, Pass::Empty, 1);
    a.pass(++t.now, Pass::Demand, 1);
    assert(a.data().generation != begin.generation); // busy again, new generation
    a.owner(2);
    a.pass(++t.now, Pass::Demand, 1);
    assert(!a.data().valid);
    std::puts("ok generation change and impossible time");
}

static void phases() {
    // For every phase the same shape recurs at the same position. Check each
    // ordered block and preserve zero-hit strata until sustained recurrence.
    for (unsigned phase = 0; phase < B; ++phase) {
        Selector member(phase);
        std::array<unsigned,B> hits{};
        for (unsigned block = 0; block < B*B; ++block) {
            unsigned m = 0;
            for (unsigned i = 0; i < B; ++i) {
                const bool x = member.take();
                m += x;
                hits[(i+phase)%B] += x;
            }
            assert(m == 1);
        }
        for (unsigned i = 0; i < B; ++i) assert(hits[i]);
    }
    std::puts("ok recurring positions, every starting phase");
}

static void publication() {
    Trace t;
    auto& a = t.a;
    Snapshot copy;
    assert(!a.take(copy));
    std::barrier step(2);
    // Every handoff must happen. Keep writing the live tables while the
    // consumer copies a ready snapshot, including a request while still full.
    std::thread reader([&] {
        for (unsigned i = 1; i <= B; ++i) {
            a.request();
            step.arrive_and_wait();
            step.arrive_and_wait();
            a.request();
            assert(a.take(copy));
            assert(copy.valid && copy.owner_ns == copy.shards[0].exact);
            assert(copy.owner_ns == copy.stamp && copy.stamp == copy.starts);
            assert(copy.stamp == (i-1)*(B+1)+1 && !a.take(copy));
            step.arrive_and_wait();
        }
    });
    for (unsigned i = 1; i <= B; ++i) {
        step.arrive_and_wait();
        t.unit(1, 0, 1);
        t.pass();
        step.arrive_and_wait();
        for (unsigned j = 0; j < B; ++j) t.unit(1, 0, 1);
        step.arrive_and_wait();
    }
    reader.join();
    assert(copy.publications == B);
    std::puts("ok all requested snapshots across concurrent owner updates");
}

int main() {
    assert(!old_hits(false) && !old_hits(true));
    edges();
    block_boundaries();
    exact();
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned seed : {1u, 2u, 3u}) periodic(i, seed, true);
    periods();
    exposure();
    phases();
    publication();
}
#endif
