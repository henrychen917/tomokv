// The share of the time between long work and everything else (src/core/time_share.h), in a small model world.
//
// The production class gets owners that take turns as the server's do, and a load that answers to the share as it was
// measured on a server with 16 workers (GET beside long reads, --reorder 1, one fixed share per run). The class sees
// nothing but its counters. What has to hold:
//  - it comes to a share whose product of both rates is within 3% of the best one, and stays there;
//  - where nothing is gained by it, the turns stay equal: where time is worth the same at every share, where long reads
//    lose more than the others gain, and where the clients ask for less than the server could do;
//  - a load that changes is followed, and after a pause the turns are equal again;
//  - medium reads are set aside unless the others get less done that way, and trying the other way costs little.
// Three controls have to fail: a search that measures while the answers to the last share are still on their way, one that
// does not count what long work loses, and one that does not hear how long medium reads wait.
#include "src/core/time_share.h"
#include <cstdio>
#include <string>
#include <vector>
using namespace tomo;

namespace {
constexpr double us = 1e3, ms = 1e6;
int errors = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    errors += !ok;
}
std::string num(double x, int digits = 2) {
    char text[32];
    std::snprintf(text, sizeof text, "%.*f", digits, x);
    return text;
}
struct Rng {
    uint64_t x;
    explicit Rng(uint64_t seed) : x(seed * 0x9E3779B97F4A7C15ull + 1) {}
    double unit() {
        uint64_t z = (x += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return double((z ^ (z >> 31)) >> 11) * 0x1p-53;
    }
    double around(double sd) { return std::max(0.05, 1 + sd * 1.7320508 * (unit() + unit() + unit() + unit() - 2)); }
};

// What a load does at a given share: commands of the others per ns, the part of the time that long work has, and how long a
// turn of both takes. Between the measured shares it goes in straight lines over log(share).
struct Point { double share, others, longs, cycle; };
struct Load {
    std::vector<Point> points;
    double lag;         // the time in which the clients' answers come round
    bool both = true;   // both kinds are there
    // If the long reads are medium ones: what the load does while they run with the others (`cycle`: one gather), and how
    // long one takes. The parts of the time are those of the reads alone, in both ways.
    Point mixed{0, 0, 0, 0};
    double read = 0;
    // For so long after a change the reads that were set aside before it still wait, and everything goes on as it was. If the
    // new ones run with the others by then, the others even look faster, because few new ones come, and their gathers are short.
    double wait = 5 * ms;
    Point at(double share) const {
        const auto& p = points;
        if (share <= p.front().share) return p.front();
        for (size_t i = 1; i < p.size(); ++i)
            if (share <= p[i].share) {
                const double t = std::log(share / p[i - 1].share) / std::log(p[i].share / p[i - 1].share);
                const auto mix = [&](double a, double b) { return a + (b - a) * t; };
                return {share, mix(p[i - 1].others, p[i].others), mix(p[i - 1].longs, p[i].longs), mix(p[i - 1].cycle, p[i].cycle)};
            }
        return p.back();
    }
    double product(double share) const { const auto p = at(share); return p.others * p.longs; }
    double best() const {
        double top = 0;
        for (double s = 1; s <= 32; s *= 1.01) top = std::max(top, product(s));
        return top;
    }
};
// GET beside BITCOUNT of 64 KB, on connections of their own: 1.95, 4.37, 6.24 .. million GETs per second. Passes of 410 us with
// equal turns, 47 us at the end.
const Load bitcount{{{1, 1.953, 0.798, 410 * us}, {2, 4.365, 0.541, 142 * us}, {3, 6.242, 0.375, 88 * us}, {4, 7.230, 0.292, 72 * us},
                     {6, 8.443, 0.191, 60 * us}, {8, 9.067, 0.140, 60 * us}, {12, 9.930, 0.088, 60 * us}, {32, 10.5, 0.033, 90 * us}}, 1 * ms};
// The same commands on the same connections: a connection waits for its long read, so nothing is gained behind 2.
const Load same{{{1, 4.323, 0.480, 300 * us}, {2, 4.350, 0.483, 220 * us}, {3, 4.045, 0.449, 100 * us}, {4, 3.878, 0.430, 80 * us}, {32, 3.7, 0.41, 80 * us}}, 1 * ms};
// GET beside LPOS over 100,000 elements: from half of the time on, the reads lose more than the GETs gain.
const Load lpos{{{1, 6.03, 0.5, 90 * us}, {2, 7.83, 0.333, 80 * us}, {3, 8.37, 0.25, 80 * us}, {4, 9.47, 0.2, 80 * us}, {32, 10.4, 0.03, 90 * us}}, 1 * ms};
// Time is worth the same at every share.
const Load linear = [] {
    Load load{{}, 1 * ms};
    for (double s = 1; s < 33; s *= 1.25) load.points.push_back({s, 10 * s / (1 + s), 1 / (1 + s), 100 * us});
    return load;
}();
// The clients send so many commands per second and no more, and there is time left.
const Load open{{{1, 2, 0.3, 200 * us}, {32, 2, 0.3, 200 * us}}, 1 * ms};

// The same with medium reads, measured: BITCOUNT of 64 KB with 16, 8, 4 and 32 workers (there the bitmaps fit into the
// caches as long as they are read all the time), LRANGE of 100 elements with 16. And clients of the others that send so
// many commands and no more: only their answer times differ.
const Load bitcount16 = [] { Load l = bitcount; l.mixed = {0, 1.12, 0.96, 120 * us}, l.read = 7 * us; return l; }();
const Load bitcount8{{{1, 1.68, 0.37, 200 * us}, {2, 2.4, 0.25, 140 * us}, {4, 3.2, 0.14, 100 * us}, {32, 4, 0.02, 100 * us}}, 1 * ms, true,
                     {0, 0.667, 0.56, 110 * us}, 7 * us};
const Load bitcount4{{{1, 1.10, 0.45, 200 * us}, {2, 1.4, 0.30, 140 * us}, {4, 1.7, 0.17, 100 * us}, {32, 2, 0.02, 100 * us}}, 1 * ms, true,
                     {0, 0.621, 0.80, 110 * us}, 5.6 * us};
const Load bitcount32{{{1, 6.25, 0.29, 100 * us}, {1.3, 7.04, 0.24, 90 * us}, {4, 9.5, 0.08, 80 * us}, {32, 11, 0.01, 80 * us}}, 1 * ms, true,
                      {0, 4.02, 0.65, 100 * us}, 7 * us};
const Load quiet{{{1, 2, 0.4, 100 * us}, {32, 2, 0.4, 100 * us}}, 1 * ms, true, {0, 2, 0.5, 100 * us}, 7 * us};
const Load lrange{{{1, 2.12, 0.18, 100 * us}, {2, 2.5, 0.12, 80 * us}, {4, 2.9, 0.07, 70 * us}, {32, 3.4, 0.01, 70 * us}}, 1 * ms, true,
                  {0, 2.9, 0.185, 40 * us}, 2.5 * us};

struct World {
    static constexpr unsigned owners = 16;
    TimeShare share{owners};
    Load load;
    Rng rng;
    double now = 1e9, answered;           // `answered`: the rate of the others as it is now
    double next[owners] = {}, reads[owners] = {};
    uint64_t passes[owners] = {};
    double asked = 0;                     // time in which medium reads ran the other way
    double sum_others = 0, sum_longs = 0, since = 0;
    bool hasty = false, blind = false, silent = false;  // the controls
    World(const Load& l, uint64_t seed) : load(l), rng(seed), answered(l.at(1).others) {
        for (auto& x : next) x = now + rng.unit() * 100 * us;
    }
    void run(double ns) {
        const double end = now + ns;
        while (true) {
            unsigned id = 0;
            for (unsigned i = 1; i < owners; ++i) if (next[i] < next[id]) id = i;
            if (next[id] > end) break;
            const double step = next[id] - now;
            now = next[id];
            const double part = share.part.load();
            const bool mixed = load.read && !share.apart.load();
            if (std::exchange(was_, mixed) != mixed) changed_ = now;
            const bool old = now - changed_ < load.wait;
            auto p = mixed != old && load.read ? load.mixed : load.at(part);
            if (mixed && old) p.others *= 1.15, p.cycle = 40 * us;
            answered += (p.others - answered) * -std::expm1(-step / load.lag);
            sum_others += answered * step, sum_longs += p.longs * step, since += step;
            total_ += answered * step / 1000 * rng.around(0.05);
            // One cycle of this owner: the others for a while, then long work.
            const double cycle = p.cycle * rng.around(0.3), longs = cycle / (1 + part);
            auto& mine = share.owner(id);
            if (load.read)
                for (reads[id] += p.longs * cycle / load.read * rng.around(0.1); reads[id] >= 1; --reads[id]) share.began(mine, true);
            asked += share.apart.load() != share.answer.load() ? step : 0;
            if (mixed) {
                next[id] = now + cycle;
                if (share.mixed(mine, load.both ? 32 : 0) && share.gathered(mine, uint64_t(now), ++passes[id])) end_phase(id);
                continue;
            }
            passes[id] += 1;
            if (load.read && !silent) share.waited(mine, uint64_t(load.wait * rng.around(0.2)));
            share.passed(mine, uint64_t(now), uint64_t(cycle - longs), load.both);
            const double had = std::max(0.0, p.longs * cycle * rng.around(0.1));
            if (share.served(mine, blind ? 1000 : uint64_t(had), load.both)) end_phase(id);
            next[id] = now + cycle;
        }
        now = end;
    }
    void end_phase(unsigned id) {
        TimeShare::Totals all;
        all.others = uint64_t(total_);
        for (unsigned i = 0; i < owners; ++i) {
            all.long_ns += share.owner(i).long_ns.load();
            all.both_ns += share.owner(i).both_ns.load();
            all.medium += share.owner(i).medium.load();
        }
        share.turn(uint64_t(now), all, share.owner(id).waited);
        if (hasty && share.part.load() != last_) {  // the control: what was sent before is counted for the new share
            last_ = share.part.load();
            share.turn(uint64_t(now) + 1, all, 0);
        }
    }
    void clear() { sum_others = sum_longs = since = 0; }
    double product() const { return sum_others / since * (sum_longs / since); }

private:
    double total_ = 0, changed_ = -1e12;
    bool was_ = false;
    float last_ = 1;
};

void settles(const char* name, const Load& load, double low, double high, double within) {
    double worst = 1, least = 99, most = 0;
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        World world(load, seed);
        world.run(1000 * ms);
        for (int i = 0; i < 20; ++i) {
            world.clear();
            world.run(100 * ms);
            worst = std::min(worst, world.product() / load.best());
            least = std::min(least, double(world.share.found)), most = std::max(most, double(world.share.found));
        }
    }
    check(worst >= within && least >= low && most <= high, std::string(name) + ": the others get " + num(least) + " to " + num(most) +
          " times the time of long work after 1 s, and in every tenth of a second at least " + num(100 * worst, 1) + "% of the best product");
}
// Medium reads: the answer, and what the way that the server takes brings in all, against the better one of the two.
void answers(const char* name, const Load& load, bool apart) {
    bool right = true;
    double worst = 1, tried = 0;
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        World world(load, seed);
        world.run(1000 * ms);
        world.clear(), world.asked = 0;
        for (int i = 0; i < 40; ++i) world.run(100 * ms), right &= world.share.answer.load() == apart;
        const double other = load.mixed.others * load.mixed.longs;
        worst = std::min(worst, world.product() / (apart ? load.best() : other));
        tried = std::max(tried, world.asked / (4000 * ms));
    }
    check(right && worst > 0.93 && tried < 0.04, std::string(name) + (apart ? ": set aside" : ": they run with the others") + ", with at least " +
          num(100 * worst, 1) + "% of the best product; the other way was tried in " + num(100 * tried, 1) + "% of the time at most");
}
}  // namespace

int main() {
    settles("GET beside BITCOUNT", bitcount, 1.6, 3.6, 0.93);
    settles("on the same connections", same, 1, 2.4, 0.95);
    settles("GET beside LPOS", lpos, 1, 1.5, 0.93);
    settles("time is worth the same at every share", linear, 1, 1.8, 0.93);
    settles("clients that ask for less than there is", open, 1, 2.5, 0.99);
    answers("BITCOUNT, 16 workers", bitcount16, true);
    answers("BITCOUNT, 8 workers", bitcount8, true);
    answers("BITCOUNT, 4 workers", bitcount4, true);
    answers("BITCOUNT, 32 workers", bitcount32, true);
    answers("others that ask for less than there is", quiet, true);
    answers("LRANGE of 100 elements", lrange, false);
    {
        // One load after the other.
        double slowest = 0;
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            World world(lrange, seed);
            world.run(1000 * ms);
            for (int i = 0; i < 6; ++i) {
                const bool apart = !(i & 1);
                world.load = apart ? bitcount16 : lrange;
                double took = 0;
                while (world.share.answer.load() != apart && took < 9000) world.run(10 * ms), took += 10;
                slowest = std::max(slowest, took);
                world.run(300 * ms);
            }
        }
        check(slowest <= 2500, "from LRANGE to BITCOUNT and back: another answer after " + num(slowest, 0) + " ms at most");
    }
    {
        // How long it takes from equal turns to 95% of the best product, and one load after the other.
        double slowest = 0;
        bool follows = true;
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            World world(bitcount, seed);
            double took = 0;
            do { world.clear(); world.run(20 * ms); took += 20; } while (world.product() < 0.95 * bitcount.best() && took < 5000);
            slowest = std::max(slowest, took);
            world.run(500 * ms);
            world.load = lpos, world.run(1000 * ms);
            follows &= world.share.found < 1.6;
            world.load = bitcount, world.run(1000 * ms);
            follows &= world.share.found > 1.6;
            world.load.both = false, world.run(200 * ms);  // nobody waits for long work any more
            world.load.both = true, world.run(30 * ms);
        }
        check(slowest <= 600 && follows, "from equal turns to 95% of the best product in at most " + num(slowest, 0) + " ms; another load is followed within 1 s");
    }
    {
        // A pause: the first owner that has its turns afterwards finds a phase in which little happened, and the turns are equal.
        World world(bitcount, 7);
        world.run(1000 * ms);
        const double before = world.share.found;
        for (auto& x : world.next) x += 5000 * ms;
        world.run(5000 * ms);
        const double then = world.share.part;
        world.run(5 * ms + TimeShare::turns * bitcount.at(before).cycle);
        check(before > 1.6 && then > 1 && world.share.found == 1, "a pause of 5 s: from " + num(before) + " back to equal turns after the first " +
              std::to_string(TimeShare::turns) + " turns");
    }
    {
        // The controls. Without the pause after a change the slow answers speak for the lower share; without the loss of long work
        // the others get everything.
        double hasty = 0, blind = 0, proper = 0;
        for (uint64_t seed = 1; seed <= 20; ++seed) {
            Load slow = bitcount;
            slow.lag = 6 * ms;
            World a(slow, seed), b(bitcount, seed), c(slow, seed);
            a.hasty = true, b.blind = true;
            for (World* x : {&a, &b, &c}) x->run(2000 * ms);
            hasty += a.share.found / 20, blind += b.share.found / 20, proper += c.share.found / 20;
        }
        check(hasty < 0.8 * proper, "CONTROL measuring at once: " + num(hasty) + " instead of " + num(proper) + " with clients that take 6 ms");
        unsigned wrong[2] = {};
        for (uint64_t seed = 1; seed <= 20; ++seed)
            for (bool silent : {false, true}) {
                Load slow = bitcount16;
                slow.wait = 10 * ms;
                World world(slow, seed);
                world.silent = silent;
                for (int i = 0; i < 200; ++i) world.run(10 * ms), wrong[silent] += !world.share.answer.load();
            }
        check(!wrong[0] && wrong[1] > 400, "CONTROL nobody tells how long medium reads wait: the wrong answer in " + num(wrong[1] / 40.0, 1) +
              "% of the time instead of " + num(wrong[0] / 40.0, 1) + "% where they wait 10 ms");
        check(blind > 10, "CONTROL what long work loses is not counted: the others get " + num(blind) + " times its time");
    }
    return errors != 0;
}
