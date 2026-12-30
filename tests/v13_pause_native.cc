// Long reads on plain rows that go on in slices (docs/design/long-reads.md): real handlers, real owner
// dispatch and reply slots, no listener. A paused read must answer what an unpaused read at its
// start would have answered, whatever is written to the object between its slices.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
#include "../src/cmd/collection_scan.h"
#include <deque>
#include <map>
#include <numeric>
#include <random>
#include <strings.h>

namespace tomo {
struct CoreConcurrencyTest {
    using F = FusedDrainTest;
    static unsigned failures;
    static void check(bool ok, const char* label) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", label);
        failures += !ok;
    }
    static std::string bytes(const Op& op) { return std::string(op.reply.data(), op.reply.size()); }
    static void drain(F& f, unsigned n) {
        f.loop.self_->flush_task_notify(0, f.loop.ring_, f.loop.self_->sig());
        auto actual = f.srv->cfg().reorder ? f.loop.r7_drain_tasks<>() : f.loop.drain_tasks<>();
        F::require(actual == n, "frozen prefix");
    }
    // A command of another connection, run to its end by the handler: a writer between two slices,
    // or the unpaused read that says what a paused one must answer.
    static std::string direct(F& f, const char* cmd, std::initializer_list<Slice> args) {
        Op op;
        f.init(op, cmd);
        for (auto a : args) F::require(op.push_arg(a), "args");
        op.spec->handler(f.srv->shard(f.shard()), op);
        return bytes(op);
    }
    static void write(F& f, const char* cmd, std::initializer_list<Slice> args) {
        const auto reply = direct(f, cmd, args);
        F::require(!reply.empty() && reply[0] != '-', "write reply");
    }
    // The same command through the owner: it pauses when its object is larger than one slice.
    static Task post(F& f, const char* cmd, std::initializer_list<Slice> args) {
        const auto task = f.post(cmd);
        auto& op = f.client.rob().at(task.op_id);
        for (auto a : args) F::require(op.push_arg(a), "args");
        return task;
    }
    // One slice between two writes, and the turn is over: so every paused command meets the writers half way,
    // not only the first.
    static void one_slice(F& f) {
        static unsigned round;
        auto& list = *f.loop.long_yield_pending_;
        list.holder = std::next(list.begin(), round++ % list.size());  // not the order of the worker
        list.taken = true;
        F::require(f.loop.long_yield_rotation(false, true) == 1, "one slice between writes");
        f.loop.long_yield_turn_over();
    }
    static unsigned paused(F& f) {
        return f.loop.long_yield_pending_ ? unsigned(f.loop.long_yield_pending_->size()) : 0;
    }
    static void small_slices() { slices::targets = {}; }
    // The members of a set reply in sorted order: the order of a table is not part of the answer.
    static std::string sorted_members(const std::string& reply) {
        std::vector<std::string> rows;
        size_t at = reply.find("\r\n") + 2;
        while (at < reply.size()) {
            const size_t eol = reply.find("\r\n", at);
            const size_t n = std::stoul(reply.substr(at + 1, eol - at - 1));
            rows.push_back(reply.substr(eol + 2, n));
            at = eol + 2 + n + 2;
        }
        std::sort(rows.begin(), rows.end());
        std::string out = reply.substr(0, reply.find("\r\n") + 2);
        for (auto& row : rows) out += row + "\n";
        return out;
    }
    // Every paused read to its end; replies leave in the order of the requests.
    static void finish(F& f, const std::vector<std::string>& expected, const char* label) {
        unsigned turns = 0;
        while (paused(f)) {
            F::require(f.loop.long_yield_rotation(false, true) == 1 && ++turns < 10000000, "slice progress");
        }
        size_t at = 0;
        bool same = true;
        const auto retired = f.client.rob().drain([&](Op& op) {
            same &= at < expected.size() && bytes(op) == expected[at];
            ++at;
        });
        check(retired == expected.size() && same, label);
        f.done = 0;
        std::printf("   %s: %zu replies, %u resumed slices\n", label, expected.size(), turns);
    }
    static void fill(F& f, unsigned n, unsigned width = 6) {
        for (unsigned i = 0; i < n;) {
            Op op;
            f.init(op, "RPUSH");
            std::vector<std::string> row;
            for (unsigned j = 0; j < 64 && i < n; ++j, ++i) {
                std::string text = "e" + std::to_string(i);
                text.resize(std::max<size_t>(text.size(), width), '.');
                row.push_back(std::move(text));
            }
            for (auto& text : row) F::require(op.push_arg(Slice(text)), "element");
            op.spec->handler(f.srv->shard(f.shard()), op);
        }
    }
    static ListVal* live_list(F& f) {
        Op probe;
        f.init(probe, "LLEN");
        KvObj* object = f.srv->shard(f.shard()).store().find(probe.hash, probe.key());
        if (!object || !object->is_type(Type::List) || object->encoding() != Enc::Extern) return nullptr;
        return CollectionRef(object).external_as<ListVal>();
    }

    // One side of a move between shards (xshard_commands.inc, list_change): another version of the list, which
    // shares its nodes, and then takes its place or is given up.
    static KvObj* candidate(F& f, bool push, bool left, Slice text) {
        auto& shard = f.srv->shard(f.shard());
        Op probe;
        f.init(probe, "LLEN");
        KvObj* next = nullptr;
        F::require(xshard_list_candidate(shard, shard.store().find(probe.hash, probe.key()), next) &&
                       xshard_finish_list_candidate(next, shard.type_limits().list, push, left, text),
                   "candidate of a move");
        return next;
    }
    static void decide(F& f, KvObj* next, bool taken) {
        Op probe;
        f.init(probe, "LLEN");
        if (!taken) return kvobj_free(next);
        F::require(f.srv->shard(f.shard()).store_insert<false>(probe.hash, next) == FlatStore::InsertResult::Inserted,
                   "the move is decided");
    }
    static void reclaim(F& f) {
        auto& store = f.srv->shard(f.shard()).store();
        for (unsigned i = 0; i < 100000 && store.reclaim_due(); ++i) store.reclaim_step();
    }

    // Reads in every state that a move leaves a list in: its nodes belong to two versions until the move is
    // decided and the other one has gone, and to one that nobody has written to since. All of them pause.
    static void moved(bool taken) {
        F f(false);
        fill(f, 20000);
        std::vector<std::string> expected;
        // Slices grow with what they learn: start small again, so that the early reads meet all that follows.
        const auto slices = [&](int n) {
            for (small_slices(); n && paused(f); --n) one_slice(f);
        };
        const auto read = [&](const char* when) {
            for (int way = 0; way < 2; ++way) {
                const auto args = {Slice("0"), Slice("-1")}, back = {Slice("needle"), Slice("RANK"), Slice("-1"), Slice("COUNT"), Slice("0")};
                expected.push_back(direct(f, way ? "LPOS" : "LRANGE", way ? back : args));
                small_slices();
                post(f, way ? "LPOS" : "LRANGE", way ? back : args);
                drain(f, 1);
                slices(1);
            }
            check(paused(f) == expected.size(), when);
        };
        const auto writers = [&](const char* tag) {
            for (const char* at : {"0", "-1", "7", "-9", "4000"}) write(f, "LSET", {Slice(at), Slice(tag)});
            write(f, "LPUSH", {Slice("needle"), Slice(tag)});
            write(f, "RPUSH", {Slice(tag), Slice("needle")});
            slices(3);
            write(f, "LPOP", {Slice("700")});
            write(f, "RPOP", {Slice("700")});
        };
        writers("one");
        read("reads before a move");
        auto* next = candidate(f, false, true, Slice("e695.."));
        read("reads while a move is not decided");
        auto other = live_list(f)->chain;
        decide(f, next, taken);
        slices(6);
        read("reads while the other version is still there");
        next = candidate(f, true, false, Slice("needle"));
        read("reads while the next move is not decided");
        decide(f, next, taken);
        other.reset();
        read("reads after two moves");
        writers("two");
        read("reads after writers");
        next = candidate(f, true, true, Slice("needle"));
        writers("three");  // go on with copies
        read("reads after writers beside a move");
        decide(f, next, false);
        reclaim(f);
        writers("four");
        finish(f, expected, taken ? "reads beside moves that are decided" : "reads beside moves that are given up");
        reclaim(f);
        auto* list = live_list(f);
        check(list && !list->pins && !f.srv->shard(f.shard()).store().reclaim_due(), "no version is left behind");
    }

    // A capture writes a large value in steps and keeps its place between them. The read phase of a move
    // between shards already gives a list other nodes, or a set another table, so it waits for that record.
    static void capture(bool list) {
        F f(false);
        if (list) fill(f, 12000);
        else
            for (unsigned i = 0; i < 6000; ++i) {
                const auto member = std::to_string(100000 + i);
                write(f, "SADD", {Slice(member)});
            }
        auto& shard = f.srv->shard(f.shard());
        auto& store = shard.store();
        Op* op = f.client.rob().acquire<false>();
        F::require(op, "a slot for the move");
        op->spec = command_lookup(Slice(list ? "LMOVE" : "SMOVE"));
        std::string other;
        for (unsigned i = 0; other.empty() || f.srv->router().shard_of(FlatStore::hash_key(Slice(other))) == f.shard(); ++i)
            other = "other:" + std::to_string(i);
        F::require(op->push_arg(Slice(list ? "LMOVE" : "SMOVE")) && op->push_arg(Slice(f.key)) && op->push_arg(Slice(other)) &&
                       op->push_arg(Slice(list ? "LEFT" : "100007")) && (!list || op->push_arg(Slice("RIGHT"))), "a move");
        op->shard = f.shard();
        op->hash = FlatStore::hash_key(op->key());
        f.client.rob().publish();
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        F::require(xshard_prepare(*f.srv, *op, pool, 0, f.client.id(), dispatch) == ScatterPrepare::Ready, "the move is prepared");
        const auto gate = [&] { return xshard_snapshot_prepare(*dispatch.state, *op, shard); };
        using Result = FlatStore::SnapshotWriteResult;
        const Slice key(f.key);
        F::require(store.snapshot_prepare(1, 1000) == Result::Ready && store.snapshot_mark(f.shard(), 1000), "a capture");
        check(gate() == Result::Ready, list ? "a move of a list goes on beside a capture that is elsewhere"
                                            : "a move of a set goes on beside a capture that is elsewhere");
        for (unsigned i = 0; i < 1000 && !store.snapshot_in_record(key); ++i) {
            store.snapshot_progress(3000, 2048);
            store.snapshot_take_chunk();
        }
        unsigned steps = 0;
        bool waits = store.snapshot_in_record(key);
        for (; store.snapshot_in_record(key) && steps < 100000; ++steps) {
            // It does a frame's worth of the record itself, and goes on once that is complete.
            const auto result = gate();
            waits &= (result == Result::Pending) == store.snapshot_in_record(key);
            store.snapshot_take_chunk();
        }
        check(waits && steps, list ? "it waits while the capture is in the middle of the list"
                                       : "it waits while the capture is in the middle of the set");
        check(gate() == Result::Ready, "and goes on behind the record");
        xshard_destroy(dispatch.state, pool, 0, &f.client);
    }

    // LRANGE over a list of many nodes, then every kind of write between its slices.
    static void lrange(bool reorder) {
        F f(reorder);
        small_slices();
        fill(f, 20000);
        const auto before = direct(f, "LRANGE", {Slice("0"), Slice("-1")});
        post(f, "LRANGE", {Slice("0"), Slice("-1")});
        drain(f, 1);
        f.begin_held();  // the ordered engine never begins a long read inside a sweep
        check(paused(f) == 1 && !f.done, "LRANGE of 20,000 elements takes its place among the paused");
        auto* list = live_list(f);
        check(list && list->pins && list->pins->has_readers(), "the list knows its paused reader");
        write(f, "LPUSH", {Slice("head-1"), Slice("head-2")});
        write(f, "RPUSH", {Slice("tail-1")});
        write(f, "LSET", {Slice("5"), Slice("x")});
        const std::string wide(600, 'w');
        write(f, "LSET", {Slice("9000"), Slice(wide)});
        write(f, "LINSERT", {Slice("BEFORE"), Slice("e700.."), Slice("inserted")});
        write(f, "LREM", {Slice("0"), Slice("e12345")});
        write(f, "LPOP", {Slice("300")});
        write(f, "RPOP", {Slice("300")});
        write(f, "LTRIM", {Slice("1000"), Slice("-1000")});
        for (unsigned i = 0; i < 200; ++i) write(f, "RPUSH", {Slice("more")});
        check(direct(f, "LRANGE", {Slice("0"), Slice("-1")}) != before, "the live list has changed");
        finish(f, {before}, "paused LRANGE answers the list of its start across push, set, insert, remove, pop, trim");
        list = live_list(f);
        check(list && !list->pins, "the registry of versions went with its last reader");
    }
    // The key goes away under the reader: deleted, replaced by another type, replaced by a new list.
    static void removal(const char* how) {
        F f(false);
        small_slices();
        fill(f, 6000);
        const auto before = direct(f, "LRANGE", {Slice("10"), Slice("-10")});
        post(f, "LRANGE", {Slice("10"), Slice("-10")});
        drain(f, 1);
        F::require(paused(f) == 1, "paused");
        if (!std::strcmp(how, "trim to nothing")) write(f, "LTRIM", {Slice("1"), Slice("0")});
        else if (!std::strcmp(how, "pop all")) write(f, "LPOP", {Slice("100000")});
        else write(f, "SET", {Slice("replaced")});
        if (!std::strcmp(how, "new list")) {
            write(f, "DEL", {});
            fill(f, 3000, 12);
        }
        // Destruction of the old value is deferred work of the store; let it run under the reader.
        auto& store = f.srv->shard(f.shard()).store();
        for (unsigned i = 0; i < 64 && store.reclaim_due(); ++i) store.reclaim_step();
        finish(f, {before}, how);
        reclaim(f);
        check(!store.reclaim_due(), "the old list is reclaimed once its reader is done");
    }
    // LPOS looks at every element and answers with a few numbers: the work is sliced, not the reply.
    static void lpos() {
        F f(false);
        small_slices();
        fill(f, 9000);
        for (const char* at : {"3000", "6000", "8990"}) write(f, "LSET", {Slice(at), Slice("needle")});
        struct Form { std::initializer_list<Slice> args; };
        const std::vector<std::vector<Slice>> forms = {
            {Slice("needle")},
            {Slice("needle"), Slice("RANK"), Slice("2")},
            {Slice("needle"), Slice("RANK"), Slice("-1")},
            {Slice("needle"), Slice("COUNT"), Slice("0")},
            {Slice("needle"), Slice("COUNT"), Slice("2"), Slice("RANK"), Slice("-1")},
            {Slice("needle"), Slice("COUNT"), Slice("0"), Slice("MAXLEN"), Slice("7000")},
            {Slice("absent")},
            {Slice("absent"), Slice("COUNT"), Slice("0")},
        };
        std::vector<std::string> expected;
        for (const auto& form : forms) {
            Op oracle;
            f.init(oracle, "LPOS");
            for (auto a : form) F::require(oracle.push_arg(a), "args");
            oracle.spec->handler(f.srv->shard(f.shard()), oracle);
            expected.push_back(bytes(oracle));
            const auto task = f.post("LPOS");
            auto& op = f.client.rob().at(task.op_id);
            for (auto a : form) F::require(op.push_arg(a), "args");
            drain(f, 1);
        }
        check(paused(f) == forms.size(), "every LPOS over 9,000 elements pauses");
        write(f, "LSET", {Slice("3000"), Slice("gone")});
        write(f, "LPUSH", {Slice("needle")});
        write(f, "LTRIM", {Slice("0"), Slice("4000")});
        finish(f, expected, "paused LPOS forms answer the list of their start");
    }
    // Readers that came at different times each keep their own list; a small list is read from a copy.
    static void generations() {
        F f(false);
        small_slices();
        fill(f, 5000);
        std::vector<std::string> expected;
        for (unsigned round = 0; round < 6; ++round) {
            small_slices();  // they grow with what they learn, and nobody may be done before the last one comes
            expected.push_back(direct(f, "LRANGE", {Slice("0"), Slice("-1")}));
            post(f, "LRANGE", {Slice("0"), Slice("-1")});
            drain(f, 1);
            const auto tag = "g" + std::to_string(round);
            write(f, "LPUSH", {Slice(tag)});
            write(f, "LSET", {Slice("300"), Slice(tag)});
            write(f, "RPOP", {Slice("700")});
            small_slices();
            one_slice(f);
        }
        check(paused(f) == 6, "six readers of six generations are paused together");
        finish(f, expected, "each paused LRANGE answers its own generation");
    }
    static void compact() {
        F f(false);
        small_slices();
        for (unsigned i = 0; i < 40; ++i) {
            const auto text = "c" + std::to_string(i);
            write(f, "RPUSH", {Slice(text)});
        }
        const auto before = direct(f, "LRANGE", {Slice("-30"), Slice("-2")});
        const auto found = direct(f, "LPOS", {Slice("c17"), Slice("RANK"), Slice("-1")});
        post(f, "LRANGE", {Slice("-30"), Slice("-2")});
        post(f, "LPOS", {Slice("c17"), Slice("RANK"), Slice("-1")});
        drain(f, 2);
        check(paused(f) == 2, "a small list larger than one slice pauses too");
        write(f, "LSET", {Slice("17"), Slice("changed")});
        write(f, "LPOP", {Slice("25")});
        finish(f, {before, found}, "a paused read of a small list answers from its copy");
    }
    // Random writes between the slices of overlapping readers, against a model of the list.
    static void random_walk(unsigned seed) {
        F f(false);
        small_slices();
        std::mt19937_64 random(seed);
        std::deque<std::string> model;
        auto text = [&] {
            std::string value = "v" + std::to_string(random() % 50);
            if (random() % 40 == 0) value.resize(2000 + random() % 9000, 'L');  // a node of its own
            return value;
        };
        for (unsigned i = 0; i < 4000; ++i) {
            model.push_back(text());
            write(f, "RPUSH", {Slice(model.back())});
        }
        auto render = [&](int64_t start, int64_t stop) {
            const int64_t n = model.size();
            if (start < 0) start += n;
            if (stop < 0) stop += n;
            start = std::max<int64_t>(start, 0);
            stop = std::min<int64_t>(stop, n - 1);
            std::string out;
            if (start > stop || start >= n) return std::string("*0\r\n");
            out = "*" + std::to_string(stop - start + 1) + "\r\n";
            for (int64_t i = start; i <= stop; ++i)
                out += "$" + std::to_string(model[i].size()) + "\r\n" + model[i] + "\r\n";
            return out;
        };
        std::vector<std::string> expected;
        std::vector<std::shared_ptr<ListVal::Chain>> others;  // versions that a move leaves behind for a while
        unsigned posted = 0, captured = 0, moves = 0;
        for (unsigned step = 0; step < 1500 && !model.empty(); ++step) {
            const unsigned choice = random() % 18;
            const auto n = model.size();
            if (choice == 0 && posted < kRobWindow - 2) {
                const int64_t start = int64_t(random() % (n + 20)) - 10;
                const int64_t stop = random() % 3 ? -1 - int64_t(random() % 20) : int64_t(random() % (n + 20));
                const auto a = std::to_string(start), b = std::to_string(stop);
                expected.push_back(render(start, stop));
                small_slices();  // a slice has grown with every range: start small again, so that this one pauses
                post(f, "LRANGE", {Slice(a), Slice(b)});
                const auto was = paused(f);
                drain(f, 1);
                captured += paused(f) > was;
                ++posted;
            } else if (choice < 3) {
                model.push_front(text());
                write(f, "LPUSH", {Slice(model.front())});
            } else if (choice < 5) {
                model.push_back(text());
                write(f, "RPUSH", {Slice(model.back())});
            } else if (choice < 7) {
                const auto index = random() % n;
                model[index] = text();
                const auto at = std::to_string(index);
                write(f, "LSET", {Slice(at), Slice(model[index])});
            } else if (choice == 7) {
                const auto count = 1 + random() % 40;
                for (unsigned i = 0; i < count && !model.empty(); ++i) model.pop_front();
                const auto c = std::to_string(count);
                direct(f, "LPOP", {Slice(c)});
            } else if (choice == 8) {
                const auto count = 1 + random() % 40;
                for (unsigned i = 0; i < count && !model.empty(); ++i) model.pop_back();
                const auto c = std::to_string(count);
                direct(f, "RPOP", {Slice(c)});
            } else if (choice == 9) {
                const auto pivot = model[random() % n];
                const auto value = text();
                const auto it = std::find(model.begin(), model.end(), pivot);
                model.insert(it + 1, value);
                write(f, "LINSERT", {Slice("AFTER"), Slice(pivot), Slice(value)});
            } else if (choice == 10) {
                const auto value = model[random() % n];
                const int64_t count = int64_t(random() % 5) - 2;
                if (count > 0) {
                    int64_t left = count;
                    for (auto it = model.begin(); it != model.end() && left;)
                        if (*it == value) it = model.erase(it), --left; else ++it;
                } else if (count < 0) {
                    int64_t left = -count;
                    for (size_t i = model.size(); i-- && left;)
                        if (model[i] == value) model.erase(model.begin() + i), --left;
                } else {
                    model.erase(std::remove(model.begin(), model.end(), value), model.end());
                }
                const auto c = std::to_string(count);
                direct(f, "LREM", {Slice(c), Slice(value)});
            } else if (choice == 11 && n > 600) {
                const auto front = random() % 200, back = random() % 200;
                model.erase(model.begin(), model.begin() + front);
                model.erase(model.end() - back, model.end());
                const auto a = std::to_string(front), b = std::to_string(-int64_t(back) - 1);
                write(f, "LTRIM", {Slice(a), Slice(b)});
            } else if (choice < 14 && n > 600 && live_list(f)->encoding() == CollectionEncoding::Deque) {
                const bool push = random() % 2, left = random() % 2, taken = random() % 4;
                const auto moving = push ? text() : left ? model.front() : model.back();
                auto* next = candidate(f, push, left, Slice(moving));
                if (random() % 2) others.push_back(live_list(f)->chain);
                if (random() % 2 && paused(f)) one_slice(f);
                decide(f, next, taken);
                if (taken && push) left ? model.push_front(moving) : model.push_back(moving);
                else if (taken) left ? model.pop_front() : model.pop_back();
                if (others.size() > 2 || random() % 3 == 0) others.clear();
                if (random() % 4 == 0) reclaim(f);
                ++moves;
            } else if (paused(f)) {
                one_slice(f);
            }
        }
        F::require(direct(f, "LRANGE", {Slice("0"), Slice("-1")}) == render(0, -1), "the model follows the list");
        char label[96];
        std::snprintf(label, sizeof label, "random writes, seed %u: %u moves, %u ranges, %u paused", seed, moves, posted, captured);
        finish(f, expected, label);
        check(captured * 2 > posted, "most ranges of the random walk paused");
    }
    // SMEMBERS of an expanded and of a small set, with members added, removed and the key replaced.
    static void smembers(unsigned count) {
        F f(false);
        small_slices();
        for (unsigned i = 0; i < count; ++i) {
            const auto member = "member-" + std::to_string(i);
            write(f, "SADD", {Slice(member)});
        }
        const auto before = sorted_members(direct(f, "SMEMBERS", {}));
        post(f, "SMEMBERS", {});
        drain(f, 1);
        check(paused(f) == 1, count > 512 ? "SMEMBERS of an expanded set pauses" : "SMEMBERS of a small set pauses");
        for (unsigned i = 0; i < count; i += 3) {
            const auto member = "member-" + std::to_string(i);
            write(f, "SREM", {Slice(member)});
        }
        for (unsigned i = 0; i < 300; ++i) {
            const auto member = "late-" + std::to_string(i);
            write(f, "SADD", {Slice(member)});
        }
        direct(f, "SPOP", {Slice("40")});
        one_slice(f);
        write(f, "SET", {Slice("replaced")});
        unsigned turns = 0;
        while (paused(f)) F::require(f.loop.long_yield_rotation(false, true) == 1 && ++turns < 1000000, "slice");
        std::string after;
        F::require(f.client.rob().drain([&](Op& op) { after = sorted_members(bytes(op)); }) == 1, "one reply");
        check(after == before, "paused SMEMBERS answers the members of its start across SREM, SADD, SPOP and replacement");
    }
    // Every form of the range family over an expanded and over a small sorted set.
    // Rows that a reader leaves out (pin_hash, `hidden`), one after the other and by their number.
    static void hidden(unsigned n) {
        F f(false);
        for (unsigned i = 0; i < n; ++i) {
            const auto field = "f" + std::to_string(i), value = "v" + std::to_string(i * 7);
            write(f, "HSET", {Slice(field), Slice(value)});
        }
        Op probe;
        f.init(probe, "HLEN");
        KvObj* const hash = f.srv->shard(f.shard()).store().find(probe.hash, probe.key());
        std::mt19937 random(n);
        bool same = true;
        for (unsigned share : {0u, 1u, 40u, 97u, 100u}) {  // of a hundred
            std::vector<uint32_t> left_out;
            std::vector<std::string> want, got, numbered;
            const auto into = [](std::vector<std::string>& to) {
                return [&to](const PinnedRow& row) {
                    to.push_back(std::string(row.name.p, row.name.n) + "=" + std::string(row.value.p, row.value.n));
                };
            };
            for (unsigned i = 0; i < n; ++i) {
                if (random() % 100 < share) left_out.push_back(i);
                else want.push_back("f" + std::to_string(i) + "=v" + std::to_string(i * 7));
            }
            const auto rows = pin_hash(hash, left_out), other = pin_hash(hash, left_out);
            for (uint64_t at = 0; at < rows->count;) {
                const auto some = std::min<uint64_t>(1 + random() % 50, rows->count - at);
                rows->next(uint32_t(some), into(got));
                at += some;
            }
            // Picked by number, a gather at most at once.
            for (uint64_t at = 0; at < other->count;) {
                const auto some = std::min<uint64_t>(1 + random() % rounds::width, other->count - at);
                std::vector<uint64_t> index(some);
                std::iota(index.begin(), index.end(), at);
                Op reply;
                other->reply_picked(reply, index.data(), uint32_t(some), RowShape::Flat);
                std::string text = bytes(reply);
                for (uint64_t i = 0; i < 2 * some; ++i) {  // $n, field, $m, value
                    const size_t from = text.find("\r\n") + 2, to = text.find("\r\n", from);
                    if (i % 2) numbered.back() += "=" + text.substr(from, to - from);
                    else numbered.push_back(text.substr(from, to - from));
                    text.erase(0, to + 2);
                }
                at += some;
            }
            same &= rows->count == want.size() && got == want && numbered == want;
        }
        check(same, n > 1000 ? "a large hash without its hidden rows" : "a packed hash without its hidden rows");
    }

    static void zrange(unsigned count) {
        F f(false);
        small_slices();
        for (unsigned i = 0; i < count; ++i) {
            char member[24];
            std::snprintf(member, sizeof member, "m%06u", i);
            const auto score = std::to_string(i / 3);
            write(f, "ZADD", {Slice(score), Slice(member)});
        }
        struct Form { const char* verb; std::vector<const char*> args; };
        const std::vector<Form> forms = {
            {"ZRANGE", {"0", "-1"}}, {"ZRANGE", {"0", "-1", "WITHSCORES"}}, {"ZRANGE", {"10", "-20", "REV"}},
            {"ZREVRANGE", {"0", "-1", "WITHSCORES"}}, {"ZRANGE", {"5", "+inf", "BYSCORE"}},
            {"ZRANGE", {"+inf", "(7", "BYSCORE", "REV", "WITHSCORES", "LIMIT", "3", "-1"}},
            {"ZRANGEBYSCORE", {"-inf", "+inf", "WITHSCORES", "LIMIT", "11", "100000"}}, {"ZREVRANGEBYSCORE", {"+inf", "-inf"}},
            {"ZRANGEBYLEX", {"-", "+"}}, {"ZREVRANGEBYLEX", {"+", "-", "LIMIT", "7", "-1"}}, {"ZRANGE", {"[m000005", "+", "BYLEX"}},
        };
        std::vector<std::string> expected;
        for (const auto& form : forms) {
            Op oracle;
            f.init(oracle, form.verb);
            for (auto a : form.args) F::require(oracle.push_arg(Slice(a)), "args");
            oracle.spec->handler(f.srv->shard(f.shard()), oracle);
            expected.push_back(bytes(oracle));
            const auto task = f.post(form.verb);
            auto& op = f.client.rob().at(task.op_id);
            for (auto a : form.args) F::require(op.push_arg(Slice(a)), "args");
            small_slices();
            drain(f, 1);
        }
        check(paused(f) == forms.size(), count > 200 ? "every range form over an expanded sorted set pauses"
                                                     : "every range form over a small sorted set pauses");
        for (unsigned i = 0; i < count; i += 2) {
            char member[24];
            std::snprintf(member, sizeof member, "m%06u", i);
            if (i % 4) write(f, "ZREM", {Slice(member)});
            else write(f, "ZADD", {Slice("-5"), Slice(member)});
            if (i % 64 == 0 && paused(f)) one_slice(f);
        }
        write(f, "ZADD", {Slice("1e9"), Slice("late"), Slice("-1e9"), Slice("early")});
        direct(f, "ZREMRANGEBYRANK", {Slice("0"), Slice("5")});
        write(f, "SET", {Slice("replaced")});
        finish(f, expected, count > 200 ? "paused ranges of an expanded sorted set answer the set of their start"
                                        : "paused ranges of a small sorted set answer the set of their start");
    }
    // ---------------------------------------------------------------- every read command there is
    //
    // THE RULE: no command holds its worker longer than its share. So every read-only command of the
    // registry is in this table, and the table says how it keeps the rule. A command that is not here
    // fails the test, and so does one whose entry is not true:
    //   Pauses  its work grows with a container and goes on in slices: the reply is byte for byte that of
    //           one step, whatever is written meanwhile
    //   Short   its work does not grow with what it reads: checked by the clock on a container 64 times
    //           as large
    //   Paged   it stops by itself and hands out a cursor
    //   Whole   it runs in one step although it can be long; `why` says what stands against more
    enum class How { Pauses, Short, Paged, Whole };
    struct Read {
        How how;
        std::vector<const char*> words;  // the command as a client sends it
        const char* why = "";
    };
    static const std::vector<Read>& reads() {
        using enum How;
        static const std::vector<Read> table = {
            {Pauses, {"LRANGE", "L", "0", "-1"}}, {Pauses, {"LPOS", "L", "none", "COUNT", "0"}},
            {Pauses, {"SMEMBERS", "S1"}},
            {Pauses, {"SRANDMEMBER", "S1", "-3000"}}, {Pauses, {"SRANDMEMBER", "S1", "900"}}, {Pauses, {"SRANDMEMBER", "S1", "999999"}},
            {Pauses, {"HGETALL", "H"}}, {Pauses, {"HKEYS", "H"}}, {Pauses, {"HVALS", "H"}},
            {Pauses, {"HRANDFIELD", "H", "-3000", "WITHVALUES"}}, {Pauses, {"HRANDFIELD", "H", "900"}}, {Pauses, {"HRANDFIELD", "H", "999999", "WITHVALUES"}},
            {Pauses, {"ZRANDMEMBER", "Z1", "-3000"}}, {Pauses, {"ZRANDMEMBER", "Z1", "900", "WITHSCORES"}}, {Pauses, {"ZRANDMEMBER", "Z1", "999999"}},
            // Few picks: each is searched for, no place is noted.
            {Pauses, {"ZRANDMEMBER", "Z1", "40"}}, {Pauses, {"ZRANDMEMBER", "Z1", "-40", "WITHSCORES"}},
            {Pauses, {"ZRANGE", "Z1", "0", "-1", "WITHSCORES"}}, {Pauses, {"ZREVRANGE", "Z1", "3", "-2"}},
            {Pauses, {"ZRANGEBYSCORE", "Z1", "(3", "+inf"}}, {Pauses, {"ZREVRANGEBYSCORE", "Z1", "+inf", "7", "LIMIT", "5", "-1"}},
            {Pauses, {"ZRANGEBYLEX", "Z0", "-", "+"}}, {Pauses, {"ZREVRANGEBYLEX", "Z0", "+", "-"}},
            {Pauses, {"SINTER", "S1", "S2"}}, {Pauses, {"SUNION", "S1", "S2"}}, {Pauses, {"SDIFF", "S1", "S2"}}, {Pauses, {"SDIFF", "S2", "S1", "none"}},
            {Pauses, {"SINTERCARD", "2", "S1", "S2"}}, {Pauses, {"SINTERCARD", "2", "S1", "S2", "LIMIT", "1500"}},
            {Pauses, {"ZUNION", "3", "Z1", "Z2", "S1", "WEIGHTS", "2", "-1", "0.5", "WITHSCORES"}}, {Pauses, {"ZUNION", "2", "Z1", "Z2", "AGGREGATE", "MIN"}},
            {Pauses, {"ZINTER", "2", "Z1", "Z2", "AGGREGATE", "MAX", "WITHSCORES"}}, {Pauses, {"ZDIFF", "2", "Z1", "Z2", "WITHSCORES"}},
            {Pauses, {"ZINTERCARD", "2", "Z1", "Z2"}}, {Pauses, {"ZINTERCARD", "2", "Z1", "Z2", "LIMIT", "700"}},
            {Pauses, {"SORT", "N", "DESC"}}, {Pauses, {"SORT_RO", "N"}}, {Pauses, {"SORT_RO", "L", "ALPHA", "LIMIT", "10", "2000"}},
            {Pauses, {"SORT_RO", "Z1", "BY", "nosort", "GET", "#", "DESC"}},
            {Pauses, {"LCS", "B1", "B2"}}, {Pauses, {"LCS", "B1", "B2", "IDX", "MINMATCHLEN", "3", "WITHMATCHLEN"}}, {Pauses, {"LCS", "B1", "B2", "LEN"}},
            {Pauses, {"GEOSEARCH", "G", "FROMLONLAT", "15", "37", "BYRADIUS", "2000", "km", "ASC", "WITHDIST", "WITHCOORD"}},
            {Pauses, {"GEOSEARCH", "G", "FROMMEMBER", "g77", "BYBOX", "3000", "3000", "km", "DESC", "COUNT", "700"}},
            {Pauses, {"GEORADIUS", "G", "15", "37", "1500", "km", "WITHHASH"}}, {Pauses, {"GEORADIUS_RO", "G", "15", "37", "1500", "km", "ASC"}},
            {Pauses, {"GEORADIUSBYMEMBER", "G", "g5", "900", "km"}}, {Pauses, {"GEORADIUSBYMEMBER_RO", "G", "g5", "900", "km", "DESC"}},
            {Pauses, {"DUMP", "L"}}, {Pauses, {"DUMP", "S1"}}, {Pauses, {"DUMP", "H"}}, {Pauses, {"DUMP", "Z1"}}, {Pauses, {"DUMP", "B1"}},
            {Pauses, {"BITCOUNT", "B1"}}, {Pauses, {"BITPOS", "B0", "1"}}, {Pauses, {"BITPOS", "B0", "1", "3", "-2", "BIT"}},
            {Pauses, {"BITCOUNT", "B0"}}, {Pauses, {"BITCOUNT", "B1", "13", "-9", "BIT"}}, {Pauses, {"BITCOUNT", "B1", "1", "-2"}},
            {Pauses, {"DUMP", "B0"}}, {Pauses, {"GETRANGE", "B0", "0", "-1"}}, {Pauses, {"GETRANGE", "B0", "2040", "4200"}},
            {Pauses, {"GETRANGE", "B1", "5", "-7"}}, {Pauses, {"SUBSTR", "B1", "0", "-1"}},
            {Pauses, {"XRANGE", "X", "-", "+"}}, {Pauses, {"XREVRANGE", "X", "+", "-"}}, {Pauses, {"XRANGE", "X", "-", "+", "COUNT", "1777"}},
            {Paged, {"SCAN", "0"}, "COUNT and slices"},
            {kStrictBuild ? Paged : Pauses, {"HSCAN", "H", "0", "COUNT", "1000"}},
            {kStrictBuild ? Paged : Pauses, {"HSCAN", "H", "0", "MATCH", "*2", "NOVALUES", "COUNT", "1000"}},
            {kStrictBuild ? Paged : Pauses, {"SSCAN", "S1", "0", "COUNT", "1000"}},
            {kStrictBuild ? Paged : Pauses, {"ZSCAN", "Z1", "0", "COUNT", "1000"}},
            {Short, {"STRLEN", "B1"}}, {Short, {"GETBIT", "B1", "77"}}, {Short, {"BITFIELD_RO", "B1", "GET", "u8", "3"}},
            {Short, {"TTL", "L"}}, {Short, {"PTTL", "L"}}, {Short, {"EXPIRETIME", "L"}}, {Short, {"PEXPIRETIME", "L"}}, {Short, {"TYPE", "L"}},
            {Short, {"LLEN", "L"}}, {Short, {"HGET", "H", "f5"}}, {Short, {"HMGET", "H", "f5", "f6"}}, {Short, {"HLEN", "H"}}, {Short, {"HEXISTS", "H", "f5"}}, {Short, {"HSTRLEN", "H", "f5"}},
            {Short, {"HTTL", "H", "FIELDS", "1", "f5"}}, {Short, {"HPTTL", "H", "FIELDS", "1", "f5"}}, {Short, {"HEXPIRETIME", "H", "FIELDS", "1", "f5"}}, {Short, {"HPEXPIRETIME", "H", "FIELDS", "1", "f5"}},
            {Short, {"SISMEMBER", "S1", "m5"}}, {Short, {"SMISMEMBER", "S1", "m5", "m6"}}, {Short, {"SCARD", "S1"}},
            {Short, {"ZSCORE", "Z1", "m5"}}, {Short, {"ZMSCORE", "Z1", "m5", "m6"}}, {Short, {"ZCARD", "Z1"}}, {Short, {"ZCOUNT", "Z1", "3", "900"}}, {Short, {"ZLEXCOUNT", "Z0", "[m3", "[m4"}},
            {Short, {"ZRANK", "Z1", "m7"}}, {Short, {"ZREVRANK", "Z1", "m7"}}, {Short, {"GEOPOS", "G", "g5"}}, {Short, {"GEODIST", "G", "g5", "g6"}}, {Short, {"GEOHASH", "G", "g5"}},
            {Short, {"XLEN", "X"}}, {Short, {"OBJECT", "ENCODING", "L"}}, {Short, {"MEMORY", "USAGE", "L"}},
            {Whole, {"EVAL_RO"}, "a script is one atomic unit, whatever it reads"}, {Whole, {"EVALSHA_RO"}, "as EVAL_RO"}, {Whole, {"FCALL_RO"}, "as EVAL_RO"},
            {Whole, {"GET"}, "one copy of the value, or none: from zc-min on it is sent where it is"},
            {Whole, {"MGET"}, "the same per key; the multi-key engine takes the keys in slices"},
            {Whole, {"EXISTS"}, "per key; the multi-key engine takes the keys in slices"}, {Whole, {"TOUCH"}, "as EXISTS"},
            {Whole, {"LINDEX"}, "one hop per packed node, 8 KiB of list by default"},
            {Whole, {"PFCOUNT"}, "a HyperLogLog has at most 12 KiB"},
            {Whole, {"KEYS"}, "a walk in slices behind a closed inbox (docs/design/long-reads.md, Out)"}, {Whole, {"RANDOMKEY"}, "a bounded probe"},
            {Whole, {"XREAD"}, "reads through the blocking engine (docs/design/long-reads.md, Out)"},
            {Whole, {"XPENDING"}, "walks a pending list, not a container with a version"}, {Whole, {"XINFO"}, "FULL walks groups and pending lists"},
        };
        return table;
    }
    // Commands of one table entry on the containers of build(): all keys live in the fixture's shard.
    static void words(F& f, Op& op, const std::vector<const char*>& list) {
        op.spec = command_lookup(Slice(list[0]));
        F::require(op.spec, list[0]);
        for (auto w : list) F::require(op.push_arg(Slice(w)), "word");
        op.shard = f.shard();
        op.hash = FlatStore::hash_key(op.arg(op.spec->first_key > 0 ? op.spec->first_key : 1));
        if (op.spec->flags & CmdFlags::MultiShard) op.mark_local_xshard();
    }
    static std::string one_step(F& f, const std::vector<const char*>& list) {
        Op op;
        words(f, op, list);
        op.spec->handler(f.srv->shard(f.shard()), op);
        return bytes(op);
    }
    static void build(F& f, unsigned n) {
        const auto many = [&](const char* verb, const char* key, unsigned per, auto&& row) {
            for (unsigned i = 0; i < n;) {
                std::vector<std::string> texts;
                for (unsigned j = 0; j < 100 && i < n; ++j, ++i) row(i, texts);
                std::vector<const char*> list{verb, key};
                for (auto& t : texts) list.push_back(t.c_str());
                (void)per;
                F::require(one_step(f, list)[0] != '-', verb);
            }
        };
        const auto num = [](unsigned i) { return std::to_string(i); };
        many("RPUSH", "L", 1, [&](unsigned i, auto& t) { t.push_back("e" + num(i * 7919 % n)); });
        many("RPUSH", "N", 1, [&](unsigned i, auto& t) { t.push_back(num(i * 7919 % n)); });
        many("SADD", "S1", 1, [&](unsigned i, auto& t) { t.push_back("m" + num(i)); });
        many("SADD", "S2", 1, [&](unsigned i, auto& t) { t.push_back("m" + num(i + n / 3)); });
        many("HSET", "H", 2, [&](unsigned i, auto& t) { t.push_back("f" + num(i)); t.push_back("value-" + num(i)); });
        many("ZADD", "Z0", 2, [&](unsigned i, auto& t) { t.push_back("0"); t.push_back("m" + num(i)); });
        many("ZADD", "Z1", 2, [&](unsigned i, auto& t) { t.push_back(num(i / 3)); t.push_back("m" + num(i)); });
        many("ZADD", "Z2", 2, [&](unsigned i, auto& t) { t.push_back(num(i % 17)); t.push_back("m" + num(i + n / 2)); });
        many("GEOADD", "G", 3, [&](unsigned i, auto& t) { t.push_back(num(i % 40)); t.push_back(num(i % 61)); t.push_back("g" + num(i)); });
        for (unsigned i = 0; i < n; ++i) {
            const auto id = num(1 + i / 5) + "-" + num(i % 5), v = num(i);
            one_step(f, {"XADD", "X", id.c_str(), "field", v.c_str(), i % 9 ? "other" : "rare", "text"});
        }
        std::string a, b;
        for (unsigned i = 0; i < std::min(n, 3000u); ++i) a += char('a' + i * i % 7), b += char('a' + i * 3 % 5);
        while (a.size() < n) a += a;
        one_step(f, {"SET", "B1", a.c_str()});
        one_step(f, {"SET", "B2", b.c_str()});
        one_step(f, {"SETBIT", "B0", num(n * 64 - 100).c_str(), "1"});
    }
    // Count actual writes to the reply. A sliced walk followed by one long copy
    // would give the right bytes and still hold the owner for the whole copy.
    static void scan_slices(F& f, const std::vector<const char*>& list, bool change = false) {
        const auto direct = one_step(f, list);
        Op op;
        words(f, op, list);
        small_slices();
        const auto saved = long_yield_hook;
        long_yield_hook = {};
        long_yield_hook.plain = &op;
        op.spec->handler(f.srv->shard(f.shard()), op);
        std::unique_ptr<LongRequest> request(long_yield_hook.request);
        long_yield_hook = saved;
        if constexpr (kStrictBuild) {
            check(!request && bytes(op) == direct, "strict collection scan finishes in one step");
            return;
        }
        F::require(bool(request), "long collection scan must pause");
        auto& work = request->work;
        work.begin(request->first);
        unsigned writes = 0;
        bool done = false;
        while (!done) {
            const auto before = op.reply.size();
            uint64_t used = 0;
            done = work.run(1, used);
            if (op.reply.size() == before) continue;
            ++writes;
            if (change && writes == 2) {
                // The first row has gone out using the live table. All the
                // remaining identities must survive a change before emission.
                for (unsigned i = 0; i < 1000; i += 2) {
                    const auto name = std::string(list[0][0] == 'H' ? "f" : "m") + std::to_string(i);
                    if (list[0][0] == 'S')
                        F::require(one_step(f, {"SREM", list[1], name.c_str()}) == ":1\r\n", "delete member");
                    else if (list[0][0] == 'H')
                        F::require(one_step(f, {"HSET", list[1], name.c_str(), "new"}) == ":0\r\n", "change value");
                    else
                        F::require(one_step(f, {"ZREM", list[1], name.c_str()}) == ":1\r\n", "delete node");
                }
                F::require(one_step(f, list) != direct, "writes must change a live page");
            }
        }
        check(writes == 1 + 1000 && bytes(op) == direct,
              change ? "a write after the first emission preserves every remaining row"
                     : "one header, one scan member per grant");
    }
    static void compact_scan_credit() {
        F f(false);
        build(f, 2);
        for (const auto& args : std::vector<std::vector<const char*>>{
                 {"HSCAN", "H", "0"}, {"SSCAN", "S1", "0"}, {"ZSCAN", "Z1", "0"}}) {
            const auto want = one_step(f, args);
            F::require(want.starts_with("*2\r\n"), "compact page");
            for (bool refuse : {false, true}) {
                Op op;
                words(f, op, args);
                small_slices();
                const auto saved = long_yield_hook;
                long_yield_hook = {};
                long_yield_hook.plain = &op;
                release_packed_rows();
                const auto room = output_limit::storage.capacity.load();
                const auto spare = output_limit::credit.spare;
                if (refuse) {
                    output_limit::storage.capacity.store(0);
                    output_limit::credit.spare = 0;
                }
                op.spec->handler(f.srv->shard(f.shard()), op);
                std::unique_ptr<LongRequest> request(long_yield_hook.request);
                long_yield_hook = saved;
                if (refuse) {
                    output_limit::storage.capacity.store(room);
                    output_limit::credit.spare = spare;
                    check(!request && bytes(op) == want, "compact scan answers directly without copy credit");
                } else {
                    F::require(bool(request), "the same compact scan must normally take a pin");
                }
            }
        }
    }
    // Observe exactly where the page resolves text. A no-MATCH walk must
    // never ask for text, even if it has already switched to the pinned index.
    struct CountedRows {
        using Id = uint32_t;
        unsigned checks = 0, live = 0, pinned = 0;
        bool changed = false;
        CountedRows* live_table() { ++checks; return changed ? nullptr : this; }
        PinnedRow live_row(Id) { ++live; return {Slice("x"), {}, 0}; }
        PinnedRow row(Id) { ++pinned; return {Slice("x"), {}, 0}; }
        template <class Visit>
        uint64_t scan_rows(uint64_t cursor, Visit visit, uint64_t& homes, uint64_t& probes) const {
            ++homes;
            ++probes;
            visit(cursor, cursor);
            visit(cursor + 1, cursor + 1);
            return cursor ? 0 : 2;
        }
    };
    static void page_lookups() {
        for (bool match : {false, true}) {
            CountedRows source;
            PageRows<CountedRows> page({0, 4, Slice("x"), match, RowShape::Name, 4, 4});
            uint64_t probes = 0;
            F::require(!page.gather(source, 1, probes) && probes == 1, "first gather");
            source.changed = true;
            probes = 0;
            F::require(page.gather(source, 1, probes) && probes == 1, "second gather");
            const unsigned filtered = match ? 2 : 0;
            check(source.checks == 2 && source.live == filtered && source.pinned == filtered,
                  "only MATCH resolves text during a walk, with one check per slice");
            Op op;
            page.header(op);
            check(page.emit(op, source, 4) == 4 && page.empty() && source.checks == 3 &&
                  source.live == filtered && source.pinned == filtered + 4,
                  "emission checks the version again and resolves every selected identity once");
        }
    }
    // The limited sink debits each string separately. Compare against it
    // across a direct prefix, several gathers and the spill behind them.
    static void direct_rows() {
        F f(false);
        build(f, 1000);
        scan_slices(f, {"HSCAN", "H", "0", "COUNT", "1000"});
        scan_slices(f, {"SSCAN", "S1", "0", "COUNT", "1000"});
        scan_slices(f, {"ZSCAN", "Z1", "0", "COUNT", "1000"});
        for (const auto& list : std::vector<std::vector<const char*>>{
                 {"HKEYS", "H"}, {"HVALS", "H"}, {"HGETALL", "H"},
                 {"ZRANGE", "Z1", "0", "-1"}, {"ZREVRANGEBYSCORE", "Z1", "+inf", "-inf"},
                 {"ZRANGE", "Z0", "-", "+", "BYLEX"}}) {
            output_limit::Account account;
            Op exact, gathered;
            words(f, exact, list);
            words(f, gathered, list);
            exact.bind_output(account);
            char region[2 * rounds::width * slices::kLine];
            gathered.arm_direct(region, sizeof region);
            for (auto* op : {&exact, &gathered}) {
                op->mark_resp3();
                op->spec->handler(f.srv->shard(f.shard()), *op);
            }
            check(!exact.reply.failed() && !gathered.reply.failed() &&
                  gathered.direct_len > rounds::width * slices::kLine && !gathered.reply.empty() &&
                  std::string(region, gathered.direct_len) + bytes(gathered) == bytes(exact), list[0]);
        }
    }
    // Something of every kind of write to every container.
    static void disturb(F& f, unsigned n) {
        const auto num = [](unsigned i) { return std::to_string(i); };
        for (unsigned i = 0; i < n; i += 3) {
            const auto m = "m" + num(i), field = "f" + num(i), at = num(i % 400), g = "g" + num(i), id = num(1 + i / 5) + "-" + num(i % 5);
            one_step(f, {"SREM", "S1", m.c_str()});
            one_step(f, {"SADD", "S2", m.c_str()});
            one_step(f, {"ZADD", "Z1", "-1", m.c_str()});
            one_step(f, {"ZREM", "Z2", m.c_str()});
            one_step(f, {"ZREM", "Z0", m.c_str()});
            one_step(f, {i % 2 ? "HDEL" : "HSET", "H", field.c_str(), "changed"});
            one_step(f, {"LSET", "L", at.c_str(), "changed"});
            one_step(f, {"LSET", "N", at.c_str(), "-5"});
            one_step(f, {"ZREM", "G", g.c_str()});
            one_step(f, {"XDEL", "X", id.c_str()});
            one_step(f, {"SETBIT", "B1", at.c_str(), i % 2 ? "1" : "0"});
            // All over the strings, over the edges of the pieces that a writer keeps, and past the end.
            const unsigned bits = n * 64, bytes = bits / 8;
            one_step(f, {"SETBIT", "B0", num(i * 7919 % bits).c_str(), "1"});
            if (i % 5 == 0) one_step(f, {"SETRANGE", "B0", num(i * 911 % (bytes - 40)).c_str(), "some text in the middle of the bits"});
            if (i % 7 == 0) one_step(f, {"SETRANGE", "B1", num(i * 13 % (n - 8)).c_str(), "patched"});
            if (i % 11 == 0) one_step(f, {"BITFIELD", "B0", "SET", "u16", num(i * 104729 % (bits - 64)).c_str(), "40961", "INCRBY", "i64", num(i * 31337 % (bits - 64)).c_str(), "-3"});
            if (i % 90 == 0) one_step(f, {"APPEND", "B0", "x"});
            if (i % 300 == 0 && paused(f)) one_slice(f);
        }
        one_step(f, {"SETBIT", "B0", "3", "1"});
        one_step(f, {"LTRIM", "L", "100", "-300"});
        one_step(f, {"XADD", "X", "MAXLEN", "500", "99999999-1", "late", "entry"});
        one_step(f, {"XTRIM", "X", "MAXLEN", "50"});
        for (auto key : {"L", "N", "S1", "S2", "H", "Z0", "Z1", "Z2", "G", "X", "B0", "B1", "B2"}) one_step(f, {"SET", key, "gone"});
        auto& store = f.srv->shard(f.shard()).store();
        for (unsigned i = 0; i < 5000 && store.reclaim_due(); ++i) store.reclaim_step();
    }
    static bool drawn(const std::vector<const char*>& w) {
        return !std::strcmp(w[0], "SRANDMEMBER") || !std::strcmp(w[0], "HRANDFIELD") || !std::strcmp(w[0], "ZRANDMEMBER");
    }
    static bool unordered(const std::vector<const char*>& w) {
        for (auto verb : {"SMEMBERS", "SINTER", "SUNION", "SDIFF"}) if (!std::strcmp(w[0], verb)) return true;
        return false;
    }
    static void paused_reads(unsigned n, bool resp3) {
        std::vector<const Read*> list;
        for (const Read& r : reads()) if (r.how == How::Pauses) list.push_back(&r);
        for (size_t from = 0; from < list.size(); from += 24) {
            F f(false);
            build(f, n);
            const size_t to = std::min(list.size(), from + 24);
            std::vector<std::string> expected;
            for (size_t i = from; i < to; ++i) {
                const auto& w = list[i]->words;
                const auto ask = [&](Op& op) { words(f, op, w); if (resp3) op.mark_resp3(); };
                Op oracle;
                ask(oracle);
                oracle.spec->handler(f.srv->shard(f.shard()), oracle);
                expected.push_back(bytes(oracle));
                auto& rob = f.client.rob();
                Op* op = rob.acquire<false>();
                F::require(op, "slot");
                ask(*op);
                op->state.store(OpState::Issued);
                Task t{&f.client, rob.dispatch_id(), ~int32_t{1}, nullptr};
                rob.publish();
                F::require(f.loop.self_->post_task_quiet(0, t, f.loop.self_->sig()), "post");
                small_slices();
                const auto before = paused(f);
                drain(f, 1);
                if (paused(f) != before + 1) {
                    std::string text;
                    for (auto word : w) text += std::string(word) + " ";
                    check(kStrictBuild && (command_lookup(Slice(w[0]))->flags & CmdFlags::Write), ("pauses: " + text).c_str());
                }
            }
            disturb(f, n);
            unsigned turns = 0;
            while (paused(f)) F::require(f.loop.long_yield_rotation(false, true) == 1 && ++turns < 100000000, "slice progress");
            size_t at = 0, wrong = 0;
            const auto retired = f.client.rob().drain([&](Op& op) {
                const auto& w = list[from + at]->words;
                const auto got = bytes(op);
                bool same = got == expected[at];
                if (drawn(w) || unordered(w)) {  // the same header, the same members or as many of them
                    same = got.substr(0, got.find("\r\n")) == expected[at].substr(0, expected[at].find("\r\n"));
                    if (!drawn(w) || !std::strcmp(w[2], "999999")) same &= rows_of(got) == rows_of(expected[at]);
                    else same &= picks_fit(f, w, got);
                }
                // A set has no order: the same bytes in another one, but for the checksum over them.
                if (!same && w.size() > 1 && !std::strcmp(w[0], "DUMP") && !std::strcmp(w[1], "S1"))
                    same = got.size() == expected[at].size() && got.size() > 10 &&
                           std::is_permutation(got.begin(), got.end() - 10, expected[at].begin());
                if (!same) {
                    ++wrong;
                    std::printf("   DIFFERS %s %s: %zu bytes, one step %zu\n", w[0], w.size() > 1 ? w[1] : "", got.size(), expected[at].size());
                }
                ++at;
            });
            char label[120];
            std::snprintf(label, sizeof label, "forms %zu-%zu of %zu over %u elements%s: as in one step, across every kind of write", from + 1, to, list.size(), n, resp3 ? ", RESP3" : "");
            check(retired == to - from && !wrong, label);
        }
    }
    // The bulk strings of a reply, sorted.
    static std::vector<std::string> rows_of(const std::string& reply) {
        std::vector<std::string> rows;
        for (size_t at = 0; at < reply.size();) {
            const size_t eol = reply.find("\r\n", at);
            const std::string line = reply.substr(at, eol - at);
            at = eol + 2;
            if (line[0] != '$') continue;
            const size_t len = std::stoul(line.substr(1));
            rows.push_back(reply.substr(at, len));
            at += len + 2;
        }
        std::sort(rows.begin(), rows.end());
        return rows;
    }
    // Drawn rows: as many as asked for, all of them from the container, no two alike for a positive count.
    static bool picks_fit(F&, const std::vector<const char*>& w, const std::string& reply) {
        const long count = std::atol(w[2]);
        std::vector<std::string> names;
        for (auto& row : rows_of(reply)) if (row.rfind("value-", 0) != 0 && !std::isdigit(row[0])) names.push_back(row);
        const bool distinct = std::adjacent_find(names.begin(), names.end()) == names.end();
        return names.size() == size_t(std::labs(count)) && (count < 0 || distinct);
    }
    static void whole_registry() {
        std::vector<std::string> missing;
        unsigned reading = 0, writing = 0;
        for (uint32_t i = 0; i < command_registry_size(); ++i) {
            const CommandSpec* spec = command_registry_at(i);
            if (!spec) continue;
            if (!(spec->flags & CmdFlags::Readonly)) { writing += (spec->flags & CmdFlags::Write) != 0; continue; }
            ++reading;
            bool listed = false;
            for (const Read& r : reads()) listed |= !strcasecmp(r.words[0], spec->name);
            if (!listed) missing.push_back(spec->name);
        }
        for (auto& name : missing) std::printf("   NOT IN THE TABLE: %s\n", name.c_str());
        char label[120];
        std::snprintf(label, sizeof label, "all %u read-only commands of the registry say how they keep the rule (%u writes are outside it)", reading, writing);
        check(missing.empty() && reading > 60, label);
    }
    // Short means short: 64 times the elements, less than 16 times the time (a walk takes 64 times).
    static void short_reads() {
        const auto cost = [](F& f, const Read& r) {
            uint64_t best = UINT64_MAX;
            for (unsigned round = 0; round < 7; ++round) {
                const uint64_t start = now_ns();
                for (unsigned i = 0; i < 64; ++i) one_step(f, r.words);
                best = std::min(best, now_ns() - start);
            }
            return best;
        };
        F small(false), large(false);
        build(small, 1500);
        build(large, 1500 * 64);
        unsigned long_ones = 0, checked = 0;
        for (const Read& r : reads()) {
            if (r.how != How::Short) continue;
            command_bind_server(small.srv.get());
            const auto a = cost(small, r);
            command_bind_server(large.srv.get());
            const auto b = cost(large, r);
            ++checked;
            if (b > a * 16) {
                ++long_ones;
                std::printf("   NOT SHORT: %s %.0f ns -> %.0f ns\n", r.words[0], a / 64.0, b / 64.0);
            }
        }
        char label[96];
        std::snprintf(label, sizeof label, "%u reads that are called short do not grow with their container", checked);
        check(!long_ones, label);
    }
    // LongWork itself: a sort in slices of every size is std::stable_sort, and a failure arrives.
    static void work() {
        std::mt19937_64 random(5);
        bool same = true;
        for (unsigned n : {0u, 1u, 2u, 3u, 17u, 64u, 65u, 1000u, 4097u})
            for (uint64_t units : {1ull, 2ull, 7ull, 64ull, 1000ull, 1ull << 40}) {
                struct Row { uint32_t key, at; };
                std::vector<Row> rows(n), oracle;
                for (uint32_t i = 0; i < n; ++i) rows[i] = {uint32_t(random() % (n / 3 + 1)), i};
                oracle = rows;
                const auto less = [](const Row& a, const Row& b) { return a.key < b.key; };
                std::stable_sort(oracle.begin(), oracle.end(), less);
                auto sort = stable_sort_in_slices(rows, less);
                sort.begin(slices::Merge);
                uint64_t used = 0;
                while (!sort.run(units, used)) {}
                same &= n == 0 || !std::memcmp(rows.data(), oracle.data(), n * sizeof(Row));
            }
        check(same, "a sort in slices is a stable sort, whatever the slice");
        auto fails = []() -> LongWork {
            co_await slices::Merge;
            co_await []() -> LongWork { co_await Units{1}; throw std::bad_alloc(); }();
        }();
        fails.begin(slices::Merge);
        bool arrived = false;
        try {
            for (uint64_t used = 0; !fails.run(1, used);) {}
        } catch (const std::bad_alloc&) {
            arrived = true;
        }
        check(arrived, "a failure in a part of the work arrives at the owner");
    }
    // The order of the paused commands against a plain model: by size, then arrival; the turns go round the
    // sizes, to the first of each, and a turn stays where it is until it is over.
    static void order() {
        using Loop = std::remove_reference_t<decltype(std::declval<F&>().loop)>;
        std::mt19937_64 random(11);
        typename Loop::LongYieldQueue queue;
        std::vector<std::pair<unsigned, uint64_t>> model;  // weight, sequence
        uint64_t sequence = 0;
        bool same = true, turns = true, counted = true;
        unsigned last = 63;
        for (unsigned step = 0; step < 200000; ++step) {
            if (model.empty() || random() % 5 < (step / 500 % 2 ? 3 : 2)) {
                typename Loop::LongYieldPending p;
                p.sequence = ++sequence;
                p.weight = step % 3 ? random() % 4 * 21 : random() % 64;  // 0, 63 and few in between
                model.emplace_back(p.weight, p.sequence);
                same &= queue.add(std::move(p)).sequence == sequence && queue.newest->sequence == sequence;
            } else {
                // The first of the next heavier size, or of the lightest behind the heaviest.
                const auto rank = [&](auto& m) { return std::pair((m.first + 63 - last) % 64, m.second); };
                const auto due = std::min_element(model.begin(), model.end(),
                                                  [&](auto& a, auto& b) { return rank(a) < rank(b); });
                last = due->first;
                const auto it = queue.turn();
                turns &= it->sequence == due->second && queue.turn() == it;
                if (random() % 2) {
                    queue.through = sequence, queue.captured = queue.size();
                    queue.remove(it);
                    counted &= queue.captured == queue.size() && !queue.taken;
                    model.erase(due);
                } else queue.taken = false;
            }
            if (step % 97 == 0) {
                auto sorted = model;
                std::sort(sorted.begin(), sorted.end());
                same &= std::equal(queue.begin(), queue.end(), sorted.begin(), sorted.end(),
                                   [](auto& p, auto& m) { return p.weight == m.first && p.sequence == m.second; });
            }
        }
        check(same, "paused commands lie in the order of their size, then of their arrival");
        check(turns, "every size has its turn, the first of it, and a turn stays with one command");
        check(counted, "a service knows how many of its commands are left");
    }
    // A stream loses entries in every way while ranges from both ends come and go. Each answers what was there
    // when it came: also one that comes when nodes are kept that left before.
    static std::string stream_range(const std::map<uint64_t, std::string>& model, uint64_t low, uint64_t high,
                                    size_t count, bool reverse) {
        std::string rows;
        size_t n = 0;
        const auto row = [&](const std::pair<const uint64_t, std::string>& entry) {
            const auto id = std::to_string(entry.first) + "-0";
            rows += "*2\r\n$" + std::to_string(id.size()) + "\r\n" + id + "\r\n*2\r\n$1\r\nf\r\n$" +
                    std::to_string(entry.second.size()) + "\r\n" + entry.second + "\r\n";
            return ++n != count;
        };
        if (low <= high) {
            const auto from = model.lower_bound(low), to = model.upper_bound(high);
            if (reverse) for (auto it = to; it != from && row(*std::prev(it)); --it) {}
            else for (auto it = from; it != to && row(*it); ++it) {}
        }
        return "*" + std::to_string(n) + "\r\n" + rows;
    }
    static void stream_add(F& f, std::map<uint64_t, std::string>& model, uint64_t id, std::string value) {
        const auto text = std::to_string(id) + "-0";
        F::require(direct(f, "XADD", {Slice(text), Slice("f"), Slice(value)})[0] == '$', "XADD");
        model.emplace(id, std::move(value));
    }
    static void stream_walk(unsigned seed) {
        F f(false);
        std::mt19937_64 random(seed);
        std::map<uint64_t, std::string> model;
        std::deque<std::string> expected;
        uint64_t last = 0;
        unsigned reads = 0, captured = 0, wrong = 0, cuts = 0;
        const auto add = [&](unsigned n) {
            for (unsigned i = 0; i < n; ++i) {
                std::string value = "v" + std::to_string(random() % 1000);
                if (random() % 300 == 0) value.resize(5000, 'L');  // a node of its own
                stream_add(f, model, last += 1 + random() % 3, value);
            }
        };
        // Trimming takes the oldest; how many it took when it goes by nodes, XLEN tells.
        const auto cut = [&](int64_t exact) {
            const size_t left = std::stoul(direct(f, "XLEN", {}).substr(1));
            wrong += left > model.size() || (exact >= 0 && left != std::min<size_t>(model.size(), exact));
            cuts += left < model.size();
            while (model.size() > left) model.erase(model.begin());
        };
        const auto finish = [&](bool all) {
            while (all && paused(f)) one_slice(f);
            f.client.rob().drain([&](Op& op) {
                wrong += bytes(op) != expected.front();
                expected.pop_front();
            });
        };
        add(3000);
        for (unsigned step = 0; step < 5000; ++step) {
            const unsigned choice = random() % 40;
            const auto size = model.size();
            const auto limit = std::to_string(random() % 4 ? size - std::min<size_t>(size, random() % 400) : random() % 300);
            const bool exact = random() % 2;
            const auto mark = Slice(exact ? "=" : "~");
            if (choice < 4) {
                add(size < 1000 ? 1500 : random() % 120);
            } else if (choice == 4) {
                direct(f, "XTRIM", {Slice("MAXLEN"), mark, Slice(limit)});
                cut(exact ? std::stol(limit) : -1);
            } else if (choice == 5 && size) {
                const auto id = std::next(model.begin(), random() % std::min<size_t>(size, 500))->first;
                const auto text = std::to_string(id);
                const size_t behind = std::distance(model.lower_bound(id), model.end());
                direct(f, "XTRIM", {Slice("MINID"), mark, Slice(text)});
                cut(exact ? int64_t(behind) : -1);
            } else if (choice == 6) {  // at times down to the new entry: then the log is built anew beside the old one
                const auto n = random() % 5 ? limit : std::to_string(random() % 3);
                const auto id = std::to_string(last += 2) + "-0";
                direct(f, "XADD", {Slice("MAXLEN"), mark, Slice(n), Slice(id), Slice("f"), Slice("w")});
                model.emplace(last, "w");
                cut(exact ? std::stol(n) : -1);
            } else if (choice < 10 && size) {
                auto it = std::next(model.begin(), random() % size);
                for (unsigned i = random() % 150; i && it != model.end(); --i) {
                    const auto id = std::to_string(it->first) + "-0";
                    wrong += direct(f, "XDEL", {Slice(id)}) != ":1\r\n";
                    it = model.erase(it);
                }
            } else if (choice < 16 && expected.size() < 40) {
                const bool reverse = random() % 2;
                const uint64_t low = random() % 2 ? 0 : random() % (last + 5), high = random() % 2 ? last + 50 : random() % (last + 5);
                const size_t count = random() % 3 ? 0 : 1 + random() % (size + 10);
                const auto a = std::to_string(low), b = std::to_string(high), c = std::to_string(count);
                expected.push_back(stream_range(model, low, high, count, reverse));
                small_slices();
                const auto was = paused(f);
                const char* const verb = reverse ? "XREVRANGE" : "XRANGE";
                const Slice from = reverse ? Slice(b) : Slice(a), to = reverse ? Slice(a) : Slice(b);
                if (count) post(f, verb, {from, to, Slice("COUNT"), Slice(c)});
                else post(f, verb, {from, to});
                drain(f, 1);
                captured += paused(f) > was;
                ++reads;
            } else if (paused(f)) {
                one_slice(f);
                finish(false);
            }
        }
        if (seed % 2) direct(f, "SET", {Slice("gone")});  // the readers that are left keep the nodes
        finish(true);
        const auto* object = f.srv->shard(f.shard()).store().find(FlatStore::hash_key(Slice(f.key)), Slice(f.key));
        const bool clean = seed % 2 || (object && !CollectionRef(const_cast<KvObj*>(object)).external_as<StreamVal>()->pins);
        char label[160];
        std::snprintf(label, sizeof label, "stream, seed %u: %u ranges, %u paused, across %u cuts: as at their start, and nobody is left", seed,
                      reads, captured, cuts);
        check(!wrong && expected.empty() && captured > 100 && cuts > 100 && clean, label);
    }
    // All that a range has yet to read leaves at once, in nodes or entry by entry. It still goes on in slices.
    static void stream_leaves() {
        for (const bool reverse : {false, true}) {
            unsigned turns[3]{};
            bool same = true;
            for (unsigned way = 0; way < 3; ++way) {
                F f(false);
                std::map<uint64_t, std::string> model;
                for (unsigned i = 1; i <= 20000; ++i) stream_add(f, model, i, "v" + std::to_string(i));
                small_slices();
                post(f, reverse ? "XREVRANGE" : "XRANGE", {Slice(reverse ? "+" : "-"), Slice(reverse ? "-" : "+")});
                drain(f, 1);
                F::require(paused(f) == 1, "the range pauses");
                if (way == 1) direct(f, "XTRIM", {Slice("MAXLEN"), Slice("0")});
                for (unsigned i = 1; way == 2 && i <= 20000; ++i) {
                    const auto id = std::to_string(i) + "-0";
                    direct(f, "XDEL", {Slice(id)});
                }
                for (; paused(f); ++turns[way]) one_slice(f);
                f.client.rob().drain([&](Op& op) { same &= bytes(op) == stream_range(model, 0, 20000, 0, reverse); });
            }
            std::printf("   turns to the end: %u, all trimmed away %u, all deleted %u\n", turns[0], turns[1], turns[2]);
            check(same && turns[1] * 8 > turns[0] && turns[2] * 8 > turns[0],
                  reverse ? "a reversed range whose entries all leave goes on in slices" : "a range whose entries all leave goes on in slices");
        }
    }
    static unsigned run() {
        order();
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        work();
        whole_registry();
        direct_rows();
        page_lookups();
        if constexpr (!kStrictBuild) {
            compact_scan_credit();
            F f(false);
            build(f, 1000);
            scan_slices(f, {"SSCAN", "S1", "0", "COUNT", "1000"}, true);
            scan_slices(f, {"HSCAN", "H", "0", "COUNT", "1000"}, true);
            scan_slices(f, {"ZSCAN", "Z1", "0", "COUNT", "1000"}, true);
        }
        paused_reads(3000, false);
        paused_reads(3000, true);
        short_reads();
        smembers(6000);
        smembers(100);
        hidden(100);
        hidden(3000);
        zrange(9000);
        zrange(100);
        lrange(false);
        lrange(true);
        removal("type change");
        removal("new list");
        removal("trim to nothing");
        removal("pop all");
        lpos();
        moved(true);
        moved(false);
        capture(true);
        capture(false);
        generations();
        compact();
        for (unsigned seed : {1u, 2u, 3u, 4u, 5u, 6u}) random_walk(seed);
        for (unsigned seed : {1u, 2u, 3u, 4u}) stream_walk(seed);
        stream_leaves();
        return failures;
    }
};
unsigned CoreConcurrencyTest::failures = 0;
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false), "registry");
    return tomo::CoreConcurrencyTest::run() ? 1 : 0;
}
