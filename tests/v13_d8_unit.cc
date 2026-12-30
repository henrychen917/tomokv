// Step the production parsers, fused owners, retry and retirement paths on one thread.
// No listener, worker thread or wall-clock race. Use the Claims harness unchanged.
static bool d8_no_wound = false;
#define TOMO_EXECONEWAVE_TEST(n) (d8_no_wound && (n) == 4)
#define main claims_main
#include "v13_claims_unit.cc"
#undef main

namespace {
using namespace tomo;
using Conn = Engine::Conn;

// The archived Claims harness predates D-W5. Role entry is now quiescent
// until a scoped foreign probe begins.
Engine& start() {
    auto& e = *new Engine;
    for (unsigned i = 0; Engine::local_reorder && i < Engine::kOwners; ++i)
        e.server.thread(i).publish_read_local_quiescent(e.server.read_local_epoch());
    return e;
}

Op& head(Conn& c) {
    Engine::require(c.c.rob().in_flight() == 1, "one published operation");
    return c.c.rob().at(c.c.rob().flush_id());
}
ScatterState& group(Conn& c) {
    auto* state = head(c).scatter_state();
    Engine::require(state && state->atomic_write && state->nsub == 2, "two-shard atomic write");
    return *state;
}
Shard& home(Engine& e, const std::string& key) {
    return e.server.shard(e.server.router().shard_of(FlatStore::hash_key(Slice(key))));
}
bool present(Engine& e, const std::string& key) {
    return home(e, key).store().find(FlatStore::hash_key(Slice(key)), Slice(key));
}
void finish(Engine& e) {
    e.require(e.fair(), "all connections finish");
    e.require(!e.counter(TxnCounter::OrderViolations), "no order violations");
    e.require(e.server.atomic_snapshot() == e.server.atomic_commit_drawn(), "no ticket hole");
    e.require(!e.server.txn_units_refused(), "no refused unit survives");
}

// The foreign group has only installed a. Its last owner is disjoint from both
// delete owners, so its decision falls strictly between prepare and first lookup.
void between(Engine& e, const char* verb) {
    auto a = e.key(hi, "a"), b = e.key(mid, "b"), f = e.key(lo, "f");
    auto& w = e.connect("W", lo).send({{"MSET", a, "x", f, "x"}});
    auto& d = e.connect("D", mid).send({{verb, a, b, a, b}});
    e.parse(w);
    e.pass(hi);
    e.require(!group(w).epoch && home(e, a).store().atomic_has_physical(
                  FlatStore::hash_key(Slice(a)), Slice(a)) && !present(e, a),
              "undecided physical install on a");
    e.parse(d);
    auto& state = group(d);
    auto& store = home(e, a).store();
    const auto cut = e.server.atomic_snapshot();
    e.pass(lo);
    const uint64_t ticket = group(w).epoch;
    e.require(ticket > cut && ticket == e.server.atomic_snapshot() && !state.epoch &&
                  present(e, a) && !present(e, b), "foreign commit before either delete owner");
    const auto bound = state.snapshot;
    store.atomic_set_read_context(bound, state.origin_conn_id);
    const bool scoped = present(e, a);
    store.atomic_clear_read_epoch();
    std::printf("%s dispatch=%llu registered=%u scope=%llu lookup=%d MSET=%llu live=1\n",
                verb, (unsigned long long)cut, unsigned(state.snapshot_registered),
                (unsigned long long)bound, scoped, (unsigned long long)ticket);
    e.pass(mid);
    e.pass(hi);
    e.pass(mid);
    e.require(state.epoch > ticket && !state.aborted && !present(e, a) && present(e, f),
              "the delete really displaced a");
    const std::vector<uint8_t> status(state.status, state.status + state.key_count);
    std::printf("displaced=1 status=%u%u%u%u\n", status[0], status[1], status[2], status[3]);
    finish(e);
    e.require(w.last() == "+OK\r\n" && d.last() == ":1\r\n" &&
                  status == std::vector<uint8_t>{1, 0, 0, 0},
              "count exactly the displaced key at its first position");
    e.require(scoped && bound == UINT64_MAX, "no dispatch cut selected");
}

// The same status decides what a delete announces: its del event, the tracking invalidation and
// the WATCH mark. K watches the value that the already prepared delete goes on to remove.
void watched(Engine& e) {
    auto a = e.key(hi, "a"), b = e.key(mid, "b"), f = e.key(lo, "f"), c = e.key(lo, "c");
    auto& w = e.connect("W", lo).send({{"MSET", a, "x", f, "x"}});
    auto& d = e.connect("D", mid).send({{"DEL", a, b}});
    auto& k = e.connect("K", lo).send({{"WATCH", a}});
    e.parse(w);
    e.pass(hi);
    e.parse(d);
    e.pass(lo);
    e.require(group(w).epoch && !group(d).epoch && present(e, a), "commit after the prepare");
    e.parse(k);  // lane lo comes before lane mid, so the owner registers K before the delete
    finish(e);
    e.require(k.last() == "+OK\r\n" && d.done() && !present(e, a), "watched, then deleted");
    k.send({{"MULTI"}, {"SET", c, "1"}, {"EXEC"}});
    finish(e);
    e.require(k.last() == "*-1\r\n" && !present(e, c) && d.last() == ":1\r\n",
              "EXEC must see that its watched key is gone");
}

void opposite(Engine& e) {
    auto a = e.key(hi, "a"), b = e.key(lo, "b");
    e.require(e.ask({"MSET", a, "A", b, "B"}) == "+OK\r\n", "seed pair");
    auto& x = e.connect("X", lo).send({{"DEL", a, b, a}});
    auto& y = e.connect("Y", mid).send({{"DEL", b, a, b}});
    e.parse(x);
    e.parse(y);
    e.require(!group(x).epoch && !group(y).epoch, "both prepared before either decision");
    finish(e);
    e.require((x.last() == ":2\r\n" && y.last() == ":0\r\n") ||
                  (y.last() == ":2\r\n" && x.last() == ":0\r\n"),
              "exactly one delete displaced both values");
    e.require(!present(e, a) && !present(e, b), "both keys absent");
}

// Only a later attempt arrives everywhere before its first claim (txn_first_visit). These rows step that
// way. A first attempt claims where it comes; the harness of the claim rules has rows for it (del-*).
void later(Conn& c) { group(c).group_attempt()->attempt = 1; }

void arrive(Engine& e, Conn& c, const std::string& a, const std::string& b) {
    auto& s = group(c);
    e.require(s.group_attempt() && s.barrier, "dependency-bearing group takes claims");
    later(c);
    e.require(!txn_group_arrive(s, home(e, a), head(c)) &&
                  txn_group_arrive(s, home(e, b), head(c)), "arrival precedes placement");
}

// Each unit owns half. Only the younger has exchanged a tombstone. The older
// unit must count a even though the physical slot is already empty.
void wound(Engine& e, [[maybe_unused]] bool readers) {
    auto a = e.key(hi, "a"), b = e.key(lo, "b");
    e.require(e.ask({"MSET", a, "A", b, "B"}) == "+OK\r\n", "seed pair");
    auto& x = e.connect("older", mid).send({{"DEL", b, a, b}});
    auto& y = e.connect("younger", lo).send({{"UNLINK", a, b, a}});
    e.parse(x);
    e.parse(y);
    later(x);
    arrive(e, y, a, b);
    auto& first = group(y);
    const auto age = first.group_attempt()->age_ns;
    e.require(group(x).group_attempt()->age_ns < age, "distinct ages");
    e.pass(hi);
    e.require(first.status[0] && !first.epoch && !home(e, a).store().atomic_has_physical(
                  FlatStore::hash_key(Slice(a)), Slice(a)) && present(e, a),
              "younger displaced a but did not decide");
#if TOMO_STRICT_BUILD
    Conn *lean = nullptr, *census = nullptr;
    std::string live, gone;
    if (readers) {
        std::vector<std::string> args{"MGET"};
        live = gone = "*" + std::to_string(order::kLeanWindowMinKeys) + "\r\n";
        for (uint32_t i = 0; i < order::kLeanWindowMinKeys; ++i) {
            args.push_back(i % 2 ? b : a);
            live += bulk(i % 2 ? "B" : "A");
            gone += "$-1\r\n";
        }
        lean = &e.connect("lean", mid).send({args});
        e.parse(*lean);
        auto* s = head(*lean).scatter_state();
        e.require(s && s->strict_lean && s->strict_lean->window_slot &&
                      !s->snapshot_registered, "lean admission while tombstone is private");
    }
#endif
    e.require(txn_group_ready(group(x), home(e, b), head(x)), "older holds b");
    e.pass(lo);
    e.require(!first.epoch && !group(x).epoch && group(x).status[0] &&
                  e.counter(TxnCounter::PlaceWaits), "younger waits while older holds b");
    e.pass(hi);
    e.pass(lo);
    e.require(first.epoch == kAtomicCancelledEpoch && first.aborted &&
                  e.counter(TxnCounter::GroupWounds) == 1 && group(x).status[1],
              "older wounds younger and counts the parked predecessor");
    e.require(y.replies.empty(), "no reply from the wounded attempt");
#if TOMO_STRICT_BUILD
    if (readers) {
        census = &e.connect("census", hi).send({{"DBSIZE"}});
        e.parse(*census);
        auto* unit = static_cast<MultiExecState*>(head(*census).multi_state());
        e.require(unit && unit->census_barrier.load() && !e.server.atomic_can_admit(lo),
                  "whole-shard reader closes admission before retry");
    }
#endif
    virtual_ns += 1000000;
    e.act(e.conns.size() + Engine::kOwners + y.io);
    auto* next = group(y).group_attempt();
    e.require(next && next->attempt == 2 && next->age_ns == age, "same-age retry");
    finish(e);
    e.require(x.last() == ":2\r\n" && y.last() == ":0\r\n" &&
                  e.counter(TxnCounter::GroupRetries) == 1, "one whole outcome and one retry");
#if TOMO_STRICT_BUILD
    if (readers) {
        e.require(lean->last() == live || lean->last() == gone, "lean read has one complete image");
        e.require(census->last() == ":0\r\n" && e.server.atomic_can_admit(lo),
                  "census excludes cancelled install and reopens admission");
    }
#endif
}

#if !TOMO_STRICT_BUILD
// A defect outside D8, run only by name: v13-d8 held. An MGET opened before a's deadline keeps the
// elapsed key for itself. A claimed write that displaces the key reports it as expired, the undo of
// its wounded attempt puts the key back, and the retry reports it again. MSETNX does the same as
// UNLINK. The older unit wounds over z, so nobody else removes a.
void held(Engine& e, const std::string& verb) {
    auto a = e.key(hi, "a"), b = e.key(lo, "b"), f = e.key(mid, "f");
    std::string z = "z0";
    for (unsigned i = 1; home(e, z).id() != home(e, a).id(); ++i) z = "z" + std::to_string(i);
    e.server.set_active_expire_enabled(false);
    e.require(e.ask({"SET", a, "A", "PX", "60000"}) == "+OK\r\n", "seed a");
    auto& u = e.connect("reader", mid).send({{"MGET", a, f}});
    e.parse(u);
    virtual_ns += 120'000'000'000ull;
    const bool nx = verb == "MSETNX";
    auto& x = e.connect("older", mid).send({{"DEL", b, z}});
    auto& y = e.connect("younger", lo).send({nx ? std::vector<std::string>{verb, a, "y", z, "y", b, "y"}
                                                : std::vector<std::string>{verb, a, z, b}});
    e.parse(x);
    e.parse(y);
    later(x);
    arrive(e, y, a, b);
    e.pass(hi);
    e.require(!group(y).epoch && txn_group_ready(group(x), home(e, b), head(x)),
              "younger displaced a, older holds b");
    for (unsigned owner : {lo, hi, lo}) e.pass(owner);
    e.require(e.counter(TxnCounter::GroupWounds) == 1, "older wounds younger");
    finish(e);
    uint64_t reports = 0;
    for (unsigned sid = 0; sid < e.server.nshards(); ++sid)
        reports += e.server.shard(sid).stats().expired;
    // A read-local reader takes its instant when it runs. Then nothing is held for it.
    std::printf("held %s reports=%llu reader sees a=%d\n", verb.c_str(), (unsigned long long)reports,
                u.last() == "*2\r\n" + bulk("A") + "$-1\r\n");
    e.require(y.last() == (nx ? ":1\r\n" : ":0\r\n"), "the write does not see a");
    e.require(reports == 1, "one elapsed key, one report");
}
#endif

// An aborted install is physically present, but never counts as a removed value.
void veto(Engine& e) {
    auto a = e.key(hi, "a"), b = e.key(mid, "b"), f = e.key(lo, "busy");
    e.require(e.ask({"SET", f, "busy"}) == "+OK\r\n", "seed veto");
    auto& w = e.connect("NX", lo).send({{"MSETNX", a, "no", f, "no"}});
    auto& d = e.connect("D", mid).send({{"UNLINK", a, b, a}});
    e.parse(w);
    arrive(e, w, a, f);
    e.pass(hi);
    e.require(!group(w).epoch && !group(w).aborted &&
                  home(e, a).store().atomic_has_physical(FlatStore::hash_key(Slice(a)), Slice(a)),
              "NX installed a");
    e.parse(d);
    e.pass(lo);
    e.require(group(w).aborted && !present(e, a), "veto after install");
    finish(e);
    e.require(w.last() == ":0\r\n" && d.last() == ":0\r\n" && present(e, f),
              "aborted candidate does not count");
}

void stream(Engine& e) {
    auto a = e.key(hi, "hot"), b = e.key(lo, "b"), c = e.key(mid, "c");
    auto& f = e.connect("F", lo).send({{"MSET", a, "1", b, "1"}});
    auto& w = e.connect("W", hi);
    auto& d = e.connect("D", mid).send({{"DEL", a, c, a}});
    e.parse(f);
    e.pass(hi);
    e.parse(d);
    later(d);
    e.pass(hi);
    e.require(!group(f).epoch && !group(d).epoch && e.server.txn_units_refused(),
              "arrival refused by undecided blind MSET");
    w.send({{"MSET", a, "2", b, "2"}}).send({{"MSET", b, "3", a, "3"}});
    e.parse(w);
    e.require(group(w).group_attempt(), "MSET on a listed key must take claims");
    finish(e);
    e.require(d.last() == ":1\r\n" && f.last() == "+OK\r\n" && w.last() == "+OK\r\n" &&
                  e.counter(TxnCounter::GroupClaimedWrites), "writer and delete both progress");
}

// E.X04 with deletes. The archived Claims flow alternates MSET with UNLINK, which no longer runs
// blind. Both competitors are MSETs here, so one of them is undecided on the hot key at every pass
// of its owner. DEL and UNLINK join the Claims card's victims.
std::vector<Unit> victims() {
    auto all = units;
    all.push_back({"del-repeat", [](auto& a, auto& b) -> Commands { return {{"DEL", a, b, a}}; }});
    all.push_back({"unlink", [](auto& a, auto& b) -> Commands { return {{"UNLINK", a, b, a}}; }});
    return all;
}

void pressure(Engine& e, const Unit& unit) {
    auto hot = e.key(hi, "hot"), other = e.key(lo, "other");
    auto a = e.key(lo, "a"), b = e.key(mid, "b"), p = e.key(hi, "p"), q = e.key(lo, "q");
    auto& f = e.connect("F", lo);
    auto& g = e.connect("G", mid);
    auto& h = e.connect("independent", hi);
    auto& u = e.connect(unit.name, mid);
    const auto claimed = [&] { return e.counter(TxnCounter::GroupClaimedWrites); };
    unsigned turn = 0;
    auto cycle = [&] {
        auto issue = [&](Conn& c, unsigned id, auto& x, auto& y) {
            if (c.done()) c.send({{"MSET", x, "1", y, "1"}});
            e.act(id);
        };
        auto owner = [&](unsigned id) { e.act(e.conns.size() + id); };
        // The first EVAL of a body advances F1's dispatch version. The parser leaves that frame
        // unread, and the IO loop parses it again on its next pass.
        if (u.c.has_input()) e.act(3);
        issue(f, 0, hot, a);
        owner(hi);
        owner(mid);
        issue(g, 1, hot, b);
        owner(hi);
        owner(lo);
        issue(h, 2, p, q);
        for (unsigned i = 0; i < Engine::kOwners; ++i) owner(Engine::kOwners + i);
        virtual_ns += 1000000;
        e.log.clear();
        ++turn;
    };
    for (int i = 0; i < 4; ++i) cycle();
    e.require(!claimed() && !g.done(), "blind overlap before admission");
    const auto commands = unit.commands(hot, other);
    u.send(commands);
    e.act(3);
    const auto started = turn;
    const auto independent = h.replies.size();
    while (!u.done() && turn - started < Engine::kFairRounds) cycle();
    std::printf("pressure %s cycles=%u claimed=%llu independent=%zu\n", unit.name, turn - started,
                (unsigned long long)claimed(), h.replies.size() - independent);
    e.require(u.done(), "victim progressed");
    e.require(h.replies.size() + 1 >= independent + turn - started, "disjoint flow progressed");
    if (commands.front().front() == "DEL" || commands.front().front() == "UNLINK")
        e.require(u.last() == ":1\r\n", "delete displaced exactly the hot key");
    for (int i = 0; i < 4; ++i) cycle();
    const auto placed = claimed();
    e.require(placed, "refusal promoted overlapping writers");
    const auto answered = [&] { return f.replies.size() + g.replies.size() + h.replies.size(); };
    const auto first = answered();
    for (int i = 0; i < 16; ++i) cycle();
    e.require(placed == claimed() && answered() == first + 3 * 16,
              "all three flows run blind again in every cycle");
    finish(e);
}

void exec_delete(Engine& e) {
    auto a = e.key(hi, "a"), b = e.key(lo, "b");
    auto& c = e.connect("txn", mid).send({{"MULTI"}, {"MSET", a, "1", b, "2"},
        {"UNLINK", b, a, b, a}, {"SET", a, "3"}, {"DEL", a, a}, {"EXEC"}});
    finish(e);
    e.require(c.last() == "*4\r\n+OK\r\n:2\r\n+OK\r\n:1\r\n" && !present(e, a) && !present(e, b),
              "cross-shard and local delete see earlier EXEC writes");
}

void wide(Engine& e) {
    constexpr uint32_t n = 50000;
    std::vector<std::string> args{"DEL"};
    std::vector<uint8_t> status;
    std::vector<uint32_t> seen;
    std::vector<std::string> seed{"MSET"};
    for (uint32_t i = 0; i < n; ++i) {
        const std::string key(reinterpret_cast<const char*>(&i), sizeof(i));
        const bool live = i == 0 || i == n / 2 || i + 1 == n;
        if (live) seed.insert(seed.end(), {key, "x"});
        seen.push_back(args.size() - 1);
        args.push_back(key);
        status.push_back(live);
        if (i % 4 == 0) {
            args.push_back(args[1]);
            status.push_back(false);
        }
    }
    for (uint32_t i = n; i > 0; i -= 2) {
        args.push_back(args[1 + seen[i - 1]]);
        status.push_back(false);
    }
    e.require(e.ask(seed) == "+OK\r\n", "seed first, middle and last");
    auto& d = e.connect("wide", mid).send({args});
    size_t avail = 0, want = d.chunks.front().first.size();
    e.require(d.c.read_space(want, avail, true) && avail >= want, "grow for wide frame");
    e.parse(d);
    auto* s = head(d).scatter_state();
    e.require(s && s->key_count == status.size(), "retain original slots");
    std::vector<uint32_t> actual;
    for (uint32_t i = 0; i < s->nsub; ++i) {
        const auto& g = s->groups[i];
        auto* first = s->key_order + g.begin;
        e.require(std::is_sorted(first, first + g.count), "stable shard order");
        actual.insert(actual.end(), first, first + g.count);
    }
    std::sort(actual.begin(), actual.end());
    e.require(actual == seen, "exactly the first 50000 positions");
    for (unsigned r = 0; r < Engine::kFairRounds && !s->epoch; ++r)
        for (unsigned owner = 0; owner < Engine::kOwners; ++owner) e.pass(owner);
    e.require(s->epoch && !s->aborted && std::equal(status.begin(), status.end(), s->status),
              "wide status vector and claim escalation");
    finish(e);
    e.require(d.last() == ":3\r\n", "count three distinct displacements");

    // The other owner filter of B.B23: an EXEC child whose keys share one shard runs on it as a
    // local command. Take that shard's keys in the same order, each a second time in reverse.
    std::vector<std::string> local{"DEL"};
    for (const auto arg : seen)
        if (home(e, args[1 + arg]).id() == home(e, args[1]).id()) local.push_back(args[1 + arg]);
    const auto distinct = local.size() - 1;
    for (auto i = distinct; i; --i) local.push_back(local[i]);
    e.require(distinct > kTxnClaimsPerShard, "one shard, past the claim cap");
    e.require(e.ask({"MSET", local[1], "x", local[1 + distinct / 2], "x", local[distinct], "x"}) ==
                  "+OK\r\n", "seed one shard");
    auto& x = e.connect("exec", mid).send({{"MULTI"}, local, {"EXEC"}});
    want = x.chunks.front().first.size();
    e.require(x.c.read_space(want, avail, true) && avail >= want, "grow for EXEC");
    finish(e);
    e.require(x.last() == "*1\r\n:3\r\n", "EXEC counts three distinct displacements");
}

void notifications(Engine& e) {
    auto a = e.key(hi, "a"), b = e.key(lo, "b");
    e.server.set_notify_events(NOTIFY_NEW | NOTIFY_KEYEVENT);
    e.server.pubsub_active_channel_added();
    notify_subscription("__key*", true, true);
    for (unsigned sid = 0; sid < e.server.nshards(); ++sid)
        e.server.shard(sid).set_notify_mask(e.server.configured_notify_events());
    // The stepped harness has no live configuration loop. Select the
    // observing spec for both operations before stepping either owner.
    const auto observed = [&](const std::vector<std::string>& args) {
        auto& c = e.connect("observed", mid).send({args});
        e.parse(c);
        auto& op = head(c);
        op.spec = command_notify_variant(op.spec);
        finish(e);
        return c.last();
    };
    e.require(observed({"MSETNX", a, "A", b, "B", a, "end"}) == ":1\r\n" &&
                  e.server.notify_events_fired() == 2 && e.ask({"GET", a}) == bulk("end"),
              "one new-key event per distinct key, last assignment wins");
    e.require(observed({"MSET", b, "B", a, "X", b, "last"}) == "+OK\r\n" &&
                  e.server.notify_events_fired() == 2 && e.ask({"GET", b}) == bulk("last"),
              "no new-key event on replacement");
    e.server.pubsub_active_channel_removed();
}

// Repeat the Claims directed cases and seeded schedules with D-W5 role entry.
void claims(Engine& e) {
    // As in Claims, isolate rows. Reclaim charges FLUSH for each resident, including
    // unrelated keys left by earlier schedules. Keep the same fair-round bound.
    for (const auto& row : rows) isolated([&] {
        Outcome sum;
        constexpr unsigned seeds = 20000; // same coverage and schedules as Claims
        for (unsigned n = 0; n <= seeds; ++n) {
            const auto result = play(e, row, [&](unsigned actions) {
                return n ? schedule_of(n - 1, actions, n % 2 ? (n - 1) % 24 : 48) : row.directed;
            }, false);
            if (result.stalled) e.print_stall();
            e.require(!result.stalled && !result.violations, "Claims progress and order");
            sum.place_waits += result.place_waits;
            sum.wounds += result.wounds;
            sum.blind += result.blind;
            sum.claimed += result.claimed;
        }
        std::printf("%s schedules=%u waits=%llu wounds=%llu restarts=%llu claimed=%llu\n",
                    row.name, seeds + 1, (unsigned long long)sum.place_waits,
                    (unsigned long long)sum.wounds, (unsigned long long)sum.blind,
                    (unsigned long long)sum.claimed);
        e.require((!std::strcmp(row.name, "flush-save") || !std::strcmp(row.name, "flush-rewrite"))
                    ? e.save_waits > 0 :
                    sum.place_waits && sum.wounds &&
                    (std::strncmp(row.name, "pair-", 5) || sum.claimed), "Claims exposure");
    });
}
}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    tomo::g_ring_epoll_mode = true;
    Engine::require(tomo::command_registry_init(false), "registry");
    const std::string want = argc > 1 ? argv[1] : "all";
    d8_no_wound = want == "no-wound";
    unsigned failures = 0, cases = 0;
    const auto run = [&](const std::string& name, const std::function<void(Engine&)>& test) {
        const std::string group = name.substr(0, name.find('-'));  // "pressure" runs every victim
        if (want != "all" && want != name && want != group && !(d8_no_wound && name == "wound"))
            return;
        for (bool rl : {false, true}) {
            ++cases;
            Engine::context = name + (rl ? " rl+reorder" : " plain");
            auto pid = fork();
            if (pid == 0) {
                Engine::local_reorder = rl;
                auto& e = start();
                test(e);
                e.close_all();
                std::printf("PASS %s\n", Engine::context.c_str());
                std::_Exit(0);
            }
            int status = 1;
            if (pid <= 0 || waitpid(pid, &status, 0) != pid || status) {
                ++failures;
                std::printf("FAIL %s status=%d\n", Engine::context.c_str(), status);
            }
        }
    };
    run("del", [](Engine& e) { between(e, "DEL"); });
    run("unlink", [](Engine& e) { between(e, "UNLINK"); });
    run("watch", watched);
    run("opposite", opposite);
    run("wound", [](Engine& e) { wound(e, false); });
#if TOMO_STRICT_BUILD
    run("census", [](Engine& e) { wound(e, true); });
#endif
    run("veto", veto);
    run("stream", stream);
    run("exec", exec_delete);
    run("wide", wide);
    run("notify", notifications);
    for (const auto& unit : victims())
        run(std::string("pressure-") + unit.name, [&](Engine& e) { pressure(e, unit); });
    if (want == "claims") run("claims", claims);
#if !TOMO_STRICT_BUILD
    if (want == "held")
        for (const std::string verb : {"UNLINK", "MSETNX"})
            run("held-" + verb, [&](Engine& e) { held(e, verb); });
#endif
    std::printf("D8 cases=%u failed=%u\n", cases, failures);
    return !cases || failures ? 1 : 0;
}
