// The window of open multi-key work (src/core/atomic_admission.h, rules W1 to W5; docs/design/multi-key-commands.md#how-much-may-be-open).
// The header itself runs here, so the model cannot drift away from the code.
//
// Part 1, nobody starves: two workers whose lines never empty and one owner through which their groups go.
// All three pass once per round, in every order. The limit is an enemy: it may be anything in every round,
// so nothing depends on how it is found. In one case a group of worker 0 never comes back. Over all
// reachable states: can a worker stay for ever without opening a group? Without W1 or W4 it can.
//
// Part 2, the limit finds its place: the climb runs against the throughput by window that was measured on
// this machine (4 to 32 workers, 64 B to 1 KB), with noise and drift; then the load changes. It has to answer
// nearly as much as with the best fixed window, and to stay near one place. Part 3: it sleeps when nobody waits.
#include "src/core/atomic_admission.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace tomo;
using namespace tomo::atomic_window;

static int problems = 0;
static void check(bool ok, const std::string& what) {
    if (ok) return;
    ++problems;
    std::printf("  FAULT %s\n", what.c_str());
}

// ---- part 1 -------------------------------------------------------------------------------------
struct Io {
    uint32_t posted = 0, back = 0, extra = 0;
    auto operator<=>(const Io&) const = default;
};
struct State {
    Io io[2];
    auto operator<=>(const State&) const = default;
};
struct Starve {
    std::array<uint32_t, 2> keys;  // of one group of each worker
    bool hangs;                    // one group of worker 0 never comes back
    bool w1, w4;
    static constexpr uint32_t most = 4;  // groups that a worker opens at most

    std::map<State, int> number;
    std::vector<State> states;
    struct Edge { int to; bool opened[2]; };
    std::vector<std::vector<Edge>> edges;

    // Without a clock, patience ends in the first pass that finds nothing back.
    void worker(State& s, int i, uint32_t limit, bool& opened) {
        Io& w = s.io[i];
        const uint32_t hung = hangs && !i;
        const bool nothing_back = !w.back;
        w.back = 0;
        auto open = [&] { return (w.posted + hung) * keys[i]; };
        if (open() < limit) w.extra = 0;
        auto room = [&] { return (w1 && !(w.posted + hung)) || open() < limit + w.extra; };
        if (!room() && nothing_back && w4) w.extra = open() + 1 - std::min(open() + 1, limit);
        while (w.posted + hung < most && room()) ++w.posted, opened = true;
    }
    int id(const State& s) {
        const auto [it, fresh] = number.try_emplace(s, int(states.size()));
        if (fresh) states.push_back(s);
        return it->second;
    }
    // Is there a cycle in which worker i opens nothing?
    bool forever(int i) {
        std::vector<int> out(states.size()), todo;
        std::vector<std::vector<int>> into(states.size());
        for (size_t s = 0; s < states.size(); ++s)
            for (const auto& e : edges[s])
                if (!e.opened[i]) ++out[s], into[e.to].push_back(int(s));
        std::vector<char> gone(states.size());
        for (size_t s = 0; s < states.size(); ++s)
            if (!out[s]) gone[s] = 1, todo.push_back(int(s));
        size_t left = states.size() - todo.size();
        while (!todo.empty()) {
            const int s = todo.back();
            todo.pop_back();
            for (int from : into[s])
                if (!gone[from] && !--out[from]) gone[from] = 1, todo.push_back(from), --left;
        }
        return left != 0;
    }
    bool run() {
        id(State{});
        for (size_t n = 0; n < states.size(); ++n) {
            edges.emplace_back();
            for (uint32_t limit : {0u, keys[0], keys[1] + 1, 3 * keys[0] + 1, 1000u}) {
                std::array<int, 3> order{0, 1, 2};
                do {
                    State s = states[n];
                    Edge e{};
                    for (int who : order)
                        if (who < 2) worker(s, who, limit, e.opened[who]);
                        else for (auto& w : s.io) w.back = std::min(1u, w.back + std::exchange(w.posted, 0));
                    e.to = id(s);
                    edges[n].push_back(e);
                } while (std::next_permutation(order.begin(), order.end()));
            }
        }
        return forever(0) || forever(1);
    }
};
static void nobody_starves() {
    std::printf("part 1: every order of passes, any limit in every round\n");
    // Which rules, does a group hang, is it a fault if somebody starves. W1 alone is enough as long as
    // nothing hangs, so nobody then has to wait for W4 and its clock.
    const struct { bool w1, w4, hangs, starves; const char* name; } tries[] = {
        {true, true, false, false, "both rules"},         {true, true, true, false, "both rules, a group hangs"},
        {true, false, false, false, "W1 alone"},          {false, false, false, true, "without W1"},
        {true, false, true, true, "a group hangs, without W4"}};
    for (const auto& t : tries) {
        size_t states = 0;
        int faults = 0;
        for (auto keys : {std::array<uint32_t, 2>{8, 8}, {2, 100}, {100, 1}}) {
            Starve s{keys, t.hangs, t.w1, t.w4, {}, {}, {}};
            faults += s.run();
            states += s.states.size();
        }
        std::printf("  %-26s %5zu states: %s\n", t.name, states, faults ? "a worker starves" : "no fault");
        check(!faults == !t.starves, t.name);
    }
}

// ---- part 2 -------------------------------------------------------------------------------------
// Check the header's counts and the ordered walk against a list with no counters.
// At every prefix, including after a grant or cancellation, ask who could use
// the next credit. A return, a rise and the expiry of patience each give room.
enum class Omit { Nothing, SkipBarred, Fifo, Unlink, ReadWake };
static bool mixed_line(Omit omit) {
    enum Event { G0, G1, R0, R1, CloseR0, Bar, Clear, Back, Raise, Deadline };
    std::array events{G0, G1, R0, R1, CloseR0, Bar, Clear, Back, Raise, Deadline};
    unsigned orders = 0;
    do {
        if (std::find(events.begin(), events.end(), CloseR0) < std::find(events.begin(), events.end(), R0) ||
            std::find(events.begin(), events.end(), Clear) < std::find(events.begin(), events.end(), Bar))
            continue;
        ++orders;
        Line line;
        std::array<Wait, 4> need{};
        std::array<Event, 4> order{};
        unsigned n = 0, room = 0;
        bool barred = false;
        auto first = [&] {
            for (unsigned i = 0; i < n; ++i) {
                const Event id = order[i];
                if (need[id] != Wait::None && (!barred || id >= R0)) return id;
            }
            return CloseR0;  // no eligible frame
        };
        for (auto event : events) {
            if (event <= R1) {
                const Wait kind = event >= R0 ? Wait::Read : Wait::Group;
                const bool fresh = room && Line::eligible(kind, barred) &&
                                   (omit == Omit::Fifo || !line.eligible(barred));
                if (fresh != (room && (event >= R0 || !barred) && first() == CloseR0)) return false;
                if (fresh) --room;
                else {
                    order[n++] = event;
                    line.change(Wait::None, kind);
                    need[event] = kind;
                }
            } else if (event == CloseR0) {
                if (omit != Omit::Unlink) line.change(need[R0], Wait::None);
                need[R0] = Wait::None;
            } else if (event == Bar || event == Clear) barred = event == Bar;
            else if (event != Deadline || (!room && line.eligible(barred))) ++room;
            const Event next = first();
            bool wake = line.eligible(barred) && (omit != Omit::ReadWake || !barred);
            if (wake != (next != CloseR0)) return false;
            if (wake && room) {
                Event picked = CloseR0;
                for (unsigned i = 0; i < n; ++i) {
                    const Event id = order[i];
                    if (Line::eligible(need[id], barred)) { picked = id; break; }
                    if (omit == Omit::SkipBarred && need[id] == Wait::Group) break;
                }
                if (picked != next) return false;
                line.change(need[picked], Wait::None);
                need[picked] = Wait::None;
                --room;
            }
            if (line.groups != std::count(need.begin(), need.end(), Wait::Group) ||
                line.reads != std::count(need.begin(), need.end(), Wait::Read)) return false;
        }
    } while (std::next_permutation(events.begin(), events.end()));
    std::printf("mixed line: %u orders\n", orders);
    return true;
}

using Curve = std::map<double, double>;  // open keys per worker -> commands answered
struct Load {
    const char* name;
    unsigned workers;
    double batch;  // keys that come in one visit
    Curve curve;
    double idle = 0;      // share of the time, with one batch open; it goes as more is open
    double enough = 1e9;  // with so many keys no frame waits any more
    double commands = 16;  // of one visit
    bool whole = false;    // a limit answers as many keys as it really lets in
    // A visit opens while less than the limit is open, and then goes whole.
    double open(double limit) const { return whole ? std::ceil(limit / batch) * batch : limit; }
};
static double at(const Curve& c, double keys) {
    keys = std::clamp(keys, c.begin()->first, c.rbegin()->first);
    auto b = c.lower_bound(keys);
    if (b == c.begin()) return b->second;
    auto a = std::prev(b);
    const double t = (std::log(keys) - std::log(a->first)) / (std::log(b->first) - std::log(a->first));
    return a->second * (1 - t) + b->second * t;
}
struct Run {
    Climb climb;
    std::mt19937 rng;
    uint64_t now = 1'000'000'000;
    double noise = .03, others = 0;
    double keys = 0, batches = 0, answered = 0, rest = 0, idle = 0;
    uint64_t refused = 1, turns = 0;
    explicit Run(unsigned seed) : rng(seed) { climb.held_back(now, 0); }
    struct Seen { double answered = 0, low = 1e300, high = 0; };
    // `ns` of this load, in slices as long as the turns that the climb asks for.
    Seen of(const Load& load, double ns) {
        Seen seen;
        double best = 0;
        for (auto [k, v] : load.curve) best = std::max(best, v);
        const double from = double(now);
        while (double(now) < from + ns) {
            const uint64_t due = climb.due_ns.load();
            if (due == Climb::never) break;
            ++turns;
            const double limit = climb.limit.load(), rate = at(load.curve, load.open(limit)) * 1e-6;  // k ops/s: commands per ns
            const double wait = std::max<double>(1000, double(due) - double(now));
            const double drift = 1 + .05 * std::sin(double(now) * 3e-9);
            const double done = rate * wait * drift * std::exp(std::normal_distribution<>(0, noise)(rng));
            batches += done / load.commands;
            keys += done / load.commands * load.batch;
            answered += done;
            rest += others * done;
            idle += load.idle * load.batch / std::max(load.batch, limit) * wait * load.workers;
            if (limit < load.enough) ++refused;
            now += uint64_t(wait) + 1;
            seen.answered += at(load.curve, load.open(limit)) / best * wait;
            const double place = climb.batches_now.load();
            seen.low = std::min(seen.low, place), seen.high = std::max(seen.high, place);
            Totals all;
            all.keys = uint64_t(keys), all.batches = uint64_t(batches), all.commands = uint64_t(answered);
            all.others = uint64_t(rest), all.refused = refused, all.idle_ns = uint64_t(idle);
            const double took = std::max(1e5, std::max(limit / load.batch, 1.) * load.commands * load.workers / rate);
            climb.turn(now, all, uint64_t(took), load.workers);
        }
        seen.answered /= std::max(1.0, double(now) - from);
        return seen;
    }
};
static const Load measured[] = {
    {"4 workers, 256 B", 4, 64, {{1, 370}, {32, 382}, {128, 427}, {256, 462}, {512, 470}, {2048, 470}}},
    {"16 workers, 64 B", 16, 64, {{1, 950}, {32, 1078}, {128, 1198}, {256, 1146}, {512, 1063}, {2048, 1016}}},
    {"16 workers, 256 B", 16, 64, {{1, 840}, {8, 873}, {32, 888}, {64, 970}, {128, 930}, {256, 800}, {1024, 650}}},
    {"16 workers, 1 KB", 16, 64, {{1, 508}, {8, 510}, {16, 503}, {32, 500}, {128, 470}, {256, 420}, {512, 380}}},
    {"32 workers, 256 B", 32, 64, {{1, 1000}, {8, 1077}, {16, 1109}, {32, 1097}, {64, 1216}, {128, 1102}, {256, 923}, {1024, 700}}},
    {"8 workers, 1 KB", 8, 64, {{1, 356}, {32, 339}, {64, 323}, {128, 326}, {256, 292}, {512, 280}}},
    {"depth 1, many clients", 16, 8, {{1, 60}, {8, 80}, {64, 400}, {256, 700}, {1024, 760}, {4096, 740}}, 0, 1e9, 1},
    // Eight keys per command, eight commands in one visit. The last point is the
    // unlimited arm, at the demand of forty connections of depth eight per worker.
    {"32 workers, 9:1 d8", 32, 64, {{32, 1304}, {64, 1568}, {128, 1645}, {256, 1650},
        {512, 1632}, {1024, 1594}, {2560, 1544}}, 0, 2560, 8},
    {"32 workers, 1:1 d8", 32, 64, {{32, 1154}, {64, 1394}, {128, 1485}, {256, 1408},
        {512, 1289}, {1024, 1255}, {2560, 1265}}, 0, 2560, 8},
};
static void finds_its_place() {
    std::printf("part 2: the climb against measured sweeps (20 runs each, 3%% noise per turn, 5%% drift)\n");
    for (const auto& load : measured) {
        double answered = 0, first = 0, worst = 1, low = 0, high = 0;
        for (unsigned seed = 0; seed < 20; ++seed) {
            Run run(seed);
            first += run.of(load, 5e8).answered / 20;
            run.of(load, 25e8);
            const auto s = run.of(load, 5e9);
            answered += s.answered / 20, worst = std::min(worst, s.answered);
            low += s.low / 20, high += s.high / 20;
        }
        std::printf("  %-22s first half second %5.1f%% of the best, later %5.1f%% (worst run %5.1f%%), %.1f to %.1f batches\n",
                    load.name, 100 * first, 100 * answered, 100 * worst, low, high);
        check(answered > .965 && worst > .95, std::string(load.name) + ": too far from the best window");
        check(high < 3.2 * low + .5, std::string(load.name) + ": the limit swings");
    }
    double after = 0;
    for (unsigned seed = 0; seed < 20; ++seed) {
        Run run(seed);
        run.of(measured[1], 3e9);
        run.of(measured[3], 1e9);
        after += run.of(measured[3], 2e9).answered / 40;
        run.of(measured[6], 1e9);
        after += run.of(measured[6], 2e9).answered / 40;
    }
    std::printf("  64 B, then 1 KB, then depth 1: one second after each change %.1f%% of the best\n", 100 * after);
    check(after > .95, "the limit does not follow the load");
}

// ---- part 3 -------------------------------------------------------------------------------------
// ---- a flat stretch ------------------------------------------------------------------------------
// MGET of eight keys, eight in a pipeline, 1,024 connections, 8 workers, measured with fixed limits. One batch open
// answers as much as two. Without the look ahead a search that has come down there while the window made no
// difference compares limits that answer the same, and stays: 9 of 24 starts, a quarter slower for good.
static void behind_a_flat_stretch() {
    const Load flat{"no difference", 8, 32, {{32, 550}, {4096, 550}}, 0, 1e9, 4, true};
    // Measured, but for the third batch: it brings nothing here, so the rise begins as far away as a look can see.
    const Load rise{"8 workers, d8", 8, 32, {{32, 546}, {96, 550}, {128, 715}, {160, 735}, {288, 813},
        {544, 819}, {2080, 826}, {4128, 840}}, .08, 4128, 4, true};
    double time[2] = {};
    for (const bool looks : {true, false}) {
        unsigned there = 0;
        double answered = 0, slowest = 0;
        for (unsigned seed = 0; seed < 40; ++seed) {
            Run run(seed);
            run.climb.looks = looks;
            run.of(flat, 60e9);
            check(run.climb.batches_now < 3, "the flat load did not bring the window down");
            double ms = 0;
            while (ms < 10000 && run.climb.batches_now < 5) run.of(rise, 5e6), ms += 5;
            slowest = std::max(slowest, ms), time[looks] += ms / 40;
            const auto s = run.of(rise, 1e9);
            const bool asleep = run.climb.due_ns == Climb::never;
            answered += (asleep ? 1 : s.answered) / 40;
            there += asleep || s.answered > .93;
        }
        std::printf("  behind a flat stretch%s: %u of 40 runs get there, after %.0f ms, %.0f ms at most; %.1f%% of the best\n",
                    looks ? "" : " without the look", there, time[looks], slowest, 100 * answered);
        check(!looks || (there == 40 && slowest < 5000), "it stays behind a flat stretch");
    }
    check(time[0] > 4 * time[1], "the look ahead makes no difference");
}
static void rests() {
    // The clients send no more than so much, and the workers are idle: the window is all that keeps frames
    // waiting. It has to open, although nothing more is answered, until nobody waits. Then the climb sleeps.
    const Load half{"half load", 8, 64, {{1, 300}, {2048, 300}}, .5, 300};
    // As much as the server can, and the window makes no difference: less open is better.
    const Load flat{"no difference", 8, 64, {{1, 300}, {2048, 300}}};
    // A free high probe is still a measurement. On the first curve it is much
    // slower than low. On the second, the only reason to prefer low would be memory.
    const Load costly{"free but slow", 8, 8, {{1, 100}, {9, 200}, {17, 240}, {25, 100}}, 0, 25, 1};
    const Load tied{"free tie", 8, 8, {{1, 100}, {9, 200}, {17, 200}, {25, 200}}, 0, 25, 1};
    Run slow(1), tie(1);
    slow.noise = tie.noise = 0;
    slow.of(costly, 1e9);
    tie.of(tied, 1e9);
    check(slow.climb.lowered && slow.climb.limit < costly.enough, "skipped a costly free high limit");
    check(tie.climb.due_ns == Climb::never && tie.climb.limit >= tied.enough,
          "a free high limit lost only on memory");
    Run a(1), b(1);
    for (int i = 0; i < 40; ++i) a.of(half, 1e9);
    std::printf("part 3: half load: %s, %.1f batches\n", a.climb.due_ns.load() == Climb::never ? "asleep" : "AWAKE",
                a.climb.batches_now.load());
    check(a.climb.due_ns.load() == Climb::never && a.climb.limit.load() >= 200, "frames wait although workers are idle");
    a.climb.held_back(a.now, 1000);
    check(a.climb.due_ns == Climb::never, "one refusal woke the climb");
    a.climb.held_back(++a.now, 1000);
    check(a.climb.due_ns == a.now, "continued refusals did not wake the climb");
    b.of(measured[0], 5e9);
    const double before = b.climb.batches_now;
    b.of(flat, 60e9);
    std::printf("  no difference: from %.1f down to %.1f batches\n", before, double(b.climb.batches_now));
    check(b.climb.batches_now < 2.5, "more is open than brings anything");
    // Beside other commands: the groups' own gain counts at least as much as what those lose.
    Run c(1);
    c.others = 3;
    c.of(measured[1], 1e9);
    const auto s = c.of(measured[1], 5e9);
    std::printf("  three times as many other commands: %.1f%% of the best\n", 100 * s.answered);
    check(s.answered > .95, "other commands hide what the groups need");
}
// No limit is best. Only the shape is specified here: up to a fifth lost,
// at most forty one-command visits of eight keys per worker.
static void shallow() {
    const Load depth1{"32 workers, d1", 32, 8, {{1, 800}, {32, 840}, {64, 900},
        {128, 950}, {256, 990}, {320, 1000}}, 0, 320, 1};
    double elapsed = 0, turns = 0, longest = 0;
    unsigned slept = 0;
    for (unsigned seed = 0; seed < 20; ++seed) {
        Run r(seed);
        const auto start = r.now;
        r.of(depth1, 4e9);
        const double ms = double(r.now - start) / 1e6;
        longest = std::max(longest, ms);
        elapsed += ms / 20;
        turns += double(r.turns) / 20;
        const auto limit = r.climb.limit.load();
        const auto took = uint64_t(depth1.enough / depth1.batch * depth1.workers * 1000);
        for (int burst = 0; burst < 10; ++burst) {
            r.now += took + 1;
            r.climb.held_back(r.now, took);
            check(r.climb.due_ns == Climb::never && r.climb.limit == limit, "lone refusal restarted search");
        }
        slept += r.climb.due_ns == Climb::never && limit >= depth1.enough;
        r.climb.held_back(++r.now, took);
        check(r.climb.due_ns == r.now, "new load did not restart the search");
    }
    std::printf("  depth 1: %u/20 asleep, %.1f turns, %.2f ms mean, %.2f ms max\n",
                slept, turns, elapsed, longest);
    check(slept == 20, "depth 1 did not settle above demand");
}
static void single_rules() {
    // The first probe uses the measured visit, independent of topology. One
    // worker covers the quota fixture, 128 covers the largest placement.
    for (uint32_t workers : {1, 2, 4, 8, 14, 28, 64, 128}) {
        for (uint32_t batch : {8, 64}) {
            Climb probe;
            Totals observed;
            observed.keys = batch * workers;
            observed.batches = workers;
            observed.commands = observed.keys / 8;
            probe.held_back(1, 0);
            probe.turn(1, observed, 0, workers);
            check(probe.limit == 1 && probe.due_ns == 1, "wait for the first duration");
            probe.turn(2, observed, 100'000, workers);
            check(probe.limit == 1 + 3 * batch, "cold probe uses a measured batch");
        }
    }
    Patience p;
    check(p.over(100), "nothing is known yet: go on");
    const uint64_t receipt = p.start(8, 1000);
    check(receipt != 8 && keys_of(receipt) == 8, "the timed receipt bears a mark");
    p.stop(true, 1500);
    ++p.back;
    check(!p.over(2000) && !p.over(2999) && p.deadline() == 3000 && p.over(3000) && !p.over(3001),
          "W4: twice as long as the last one, since something came back");
    ++p.back;
    check(!p.over(9000), "W4: something has come back");
    p.start(8, 10000);
    p.stop(false, 90000);
    check(p.took_ns == 500, "a group that never ran is no measure");
    p.start(8, 100000);
    p.stop(true, 100000 + 3'000'000'000);
    check(p.took_ns == 1000, "one that hung at most doubles the time");
    for (int i = 0; i < 12; ++i) p.start(8, 1), p.stop(true, 1'000'001);
    check(p.took_ns == 1'000'000, "when all of them take longer, the time follows");
    p.start(8, 1);
    p.stop(true, 401);
    check(p.took_ns == 400, "and it falls at once");
}

// W5. Two EXECs with different widths on one IO. Each is refused by two
// owners, then either places, ends in line or is wounded and re-posted.
// The last placer or retirement follows the owners' barrier. Exercise a
// failed post too, when both the receipt and its mark travel back.
enum class Miss { None, Give, Duplicate, Place, Transfer, Rollback, Retire };
enum class End { Placed, Restart, Close, Oom, Shutdown };
static bool receipts(Miss miss) {
    constexpr uint64_t receipt[] = {Patience::timed | 2, 7};
    constexpr End ends[] = {End::Placed, End::Restart, End::Close, End::Oom, End::Shutdown};
    unsigned orders = 0;
    for (auto first : ends) for (auto second : ends) {
        const End end[] = {first, second};
        // 0,1 and 2,3 are the two pairs of refusals. 4,5 are phase closes
        // (or wounds or errors), 6,7 final retirement.
        std::array<int, 8> order{0,1,2,3,4,5,6,7};
        do {
            unsigned refused[2]{};
            bool closed[2]{};
            bool legal = true;
            for (int step : order) {
                const auto i = step < 4 ? step / 2 : step % 2;
                if (step < 4) ++refused[i];
                else if (step < 6) legal &= (closed[i] = refused[i] == 2);
                else legal &= closed[i];
            }
            if (!legal) continue;
            ++orders;
            Standing line;
            ReturnedRoom old[2], next[2];
            uint64_t gross = 9, waiting = 0;
            for (int step : order) {
                const auto i = step < 4 ? step / 2 : step % 2;
                const uint64_t r = receipt[i], keys = keys_of(r);
                if (step < 4) {
                    const bool was = old[i].returned();
                    if (!was) waiting += keys;
                    if (miss != Miss::Give) {
                        if (was && miss == Miss::Duplicate) next[i].give(line, r);
                        else if (old[i].give(line, r) == was) return false;
                    }
                } else if (step < 6) {
                    if (end[i] == End::Restart) {
                        next[i].take(old[i]);
                        if (miss != Miss::Rollback) old[i].take(next[i]);
                        if (!old[i].returned() || next[i].returned()) return false;
                        if (miss != Miss::Transfer) next[i].take(old[i]);
                        if (old[i].returned() || next[i].give(line, r)) return false;
                    }
                    if (end[i] == End::Placed || end[i] == End::Restart) {
                        if (miss != Miss::Place)
                            (end[i] == End::Placed ? old[i] : next[i]).reclaim(line, r);
                        waiting -= keys;
                    }
                } else {
                    if (end[i] != End::Placed && end[i] != End::Restart) waiting -= keys;
                    if (miss != Miss::Retire)
                        (end[i] == End::Restart ? next[i] : old[i]).reclaim(line, r);
                    gross -= keys;
                }
                if (line.running(gross) != gross - waiting || line.keys != waiting) return false;
            }
        } while (std::next_permutation(order.begin(), order.end()));
    }
    std::printf("  W5: %u receipt orders, including restart, close, OOM and shutdown\n", orders);
    return orders == 7000;
}

int main() {
    check(receipts(Miss::None), "running sum differs from the receipts");
    for (auto miss : {Miss::Give, Miss::Duplicate, Miss::Place, Miss::Transfer, Miss::Rollback,
                      Miss::Retire})
        check(!receipts(miss), "a missed or repeated W5 step escaped detection");
    single_rules();
    nobody_starves();
    check(mixed_line(Omit::Nothing), "oldest eligible frame always goes first");
    for (Omit rule : {Omit::SkipBarred, Omit::Fifo, Omit::Unlink, Omit::ReadWake})
        check(!mixed_line(rule), "missing line rule escaped detection");
    finds_its_place();
    behind_a_flat_stretch();
    rests();
    shallow();
    if (problems) std::printf("%d PROBLEMS\n", problems);
    else std::puts("window model: OK");
    return problems != 0;
}
