// Every order of steps of a worker that goes round its connections, on the real lists: src/core/walk.h
// decides who is visited and when, this file only moves it. Three connections, a pass that can give one
// turn. Between any two steps something can happen: input comes, a command finishes, a connection is
// closed, moves away or comes back, a pause (for the first two) or a sealed shard (for the first)
// begins or ends, or its own events hold the second one up. In the last cases a queue is full after every command, until another worker has made
// room in it (a monitor). tests/v13_walk_model.py also builds this with one rule taken out at a time, and each
// of those has to break. The proof is in docs/design/worker-scheduling.md.
#include "src/core/walk.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>

// The rules that core/io_loop.h carries around the lists. The script checks that they stand there.
#ifndef EVENT_COMES_BACK
#define EVENT_COMES_BACK true
#endif
#ifndef CLOSED_LEAVES_LINE
#define CLOSED_LEAVES_LINE true
#endif
#ifndef MOVED_LEAVES_LINE
#define MOVED_LEAVES_LINE true
#endif
#ifndef AWAKE_FOR_LINE
#define AWAKE_FOR_LINE true
#endif
#ifndef REFUSED_JOINS
#define REFUSED_JOINS true
#endif
#ifndef FINISHED_COMES_BACK
#define FINISHED_COMES_BACK true
#endif
#ifndef PAUSE_END_COMES_BACK
#define PAUSE_END_COMES_BACK true
#endif
#ifndef HELD_KEEPS_ITS_TURN
#define HELD_KEEPS_ITS_TURN true
#endif
#ifndef OWN_GATE_TAKES_NO_PLACE
#define OWN_GATE_TAKES_NO_PLACE true
#endif
#ifndef SHUT_WHILE_SOMEBODY_IS_HELD
#define SHUT_WHILE_SOMEBODY_IS_HELD true
#endif
#ifndef SERVED_LEAVES_LINE
#define SERVED_LEAVES_LINE true
#endif
#ifndef GONE_IS_LEFT_ALONE
#define GONE_IS_LEFT_ALONE true
#endif
#ifndef REFUSED_LEAVES
#define REFUSED_LEAVES true
#endif

constexpr int N = 3;

struct Client {
    // What the lists keep in it.
    uint8_t active, due;
    bool in_active() const { return active; }
    void set_in_active(bool v) { active = v; }
    bool turn_due() const { return due; }
    void set_turn_due(bool v) { due = v; }
    // The connection.
    uint8_t input;      // batches that wait to be parsed
    uint8_t flight;     // 0: nothing under way, 1: commands run, 2: they are done, 3: noticed, to be served,
                        // 4: what the command waited for is there, and a visit has to fetch it
    uint8_t phase;      // 0: open, 1: closing, 2: not here (freed, or on another worker)
    uint8_t flagged;    // the seal has stopped its frame
    // What the claims need.
    uint8_t news;       // something happened to it since its last visit
    uint8_t owed;       // and that was before this round began
    uint8_t seen;       // visited in this round
    uint8_t stays;      // it waits for something nobody announces, or for its reply to be served
    uint8_t waits;      // it could be parsed, if it had its turn
    uint8_t since[N];   // the turns that each other one has had while it waits
};
struct Vars {
    uint8_t pc;         // 0: before a round, 1: in it, 2: before the serving, 3: asleep
    uint8_t used, worked, paused, sealed, budget;   // budget: how often something may still happen
    uint8_t waiting, captured, next, spot;          // the round's own words
    uint8_t list, places, head, gaps, held, opened;
    uint8_t own;                                    // the second one has too many events under way
    uint8_t full;                                   // the queue
    uint8_t shut;                                   // somebody was held because of that
};
static Client now[N];
static Vars v;
static tomo::WalkList<Client> list;
static tomo::TurnLine<Client> line;
static std::optional<tomo::WalkRound<Client>> round_;
static const char* wrong;
static bool may_close, may_gate, one_each;   // one_each: every command fills the queue

using State = std::string;
static State save() {
    if (v.pc != 1) {                             // what no longer means anything must not tell states apart
        for (Client& c : now) c.seen = c.owed = 0;
        v.used = 0;
    }
    v.list = uint8_t(list.v.size());
    v.places = uint8_t(line.v.size());
    v.head = uint8_t(line.head);
    v.gaps = list.gaps;
    v.held = uint8_t(line.held.size());
    v.opened = line.opened;
    if (round_) {
        v.waiting = uint8_t(round_->waiting), v.captured = uint8_t(round_->captured);
        v.next = uint8_t(round_->next), v.spot = uint8_t(round_->place);
    } else v.waiting = v.captured = v.next = v.spot = 0;
    State s(reinterpret_cast<char*>(now), sizeof(now));
    s.append(reinterpret_cast<char*>(&v), sizeof(v));
    for (Client* c : list.v) s += char(c ? c - now : -1);
    for (Client* c : line.v) s += char(c ? c - now : -1);
    for (Client* c : line.held) s += char(c - now);
    return s;
}
static void restore(const State& s) {
    round_.reset();
    const char* p = s.data();
    std::memcpy(now, p, sizeof(now)), p += sizeof(now);
    std::memcpy(&v, p, sizeof(v)), p += sizeof(v);
    const auto fill = [&p](auto& to, int n) {
        to.clear();
        for (; n--; ++p) to.push_back(*p < 0 ? nullptr : now + *p);
    };
    fill(list.v, v.list);
    fill(line.v, v.places);
    fill(line.held, v.held);
    line.head = v.head;
    line.opened = false;
    if (v.pc == 1) {
        round_.emplace(list, line);
        round_->waiting = v.waiting, round_->captured = v.captured;
        round_->next = v.next, round_->place = v.spot;
    }
    line.opened = v.opened;
    list.walking = v.pc == 1;
    list.gaps = v.gaps;
}

static bool stopped(int i) { return (v.paused && i < 2) || (v.sealed && i == 0) || (v.own && i == 1); }
// Whoever could go on begins to wait for its turn now; whoever cannot has nothing to complain about.
static void judge() {
    for (int i = 0; i < N; ++i) {
        Client& c = now[i];
        const bool waits = c.phase == 0 && c.input && !c.flight && !stopped(i);   // a full queue is no excuse
        if (!waits || !c.waits) std::memset(c.since, 0, sizeof(c.since));
        c.waits = waits;
    }
}
static void mark(int i) {        // IoLoop::mark_active
    Client& c = now[i];
    if (c.phase == 2) return;
    c.news = 1;
    if (!EVENT_COMES_BACK && c.due) return;
    if (c.active) return;
    c.active = 1;
    list.insert(&c);
}
static void gone(int i, bool closed) {
    Client& c = now[i];
    c.active = 0;
    list.erase(&c);
    if (closed ? CLOSED_LEAVES_LINE : MOVED_LEAVES_LINE) line.leave(&c);
    for (auto* l : {&list.v, &line.v})
        for (size_t n = l == &line.v ? line.head : 0; n < l->size(); ++n)
            if ((*l)[n] == &c) wrong = "a list still names a connection that is gone";
    if (std::count(line.held.begin(), line.held.end(), &c)) wrong = "a list still names a connection that is gone";
    c = {};
    c.phase = 2;
}
static void close(int i) {       // IoLoop::close_client
    Client& c = now[i];
    if (c.flight == 4) c.flight = 2;   // a wait ends with its connection
    if (c.flight) {              // the fences are shut: it stays in reach of the walk
        c.phase = 1;
        c.owed = 0;              // what happened to it before no longer matters
        c.active = 0;
        list.erase(&c);
        if (CLOSED_LEAVES_LINE) line.leave(&c);
        mark(i);
    } else gone(i, true);
}

// One visit. `how`: what the turn brings if it gets one. 0: the commands run elsewhere, 1: they are
// done at once and the parser stops behind them, 2: the last one closes its connection while the
// others still run, 3: it closes the connection and nothing is under way.
static void visit(Client* c, int how) {
    const int i = int(c - now);
    if (c->phase == 2) { wrong = "visit of a connection that is gone"; return; }
    if (c->seen) wrong = "visited twice in one round";
    const bool called = round_->place >= round_->captured;   // out of the line
    if (!c->news && !c->stays && (!called || v.used))
        wrong = "visited although nothing has happened and it is not its turn";
    c->seen = 1;
    c->news = c->owed = c->stays = 0;
    if (c->phase == 1) {
        if (!c->flight) round_->leave(c), gone(i, true);
        else c->stays = 1;
        return;
    }
    if (c->flagged && !v.sealed) c->flagged = 0;
    if (c->flight == 4 && !(v.paused && i < 2)) c->flight = 2, v.worked = 1;
    bool refused = false, turn = false, held = false;
    if (c->input && !c->flight && !c->flagged) {
        if (v.used) refused = true;
        else {
            turn = true;
            v.used = 1;              // to look at the frame is work, too
            if (v.full || (v.shut && SHUT_WHILE_SOMEBODY_IS_HELD)) v.shut = 1, held = true;
            else if (v.own && i == 1) held = !OWN_GATE_TAKES_NO_PLACE, turn = held;
            else if (v.paused && i < 2) held = true;
            else if (v.sealed && i == 0) c->flagged = 1;
            else {
                v.full = one_each;
                for (int x = 0; x < N; ++x)
                    if (x != i && now[x].waits && ++now[x].since[i] > 1)
                        wrong = "served twice while another one waits";
                std::memset(c->since, 0, sizeof(c->since));   // with more input it waits anew
                --c->input;
                v.worked = 1;
                if (how == 0 || how == 2) c->flight = 1;
                if (how == 1 && c->input) c->stays = 1;
                if (how >= 2) close(i);
            }
        }
    }
    if (held && HELD_KEEPS_ITS_TURN) line.hold(c);
    if (turn && !held && SERVED_LEAVES_LINE) line.leave(c);
    if (GONE_IS_LEFT_ALONE && !round_->here(c)) return;
    if (c->flagged) c->stays = 1;    // nobody announces the end of a seal to a connection
    if (refused) {
        if (REFUSED_JOINS) line.join(c);
        if (REFUSED_LEAVES) round_->leave(c);
        return;
    }
    // Input behind replies that are still to be served can go on once they are.
    if (c->flight == 3 && c->input) c->stays = 1;
    if (!c->stays) round_->leave(c);
    else if (turn) round_->last(c);   // behind those that are here now
}

struct Step { const char* name; int count; bool worker; bool (*take)(int); };

static bool begin(int) {         // the notices are taken, then the round begins
    if (v.pc != 0) return false;
    for (int i = 0; i < N; ++i)
        if (now[i].flight == 2) {
            now[i].flight = 3;
            if (FINISHED_COMES_BACK && (now[i].input || now[i].phase == 1)) mark(i);   // IoLoop::completed
        }
    for (auto& c : now) c.owed = c.news, c.seen = 0;
    v.used = v.worked = 0;
    round_.emplace(list, line);
    v.pc = 1;
    return true;
}
static bool look(int how) {
    if (v.pc != 1) return false;
    Client* c = round_->step([] { return !v.used; });
    if (c) return visit(c, how), true;
    if (how) return false;       // the end of the round has no variants
    round_.reset();
    v.pc = 2;
    for (auto& one : now) if (one.owed && one.phase != 2) wrong = "a round has passed over something that had happened";
    for (Client& one : now)
        if (std::count(list.v.begin(), list.v.end(), &one) != one.active) wrong = "a connection is in the list twice, or its flag is wrong";
    if (std::count(list.v.begin(), list.v.end(), nullptr)) wrong = "a gap stays in the list";
    return true;
}
static bool serve(int) {
    if (v.pc != 2) return false;
    if (v.shut && !v.full) v.shut = 0, line.open(), v.worked = 1;   // IoLoop::pubsub_pass_flush
    for (auto& c : now) if (c.flight == 3) c.flight = 0, v.worked = 1;
    const bool awake = v.worked || (AWAKE_FOR_LINE && line.size());
    v.pc = awake ? 0 : 3;
    if (awake) return true;
    for (int i = 0; i < N; ++i) {
        const Client& c = now[i];
        if (c.phase == 2) continue;
        if (c.phase == 0 && c.input && !c.flight && !stopped(i) && !v.full) wrong = "the worker sleeps while somebody waits for a turn";
        if (c.news) wrong = "the worker sleeps before it has looked at what happened";
        if (c.flight == 2) v.pc = 0;   // the bell of the notice: it does not fall asleep
    }
    return true;
}
// Within a pass only the worker itself makes things happen, and that counts as its work: another pass follows.
static void wake() { if (v.pc == 3) v.pc = 0; else v.worked = 1; }
static bool happens() { return v.budget && v.budget--; }

static bool arrive(int i) {      // input is taken before the round
    Client& c = now[i];
    if (v.pc == 1 || v.pc == 2 || c.phase || c.input == 2 || !happens()) return false;
    ++c.input;
    return mark(i), wake(), true;
}
static bool finish(int i) {      // on another worker
    Client& c = now[i];
    if (c.flight != 1) return false;
    c.flight = 2;
    return wake(), true;
}
static bool grant(int i) {       // a blocked command: its connection fetches the element
    if (!may_gate || now[i].flight != 1 || now[i].phase) return false;
    now[i].flight = 4;
    return mark(i), wake(), true;
}
static bool room(int) {          // another worker has taken what was in the queue
    if (!v.full) return false;
    v.full = 0;
    return wake(), true;
}
static bool other(int i) {       // a push, a reply, the end of a receive: anything that brings it back
    if (now[i].phase || !happens()) return false;
    return mark(i), wake(), true;
}
static bool shut(int i) {        // by its peer, by CLIENT KILL of another connection, by a limit
    if (!may_close || now[i].phase || !happens()) return false;
    return close(i), wake(), true;
}
static bool move(int i) {
    Client& c = now[i];
    if (!may_close || v.pc == 1 || c.phase || c.flight || !happens()) return false;
    return gone(i, false), wake(), true;
}
static bool come(int i) {        // accepted, or from another worker, with input that waits
    Client& c = now[i];
    if (!may_close || v.pc == 1 || c.phase != 2 || !happens()) return false;
    c.phase = 0;
    c.input = 1;
    return mark(i), wake(), true;
}
static void pause_ends() {       // climon_refresh_armed
    if (PAUSE_END_COMES_BACK) for (int i = 0; i < N; ++i) mark(i);
    line.open();
}
static bool pause(int) {
    if (!may_gate || !happens()) return false;
    if ((v.paused = !v.paused)) return wake(), true;
    pause_ends();
    return wake(), true;
}
static bool own_events(int) {
    if (!may_gate || !happens()) return false;
    if (!(v.own = !v.own)) mark(1);
    return wake(), true;
}
static bool seal(int) {
    if (!may_gate || !happens()) return false;
    v.sealed = !v.sealed;
    return wake(), true;
}
static const Step steps[] = {
    {"the round begins", 1, true, begin}, {"visit", 4, true, look}, {"serve", 1, true, serve},
    {"input", N, false, arrive}, {"commands done", N, false, finish}, {"event", N, false, other},
    {"element", N, false, grant}, {"room", 1, false, room},
    {"close", N, false, shut}, {"move away", N, false, move}, {"come", N, false, come},
    {"pause", 1, false, pause}, {"seal", 1, false, seal}, {"own events", 1, false, own_events},
};

// From every state: when nothing more happens and all gates are open, the steps of the worker alone
// lead to a sleep in which nobody waits, and in no more rounds than there are connections and batches.
static bool settles(const State& from) {
    restore(from);
    if (v.paused) v.paused = 0, pause_ends(), wake();
    if (v.sealed) v.sealed = 0, wake();
    if (v.own) v.own = 0, mark(1), wake();
    judge();
    for (int n = 0; n < 200; ++n) {
        for (int i = 0; i < N; ++i) (void)finish(i);
        (void)room(0);
        if (v.pc == 3) {
            for (auto& c : now) if (c.phase != 2 && (c.input || c.phase == 1 || c.flight)) return false;
            return true;
        }
        if (!begin(0) && !look(0) && !serve(0)) return false;
        if (wrong) return false;
        judge();
    }
    return false;
}

struct Came { const State* from; const Step* step; int i; };   // nullptr: the first state
using Known = std::unordered_map<State, Came>;
static int broken(const char* what, const State& at, const Known& known) {
    std::string text;
    for (Came c = known.at(at); c.from; c = known.at(*c.from))
        text = c.step->name + (' ' + std::to_string(c.i)) + (text.empty() ? "" : ", ") + text;
    std::printf("BROKEN: %s after: %s\n", what, text.c_str());
    return 1;
}

int main(int argc, char**) {
    size_t total = 0;
    struct Case { bool close, gate; int budget; bool one_each = false; };
    const int more = argc > 1;   // with an argument: one event more, five times as long
    for (const Case one : {Case{false, false, 4 + more}, Case{true, false, 3 + more}, Case{false, true, 3 + more}, Case{true, true, 2 + more},
                           Case{false, false, 2 + more, true}, Case{true, true, 1 + more, true}}) {
        may_close = one.close, may_gate = one.gate, ::one_each = one.one_each;
        round_.reset();
        std::memset(now, 0, sizeof(now));
        v = {};
        v.budget = uint8_t(one.budget);
        list.v.clear(), list.gaps = list.walking = false;
        line.clear();
        for (int i = 0; i < N; ++i) now[i].input = 1, mark(i);
        judge();
        Known known;
        std::deque<const State*> open{&known.emplace(save(), Came{}).first->first};
        while (!open.empty()) {
            const State& at = *open.front();
            open.pop_front();
            for (const Step& step : steps)
                for (int i = 0; i < step.count; ++i) {
                    restore(at);
                    if (!step.take(i)) continue;
                    judge();
                    const auto [next, fresh] = known.emplace(save(), Came{&at, &step, i});
                    if (wrong) return broken(wrong, next->first, known);
                    if (fresh) open.push_back(&next->first);
                }
            if (!settles(at)) return broken(wrong ? wrong : "somebody waits for ever", at, known);
        }
        total += known.size();
        std::fprintf(stderr, "close=%d gates=%d queue=%d events=%d: %zu states\n", may_close, may_gate, one.one_each, one.budget, known.size());
    }
    std::printf("%zu states, every claim holds\n", total);
}
