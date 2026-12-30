// One task per worker for a command over several keys (docs/design/multi-key-commands.md#one-task-per-worker), on one real IO loop and
// eight owners driven by hand (v13_loop.h). Every owner has two shards here, so a command that names keys on
// both has two parts there: one task is posted, each part waits and moves by itself, and the last one ends it.
#include "tests/v13_loop.h"
#include "src/cmd/multidb.cc"

namespace tomo {
struct FusedDrainTest {  // the owner side
    static std::vector<int32_t> parked(ExLoop& loop) {
        std::vector<int32_t> shards;
        for (const Task& task : loop.atomic_deferred_) shards.push_back(task.shard);
        return shards;
    }
    static std::array<unsigned, 4> charges(unsigned units) {
        ExLoop::Parts others;
        others.n = 5;
        others.at = 2;  // three are left, beside the one that carries the unit
        for (uint16_t i = 0; i < 5; ++i) others.shards[i] = 100 + i;
        std::array<unsigned, 4> seen{};
        for (unsigned i = 0; i < units; ++i) {
            const int32_t shard = others.charged(7, i);
            ++seen[shard == 7 ? 3 : shard - 102];
        }
        return seen;
    }
};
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
    // A key of the owner's first or second shard.
    static std::string key(L& loop, unsigned owner, unsigned nth, const char* tag = "k") {
        const auto& shards = loop.f.server.thread(owner).shards();
        require(nth < shards.size(), "two shards per owner");
        for (unsigned i = 0;; ++i) {
            std::string name = tag + std::to_string(i);
            if (loop.shard_of(name, 0) == shards[nth]->id()) return name;
        }
    }
    static unsigned posted(L& loop, unsigned owner) {
        return loop.f.server.thread(owner).notified_task_depth_capped(16);
    }
    static Op& last_op(const Conn& conn) {
        return conn.client->rob().at(conn.client->rob().dispatch_id() - 1);
    }
    static Words six(L& loop, const char* tag = "k") {
        Words names;
        for (unsigned owner : {0, 1, 2})
            for (unsigned nth : {0, 1}) names.push_back(key(loop, owner, nth, tag));
        return names;
    }

    // Two lanes, two routes, a possible pop on each lane before either
    // initial check, before either final check or after both. A final
    // bundle may have coalesced on a different worker or grown a part.
    static void preflight() {
        constexpr unsigned tid[] = {0, kMaxThreads - 1};
        unsigned skips = 0, refused = 0, fresh = 0;
        for (unsigned routes = 0; routes < 16; ++routes)
        for (unsigned available = 0; available < 9; ++available)
        for (unsigned pops = 0; pops < 25; ++pops) {
            ScatterRoom room;
            unsigned free[] = {available % 3, available / 3};
            unsigned pop[] = {pops % 5, pops / 5};
            auto advance = [&](unsigned step) {
                for (unsigned i : {0u, 1u})
                    free[i] += pop[i] == step && free[i] < 2;
            };
            bool seen[2]{}, full = false;
            unsigned demand[2]{};
            for (unsigned i : {0u, 1u}) {
                advance(i);
                const auto lane = (routes >> i) & 1;
                const bool first = room.first(tid[lane]);
                require(first == !seen[lane], "one initial check per lane");
                if (first && !room.full && !free[lane]) room.full = true;
                seen[lane] = true;
                full |= !free[lane];
                ++demand[(routes >> (i + 2)) & 1];
            }
            require(room.full == full, "first shortage still refuses");
            for (unsigned i : {0u, 1u})
                require(room.named(tid[i]) == seen[i], "every participant survives a refusal");
            if (full) {
                ++refused;
                continue;
            }
            for (unsigned i : {0u, 1u}) {
                advance(i + 2);
                if (!demand[i]) continue;
                const bool covered = room.covers(tid[i], demand[i]);
                const bool enough = free[i] >= demand[i];
                require((covered || enough) == enough, "never publish without room");
                require(covered == (seen[i] && demand[i] == 1), "reuse exactly the checked demand");
                covered ? ++skips : ++fresh;
            }
        }
        check(skips && fresh && refused, "both checks and the refusal ran");
    }

    // Every order of three owners, once with one shard each and once with
    // both shards. Reuse the producer so any uncleared demand survives.
    static void single_posts() {
        L loop;
        auto conn = loop.connect();
        std::array<unsigned, 3> owners{0, 1, 2};
        do {
            for (unsigned width : {1, 2}) {
                Words command{"MSET"};
                for (auto owner : owners)
                    for (unsigned i = 0; i < width; ++i) {
                        command.push_back(key(loop, owner, i));
                        command.push_back("v");
                    }
                const auto id = conn.client->rob().dispatch_id();
                loop.send(conn, wire(command));
                loop.pass();
                for (auto owner : owners) {
                    auto& dst = loop.f.server.thread(owner);
                    const auto* task = dst.task_line().front(loop.f.io_id);
                    check(posted(loop, owner) == 1 && task && task->client == conn.client &&
                              task->op_id == id && task->scatter == last_op(conn).scatter_state() &&
                              loop.f.server.worker_of_shard(task->shard) == owner,
                          "one correctly routed task on each notified lane");
                }
                check(loop.ask(conn, "", 5) == "+OK\r\n", "each single-post group completes once");
            }
        } while (std::next_permutation(owners.begin(), owners.end()));
    }

    // One task for each of three workers, two shards in each, and the right answer.
    static void one_task() {
        L loop;
        auto conn = loop.connect();
        const Words texts = six(loop, "t"), sets = six(loop, "s"), scores = six(loop, "z"), logs = six(loop, "h");
        for (const auto& name : sets) loop.ask(conn, wire(Words{"SADD", name, "both", name}));
        for (const auto& name : scores) loop.ask(conn, wire(Words{"ZADD", name, "1", "both"}));
        for (const auto& name : logs) loop.ask(conn, wire(Words{"PFADD", name, "one", "two"}));
        const auto with = [](Words words, const Words& more) {
            words.insert(words.end(), more.begin(), more.end());
            return words;
        };
        Words mset{"MSET"};
        std::string values = "*6\r\n";
        for (const auto& name : texts) {
            mset.push_back(name);
            mset.push_back("value of " + name);
            values += bulk("value of " + name);
        }
        const std::vector<std::pair<Words, std::string>> commands{
            {mset, "+OK\r\n"},
            {with({"MGET"}, texts), values},
            {with({"EXISTS"}, texts), ":6\r\n"},
            {with({"TOUCH"}, texts), ":6\r\n"},
            {with({"SINTER"}, sets), "*1\r\n" + bulk("both")},
            {with({"SINTERCARD", "6"}, sets), ":1\r\n"},
            {with({"SDIFF"}, sets), "*1\r\n" + bulk(sets[0])},
            {with({"ZINTERCARD", "6"}, scores), ":1\r\n"},
            {with({"ZUNION", "6"}, scores), "*1\r\n" + bulk("both")},
            {with({"PFCOUNT"}, logs), ":2\r\n"},
        };
        for (const auto& [words, want] : commands) {
            loop.send(conn, wire(words));
            loop.pass();
            for (unsigned owner = 0; owner < 7; ++owner)
                check(posted(loop, owner) == (owner < 3 ? 1u : 0u),
                      words[0] + ": tasks for owner " + std::to_string(owner) + ": " +
                          std::to_string(posted(loop, owner)));
            const std::string got = loop.ask(conn, "", want.size());
            check(got == want, words[0] + ": " + got);
        }
    }

    // No owner has run yet. The first multi-key read has to distinguish a held read,
    // a write of unrelated keys and a write of one of its own keys on a fresh connection.
    static void first_read() {
        L loop;
        const auto slow = key(loop, 0, 0), a = key(loop, 1, 0), b = key(loop, 2, 0),
                   c = key(loop, 3, 0), d = key(loop, 4, 0), e = key(loop, 5, 0);
        const auto read = wire(Words{"LPOS", slow, "absent"});
        const auto last = wire(Words{"MSET", e, "1", d, "2"});
        for (const Words& write : {Words{}, Words{"SET", a, "v"}, Words{"MSET", b, "x", a, "v"}}) {
            for (bool overlap : {false, true}) {
                if (overlap && write.empty()) continue;
                auto conn = loop.connect();
                auto& rob = conn.client->rob();
                require(!rob.open_writes(), "first lookup");
                loop.send(conn, read + (write.empty() ? "" : wire(write)) +
                                    wire(Words{"MGET", overlap ? a : c, key(loop, 4, 1)}) + last);
                loop.pass();
                const auto prefix = write.empty() ? 1u : 2u;
                check(posted(loop, 0) == 1 && rob.in_flight() == prefix + (overlap ? 0 : 2) &&
                          posted(loop, 5) == (overlap ? 0u : 1u),
                      "only a conflicting write holds the first MGET and what follows it");
                const std::string nil = "$-1\r\n";
                const auto want = nil + (write.empty() ? "" : "+OK\r\n") + "*2\r\n" +
                                  (overlap ? bulk("v") : nil) + nil + "+OK\r\n";
                check(loop.ask(conn, "", want.size()) == want, "ordered replies after the first lookup");
            }
        }
    }

    // A held read keeps both writes from retiring. Try every order of their execution and
    // the owner lookup, both before and after arming. Use two decided tickets from this server.
    static void local_writes() {
        L loop;
        auto conn = loop.connect();
        auto& server = loop.f.server;
        const auto commit = [&](const char* value) {
            require(loop.ask(conn, wire(Words{"MSET", key(loop, 0, 0), value, key(loop, 1, 0), value})) ==
                        "+OK\r\n", "a decided group");
            return server.atomic_commit_drawn();
        };
        const auto one = commit("a"), two = commit("b");
        require(one && two > one, "two tickets");
        enum Step { Point, Group, Lookup };
        for (bool armed : {false, true}) {
            Step order[] = {Point, Group, Lookup};
            do {
                ScatterState state;
                Client client(-1);
                auto& rob = client.rob();
                require(rob.acquire_read_local(0), "a held read");
                rob.publish();
                if (armed) rob.start_write_record();
                Op* point = rob.acquire_read_local(0);
                require(point, "a point slot");
                if (rob.mark_current_write()) rob.refine_current_write_hash(1);
                rob.publish();
                Op* group = rob.acquire_read_local(0);
                require(group, "a group slot");
                group->attach_scatter_state(&state);
                bool miss;
                if (rob.mark_current_write()) {
                    require(rob.refine_current_write_keyset(2, [](uint32_t i) { return i + 2; }, miss),
                            "a recorded key set");
                    check(!rob.read_local_matching_writes(3), "a staged key set never blocks itself");
                }
                rob.publish();
                bool point_done = false, group_done = false;
                for (Step step : order) {
                    if (step == Point) {
                        client.saw(one);
                        point->state.store(OpState::Done, std::memory_order_release);
                        point_done = true;
                    } else if (step == Group) {
                        state.epoch.store(two, std::memory_order_release);
                        group->state.store(OpState::AofWait, std::memory_order_release);
                        group_done = true;
                    } else {
                        for (auto keys : {std::array{1, 3}, {1, 1}, {4, 2}, {4, 5}}) {
                            auto hash = [&](uint32_t i) { return keys[i]; };
                            const bool hit_point = !armed || keys[0] == 1;
                            const bool hit_group = !armed || keys[1] == 2 || keys[1] == 3;
                            uint32_t first = 0;
                            while (first < keys.size() && !rob.read_local_write_conflicts(hash(first))) ++first;
                            check((first < keys.size()) == (hit_point || hit_group),
                                  "local reads demote on every match");
                            if (first == keys.size()) continue;
                            const bool wait = (hit_point && !point_done) || (hit_group && !group_done);
                            auto& pool = loop.io.scatter_pool_;
                            Op read, write;
                            read.set_read_cut(0);
                            const auto count = keys.size();
                            check(local_writes_pending<true>(server, pool, client, read, first, count, hash) == wait &&
                                      (wait || read.read_cut(0) == (hit_group ? two : one)),
                                  "only unfinished writers block and the read covers every match");
                            check(local_writes_pending<false>(server, pool, client, write, first, count, hash) == wait &&
                                      !write.has_read_cut(), "a blind write waits without taking a cut");
                        }
                    }
                }
                group->detach_scatter_state();
            } while (std::next_permutation(std::begin(order), std::end(order)));
        }
    }

    // Two disjoint groups can share a batch. The third would put a version on
    // owner 4 while it waits for the first group at owner 0. It must post neither.
    static void overlapping_writes() {
        L loop;
        auto conn = loop.connect();
        auto& rob = conn.client->rob();
        const auto a = key(loop, 0, 0), b = key(loop, 1, 0), c = key(loop, 2, 0),
                   d = key(loop, 3, 0), e = key(loop, 4, 0);
        require(rob.start_open_writes(0), "the parser records earlier keys");
        loop.send(conn, wire(Words{"MSET", a, "1", b, "2"}) + wire(Words{"MSET", c, "3", d, "4"}) +
                        wire(Words{"MSET", e, "5", a, "6"}) + wire(Words{"MGET", a, c, e}));
        loop.pass();
        require(posted(loop, 1) && posted(loop, 2) && posted(loop, 3), "disjoint groups posted together");
        check(rob.in_flight() == 2 && posted(loop, 0) == 1 && !posted(loop, 4),
              "no part of the overlapping group posted");
        loop.owner(0);
        loop.pass();
        check(!posted(loop, 4), "the first group is installed here but has no decision");
        const auto want = "+OK\r\n+OK\r\n+OK\r\n*3\r\n" + bulk("6") + bulk("3") + bulk("5");
        check(loop.ask(conn, "", want.size()) == want, "the next read covers both batches");
    }

    // IO now holds back a read of our unfinished MSET. To test the separate
    // owner wait, use the existing fanout hook after IO has posted the read.
    // The loop is driven by hand, so only the test can end the wait.
    static ScatterState& hold_read(Op& op, int32_t lead) {
        auto* state = op.scatter_state();
        require(state && state->kind == Kind::Mget, "a posted MGET");
        state->debug_fanout_lead = lead;
        require(!state->check_dispatch, "ordinary MGET has no dispatch hold");
        state->arm_delay(state->debug_fanout_deadline, UINT64_MAX);
        require(state->check_dispatch, "a delayed wave arms the owner check");
        return *state;
    }

    // Two of three keys on owner 0. Once IO can send the read, the first
    // part waits on that owner and the other one goes on.
    static void one_part_waits() {
        L loop;
        auto conn = loop.connect();
        const std::string mine = key(loop, 0, 0), other = key(loop, 0, 1), far = key(loop, 1, 0), last = key(loop, 2, 0);
        require(loop.ask(conn, wire(Words{"MSET", other, "o", last, "l"}) ) == "+OK\r\n", "values");
        loop.turns(4);
        loop.send(conn, wire(Words{"MSET", mine, "new", far, "new"}));
        loop.pass();
        loop.owner(0);  // its half of the MSET is in, and nobody knows yet whether it counts
        loop.send(conn, wire(Words{"MGET", mine, other, last}));
        loop.pass();
        require(!posted(loop, 0) && !posted(loop, 2) && conn.client->rob().in_flight() == 1,
                "the read waits for the decision at IO");
        // Stop between publication and the first owner turn. IO may need
        // a separate pass after retiring the prefix to revisit the head.
        for (unsigned turn = 0; !posted(loop, 0) && turn < kRobWindow; ++turn) {
            loop.owners();
            loop.pass();
        }
        require(posted(loop, 0) == 1, "one task for two parts");
        auto& read = hold_read(last_op(conn), loop.shard_of(other, 0));
        loop.owner(0);
        const auto waits = FusedDrainTest::parked(loop.f.loops[0]);
        check(waits == std::vector<int32_t>{loop.shard_of(mine, 0)}, "one part waits: the one with the key of the MSET");
        check(!posted(loop, 0) && last_op(conn).state.load() != OpState::Done, "the other one has gone on");
        read.debug_fanout_deadline = 0;
        const std::string got = loop.ask(conn, "", 5 + 4 + 9 + 7 + 7);
        check(got == "+OK\r\n*3\r\n" + bulk("new") + bulk("o") + bulk("l"), "both answers: " + got);
        check(FusedDrainTest::parked(loop.f.loops[0]).empty(), "nothing waits any more");
    }

    // The IO wait covers all parts and the rest of this pipeline.
    // Commands behind that read must still see the right versions.
    static void all_parts_wait() {
        L loop;
        auto conn = loop.connect();
        const std::string a = key(loop, 0, 0), b = key(loop, 0, 1), far = key(loop, 1, 0), last = key(loop, 2, 0);
        auto& rob = conn.client->rob();
        require(rob.start_open_writes(0), "record both disjoint groups");
        for (const char* round : {"1", "2", "3"}) {
            loop.send(conn, wire(Words{"MSET", a, round, far, round}) + wire(Words{"MSET", b, round, last, round}));
            loop.pass();
            require(rob.in_flight() == 2 && posted(loop, 0) == 2, "both groups in flight");
            loop.owner(0);
            loop.send(conn, wire(Words{"MGET", a, b, far, last}) + wire(Words{"MSET", a, "x", b, "y", last, "z"}) +
                                wire(Words{"MGET", b, a, last}));
            loop.pass();
            check(rob.in_flight() == 2 && !posted(loop, 0) && posted(loop, 1) == 1 && posted(loop, 2) == 1,
                  "none of the next three commands has posted a part");
            const std::string want = "+OK\r\n+OK\r\n*4\r\n" + bulk(round) + bulk(round) + bulk(round) + bulk(round) +
                                     "+OK\r\n*3\r\n" + bulk("y") + bulk("x") + bulk("z");
            const std::string got = loop.ask(conn, "", want.size());
            check(got == want, std::string("round ") + round + ": " + got);
        }
    }

    // The first read parks both parts on owner 0. A second read and a
    // write to those keys meet the parked predecessor on both shards.
    static void parked_parts() {
        L loop;
        auto conn = loop.connect();
        const auto a = key(loop, 0, 0), b = key(loop, 0, 1), far = key(loop, 1, 0);
        const auto get = wire(Words{"MGET", a, b, far});
        auto& rob = conn.client->rob();
        const auto first = rob.dispatch_id();
        loop.send(conn, get + get + wire(Words{"MSET", a, "x", b, "y", far, "z"}));
        loop.pass();
        require(rob.in_flight() == 3 && posted(loop, 0) == 3, "one task for each pair of parts");
        auto& read = hold_read(rob.at(first), loop.shard_of(far, 0));
        loop.owner(0);
        check(FusedDrainTest::parked(loop.f.loops[0]).size() == 6, "every part of the three waits");
        read.debug_fanout_deadline = 0;
        const std::string nils = "*3\r\n$-1\r\n$-1\r\n$-1\r\n";
        const auto want = nils + nils + "+OK\r\n";
        check(loop.ask(conn, "", want.size()) == want, "both reads before the write");
        check(FusedDrainTest::parked(loop.f.loops[0]).empty(), "all six parts resumed");
        check(loop.ask(conn, get) == "*3\r\n" + bulk("x") + bulk("y") + bulk("z"), "all parts applied");
    }

    // A shard leaves between the cut and the execution. Its part follows it.
    static void shard_moves() {
        L loop;
        auto conn = loop.connect();
        const Words names = six(loop);
        Words mset{"MSET"}, mget{"MGET"};
        std::string want = "*6\r\n";
        for (const auto& name : names) {
            mset.insert(mset.end(), {name, "v" + name});
            mget.push_back(name);
            want += bulk("v" + name);
        }
        require(loop.ask(conn, wire(mset)) == "+OK\r\n", "values");
        loop.turns(4);
        auto& server = loop.f.server;
        for (unsigned nth : {1, 0}) {  // a later part, then the one that the task names
            const int32_t sid = server.thread(1).shards()[nth]->id();
            loop.send(conn, wire(mget));
            loop.pass();
            require(posted(loop, 1) == 1, "one task for owner 1");
            require(server.reserve_shard_capacity(4, 1) && server.transfer_shard_quiesced(sid, 1, 4), "the shard moves");
            const std::string got = loop.ask(conn, "", want.size());
            check(got == want, "after shard " + std::to_string(nth) + " has moved: " + got);
            require(server.reserve_shard_capacity(1, 1) && server.transfer_shard_quiesced(sid, 4, 1), "and comes back");
            require(loop.ask(conn, wire(mget), want.size()) == want, "again");
        }
        // Two parts are left where the unit was posted. Each is a service of its own there, more than the
        // gather has taken tasks.
        const int32_t third = server.thread(5).shards()[0]->id();
        require(server.reserve_shard_capacity(1, 1) && server.transfer_shard_quiesced(third, 5, 1), "a third shard");
        const std::string more = key(loop, 1, 2);
        require(loop.shard_of(more, 0) == third && loop.ask(conn, wire(Words{"SET", more, "m"})) == "+OK\r\n", "its value");
        mget.push_back(more);
        want = "*7" + want.substr(2) + bulk("m");
        const int32_t gone = server.thread(1).shards()[0]->id();
        loop.send(conn, wire(mget));
        loop.pass();
        require(posted(loop, 1) == 1, "one task for three parts");
        require(server.reserve_shard_capacity(4, 1) && server.transfer_shard_quiesced(gone, 1, 4), "one of three moves");
        const std::string got = loop.ask(conn, "", want.size());
        check(got == want, "two parts stay and one goes: " + got);
    }

    // Whoever gives a shard away asks what a task names: before it is opened, all of the worker's shards.
    static void names_all() {
        L loop;
        auto conn = loop.connect();
        const Words names = six(loop);
        Words mget{"MGET"};
        mget.insert(mget.end(), names.begin(), names.end());
        loop.send(conn, wire(mget));
        loop.pass();
        Op& op = last_op(conn);
        const auto shards = [&](unsigned i) { return loop.shard_of(names[i], 0); };
        const int32_t first = std::min(shards(0), shards(1)), second = std::max(shards(0), shards(1));
        const Task task{conn.client, conn.client->rob().dispatch_id() - 1, first, op.scatter_state()};
        check(xshard_task_names(task, first) && xshard_task_names(task, second), "both shards of the worker");
        check(!xshard_task_names(task, shards(2)) && !xshard_task_names(task, shards(5)), "none of another one");
        uint16_t parts[kMaxShards];
        bool moved = true;
        check(xshard_open_unit(loop.f.server, task, 0, parts, moved) == 2 && !moved && parts[0] == first &&
                  parts[1] == second, "opened: two parts");
        check(!xshard_open_unit(loop.f.server, task, 0, parts, moved), "a unit is opened once");
        check(xshard_task_names(task, first) && !xshard_task_names(task, second), "a part names its own shard only");
    }

    // A DEL without a rival: one visit to each worker, and the last one has the count (part 3a).
    static void claims_in_one_visit() {
        L loop;
        auto conn = loop.connect();
        const Words names = six(loop);
        const auto visit = [&](const Words& words, const std::string& want) {
            loop.send(conn, wire(words));
            loop.pass();
            for (unsigned owner : {0, 1, 2}) {
                check(posted(loop, owner) == 1, words[0] + ": one task for owner " + std::to_string(owner));
                loop.owner(owner);
                check(!posted(loop, owner) && FusedDrainTest::parked(loop.f.loops[owner]).empty(),
                      words[0] + ": nothing waits at owner " + std::to_string(owner));
            }
            check(last_op(conn).state.load() == OpState::Done, words[0] + ": decided by the last of them");
            const std::string got = loop.ask(conn, "", want.size());
            check(got == want, words[0] + ": " + got);
            loop.turns(4);
        };
        const auto with = [&](std::string verb, bool values) {
            Words words{verb};
            for (const auto& name : names) {
                words.push_back(name);
                if (values) words.push_back("v");
            }
            return words;
        };
        for (const char* verb : {"DEL", "UNLINK"}) {
            visit(with("MSETNX", true), ":1\r\n");
            visit(with("MSETNX", true), ":0\r\n");
            Words twice = with(verb, false);
            twice.push_back(names[3]);
            visit(twice, ":6\r\n");
            visit(twice, ":0\r\n");
        }
    }

    // An MSET has written on owner 0 and not yet on owner 1. A DEL that has its claim on owner 2 meets it.
    // It gives up, does not wait, and comes back once.
    static void crossing_mset() {
        L loop;
        auto writer = loop.connect(), deleter = loop.connect();
        const std::string a = key(loop, 0, 0), b = key(loop, 1, 0), c = key(loop, 2, 0);
        require(loop.ask(writer, wire(Words{"SET", c, "v"})) == "+OK\r\n", "a value");
        loop.turns(4);
        loop.send(writer, wire(Words{"MSET", a, "1", b, "1"}));
        loop.pass();
        loop.owner(0);
        loop.send(deleter, wire(Words{"DEL", b, a, c}));
        loop.pass();
        loop.owner(2);
        loop.owner(0);
        check(FusedDrainTest::parked(loop.f.loops[0]).empty(), "the DEL does not wait where it meets the MSET");
        const auto retries = [&] { return loop.f.server.txn_counter(TxnCounter::GroupRetries); };
        check(!retries(), "the first attempt still runs at owner 1");
        const std::string counted = loop.ask(deleter, "", 4), written = loop.read(writer);
        check(written == "+OK\r\n" && counted == ":3\r\n", "MSET, then DEL: " + written + counted);
        check(retries() == 1, "it came back once: " + std::to_string(retries()));
        check(loop.ask(deleter, wire(Words{"EXISTS", a, b, c})) == ":0\r\n", "nothing is left");
    }

    // The connection ends while one of its units waits and another one has not been looked at.
    static void connection_ends() {
        L loop;
        auto conn = loop.connect(), other = loop.connect();
        const std::string mine = key(loop, 0, 0), next = key(loop, 0, 1), far = key(loop, 1, 0), last = key(loop, 2, 1);
        auto& rob = conn.client->rob();
        require(rob.start_open_writes(0), "a disjoint read can pass the first write");
        loop.send(conn, wire(Words{"MSET", mine, "1", far, "1"}));
        loop.pass();
        loop.owner(0);
        const auto id = rob.dispatch_id();
        loop.send(conn, wire(Words{"MGET", key(loop, 0, 0, "other"), next, last}) +
                        wire(Words{"MSET", next, "2", last, "2"}));
        loop.pass();
        require(rob.in_flight() == 3 && posted(loop, 2) == 2, "both writes accepted before close");
        auto& read = hold_read(rob.at(id), loop.shard_of(last, 0));
        loop.owner(0);
        require(!FusedDrainTest::parked(loop.f.loops[0]).empty(), "a unit waits at close");
        ::close(conn.peer);
        read.debug_fanout_deadline = 0;
        loop.turns(50);
        check(loop.released(conn), "the server lets go of it");
        const std::string want = "*4\r\n" + bulk("1") + bulk("1") + bulk("2") + bulk("2");
        const std::string got = loop.ask(other, wire(Words{"MGET", mine, far, next, last}), want.size());
        check(got == want, "what it sent before has been done: " + got);
    }

    // Every shard of a unit hears whose task it is, not only that of the part which carries the unit. Else a
    // part is judged by the command that ran there before: after a DEL, which nothing refuses for memory, a
    // value above the limit gets in; and a command of a CLIENT NO-TOUCH connection counts as a use.
    static void each_shard_hears() {
        L loop;
        auto conn = loop.connect();
        require(loop.ask(conn, wire(Words{"CONFIG", "SET", "maxmemory", "100kb"})) == "+OK\r\n", "a limit");
        for (unsigned nth : {0, 1})  // the part that carries the unit, and the one that comes along
            for (const char* before : {"DEL", "GET"}) {
                const std::string big = key(loop, 0, nth), small = key(loop, 0, 1 - nth);
                require(loop.ask(conn, wire(Words{"SET", big, "x"})) == "+OK\r\n", "a value");
                loop.ask(conn, wire(Words{before, big}));
                const std::string got = loop.ask(conn, wire(Words{"MSET", small, "s", big, std::string(150 << 10, 'v')}));
                check(got.starts_with("-OOM"), std::string("150 KB under a limit of 100 KB, after a ") + before +
                                                   " on that shard: " + got);
                const std::string left = loop.ask(conn, wire(Words{"STRLEN", big}));
                check(left == (*before == 'D' ? ":0\r\n" : ":1\r\n"), "the value from before: " + left);
                loop.ask(conn, wire(Words{"DEL", big, small}));
                loop.turns(4);
            }
        const std::string a = key(loop, 0, 0), b = key(loop, 0, 1);
        require(loop.ask(conn, wire(Words{"MSET", a, "1", b, "2"})) == "+OK\r\n", "two values");
        auto quiet = loop.connect();
        require(loop.ask(quiet, wire(Words{"CLIENT", "NO-TOUCH", "ON"})) == "+OK\r\n", "a connection that leaves no trace");
        loop.ask(quiet, wire(Words{"MGET", a, b}), 5 + 7 + 7);
        for (const auto& name : {a, b}) {
            FlatStore& store = loop.f.server.shard(loop.shard_of(name, 0)).store();
            check(store.no_touch() && !store.never_refused(), "the shard of " + name + " knows the reader");
        }
    }

    // The time of a unit is charged to one of its shards, each as often as the others.
    static void charged_evenly() {
        for (const unsigned n : FusedDrainTest::charges(40000))
            check(n > 9500 && n < 10500, "one of four shards is charged " + std::to_string(n) + " of 40,000 times");
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using N = tomo::NetcmdRegression;
    const std::vector<tomo::HandCase> cases{
        {"first_read", N::first_read},
        {"local_writes", N::local_writes},
        {"overlapping_writes", N::overlapping_writes},
        {"one_task", N::one_task},           {"one_part_waits", N::one_part_waits},
        {"single_posts", N::single_posts},
        {"preflight", N::preflight},
        {"all_parts_wait", N::all_parts_wait}, {"parked_parts", N::parked_parts},
        {"shard_moves", N::shard_moves},
        {"names_all", N::names_all},         {"claims_in_one_visit", N::claims_in_one_visit},
        {"crossing_mset", N::crossing_mset}, {"connection_ends", N::connection_ends},
        {"charged_evenly", N::charged_evenly}, {"each_shard_hears", N::each_shard_hears},
    };
    return tomo::run_hand_cases("v13_units_unit", cases, argc > 1 ? argv[1] : nullptr, N::failures);
}
