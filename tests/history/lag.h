// The default order with everything that it leaves open. The rules in the words of the documents, and what they mean here:
//
//   "In default mode a write can be acknowledged while other clients' snapshot reads cannot see it yet, for as long as another
//   atomic commit is in flight" (README, "Acknowledged before visible"). So a write has two moments: it takes effect, between
//   its call and its reply, for everything that writes (these find the newest values); and it is shown to the reads of other
//   connections, at the same moment or later. Later than its reply only as long as other commits are under way without a gap.
//   What is shown is shown to everybody, one write after the other on each key.
//   "A connection reads its own writes", "commands on the same key keep their order": a read finds at least the version that an
//   earlier command of its connection wrote or found.
//   "MGET sees an atomic write whole. It can still mix separate writes": a read of several keys looks at each key at a moment of
//   its own; but of a command that wrote two of these keys it sees both parts or none. In a transaction or a script all reads
//   happen at one moment.
//
// The search is that of checker.h, with one step for each key of such a read. When a write is shown is decided as late as
// possible: when a read finds it, or when a command is sent so late that everybody has to see it. Until then no reply depends
// on it. The search runs only for histories that have no order in which every command has one moment.
#pragma once

#include "checker.h"

#include <array>
#include <functional>
#include <unordered_set>

namespace history {

class LagChecker {
public:
    unsigned long long limit = 1'000'000;
    bool pops_look_apart = false;
    // The original defect, to look for others beside it: a read of several keys has its cut from the moment when it
    // was parsed, but takes a version that its own connection wrote later, as that version is by now. With it come the part of a
    // foreign group on which it stands, and foreign plain writes that changed it in place. So a key that the connection has
    // written says nothing about groups.
    bool own_splits_groups = false;
    // And one of XREAD BLOCK: it looks at each stream at a moment of its own, also when a group wrote several of them.
    bool xread_looks_apart = false;
    // And one of reads over several shards: their instant is that of the parser, so behind a command of the same pipeline that has
    // found a key at its end they find it alive.
    bool old_instant = false;
    // And one of commands that can write but only read some of their keys (COPY, BITOP, the STORE commands, a script that does not
    // write): they find the newest values, and a read of the same connection behind them may find an older one.
    bool sources_older = false;
    void keys_twice(bool on) { model_.keys_twice = on; }

    Verdict check(const History& h) {
        history_ = &h;
        n_ = static_cast<int>(h.ops.size());
        verdict_ = {};
        model_.clear();
        deadlines_.prepare(h);
        time_.assign(n_, 0);
        shown_before_.assign(n_, 0);
        slot_.assign(n_, 0);
        inert_ = abort_ = reads_ = split_ = needed_ = 0;
        uint32_t watchers = 0;
        int splits = 0;
        for (const Op& op : h.ops)
            if (op.commands[0].verb == Verb::Watch) watchers |= 1u << op.client;
        for (int i = 0; i < n_ && n_ <= 127; i++) {
            const Op& op = h.ops[i];
            // Until when a write may stay unseen: as long as from its reply on some other commit is under way at every moment.
            long long until = h.shared ? LLONG_MAX : op.answered;
            for (bool more = true; more && until != LLONG_MAX;) {
                more = false;
                for (const Op& other : h.ops)
                    if (&other != &op && other.sent < until && other.answered > until && commits(other)) until = other.answered, more = true;
            }
            for (int j = 0; j < n_; j++) {
                if (op.answered < h.ops[j].earliest()) time_[j] |= bit(i);
                if (op.writes() && until < h.ops[j].earliest()) shown_before_[j] |= bit(i);
            }
            if (!op.writes() && op.commands[0].verb != Verb::Watch) reads_ |= bit(i);
            // With the defect of the own versions the place of a write that changes nothing matters as well.
            if (inert(op) && !(op.exec && (watchers >> op.client & 1)) && !(pops_look_apart && pops_several(op)) && !(own_splits_groups && op.writes()))
                inert_ |= bit(i);
            if (op.exec && op.got.kind == '_' && may_abort(h, i)) abort_ |= bit(i);
            if (looks_apart(op) && !op.unanswered()) split_ |= bit(i), slot_[i] = splits++;
            if (!op.unanswered()) needed_ |= bit(i);
        }
        if (n_ > 127 || splits > kSplits) {
            verdict_.kind = Verdict::Undecided;
            return verdict_;
        }
        by_reply_.resize(n_);
        for (int i = 0; i < n_; i++) by_reply_[i] = i;
        std::stable_sort(by_reply_.begin(), by_reply_.end(), [&](int a, int b) { return h.ops[a].answered < h.ops[b].answered; });
        seen_.clear();
        path_.clear();
        best_.clear();
        World w;
        std::memset(w.parts, kNone, sizeof w.parts);
        const bool found = search(w);
        verdict_.order = found ? path_ : best_;
        if (!found) verdict_.kind = verdict_.steps > limit ? Verdict::Undecided : Verdict::Violation;
        return verdict_;
    }

    // The steps of the best attempt: 7 = command 7 takes effect or reads, 7:k1 = its look at one key.
    std::string explain(const Verdict& v) const {
        std::string out = "  the longest beginning of an order:";
        for (int step : v.order) {
            out += " " + std::to_string(step & 127);
            if (step >> 7) out += ":k" + std::to_string((step >> 7) - 1);
        }
        return out + "\n";
    }

private:
    static constexpr uint8_t kNone = 255, kGone = 128; // no look yet; the look found the key's time up
    static constexpr int kVersions = 96, kSplits = 40;
    struct Version {
        uint32_t value = 0;
        int8_t op = -1;
        uint8_t ends = 0; // its deadline, 0 = none
    };
    struct Ended { // the deadline, the connections that have found it over, and which command of them had its answer first
        uint8_t end = 0, clients = 0, first = 0;
    };
    struct World {
        Mask done = 0;
        State newest;
        Version chain[kKeys][kVersions];           // the versions of each key, oldest first; the first is "absent"
        uint8_t last[kKeys]{};                     // the newest version
        uint8_t shown[kKeys]{};                    // the version that everybody sees
        uint8_t floor[kClients][kKeys]{};          // the version that a connection sees at least
        uint8_t parts[kSplits][kKeys];             // what a read of several keys has found so far
        Ended ended[kKeys]{};                      // for each key: who has found its time up
    };

    // Within a connection a key that has ended stays ended, and also for whoever was sent after somebody had the answer that it is
    // gone. For a command that acts it is gone as soon as anybody has found it so: what it finds alive lives until it takes
    // effect. Not for a read that was under way by then: it judges by the instant at which it began.
    bool over(const World& w, int k, uint8_t end, int i, bool acts) const {
        const Ended& e = w.ended[k];
        return deadlines_.past(end, i) || (e.end == end && (acts || (!old_instant && (e.clients >> history_->ops[i].client & 1)) || (time_[i] >> e.first & 1)));
    }
    void find_over(World& w, int k, uint8_t end, int i) const {
        Ended& e = w.ended[k];
        if (e.end != end) e = {end, 0, static_cast<uint8_t>(i)};
        e.clients |= static_cast<uint8_t>(1u << history_->ops[i].client);
        if (history_->ops[i].answered < history_->ops[e.first].answered) e.first = static_cast<uint8_t>(i);
    }

    // An "atomic commit": a transaction, a script (they take a place in the order of commits also when they only read), or a
    // command that writes several keys. Only these hold back what others show.
    static bool commits(const Op& op) {
        const Command& c = op.commands[0];
        return op.exec || c.verb == Verb::Eval || c.verb == Verb::EvalRo || (c.write && (c.whole || c.keys.size() > 1));
    }
    bool looks_apart(const Op& op) const {
        if (op.exec || op.commands[0].write) return false;
        const Command& c = op.commands[0];
        switch (c.verb) {
            case Verb::EvalRo: case Verb::Eval: return own_splits_groups && c.keys.size() > 1;
            case Verb::DbSize: return own_splits_groups;
            case Verb::MGet: case Verb::Exists: case Verb::SInter: case Verb::SUnion: case Verb::SDiff: case Verb::ZUnion:
            case Verb::SInterCard: case Verb::PfCount: case Verb::SortGet: case Verb::SortBy:
            case Verb::ZInter: case Verb::ZDiff: case Verb::ZInterCard: case Verb::Lcs:
                return c.keys.size() > 1;
            case Verb::KeysAll: case Verb::RandomKey: return true;
            case Verb::XRead: return c.keys.size() > 1;  // with BLOCK too: its look has one cut, like that of the others
            default: return false;
        }
    }
    uint32_t keys_of(int i) const { return history_->ops[i].touches() & ((1u << kKeys) - 1); }

    // Whether command i may act on these of its keys now.
    bool enabled(const World& w, int i, uint32_t keys) const {
        if (time_[i] & ~w.done) return false;
        const Op& op = history_->ops[i];
        for (int j = i - 1; j >= 0; j--) {
            const Op& earlier = history_->ops[j];
            if (earlier.client != op.client || (w.done >> j & 1) || earlier.refused() || op.refused()) continue;
            if (op.broad() || earlier.broad()) return false;
            for (uint32_t shared = keys & (sources_older && (reads_ >> i & 1) && !(reads_ >> j & 1) ? may_change(earlier) : earlier.touches()); shared; shared &= shared - 1)
                if (!(split_ >> j & 1) || w.parts[slot_[j]][__builtin_ctz(shared)] == kNone) return false;
        }
        return true;
    }
    static uint32_t may_change(const Op& op) { // keys of a single command that is no plain read
        const Command& c = op.commands[0];
        return (c.verb == Verb::Eval || c.verb == Verb::EvalRo) && !script(c.args[1])->write ? 0 : c.writes;
    }
    static uint8_t view(const World& w, int client, int k) { return std::max(w.shown[k], w.floor[client][k]); }

    static int version_of(const World& w, int k, int op) { // the version of key k that this command wrote; 0: none
        for (int v = w.last[k]; v > 0; v--)
            if (w.chain[k][v].op == op) return v;
        return 0;
    }
    // Everybody sees version v of key k: with it whatever came before on that key, and all of the commands that wrote these.
    static void show(World& w, int k, int v) {
        while (w.shown[k] < v) {
            const int op = w.chain[k][w.shown[k] + 1].op;
            w.shown[k]++;
            for (int other = 0; other < kKeys; other++)
                if (other != k)
                    if (const int its = version_of(w, other, op); its > w.shown[other]) show(w, other, its);
        }
    }
    // Command i was sent so late that these have to be seen by now.
    void show_due(World& w, int i) const {
        for (Mask due = shown_before_[i]; due;) {
            const int o = static_cast<uint64_t>(due) ? __builtin_ctzll(static_cast<uint64_t>(due)) : 64 + __builtin_ctzll(static_cast<uint64_t>(due >> 64));
            due &= due - 1;
            for (int k = 0; k < kKeys; k++)
                if (const int v = version_of(w, k, o); v > w.shown[k]) show(w, k, v);
        }
    }

    // Of a command that wrote both keys, a reader at these versions sees both parts or none.
    static bool whole(const World& w, int a, uint8_t at_a, int b, uint8_t at_b) {
        for (int i = 1; i <= w.last[a]; i++)
            if (const int j = version_of(w, b, w.chain[a][i].op); j && (i <= at_a) != (j <= at_b)) return false;
        return true;
    }
    bool together(const World& w, int i, int a, uint8_t at_a, int b, uint8_t at_b) const {
        const Op& op = history_->ops[i];
        if (xread_looks_apart && op.commands[0].verb == Verb::XRead && op.blocking()) return true;
        if (own_splits_groups && (split_ >> i & 1) && (w.floor[op.client][a] || w.floor[op.client][b])) return true;
        return whole(w, a, at_a, b, at_b);
    }

    // The clock at command i: these keys are found gone because their time is up.
    void pass(World& w, State& s, int i, uint32_t choice, bool acts) const {
        if (deadlines_.none()) return;
        for (int k = 0; k < kKeys; k++) {
            const uint8_t end = s.ends[k];
            if (!end || !(keys_of(i) >> k & 1)) continue;
            if (!(choice >> k & 1) && !over(w, k, end, i, acts)) continue;
            find_over(w, k, end, i);
            s.key[k] = 0;
            s.ends[k] = 0;
        }
    }
    uint32_t may_end(const World& w, const State& s, int i) const {
        uint32_t out = 0;
        if (deadlines_.none()) return 0;
        for (int k = 0; k < kKeys; k++)
            if ((keys_of(i) >> k & 1) && deadlines_.may(s.ends[k], w.done, i, history_->ops[i])) out |= 1u << k;
        return out;
    }

    // What a read finds: the versions that it has looked at already, for the other keys what its connection sees now.
    State found(const World& w, int i, std::array<uint8_t, kKeys>& at) const {
        State s = w.newest;
        for (int k = 0; k < kKeys; k++) {
            at[k] = split_ >> i & 1 ? w.parts[slot_[i]][k] : kNone;
            if (!(keys_of(i) >> k & 1)) continue;
            if (at[k] != kNone) { // what the look found stays, also when the key's time is up since
                const bool gone = at[k] & kGone;
                at[k] &= static_cast<uint8_t>(~kGone);
                s.key[k] = gone ? 0 : w.chain[k][at[k]].value;
                s.ends[k] = 0;
                continue;
            }
            at[k] = view(w, history_->ops[i].client, k);
            s.key[k] = w.chain[k][at[k]].value;
            s.ends[k] = w.chain[k][at[k]].ends;
        }
        return s;
    }

    // A read of everything it still has to look at, now. False: the reply does not fit.
    bool read(World& w, int i, uint32_t gone = 0) {
        const Op& op = history_->ops[i];
        std::array<uint8_t, kKeys> at;
        State s = found(w, i, at);
        const uint32_t keys = keys_of(i);
        for (int a = 0; a < kKeys; a++)
            for (int b = a + 1; b < kKeys; b++)
                if ((keys >> a & 1) && (keys >> b & 1) && !together(w, i, a, at[a], b, at[b])) return false;
        pass(w, s, i, gone, false);
        if (!take(model_, op, s, abort_ >> i & 1)) return false;
        std::copy(std::begin(s.watched), std::end(s.watched), w.newest.watched); // an EXEC ends its watches
        w.newest.dirty = s.dirty;
        if (split_ >> i & 1) std::memset(w.parts[slot_[i]], kNone, kKeys);
        for (int k = 0; k < kKeys; k++)
            if (keys >> k & 1) w.floor[op.client][k] = std::max(w.floor[op.client][k], at[k]);
        w.done |= bit(i);
        return true;
    }

    // A command that acts on the newest values. What it wrote gets new versions, not shown yet.
    bool act(World& w, int i, uint32_t gone = 0) {
        const Op& op = history_->ops[i];
        model_.touched = 0;
        State s = w.newest;
        pass(w, s, i, gone, true);
        if (!take(model_, op, s, abort_ >> i & 1)) return false;
        const uint32_t touched = model_.touched;
        w.newest = s;
        for (int k = 0; k < kKeys; k++) {
            if (touched >> k & 1) {
                if (w.last[k] + 1 >= kVersions) return false;
                w.chain[k][++w.last[k]] = {s.key[k], static_cast<int8_t>(i), s.ends[k]};
            }
            if ((keys_of(i) >> k & 1) && ((touched >> k & 1) || !sources_older || op.exec)) w.floor[op.client][k] = w.last[k];
        }
        w.done |= bit(i);
        return true;
    }

    struct Hash {
        uint64_t a = 0x9e3779b97f4a7c15, b = 0xc2b2ae3d27d4eb4f;
        void add(uint64_t x) {
            a = (a ^ x) * 0xff51afd7ed558ccd;
            a ^= a >> 32;
            b = (b + x) * 0x9fb21c651e98df25;
            b ^= b >> 29;
        }
        bool operator==(const Hash&) const = default;
    };
    struct Hasher { size_t operator()(const Hash& h) const { return h.a; } };
    Hash hash(const World& w) const {
        Hash h;
        h.add(static_cast<uint64_t>(w.done)), h.add(static_cast<uint64_t>(w.done >> 64));
        uint64_t s[6];
        static_assert(sizeof s == sizeof w.newest);
        std::memcpy(s, &w.newest, sizeof s);
        for (uint64_t x : s) h.add(x);
        if (!deadlines_.none())
            for (const Ended& e : w.ended) h.add(static_cast<uint64_t>(e.end) << 16 | static_cast<uint64_t>(e.clients) << 8 | e.first);
        bool open = false;
        for (int i = 0; i < n_; i++)
            if ((split_ >> i & 1) && !(w.done >> i & 1))
                for (int k = 0; k < kKeys; k++)
                    if (const uint8_t at = w.parts[slot_[i]][k]; at != kNone)
                        open = true, h.add(static_cast<uint64_t>(i) << 16 | static_cast<uint64_t>(k) << 8 | at);
        for (int k = 0; k < kKeys; k++) {
            h.add(static_cast<uint64_t>(w.last[k] - w.shown[k]));
            for (int v = open ? 0 : w.shown[k]; v <= w.last[k]; v++) {
                const Version& x = w.chain[k][v];
                h.add(static_cast<uint64_t>(x.value) << 16 | static_cast<uint64_t>(x.ends) << 8 | static_cast<uint8_t>(v == w.shown[k] && !open ? 0 : x.op));
            }
            for (int c = 0; c < kClients; c++) h.add(w.floor[c][k] > w.shown[k] ? w.floor[c][k] - w.shown[k] : 0);
        }
        return h;
    }

    // Every way to show more of what these keys hold, one after the other: `then` is asked for each.
    bool showing(const World& w, uint32_t keys, std::unordered_set<uint64_t>& tried, const std::function<bool(const World&)>& then) {
        uint64_t mark = 0;
        for (int k = 0; k < kKeys; k++) mark = mark << 8 | w.shown[k];
        if (!tried.insert(mark).second) return false;
        if (then(w)) return true;
        for (int k = 0; k < kKeys && verdict_.steps <= limit; k++) {
            if (!(keys >> k & 1) || w.shown[k] >= w.last[k]) continue;
            World more = w;
            show(more, k, w.shown[k] + 1);
            if (showing(more, keys, tried, then)) return true;
        }
        return false;
    }

    bool search(World w) {
        const size_t depth = path_.size();
        // What changes nothing and fits is taken at once, as in checker.h.
        for (bool again = true; again;) {
            again = false;
            for (int i : by_reply_) {
                if ((w.done >> i & 1) || !(inert_ >> i & 1) || !enabled(w, i, keys_of(i))) continue;
                World t = w;
                verdict_.steps++;
                show_due(t, i);
                if (!std::equal(std::begin(t.shown), std::end(t.shown), w.shown)) continue; // it would decide something for others
                if (!((reads_ >> i & 1) ? read(t, i) : act(t, i))) continue;
                w = t;
                path_.push_back(i);
                again = true;
            }
        }
        if (!(needed_ & ~w.done)) return true;
        if (path_.size() > best_.size()) best_ = path_;
        if (verdict_.steps > limit || !seen_.insert(hash(w)).second) {
            path_.resize(depth);
            return false;
        }
        const auto go_on = [&](const World& t, int step) {
            path_.push_back(step);
            if (search(t)) return true;
            path_.pop_back();
            return false;
        };
        for (int i : by_reply_) {
            if ((w.done >> i & 1) || verdict_.steps > limit) continue;
            const Op& op = history_->ops[i];
            if (split_ >> i & 1) { // a look at one of the keys
                for (int k = 0; k < kKeys; k++) {
                    if (!(keys_of(i) >> k & 1) || w.parts[slot_[i]][k] != kNone || !enabled(w, i, 1u << k)) continue;
                    if (look(w, i, k, go_on)) return true;
                }
                continue;
            }
            if (!enabled(w, i, keys_of(i))) continue;
            World due = w;
            show_due(due, i);
            if (reads_ >> i & 1) {
                std::unordered_set<uint64_t> tried;
                if (showing(due, keys_of(i), tried, [&](const World& more) {
                        std::array<uint8_t, kKeys> at;
                        const uint32_t open = may_end(more, found(more, i, at), i);
                        for (uint32_t gone = 0;; gone = (gone - open) & open) {
                            World t = more;
                            verdict_.steps++;
                            if (read(t, i, gone) && go_on(t, i)) return true;
                            if (gone == open || verdict_.steps > limit) return false;
                        }
                    }))
                    return true;
                continue;
            }
            const uint32_t open = may_end(w, w.newest, i);
            for (uint32_t gone = 0;; gone = (gone - open) & open) {
                World t = due;
                verdict_.steps++;
                if (act(t, i, gone) && go_on(t, i)) return true;
                if (gone == open || verdict_.steps > limit) break;
            }
            if (history_->lossy && op.unanswered() && op.writes()) { // lost
                World t = due;
                if (op.exec) t.newest.watched[op.client] = 0, t.newest.dirty &= ~(1u << op.client);
                t.done |= bit(i);
                if (go_on(t, i)) return true;
            }
            if (!pops_look_apart || !pops_several(op)) continue;
            uint8_t empty = 0;
            for (int k : op.commands[0].keys)
                empty |= (w.newest.key[k] == 0 || w.chain[k][view(w, op.client, k)].value == 0) << k;
            if (!(empty & ~w.newest.empty[op.client])) continue;
            World t = w;
            t.newest.empty[op.client] |= empty;
            if (search(t)) return true;
        }
        path_.resize(depth);
        return false;
    }

    // A read of several keys looks at one of them: at what everybody sees, or at more, which is then shown.
    template <class Then>
    bool look(const World& w, int i, int k, Then&& go_on) {
        const Op& op = history_->ops[i];
        World due = w;
        show_due(due, i);
        const uint8_t first = view(due, op.client, k);
        for (int at = first; at <= due.last[k] && verdict_.steps <= limit; at++) {
            // The defect again: a plain write changes the own version in place, and the owner of the version sees that.
            const bool own = own_splits_groups && due.floor[op.client][k];
            for (int unseen = 0; unseen <= (own && at > due.shown[k]); unseen++) {
                World t = due;
                if (at > first && !unseen) show(t, k, at);
                const Version& v = t.chain[k][at];
                const bool must = v.ends && over(t, k, v.ends, i, false);
                const bool may = must || deadlines_.may(v.ends, t.done, i, op);
                for (int gone = must; gone <= may; gone++) {
                    World u = t;
                    verdict_.steps++;
                    if (gone) find_over(u, k, v.ends, i);
                    bool fits = part_fits(op, k, gone ? 0 : v.value);
                    bool complete = true;
                    for (int other = 0; other < kKeys && fits; other++) {
                        if (other == k || !(keys_of(i) >> other & 1)) continue;
                        const uint8_t its = u.parts[slot_[i]][other];
                        if (its == kNone) complete = false;
                        else fits = together(u, i, k, static_cast<uint8_t>(at), other, its & static_cast<uint8_t>(~kGone));
                    }
                    if (!fits) continue;
                    u.parts[slot_[i]][k] = static_cast<uint8_t>(at | (gone ? kGone : 0));
                    u.floor[op.client][k] = std::max<uint8_t>(u.floor[op.client][k], static_cast<uint8_t>(at));
                    if (complete && !read(u, i)) continue;
                    if (go_on(u, i | (k + 1) << 7)) return true;
                }
            }
        }
        return false;
    }

    // Whether one key of a read can have had this value, as far as the reply says it for the key alone.
    bool part_fits(const Op& op, int k, uint32_t value) const {
        const Command& c = op.commands[0];
        if (c.verb == Verb::MGet) {
            for (size_t i = 0; i < c.keys.size(); i++) {
                if (c.keys[i] != k) continue;
                if (op.got.kind != '*' || i >= op.got.items.size()) return false;
                const Value& v = model_.values[value];
                const Reply want = v.type == 's' ? bulk(v.items[0]) : nil();
                if (!(want == op.got.items[i])) return false;
            }
        } else if (c.verb == Verb::KeysAll) {
            bool named = false;
            for (const auto& x : op.got.items) named |= x.text == "k" + std::to_string(k);
            return named == (value != 0);
        } else if (c.verb == Verb::RandomKey) {
            return op.got.kind == '_' ? !value : op.got.text != "k" + std::to_string(k) || value;
        }
        return true;
    }

    const History* history_ = nullptr;
    int n_ = 0;
    Model model_;
    Deadlines deadlines_;
    std::vector<Mask> time_, shown_before_; // for each command: what took effect, and what is shown, before it was sent
    std::vector<int> slot_;                 // for each read of several keys: its place in World::parts
    Mask inert_ = 0, abort_ = 0, reads_ = 0, split_ = 0, needed_ = 0;
    std::vector<int> by_reply_, path_, best_;
    std::unordered_set<Hash, Hasher> seen_;
    Verdict verdict_;
};

} // namespace history
