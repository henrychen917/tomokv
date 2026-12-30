// Waiters card: one outcome for every blocked command, and one order for all of them. v13_loop.h has
// the hand-driven loop. v13_waiters_race.cc runs the same phases on real threads, and
// v13_waiters_live.py checks the same rules on a server.
#define TOMO_BLOCKING_UAF_UNIT
#include "tests/v13_loop.h"
#include "src/cmd/multidb.cc"

// The ACL check sits between an owner's claim and its pop (linked with --wrap).
#define V13_RECHECK "_ZN4tomo20acl_recheck_blockingERNS_6ClientERNS_2OpERNS_9ThreadCtxEb"
bool real_recheck(tomo::Client&, tomo::Op&, tomo::ThreadCtx&, bool) asm("__real_" V13_RECHECK);
bool wrap_recheck(tomo::Client&, tomo::Op&, tomo::ThreadCtx&, bool) asm("__wrap_" V13_RECHECK);
static std::function<void()> before_pop;  // runs once
bool wrap_recheck(tomo::Client& client, tomo::Op& op, tomo::ThreadCtx& self, bool tell) {
    if (before_pop) std::exchange(before_pop, nullptr)();
    return real_recheck(client, op, self, tell);
}

static thread_local unsigned refuse_new = 0;  // the allocation that fails, counted from here
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    return refuse_new && !--refuse_new ? nullptr : std::malloc(bytes);
}
void* operator new(std::size_t bytes) {
    void* memory = operator new(bytes, std::nothrow);
    if (!memory) throw std::bad_alloc();
    return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace tomo {
struct NetcmdRegression {
#include "v13_loop.inc"

    using L = Loop<true>;
    using Conn = L::Conn;
    using Words = std::vector<std::string>;

    static std::string wire(const Words& words) {
        std::string out = "*" + std::to_string(words.size()) + "\r\n";
        for (const auto& word : words) out += bulk(word);
        return out;
    }
    static Op& first_op(const Conn& conn) {
        return conn.client->rob().at(conn.client->rob().flush_id());
    }
    static BlockingState* state_of(const Conn& conn) {
        auto& rob = conn.client->rob();
        return rob.flush_id() == rob.dispatch_id() ? nullptr : first_op(conn).blocking_state();
    }
    static bool parked(const Conn& conn) {
        auto* state = state_of(conn);
        return state && state->phase.load() == BlockingPhase::Parked && !state->active_tasks.load();
    }
    static void park(L& loop, const Conn& conn, const Words& command) {
        loop.send(conn, wire(command));
        loop.turns(4);
        require(parked(conn), "the command is parked");
    }
    static void setup(L& loop, const Conn& conn, std::initializer_list<Words> commands) {
        for (const auto& command : commands)
            require(loop.ask(conn, wire(command))[0] != '-', command[0].c_str());
    }
    static std::string quoted(std::string text) {
        for (size_t at = 0; (at = text.find("\r\n", at)) != std::string::npos;) text.replace(at, 2, " ");
        return "'" + text + "'";
    }
    // Waits for this many bytes, then for whatever else comes.
    static void expect(L& loop, const Conn& conn, const std::string& request, const std::string& want,
                       const std::string& what) {
        std::string got = loop.ask(conn, request, want.size());
        loop.turns(4);
        got += loop.read(conn);
        check(got == want, what + ": got " + quoted(got) + ", want " + quoted(want));
    }

    // ---- the four families ----
    enum class Kind { List, Zset, Stream, Group };
    static Words wait_for(Kind kind, const std::string& key, const std::string& who = "c") {
        switch (kind) {
            case Kind::List: return {"BLPOP", key, "0"};
            case Kind::Zset: return {"BZPOPMIN", key, "0"};
            case Kind::Stream: return {"XREAD", "BLOCK", "0", "STREAMS", key, "0"};
            default: return {"XREADGROUP", "GROUP", "g", who, "COUNT", "1", "BLOCK", "0", "STREAMS", key, ">"};
        }
    }
    static Words give(Kind kind, const std::string& key, const std::string& n) {
        if (kind == Kind::List) return {"RPUSH", key, "v" + n};
        if (kind == Kind::Zset) return {"ZADD", key, n, "v" + n};
        return {"XADD", key, n + "-1", "f", "v" + n};
    }
    static std::string gets(Kind kind, const std::string& key, const std::string& n) {
        if (kind == Kind::List) return "*2\r\n" + bulk(key) + bulk("v" + n);
        if (kind == Kind::Zset) return "*3\r\n" + bulk(key) + bulk("v" + n) + bulk(n);
        return "*1\r\n*2\r\n" + bulk(key) + "*1\r\n*2\r\n" + bulk(n + "-1") + "*2\r\n" + bulk("f") + bulk("v" + n);
    }
    // A pop that does not wait, and its answer when nothing is left.
    static std::pair<Words, std::string> take(Kind kind, const std::string& key) {
        if (kind == Kind::List) return {{"LPOP", key}, "$-1\r\n"};
        if (kind == Kind::Zset) return {{"ZPOPMIN", key}, "*0\r\n"};
        return {{"XREADGROUP", "GROUP", "g", "late", "STREAMS", key, ">"}, "*-1\r\n"};
    }
    static void group(L& loop, const Conn& conn, Kind kind, const std::string& key) {
        if (kind == Kind::Group) setup(loop, conn, {{"XGROUP", "CREATE", key, "g", "0", "MKSTREAM"}});
    }

    // ---- O.N06: one winner ----
    // Owner 1 parked the command and has not left yet. Owner 0 claims it for an element. Before the
    // pop runs, the connection asks to end the command, and then owner 1 leaves last.
    static void claim_then_close() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        park(loop, waiter, {"BLPOP", key, other, "0"});
        auto* state = state_of(waiter);
        state->active_tasks.fetch_add(1);
        bool ran = false, early = false;
        before_pop = [&] {
            ran = true;
            loop.as_thread(loop.f.io_id);
            (void)blocking_cancel_client(loop.f.server, *loop.io.self_, loop.io.ring_, *waiter.client);
            loop.as_thread(1);
            blocking_task_done(*state, loop.f.server.thread(1), loop.f.loops[1].ring());
            early = first_op(waiter).state.load() == OpState::Done;
            if (early) loop.pass();  // the IO is another thread: it retires what is done
            loop.as_thread(0);
        };
        expect(loop, pusher, wire({"RPUSH", key, "v"}) + wire({"LLEN", key}), ":1\r\n:0\r\n",
               "N06 the pop takes the element");
        require(ran, "the pop reached its ACL check");
        check(!early, "N06 nobody ends the command while an owner still pops for it");
        expect(loop, waiter, "", "*2\r\n" + bulk(key) + bulk("v"), "N06 the popped element is the reply");
    }
    // The other order: the close is first, so the element stays.
    static void close_then_claim() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        park(loop, waiter, {"BLPOP", key, other, "0"});
        auto* state = state_of(waiter);
        state->active_tasks.fetch_add(1);
        (void)blocking_cancel_client(loop.f.server, *loop.io.self_, loop.io.ring_, *waiter.client);
        expect(loop, pusher, wire({"RPUSH", key, "v"}) + wire({"LLEN", key}), ":1\r\n:1\r\n",
               "N06 a closed waiter takes nothing");
        check(first_op(waiter).state.load() != OpState::Done, "N06 the last participant ends the command");
        blocking_task_done(*state, loop.f.server.thread(1), loop.f.loops[1].ring());
        loop.turns(4);
        check(!waiter.client->blocked(), "N06 the command has ended");
    }
    // A close while owner 1 still has to register: no owner may park or serve the command after it.
    static void close_while_registering() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        loop.send(waiter, wire({"BLPOP", key, other, "0"}));
        loop.pass();
        loop.owner(0);
        // Multi-key pops start by registering at each owner. Leave the second owner unvisited.
        require(state_of(waiter)->phase.load() == BlockingPhase::Registering &&
                    loop.f.server.blocking_waiters() == 1, "half registered");
        (void)blocking_cancel_client(loop.f.server, *loop.io.self_, loop.io.ring_, *waiter.client);
        expect(loop, pusher, wire({"RPUSH", other, "v"}) + wire({"LLEN", other}), ":1\r\n:1\r\n",
               "N06 a closed waiter takes nothing");
        check(!waiter.client->blocked(), "N06 the command has ended");
    }

    // ---- the first of its keys that has something ----
    static bool owes(L& loop, const std::string& key) {
        return loop.f.server.blocking_signal(loop.shard_of(key, 0)).owes.load();
    }
    static bool placed(const Conn& conn, size_t key) { return std::atomic_ref(state_of(conn)->keys[key].place).load(); }

    // While a client is being put down a key calls, and somebody else takes the element. The next round begins without
    // that call. (Every round went back to the empty key, and what came to the other one lay there.)
    static void called_in_vain() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        loop.send(waiter, wire({"BLPOP", key, other, "0"}));
        loop.pass();
        loop.owner(0);
        auto* state = state_of(waiter);
        require(state->phase.load() == BlockingPhase::Registering && placed(waiter, 0), "half registered");
        expect(loop, pusher, "", "", "nothing yet");
        require(parked(waiter), "it waits");
        state->phase.store(BlockingPhase::NeedRegister);  // a pop that came too late sends it round once more
        loop.as_thread(0);
        require(blocking_post_groups(*state, loop.f.server.thread(0), loop.f.loops[0].ring()), "the next round");
        loop.owner(1);
        blocking_atomic_min(state->candidate, 0);  // its first key calls, and is empty again when owner 0 comes last
        loop.turns(8);
        check(parked(waiter), "a call that came to nothing is forgotten");
        expect(loop, pusher, wire({"RPUSH", other, "v"}), ":1\r\n", "a push to its other key");
        expect(loop, waiter, "", "*2\r\n" + bulk(other) + bulk("v"), "the client gets it");
    }
    // The owner of a later key serves a client only if no owner of an earlier one owes it a look. The claim of a unit that
    // writes there is such a debt. Another command can take the claim out of the line as soon as the unit is decided,
    // before the unit says so itself. The debt stays, now as a turn that is due.
    static void claim_hands_over() {
        L loop;
        auto waiter = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        park(loop, waiter, {"BLPOP", key, other, "0"});
        loop.turns(4);
        auto& shard = loop.f.server.shard(loop.shard_of(key, 0));
        auto* registry = blocking_registry_get(shard, false);
        require(registry && !owes(loop, key), "nothing is owed at rest");
        std::atomic<uint64_t> epoch{0};
        std::atomic<bool> aborted{false};
        std::atomic<uint32_t> refs{0};
        const auto name = watch_key_name(slice(key));
        for (const bool runs : {true, false}) {
            epoch.store(0);
            loop.as_thread(0);
            require(shard.watch_append_reservation(
                        name, Shard::WatchReservation{&epoch, &epoch, &aborted, &refs, nullptr, 0, false, true}),
                    "a claim");
            shard.owe_blocked_clients();
            registry->settle(shard);
            check(owes(loop, key), "a unit that writes here owes a look");
            check(!shard.watch_write_ready(slice(key)), "the claim holds others back");
            epoch.store(runs ? 1 : kAtomicCancelledEpoch);
            check(shard.watch_write_ready(slice(key)), "decided: the next command takes the claim out");
            registry->settle(shard);
            check(owes(loop, key), "and the look is still owed");
            check(registry->pending(shard), "as a turn");
            loop.turns(4);
            check(!owes(loop, key) && parked(waiter), "until the clients have been asked");
        }
    }
    // One key has called the client, in vain. The task that finds that out, or the next round, waits for room in a lane.
    // Meanwhile the client keeps its place at the other key, whose owner has something for it and says that it owes a look.
    static void held_by_a_lane(BlockingPhase phase, bool taken) {
        L loop;
        auto waiter = loop.connect(), behind = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "a"), other = loop.key(1, "b");
        park(loop, waiter, {"BLPOP", key, other, "0"});
        park(loop, behind, {"BLPOP", key, "0"});
        loop.turns(4);
        require(!owes(loop, key), "nothing is owed at rest");
        auto* state = state_of(waiter);
        state->selected = 1;
        state->phase.store(phase);
        expect(loop, pusher, wire({"RPUSH", key, "v"}), ":1\r\n", "a push to its first key");
        check(placed(waiter, 0) && owes(loop, key), "it stands there, and is owed a look");
        check(parked(behind), "nobody behind it goes first");
        if (taken) expect(loop, pusher, wire({"LPOP", key}), bulk("v"), "another command takes the element");
        loop.as_thread(0);
        auto &self = loop.f.server.thread(0);
        auto &ring = loop.f.loops[0].ring();
        require(phase == BlockingPhase::NeedSelected ? blocking_post_selected(*state, self, ring)
                                                     : blocking_post_groups(*state, self, ring), "there is room again");
        loop.turns(16);
        if (taken) {
            check(parked(waiter) && parked(behind), "both wait on");
            check(!owes(loop, key), "and nothing is owed any more");
            expect(loop, pusher, wire({"RPUSH", key, "v"}), ":1\r\n", "the next element");
        }
        expect(loop, waiter, "", "*2\r\n" + bulk(key) + bulk("v"), "the element is for the first in the line");
        check(parked(behind), "the other one waits on");
    }

    // ---- O.N05: a returned move belongs to its IO ----
    // The move found nothing. Its connection has gone, so the IO ends the command and frees the block
    // as soon as it sees the phase. Under ASAN the coordinator may not look at the block any more.
    static void returned(bool registered) {
        L loop;
        auto waiter = loop.connect(), thief = loop.connect();
        const std::string key = loop.key(0, "s"), target = loop.key(1, "d");
        const Words move{"BLMOVE", key, target, "LEFT", "RIGHT", "0"};
        static std::function<void()> io;
        bool ran = false;
        io = [&] {
            ran = true;
            ::close(waiter.peer);
            for (unsigned i = 0; i < 8; ++i) loop.pass();
            check(loop.released(waiter) || !waiter.client->blocked(), "N05 the IO has ended the command");
        };
        blocking_uaf_after_repark_hook = [] { std::exchange(io, nullptr)(); };
        if (registered) {
            park(loop, waiter, move);
            loop.send(thief, wire({"RPUSH", key, "v"}) + wire({"LPOP", key}));
        } else {  // it finds the element at once, so it never enters a queue
            setup(loop, thief, {{"RPUSH", key, "v"}});
            loop.send(waiter, wire(move));
            loop.pass();
            // Right behind it at the same owner. A move that is ready goes out before anything newly parsed.
            loop.send(thief, wire({"LPOP", key}));
            loop.pass();
            loop.owner(0);
            require(state_of(waiter)->phase.load() == BlockingPhase::MoveRequested, "the move is claimed");
        }
        loop.turns(12);
        blocking_uaf_after_repark_hook = nullptr;
        require(ran, "the move came back");
        loop.turns(4);
        auto& shard = loop.f.server.shard(loop.shard_of(key, 0));
        check(!loop.f.server.blocking_signal(shard.id()).notes.load() && !shard.has_blocking_waiters(),
              "N05 neither a place nor a note survives the closed move");
        check(!loop.f.server.blocking_waiters(), "N05 no entry is left behind");
    }

    // ---- L.W03: a claimed move keeps its place ----
    enum class Dest { SameOwner, OtherOwner, WrongType };
    static void move_first(Dest dest) {
        L loop;
        auto mover = loop.connect(), popper = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "s"), target = loop.key(dest == Dest::OtherOwner ? 1 : 0, "d");
        if (dest == Dest::WrongType) setup(loop, pusher, {{"SET", target, "x"}});
        park(loop, mover, {"BLMOVE", key, target, "LEFT", "RIGHT", "0"});
        park(loop, popper, {"BLPOP", key, "0"});
        expect(loop, pusher, wire({"RPUSH", key, "one"}) + wire({"RPUSH", key, "two"}), ":1\r\n:2\r\n",
               "W03 two pushes");
        const bool refused = dest == Dest::WrongType;
        const std::string error = "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n";
        expect(loop, mover, "", refused ? error : bulk("one"), "W03 the longest waiter, a move");
        expect(loop, popper, "", "*2\r\n" + bulk(key) + bulk(refused ? "one" : "two"), "W03 the next waiter");
        expect(loop, pusher, wire({"LRANGE", key, "0", "-1"}), refused ? "*1\r\n" + bulk("two") : "*0\r\n",
               "W03 what is left");
        if (!refused)
            expect(loop, pusher, wire({"LRANGE", target, "0", "-1"}), "*1\r\n" + bulk("one"), "W03 what moved");
    }
    // A pop that does not wait takes the element first. The move waits on, still in front.
    static void move_returns() {
        L loop;
        auto mover = loop.connect(), popper = loop.connect(), thief = loop.connect();
        const std::string key = loop.key(0, "s"), target = loop.key(1, "d");
        park(loop, mover, {"BLMOVE", key, target, "LEFT", "RIGHT", "0"});
        park(loop, popper, {"BLPOP", key, "0"});
        expect(loop, thief, wire({"RPUSH", key, "one"}) + wire({"LPOP", key}), ":1\r\n" + bulk("one"),
               "W03 the element is gone before the move runs");
        loop.turns(12);
        require(parked(mover) && parked(popper), "both wait on");
        expect(loop, thief, wire({"RPUSH", key, "two"}), ":1\r\n", "W03 the next element");
        expect(loop, mover, "", bulk("two"), "W03 the longest waiter gets it");
        check(parked(popper), "W03 the next waiter waits on");
    }
    // The move ends in another way: who waited behind it is served without another push.
    static void move_ends(bool unblock) {
        L loop;
        auto mover = loop.connect(), popper = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "s"), target = loop.key(1, "d");
        park(loop, mover, {"BLMOVE", key, target, "LEFT", "RIGHT", "0"});
        park(loop, popper, {"BLPOP", key, "0"});
        loop.send(pusher, wire({"RPUSH", key, "one"}));
        loop.pass();
        loop.owner(0);  // claims the move for the element
        require(state_of(mover)->phase.load() == BlockingPhase::MoveRequested, "the move is claimed");
        if (unblock)
            check(loop.io.climon_unblock_local(mover.id, false), "W03 the move has not run, so it is blocked");
        else
            loop.io.close_client(mover.client);
        expect(loop, popper, "", "*2\r\n" + bulk(key) + bulk("one"), "W03 the next waiter gets the element");
        if (unblock) expect(loop, mover, "", "*-1\r\n", "W03 the move was unblocked");
    }

    // ---- L.W01: readiness during a swap ----
    // The producer was admitted before the swap and runs while the swap drains. Its database is not
    // one of the two. Nothing else is ever written.
    static void drained(Kind kind, bool destroyed, bool abandoned) {
        L loop(16);
        auto waiter = loop.connect(), pusher = loop.connect(), swapper = loop.connect();
        const std::string key = loop.key(0, "k", 5);
        setup(loop, waiter, {{"SELECT", "5"}});
        setup(loop, pusher, {{"SELECT", "5"}});
        group(loop, pusher, kind, key);
        park(loop, waiter, wait_for(kind, key));
        loop.send(pusher, wire(destroyed ? Words{"XGROUP", "DESTROY", key, "g"} : give(kind, key, "1")));
        loop.pass();
        loop.send(swapper, wire({"SWAPDB", "0", "1"}));
        loop.pass();
        require(loop.f.server.database_boundary_active(), "the swap drains");
        require(first_op(pusher).state.load() != OpState::Done, "the producer waits for its owner");
        loop.owner(0);
        require(first_op(pusher).state.load() == OpState::Done && loop.f.server.database_boundary_active(),
                "the producer ran in the drain");
        if (abandoned) {
            loop.io.close_client(swapper.client);
            loop.pass();  // no other worker has a part in this
            check(!loop.f.server.database_boundary_active(), "W01 an abandoned swap ends at once");
        }
        std::string got = loop.ask(waiter, "", destroyed ? 1 : gets(kind, key, "1").size());
        check(!loop.f.server.database_boundary_active(), "W01 the swap is over");
        if (destroyed)
            check(!got.rfind("-NOGROUP", 0), "W01 the lost group ends the wait: " + quoted(got));
        else
            check(got == gets(kind, key, "1"), "W01 the waiter gets the element: " + quoted(got));
        if (!abandoned) expect(loop, swapper, "", "+OK\r\n", "W01 the swap answers");
    }

    // The push has already woken the command when the swap begins, but the IO has not run it again
    // yet. The swap waits for every command from before it, so it waits for this one: it still runs.
    static void woken(Kind kind) {
        L loop(16);
        auto swapper = loop.connect(), waiter = loop.connect(), pusher = loop.connect(), other = loop.connect();
        const std::string key = loop.key(0, "s"), target = loop.key(1, "d");
        const bool move = kind == Kind::List;
        setup(loop, other, {{"SELECT", "1"}});
        park(loop, waiter, move ? Words{"BLMOVE", key, target, "LEFT", "RIGHT", "0"} : wait_for(kind, key));
        loop.send(pusher, wire(give(kind, key, "1")));
        loop.pass();
        loop.owner(0);
        const auto woke = [&] {
            return state_of(waiter) && state_of(waiter)->phase.load() == BlockingPhase::MoveRequested;
        };
        require(woke(), "the push has woken it");
        // As if its IO met the swapper first: the swap begins before this pass gets to the waiter.
        auto& client = *swapper.client;
        require(!loop.f.server.database_boundary_begin(client, loop.f.io_id, client.rob().dispatch_id()) &&
                    loop.f.server.database_boundary_active(), "the swap drains");
        const std::string want = move ? bulk("v1") : gets(kind, key, "1");
        expect(loop, waiter, "", want, "a command that was woken before the swap ends");
        expect(loop, swapper, wire({"SWAPDB", "0", "1"}), "+OK\r\n", "the swap ends");
        if (move)
            expect(loop, other, wire({"LRANGE", target, "0", "-1"}), "*1\r\n" + bulk("v1"),
                   "the element moved before the swap");
    }

    // ---- L.W02: order across a swap ----
    // Every connection first waits at a gate, so its IO looks at them in this order in every pass:
    // the swapper, `second`, `first`. But `first` waits longer for the key than `second`.
    enum class Data { Before, After, InExec };
    static void swapped(Kind kind, Data data) {
        L loop(16);
        auto swapper = loop.connect(), second = loop.connect(), first = loop.connect(), other = loop.connect(),
             gates = loop.connect();
        const std::string key = loop.key(0, "k"), gate[] = {loop.key(1, "g"), loop.key(2, "g")};
        setup(loop, other, {{"SELECT", "1"}});
        group(loop, gates, kind, key);
        group(loop, other, kind, key);
        if (data == Data::Before) setup(loop, other, {give(kind, key, "1"), give(kind, key, "2")});
        const auto [pop, nothing] = take(kind, key);
        const std::string gives = wire(give(kind, key, "1")) + wire(give(kind, key, "2"));
        const std::string swap = wire({"SWAPDB", "0", "1"});
        loop.send(swapper, wire({"BLPOP", gate[0], "0"}) +
                               (data == Data::Before  ? swap + wire(pop)
                                : data == Data::After ? swap + gives
                                                      : wire({"MULTI"}) + swap + gives + wire({"EXEC"})));
        loop.turns(4);
        loop.send(second, wire({"BLPOP", gate[1], "0"}) + wire(wait_for(kind, key, "second")));
        loop.turns(4);
        park(loop, first, wait_for(kind, key, "first"));
        const auto open = [&](const Conn& conn, const std::string& name) {
            require(parked(conn), "it waits at the gate");
            require(loop.ask(gates, wire({"RPUSH", name, "x"})) == ":1\r\n", "the gate opens");
            const std::string through = "*2\r\n" + bulk(name) + bulk("x");
            std::string got = loop.ask(conn, "", through.size());
            require(!got.rfind(through, 0), "it goes through the gate");
            loop.turns(20);
            return got.substr(through.size()) + loop.read(conn);
        };
        (void)open(second, gate[1]);
        require(parked(second), "both wait for the key");
        uint64_t keys = 0, nokey = 0;
        blocking_key_counts(loop.f.server, keys, nokey);
        check(keys == 2, "W02 the key and a gate are waited for");
        const std::string got = open(swapper, gate[0]);
        if (data == Data::Before)  // the pop is behind the swap in one pipeline
            check(got == "+OK\r\n" + nothing, "W02 nothing is left for a later pop: " + quoted(got));
        expect(loop, first, "", gets(kind, key, "1"), "W02 the longest waiter gets the first element");
        expect(loop, second, "", gets(kind, key, "2"), "W02 the next waiter gets the second");
        blocking_key_counts(loop.f.server, keys, nokey);
        check(!keys && !loop.f.server.blocking_waiters(), "W02 nothing is waited for any more");
    }
    // A parked move goes with the swap too, and its destination with it.
    static void swapped_move() {
        L loop(16);
        auto popper = loop.connect(), mover = loop.connect(), swapper = loop.connect(), other = loop.connect();
        const std::string key = loop.key(0, "k"), target = loop.key(1, "d");
        setup(loop, other, {{"SELECT", "1"}, {"RPUSH", key, "one", "two"}});
        park(loop, mover, {"BLMOVE", key, target, "LEFT", "RIGHT", "0"});
        park(loop, popper, {"BLPOP", key, "0"});
        expect(loop, swapper, wire({"SWAPDB", "0", "1"}), "+OK\r\n", "W02 the swap");
        expect(loop, mover, "", bulk("one"), "W02 the longest waiter, a move");
        expect(loop, popper, "", "*2\r\n" + bulk(key) + bulk("two"), "W02 the next waiter");
        expect(loop, swapper, wire({"LRANGE", target, "0", "-1"}), "*1\r\n" + bulk("one"),
               "W02 the destination is in the same database");
        expect(loop, other, wire({"EXISTS", key, target}), ":0\r\n", "W02 the other database has neither");
    }
    // Several names on several owners, and a database that comes back.
    static void swapped_twice() {
        L loop(16);
        auto waiter = loop.connect(), swapper = loop.connect();
        const std::string one = loop.key(0, "a"), two = loop.key(1, "b"), three = loop.key(2, "c");
        park(loop, waiter, {"BLPOP", one, two, three, one, "0"});
        for (const char* to : {"1", "2", "1"})
            expect(loop, swapper, wire({"SWAPDB", "0", to}), "+OK\r\n", "W02 the swap");
        check(parked(waiter), "W02 the waiter waits on");
        uint64_t keys = 0, nokey = 0;
        blocking_key_counts(loop.f.server, keys, nokey);
        check(keys == 3, "W02 three names are waited for: " + std::to_string(keys));
        expect(loop, swapper, wire({"RPUSH", three, "v"}), ":1\r\n", "W02 a push to the last name");
        expect(loop, waiter, "", "*2\r\n" + bulk(three) + bulk("v"), "W02 the waiter gets it");
        loop.turns(4);
        check(!loop.f.server.blocking_waiters(), "W02 the other names are given up");
    }
    // No memory to move a queue: everyone is registered again, and nobody is lost. (The base has no
    // such steps, so it has no names for them.)
    static constexpr auto kSwapMove = static_cast<BoundaryStage>(4), kSwapPlace = static_cast<BoundaryStage>(5);
    static void swapped_no_memory(BoundaryStage at) {
        L loop(16);
        auto one = loop.connect(), two = loop.connect(), swapper = loop.connect(), sleeper = loop.connect();
        std::string key;  // both of its shards belong to other threads than the IO
        for (unsigned i = 0; key.empty() || loop.owner_of(key, 1) == loop.f.io_id; ++i)
            key = loop.key(0, ("k" + std::to_string(i) + "-").c_str());
        // Every shard has an empty registry after this, so the next allocation is the one to refuse.
        park(loop, sleeper, {"BLPOP", loop.key(loop.f.io_id, "z"), "0"});
        expect(loop, swapper, wire({"SWAPDB", "2", "3"}), "+OK\r\n", "W02 the first swap");
        park(loop, one, wait_for(Kind::List, key));
        park(loop, two, {"BLMOVE", key, loop.key(1, "d"), "LEFT", "RIGHT", "0"});
        const uint32_t owner = loop.owner_of(key, at == kSwapMove ? 0 : 1);
        bool armed = false, refused = false;
        loop.at_swap_step = [&](uint32_t tid, BoundaryStage stage) {
            refused |= armed && !refuse_new;
            refuse_new = armed = stage == at && tid == owner;
        };
        expect(loop, swapper, wire({"SWAPDB", "0", "1"}), "+OK\r\n", "W02 the swap");
        loop.at_swap_step = nullptr;
        require(refused && !refuse_new, "the step ran without memory");
        loop.turns(20);
        check(parked(one) && parked(two), "W02 both wait on");
        (void)loop.ask(swapper, wire({"RPUSH", key, "x"}) + wire({"RPUSH", key, "x"}), 8);
        expect(loop, one, "", "*2\r\n" + bulk(key) + bulk("x"), "W02 the pop gets one");
        expect(loop, two, "", bulk("x"), "W02 the move gets one");
    }
    // A map that changes outside a swap (DEBUG RELOAD): the waiters are registered again.
    static void reloaded() {
        L loop(16);
        auto popper = loop.connect(), mover = loop.connect(), pusher = loop.connect();
        const std::string key = loop.key(0, "k"), other = loop.key(0, "m"), target = loop.key(1, "d");
        park(loop, popper, {"BLPOP", key, "0"});
        park(loop, mover, {"BLMOVE", other, target, "LEFT", "RIGHT", "0"});
        require(loop.f.server.databases().swap(0, 1), "another map");
        ::usleep(20'000);  // the owners look at quiet queues every 10 ms
        loop.turns(20);
        check(parked(popper) && parked(mover), "the waiters are parked again");
        expect(loop, pusher, wire({"RPUSH", key, "v"}) + wire({"RPUSH", other, "w"}), ":1\r\n:1\r\n", "two pushes");
        expect(loop, popper, "", "*2\r\n" + bulk(key) + bulk("v"), "the pop follows the map");
        expect(loop, mover, "", bulk("w"), "the move follows the map");
    }

    // ---- E.B01, L.W04: CLIENT UNBLOCK ----
    static std::string unblock(const Conn& conn, const char* how) {
        return wire({"CLIENT", "UNBLOCK", std::to_string(conn.id), how});
    }
    inline static const std::string kUnblocked = "-UNBLOCKED client unblocked via CLIENT UNBLOCK\r\n";
    static void unblock_twice(bool error_first) {
        L loop;
        auto waiter = loop.connect(), admin = loop.connect();
        park(loop, waiter, {"BLPOP", loop.key(0, "k"), "0"});
        const char* flavor[] = {"TIMEOUT", "ERROR"};
        expect(loop, admin, unblock(waiter, flavor[error_first]) + unblock(waiter, flavor[!error_first]),
               ":1\r\n:0\r\n", "B01 one UNBLOCK ends one wait");
        expect(loop, waiter, "", error_first ? kUnblocked : "*-1\r\n", "B01 the first one decides the reply");
    }
    // The data is first, but its reply has not left yet.
    static void unblock_served() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect(), admin = loop.connect();
        const std::string key = loop.key(0, "k");
        park(loop, waiter, {"BLPOP", key, "0"});
        loop.send(pusher, wire({"RPUSH", key, "v"}));
        loop.pass();
        loop.owner(0);
        require(first_op(waiter).state.load() == OpState::Done, "served, and not retired");
        expect(loop, admin, unblock(waiter, "ERROR"), ":0\r\n", "W04 nothing was unblocked");
        expect(loop, waiter, "", "*2\r\n" + bulk(key) + bulk("v"), "W04 the data is the reply");
    }
    // The command has data and has not looked at it yet: it is not blocked.
    static void unblock_running() {
        L loop;
        auto waiter = loop.connect(), admin = loop.connect();
        const std::string key = loop.key(0, "k");
        setup(loop, admin, {{"RPUSH", key, "v"}});
        loop.send(waiter, wire({"BLPOP", key, "0"}));
        loop.pass();
        require(state_of(waiter) != nullptr, "dispatched, and not run");
        expect(loop, admin, unblock(waiter, "ERROR"), ":0\r\n", "B01 a command that runs is not blocked");
        expect(loop, waiter, "", "*2\r\n" + bulk(key) + bulk("v"), "B01 it goes on");
    }
    // An undecided EXEC holds the key, so its owner cannot serve the waiter. It is still blocked.
    static void unblock_refused() {
        L loop;
        auto waiter = loop.connect(), pusher = loop.connect(), admin = loop.connect();
        const std::string key = loop.key(0, "k"), other = loop.key(1, "o");
        park(loop, waiter, {"BLPOP", key, "0"});
        loop.send(pusher, wire({"MULTI"}) + wire({"RPUSH", key, "v"}) + wire({"RPUSH", other, "v"}) + wire({"EXEC"}));
        // A blocked pop checks every live writer, including a claim whose EXEC has
        // not started its commands yet. Keep the other owner out until the check.
        loop.pass();
        loop.owner(0);
        const bool held = loop.f.server.shard(loop.shard_of(key, 0)).watch_foreign_writer(slice(key), nullptr);
        require(held && parked(waiter), "the EXEC holds the key");
        expect(loop, admin, unblock(waiter, "TIMEOUT"), ":1\r\n", "B01 a waiter behind an EXEC is blocked");
        expect(loop, waiter, "", "*-1\r\n", "B01 it is unblocked");
        expect(loop, admin, wire({"LRANGE", key, "0", "-1"}), "*1\r\n" + bulk("v"), "B01 the element stays");
    }

    // ---- E.B04: no denial for a command that never ran ----
    enum class End { Deadline, Unblock, Data };
    static void revoked(End end, const char* family) {
        L loop;
        auto waiter = loop.connect(), admin = loop.connect();
        const std::string key = loop.key(0, "k"), target = loop.key(1, "d");
        setup(loop, admin, {{"ACL", "SETUSER", "worker", "on", "nopass", "~*", "+@all"}});
        setup(loop, waiter, {{"AUTH", "worker", "x"}});
        const std::string timeout = end == End::Deadline ? "0.05" : "0";
        const bool move = !std::strcmp(family, "BLMOVE");
        park(loop, waiter, move ? Words{"BLMOVE", key, target, "LEFT", "RIGHT", timeout} : Words{"BLPOP", key, timeout});
        setup(loop, admin, {{"ACL", "SETUSER", "worker", "resetkeys"}});
        std::string want = "*-1\r\n";
        if (end == End::Unblock) {
            want = kUnblocked;
            expect(loop, admin, unblock(waiter, "ERROR"), ":1\r\n", "B04 the unblock");
        } else if (end == End::Data) {
            want = "-NOPERM No permissions to access a key\r\n";
            expect(loop, admin, wire({"RPUSH", key, "v"}), ":1\r\n", "B04 the push");
        } else {
            ::usleep(60'000);
        }
        expect(loop, waiter, "", want, "B04 the end of the wait");
        const std::string log = loop.ask(admin, wire({"ACL", "LOG"}), 4);
        check((log == "*0\r\n") == (end != End::Data), "B04 the ACL log has only what was denied: " + quoted(log).substr(0, 60));
        if (end == End::Data)
            expect(loop, admin, wire({"LLEN", key}), ":1\r\n", "B04 a denied command takes nothing");
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using N = tomo::NetcmdRegression;
    using K = N::Kind;
    using D = N::Data;
    using E = N::End;
    std::vector<tomo::HandCase> cases{
        {"claim_then_close", N::claim_then_close},
        {"close_then_claim", N::close_then_claim},
        {"close_while_registering", N::close_while_registering},
        {"called_in_vain", N::called_in_vain},
        {"claim_hands_over", N::claim_hands_over},
        {"held_by_a_lane, selected", [] { N::held_by_a_lane(tomo::BlockingPhase::NeedSelected, false); }},
        {"held_by_a_lane, selected, taken", [] { N::held_by_a_lane(tomo::BlockingPhase::NeedSelected, true); }},
        {"held_by_a_lane, next round", [] { N::held_by_a_lane(tomo::BlockingPhase::NeedRegister, false); }},
        {"held_by_a_lane, next round, taken", [] { N::held_by_a_lane(tomo::BlockingPhase::NeedRegister, true); }},
        {"returned move, parked before", [] { N::returned(true); }},
        {"returned move, never parked", [] { N::returned(false); }},
        {"move_first same owner", [] { N::move_first(N::Dest::SameOwner); }},
        {"move_first other owner", [] { N::move_first(N::Dest::OtherOwner); }},
        {"move_first refused", [] { N::move_first(N::Dest::WrongType); }},
        {"move_returns", N::move_returns},
        {"move_ends unblocked", [] { N::move_ends(true); }},
        {"move_ends closed", [] { N::move_ends(false); }},
        {"woken move", [] { N::woken(K::List); }},
        {"woken read", [] { N::woken(K::Stream); }},
        {"swapped_move", N::swapped_move},
        {"swapped_twice", N::swapped_twice},
        {"no memory to move", [] { N::swapped_no_memory(N::kSwapMove); }},
        {"no memory to place", [] { N::swapped_no_memory(N::kSwapPlace); }},
        {"reloaded", N::reloaded},
        {"unblock_twice timeout first", [] { N::unblock_twice(false); }},
        {"unblock_twice error first", [] { N::unblock_twice(true); }},
        {"unblock_served", N::unblock_served},
        {"unblock_running", N::unblock_running},
        {"unblock_refused", N::unblock_refused},
    };
    static const std::pair<const char*, K> kinds[] = {
        {"list", K::List}, {"zset", K::Zset}, {"stream", K::Stream}, {"group", K::Group}};
    static std::vector<std::string> names;
    names.reserve(64);
    const auto add = [&](std::string name, std::function<void()> body) {
        cases.emplace_back(names.emplace_back(std::move(name)).c_str(), std::move(body));
    };
    for (const auto& [name, kind] : kinds)
        for (const bool abandoned : {false, true})
            add(std::string("drained ") + name + (abandoned ? ", abandoned" : ""),
                [kind, abandoned] { N::drained(kind, false, abandoned); });
    add("drained lost group", [] { N::drained(K::Group, true, false); });
    for (const auto& [name, kind] : kinds) {
        if (kind == K::Stream) continue;  // a plain read takes nothing from anyone
        add(std::string("swapped ") + name, [kind] { N::swapped(kind, D::Before); });
        add(std::string("swapped ") + name + ", then given", [kind] { N::swapped(kind, D::After); });
        add(std::string("swapped ") + name + ", in one EXEC", [kind] { N::swapped(kind, D::InExec); });
    }
    for (const char* family : {"BLPOP", "BLMOVE"}) {
        add(std::string("revoked, deadline ") + family, [family] { N::revoked(E::Deadline, family); });
        add(std::string("revoked, unblock ") + family, [family] { N::revoked(E::Unblock, family); });
        add(std::string("revoked, data ") + family, [family] { N::revoked(E::Data, family); });
    }
    return tomo::run_hand_cases("v13_waiters_unit", cases, argc > 1 ? argv[1] : nullptr, N::failures);
}
