// Does a legal order of the commands explain every reply?
//
// The search is the one of Wing and Gong (1993) with the memory of Lowe (2017), as in Porcupine: take any command whose
// predecessors have all been taken, let it act on the model, and go on if the model gives the reply that the server gave;
// step back when nothing fits. A pair (commands taken, state) that led nowhere is not tried again. The search is exact.
// It ends with an order, with the proof that there is none, or, beyond a limit of steps, with "undecided", which is counted
// and never taken for a pass.
//
// What has to come before what is the whole difference between the guarantees:
//   always     a command that was answered before another was sent comes first (real time, across connections)
//   redis      commands of one connection keep their order
//   strict     commands of one connection keep their order if both may write, if they share a key, or if one of them takes
//              the whole keyspace or a transaction (docs/ARCHITECTURE.md, "Strict order", rules 1 and 2)
//   relaxed    ... if they share a key, or if one of them takes the whole keyspace or a transaction (default order)
#pragma once

#include "model.h"

#include <climits>
#include <cstring>
#include <memory>

namespace history {

enum class Rules : uint8_t { Redis, Strict, Relaxed };
inline const char* name(Rules r) { return r == Rules::Redis ? "redis" : r == Rules::Strict ? "strict" : "relaxed"; }

struct Op {
    int client = 0;                 // 0 prepares and looks at the end; 1.. are the clients of the history
    std::vector<Command> commands;  // one command, or the commands of a transaction
    bool exec = false;
    long long sent = 0;             // ns: before the first byte left
    long long answered = LLONG_MAX; // ns: after the last byte came, or a message that it has published; LLONG_MAX: no reply has come
    long long heard = LLONG_MAX;    // ns: when the first such message came
    int selects = 0, home = 0;      // how many SELECTs the driver has sent with it, and the database of its connection before
    Reply got;

    uint32_t touches() const { uint32_t m = 0; for (const auto& c : commands) m |= c.touches; return m; }
    bool writes() const { for (const auto& c : commands) if (c.write) return true; return false; }
    // Keeps its place in the connection: "MULTI/EXEC, DBSIZE, KEYS, FLUSH*, zero-key scripts and other broad routes".
    bool broad() const { return exec || commands[0].whole || commands[0].verb == Verb::Publish || blocking(); }
    bool blocking() const { return !exec && commands[0].wait >= 0; }
    bool unanswered() const { return got.kind == '?'; }
    // Refused as a whole: it has found nothing and done nothing, and gives no order to those before and after it.
    bool refused() const {
        if (!exec) return Model::refused(commands[0], got);
        return got.kind == '-' && (got.text.starts_with("OOM") || got.text.starts_with("EXECABORT"));
    }
    // When it can have taken effect at the earliest. A blocking command that gave up has found nothing at the end of its time;
    // the server counts in milliseconds, so two of them are left open. A worker that was stopped finds what has come and the end
    // of the time together: what has come goes first.
    long long earliest() const {
        if (!blocking() || commands[0].wait <= 0 || got.kind != '_') return sent;
        return sent + std::max(0LL, static_cast<long long>(commands[0].wait * 1e9) - 2'000'000);
    }
};

struct History {
    int keys = 0;
    // The server was killed in the middle and has read its log since, in the default order: of the commands whose reply never
    // came, any can be missing now ("default recovery can retain a later write without an earlier one"). In strict order what
    // is there is the beginning of an order, as if the later commands had never been sent.
    bool lossy = false;
    // Others use the server as well, and their transactions hold back what the default order shows, as those of the history do.
    bool shared = false;
    std::vector<Op> ops; // in the order in which each connection sent them
};

struct Verdict {
    enum Kind { Fits, Violation, Undecided } kind = Fits;
    unsigned long long steps = 0;
    std::vector<int> order;     // an order that fits, or the longest beginning of one; what the higher bits say is up to the checker
    std::string reason;
};

using Mask = unsigned __int128;
inline Mask bit(int i) { return static_cast<Mask>(1) << i; }

inline bool ordered(const Op& a, const Op& b, Rules rules) { // a was sent before b on the same connection
    if (rules != Rules::Redis && (a.refused() || b.refused())) return false;
    if (rules == Rules::Redis || (a.touches() & b.touches()) || a.broad() || b.broad()) return true;
    return rules == Rules::Strict && a.writes() && b.writes();
}

inline std::vector<Mask> predecessors(const History& h, Rules rules) {
    const int n = static_cast<int>(h.ops.size());
    std::vector<Mask> before(n, 0);
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            if (i == j) continue;
            const Op &a = h.ops[i], &b = h.ops[j];
            if (a.answered < b.earliest() || (a.client == b.client && i < j && ordered(a, b, rules))) before[j] |= bit(i);
        }
    return before;
}

// A transaction answers nil if a watched key has changed since WATCH. The server may count a change as well that was still under
// way when WATCH was sent: WATCH registers with the owner of each key, and one of them can have that change still before it.
// Such an abort is safe, the client tries again; the opposite, a change that goes unnoticed, is never allowed.
inline bool may_abort(const History& h, int exec) {
    const Op& e = h.ops[exec];
    uint32_t watched = 0;
    long long since = LLONG_MAX;
    for (int i = exec - 1; i >= 0; i--) {
        const Op& w = h.ops[i];
        if (w.client != e.client) continue;
        if (w.exec) break;
        if (w.commands[0].verb == Verb::Watch) watched |= w.commands[0].touches, since = std::min(since, w.sent);
    }
    for (const Op& o : h.ops) {
        if (o.client == e.client || o.answered < since || o.sent > e.answered) continue;
        for (const Command& c : o.commands)
            if (c.writes & watched) return true;
    }
    return false;
}

inline bool pops_several(const Op& op) {
    if (op.exec || op.commands[0].keys.size() < 2) return false;
    switch (op.commands[0].verb) {
        case Verb::LMPop: case Verb::ZMPop: case Verb::BLPop: case Verb::BRPop: case Verb::BLMPop: case Verb::BZPopMin:
        case Verb::BZPopMax: case Verb::BZMPop: return true;
        default: return false;
    }
}

// What one command of a history does to a state; false: it cannot answer what it answered there.
inline bool take(Model& model, const Op& op, State& s, bool abort_allowed = false) {
    if (op.commands[0].verb == Verb::Watch) {
        s.watched[op.client] |= op.commands[0].touches;
        return op.got.kind == '+' || op.unanswered();
    }
    if (pops_several(op)) {
        model.looked = s.empty[op.client];
        const bool fits = model.step(op.commands[0], s, op.got);
        model.looked = s.empty[op.client] = 0;
        return fits;
    }
    if (!op.exec) return model.step(op.commands[0], s, op.got);
    const bool dirty = s.dirty >> op.client & 1;
    s.watched[op.client] = 0;
    s.dirty &= ~(1u << op.client);
    if (op.got.kind == '-') return op.refused();
    if (op.got.kind == '?') { // the connection was closed before the reply
        if (dirty) return true;
        for (const Command& c : op.commands)
            if (!c.scattered || (c.verb != Verb::Eval && c.verb != Verb::EvalRo)) model.step(c, s, Reply{}); // see Model::refused
        return true;
    }
    if (dirty || op.got.kind == '_') return (dirty || abort_allowed) && op.got.kind == '_';
    if (op.got.kind != '*' || op.got.items.size() != op.commands.size()) return false;
    for (size_t i = 0; i < op.commands.size(); i++)
        if (!model.step(op.commands[i], s, op.got.items[i])) return false;
    return true;
}

// Whether a command changed nothing, whatever the state was in which it gave its reply: a read, or a write that says so.
inline bool inert(const Command& c, const Reply& got) {
    if (!c.write) return true;
    if (c.verb == Verb::Eval) return false; // also when it fails: what it did before the error stays
    if (got.kind == '-') return true;
    const bool none = got.kind == '_' || (got.kind == ':' && got.number == 0);
    switch (c.verb) {
        case Verb::SetNx: case Verb::MSetNx: case Verb::Del: case Verb::RenameNx: case Verb::Copy: case Verb::SAdd: case Verb::SRem:
        case Verb::SMove: case Verb::HDel: case Verb::ZRem: case Verb::LPop: case Verb::RPop: case Verb::LMove: case Verb::LMPop:
        case Verb::ZMPop: case Verb::BLPop: case Verb::BRPop: case Verb::BLMove: case Verb::BLMPop: case Verb::BZPopMin:
        case Verb::BZPopMax: case Verb::BZMPop: case Verb::GetDel: case Verb::XDel: case Verb::XTrim: case Verb::XAck:
        case Verb::XReadGroup: case Verb::PfAdd: case Verb::SPop: case Verb::HSetNx: case Verb::LRem: return none;
        case Verb::LInsert: return got.kind == ':' && got.number <= 0;
        default: return false;
    }
}
inline bool inert(const Op& op) {
    if (op.commands[0].verb == Verb::Watch || op.unanswered()) return false;
    if (!op.exec) return inert(op.commands[0], op.got);
    for (size_t i = 0; i < op.commands.size(); i++)
        if (op.got.kind != '*' || i >= op.got.items.size() || !inert(op.commands[i], op.got.items[i])) return false;
    return true;
}

// The clock takes part: a command gave a key a lifetime, and at some moment the key is gone for everybody. That moment lies its
// lifetime after the command took effect, give or take what the workers' clocks lag: each reads its own once per pass, and on a
// busy CPU a pass can be stopped in between.
class Deadlines {
public:
    static constexpr long long kSlack = 6'000'000; // ns

    void prepare(const History& h) {
        ends_.assign(1, {});
        const int n = static_cast<int>(h.ops.size());
        for (int i = 0; i < n; i++)
            for (const Command& c : h.ops[i].commands) {
                c.deadline = 0;
                if (!c.lifetime) continue;
                End e;
                e.first = h.ops[i].sent + c.lifetime * 1'000'000 - kSlack;
                e.last = h.ops[i].answered == LLONG_MAX ? LLONG_MAX : h.ops[i].answered + c.lifetime * 1'000'000 + kSlack;
                for (int j = 0; j < n; j++) {
                    if (h.ops[j].answered < e.first) e.before |= bit(j);
                    if (h.ops[j].earliest() > e.last) e.after |= bit(j);
                }
                c.deadline = static_cast<uint8_t>(ends_.size());
                ends_.push_back(e);
            }
    }
    bool none() const { return ends_.size() == 1; }
    // Whether command i finds such a key gone (or may find it so) when these commands have taken effect before it.
    bool must(uint8_t end, Mask done, int i) const { return end && (ends_[end].after & (done | bit(i))); }
    // The same if everybody judges by the moment at which he began.
    bool past(uint8_t end, int i) const { return end && (ends_[end].after >> i & 1); }
    bool may(uint8_t end, Mask done, int i, const Op& op) const {
        return end && !(ends_[end].before & ~done) && !(ends_[end].before >> i & 1) && op.answered >= ends_[end].first;
    }
    // Whether command i comes after the last moment of a deadline of which nothing before it said so: taking it early would
    // decide something for others.
    bool decides(const State& s, Mask done, int i) const {
        for (int k = 0; k < kKeys; k++)
            if (s.ends[k] && (ends_[s.ends[k]].after >> i & 1) && !(ends_[s.ends[k]].after & done)) return true;
        return false;
    }

private:
    struct End { long long first = 0, last = 0; Mask before = 0, after = 0; };
    std::vector<End> ends_{1};
};

class Checker {
public:
    unsigned long long limit = 3'000'000;
    // The original defect, described exactly, to look for others beside it: a pop of several keys looks at each of
    // them at a moment of its own.
    bool pops_look_apart = false;
    void keys_twice(bool on) { model_.keys_twice = on; }

    Verdict check(const History& h, Rules rules) {
        history_ = &h;
        n_ = static_cast<int>(h.ops.size());
        verdict_ = {};
        if (n_ > 127) {
            verdict_.kind = Verdict::Undecided;
            verdict_.reason = "too many commands";
            return verdict_;
        }
        model_.clear();
        deadlines_.prepare(h);
        before_ = predecessors(h, rules);
        // Try commands in the order in which they were answered: mostly it is already the right one.
        inert_ = 0;
        uint32_t watchers = 0;
        for (const Op& op : h.ops)
            if (op.commands[0].verb == Verb::Watch) watchers |= 1u << op.client;
        for (int i = 0; i < n_; i++)
            if (inert(h.ops[i]) && !(h.ops[i].exec && (watchers >> h.ops[i].client & 1)) && !(pops_look_apart && pops_several(h.ops[i])))
                inert_ |= bit(i);
        abort_ = 0;
        if (rules != Rules::Redis)
            for (int i = 0; i < n_; i++)
                if (h.ops[i].exec && h.ops[i].got.kind == '_' && may_abort(h, i)) abort_ |= bit(i);
        by_reply_.resize(n_);
        for (int i = 0; i < n_; i++) by_reply_[i] = i;
        std::stable_sort(by_reply_.begin(), by_reply_.end(), [&](int a, int b) { return h.ops[a].answered < h.ops[b].answered; });
        seen_.clear();
        path_.clear();
        best_.clear();
        // What was never answered need not have happened.
        Mask all = 0;
        for (int i = 0; i < n_; i++)
            if (!h.ops[i].unanswered()) all |= bit(i);
        const bool found = search(0, all, State{});
        verdict_.order = found ? path_ : best_;
        if (!found) verdict_.kind = verdict_.steps > limit ? Verdict::Undecided : Verdict::Violation;
        return verdict_;
    }

    // Says for a history without an order how far the search came, and what stands in the way there.
    std::string explain(const History& h, Rules rules, const Verdict& v) {
        before_ = predecessors(h, rules);
        State s;
        Mask done = 0;
        for (int step : v.order) {
            pass(s, done, step & 255, static_cast<uint32_t>(step >> 8));
            take(model_, h.ops[step & 255], s, true);
            done |= bit(step & 255);
        }
        std::string out = "  the longest beginning of an order (" + std::to_string(v.order.size()) + " of " + std::to_string(h.ops.size()) + " commands):";
        for (int step : v.order) out += " " + std::to_string(step & 255) + (step >> 8 ? "(a key's time was up)" : "");
        out += "\n  the keys then:";
        for (int k = 0; k < h.keys; k++) {
            const Value& x = model_.at(s, k);
            out += " k" + std::to_string(k) + "=";
            if (!x.type) out += "-";
            for (size_t i = 0; i < x.items.size(); i++) out += (i ? "," : "") + x.items[i];
        }
        out += "\n  next could be:";
        for (int i = 0; i < static_cast<int>(h.ops.size()); i++) {
            if ((done >> i & 1) || (before_[i] & ~done)) continue;
            State t = s;
            pass(t, done, i, 0);
            const Op& op = h.ops[i];
            std::string want;
            if (op.exec && (s.dirty >> op.client & 1)) want = "nil";
            else if (op.exec) {
                want = "[";
                for (size_t c = 0; c < op.commands.size(); c++)
                    want += (c ? " " : "") + text(model_.run(op.commands[c], t, op.got.kind == '*' && c < op.got.items.size() ? op.got.items[c] : Reply{}));
                want += "]";
            } else if (op.commands[0].verb != Verb::Watch) want = text(model_.run(op.commands[0], t, op.got));
            out += "\n    " + std::to_string(i) + " would answer " + want + ", and the server answered " + text(op.got);
        }
        return out + "\n";
    }

private:
    struct Point {
        Mask done;
        State state;
        bool operator==(const Point&) const = default;
    };
    // The memory of Lowe: a table of the pairs that have been tried. It is emptied for every history in one step.
    class Seen {
    public:
        void clear() {
            used_ = 0;
            if (++round_ == 0) {
                for (auto& s : slots_) s.round = 0;
                round_ = 1;
            }
            if (slots_.empty()) slots_.resize(1024);
        }
        bool insert(const Point& p) {
            if (used_ * 2 >= slots_.size()) grow();
            return place(p);
        }

    private:
        struct Slot { Point point; uint32_t round = 0; };
        std::vector<Slot> slots_;
        size_t used_ = 0;
        uint32_t round_ = 0;
        static uint64_t hash(const Point& p) {
            uint64_t w[8]{static_cast<uint64_t>(p.done), static_cast<uint64_t>(p.done >> 64)};
            static_assert(sizeof(State) == 48);
            std::memcpy(w + 2, &p.state, sizeof(State));
            uint64_t h = 0x9e3779b97f4a7c15;
            for (uint64_t x : w) {
                h ^= x;
                h *= 0xff51afd7ed558ccd;
                h ^= h >> 32;
            }
            return h;
        }
        bool place(const Point& p) {
            for (size_t i = hash(p) & (slots_.size() - 1);; i = (i + 1) & (slots_.size() - 1)) {
                if (slots_[i].round != round_) {
                    slots_[i] = {p, round_};
                    used_++;
                    return true;
                }
                if (slots_[i].point == p) return false;
            }
        }
        void grow() {
            std::vector<Slot> old(slots_.size() * 2);
            old.swap(slots_);
            used_ = 0;
            for (const auto& s : old)
                if (s.round == round_) place(s.point);
        }
    };

    bool search(Mask done, Mask all, State s) {
        const size_t depth = path_.size();
        // A command that changes nothing in any state, and that fits here, may as well be taken now: whatever comes later finds
        // the same state, and has one predecessor less to wait for. So only commands that may change something make branches.
        for (bool again = true; again;) {
            again = false;
            for (int i : by_reply_) {
                if ((done >> i & 1) || !(inert_ >> i & 1) || (before_[i] & ~done) || deadlines_.decides(s, done, i)) continue;
                State t = s;
                verdict_.steps++;
                pass(t, done, i, 0);
                if (take(model_, history_->ops[i], t, abort_ >> i & 1)) {
                    s = t;
                    done |= bit(i);
                    path_.push_back(i);
                    again = true;
                }
            }
        }
        if (!(all & ~done)) return true;
        if (path_.size() > best_.size()) best_ = path_;
        if (verdict_.steps <= limit && seen_.insert({done, s})) {
            for (int i : by_reply_) {
                if ((done >> i & 1) || (before_[i] & ~done)) continue;
                const Op& op = history_->ops[i];
                const uint32_t open = may_end(s, done, i);
                if ((inert_ >> i & 1) && !open && !deadlines_.decides(s, done, i)) continue; // it did not fit above
                State t;
                for (uint32_t gone = 0;; gone = (gone - open) & open) { // every choice of the keys whose time may be up
                    t = s;
                    verdict_.steps++;
                    pass(t, done, i, gone);
                    if (take(model_, op, t, abort_ >> i & 1)) {
                        path_.push_back(i | static_cast<int>(gone) << 8);
                        if (search(done | bit(i), all, t)) return true;
                        path_.pop_back();
                    }
                    if (gone == open || verdict_.steps > limit) break;
                }
                if (verdict_.steps > limit) break;
                if (history_->lossy && op.unanswered() && op.writes()) { // lost
                    t = s;
                    if (op.exec) t.watched[op.client] = 0, t.dirty &= ~(1u << op.client);
                    path_.push_back(i);
                    if (search(done | bit(i), all, t)) return true;
                    path_.pop_back();
                }
                // With that defect a pop has found some of its keys empty now, and takes later from any other.
                if (!pops_look_apart || !pops_several(op)) continue;
                uint8_t empty = 0;
                for (int k : op.commands[0].keys) empty |= (s.key[k] == 0) << k;
                t = s;
                t.empty[op.client] |= empty;
                if (t != s && search(done, all, t)) return true;
            }
        }
        path_.resize(depth);
        return false;
    }

    // The keys of command i whose time may be up now.
    uint32_t may_end(const State& s, Mask done, int i) const {
        uint32_t out = 0;
        if (deadlines_.none()) return 0;
        for (int k = 0; k < kKeys; k++)
            if ((history_->ops[i].touches() >> k & 1) && deadlines_.may(s.ends[k], done, i, history_->ops[i]) && !deadlines_.must(s.ends[k], done, i))
                out |= 1u << k;
        return out;
    }
    // The clock at command i: the time of these keys is up, and of all whose last moment is past.
    void pass(State& s, Mask done, int i, uint32_t gone) const {
        if (deadlines_.none()) return;
        for (int k = 0; k < kKeys; k++)
            if ((gone >> k & 1) || deadlines_.must(s.ends[k], done, i)) s.key[k] = 0, s.ends[k] = 0;
    }

    const History* history_ = nullptr;
    int n_ = 0;
    Model model_;
    std::vector<Mask> before_;
    Deadlines deadlines_;
    Mask inert_ = 0, abort_ = 0; // commands that changed nothing; transactions that may have been aborted early
    std::vector<int> by_reply_, path_, best_;
    Seen seen_;
    Verdict verdict_;
};

} // namespace history
