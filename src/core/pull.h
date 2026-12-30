// One rule for moving work between two workers: a shard, or a bundle of connections (docs/design/balancing.md).
// All times are cumulative monotonic nanoseconds.
//
// A worker's pass is what everything that it owns and everybody that it serves waits for. A worker A gives a unit of
// its pass to a worker B if, over a gather of consecutive intervals, A had more to do than B by more than the unit
// takes, by count in every one of the intervals (and a shard also by owner time over all of them), and so much more that it
// matters; if who arrives waits longer at A than at B by more than the unit adds there; and if the wait this saves is twice
// the price.
// The giver decides, at the end of one of its own passes, from totals that every worker publishes on a line of its
// own. Nobody is asked or woken to compare, and idle time is never read as room: in a closed loop a worker that
// waits for another one's pass is idle and has nothing to spare.
#pragma once
#include "pull_measure.h"
#include "accept_place.h"
#include "connection_pull.h"
#include "handoff.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <mutex>
#include <utility>

namespace tomo::pull {

// No single interval decides anything. A command of seconds (a script, KEYS), a stalled disk, a pass that was preempted and a
// long pause are each in one interval, whatever they are measured in; what lasts is in all of them. So:
//
// An excess counts as far as it was there in every one of a gather of intervals in a row: the least of them, of the last gather or
// two. It is nothing as long as there were fewer, and again nothing with the first interval that has none. The one in which it
// began is not counted, because it began somewhere in it.
struct Certain {
    static constexpr double all = std::numeric_limits<double>::infinity();
    double least = all, before = 0;
    uint32_t n = 0;
    void add(double x) {
        if (!(x > 0)) { *this = {}; return; }
        if (!n++) return;
        least = std::min(least,x);
        if (n % rounds::width == 1) before = std::exchange(least,all);
    }
    double value() const { return std::min(before,least); }
};
// A sum, for an average: without the largest interval of each period. Two periods count, the one under way and the one before.
struct Steady {
    double sum = 0, most = 0, last = 0;
    void add(double x) { sum += x; most = std::max(most,x); }
    void turn() { last = sum - most; sum = most = 0; }
    double value() const { return last + sum - most; }
};

// What a command of a moved shard costs on its new worker against the old one (alike before anybody measured).
struct Ratio {
    double post = 1, pre = 1;
    // Never less than one: a unit that seems to be cheaper there owes it to the speed of the two workers, which swings
    // and does not belong to the unit. Taken at its word it let a hot shard move for its whole worker's slowness.
    double dearer() const { return pre > 0 ? std::max(1.0,post / pre) : 1; }
};

// What a move of one kind costs between two workers, in ns of waiting. It is measured, and nothing multiplies it:
// a move that was given up leaves its cost for the next attempt to earn as well, once, and the attempt after that
// replaces it. So no history adds up, and none can lock a pair out.
// A move that is undone before it has paid for itself was not worth its price: the way back has to earn what
// the way there has not earned yet, at the rate it promised when it was decided. That part falls to nothing as long
// as the placement lasts, and it is one move's cost at most.
struct Debt {
    // By itself: the unit held, and the workers' time for it. And what it holds up besides, per command that the unit
    // begins in a ns: whoever names a shard while it is sealed waits. So a hot shard is dear to move and a cold
    // one is cheap, whichever of the two moved last.
    struct Cost {
        uint64_t own = 0;
        double others = 0;
        uint64_t total(double rate) const {
            constexpr double most = 4.0e18;  // of what a uint64_t of ns can hold without wrapping in a sum
            return uint64_t(std::min(most,double(own) + others*rate));
        }
    };
    Cost cost[2];         // the last completed move, by direction
    uint64_t failed = 0;  // the last attempt, if it was given up
    // The last completed move: its direction, all it cost, when, and the wait it promised to save per ns.
    int last = 0;
    uint64_t paid = 0, at = 0;
    double promise = 0;
    // The way back costs what the way there did, until somebody measures it.
    Cost base(Cost cold, int direction) const {
        return cost[direction > 0].own ? cost[direction > 0] : cost[direction <= 0].own ? cost[direction <= 0] : cold;
    }
    uint64_t unearned(int direction, uint64_t now) const {
        if (!last || last == direction) return 0;
        const double earned = now > at ? promise * double(now - at) : 0;
        return earned >= double(paid) ? 0 : paid - uint64_t(earned);
    }
    void failure(uint64_t ns) { failed = ns; }
    void success(int direction, Cost measured, uint64_t whole, uint64_t now, double rate) {
        cost[direction > 0] = measured;
        failed = 0;
        last = direction;
        paid = whole;
        at = now;
        promise = rate;
    }
};

struct Proposal {
    unsigned from, to, sid;
    uint64_t source, target, topology, gain, price, started;
    uint64_t client = 0, allowance = 0;
    unsigned count = 0;
    uint64_t window = 0;  // how long the gather took in which it earned `gain`: what it promises per ns
    // Of a shard: its commands per ns, and what one of them took on the giver.
    double rate = 0, each = 0;
    bool idle = false;    // the taker had no pass of its own in the gather
};

// Per worker. probes: looks at a peer's line. levels: comparisons begun. candidates: gathers in which a unit paid.
// attempts, refusals, moves: moves begun, given up, completed, counted on the taker. notices, visits, empty: decided
// connection moves sent to their taker, taken there, and not begun there.
struct Counts {
    std::atomic<uint64_t> probes{}, notices{}, wakes{}, timers{}, visits{}, empty{},
        candidates{}, attempts{}, refusals{}, moves{}, writes{}, control_ns{}, cost_ns{},
        matches{}, last_price{}, last_gain{}, levels{};
    // Why a comparison ended without a move, and what kind of move it was.
    std::atomic<uint64_t> unsure{}, unpaid{}, to_busy{}, to_idle{}, clients{}, useless{};
    // The parts of the last price: what such a move costs, the attempt before it, what the giver's last move
    // has not earned yet.
    std::atomic<uint64_t> price_cost{}, price_failed{}, price_unearned{};
    static void add(std::atomic<uint64_t>& counter, uint64_t n = 1) {
        counter.fetch_add(n, std::memory_order_relaxed);
    }
};

class Controller {
    using Word = shard_seal::Word;
    static constexpr unsigned bits = std::numeric_limits<uint64_t>::digits;
    static constexpr unsigned words = (Word::kWorkers + bits - 1) / bits;
    static constexpr unsigned nobody = UINT32_MAX;
    static constexpr auto relaxed = std::memory_order_relaxed;

    // What a worker has done so far.
    struct Tally {
        uint64_t owner = 0, work = 0, begun = 0, parsed = 0, passes = 0, stamp = 0;
    };
    // The same, for others to read.
    struct Shown {
        std::atomic<uint64_t> owner{}, work{}, begun{}, parsed{}, passes{}, stamp{};
        void store(const Tally& t) {
            owner.store(t.owner,relaxed);
            work.store(t.work,relaxed);
            begun.store(t.begun,relaxed);
            parsed.store(t.parsed,relaxed);
            passes.store(t.passes,relaxed);
            stamp.store(t.stamp,relaxed);
        }
        Tally load() const {
            return {owner.load(relaxed),work.load(relaxed),begun.load(relaxed),parsed.load(relaxed),
                    passes.load(relaxed),stamp.load(relaxed)};
        }
    };
    // A worker's line: its totals at the end of its last pass, for whoever compares itself with it. `then` is where it
    // stood a gather of passes ago or two, so that a reader that keeps no notes knows its recent rates as well.
    struct alignas(64) Line {
        Shown now;
        // How many of its ordinary commands its average command is worth, in 65536ths (see worth()).
        std::atomic<uint64_t> worth{65536};
        std::atomic<bool> valid{true};
        alignas(64) Shown then;
        alignas(64) Tally next{};  // the writer's: what `then` becomes at the next gather of passes
        uint32_t since = 0;
    };
    struct Rates {
        double owner = 0, work = 0, begun = 0, parsed = 0;  // per ns
        double wait = 0;    // what somebody who arrives waits for (see waiting())
        double worth = 1;   // of its average command, in ordinary ones
    };

    // A decided move of connections on its way to the taker, which reserves the room for them. One slot per giver.
    struct alignas(64) Offer {
        std::atomic<bool> occupied{false};
        std::atomic<int> answer{0};  // 1: begun, 2: not begun
        Proposal p{};
        Connections bid;
    };
    // What a worker knows about one of its shards of late: what it took, its commands, and how many of them were timed.
    struct Share {
        Charge at{};
        uint64_t begun_at = 0;
        Steady time, commands, timed;
    };
    // Commands of A against commands of B over the intervals of a comparison: all of them, the least difference in an
    // interval, and the most of A's.
    struct Lead {
        double mine = 0, theirs = 0;
        double least = std::numeric_limits<double>::infinity(), most = 0;  // per ns
        void add(double a, double b, double dt) {
            mine += a;
            theirs += b;
            least = std::min(least,(a - b) / dt);
            most = std::max(most,a / dt);
        }
    };
    // One shard of the giver in a comparison: where it stood when that began and at the last look, and the most commands
    // per ns that it had in an interval.
    struct Part {
        unsigned sid;
        Charge first;
        uint64_t begun_first, begun_at;
        double most;
    };
    // A comparison with one peer: intervals in a row, as long as they agree. A worker runs the same comparison at several
    // lengths side by side, each with intervals twice as long as the one before. A strong difference is certain at the
    // shortest, a gather of intervals after it began and whatever was before; a weak one drowns there in the noise of few
    // commands and shows at some longer length. No single length can do both, and none has to be found.
    static constexpr uint64_t square = uint64_t{rounds::width} * rounds::width;
    static constexpr unsigned lengths = std::bit_width(square);  // up to a gather of gathers of the shortest
    struct Trial {
        unsigned to = nobody, n = 0;
        bool connections = false;              // the taker was chosen for connections, not for a shard
        uint64_t due = 0, interval = 0;        // when it looks again
        uint64_t route = 0, peer_route = 0, topology = 0;
        Tally mine{}, theirs{}, mine0{}, theirs0{};
        // Commands begun, in ordinary ones of A, and in the interval with the least difference this as a part of both.
        Lead begun;
        double tilt = 1;
        double speed = 1;                      // what an ordinary command takes on B's kind of core, against A's
        double spent = 0;                      // wait already spent on attempts that were given up
        uint64_t counted_at = 0;               // commands read when its connections were counted
        unsigned recount = 0;                  // they are not counted again before so many intervals
        std::vector<Part> own;                 // its shards
    };
    // A shard that came here, what one of its commands took where it came from, and what it took here in a first comparison,
    // which ended at `seen`.
    struct Arrival {
        unsigned sid, from;
        double each, here = 0;
        uint64_t seen = 0;
    };
    enum class Wait : uint8_t { None, Sent, Moving };
    struct alignas(64) Worker {
        // How its attempts ended: one count per settled move it gave, the lowest bit says whether it moved.
        std::atomic<uint64_t> settled{};
        alignas(64) std::atomic<uint64_t> inbox[words]{};
        Offer offer;
        alignas(64) unsigned giver = 0;
        uint64_t passes = 0, look = 0, seen_settled = 0;
        Steady steps, spent;            // how often a comparison of this worker went on in a look, and what the look took
        uint32_t looks = 0;
        uint64_t shortest = 0;          // the shortest interval that follows from that (see open()), 0: not known yet
        double worth = 1;
        // After an attempt that was given up the next one waits for as many new gathers as there were failures in
        // a row, twice as many each time: what made it fail may last, and every attempt takes all workers through
        // a round. For shards and for connections, each: what keeps a connection says nothing about a shard.
        uint32_t failures[2]{};
        uint64_t hold[2]{};
        // The attempt under way: how far it is, which comparison made it, and at what price.
        Wait waiting = Wait::None;
        bool client = false;                        // of connections
        unsigned deciding = 0, counting = lengths;  // and which one has counted the connections once
        uint64_t quote = 0, lasted = 0;             // and how long its intervals were
        std::array<Trial,lengths> trials;
        std::vector<Share> shards;
        std::vector<unsigned> own;      // the shards of this worker, as of this route
        uint64_t own_route = UINT64_MAX;
        std::vector<Arrival> arrived;
        // Everybody's rates as of the last survey, at which route that was, and so many openings ago.
        std::vector<Rates> seen;
        std::vector<std::pair<double,unsigned>> order;  // for a choice among them
        uint64_t surveyed = UINT64_MAX;
        uint32_t openings = 0;
        // What everybody did from one count to the next (see count_all()), and what commands take, by kind of core.
        struct Did {
            Tally at{}, next{};      // its totals at the last count, and at this one
            double busy = 0, started = 0;  // in this interval: its part of the time at work, and commands begun
            Steady time;             // its owner time
            // For the listener (see burdens()): what it has more to do than the one with the least of it.
            Certain owns, asks;
            double ahead = 0;
            double begun = 0;        // ordinary commands begun, of late
            double part = 0;         // of all commands begun
            double read = 0;         // commands read since the last count
            // How much one of its connections sends against an average one: the mean over a gather of counts, and how far
            // single counts are from it.
            double mean = 1, variance = 1;
            double activity = 1;     // what of that counts
            double connections = 0;  // and what its connections come to, in average ones
        };
        struct Bill {
            struct { double owner = 0, begun = 0, other = 0, parsed = 0; } now;  // in this interval
            Steady owner, begun, other, parsed;
            static double per(const Steady& a, const Steady& b) { return b.value() > 0 ? a.value() / b.value() : 0; }
            double command() const { return per(owner,begun); }
            double request() const { return per(other,parsed); }
            void close(bool period) {
                owner.add(now.owner);
                begun.add(now.begun);
                other.add(now.other);
                parsed.add(now.parsed);
                now = {};
                if (period)
                    for (auto* x : {&owner,&begun,&other,&parsed}) x->turn();
            }
        };
        std::vector<Did> did;
        std::vector<Bill> bills;
        uint64_t counted = 0, count_due = 0;
        uint32_t counts = 0;
        // All owner work against all reading and answering, and in connections' worth: the work of reading and answering an average one.
        double dear = 0, owned = 0;
        std::vector<Census> heads, heads_before;
        Counts stats;
        std::atomic<uint64_t> seal_cpu{};
        uint64_t cpu_cut = 0;
    };
    struct Ledger {
        Debt debt;
        Ratio k[2];
    };
    unsigned n_;
    bool keys_, clients_;  // which units may move
    std::unique_ptr<Worker[]> workers_;
    std::unique_ptr<Line[]> lines_;
    std::vector<Ledger> books_, client_books_;
    // What the last completed move of each kind cost, whoever made it: a better first price than a guess. This
    // and the books belong to whoever holds the lock, and to the one move in flight until it is settled.
    Debt::Cost last_cost_[2];
    std::mutex decision_;
    std::atomic<uint64_t> flight_{};
    Proposal pending_{};
    uint64_t held_cut_ = 0;
    Ledger& book(unsigned a, unsigned b, bool connection = false) {
        auto& ledger = connection ? client_books_ : books_;
        return ledger[std::max(a,b) * (std::max(a,b)-1) / 2 + std::min(a,b)];
    }

    static bool pending(const Worker& w) {
        for (auto& word : w.inbox)
            if (word.load(std::memory_order_acquire)) return true;
        return false;
    }
    // Only the recipient clears bits. One giver per call, in cyclic order.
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

    static double over(uint64_t now, uint64_t then) { return now > then ? double(now - then) : 0.0; }
    template<class Host>
    static bool asleep(Host& host, unsigned id) {
        if constexpr (requires { host.parked(id); }) return host.parked(id);
        else return true;
    }
    template<class Host>
    static uint64_t parsed(Host& host, unsigned id) {
        if constexpr (requires { host.parsed(id); }) return host.parsed(id);
        else return 0;
    }
    // A peer's totals. What a worker inside a pass has not published yet counts as work, and all of it as owner
    // work: a peer in a long command is no idle taker. One that sleeps has nothing unpublished.
    template<class Host>
    Tally read(Host& host, unsigned id, uint64_t now) const {
        Tally t = lines_[id].now.load();
        if (t.stamp && now > t.stamp && !asleep(host,id)) {
            t.owner += now - t.stamp;
            t.work += now - t.stamp;
        }
        return t;
    }
    // What somebody who arrives waits for: the worker's pass, as often as he finds it at work. It still tells two
    // workers apart that are both at work all the time, when their time at work says nothing.
    static double waiting(double work, double passes, double span) {
        return (passes ? work / passes : work) * std::min(1.0,work / span);
    }
    // Its rates since it stood at `then`. A worker that never worked has none.
    static Rates rates(const Tally& t, const Tally& then, uint64_t now) {
        if (!then.stamp || now <= then.stamp) return {};
        const double span = double(now - then.stamp), work = over(t.work,then.work), passes = over(t.passes,then.passes);
        return {over(t.owner,then.owner) / span, work / span, over(t.begun,then.begun) / span,
                over(t.parsed,then.parsed) / span, waiting(work,passes,span)};
    }
    Rates recent(const Tally& t, unsigned id, uint64_t now) const { return rates(t,lines_[id].then.load(),now); }
    void publish(Line& l, const Tally& t) {
        l.now.store(t);
        if (l.next.stamp && ++l.since < rounds::width) return;
        l.then.store(l.next.stamp ? l.next : t);
        l.next = t;
        l.since = 0;
    }

    // Before anybody has measured one: a move has four steps (every worker sees the round, answers it, sees the seal,
    // answers it; a connection: its last replies go out, it is taken in there, and both workers see that), each at the end of a pass.
    // The unit waits for that time, and every command that names a shard meanwhile for half of it on average.
    // `rate`: commands of the shard per ns.
    uint64_t price(const Ledger& ledger, int direction, bool client, uint64_t pass, double rate, unsigned count,
                   uint64_t now, Counts& stats) const {
        const auto steps = rounds::multiply<uint64_t>(pass,4);
        Debt::Cost cold = last_cost_[client];
        if (!cold.own) cold = {std::max<uint64_t>(1,steps),client ? 0 : double(steps)*double(steps)/2};
        const auto base = rounds::multiply<uint64_t>(ledger.debt.base(cold,direction).total(rate),std::max(1u,count));
        const auto owed = ledger.debt.unearned(direction,now);
        stats.price_cost.store(base,relaxed);
        stats.price_failed.store(ledger.debt.failed,relaxed);
        stats.price_unearned.store(owed,relaxed);
        return std::max<uint64_t>(1,rounds::add(rounds::add(base,ledger.debt.failed),owed));
    }

    // `own`: what the unit waited and the workers spent, `others`: what everybody else waited who was held up.
    void settle(const Proposal& p, bool moved, uint64_t own, uint64_t others, uint64_t now) {
        const int dir = p.from < p.to ? 1 : -1;
        const bool client = p.client != 0;
        const auto whole = rounds::add(own,others);
        auto& ledger = book(p.from,p.to,client);
        auto& giver = workers_[p.from];
        auto& stats = workers_[p.to].stats;
        Counts::add(stats.cost_ns,whole);
        Counts::add(moved ? stats.moves : stats.refusals);
        if (moved) {
            // This move undoes one that had not paid for itself yet.
            if (ledger.debt.unearned(dir,p.started)) Counts::add(stats.useless);
            // The next quote is per connection, rounded up, or per command that names the shard.
            Debt::Cost cost{p.count ? 1+(own-1)/p.count : own,p.rate > 0 ? double(others)/p.rate : 0};
            if (!client && p.rate <= 0) cost.own = whole;
            ledger.debt.success(dir,cost,whole,now,p.window ? double(p.gain) / double(p.window) : 0);
            if (client) Counts::add(stats.clients,p.count);
            else Counts::add(p.idle ? stats.to_idle : stats.to_busy);
            last_cost_[client] = cost;
            // The taker completes the move of a shard, so this is its own note. It has room for every shard.
            auto& notes = workers_[p.to].arrived;
            if (!client && p.each > 0 && notes.size() < notes.capacity()) notes.push_back({p.sid,p.from,p.each});
        } else ledger.debt.failure(whole);  // a bundle that was given up leaves its whole cost
        giver.settled.store((giver.settled.load(relaxed) + 2) | 1,relaxed);
        if (!moved) giver.settled.fetch_and(~uint64_t{1},relaxed);
    }

    // What a command of a shard took between two looks: its commands are counted exactly, and one in a gather is timed.
    // Gathers that name one shard alone are timed as a whole. 0: nothing was timed.
    static double price(const Charge& now, const Charge& then, double commands) {
        const double exact = over(now.exact,then.exact), timed = over(now.sample,then.sample), hits = over(now.hits,then.hits);
        if (!exact && hits) return timed / hits;
        return commands ? (exact + rounds::width*timed) / commands : 0;
    }
    // All that the giver's shards took since the comparison began, by their own prices. Together it was the owner time.
    template<class Host>
    static double taken(Host& host, const Trial& t, const Snapshot& s) {
        double all = 0;
        for (const auto& part : t.own) {
            const double commands = over(host.begun(part.sid),part.begun_first);
            all += commands * price(s.shards[part.sid],part.first,commands);
        }
        return all;
    }

    // A shard that came here: what one of its commands takes now, against what it took on its old worker. Both are
    // averages over a whole comparison. One command in a gather is timed, and a gather of timed ones is an average. It is
    // measured in two comparisons, one after the other, and the lower one counts: nobody measures it again, so with one alone a
    // command of seconds in just that time would keep all other shards from going this way for good.
    template<class Host>
    void match(Host& host, unsigned id, const Snapshot& s, const Tally& mine, const Trial& t) {
        auto& w = workers_[id];
        if (w.arrived.empty() || t.own.empty() || t.route != s.route) return;
        std::unique_lock lock(decision_,std::try_to_lock);
        if (!lock || flight_.load(std::memory_order_acquire)) return;
        const double all = taken(host,t,s), owner = over(mine.owner,t.mine0.owner);
        const auto known = [&](Arrival& a) {
            if (host.owner(a.sid) != id) return true;  // it has left again
            for (const auto& part : t.own) {
                if (part.sid != a.sid) continue;
                const double commands = over(host.begun(a.sid),part.begun_first);
                const double each = all ? price(s.shards[a.sid],part.first,commands) * owner / all : 0;
                if (commands < double(square) || each <= 0) return false;
                if (!a.seen) {
                    a.here = each;
                    a.seen = s.stamp;
                    return false;
                }
                if (t.mine0.stamp < a.seen) return false;
                book(a.from,id).k[a.from < id] = {std::min(each,a.here),a.each};
                Counts::add(w.stats.matches);
                return true;
            }
            return false;
        };
        for (size_t i=0; i<w.arrived.size();) {
            if (!known(w.arrived[i])) { ++i; continue; }
            w.arrived[i] = w.arrived.back();
            w.arrived.pop_back();
        }
    }

    // How many of its ordinary commands a worker's average command is worth. A swing in the worker's speed moves all its
    // shards alike and leaves the number alone; a shard of long commands raises it. With it the count of commands
    // knows what they lastingly cost, and a worker with one shard of dear commands counts for what it has to do,
    // like one with a hot key. Ordinary is what is left without the one shard that stands out most, the one whose
    // part of the time differs most from its part of the commands; of two, the dearer one.
    // Its time is an estimate from timed commands. As long as there are few of the ordinary ones it stays near what the
    // counts say: a gather of timed ones for each shard weighs as much as the assumption that all commands are alike. So
    // chance alone makes an error of a fifth of a shard at most, with any number of samples, and no difference of a whole
    // shard comes from it. (Of the ordinary ones: beside a hot shard they are few, and what is known of the hot one does
    // not tell what an ordinary command takes.)
    static double worth(const Worker& w) {
        double time = 0, commands = 0, timed = 0;
        unsigned loaded = 0;
        for (unsigned sid : w.own) {
            const auto& share = w.shards[sid];
            time += share.time.value();
            commands += share.commands.value();
            timed += share.timed.value();
            loaded += share.commands.value() > 0;
        }
        if (loaded < 2 || time <= 0) return 1;
        double part = 0, more = 0, known = timed;
        for (unsigned sid : w.own) {
            const auto& share = w.shards[sid];
            const double count = share.commands.value() / commands, extra = share.time.value() / time - count;
            if (loaded == 2 ? extra > 0 : std::abs(extra) > std::abs(more)) {
                part = count;
                more = extra;
                known = timed - share.timed.value();
            }
        }
        more *= known / (known + rounds::width*double(loaded));
        return (1 - part) / (1 - part - more);
    }
    // What the shards took since the last look, whichever comparison looks.
    template<class Host>
    void learn(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        const bool anew = w.own_route != s.route;
        if (anew) {
            w.own.clear();  // it has room for every shard
            for (unsigned sid=0; sid<w.shards.size(); ++sid)
                if (host.owner(sid) == id) w.own.push_back(sid);
            w.own_route = s.route;
        }
        double timed = 0, most = 0;
        for (unsigned sid : w.own) {
            auto& share = w.shards[sid];
            const auto& now = s.shards[sid];
            const auto count = host.begun(sid);
            const double commands = over(count,std::exchange(share.begun_at,count));
            if (!anew) {
                share.commands.add(commands);
                share.time.add(over(now.estimate(),share.at.estimate()));
                // In a gather that names one shard all commands are timed, else one in a gather.
                share.timed.add(now.exact > share.at.exact ? commands : over(now.hits,share.at.hits));
            }
            share.at = now;
            timed += share.timed.sum;
            most = std::max(most,share.timed.sum);
        }
        // Two periods together have a gather of gathers of timed commands for each shard. One hot shard has as many in
        // no time, and the others have none yet: so it is not counted, up to as many again for each of these.
        if (2*(timed - most) > double(square)*double(w.own.size() - 1) || 2*timed > double(square)*double(square))
            for (unsigned sid : w.own) {
                auto& share = w.shards[sid];
                for (auto* x : {&share.time,&share.commands,&share.timed}) x->turn();
            }
        w.worth = worth(w);
        // A fixed-point number; the bounds are those of its range, not of a decision.
        lines_[id].worth.store(uint64_t(std::clamp(w.worth,1.0/65536,65536.0) * 65536),relaxed);
    }
    double shown_worth(unsigned id) const { return double(lines_[id].worth.load(relaxed)) / 65536; }

    // Workers on cores of different kinds take a different time for the same command, for good: that is no swing. A
    // host that knows kinds names each worker's (small numbers from 0); what an ordinary command takes on a kind is
    // averaged over all its workers, so that the swing of one of them hardly shows. 1 where nothing is known.
    template<class Host>
    static unsigned kind(Host& host, unsigned id) {
        if constexpr (requires { host.kind(id); }) return host.kind(id);
        else return 0;
    }
    static double speed(const Worker& w, unsigned a, unsigned b) {
        const double here = w.bills[a].command(), there = w.bills[b].command();
        return a != b && here > 0 && there > 0 ? there / here : 1;
    }

    // What everybody did since the last count, over one and the same time. An interval is over when everybody has ended a pass in
    // it or slept through it. So a pass lies in one interval, however long it takes, and nobody is judged by one that is not over
    // yet: a worker inside a long command has nothing to show meanwhile and would look like an idle one.
    //
    // Owner work and connections are added up here, so everybody has to weigh them alike. A worker's own prices will not do: one
    // with much owner work and one with many connections can then both have more than the other, and connections go round
    // for ever. So prices are those of all workers on a kind of core, over a gather of counts, for they are to describe the
    // workload and not the moment (which of the workers is behind changes all the time, and that one pays less for a command).
    //
    // Nor will the commands that a worker reads at the moment. They say how fast it is: its connections wait for their replies,
    // so a worker that is quick gets more commands from the same connections and one that is behind gets fewer. So connections
    // count by their number. By how much they send only if the worker's state does not explain it (if they send much although
    // one waits long there, or little although one does not), and as far as it lies outside of its own scatter: ten busy
    // ones beside idle ones show in some seconds, the speed of a worker does not.
    template<class Host>
    void count_all(Host& host, unsigned id, uint64_t now) {
        auto& w = workers_[id];
        if (now < w.count_due || !w.shortest) return;
        const uint64_t usual = rounds::multiply<uint64_t>(w.shortest,rounds::width);
        const bool first = !w.counted;
        for (unsigned p=0; p<n_; ++p) {
            auto& did = w.did[p];
            did.next = lines_[p].now.load();
            if (first || p == id || did.next.passes != did.at.passes || asleep(host,p)) continue;
            w.count_due = rounds::add(now,w.shortest);
            return;
        }
        const double span = first ? 0 : over(now,w.counted);
        const bool period = ++w.counts >= rounds::width;
        if (period) w.counts = 0;
        w.counted = now;
        w.count_due = rounds::add(now,usual);
        double begun = 0, parsed = 0, connections = 0, started = 0;
        for (unsigned p=0; p<n_; ++p) {
            auto& did = w.did[p];
            const Tally t = did.next, then = first ? t : did.at;
            did.at = t;
            did.connections = double(host.connections(p));
            connections += did.connections;
            const double work = over(t.work,then.work), commands = over(t.begun,then.begun);
            const double owned = over(t.owner,then.owner), other = std::max(0.0,work - owned);
            did.time.add(owned);
            if (period) did.time.turn();
            did.read = over(t.parsed,then.parsed);
            // One that has slept for as long as a whole interval has no load any more.
            const bool rests = now > t.stamp && now - t.stamp >= usual && asleep(host,p);
            did.busy = span > 0 && !rests ? std::min(1.0,work / span) : 0;
            did.started = commands;
            did.begun = did.begun/2 + commands * std::max(1.0,shown_worth(p));
            auto& bill = w.bills[kind(host,p)].now;
            bill.owner += owned;
            bill.begun += commands * shown_worth(p);
            bill.other += other;
            bill.parsed += did.read;
            parsed += did.read;
            begun += did.begun;
            started += did.started;
        }
        for (auto& bill : w.bills) bill.close(period);
        double wait = 0;
        for (const auto& r : w.seen)
            if (std::isfinite(r.wait)) wait += r.wait / n_;
        // All owner work against all reading and answering, at what the two take on this kind of core. (Not the price of a
        // command against that of a request: a command of several keys is read once and begun on several shards.)
        const auto& bill = w.bills[kind(host,id)];
        double owner = 0, other = 0, served = 0;
        for (const auto& b : w.bills) {
            owner += b.begun.value() * bill.command();
            other += b.parsed.value() * bill.request();
            served += b.other.value();
        }
        w.dear = other > 0 ? owner / other : 0;
        w.owned = connections * w.dear;
        for (unsigned p=0; p<n_; ++p) {
            auto& did = w.did[p];
            did.part = begun > 0 ? did.begun / begun : 0;
            if (parsed > 0 && did.connections > 0) {
                const double off = did.read / did.connections * connections / parsed - did.mean;
                did.mean += off / rounds::width;
                did.variance += (off*off - did.variance) / rounds::width;
            }
            const double beyond = std::max(0.0,std::abs(did.mean - 1) - std::sqrt(did.variance));
            did.activity = (did.mean > 1) != (w.seen[p].wait > wait) ? 1 : did.mean > 1 ? 1 + beyond : 1 - beyond;
        }
        // For the listener. By commands from this interval alone, and as often as somebody who arrives finds the worker at work. They
        // are not weighed: a weight is an estimate, and the same command takes twice as long on one shard as on another, for as long
        // as a load lasts (it depends on where its lines lie in the caches). By owner time over the whole gather, because it
        // swings with the worker's speed.
        double least_time = Certain::all, least_started = Certain::all, least_asked = Certain::all;
        const auto asked = [](const auto& did) { return did.busy * (did.activity - 1) * did.connections; };
        for (const auto& did : w.did) {
            least_time = std::min(least_time,did.time.value());
            least_started = std::min(least_started,did.started);
            least_asked = std::min(least_asked,asked(did));
        }
        for (auto& did : w.did) {
            did.owns.add(started > 0 ? did.busy * (did.started - least_started) / started : 0);
            did.asks.add(asked(did) - least_asked);
            did.ahead = served > 0 ? (did.time.value() - least_time) / served : 0;
            did.connections *= did.activity;
        }
    }
    // What a worker has to do, in connections' worth and in time of the asking worker's kind of core.
    template<class Host>
    static double todo(Host& host, const Worker& w, unsigned id, unsigned p) {
        return (w.did[p].part*w.owned + w.did[p].connections) * speed(w,kind(host,id),kind(host,p));
    }
    // What everybody will have to do who has less than this one, once its surplus is shared out among them: the mean of it and
    // all that are below. Whoever turns out to be above drops out.
    template<class Host>
    double level(Host& host, const Worker& w, unsigned id) const {
        const double mine = todo(host,w,id,id);
        for (double at = mine;;) {
            double sum = mine;
            unsigned n = 1;
            for (unsigned p=0; p<n_; ++p) {
                if (p == id || w.seen[p].wait >= w.seen[id].wait) continue;
                const double work = todo(host,w,id,p);
                if (work < at) { sum += work; ++n; }
            }
            if (sum/n >= at) return at;
            at = sum/n;
        }
    }

    // Everybody's rates, for the choice of a taker. That choice is a hint and the gather decides, while another worker's
    // line has to come over from its core. So all of them are read once in a gather of openings and after a change of
    // this worker's own routes, not each time: else the cost of a look, and with it the length of an interval, would grow
    // with the number of workers.
    template<class Host>
    void survey(Host& host, unsigned id, const Snapshot& s, uint64_t now) {
        auto& w = workers_[id];  // which has its own rates in place
        if (w.surveyed == s.route && ++w.openings < rounds::width) return;
        w.surveyed = s.route;
        w.openings = 0;
        for (unsigned peer=0; peer<n_; ++peer) {
            if (peer == id) continue;
            auto& r = w.seen[peer];
            r = recent(read(host,peer,now),peer,now);
            r.worth = shown_worth(peer);
            // One that sleeps now has passes of length nothing, whatever its last ones were. (If it only sleeps
            // between two passes, the gather will tell.) One without a valid clock is no taker.
            if (asleep(host,peer)) r.wait = 0;
            if (!lines_[peer].valid.load(relaxed)) r.wait = std::numeric_limits<double>::infinity();
        }
        Counts::add(w.stats.probes,n_-1);
    }
    // Opens a comparison: chooses the taker among the workers where one waits less than here.
    // For a shard it goes by owner work, by count. For connections it goes by all that a worker has to do. The two can lead
    // to different workers, and the first can be no help for the second kind of unit; so if both may move, a comparison that
    // came to nothing hands the choice to the other kind.
    template<class Host>
    void open(Host& host, unsigned id, const Snapshot& s, const Tally& mine, unsigned length) {
        auto& w = workers_[id];
        auto& t = w.trials[length];
        const uint64_t now = std::max<uint64_t>(host.clock(),s.stamp);
        auto me = recent(mine,id,s.stamp);
        me.worth = shown_worth(id);
        w.seen[id] = me;
        survey(host,id,s,now);
        count_all(host,id,now);
        const bool connections = clients_ && (!keys_ || !t.connections);  // which kind of unit chooses this time
        // The one with most gives to the one with least, the second to the second and so on: if all chose the same taker, each move
        // to it would undo what the others know. Who is in the lower half himself turns to the one with least.
        auto work = [&](unsigned p) {
            const auto& r = w.seen[p];
            return connections ? todo(host,w,id,p)
                               : r.begun*(p == id ? r.worth : std::max(1.0,r.worth))*speed(w,kind(host,id),kind(host,p));
        };
        const double here = work(id);
        unsigned above = 0;
        w.order.clear();  // it has room for all
        for (unsigned peer=0; peer<n_; ++peer) {
            if (peer == id) continue;
            const double there = work(peer);
            above += there > here;
            const auto& r = w.seen[peer];
            if (r.wait >= me.wait || (!connections && r.owner >= me.owner)) continue;
            w.order.push_back({there,peer});
        }
        unsigned to = nobody;
        double faster = 1;
        if (!w.order.empty()) {
            const auto place = w.order.begin() + (above < w.order.size() && 2*above < n_ ? above : 0);
            std::nth_element(w.order.begin(),place,w.order.end());
            to = place->second;
            faster = speed(w,kind(host,id),kind(host,to));
        }
        // An interval is so long that all looking together (the lengths add up to less than twice the shortest) takes no
        // more than one part in a gather of gathers of this worker's time, by what it has taken of late. It is one pass at least,
        // because a worker looks when a pass ends. That has to do: where passes take longer, or come seldom, a longer length
        // sees enough of them. (It is not made longer for that: the mean time from pass to pass is that of the longest pause
        // or command among them, and a load that came after a quiet minute was relieved a minute late.)
        // The first looks only find out what looking takes.
        t.interval = rounds::multiply<uint64_t>(std::max<uint64_t>(1,w.shortest),uint64_t{1} << length);
        t.due = rounds::add(s.stamp,t.interval);
        t.connections = connections;
        t.to = nobody;
        t.own.clear();
        if (to == nobody || !w.shortest) return;
        try {
            t.own.reserve(w.own.size());
        } catch (const std::bad_alloc&) {
            return;
        }
        for (unsigned sid : w.own) {
            const auto count = host.begun(sid);
            t.own.push_back({sid,s.shards[sid],count,count,0});
        }
        t.to = to;
        t.n = t.recount = 0;
        t.route = s.route;
        t.peer_route = host.route(to);
        t.topology = host.topology();
        t.mine = t.mine0 = mine;
        t.theirs = t.theirs0 = read(host,to,now);
        t.begun = {};
        t.tilt = 1;
        t.speed = faster;
        t.spent = 0;
        Counts::add(w.stats.levels);
    }

    // In connections' worth, by the last count: all owner work of the two, and how many more connections A has than B.
    static double both(const Worker& w, unsigned id, const Trial& t) { return (w.did[id].part + w.did[t.to].part) * w.owned; }
    static double more_connections(const Worker& w, unsigned id, const Trial& t) {
        return w.did[id].connections - w.did[t.to].connections*t.speed;
    }
    // One more interval of the comparison. False: it is over, no unit can leave any more.
    template<class Host>
    bool sample(Host& host, unsigned id, const Snapshot& s, const Tally& mine, Trial& t) {
        const auto& w = workers_[id];
        const Tally theirs = read(host,t.to,std::max<uint64_t>(host.clock(),s.stamp));
        const double dt = over(mine.stamp,t.mine.stamp), passes = over(mine.passes,t.mine.passes);
        if (!dt || !passes) return true;
        const double begun = over(mine.begun,t.mine.begun);
        const double peer_owner = over(theirs.owner,t.theirs.owner);
        const double peer_begun = over(theirs.begun,t.theirs.begun);
        // A peer that was at owner work for the whole interval (inside a long command, as far as anybody knows) is
        // no taker.
        if (peer_owner >= dt) return false;
        double lightest = std::numeric_limits<double>::infinity();
        for (auto& part : t.own) {
            const auto count = host.begun(part.sid);
            part.most = std::max(part.most,over(count,std::exchange(part.begun_at,count)) / dt);
            if (part.most) lightest = std::min(lightest,part.most);
        }
        const double ours = begun*w.worth, others = peer_begun*std::max(1.0,shown_worth(t.to))*t.speed;
        t.begun.add(ours,others,dt);
        t.tilt = std::min(t.tilt,ours+others > 0 ? (ours-others) / (ours+others) : 0);
        t.mine = mine;
        t.theirs = theirs;
        ++t.n;
        // It goes on as long as a unit could leave. The least difference can only fall and what a unit has at most can only
        // rise: what one interval has ruled out stays ruled out, so the comparison ends there.
        const double span = over(mine.stamp,t.mine0.stamp), owner = over(mine.owner,t.mine0.owner);
        const double work = over(mine.work,t.mine0.work);
        if (waiting(work,over(mine.passes,t.mine0.passes),span) <=
            waiting(over(theirs.work,t.theirs0.work),over(theirs.passes,t.theirs0.passes),span)) return false;
        if (keys_ && owner > over(theirs.owner,t.theirs0.owner) && t.begun.least > lightest) return true;
        return clients_ && t.tilt*both(w,id,t) + more_connections(w,id,t) > 0;
    }

    // A full gather agrees so far. Which unit saves the most wait for its price, and does it pay? False: the comparison is
    // over, and `why` counts it.
    template<class Host>
    bool weigh(Host& host, unsigned id, const Snapshot& s, const Tally& mine, unsigned length, std::atomic<uint64_t>*& why) {
        auto& w = workers_[id];
        auto& t = w.trials[length];
        std::unique_lock lock(decision_,std::try_to_lock);
        if (!lock || flight_.load(std::memory_order_acquire)) return true;  // the gather goes on meanwhile
        const unsigned to = t.to;
        const int dir = id < to ? 1 : -1;
        const double span = over(mine.stamp,t.mine0.stamp), passes = over(mine.passes,t.mine0.passes);
        const double owner = over(mine.owner,t.mine0.owner), work = over(mine.work,t.mine0.work);
        const double begun = over(mine.begun,t.mine0.begun), read_in = over(mine.parsed,t.mine0.parsed);
        const double peer_owner = over(t.theirs.owner,t.theirs0.owner), peer_work = over(t.theirs.work,t.theirs0.work);
        const double peer_begun = over(t.theirs.begun,t.theirs0.begun), peer_read = over(t.theirs.parsed,t.theirs0.parsed);
        const double peer_passes = over(t.theirs.passes,t.theirs0.passes);
        // Owner time over the whole gather: what A did more than B, per ns. A worker's time swings with its speed for
        // seconds, so single intervals of it agree or not by chance; that they all agree is asked of the counts
        // below, which do not swing.
        const double more_owner = (owner - peer_owner) / span;
        // How much longer one waits at A than at B, and what a pass of B gains per ns added to it: while B works a
        // unit off, its own owner work goes on arriving, so its pass gets longer by one over the part of its time
        // that is not owner work.
        const double room = waiting(work,passes,span) - waiting(peer_work,peer_passes,span);
        const double gains = span > peer_owner ? span / (span - peer_owner) : 0;
        if (room <= 0 || !gains) return false;
        // Who waits for a pass: the commands it handles. Relief is worth most where the passes are fullest, and
        // nothing between two workers that are alike. (A's pass gets shorter by more than the unit's bare time, as
        // B's gets longer by more: less of its own work arrives meanwhile. Both are left out here; the guard on
        // the wait counts B's.)
        const double mine_wait = (begun + read_in) / passes;
        const double their_wait = peer_passes ? (peer_begun + peer_read) / peer_passes : 0;
        const uint64_t pass = uint64_t(work / passes);
        // What A has begun more than B, in ordinary commands of A, at what one of these takes: the least in any interval.
        const double usual = begun ? owner / begun / w.worth : 0;
        const double least_begun = t.begun.least * usual;
        struct Best {
            double wait = 0, per_price = 0, rate = 0, each = 0;
            uint64_t price = 0;
            unsigned sid = nobody;
            bool client = false;
        } best;
        bool helps = false;
        auto offer = [&](double saved, uint64_t quote, unsigned sid, bool client, double rate = 0, double each = 0) {
            const double wait = saved - t.spent;
            if (saved > 0) helps = true;
            if (wait < 2 * double(quote) || wait / double(quote) <= best.per_price) return;
            best = {wait,wait / double(quote),rate,each,quote,sid,client};
        };
        // What the two could even out between them, half of the difference, has to be worth a move: at least one part in a
        // gather of A's work. A worker's speed swings by more than that all the time, so nobody can tell less. Without
        // this the longest comparisons go on finding differences, and it never gets quiet.
        const double worthwhile = work / span / rounds::width;
        // Of the shards that could leave: all together, over the gather and at most in an interval.
        double loose = 0, loose_most = 0;
        if (keys_ && more_owner / 2 > worthwhile && !t.own.empty()) {
            const bool certain = least_begun / 2 > worthwhile && s.stamp >= w.hold[0];
            auto& ledger = book(id,to);
            const double k = ledger.k[dir > 0].dearer();
            const double waiters = mine_wait - k*their_wait;
            const double shards = taken(host,t,s);
            for (const auto& part : t.own) {
                const unsigned sid = part.sid;
                // What the shard took over the gather, per ns, and in a pass. And its commands at most, in one interval,
                // at the ordinary price at least: that its commands seem cheaper is an estimate, and may be chance.
                const double rate = over(host.begun(sid),part.begun_first) / span;
                const double each = shards ? price(s.shards[sid],part.first,rate*span) * owner / shards : 0;
                const double took = rate*each, most = part.most * std::max(usual,each);
                if (!(took > 0 && more_owner > k*took)) continue;
                loose += took;
                loose_most += most;
                const double in_pass = took * span / passes;
                if (room <= k*in_pass*gains) continue;
                if (!certain || least_begun <= k*most) continue;
                const double moved = std::min({took*span,(more_owner - k*took)*span,(room - k*in_pass*gains)*passes});
                offer(moved*waiters,price(ledger,dir,false,pass,rate,1,mine.stamp,w.stats),sid,false,rate,each);
            }
            // As long as a move is given up again and again, its shard stays for all that anybody knows.
            if (w.failures[0]) loose = loose_most = 0;
        }
        if constexpr (requires { host.census(id,w.heads); }) {
            // A's time for its connections, per ns and per command read.
            const double serving = (work > owner ? work - owner : 0) / span;
            const double asks = w.did[id].connections;  // of A's connections, in average ones
            if (clients_ && s.stamp >= w.hold[1] && read_in && serving > 0 && asks > 0) {
                auto& ledger = book(id,to,true);
                const double k = ledger.k[dir > 0].dearer();
                const double waiters = mine_wait - k*their_wait;
                // What A has more to do than B, in connections' worth: owner work by the commands begun, and what the connections
                // ask for. Time at work says nothing when both are at work all the time. Owner work that shards can still
                // take away does not count: connections leave for what stays, or they would have to come back when the
                // shards have left.
                auto stays = [](double x, double leaves) { return x > 0 ? std::max(0.0,x - leaves) : x; };
                const double connections = more_connections(w,id,t), owned = both(w,id,t);
                const double sum = t.begun.mine + t.begun.theirs;
                const double freed = usual > 0 && sum > 0 ? owned / sum * span / usual : 0;  // for a ns of owner time per ns
                const double more = stays(sum > 0 ? (t.begun.mine - t.begun.theirs) / sum * owned : 0,loose*freed) + connections;
                // That A has more, by more than a connection, has to be certain: every interval says so. How much more is known
                // from all of the gather, and far better than from one interval.
                const double least = stays(t.tilt*owned,loose_most*freed) + connections;
                const double average = 1.0 / double(std::max<uint64_t>(1,host.connections(id)));
                const bool certain = least > std::max(k*average*asks,2*(asks + w.did[id].part*w.owned)/rounds::width);
                // The wait saved by a bundle that sent `share` of the commands read; nothing if it must not move.
                auto saves = [&](double share) {
                    const double takes = share*serving, in_pass = takes*span / passes;
                    if (!(certain && waiters > 0 && more > k*share*asks && room > k*in_pass*gains)) return 0.0;
                    return std::min({takes*span,(more/asks - k*share)*serving*span,(room - k*in_pass*gains)*passes}) * waiters;
                };
                // Would an average one pay, and more for its price than the best shard? Only then are they counted.
                double one = saves(average);
                // A connection has a home where its packets arrive. The listener leaves it there unless that worker has more than
                // twice the work of another one, and takes the one with the least otherwise (accept_place.h). As long as
                // both would be right by that rule, whoever has a home stays: a move would gain less than two queues cost.
                const bool settled = one > 0 && homely(host,w,id,to);
                if constexpr (requires { host.roaming(id); })
                    if (settled && !host.roaming(id)) one = 0;
                const auto quote = price(ledger,dir,true,pass,0,1,mine.stamp,w.stats);
                if (one > 0) helps = true;
                if (one - t.spent >= 2*double(quote) && (one - t.spent) / double(quote) > best.per_price &&
                    t.n >= t.recount && (w.counting == lengths || w.counting == length)) {
                    if (w.counting == lengths) {
                        // The first of two counts of each connection. The second follows at the next look, and the
                        // decision with it.
                        count(host,id,w.heads_before);
                        w.counting = length;
                        t.counted_at = mine.parsed;
                        return true;
                    }
                    if (mine.parsed == t.counted_at) return true;
                    count(host,id,w.heads);
                    w.counting = lengths;
                    t.recount = t.n + rounds::width;  // if this bundle does not go, not at every look
                    const double read_since = double(mine.parsed - t.counted_at);
                    // As many as fill B up to the level at which all will be once A's surplus is shared out. And no more than half
                    // of the difference, so that A is not left with less than B, nor than makes the waits alike.
                    const double fill = level(host,w,id) - todo(host,w,id,to);
                    const double part = std::min({std::max(average,fill / (k*asks)),more / ((1+k)*asks),
                                                  room * passes / ((1+k*gains)*serving*span)});
                    auto& bid = w.offer.occupied.load(std::memory_order_acquire) ? scratch_ : w.offer.bid;
                    bid.choose(w.heads_before,w.heads,uint64_t(read_since),part,[&](const Connections::Item& row) {
                        if constexpr (requires { host.homed(row); }) return settled && host.homed(row);
                        else return false;
                    });
                    // One whose packets arrive at this worker's core waits in two queues when it is served elsewhere: here
                    // for its packets as before, and there for that worker's pass. (The same reason keeps a new
                    // connection at home, accept_place.h.)
                    double home = 0;
                    if constexpr (requires { host.at_home(id,bid.order.front()); })
                        for (unsigned i=0; i<bid.count; ++i)
                            if (host.at_home(id,bid.order[i])) home += double(bid.order[i].commands);
                    const double twice = home / read_since * read_in * waiting(peer_work,peer_passes,span);
                    if (bid.count && &bid == &w.offer.bid)
                        offer(saves(double(bid.commands) / read_since) - twice,
                              price(ledger,dir,true,pass,0,bid.count,mine.stamp,w.stats),nobody,true);
                }
            }
        }
        if (best.price == 0) {
            // It agrees, but does not pay yet, or the last attempt was given up not long ago: the gather goes on, up to a
            // gather of gathers.
            if (s.stamp < w.hold[0] || s.stamp < w.hold[1]) return true;
            if (helps && t.n >= square) why = &w.stats.unpaid;
            return helps && t.n < square;
        }
        Counts::add(w.stats.candidates);
        Proposal p{id,to,best.sid,s.route,host.route(to),t.topology,uint64_t(best.wait),best.price,host.clock()};
        p.window = uint64_t(span);
        p.idle = !peer_passes;
        p.rate = best.rate;
        p.each = best.each;
        auto& taker = workers_[to].stats;
        if (best.client) {
            const auto& first = w.offer.bid.order.front();
            p.sid = 0;
            p.client = first.id;
            p.count = w.offer.bid.count;
            // What the move of one connection may take: four steps of a pass each, like a shard's, and twice what the
            // last one took, whether it arrived or ran out of time.
            const auto& debt = book(id,to,true).debt;
            p.allowance = std::max({shard_seal::Board::kTickNs,rounds::multiply<uint64_t>(4,std::max(s.longest,s.last_pass)),
                                    rounds::multiply<uint64_t>(2,std::max(debt.base({},dir).own,debt.failed))});
        }
        if (!current(p,host)) return false;
        // A replay can observe qualifications without executing movement.
        if constexpr (requires { host.qualification(p,Ratio{},uint64_t{1}); })
            if (!host.qualification(p,book(id,to,best.client).k[dir > 0],uint64_t{1})) return false;
        w.quote = best.price;
        w.client = best.client;
        w.deciding = length;
        w.lasted = uint64_t(span / t.n);
        taker.last_price.store(best.price,relaxed);
        taker.last_gain.store(uint64_t(best.wait),relaxed);
        w.seen_settled = w.settled.load(relaxed);
        if (best.client) {
            // The taker reserves the room for a connection, so it begins the move: the decision goes to it.
            auto& slot = w.offer;
            slot.p = p;
            slot.answer.store(0,relaxed);
            slot.occupied.store(true,std::memory_order_release);
            workers_[to].inbox[id/bits].fetch_or(uint64_t{1} << (id%bits),std::memory_order_release);
            Counts::add(w.stats.notices);
            w.waiting = Wait::Sent;
            lock.unlock();
            host.wake(to);
            Counts::add(w.stats.wakes);
            return true;
        }
        Counts::add(taker.attempts);
        if (host.install(p)) w.waiting = Wait::Moving;
        else {
            // Refused before anybody was held up (another transition is under way): nothing to pay, the gather goes
            // on, and the next attempt waits like after one that was given up.
            Counts::add(taker.empty);
            postpone(w,s);
        }
        return true;
    }
    template<class Host>
    static void count(Host& host, unsigned id, std::vector<Census>& heads) {
        host.census(id,heads);
        std::sort(heads.begin(),heads.end(),[](const Census& x, const Census& y) { return x.id < y.id; });
    }
    static void postpone(Worker& w, const Snapshot& s) {
        auto& failures = w.failures[w.client];
        failures = std::min<uint32_t>(rounds::width,std::max<uint32_t>(1,2*failures));
        w.hold[w.client] = rounds::add(s.stamp,rounds::multiply<uint64_t>(w.lasted,failures*rounds::width));
    }

    // An attempt of this worker is under way. True: it is over, and the comparisons know how it ended.
    template<class Host>
    bool resolved(Host& host, unsigned id, const Snapshot& s, const Tally& mine) {
        auto& w = workers_[id];
        if (w.waiting == Wait::Sent) {
            if (w.offer.occupied.load(std::memory_order_acquire)) return false;
            if (w.offer.answer.load(relaxed) != 1) {
                w.waiting = Wait::None;  // not begun: nobody was held up
                postpone(w,s);
                return true;
            }
            w.waiting = Wait::Moving;
        }
        const auto settled = w.settled.load(relaxed);
        if (settled == w.seen_settled) return false;
        w.waiting = Wait::None;
        if (settled & 1) {
            w.failures[w.client] = 0;  // the routes have changed, so every comparison of this worker begins anew
            return true;
        }
        // Given up. The gather stays open; what the attempt was to earn is taken off the wait saved so far, and the
        // interval in which it ran is left out.
        postpone(w,s);
        auto& t = w.trials[w.deciding];
        if (t.to == nobody) return true;
        t.spent += 2 * double(w.quote);
        t.mine = mine;
        t.theirs = read(host,t.to,std::max<uint64_t>(host.clock(),s.stamp));
        for (auto& part : t.own) part.begun_at = host.begun(part.sid);
        t.due = rounds::add(s.stamp,t.interval);
        return true;
    }

    template<class Host>
    void look(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        const auto began = host.clock();
        const Tally mine{s.owner_ns,s.busy(),s.starts,parsed(host,id),s.passes,s.stamp};
        learn(host,id,s);
        w.look = UINT64_MAX;
        unsigned steps = 0;
        const bool free = w.waiting == Wait::None || resolved(host,id,s,mine);
        for (unsigned length=0; length<lengths; ++length) {
            auto& t = w.trials[length];
            // Somebody's shards or connections changed: begin anew.
            if (t.to != nobody && (s.route != t.route || host.route(t.to) != t.peer_route ||
                                   host.topology() != t.topology || !lines_[t.to].valid.load(relaxed))) {
                t.to = nobody;
                t.due = s.stamp;
            }
            if (!free) t.due = std::max(t.due,rounds::add(s.stamp,std::max<uint64_t>(1,w.shortest)));
            if (s.stamp >= t.due && w.waiting == Wait::None) {
                ++steps;
                t.due = rounds::add(s.stamp,std::max<uint64_t>(1,t.interval));
                auto* why = &w.stats.unsure;
                bool goes_on = t.to != nobody;
                if (goes_on) {
                    Counts::add(w.stats.probes);
                    goes_on = sample(host,id,s,mine,t);
                    if (goes_on && t.n >= rounds::width) goes_on = weigh(host,id,s,mine,length,why);
                    if (!goes_on) {
                        Counts::add(*why);
                        match(host,id,s,mine,t);
                    }
                }
                // The end of an interval that did not agree is the start of the next comparison.
                if (!goes_on) {
                    if (w.counting == length) w.counting = lengths;
                    open(host,id,s,mine,length);
                }
            }
            w.look = std::min(w.look,t.due);
        }
        const auto end = host.clock();
        const auto elapsed = end >= began ? end-began : 0;
        w.spent.add(double(elapsed));
        w.steps.add(steps);
        if (++w.looks % square == 0) {
            w.spent.turn();
            w.steps.turn();
        }
        if (w.steps.value() > 0) w.shortest = std::max<uint64_t>(1,uint64_t(w.spent.value() / w.steps.value() * double(2*square)));
        Counts::add(w.stats.control_ns,elapsed);
        host.control(id,elapsed);
    }

    // A giver's decided move of connections has arrived. The taker begins it, because it reserves the room.
    template<class Host>
    void receive(Host& host, unsigned to) {
        auto& w = workers_[to];
        const auto from = take(w);
        if (from == n_) return;
        auto& offer = workers_[from].offer;
        const auto now = host.clock();
        Counts::add(w.stats.visits);
        bool begun = false;
        {
            std::unique_lock lock(decision_,std::try_to_lock);
            if (lock && !flight_.load(std::memory_order_acquire) && current(offer.p,host)) {
                Counts::add(w.stats.attempts);
                if constexpr (requires { host.install_clients(offer.p,offer.bid); })
                    begun = host.install_clients(offer.p,offer.bid);
            }
        }
        if (!begun) Counts::add(w.stats.empty);
        const auto end = host.clock();
        const auto elapsed = end >= now ? end-now : 0;
        Counts::add(w.stats.control_ns,elapsed);
        host.control(to,elapsed);
        offer.answer.store(begun ? 1 : 2,relaxed);
        offer.occupied.store(false,std::memory_order_release);
        Counts::add(w.stats.writes);
    }

    Connections scratch_;  // under the decision lock: a bundle that cannot be sent because the slot is in use

public:
    // `keys`, `clients`: whether shards may move, and whether connections may. The shards are known in any case: a
    // worker's connections leave because of its owner work.
    Controller(unsigned workers, unsigned shards, bool clients = false, bool keys = true)
        : n_(workers), keys_(keys && shards), clients_(clients), workers_(new Worker[workers]), lines_(new Line[workers]),
          books_(workers*(workers-1)/2) {
        if (!workers || workers > Word::kWorkers || (!shards && !clients) ||
            shards > Word::kShards) std::abort();
        if (clients) client_books_.resize(books_.size());
        for (unsigned i=0; i<n_; ++i) {
            auto& w = workers_[i];
            w.shards.resize(shards);
            w.own.reserve(shards);
            w.arrived.reserve(shards);
            w.seen.resize(n_);
            w.did.resize(n_);
            w.order.reserve(n_);
            w.bills.resize(n_);
        }
    }

    const Counts& counts(unsigned id) const { return workers_[id].stats; }
    uint64_t total(std::atomic<uint64_t> Counts::* what) const {
        uint64_t sum = 0;
        for (unsigned i = 0; i < n_; ++i)
            sum += (workers_[i].stats.*what).load(std::memory_order_relaxed);
        return sum;
    }
    // A decided move of connections waits for this worker to begin it.
    bool ready(unsigned id) const { return pending(workers_[id]); }
    template<class Host>
    bool current(const Proposal& p, Host& host) const {
        return p.source == host.route(p.from) && p.target == host.route(p.to) &&
               p.topology == host.topology() && (p.client || host.owner(p.sid) == p.from);
    }
    // Called under shape exclusion before the move is published. The epoch
    // distinguishes a manual handoff from this paid one.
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
    // The move is over. It cost the waiting it caused: the unit itself from when it was held (a shard from its
    // seal on, `since`; connections from the start), what everybody else waited who was held up meanwhile (`held`,
    // in ns: every refusal of a frame or of a start costs its worker's next pass), and the workers' own time for
    // it. The round holds nobody up and is not billed.
    void finish(uint64_t epoch, bool moved, uint64_t now, uint64_t held = 0, uint64_t since = 0) {
        if (!paid(epoch)) return;
        const auto from = pending_.client ? pending_.started : since;
        uint64_t own = from && now > from ? now-from : 0;
        for (unsigned i=0; i<n_; ++i) {
            auto& w = workers_[i];
            own = rounds::add(own,w.seal_cpu.load(std::memory_order_acquire)-w.cpu_cut);
        }
        settle(pending_,moved,std::max<uint64_t>(1,own),held > held_cut_ ? held-held_cut_ : 0,now);
        flight_.store(0,std::memory_order_release);
    }

    // The end of a pass of this worker. It publishes its totals, and looks when it is time.
    template<class Host>
    void pass(Host& host, unsigned id, const Snapshot& s) {
        auto& w = workers_[id];
        auto& line = lines_[id];
        if (clients_ && pending(w)) receive(host,id);
        if (!s.valid) {
            line.valid.store(false,relaxed);
            return;
        }
        const bool demand = s.passes != w.passes;
        w.passes = s.passes;
        if (!demand || s.idle) return;
        publish(line,{s.owner_ns,s.busy(),s.starts,parsed(host,id),s.passes,s.stamp});
        if (n_ < 2) return;
        if (s.stamp >= w.look) look(host,id,s);
    }

    // For the listener (accept_place.h), which runs on worker `id`: what every worker has to do beyond the number of its
    // connections, in connections' worth and by the measure of the moves, against the one with the least of that. A connection
    // stays where it is placed (without client-lb for as long as it lives), so this asks for the same certainty as a move, and for
    // as long as there is a difference: owner work counts as far as each of the last gather of counts had more of it by commands, and
    // as all of them together had more of it by time (see Certain and Steady). What one long command did counts for nothing, a hot
    // key counts after a gather of counts, and with the first count without it that is over. And as with a move, what the two could
    // even out has to be at least one part in a gather of the worker's work, or it is nothing: nobody can tell less.
    // Owner work counts as often as somebody who arrives finds the worker at work. So with next to no load it is the plain number,
    // although one of the workers may well do all of what little there is.
    template<class Host>
    void burdens(Host& host, unsigned id, uint64_t now, std::array<double,Word::kWorkers>& more) {
        count_all(host,id,now);
        const auto& w = workers_[id];
        double connections = 0;
        for (unsigned p=0; p<n_; ++p) connections += double(host.connections(p));
        for (unsigned p=0; p<n_; ++p) more[p] = burden(host,w,p,connections);
    }
    // Would the listener leave a connection at `a` that is at home there, although `b` has less to do?
    template<class Host>
    bool homely(Host& host, const Worker& w, unsigned a, unsigned b) const {
        double all = 0;
        for (unsigned p=0; p<n_; ++p) all += double(host.connections(p));
        const auto load = [&](unsigned p) { return double(host.connections(p)) + burden(host,w,p,all); };
        return accept_place::stays_home(load(a),load(b));
    }
    // The same for one of them, by the last count of worker `w`; `connections`: of all workers.
    template<class Host>
    static double burden(Host& host, const Worker& w, unsigned p, double connections) {
        const auto& did = w.did[p];
        const double excess = std::min(did.owns.value()*w.dear,did.ahead)*connections + did.asks.value();
        const double all = double(host.connections(p)) + did.part*w.dear*connections;
        return excess > 2*all/rounds::width ? excess : 0;
    }

    // Before this worker sleeps: a decided move of connections may wait for it.
    template<class Host>
    void idle(Host& host, unsigned id, const Snapshot&) {
        if (clients_ && pending(workers_[id])) receive(host,id);
    }
};

} // namespace tomo::pull
