// The balancer in a closed loop: a model world that drives the production Controller (src/core/pull.h).
//
// What tests/v13_level_unit.cc leaves out and a real server has:
//  - Connections are closed loops. A connection sends its next batch when the reply to the last one is back, and a
//    reply needs every owner that the batch named. So everybody waits for the slowest owner, a worker that waits is
//    idle, and its idle time is nothing that it could spare.
//  - Commands arrive in batches of the pipeline depth (1, 16, 32), and a worker serves in a pass what has arrived:
//    it reads and parses the batches of its own connections, executes what all connections sent for its shards,
//    and writes the replies that are complete.
//  - A worker with nothing to do sleeps until something arrives, and takes a moment to wake. Now and then one is held
//    up in the middle of a pass. The speed of a worker swings slowly (a busy neighbour on its core), and the price of
//    its owner work swings by itself: a worker that falls behind pays up to 15% more per command, for seconds.
//  - The accounts are the real ones' picture: a gather that names one shard is timed exactly, in a mixed one a
//    start in 32 is timed, and nothing else is known about the time of a single shard.
//  - A shard's move takes two rounds over all workers; in the second, batches that name the shard stay unread. A
//    connection moves when its reply is out, and its next batch is read by the new worker.
//
// Built twice (tests/v13_balance.mk). Against the tree every check has to pass. Against the pull.h of commit
// 6441c827c4 (tests/v13_balance_base_pull.h, -DBALANCE_BASE) the old rules have to show their failures here, or
// the model proves nothing about the new one:
//  (i)   an even load: the old comparison of two busy workers, asked over a few ms as the cadence experiment asked
//        it, says "move a shard" again and again. REPRODUCED (short_comparisons).
//  (ii)  BAL.2, a worker's idle wait draws a shard to it. NOT reproduced by this model: its workers either pause after
//        every pass or have no pause at all, and the old idle pull needs a giver without a pause beside a taker that
//        waits for it for some ms. On the server it is reproduced (v13-audit/tests/balance/t08, uniform --shards 2 and
//        hotmix, before and after this change).
//  (iii) the hot worker keeps its other shards. REPRODUCED (hot_worker).
// The base arm ends with "CONTROL OK" only if (i) and (iii) fail there.
#ifdef BALANCE_BASE
#include "tests/v13_balance_base_pull.h"
#else
#include "src/core/pull.h"
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <set>
#include <string>
#include <vector>
using namespace tomo;
using namespace tomo::pull;

namespace {
constexpr double us = 1e3, ms = 1e6, sec = 1e9, never = 1e300;
constexpr unsigned nobody = UINT32_MAX;

struct Rng {
    uint64_t x;
    explicit Rng(uint64_t seed) : x(seed * 0x9E3779B97F4A7C15ull + 0x1234567) {}
    uint64_t next() {
        uint64_t z = (x += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double unit() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
    unsigned below(unsigned n) { return unsigned((uint64_t(uint32_t(next())) * n) >> 32); }
    // About normal, mean 0 and deviation 1: four dice.
    double normal() { return (unit() + unit() + unit() + unit() - 2) * 1.7320508; }
    double around(double sd) { return std::max(0.2, 1 + sd * normal()); }
};

struct Setup {
    unsigned workers = 2, per = 8;   // shards per worker at boot, dealt round-robin like the server does
    unsigned connections = 24;       // per worker
    unsigned depth = 16;
    double think = 20 * us;          // the client's turn-around, and so much again per 32 commands
    std::vector<std::pair<unsigned, double>> hot;  // shards that hold a hot key, and its part of all commands
    std::vector<unsigned> owner;     // a placement other than round-robin
    std::vector<double> dear;        // per shard: what a command costs there, in commands of the others
    std::vector<double> core;        // per worker: how much longer everything takes on its core (1: like the others)
    bool kinds = true;               // whether the server can read which cores are of one kind
    double speed = 0.08;             // how far a worker's speed swings (log, standard deviation) ...
    double speed_time = 300 * ms;    // ... and how long a swing lasts
    double behind = 0.05;            // the same for the price of its owner work alone ("falls behind")
    double behind_time = 1000 * ms;
    double stalls = 0.001;           // part of the passes in which the worker is held up for about a pass of 200 us
    // A neighbour that takes a part of one worker's core for a while: so many times slower, from .. until.
    unsigned slow = UINT32_MAX;
    double slow_by = 2, slow_from = 0, slow_until = 0;
    bool balance = true;             // false: the controller is never called
    bool clients = false;            // client-lb 1
    unsigned seed = 1;
    struct { double pass = 2500, batch = 1500, parse = 250, reply = 150, exec = 500; } costs;
    std::vector<double> weights;     // per shard: its part of all commands, instead of `hot`
    // Over a network card: for each worker its connections at the start, and at whose core the packets of each arrive. That is its
    // home. Served by another worker, a request costs a quarter more there, and as much again on the core at home (accept_place.h).
    std::vector<std::vector<unsigned>> homes;
    bool told = true;                // the controller can ask who has a home
};

// One simulated server. Every time is in ns.
struct World {
    // What the work costs on a worker of speed 1.
    double pass_cost, batch_cost, parse_cost, reply_cost, exec_cost;
    static constexpr double wake_cost = 5 * us;

    struct Part { double at; uint32_t batch; uint16_t shard, count; };
    // One command of any length (a script, KEYS), outside of the closed loops. It is the timed one of its gather.
    struct Command { double at; unsigned shard; double cost; };
    struct Batch { uint32_t connection, io; uint16_t left, commands; };
    struct Worker {
        Snapshot s;
        std::vector<Part> inbox, turn;
        std::vector<Command> commands;
        std::vector<std::pair<double, uint32_t>> arrivals, completions;
        std::vector<uint32_t> replies;
        double at = never;        // its next event
        double begun = 0, length = 0, owner_time = 0;
        bool running = false, parked = true;
        double speed = 0, behind = 0;
        double packets = 0;       // of connections at home here that others serve
        unsigned connections = 0;
        uint64_t executed = 0, parsed = 0;
        // The account's sampling: one start in a gather of 32, at a place drawn for each gather.
        unsigned block = 0, pick = 0;
        // The pace as the server publishes it: time awake per pass, over the last gather of passes.
        uint64_t awake = 0, paced_from = 0, pace = 0;
        unsigned paced = 0;
        // For the report.
        uint64_t passes = 0, busy = 0, longest = 0, replied = 0;
    };
    struct Move {
        Proposal p{};
        bool open = false, sealed = false;
        double began = 0, sealed_at = 0;
        std::vector<char> answered;
        std::vector<uint32_t> leaving;  // connections on their way
    };
    struct Moved { double at; unsigned sid, from, to; bool done; unsigned connections; };

    Setup cfg;
    unsigned n, shards;
    Controller ctl;
    std::vector<Worker> w;
    std::vector<unsigned> owner_of, home;
    std::vector<uint64_t> commands_of;   // per shard, as the shard counts them
    std::vector<double> cdf;             // which shard a command names
    std::vector<Batch> batches;
    std::vector<uint32_t> spare;
    // Connections: where each is served, how many commands it has sent, and where it is going.
    std::vector<unsigned> io_of, going, home_of;
    std::vector<uint64_t> sent;
    std::vector<char> flying;            // its batch is read and not answered yet
    std::vector<char> gone;              // it is closed, or will be once its reply is out
    bool silent = false;                 // nobody sends a next batch
    std::set<std::pair<double, unsigned>> agenda;
    std::vector<unsigned> wakes;
    Rng rng;
    double now = 0;
    uint64_t epoch = 0, held = 0, holds = 0, shape = 0;  // held: ns that unread batches waited; holds: how often
    Move move;
    std::vector<Moved> moved;
    unsigned fail = 0;             // so many of the next shard moves are given up at the end of their seal
    uint64_t replied = 0;

    explicit World(const Setup& c)
        : pass_cost(c.costs.pass), batch_cost(c.costs.batch), parse_cost(c.costs.parse), reply_cost(c.costs.reply),
          exec_cost(c.costs.exec), cfg(c), n(c.workers), shards(c.owner.empty() ? c.workers * c.per : unsigned(c.owner.size())),
          ctl(n, shards, c.clients), w(n), owner_of(shards), commands_of(shards), cdf(shards), rng(c.seed) {
        for (unsigned j = 0; j < shards; ++j) owner_of[j] = c.owner.empty() ? j % n : c.owner[j];
        home = owner_of;
        aim(c.hot);
        if (!c.weights.empty()) std::partial_sum(c.weights.begin(), c.weights.end(), cdf.begin());
        for (unsigned i = 0; i < n; ++i) {
            auto& v = w[i];
            v.s.shards.resize(shards);
            v.s.stamp = 1;
            const unsigned many = c.homes.empty() ? c.connections : unsigned(c.homes[i].size());
            v.connections = many;
            v.speed = c.speed * rng.normal();
            v.behind = c.behind * rng.normal();
            v.pick = rng.below(rounds::width);
            // Every connection sends its first batch within the first ms.
            for (unsigned k = 0; k < many; ++k) {
                const uint32_t id = uint32_t(io_of.size());
                io_of.push_back(i);
                home_of.push_back(c.homes.empty() ? nobody : c.homes[i][k]);
                going.push_back(nobody);
                sent.push_back(0);
                flying.push_back(0);
                gone.push_back(0);
                arrive(i, 1 + rng.unit() * ms, id);
            }
        }
    }

    // What the commands name from now on: so much of them each of these shards, and the rest all shards alike.
    void aim(const std::vector<std::pair<unsigned, double>>& hot) {
        double rest = 1;
        std::vector<double> weight(shards, 0);
        for (auto [sid, part] : hot) { weight[sid] += part; rest -= part; }
        for (auto& x : weight) x += rest / shards;
        std::partial_sum(weight.begin(), weight.end(), cdf.begin());
    }
    // From now on the clients think for so long, and whoever is thinking has thought enough.
    void pace_of_clients(double think) {
        cfg.think = think;
        for (unsigned i = 0; i < n; ++i)
            for (auto& [when, connection] : w[i].arrivals) {
                when = std::min(when, now + rng.unit() * ms);
                stir(i, when);
            }
    }

    // ---- what the controller asks of its host ----
    uint64_t topology() const { return shape; }
    uint64_t route(unsigned id) const { return w[id].s.route; }
    unsigned owner(unsigned sid) const { return owner_of[sid]; }
    // It moves on while somebody looks, a quarter of a microsecond with each reading.
    // Nor is another worker's line free: it has to come over from that core.
    uint64_t clock() const { return uint64_t(now) + 250 * ++readings + 450 * lines; }
    mutable uint64_t readings = 0, lines = 0;
    void wake(unsigned id) { wakes.push_back(id); }
    void control(unsigned, uint64_t) {}
    uint64_t pace(unsigned id) const { return w[id].pace; }
    uint64_t connections(unsigned id) const { return w[id].connections; }
    bool sleeps(unsigned id) const { return w[id].parked && !w[id].running; }
    bool parked(unsigned id) const { ++lines; return sleeps(id); }  // asked with each reading of a line
    uint64_t begun(unsigned sid) const { return commands_of[sid]; }
    uint64_t parsed(unsigned id) const { return w[id].parsed; }
    unsigned kind(unsigned id) const { return cfg.kinds && !cfg.core.empty() && cfg.core[id] != cfg.core[0]; }
    bool install(const Proposal& p) {
        if (move.open) return false;
#ifdef BALANCE_BASE
        ctl.begin(p, ++epoch, holds);
#else
        ctl.begin(p, ++epoch, held);
#endif
        move = {p, true, false, now, 0, std::vector<char>(n, 0), {}};
        // A move wakes everybody, and a sleeper answers at once.
        for (unsigned i = 0; i < n; ++i) move.answered[i] = sleeps(i);
        return true;
    }
#ifndef BALANCE_BASE
    void census(unsigned id, std::vector<Census>& out) const {
        out.clear();
        for (uint32_t c = 0; c < io_of.size(); ++c)
            if (io_of[c] == id && going[c] == nobody) out.push_back({uint64_t(c) + 1, sent[c]});
    }
    bool at_home(unsigned id, const Connections::Item& row) const { return cfg.told && home_of[row.id - 1] == id; }
    bool homed(const Connections::Item& row) const { return cfg.told && home_of[row.id - 1] != nobody; }
    unsigned roaming(unsigned id) const { return cfg.told && !cfg.homes.empty() ? 0 : w[id].connections; }
    // The taker reserves the room. Each connection leaves when its reply is out; one that is between two
    // batches leaves at once.
    bool install_clients(const Proposal& p, const Connections& bid) {
        if (move.open || !p.count || p.count > bid.order.size()) return false;
        ctl.begin(p, ++epoch, held);
        move = {p, true, false, now, now, std::vector<char>(n, 0), {}};
        for (unsigned k = 0; k < p.count; ++k) {
            const uint32_t c = uint32_t(bid.order[k].id - 1);
            if (io_of[c] != p.from || going[c] != nobody) continue;
            going[c] = p.to;
            move.leaving.push_back(c);
            if (!flying[c]) depart(c);
        }
        landed();
        return true;
    }
#endif
#ifndef BALANCE_BASE
    // A new connection: the worker with the least work (accept_place.h). No worker is its home here. An idle one asks for nothing.
    unsigned connect(bool idle = false) {
        std::array<double, shard_seal::Word::kWorkers> more{};
        // Any worker's listener may have it.
        ctl.burdens(*this, rng.below(n), uint64_t(now), more);
        const auto work = [&](unsigned i) { return double(w[i].connections) + more[i]; };
        unsigned best = 0;
        for (unsigned i = 1; i < n; ++i)
            if (work(i) < work(best)) best = i;
        const uint32_t id = uint32_t(io_of.size());
        io_of.push_back(best);
        home_of.push_back(nobody);
        going.push_back(nobody);
        sent.push_back(0);
        flying.push_back(0);
        gone.push_back(0);
        ++w[best].connections;
        if (!idle) arrive(best, now + rng.unit() * ms, id);
        return best;
    }
#endif
    void close(uint32_t c) {
        if (gone[c]) return;
        gone[c] = 1;
        if (flying[c]) return;  // when its reply is out
        std::erase_if(w[io_of[c]].arrivals, [&](const auto& a) { return a.second == c; });
        forget(c);
    }
    void forget(uint32_t c) {
        --w[io_of[c]].connections;
        if (going[c] != nobody) std::erase(move.leaving, c);
        io_of[c] = going[c] = nobody;
    }
    // A connection changes its worker: what it has sent and nobody has read goes along.
    void depart(uint32_t c) {
        const unsigned from = io_of[c], to = going[c];
        going[c] = nobody;
        io_of[c] = to;
        --w[from].connections;
        ++w[to].connections;
        ++w[from].s.route;
        ++w[to].s.route;
        auto& list = w[from].arrivals;
        for (size_t a = 0; a < list.size(); ++a)
            if (list[a].second == c) {
                arrive(to, std::max(list[a].first, now), c);
                list.erase(list.begin() + a);
                break;
            }
        std::erase(move.leaving, c);
    }
    void landed() {
        if (!move.open || !move.p.client || !move.leaving.empty()) return;
        move.open = false;
        moved.push_back({now, nobody, move.p.from, move.p.to, true, move.p.count});
        finish(true);
    }

    // ---- the agenda ----
    void at(unsigned i, double when) {
        auto& v = w[i];
        if (v.at == when) return;
        if (v.at != never) agenda.erase({v.at, i});
        v.at = when;
        if (when != never) agenda.insert({when, i});
    }
    // Something arrived for a worker. One that sleeps wakes for it.
    void stir(unsigned i, double stamp) {
        auto& v = w[i];
        if (v.running) return;  // it looks at the end of its pass
        at(i, std::min(v.at, std::max(now, stamp + wake_cost)));
    }
    void arrive(unsigned i, double when, uint32_t connection) {
        w[i].arrivals.push_back({when, connection});
        stir(i, when);
    }
    double dear(unsigned sid) const { return cfg.dear.empty() ? 1 : cfg.dear[sid]; }
    void command(unsigned sid, double cost) {
        const unsigned i = owner_of[sid];
        w[i].commands.push_back({now, sid, cost});
        stir(i, now);
    }

    // A pass begins: the worker takes what has arrived, and what it does with it takes `length`.
    void begin(unsigned i) {
        auto& v = w[i];
        const double t = now;
        if (v.parked) {  // the sleep ends here, and nobody is told
            v.s.idle_ns += uint64_t(t) - v.s.stamp;
            v.s.stamp = uint64_t(t);
            v.parked = false;
        }
        v.running = true;
        v.begun = t;
        // Its speed and the price of its owner work drift on.
        const double last = std::max(1.0, v.length);
        auto drift = [&](double& x, double sd, double time) {
            if (sd <= 0) { x = 0; return; }
            const double keep = std::exp(-last / time);
            x = x * keep + sd * std::sqrt(1 - keep * keep) * rng.normal();
        };
        drift(v.speed, cfg.speed, cfg.speed_time);
        drift(v.behind, cfg.behind, cfg.behind_time);
        const double pace = (cfg.core.empty() ? 1 : cfg.core[i]) * std::exp(v.speed) * (i == cfg.slow && t >= cfg.slow_from && t < cfg.slow_until ? cfg.slow_by : 1);
        double spent = pass_cost * pace * rng.around(0.1) + std::exchange(v.packets,0) * pace;
        if (rng.unit() < cfg.stalls) spent += 200 * us * rng.unit() * 2;
        // Read and parse the batches that have arrived, as many commands as a pass may post (a gather for each
        // worker, as in the server), and one batch in any case. One that names a sealed shard stays unread.
        v.turn.clear();
        size_t keep = 0;
        unsigned allowance = n * rounds::width;
        bool read_one = false;
        for (size_t a = 0; a < v.arrivals.size(); ++a) {
            const auto [when, connection] = v.arrivals[a];
            if (when > t || (read_one && allowance < cfg.depth)) { v.arrivals[keep++] = v.arrivals[a]; continue; }
            // The shards are in the frame: the same draw each time the batch is looked at.
            uint16_t counts_sid[64], counts_n[64];
            unsigned kinds = 0;
            Rng peek(uint64_t(connection) << 24 ^ sent[connection]);
            bool sealed = false;
            for (unsigned c = 0; c < cfg.depth; ++c) {
                const unsigned sid = unsigned(std::lower_bound(cdf.begin(), cdf.end(), peek.unit() * cdf.back()) -
                                              cdf.begin());
                unsigned k = 0;
                while (k < kinds && counts_sid[k] != sid) ++k;
                if (k == kinds) { counts_sid[kinds] = uint16_t(sid); counts_n[kinds++] = 0; }
                ++counts_n[k];
                sealed |= move.open && move.sealed && !move.p.client && sid == move.p.sid;
            }
            if (sealed) {
                held += std::max<uint64_t>(1, v.s.last_pass);  // it waits for this worker's next pass
                ++holds;
                v.arrivals[keep++] = v.arrivals[a];
                continue;
            }
            read_one = true;
            allowance -= std::min(allowance, cfg.depth);
            const bool away = home_of[connection] != nobody && home_of[connection] != i;
            const double reading = batch_cost + parse_cost * cfg.depth;
            spent += reading * (away ? 1.25 : 1) * pace * rng.around(0.1);
            if (away) w[home_of[connection]].packets += reading / 4;
            sent[connection] += cfg.depth;
            v.parsed += cfg.depth;
            flying[connection] = 1;
            uint32_t id;
            if (spare.empty()) { id = uint32_t(batches.size()); batches.push_back({}); }
            else { id = spare.back(); spare.pop_back(); }
            unsigned owners = 0;
            uint64_t seen = 0, seen_high = 0;
            for (unsigned k = 0; k < kinds; ++k) {
                const unsigned to = owner_of[counts_sid[k]];
                auto& bit = to < 64 ? seen : seen_high;
                if (!(bit >> (to % 64) & 1)) { bit |= uint64_t{1} << (to % 64); ++owners; }
            }
            batches[id] = {connection, i, uint16_t(kinds), uint16_t(cfg.depth)};
            (void)owners;
            for (unsigned k = 0; k < kinds; ++k) {
                const unsigned to = owner_of[counts_sid[k]];
                const Part part{t + spent, id, counts_sid[k], counts_n[k]};
                if (to == i) v.turn.push_back(part);
                else { w[to].inbox.push_back(part); stir(to, part.at); }
            }
        }
        v.arrivals.resize(keep);
        // The owner turn: everything that others had posted by the time the pass began, and its own.
        keep = 0;
        for (size_t a = 0; a < v.inbox.size(); ++a) {
            if (v.inbox[a].at > t) v.inbox[keep++] = v.inbox[a];
            else v.turn.push_back(v.inbox[a]);
        }
        v.inbox.resize(keep);
        const double price = exec_cost * pace * std::exp(v.behind);
        double owner_time = 0;
        // A gather: up to 32 starts. One shard: timed as a whole. Mixed: the picked start alone is timed.
        unsigned filled = 0, first = 0;
        bool mixed = false;
        double gather = 0, sampled[2];
        unsigned sampled_sid[2], samples = 0;
        auto close = [&] {
            if (!filled) return;
            auto& s = v.s;
            if (!mixed) {
                s.shards[first].exact += uint64_t(gather);
                s.owner_exact += uint64_t(gather);
            } else {
                s.owner_mixed += uint64_t(gather);
                for (unsigned k = 0; k < samples; ++k) {
                    auto& row = s.shards[sampled_sid[k]];
                    row.sample += uint64_t(sampled[k]);
                    ++row.hits;
                    s.owner_sample += uint64_t(sampled[k]);
                }
            }
            owner_time += gather;
            filled = samples = 0;
            mixed = false;
            gather = 0;
        };
        std::vector<uint32_t>& done = scratch;
        done.clear();
        for (const auto& c : v.commands) {
            if (!filled) first = c.shard;
            mixed |= c.shard != first;
            gather += c.cost;
            sampled[samples] = c.cost;
            sampled_sid[samples++] = c.shard;
            ++filled;
            ++v.executed;
            ++v.parsed;
            ++commands_of[c.shard];
            if (samples == 2) close();
        }
        v.commands.clear();
        for (const auto& part : v.turn) {
            // A part that was posted for a shard which has left since goes on to its owner.
            if (owner_of[part.shard] != i) {
                w[owner_of[part.shard]].inbox.push_back({t + spent + owner_time, part.batch, part.shard, part.count});
                stir(owner_of[part.shard], t + spent + owner_time);
                continue;
            }
            for (unsigned c = 0; c < part.count; ++c) {
                const double cost = price * dear(part.shard) * rng.around(0.3);
                if (!filled) first = part.shard;
                mixed |= part.shard != first;
                gather += cost;
                if (v.block == v.pick && samples < 2) { sampled[samples] = cost; sampled_sid[samples++] = part.shard; }
                if (++v.block == rounds::width) { v.block = 0; v.pick = rng.below(rounds::width); }
                if (++filled == rounds::width) close();
            }
            v.executed += part.count;
            commands_of[part.shard] += part.count;
            auto& b = batches[part.batch];
            if (!--b.left) {
                const double when = t + spent + owner_time + gather;
                if (b.io == i) done.push_back(part.batch);
                else { w[b.io].completions.push_back({when, part.batch}); stir(b.io, when); }
            }
        }
        close();
        spent += owner_time;
        // Replies: to the batches that were complete when the pass began, and to those it completed itself.
        keep = 0;
        for (size_t a = 0; a < v.completions.size(); ++a) {
            if (v.completions[a].first > t) v.completions[keep++] = v.completions[a];
            else done.push_back(v.completions[a].second);
        }
        v.completions.resize(keep);
        v.replies.clear();
        for (uint32_t id : done) {
            spent += (batch_cost + reply_cost * batches[id].commands) * pace * rng.around(0.1);
            v.replies.push_back(batches[id].connection);
            v.replied += batches[id].commands;
            replied += batches[id].commands;
            spare.push_back(id);
        }
        v.length = spent;
        v.owner_time = owner_time;
        at(i, t + spent);
    }

    // A pass ends: the replies leave, the account closes the pass, and the balancer has its turn.
    void end(unsigned i) {
        auto& v = w[i];
        auto& s = v.s;
        v.running = false;
        for (uint32_t connection : v.replies) {
            // The client's turn-around is uneven (its own scheduling, the network stack): now short, now long.
            const double think = cfg.think * (1 + cfg.depth / 32.0) * -std::log(1 - rng.unit() * 0.999);
            flying[connection] = 0;
            if (gone[connection]) { forget(connection); continue; }
            if (!silent) v.arrivals.push_back({now + think, connection});
            if (going[connection] != nobody) depart(connection);
        }
        const uint64_t length = uint64_t(now) - s.stamp;
        const uint64_t work = std::min<uint64_t>(length, uint64_t(v.owner_time));
        s.stamp = uint64_t(now);
        s.idle = false;
        ++s.passes;
        s.owner_ns += work;
        s.io_ns += length - work;
        s.starts = v.executed;
        s.last_pass = length;
        s.longest = std::max(s.longest, length);
#ifdef BALANCE_BASE
        s.continuous += length;
        const uint64_t price = ctl.threshold(i).load();
        const uint64_t cost = price ? price : unmeasured(s.last_pass);
        s.saturated = cost && s.continuous >= cost;
#endif
        // Never more attributed than there was: the account would call itself invalid.
        if (s.owner_exact > s.owner_ns) s.owner_exact = s.owner_ns;
        if (s.owner_mixed > s.owner_ns - s.owner_exact) s.owner_mixed = s.owner_ns - s.owner_exact;
        ++v.passes;
        v.busy += length;
        v.longest = std::max(v.longest, length);
        v.awake += length;
        if (!v.paced_from) v.paced_from = v.awake;
        else if (++v.paced == rounds::width) {
            v.pace = (v.awake - v.paced_from) / rounds::width;
            v.paced_from = v.awake;
            v.paced = 0;
        }
        landed();
        if (cfg.balance) ctl.pass(*this, i, s);
        answer(i);
        // More to do? Then the next pass follows. Else it sleeps until something arrives.
        double next = never;
        for (const auto& a : v.arrivals) next = std::min(next, a.first);
        for (const auto& a : v.inbox) next = std::min(next, a.at);
        for (const auto& a : v.completions) next = std::min(next, a.first);
        if (!v.commands.empty()) next = now;
        if (next <= now) { at(i, now); return; }
        s.idle = true;
#ifdef BALANCE_BASE
        s.saturated = false;
        s.continuous = 0;
#endif
        ++s.generation;
        s.previous_longest = s.longest;
        s.longest = 0;
        v.parked = true;
        if (cfg.balance) {
            ctl.pass(*this, i, s);
            ctl.idle(*this, i, s);
        }
        if (move.open) answer(i);
        at(i, next == never ? never : next + wake_cost);
    }

    // The move of a shard: a round in which everybody answers at the end of a pass, then the seal, the same again.
    void answer(unsigned i) {
        if (!move.open || move.p.client) return;
        move.answered[i] = 1;
        if (i != move.p.from && !sleeps(move.p.from)) return;
        for (unsigned k = 0; k < n; ++k)
            if (k != move.p.from && !move.answered[k]) return;
        if (!move.sealed) {
            move.sealed = true;
            move.sealed_at = now;
            for (unsigned k = 0; k < n; ++k) move.answered[k] = sleeps(k);
            return;
        }
        const auto p = move.p;
        const bool done = !fail;
        if (fail) --fail;
        move.open = false;
        if (done) {
            owner_of[p.sid] = p.to;
            ++w[p.from].s.route;
            ++w[p.to].s.route;
        }
        moved.push_back({now, p.sid, p.from, p.to, done, 0});
        finish(done);
        // What stayed unread is read now.
        for (unsigned k = 0; k < n; ++k)
            if (!w[k].arrivals.empty() && !w[k].running) stir(k, now - wake_cost);
    }
    void finish(bool done) {
#ifdef BALANCE_BASE
        ctl.finish(epoch, done, uint64_t(now), holds);
#else
        ctl.finish(epoch, done, uint64_t(now), held, uint64_t(move.sealed_at));
#endif
    }

    void run(double until) {
        while (!agenda.empty() && agenda.begin()->first < until) {
            const auto [when, i] = *agenda.begin();
            agenda.erase(agenda.begin());
            w[i].at = never;
            now = std::max(now, when);
            readings = lines = 0;
            if (w[i].running) end(i);
            else begin(i);
            // Whom the balancer rang: a sleeper looks at once, and one at work at the end of its pass.
            while (!wakes.empty()) {
                const unsigned id = wakes.back();
                wakes.pop_back();
                auto& v = w[id];
                if (!v.parked || v.running || !cfg.balance) continue;
                v.s.idle_ns += uint64_t(now) - v.s.stamp;
                v.s.stamp = uint64_t(now);
                ctl.idle(*this, id, v.s);
            }
        }
        now = until;
    }

    // ---- what a check reads ----
    unsigned count(unsigned i) const { return unsigned(std::count(owner_of.begin(), owner_of.end(), i)); }
    std::string sizes() const {
        std::string out;
        for (unsigned i = 0; i < n; ++i) out += (i ? "/" : "") + std::to_string(count(i));
        return out;
    }
    std::string crowd() const {
        std::string out;
        for (unsigned i = 0; i < n; ++i) out += (i ? "/" : "") + std::to_string(w[i].connections);
        return out;
    }
    unsigned moves() const {
        return unsigned(std::count_if(moved.begin(), moved.end(), [](const Moved& m) { return m.done && !m.connections; }));
    }
    unsigned moves_of(unsigned sid) const {
        return unsigned(std::count_if(moved.begin(), moved.end(), [&](const Moved& m) { return m.done && m.sid == sid; }));
    }
    unsigned crossings() const {
        unsigned sum = 0;
        for (const auto& m : moved) sum += m.connections;
        return sum;
    }
    struct Mark { std::vector<uint64_t> passes, busy; uint64_t replied; double at; };
    Mark mark() const {
        Mark m{{}, {}, replied, now};
        for (const auto& v : w) { m.passes.push_back(v.passes); m.busy.push_back(v.busy); }
        return m;
    }
    // Mean time at work in a pass since the mark, in us, and the part of the time at work.
    double pass(const Mark& m, unsigned i) const {
        return double(w[i].busy - m.busy[i]) / std::max<uint64_t>(1, w[i].passes - m.passes[i]) / us;
    }
    double share(const Mark& m, unsigned i) const { return double(w[i].busy - m.busy[i]) / (now - m.at); }
    double rate(const Mark& m) const { return double(replied - m.replied) / (now - m.at) * sec; }
    std::string timeline(unsigned most = 12) const {
        std::string out;
        for (unsigned k = 0; k < moved.size() && k < most; ++k) {
            char line[96];
            if (moved[k].connections)
                std::snprintf(line, sizeof line, " %.2fs:%uc %u>%u", moved[k].at / sec, moved[k].connections,
                              moved[k].from, moved[k].to);
            else
                std::snprintf(line, sizeof line, " %.2fs:s%u %u>%u%s", moved[k].at / sec, moved[k].sid, moved[k].from,
                              moved[k].to, moved[k].done ? "" : "(given up)");
            out += line;
        }
        if (moved.size() > most) out += " ...";
        return out;
    }

#ifndef BALANCE_BASE
    // What the balancer did, per worker: comparisons begun / ended unsure / ended unpaid / gathers that paid.
    std::string doings(unsigned most = 4) const {
        std::string out;
        for (unsigned i = 0; i < n && i < most; ++i) {
            const auto& c = ctl.counts(i);
            out += " w" + std::to_string(i) + ":" + std::to_string(c.levels.load()) + "/" + std::to_string(c.unsure.load()) +
                   "/" + std::to_string(c.unpaid.load()) + "/" + std::to_string(c.candidates.load()) + " looks " +
                   std::to_string(c.probes.load()) + " sent " + std::to_string(c.notices.load()) + " useless " +
                   std::to_string(c.useless.load());
        }
        return out;
    }
#else
    std::string doings(unsigned = 4) const { return ""; }
#endif

private:
    std::vector<uint32_t> scratch;
};

#ifdef BALANCE_BASE
constexpr bool base = true;
#else
constexpr bool base = false;
#endif
unsigned errors, reproduced[3], held_up[3];
const char* const groups[] = {"an even load moves shards", "idle waiting draws a shard (BAL.2)",
                              "the hot worker keeps its other shards"};
bool verbose;

// A check that the tree has to pass.
void check(bool ok, const std::string& what) {
    if (base) { std::printf("%s (base) %s\n", ok ? "pass" : "fail", what.c_str()); return; }
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    errors += !ok;
}
// One that the base has to fail as well, somewhere in its group.
void check(unsigned group, bool ok, const std::string& what) {
    if (!base) { check(ok, what); return; }
    std::printf("%s %s\n", ok ? "held      " : "REPRODUCED", what.c_str());
    ++(ok ? held_up : reproduced)[group];
}
std::string num(double x, int digits = 1) {
    char text[32];
    std::snprintf(text, sizeof text, "%.*f", digits, x);
    return text;
}
std::string passes(const World& world, const World::Mark& m) {
    std::string out;
    for (unsigned i = 0; i < world.n; ++i)
        out += (i ? " " : "") + num(world.pass(m, i), 0) + "us/" + num(100 * world.share(m, i), 0) + "%";
    return out;
}

// (i) An even load: uniform keys, every worker the same connections and shards.
void even(unsigned workers, unsigned per, unsigned depth, unsigned connections, double seconds, unsigned seeds,
          bool clients = false, double think = 20 * us) {
    unsigned moves = 0, crossings = 0;
    std::string lines;
    double rate = 0, busy = 0;
    for (unsigned seed = 1; seed <= seeds; ++seed) {
        Setup c;
        c.workers = workers; c.per = per; c.depth = depth; c.connections = connections; c.seed = seed;
        c.clients = clients;
        c.think = think;
        World world(c);
        world.run(0.2 * sec);
        const auto m = world.mark();
        world.run(seconds * sec);
        moves += world.moves();
        crossings += world.crossings();
        rate += world.rate(m) / seeds;
        for (unsigned i = 0; i < workers; ++i) busy += world.share(m, i) / workers / seeds;
        if (!world.moved.empty()) lines += world.timeline(6);
    }
    const std::string what = std::string(clients ? "even, client-lb 1: " : "even: ") + std::to_string(workers) +
        " workers x " + std::to_string(per) + " shards, depth " + std::to_string(depth) + ", " +
        std::to_string(connections) + " connections each, " + num(seconds, 0) + " s x " + std::to_string(seeds) + ": " +
        std::to_string(moves) + " shard moves" + (clients ? ", " + std::to_string(crossings) + " connections moved" : "") +
        " (" + num(rate / 1e6, 2) + " M commands/s, " + num(100 * busy, 0) + "% at work)" + lines;
    if (clients) check(!moves && !crossings, what);
    else check(0, !moves, what);
}

#ifdef BALANCE_BASE
// The danger of point 2 of the brief, with the base's own comparison (share, level): two busy workers of an even load
// differ over a few ms by more than a shard, in time and in commands, by chance. The base asks so seldom that it
// rarely meets one of these; asked as often as a worker with long passes needs it, it moves shards on an even load.
void short_comparisons(unsigned workers, unsigned per, unsigned depth, double every) {
    Setup c;
    c.workers = workers; c.per = per; c.depth = depth; c.connections = depth == 1 ? 64 : 32;
    c.balance = false;
    World world(c);
    world.run(0.5 * sec);
    std::vector<Mark> at;
    std::vector<std::vector<Charge>> shards;
    for (const auto& v : world.w) { at.emplace_back(v.s); shards.push_back(v.s.shards); }
    unsigned asked = 0, would = 0;
    for (double t = 0.5 * sec + every; t < 6.5 * sec; t += every) {
        world.run(t);
        for (unsigned g = 0; g < workers; ++g)
            for (unsigned k = 0; k < workers; ++k) {
                if (k == g) continue;
                const auto choice = level(share(at[g], Mark(world.w[g].s)), share(at[k], Mark(world.w[k].s)), shards[g],
                                          world.w[g].s.shards, [&](unsigned sid) { return world.owner_of[sid] == g; });
                ++asked;
                would += choice.sid != UINT32_MAX;
            }
        for (unsigned i = 0; i < workers; ++i) { at[i] = Mark(world.w[i].s); shards[i] = world.w[i].s.shards; }
    }
    check(0, !would, "even, " + std::to_string(workers) + " workers x " + std::to_string(per) + " shards, depth " +
                         std::to_string(depth) + ": the base's comparison of two busy workers over " +
                         num(every / ms, 0) + " ms finds a shard to move in " + std::to_string(would) + " of " +
                         std::to_string(asked) + " cases");
}
#endif

// A busy neighbour on one worker's core, for 20 s. The worker is slower, the others wait for it, and their waiting is
// no room for its shards: when the neighbour is gone, they would have to come back.
void neighbour(unsigned workers, unsigned per, unsigned depth, unsigned connections) {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = workers; c.per = per; c.depth = depth; c.connections = connections; c.seed = seed;
        c.slow = 0; c.slow_from = 5 * sec; c.slow_until = 25 * sec;
        World world(c);
        world.run(5 * sec);
        const auto m = world.mark();
        world.run(25 * sec);
        const std::string during = passes(world, m);
        world.run(45 * sec);
        check(1, !world.moves(), "a neighbour halves worker 0 for 20 s, " + std::to_string(workers) + " workers x " +
                                     std::to_string(per) + " shards, depth " + std::to_string(depth) + ": " +
                                     std::to_string(world.moves()) + " moves in 45 s" + world.timeline() + " [meanwhile " +
                                     during + "]");
    }
}

// (ii) BAL.2. Two workers, pipelined closed-loop connections, as the auditor ran it.
void wait_is_not_room() {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;  // one shard each: nothing to gain, whoever holds which
        c.workers = 2; c.per = 1; c.depth = 32; c.connections = 24; c.seed = seed;
        World world(c);
        world.run(60 * sec);
        const auto m0 = World::Mark{std::vector<uint64_t>(2, 0), std::vector<uint64_t>(2, 0), 0, 0};
        check(1, !world.moves(), "two workers, one shard each, even: " + std::to_string(world.moves()) + " moves in 60 s" +
                                     world.timeline() + " [" + passes(world, m0) + " idle edges " +
                                     std::to_string(world.w[0].s.generation) + "/" + std::to_string(world.w[1].s.generation) +
                                     " passes " + std::to_string(world.w[0].passes) + " rate " + num(world.rate(m0) / 1e6, 2) + "]");
    }
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;  // one shard in all: it would only change its place
        c.workers = 2; c.owner = {0}; c.depth = 32; c.connections = 24; c.seed = seed;
        World world(c);
        world.run(60 * sec);
        check(1, !world.moves(), "two workers, one shard: " + std::to_string(world.moves()) + " moves in 60 s" +
                                     world.timeline());
    }
    for (unsigned seed = 1; seed <= 3; ++seed) {
        Setup c;  // a hot key and a uniform background: the hot shard has to stay, the worker's others leave
        c.workers = 2; c.per = 4; c.depth = 32; c.connections = 32; c.seed = seed;
        c.hot = {{0, 0.25}};
        World world(c);
        world.run(40 * sec);
        const unsigned at_end = world.moves();
        world.run(60 * sec);
        check(1, !world.moves_of(0) && world.owner_of[0] == 0,
              "hot key and background on two workers: the hot shard moved " + std::to_string(world.moves_of(0)) +
                  " times, " + world.sizes() + world.timeline());
        // The hot shard is a third of all owner work here: with two of its three others the worker has half.
        check(world.count(0) >= 2 && world.count(0) <= 4 && world.moves() == at_end && world.moves() <= 2,
              "hot key and background: " + world.sizes() + " after " +
                  (world.moved.empty() ? std::string("-") : num(world.moved.back().at / sec, 2)) + " s, " +
                  std::to_string(world.moves()) + " moves in 60 s, none in the last 20 s");
    }
}

// (iii) The paper's skewed cell at a size that runs here: one key has 18% of all commands, two more are warm.
void hot_worker() {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = 16; c.per = 8; c.depth = 16; c.connections = 32; c.seed = seed;
        c.hot = {{0, 0.18}, {17, 0.078}, {34, 0.048}};
        Setup still = c;
        still.balance = false;
        World world(c), quiet(still);
        world.run(1 * sec);
        const auto early = world.mark();
        const std::string before = passes(world, early).substr(0, 0);
        world.run(8 * sec);
        quiet.run(8 * sec);
        const auto m = world.mark(), q = quiet.mark();
        world.run(12 * sec);
        quiet.run(12 * sec);
        const unsigned settled = world.moves();
        const bool alone = world.count(0) == 1 && world.owner_of[0] == 0;
        check(2, alone && !world.moves_of(0),
              "skewed, 16 workers x 8 shards, depth 16: the hot worker has " + std::to_string(world.count(0)) +
                  " shards after 12 s (hot shard moved " + std::to_string(world.moves_of(0)) + " times), " +
                  std::to_string(settled) + " moves, " + num(world.rate(m) / 1e6, 2) + " M/s against " +
                  num(quiet.rate(q) / 1e6, 2) + " M/s with no balancer; hot worker " + num(world.pass(m, 0), 0) +
                  " us a pass, " + num(100 * world.share(m, 0), 0) + "% at work (no balancer: " +
                  num(quiet.pass(q, 0), 0) + " us, " + num(100 * quiet.share(q, 0), 0) + "%)" + before +
                  (verbose ? world.timeline(40) : world.timeline(8)));
        check(world.count(1) == 1 && world.owner_of[17] == 1 && world.rate(m) > quiet.rate(q),
              "skewed: the second hottest worker has " + std::to_string(world.count(1)) + " shards, and the rate is up; at work " +
                  passes(world, m) + (verbose ? world.doings() : ""));
    }
}

// The paper's skewed cells on 16 workers with client-lb 1, where all workers are at work nearly all the time and time
// at work tells nobody apart. Strong (Zipf 1.2): the hot worker ends with the hot shard and without its connections.
// Mild (Zipf 0.99, the hot shard is about one worker's fair share): shards leave until the owner work is level, and
// the worker keeps its connections; emptying it by hand cost throughput.
void skew_with_clients(bool mild) {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = 16; c.per = 8; c.depth = 16; c.connections = 64; c.seed = seed;
        if (mild) c.hot = {{0, 0.0575}, {17, 0.03}, {34, 0.02}};
        else c.hot = {{0, 0.18}, {17, 0.078}, {34, 0.048}};
        Setup shards = c, still = c;
        c.clients = true;
        still.balance = false;
        World world(c), keys(shards), quiet(still);
        for (World* x : {&world, &keys, &quiet}) x->run(8 * sec);
        const auto m = world.mark(), ks = keys.mark(), q = quiet.mark();
        const unsigned shard_moves = world.moves(), crossed = world.crossings();
        const std::string then = std::to_string(world.count(0)) + " shards and " + std::to_string(world.w[0].connections) +
                                 " connections after 8 s";
        for (World* x : {&world, &keys, &quiet}) x->run(16 * sec);
        double others = 0;
        for (unsigned i = 1; i < world.n; ++i) others += world.pass(m, i) / (world.n - 1);
        const std::string what = std::string(mild ? "mild" : "strong") + " skew, 16 workers x 8 shards, 64 connections each, " +
            "client-lb 1: hot worker has " + then + ", " + std::to_string(world.count(0)) + " and " +
            std::to_string(world.w[0].connections) + " after 16 s; " + std::to_string(world.moves()) + " shard moves (" +
            std::to_string(world.moves() - shard_moves) + " in the last 8 s), " + std::to_string(world.crossings()) +
            " connections moved (" + std::to_string(world.crossings() - crossed) + " in the last 8 s), hot shard " +
            std::to_string(world.moves_of(0)) + " times; " + num(world.rate(m) / 1e6, 2) + " M/s, with client-lb 0 " +
            num(keys.rate(ks) / 1e6, 2) + ", no balancer " + num(quiet.rate(q) / 1e6, 2) + "; hot worker " +
            num(world.pass(m, 0), 0) + " us a pass, " + num(100 * world.share(m, 0), 0) + "% at work, the others " +
            num(others, 0) + " us" + (verbose ? " " + world.crowd() + world.doings(3) + world.timeline(40) : "");
        if (mild)
            check(!world.moves_of(0) && world.w[0].connections >= 32 && world.w[0].connections <= 96 &&
                      world.rate(m) > 0.97 * keys.rate(ks) && world.rate(m) > 0.99 * quiet.rate(q),
                  what);
        else
            check(world.count(0) == 1 && world.owner_of[0] == 0 && !world.moves_of(0) && world.w[0].connections <= 4 &&
                      world.rate(m) > keys.rate(ks) && world.crossings() - crossed <= 16,
                  what);
    }
}

// The cure for a hot shard, as the maintainer found it by hand: the other shards leave, and with client-lb 1 the
// connections leave as well, as long as the worker has more to do than the others. Four workers.
void hot_with_clients(double part, bool clients) {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = 4; c.per = 8; c.depth = 16; c.connections = 32; c.seed = seed;
        c.hot = {{0, part}};
        c.clients = clients;
        Setup still = c;
        still.balance = false;
        World world(c), quiet(still);
        world.run(15 * sec);
        quiet.run(15 * sec);
        const auto m = world.mark(), q = quiet.mark();
        const unsigned shard_moves = world.moves(), crossed = world.crossings();
        const std::string then = world.sizes() + " shards, " + world.crowd() + " connections";
        world.run(30 * sec);
        quiet.run(30 * sec);
        const bool rested = world.moves() == shard_moves && world.crossings() == crossed;
        const std::string what = std::string(clients ? "client-lb 1" : "client-lb 0") + ", hot shard with " +
            num(100 * part, 0) + "% of the commands on 4 workers: " + world.sizes() + " shards, " + world.crowd() +
            " connections after 30 s (" + then + " after 15 s), " + std::to_string(world.moves()) + " shard moves, " +
            std::to_string(world.crossings()) + " connections moved, hot shard moved " +
            std::to_string(world.moves_of(0)) + " times; " + num(world.rate(m) / 1e6, 2) + " M/s against " +
            num(quiet.rate(q) / 1e6, 2) + " with no balancer; at work " + passes(world, m) +
            (verbose ? world.timeline(60) + world.doings() : world.timeline(6));
        if (part >= 0.3) {
            // It cannot carry the shard: it ends with the shard alone, and without its connections.
            // (The last one or two of its connections take too little out of its pass to pay for a move.)
            // Among the others a shard or a connection may still find a better place; nothing returns to it.
            check(world.count(0) == 1 && world.owner_of[0] == 0 && !world.moves_of(0) &&
                      (!clients || world.w[0].connections <= 2) && world.rate(m) > quiet.rate(q) &&
                      world.moves() <= shard_moves + 2 && world.crossings() <= crossed + 2,
                  what);
            (void)rested;
        } else {
            // About one worker's fair share: shards leave until the owner work is level, and no more. It is not
            // emptied: it keeps connections, and it is as much at work as the others.
            double others = 0;
            for (unsigned i = 1; i < 4; ++i) others += world.share(m, i) / 3;
            check(!world.moves_of(0) && world.w[0].connections >= 16 && world.share(m, 0) > 0.8 * others &&
                      world.rate(m) > 0.97 * quiet.rate(q) && rested,
                  what);
        }
    }
}

// One shard of long commands beside seven of short ones: no more commands than a peer, and the short ones wait
// behind work that cannot be split. The cure is the hot key's: the cheap shards leave.
void dear_shard() {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = 4; c.per = 8; c.depth = 16; c.connections = 32; c.seed = seed;
        c.dear.assign(32, 1.0);
        c.dear[0] = 40;  // an LRANGE of some thousand elements against a GET
        Setup still = c;
        still.balance = false;
        World world(c), quiet(still);
        world.run(20 * sec);
        quiet.run(20 * sec);
        const auto m = world.mark(), q = quiet.mark();
        const unsigned settled = world.moves();
        world.run(30 * sec);
        quiet.run(30 * sec);
        check(world.count(0) == 1 && world.owner_of[0] == 0 && !world.moves_of(0) && world.moves() == settled &&
                  world.rate(m) > quiet.rate(q),
              "one shard of commands 40 times as dear: its worker has " + std::to_string(world.count(0)) +
                  " shards after 30 s, " + world.sizes() + ", " + std::to_string(world.moves()) + " moves, " +
                  num(world.rate(m) / 1e6, 2) + " M/s against " + num(quiet.rate(q) / 1e6, 2) +
                  " with no balancer; at work " + passes(world, m) + world.timeline(8) + (verbose ? world.doings() : ""));
    }
    {
        // The stated limit: ALL shards of one worker have dearer commands. Its time shows it, its count does not
        // (its ordinary command is dear too), and nothing moves.
        Setup c;
        c.workers = 4; c.per = 8; c.depth = 16; c.connections = 32;
        c.dear.assign(32, 1.0);
        for (unsigned j = 0; j < 32; j += 4) c.dear[j] = 3;
        World world(c);
        world.run(20 * sec);
        std::printf("LIMIT every shard of worker 0 is 3 times as dear: %u moves in 20 s, %s (time shows it, the count "
                    "does not)%s\n", world.moves(), world.sizes().c_str(), world.timeline(6).c_str());
    }
}

// Cores of two kinds (a laptop's fast and slow ones, or workers that share a core beside workers that do not): the same
// commands take twice as long on half of the workers, for good. By count the load is even, by time it is not.
void two_kinds() {
    for (bool kinds : {true, false}) {
        Setup c;
        c.workers = 8; c.per = 8; c.depth = 16; c.connections = 32; c.kinds = kinds;
        c.core = {1, 2, 1, 2, 1, 2, 1, 2};
        Setup still = c;
        still.balance = false;
        World world(c), quiet(still);
        world.run(15 * sec);
        quiet.run(15 * sec);
        const unsigned settled = world.moves();
        const auto m = world.mark(), q = quiet.mark();
        world.run(30 * sec);
        quiet.run(30 * sec);
        unsigned slow = 0;
        for (unsigned i = 1; i < 8; i += 2) slow += world.count(i);
        const std::string what = "half of 8 workers on cores of half the speed: the slow ones have " + std::to_string(slow) +
            " of 64 shards, " + world.sizes() + ", " + std::to_string(world.moves()) + " moves (" +
            std::to_string(world.moves() - settled) + " in the last 15 s), " + num(world.rate(m) / 1e6, 2) +
            " M/s against " + num(quiet.rate(q) / 1e6, 2) + " with no balancer; at work " + passes(world, m);
        if (kinds) check(slow >= 16 && slow <= 27 && world.rate(m) > 1.05 * quiet.rate(q) && world.moves() - settled <= 2, what);
        else std::printf("LIMIT the same with no way to read the kinds: %s\n", what.c_str());
    }
}

#ifndef BALANCE_BASE
// The skewed cells of the paper's harness: Zipf over 4 million keys hashed to 128 shards, 16 workers, 1,024 connections, depth
// 16. What a command takes is from the maintainer's runs (0.44 us executed, 1.2 us read and answered), and with that this
// world gives the rates that were measured: 7.4 to 7.9 M commands/s untouched (6.6 to 7.7), 8.1 to 9.1 with the hot shard
// alone (8.0 to 8.3), 9.1 to 9.6 with 25 connections left there (8.8 to 9.9). Two things are asked: the end state within
// seconds, and then stillness, for a load that swings but does not change.
std::vector<double> zipf(double exponent, unsigned shards, unsigned seed) {
    std::vector<double> weight(shards, 0);
    Rng rng(seed * 7919);
    constexpr unsigned head = 20000;  // key by key; the tail is spread evenly
    double total = 0, sum = 0;
    for (double k = 1; k <= 4e6; k = k < head ? k + 1 : k * 1.01) total += std::pow(k, -exponent) * (k < head ? 1 : k * 0.01);
    for (unsigned k = 1; k <= head; ++k) {
        const double part = std::pow(k, -exponent) / total;
        weight[rng.below(shards)] += part;
        sum += part;
    }
    for (auto& x : weight) x += (1 - sum) / shards;
    return weight;
}
void paper_cell(double exponent, unsigned seeds) {
    for (unsigned seed = 1; seed <= seeds; ++seed) {
        Setup c;
        c.workers = 16; c.per = 8; c.depth = 16; c.connections = 64; c.seed = seed; c.clients = true;
        c.think = 150 * us;
        c.costs = {3000, 3000, 500, 350, 440};
        c.weights = zipf(exponent, 128, seed);
        const unsigned hot = unsigned(std::max_element(c.weights.begin(), c.weights.end()) - c.weights.begin()), h = hot % 16;
        Setup still = c;
        still.balance = false;
        World world(c), quiet(still);
        world.run(6 * sec);
        quiet.run(6 * sec);
        const unsigned early = world.w[h].connections;
        world.run(10 * sec);
        const unsigned moves = world.moves(), crossed = world.crossings();
        const auto m = world.mark(), q = quiet.mark();
        world.run(30 * sec);
        quiet.run(16 * sec);
        unsigned back = 0;
        for (const auto& x : world.moved) back += x.to == h ? x.connections : 0;
        const unsigned kept = world.w[h].connections, late = world.moves() - moves, late_crossed = world.crossings() - crossed;
        const bool strong = exponent > 1.1;
        check(late <= 2 && late_crossed <= 4 && back <= 2 && !world.moves_of(hot) &&
                  (strong ? kept <= 32 && 5 * (64 - early) >= 4 * (64 - kept) && world.rate(m) > 1.1 * quiet.rate(q)
                          : kept >= 48 && world.rate(m) > 0.97 * quiet.rate(q)),
              "the paper's cell, Zipf " + num(exponent, 2) + ", client-lb 1: the worker with the hottest shard (" +
                  num(100 * c.weights[hot], 0) + "%) has " + std::to_string(early) + " connections after 6 s and " +
                  std::to_string(kept) + " after 30 s, " + std::to_string(back) + " came back; " + std::to_string(moves) + " shards and " +
                  std::to_string(crossed) + " connections moved in 10 s, " + std::to_string(late) + " and " +
                  std::to_string(late_crossed) + " in the 20 s after that; " + num(world.rate(m) / 1e6, 2) + " M/s, no balancer " +
                  num(quiet.rate(q) / 1e6, 2) + " [" + world.crowd() + "] [" + world.sizes() + "]");
        std::fflush(stdout);
    }
}

// How long the cure of a hot shard takes, by the number of workers. Looking has a fixed part of a worker's time, so what
// one look costs sets the length of an interval. It must not grow with the number of workers, or the cure takes minutes on
// a large machine: when each opened comparison read everybody's line it took 5.5 s with 16 workers, and with 64 not one shard
// had left after 12 s.
void relief() {
    for (auto [workers, per, part, limit] : {std::tuple{4u, 8u, 0.6, 3.0}, {16u, 8u, 0.18, 3.0}, {64u, 4u, 0.05, 8.0},
                                             {128u, 2u, 0.03, 10.0}}) {
        Setup c;
        c.workers = workers; c.per = per; c.depth = 16; c.connections = 32; c.clients = true;
        c.hot = {{0, part}};
        World world(c);
        double alone = -1, empty = -1;
        for (double t = 20 * ms; t < 12 * sec && (alone < 0 || empty < 0); t += 20 * ms) {
            world.run(t);
            if (alone < 0 && world.count(0) == 1) alone = t / sec;
            if (empty < 0 && world.w[0].connections <= 8) empty = t / sec;
        }
        check(alone >= 0 && alone <= limit && empty >= 0 && empty <= limit && !world.moves_of(0),
              "relief with " + std::to_string(workers) + " workers: the hot worker is alone with its shard after " + num(alone, 2) +
                  " s, and 24 of its 32 connections have left after " + num(empty, 2) + " s; " + std::to_string(world.moves()) +
                  " shard moves, " + std::to_string(world.crossings()) + " connections moved");
        std::fflush(stdout);
    }
}

// Where new connections go: by the same measure of work as the moves. So a worker that was relieved is not filled up
// again, the balancer has nothing to move on, and without a load, or with an even one, it is the plain number.
void newcomers() {
    const auto spread = [](const World& world, unsigned from) {
        unsigned lo = UINT32_MAX, hi = 0;
        for (unsigned i = from; i < world.n; ++i) {
            lo = std::min(lo, world.w[i].connections);
            hi = std::max(hi, world.w[i].connections);
        }
        return std::pair{lo, hi};
    };
    {
        Setup c;
        c.workers = 16; c.per = 8; c.connections = 0;
        World world(c);
        world.run(1 * sec);
        for (unsigned k = 0; k < 160; ++k) world.connect();
        const auto [lo, hi] = spread(world, 0);
        check(lo == 10 && hi == 10, "160 connections to 16 idle workers: " + world.crowd());
    }
    {
        // One client asks for one key a hundred times a second, and nobody else does anything. The worker with that key does
        // all owner work that there is, and it is as free as the others.
        Setup c;
        c.workers = 16; c.per = 8; c.depth = 1; c.connections = 0; c.think = 10 * ms; c.hot = {{0, 1.0}};
        World world(c);
        world.connect();
        world.run(3 * sec);
        world.silent = true;
        for (unsigned k = 0; k < 159; ++k) world.connect();
        const auto [lo, hi] = spread(world, 0);
        check(lo == 10 && hi == 10, "159 more beside one that polls one key: " + world.crowd());
    }
    for (bool clients : {true, false}) {
        Setup c;  // the strong skew of skew_with_clients(), half as many connections
        c.workers = 16; c.per = 8; c.depth = 16; c.connections = 32; c.clients = clients;
        c.hot = {{0, 0.18}, {17, 0.078}, {34, 0.048}};
        World world(c);
        world.run(5 * sec);
        const unsigned relieved = world.w[0].connections, crossed = world.crossings();
        const std::string before = world.crowd();
        for (unsigned k = 0; k < 160; ++k) {
            world.connect();
            world.run(world.now + 5 * ms);
        }
        const unsigned after = world.w[0].connections;
        world.run(world.now + 3 * sec);
        check(after <= relieved + 1 && world.w[0].connections <= relieved + 1 && (clients || relieved == 32) &&
                  world.crossings() - crossed <= 16,
              std::string("160 newcomers after a relief, client-lb ") + (clients ? "1" : "0") + ": the hot worker had " +
                  std::to_string(relieved) + ", then " + std::to_string(after) + ", 3 s later " +
                  std::to_string(world.w[0].connections) + "; " + std::to_string(world.crossings() - crossed) +
                  " connections moved meanwhile [" + before + " -> " + world.crowd() + "]");
        // The load ends and its connections stay open: from then on their number counts.
        world.silent = true;
        world.run(world.now + 1 * sec);
        const auto counts = [&] { std::vector<unsigned> x; for (const auto& v : world.w) x.push_back(v.connections); return x; };
        std::vector<unsigned> want = counts();
        for (unsigned k = 0; k < 160; ++k) ++*std::min_element(want.begin(), want.end());
        for (unsigned k = 0; k < 160; ++k) world.connect();
        auto have = counts();
        std::sort(want.begin(), want.end());
        std::sort(have.begin(), have.end());
        check(want == have, "160 more after that load has ended, its connections still open: " + world.crowd());
    }
    for (bool skewed : {false, true}) {
        // 20 come and 20 go in a second, for 30 s; who goes is chance. The load has lasted for a gather of counts by then: whoever
        // comes earlier is placed by the number.
        Setup c;
        c.workers = 8; c.per = 8; c.depth = 16; c.connections = 32; c.clients = true;
        if (skewed) c.hot = {{0, 0.3}};
        World world(c);
        world.run(5 * sec);
        const unsigned moves = world.moves(), crossed = world.crossings();
        unsigned most = 0, widest = 0;
        for (unsigned k = 0; k < 600; ++k) {
            world.connect();
            uint32_t c0;
            do c0 = world.rng.below(unsigned(world.io_of.size())); while (world.gone[c0]);
            world.close(c0);
            world.run(world.now + 50 * ms);
            const auto [lo, hi] = spread(world, skewed);
            widest = std::max(widest, hi - lo);
            most = std::max(most, world.w[0].connections);
        }
        check(world.moves() - moves <= (skewed ? 4u : 0u) && world.crossings() - crossed <= 30 && (!skewed || most <= 8),
              std::string(skewed ? "a hot shard with 30%" : "even load") + ", 8 workers, 20 connections come and go in a second " +
                  "for 30 s, client-lb 1: " + std::to_string(world.moves() - moves) + " shard moves, " +
                  std::to_string(world.crossings() - crossed) + " connections moved of 600 new ones, at most " +
                  std::to_string(widest) + " apart" + (skewed ? ", the hot worker never above " + std::to_string(most) : std::string()) +
                  " [" + world.crowd() + "]");
    }
}
#endif

#ifndef BALANCE_BASE
// One command of seconds (a script, KEYS, a stalled disk) and one long pause are no evidence. Nothing may follow from them: no
// placement, which nothing undoes without client-lb, no move, and no relief that comes later than without them.
void one_long_command() {
    const auto apart = [](const World& world) {
        unsigned lo = UINT32_MAX, hi = 0;
        for (const auto& v : world.w) { lo = std::min(lo, v.connections); hi = std::max(hi, v.connections); }
        return hi - lo;
    };
    const auto flood = [](World& world, unsigned many) {
        for (unsigned k = 0; k < many; ++k) {
            world.connect(true);
            world.run(world.now + 150 * us);
        }
    };
    for (bool loaded : {false, true})
        for (unsigned times : {1u, 3u}) {
            Setup c;
            c.workers = 8; c.per = 2; c.depth = 16; c.connections = loaded ? 32 : 4; c.think = loaded ? 20 * us : 50 * ms;
            World world(c);
            world.run(6 * sec);
            for (unsigned k = 0; k < times; ++k) {  // one after the other on the same worker, each a second after the last
                world.command(3, 3 * sec);
                world.run(world.now + 3 * sec + (k + 1 < times ? 1 * sec : 5 * ms));
            }
            flood(world, 2000);
            const unsigned first = apart(world);
            const std::string then = world.crowd();
            world.run(world.now + 5 * sec);
            flood(world, 2000);
            check(first <= 1 && apart(world) <= 1,
                  std::string(loaded ? "an even load" : "next to no load") + ", " + std::to_string(times) +
                      " command(s) of 3 s on one worker, then 2,000 connections: " + std::to_string(first) + " apart, and " +
                      std::to_string(apart(world)) + " after 5 s and 2,000 more [" + then + " -> " + world.crowd() + "]");
        }
    for (bool dear : {false, true}) {
        // The opposite, a load that lasts, all of it on one key: its worker gets none as long as it lasts, and its share afterwards.
        // One shard whose commands take 20 times as long is a limit: once it is alone, its worker has no ordinary commands to
        // compare them with, and by their number it looks like the others.
        Setup c;
        c.workers = 8; c.per = 2; c.depth = 16; c.connections = 8;
        if (dear) { c.dear.assign(16, 1.0); c.dear[3] = 20; }
        else c.hot = {{3, 1.0}};
        World world(c);
        world.run(8 * sec);
        world.command(3, 3 * sec);  // although there is a long command in between
        world.run(world.now + 8 * sec);
        const unsigned before = world.w[3].connections;
        flood(world, 400);
        const unsigned most = world.w[3].connections - before;
        const std::string then = world.crowd();
        world.silent = true;
        world.run(world.now + 1 * sec);
        flood(world, 2000);
        if (dear) std::printf("LIMIT one shard of dear commands, alone on its worker, which gets %u of 400 connections\n", most);
        check((dear || most <= 10) && apart(world) <= 1, std::string(dear ? "after that load" : "all load on one key: its worker gets " +
              std::to_string(most) + " of 400 connections; after the load") + " 2,000 more, " + std::to_string(apart(world)) + " apart [" +
              then + " -> " + world.crowd() + "]");
    }
    // Afterwards the even load rests, at any load: no shard and no connection leaves because of it.
    for (double think : {20 * us, 400 * us, 5 * ms}) {
        unsigned moves = 0, crossings = 0;
        std::string when;
        for (unsigned seed : {1u, 3u}) {  // the rules before moved ten connections with the second one
            Setup c;
            c.workers = 8; c.per = 4; c.depth = 16; c.connections = 24; c.clients = true; c.think = think; c.seed = seed;
            World world(c);
            world.run(3 * sec);
            const unsigned already = world.moves(), crossed = world.crossings();
            world.command(3, 3 * sec);
            world.run(world.now + 13 * sec);
            moves += world.moves() - already;
            crossings += world.crossings() - crossed;
            when += world.timeline(4);
        }
        check(!moves && !crossings, "an even load (thinking for " + num(think / us, 0) + " us), a command of 3 s: " + std::to_string(moves) +
              " shard moves and " + std::to_string(crossings) + " connections moved in the 10 s after it, two seeds" + when);
    }
    // A load that comes after a quiet time is relieved about as soon as one that is there from the start (the first of these).
    for (double think : {never, 0.0, 100 * ms, 1 * sec, 10 * sec}) {
        double worst = 0;
        std::string each;
        for (unsigned seed = 1; seed <= 3; ++seed) {
            Setup c;
            c.workers = 16; c.per = 8; c.depth = 16; c.connections = 32; c.clients = true; c.seed = seed;
            World world(c);
            if (think != never) {
                world.run(1 * sec);
                // For 30 s nobody asks for anything, or each client only now and then.
                if (think) world.cfg.think = think; else world.silent = true;
                world.run(world.now + 30 * sec);
            }
            const double start = world.now;
            world.aim({{0, 0.18}});
            world.silent = false;
            if (!think)
                for (uint32_t id = 0; id < world.io_of.size(); ++id) world.arrive(world.io_of[id], world.now + world.rng.unit() * ms, id);
            world.pace_of_clients(20 * us);
            double done = 60;
            for (double t = 50 * ms; t < 60 * sec; t += 50 * ms) {
                world.run(start + t);
                if (world.count(0) == 1 && world.w[0].connections <= 8) { done = t / sec; break; }
            }
            worst = std::max(worst, done);
            each += " " + num(done, 2);
        }
        check(worst <= 4, "a hot shard (18% on 16 workers) " + (think == never ? std::string("from the start") : "after 30 s " +
              (think ? "with a request of each client per " + num(think / sec, 1) + " s" : std::string("without any request"))) +
              ": alone with its shard and at most 8 of 32 connections after" + each + " s");
    }
    {
        // What a command takes on its new worker is measured after each move, and never again. A command of seconds in just that
        // time (the shard has had its first thousand commands there) must not keep all others from going the same way for good.
        double worst = 0;
        std::string each;
        for (unsigned seed = 1; seed <= 3; ++seed) {
            Setup c;
            c.workers = 2; c.per = 8; c.depth = 16; c.connections = 32; c.seed = seed;
            c.hot = {{0, 0.15}};
            World world(c);
            while (!world.moves() && world.now < 20 * sec) world.run(world.now + 1 * ms);
            if (!world.moves()) { worst = 60; continue; }
            const unsigned gone = world.moved.back().sid;
            const uint64_t had = world.commands_of[gone];
            while (world.commands_of[gone] - had < 1500) world.run(world.now + 50 * us);
            world.command(gone, 3 * sec);
            world.run(world.now + 13 * sec);
            // Now two shards that are still where they were have most of the load.
            std::vector<std::pair<unsigned, double>> hot;
            for (unsigned sid = 0; sid < world.shards && hot.size() < 2; ++sid)
                if (world.owner_of[sid] == 0 && sid != 0) hot.push_back({sid, 0.3});
            if (hot.size() < 2) { each += " (no two shards left)"; worst = 60; continue; }
            world.aim(hot);
            const double start = world.now;
            double done = 60;
            for (double t = 20 * ms; t < 60 * sec; t += 20 * ms) {
                world.run(start + t);
                double load = 0;  // of all commands, those for its shards: 0.8 at first, and 0.65 without the cold ones
                for (unsigned sid = 0; sid < world.shards; ++sid)
                    if (world.owner_of[sid] == 0) load += sid == hot[0].first || sid == hot[1].first ? 0.3 + 0.4 / world.shards : 0.4 / world.shards;
                if (load < 0.66) { done = t / sec; break; }
            }
            worst = std::max(worst, done);
            each += " " + num(done, 2);
        }
        check(worst <= 3, "a command of 3 s on a shard that has just moved, and later two hot shards on the giver: relieved after" + each + " s");
    }
}
#endif

#ifndef BALANCE_BASE
// Over a network card the listener serves a connection at home, unless that worker has more than twice as many as the one with the
// least. So the workers have as many as the card's hash gives them, and a few that came while they had next to none are
// served elsewhere. That one has half as many again as another is no reason to move anybody. The control does not know the
// homes and moves connections for good.
void homes() {
    for (unsigned seed = 1; seed <= 3; ++seed) {
        Setup c;
        c.workers = 16; c.per = 4; c.depth = 16; c.clients = true; c.seed = seed; c.homes.resize(16);
        Rng hash(seed);
        unsigned abroad = 0;
        for (unsigned k = 0; k < 1024; ++k) {
            const unsigned home = unsigned(hash.below(16));
            auto least = std::min_element(c.homes.begin(), c.homes.end(), [](auto& a, auto& b) { return a.size() < b.size(); });
            const bool stays = tomo::accept_place::stays_home(double(c.homes[home].size()), double(least->size()));
            (stays ? c.homes[home] : *least).push_back(home);
            abroad += !stays && least->size() && &*least != &c.homes[home];
        }
        Setup blind = c, still = c;
        blind.told = false;
        still.balance = false;
        World world(c), lost(blind), quiet(still);
        for (World* x : {&world, &lost, &quiet}) x->run(5 * sec);
        const auto m = world.mark(), q = quiet.mark();
        for (World* x : {&world, &lost, &quiet}) x->run(15 * sec);
        const auto [lo, hi] = std::minmax_element(c.homes.begin(), c.homes.end(), [](auto& a, auto& b) { return a.size() < b.size(); });
        check(!world.crossings() && lost.crossings() && world.rate(m) > 0.995 * quiet.rate(q),
              "a network card, " + std::to_string(lo->size()) + " to " + std::to_string(hi->size()) + " connections at a worker, " +
                  std::to_string(abroad) + " of them away from home: " + std::to_string(world.crossings()) + " move, " +
                  num(world.rate(m) / 1e6, 2) + " M/s, without a balancer " + num(quiet.rate(q) / 1e6, 2) +
                  "; if nobody knows the homes " + std::to_string(lost.crossings()) + " move");
    }
}
// A worker with more than twice the work of another one does give connections away, until it has about twice as much. All workers are
// busy with and without that, and reading away from home costs: the total falls by some percent. What it is for is that
// the connections of the crowded worker no longer get a sixth of what the others get. Whether that is worth the price says the
// measure that also shares the time between short and long commands (src/core/time_share.h): the mean of the logarithms.
void crowded(unsigned seed) {
    Setup c;
    c.workers = 16; c.per = 4; c.depth = 16; c.clients = true; c.seed = seed;
    for (unsigned i = 0; i < 16; ++i) c.homes.emplace_back(i ? 48 : 304, i);
    Setup still = c;
    still.balance = false;
    World world(c), quiet(still);
    for (World* x : {&world, &quiet}) x->run(12 * sec);
    const auto m = world.mark(), q = quiet.mark();
    const auto had = world.sent, stood = quiet.sent;
    const unsigned crossed = world.crossings();
    for (World* x : {&world, &quiet}) x->run(32 * sec);
    unsigned least = UINT32_MAX;
    for (const auto& v : world.w) least = std::min(least, v.connections);
    const unsigned most = world.w[0].connections;
    struct Got { double low = never, mean = 0; };
    const auto got = [](const World& x, const auto& before) {
        Got g;
        for (unsigned k = 0; k < x.sent.size(); ++k) {
            const double each = double(x.sent[k] - before[k]) / 20;  // commands in a second
            g.low = std::min(g.low, each);
            g.mean += std::log(std::max(each, 1.0)) / double(x.sent.size());
        }
        g.mean = std::exp(g.mean);
        return g;
    };
    const Got with = got(world, had), without = got(quiet, stood);
    check(most <= 2 * least + 8 && most > least && world.crossings() == crossed && with.mean > 1.05 * without.mean &&
              with.low > 1.25 * without.low && world.rate(m) > 0.92 * quiet.rate(q),
          "a network card, 304 connections at home at one worker and 48 at each other: " + std::to_string(most) + " and at least " +
              std::to_string(least) + " after 12 s; the slowest connection gets " + num(with.low / 1e3, 1) + " k/s, without a balancer " +
              num(without.low / 1e3, 1) + ", the geometric mean " + num(with.mean / 1e3, 1) + " and " + num(without.mean / 1e3, 1) +
              ", together " + num(world.rate(m) / 1e6, 2) + " and " + num(quiet.rate(q) / 1e6, 2) + " M/s");
}
#endif

// Far below saturation an uneven placement is corrected as well: relief is not only for workers without pauses.
void light_load() {
    for (unsigned seed = 1; seed <= 2; ++seed) {
        Setup c;
        c.workers = 4; c.depth = 16; c.connections = 8; c.seed = seed;
        c.think = 400 * us;
        for (unsigned j = 0; j < 32; ++j) c.owner.push_back(j < 16 ? 0 : 1 + j % 3);  // 16/6/5/5
        World world(c);
        world.run(1 * sec);
        const auto early = world.mark();
        world.run(30 * sec);
        const unsigned settled = world.moves();
        const std::string then = world.sizes();
        const auto m = world.mark();
        world.run(45 * sec);
        // Two shards more or less mean nothing at this load. What counts: the load of two workers has left the one.
        check(world.count(0) <= 10 && world.count(0) >= 6 && world.moves() <= settled + 2 && world.moves() <= 20,
              "light load (" + passes(world, m) + " at work), 16/6/5/5 shards: " + then + " after 30 s, " +
                  world.sizes() + " after 45 s, " + std::to_string(world.moves()) + " moves" + world.timeline(10));
        (void)early;
    }
}
}  // namespace

int main(int argc, char** argv) {
    verbose = argc > 1 && !std::strcmp(argv[1], "-v");
    const std::string only = argc > 2 ? argv[2] : "";
    // "control": what the base arm has to show (tests/v13_balance.mk).
    auto want = [&](const char* name) {
        return only.empty() || only == name || (only == "control" && (!std::strcmp(name,"hot") || !std::strcmp(name,"short")));
    };
    for (unsigned depth : {1u, 16u, 32u}) {
        if (!want(depth == 1 ? "even1" : depth == 16 ? "even16" : "even32")) continue;
        for (unsigned per : {1u, 2u, 8u}) {
            even(2, per, depth, depth == 1 ? 64 : 24, 40, 2);
            even(4, per, depth, depth == 1 ? 64 : 24, 20, 2);
            even(16, per, depth, depth == 1 ? 64 : 32, 4, 1);
        }
        if (depth != 32) even(64, 4, depth, 8, 2, 1);
    }
    if (want("evenlight")) {  // far below saturation, where an interval has few commands
        even(2, 8, 16, 8, 60, 2, false, 400 * us);
        even(4, 8, 16, 8, 40, 2, false, 400 * us);
        even(16, 8, 16, 8, 8, 1, false, 400 * us);
        even(4, 8, 1, 16, 40, 2, false, 200 * us);
        even(4, 8, 1, 4, 60, 2, false, 1000 * us);
        even(128, 2, 16, 8, 2, 1);
    }
    if (want("neighbour")) {
        neighbour(2, 2, 32, 24);
        neighbour(2, 1, 32, 24);
        neighbour(2, 8, 32, 24);
        neighbour(4, 2, 16, 24);
        neighbour(16, 8, 1, 64);
    }
    if (want("wait")) wait_is_not_room();
    if (want("hot")) hot_worker();
    if (!base) {
        if (want("clients")) {
            for (unsigned depth : {1u, 16u}) {
                even(4, 8, depth, depth == 1 ? 64 : 24, 10, 2, true);
                even(16, 8, depth, depth == 1 ? 64 : 32, 4, 1, true);
            }
            even(2, 1, 32, 24, 20, 1, true);
            hot_with_clients(0.7, false);
            hot_with_clients(0.7, true);
            hot_with_clients(0.08, true);
        }
        if (want("skew")) {
            skew_with_clients(false);
            skew_with_clients(true);
        }
        if (want("dear")) dear_shard();
        if (want("light")) light_load();
        if (want("kinds")) two_kinds();
#ifndef BALANCE_BASE
        if (want("place")) newcomers();
        if (want("once")) one_long_command();
        if (want("relief")) relief();
        if (want("home")) homes();
        if (want("crowded1")) crowded(1);
        if (want("crowded2")) crowded(2);
        if (want("cell")) {
            paper_cell(1.2, 3);
            paper_cell(0.99, 2);
        }
#endif
    }
#ifdef BALANCE_BASE
    if (want("short")) {
        short_comparisons(16, 8, 16, 4 * ms);
        short_comparisons(16, 8, 1, 4 * ms);
        short_comparisons(4, 8, 16, 4 * ms);
        short_comparisons(16, 8, 16, 250 * ms);
    }
#endif
    if (base) {
        for (unsigned g = 0; g < 3; ++g)
            std::printf("base, %s: reproduced in %u cases, not in %u\n", groups[g], reproduced[g], held_up[g]);
        const bool ok = reproduced[0] && reproduced[2];
        std::printf(ok ? "CONTROL OK: the model shows the base's moves on an even load and its hot worker that keeps its shards\n"
                       : "CONTROL LOST: the model does not show the failures of the base\n");
        return !ok;
    }
    return errors != 0;
}
