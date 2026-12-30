#include <algorithm>
// Full load, with the production balancer: every worker passes without a pause, and each of its connections gets
// one turn in a pass (tests/v13_balance_model.cc has the closed loop in which workers wait for one another).
// Every connection sends its next batch when it has its reply. The owner work of a batch is spread
// over the shards by weight. All service times are noisy, and a worker takes a nap now and then, as a
// real one does at 98% load: `naps` of its passes end in one that lasts `nap_length` passes. What a
// worker does for itself drifts by a third and back within some hundred passes, as measured, and so
// does the price of its owner work: a worker that falls behind keeps more old versions, and every
// command gets dearer, by a twentieth on average, for seconds. The number of commands follows the
// shards, within 1 to 3%.
#include "src/core/pull.h"
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>
#include <string>
using namespace tomo;
using namespace tomo::pull;

static unsigned errors;
static void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    errors += !ok;
}
static constexpr double ms = 1e6;

// Paces: the balancer is called (false: the control, nobody moves anything).
template <bool Paces>
struct World {
    struct Plan { std::vector<unsigned> owner; std::vector<double> weight; std::vector<unsigned> connections; };
    unsigned n;
    Plan plan;
    Controller ctl;
    std::vector<Snapshot> s;
    std::vector<double> next, mean, carry;
    std::vector<double> rate;  // batches per ns, by worker
    std::mt19937_64 rng;
    double now = ms;
    uint64_t epoch = 0;
    double done_at = 0;
    Proposal flight{};
    bool open = false;
    unsigned moves = 0, offers = 0;
    std::vector<double> moved_at;
    double naps = 0, nap_length = 0.1;
    std::vector<double> drift, slow, all_begun;
    std::vector<double> commands;  // by shard, as the shards count them
    // ns of IO per batch, and of owner work per batch over all shards
    static constexpr double io_cost = 4000, owner_cost = 5000;

    World(Plan p, unsigned seed)
        : n(p.connections.size()), plan(std::move(p)), ctl(n, plan.owner.size()), s(n), next(n), mean(n),
          carry(n), rate(n), rng(seed), drift(n), slow(n), all_begun(n), commands(plan.owner.size()) {
        for (auto& v : s) v.shards.resize(plan.owner.size());
        std::normal_distribution<double> dearer(0, 0.05);
        for (auto& x : slow) x = dearer(rng);
        for (unsigned i = 0; i < n; ++i) {
            mean[i] = plan.connections[i] * (io_cost + owner_cost);
            next[i] = now + mean[i] * (1 + double(i) / n);
            s[i].stamp = uint64_t(now);
        }
    }
    uint64_t topology() const { return 0; }
    uint64_t route(unsigned id) const { return s[id].route; }

    unsigned owner(unsigned sid) const { return plan.owner[sid]; }
    uint64_t begun(unsigned sid) const { return uint64_t(commands[sid]); }
    // It moves on while somebody looks, a quarter of a microsecond with each reading.
    uint64_t clock() const { return uint64_t(now) + 250 * ++readings; }
    mutable uint64_t readings = 0;
    void wake(unsigned) {}
    void control(unsigned, uint64_t) {}
    uint64_t pace(unsigned id) const requires Paces { return uint64_t(mean[id]); }
    uint64_t connections(unsigned id) const { return plan.connections[id]; }
    bool install(const Proposal& p) {
        if (open) return false;
        ctl.begin(p, ++epoch);
        flight = p;
        open = true;
        done_at = now + 2 * ms;  // sealed for half of that, and it holds up 50 commands meanwhile
        return true;
    }
    double share(unsigned id) const {
        double x = 0;
        for (unsigned j = 0; j < plan.owner.size(); ++j) if (plan.owner[j] == id) x += plan.weight[j];
        return x;
    }
    // Runs on, and returns the shortest and the longest mean pass of the workers meanwhile. A single
    // pass says nothing: it swings by a fifth.
    std::pair<double, double> passes(double until) {
        std::vector<uint64_t> before;
        for (const auto& v : s) before.push_back(v.passes);
        const double from = now;
        run(until);
        double least = INFINITY, most = 0;
        for (unsigned i = 0; i < n; ++i) {
            const double mean = (now - from) / double(s[i].passes - before[i]);
            least = std::min(least, mean);
            most = std::max(most, mean);
        }
        return {least, most};
    }
    void run(double until) {
        std::normal_distribution<double> noise(1, 0.05);
        while (now < until) {
            const unsigned i = std::min_element(next.begin(), next.end()) - next.begin();
            const double length = next[i] - double(s[i].stamp);
            now = next[i];
            readings = 0;
            if (open && now >= done_at) {
                plan.owner[flight.sid] = flight.to;
                ++s[flight.from].route;
                ++s[flight.to].route;
                open = false;
                ++moves;
                moved_at.push_back(now);
                ctl.finish(epoch, true, uint64_t(now), uint64_t(50 * ms), uint64_t(done_at - ms));
            }
            // The pass just finished: its own part, and the owner work that came in meanwhile.
            rate[i] = plan.connections[i] / mean[i];
            const double total = std::accumulate(rate.begin(), rate.end(), 0.0);
            const double lumps = std::max(0.0, 1 + (noise(rng) - 1) * 4);
            auto& v = s[i];
            double work = 0;
            slow[i] = slow[i] * 0.9998 + (noise(rng) - 1) * 0.02;
            for (unsigned j = 0; j < plan.owner.size(); ++j) {
                if (plan.owner[j] != i) continue;
                const double batches = total * length * plan.weight[j];
                all_begun[i] += 8 * batches * lumps;
                commands[j] += 8 * batches * lumps;
                const double part = std::min(length, batches * owner_cost * std::exp(slow[i]) *
                                                         std::max(0.1, noise(rng)));
                work += part;
                v.shards[j].exact += uint64_t(part);
                v.owner_exact += uint64_t(part);
            }
            work = std::min(work, length);
            v.owner_ns += uint64_t(work) + plan.owner.size();
            v.starts = uint64_t(all_begun[i]);
            v.stamp = uint64_t(now);
            v.io_ns += uint64_t(length - work);
            v.idle = false;
            v.last_pass = uint64_t(length);
            ++v.passes;
            drift[i] = drift[i] * 0.995 + (noise(rng) - 1) * 0.4;
            const double own = plan.connections[i] * io_cost * std::max(0.1, noise(rng)) * std::exp(drift[i]);
            const double busy = std::min(0.97, total * owner_cost * std::exp(slow[i]) * share(i));
            const double pass = own / (1 - busy);
            mean[i] = mean[i] * 0.9 + pass * 0.1;
            if (Paces) ctl.pass(*this, i, v);
            if (std::uniform_real_distribution<double>(0, 1)(rng) < naps) {
                const double nap = pass * nap_length;
                ++v.generation;
                v.idle = true;
                if (Paces) ctl.pass(*this, i, v);
                if (Paces) ctl.idle(*this, i, v);
                v.stamp += uint64_t(nap);
                v.idle_ns += uint64_t(nap);
                next[i] = now + nap + pass;
            } else next[i] = now + pass;
        }
        offers = 0;
        for (unsigned i = 0; i < n; ++i) offers += ctl.counts(i).levels.load();
    }
    std::string sizes() const {
        std::string out;
        for (unsigned i = 0; i < n; ++i)
            out += (i ? "/" : "") + std::to_string(std::count(plan.owner.begin(), plan.owner.end(), i));
        return out;
    }
};

template <bool Paces>
static typename World<Paces>::Plan even(unsigned workers, unsigned per, unsigned connections) {
    typename World<Paces>::Plan p;
    const unsigned shards = workers * per;
    for (unsigned j = 0; j < shards; ++j) p.owner.push_back(j % workers);
    p.weight.assign(shards, 1.0 / shards);
    p.connections.assign(workers, connections);
    return p;
}

int main() {
    // A shard that moved for a passing reason comes back, once, and then nothing moves any more.
    for (unsigned seed = 1; seed <= 6; ++seed) {
        auto p = even<true>(4, 8, 32);
        p.owner[3] = 0;  // 9/8/8/7
        World<true> w(p, seed);
        if (seed > 3) w.naps = 0.2;  // as it is in a server: nobody is at work for long without a pause
        w.run(20000 * ms);
        const double at = w.moved_at.empty() ? -1 : w.moved_at[0] / ms;
        check(w.moves == 1 && w.sizes() == "8/8/8/8",
              std::string(w.naps ? "with naps: " : "") + "wrong move taken back after " +
                  std::to_string(at) + " ms, moves " + std::to_string(w.moves) + ", " + w.sizes());
    }
    // Several shards too many: no single move halves the difference, and it goes just as fast. Which gather agrees is
    // chance, so a single run says little about the time (40 runs: half of them within 0.5 s, the slowest 3 s).
    std::vector<double> third;
    unsigned level = 0;
    for (unsigned seed = 1; seed <= 9; ++seed) {
        auto p = even<true>(4, 8, 32);
        p.owner[1] = p.owner[5] = p.owner[9] = 0;  // 11/5/8/8
        World<true> w(p, seed);
        w.run(10000 * ms);
        level += w.sizes() == "8/8/8/8" && w.moves <= 4;
        third.push_back(w.moved_at.size() < 3 ? 1e9 : w.moved_at[2] / ms);
    }
    std::sort(third.begin(), third.end());
    check(level == third.size() && third[third.size() / 2] < 1000,
          "11/5/8/8: " + std::to_string(level) + " of " + std::to_string(third.size()) +
              " runs level in at most 4 moves; third move after " + std::to_string(third.front()) + " to " +
              std::to_string(third.back()) + " ms, median " + std::to_string(third[third.size() / 2]));
    {   // Without the balancer nobody corrects it.
        auto p = even<false>(4, 8, 32);
        p.owner[3] = 0;
        World<false> w(p, 1);
        w.run(3000 * ms);
        check(!w.moves && w.sizes() == "9/8/8/7", "control: stays wrong without the balancer, " + w.sizes());
    }
    // An even load never moves anything, whatever the noise, and the questions stay cheap.
    for (unsigned workers : {2u, 4u, 8u, 16u, 48u})
        for (unsigned per : {1u, 2u, 4u, 8u}) {
            if (workers * per > shard_seal::Word::kShards) continue;
            unsigned moves = 0, offers = 0;
            for (unsigned seed = 1; seed <= 3; ++seed) {
                World<true> w(even<true>(workers, per, 32), seed);
                if (seed == 3) w.naps = 0.2;
                w.run(2000 * ms);
                moves += w.moves;
                offers += w.offers;
            }
            check(!moves, std::to_string(workers) + " workers with " + std::to_string(per) +
                              " shards each: no move, " + std::to_string(offers / (6.0 * workers)) +
                              " questions per worker and second");
        }
    {   // Half idle. Relief is not only for workers without a pause, so the shard too many may leave here as well,
        // once. Nobody is woken for the comparing, and it takes next to nothing of anybody's time.
        auto p = even<true>(4, 8, 32);
        p.owner[3] = 0;
        World<true> w(p, 1);
        w.naps = 1;
        w.nap_length = 1;
        w.run(3000 * ms);
        uint64_t looking = 0;
        for (unsigned i = 0; i < 4; ++i) looking += w.ctl.counts(i).control_ns.load();
        const double part = double(looking) / (4 * 3000 * ms);
        check(w.moves <= 1 && (!w.moves || w.sizes() == "8/8/8/8") && part < 1.0 / 512,
              "half idle: " + std::to_string(w.moves) + " moves, " + w.sizes() + ", " + std::to_string(w.offers) +
                  " comparisons in 3 s, looking takes 1/" + std::to_string(unsigned(1 / part)) + " of the time");
    }
    {   // Counts that do not divide: 10 shards on 4 workers are as good as they get.
        World<true>::Plan p;
        for (unsigned j = 0; j < 10; ++j) p.owner.push_back(j % 4);
        p.weight.assign(10, 0.1);
        p.connections.assign(4, 32);
        World<true> w(p, 1);
        w.run(3000 * ms);
        check(!w.moves, "3/3/2/2 is left alone, " + w.sizes());
    }
    // Skewed shards: the longest pass gets shorter, and it comes to rest.
    for (unsigned seed = 1; seed <= 3; ++seed) {
        auto p = even<true>(8, 8, 32);
        double sum = 0;
        for (unsigned j = 0; j < p.weight.size(); ++j) sum += p.weight[j] = 1 / std::pow(1 + j, 0.7);
        for (auto& x : p.weight) x /= sum;
        World<true> w(p, seed);
        World<false> still({p.owner, p.weight, p.connections}, seed);
        w.run(2000 * ms);
        const unsigned early = w.moves;
        w.run(20000 * ms);
        still.run(20000 * ms);
        const unsigned late = w.moves;
        const auto [fast, slow] = w.passes(40000 * ms);
        const auto [quick, tardy] = still.passes(40000 * ms);
        // The first moves help most, and then there are ever fewer.
        check(early && slow < 0.75 * tardy && 4 * (w.moves - late) <= late,
              "skewed shards: longest pass " + std::to_string(tardy / 1e3) + " -> " +
                  std::to_string(slow / 1e3) + " us, shortest " + std::to_string(quick / 1e3) + " -> " +
                  std::to_string(fast / 1e3) + ", moves " + std::to_string(early) + " in 2 s, " +
                  std::to_string(late) + " in 20 s, " + std::to_string(w.moves) + " in 40 s, " + w.sizes());
    }
    {   // Uneven connections are not levelled with shards: the listener spreads connections.
        auto p = even<true>(4, 8, 24);
        p.connections[0] = 40;
        World<true> w(p, 1);
        w.run(4000 * ms);
        check(!w.moves, "uneven connections, even shards: " + w.sizes());
    }
    return errors != 0;
}
