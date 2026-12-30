// Default engine. Waits that end although commits overlap without end, and reads at one moment.
//
//   exec-wait    An EXEC that writes, a mover and a FLUSH each meet a version whose ticket the
//   group-wait   watermark has not reached. In every turn one commit is handed over to another,
//   flush-wait   so the watermark never moves by itself.
//   turn         The same load. An owner's maintenance turn keeps the watermark at most two
//                turns behind, and with it the cut of an MGET and the versions that wait.
//   order-*      A client sets a, then b, in every schedule with the owners' visits to a reader
//                of both. The reader never sees b's write without a's, nor two values for one
//                key. It sees what was over before it was sent, and nothing from after its cut.
//                order-mget is the control: an MGET is torn by the same schedules.
//   whole        A script, an MSET or an EXEC sets both keys, stepped at random beside a reader.
//                The reader sees both or neither.
//   endless-*    The readers finish, and see one moment, although commits overlap and both keys
//                are written in every turn.
#define main atomic_survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "v13_children_owner.h"
#include "v13_committer.h"
#include <functional>
#include <random>
#include <sys/wait.h>
#include <unistd.h>

namespace tomo {
struct CoreConcurrencyTest {
    static void bind(ExLoop& loop, Server& server, uint32_t owner) {
        loop.srv_ = &server;
        loop.self_ = &server.thread(owner);
    }
    // What one owner pass does for the versions of its shards. (Older owners have no such turn.)
    static void turn(ExLoop& loop) {
        due(loop.srv_->fused_drain_budget(loop.self_->id()).sweep->maintenance);
        loop.atomic_cleanup_cycle(256);
    }
    template <class Maintenance>
    static void due(Maintenance& state) {
        if constexpr (requires { state.commits_due; }) state.commits_due = true;
    }
};
}  // namespace tomo

namespace {
using Args = std::vector<std::string>;
const auto nothing = [](const Task&, ScriptPhase) {};

std::string text(std::string reply) {
    for (char& c : reply)
        if (c == '\r' || c == '\n') c = ' ';
    return reply;
}
uint64_t hash_of(const std::string& key) { return FlatStore::hash_key(slice(key)); }

// Shards 0 and 1 belong to different owners. One per process, because the product keeps pointers
// to its one server. So every row runs in a process of its own.
struct Owners {
    std::unique_ptr<Server> server = std::make_unique<Server>();
    Server& s = *server;
    Owners() {
        require(command_registry_init(false), "registry");
        Config cfg;
        cfg.databases = 16;
        cfg.shards = 16;
        cfg.key_lb = cfg.client_lb = 0;
        require(s.prepare_boot(cfg) && s.init(cfg), "owner state");
        command_bind_server(&s);
        std::string error;
        require(acl_initialize(s, cfg, error), "ACL");
        for (unsigned i = 0; i < s.nthreads(); ++i)
            require(s.thread(i).init_task_inbox_local_fused(), "owner inbox");
        require(s.worker_of_shard(0) != s.worker_of_shard(1), "two owners");
    }
    FlatStore& store(const std::string& key) { return s.shard(sid(s, key)).store(); }
    void set(const std::string& key, const std::string& value) {
        require(local(s, {"SET", key, value}) == "+OK\r\n", "SET");
    }
    // Another client's write that leaves the old value behind, as beside a script.
    void versioned(const Args& write) {
        const std::string& key = write[1];
        auto& at = store(key);
        require(at.atomic_script_pin(hash_of(key), slice(key)), "reserve the key");
        local(s, write);
        at.atomic_script_unpin(hash_of(key), slice(key));
        require(at.atomic_has_record(hash_of(key), slice(key)), "a version");
    }
};

// Owner turns until `turn` reports the end. After each of them one commit has been opened and
// one closed. 0: not in a thousand turns.
template <class Turn>
unsigned turns(Overlap& overlap, Turn&& turn) {
    for (unsigned i = 1; i <= 1000; ++i) {
        if (turn()) return i;
        overlap.hand_over();
    }
    return 0;
}
bool verdict(const char* what, unsigned n, const std::string& reply, const std::string& want) {
    if (!n)
        std::printf("%s: still waiting after 1000 turns and 1000 commits\n", what);
    else
        std::printf("%s: done in turn %u, reply %s\n", what, n, text(reply).c_str());
    return n && n <= 8 && reply == want;
}

bool exec_wait() {
    Owners w;
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, 1, "b");
    w.set(a, "1");
    w.set(b, "1");
    Overlap overlap(w.s);
    w.versioned({"INCR", b});
    PublishedExec exec(w.s, {{"INCR", a}, {"INCR", b}});
    const unsigned n = turns(overlap, [&] {
        exec.step();
        return std::find(exec.done.begin(), exec.done.end(), false) == exec.done.end();
    });
    return verdict("EXEC that writes", n, n ? exec.finish() : "", "*2\r\n:2\r\n:3\r\n");
}

bool group_wait() {
    Owners w;
    const auto from = key_on(w.s, 1, "from"), to = key_on(w.s, 0, "to");
    require(local(w.s, {"RPUSH", from, "x"}) == ":1\r\n", "RPUSH");
    Overlap overlap(w.s);
    w.versioned({"RPUSH", from, "y"});
    Fanout move(w.s, {"LMOVE", from, to, "RIGHT", "LEFT"});
    require(move.state->group_attempt(), "a group that takes claims");
    const unsigned n = turns(overlap, [&] {
        move.wave(nothing);
        return move.final;
    });
    return verdict("LMOVE", n, n ? move.retire() : "", "$1\r\ny\r\n");
}

bool flush_wait() {
    Owners w;
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, 1, "b");
    w.set(a, "1");
    w.set(b, "1");
    Overlap overlap(w.s);
    Fanout flush(w.s, {"FLUSHALL"});
    const unsigned n = turns(overlap, [&] {
        flush.wave(nothing);
        for (unsigned i = 0; i < w.s.nshards(); ++i) {  // the owners' maintenance frees the data
            auto& store = w.s.shard(static_cast<int32_t>(i)).store();
            if (store.reclaim_due()) (void)store.reclaim_step();
        }
        return flush.final;
    });
    const bool empty = !w.store(a).size() && !w.store(b).size();
    return verdict("FLUSHALL", n, n ? flush.retire() : "", "+OK\r\n") && empty;
}

bool turn() {
    Owners w;
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, 1, "b");
    w.set(a, "0");
    w.set(b, "0");
    auto loop = std::make_unique<ExLoop>();
    CoreConcurrencyTest::bind(*loop, w.s, w.s.worker_of_shard(1));
    Overlap overlap(w.s);
    unsigned oldest = 0, most = 0;
    for (unsigned i = 1; i <= 200; ++i) {
        w.versioned({"SET", b, std::to_string(i)});
        overlap.hand_over();
        Fanout read(w.s, {"MGET", a, b});
        read.run(nothing);
        const auto reply = read.retire(false);
        // *2 $1 0 $n value
        const auto at = reply.rfind("\r\n", reply.size() - 3);
        oldest = std::max(oldest, i - unsigned(std::stoul(reply.substr(at + 2))));
        CoreConcurrencyTest::turn(*loop);
        most = std::max(most, w.store(b).atomic_pending_entries());
    }
    std::printf("200 turns, one SET and one MGET each: an answer was at most %u SETs old, at most "
                "%u versions waited\n", oldest, most);
    return oldest <= 2 && most <= 3;
}

// Another client's SET. Its owner tries the same operation again while a unit that has claimed
// the key, and has begun there, holds it up.
struct Write {
    Shard& shard;
    Request request;
    Write(Owners& w, const std::string& key) : shard(w.s.shard(sid(w.s, key))),
                                               request({"SET", key, "1"}) {
        request.op.shard = shard.id();
        request.op.hash = hash_of(key);
    }
    bool offer(Server& s) {
        if (shard.has_watches() && !multi_plain_write_ready(shard, request.op)) return false;
        PlainForeignReadScope scope;
        require(xshard_plain_prepare(s, shard, request.op, 91, scope), "plain preparation");
        if (shard.has_watches())
            watch_execute_handler(shard, request.op);
        else
            request.op.spec->handler(shard, request.op);
        xshard_plain_finish(shard, scope);
        require(request.reply() == "+OK\r\n", "SET");
        return true;
    }
};

// A reader of `a` and `b` that is stepped owner by owner. Its reply names their values in the
// order of `order`.
struct Reader {
    virtual ~Reader() = default;
    virtual void visit(unsigned which) = 0;
    virtual bool done() const = 0;
    virtual bool drawn() const = 0;  // the cut exists, so no later write belongs to it
    virtual uint64_t cut() const = 0;
    virtual std::string finish() = 0;
};
struct ExecReader : PublishedExec, Reader {
    ExecReader(Owners& w, const std::vector<Args>& commands) : PublishedExec(w.s, commands) {}
    void visit(unsigned which) override { PublishedExec::visit(which % tasks.size()); }
    bool done() const override {
        const auto& all = PublishedExec::done;
        return std::find(all.begin(), all.end(), false) == all.end();
    }
    bool drawn() const override {
        // One owner that has to wait may still take a newer cut at the end of its wait. An EXEC
        // that writes has no cut.
        return tasks.size() > 1 && state->read_only && state->watch_phase_done;
    }
    uint64_t cut() const override { return multi_read_cut(*state); }
    std::string finish() override { return PublishedExec::finish(false); }
};
struct FanoutReader : Fanout, Reader {
    FanoutReader(Owners& w, const Args& words) : Fanout(w.s, words) {}
    void visit(unsigned which) override { one(which, nothing); }
    bool done() const override { return Fanout::final; }
    bool drawn() const override {
        return state->kind == Kind::Script && state->script_phase != ScriptPhase::Pin;
    }
    uint64_t cut() const override { return state->script_cut; }
    std::string finish() override {
        run(nothing);
        return retire(false);
    }
};
std::string bulks(const std::string& reply) {
    std::string values;
    for (size_t at = 0; (at = reply.find("$1\r\n", at)) != std::string::npos; at += 7)
        values += reply[at + 4];
    return values;
}

// Every schedule of `visits` owner visits and a client that sets a, then b, from 0 to 1. The
// reader is sent (S) at any point. With `held` another commit is open until it closes (C), and
// `a` has a version above the watermark from the start.
std::vector<std::string> schedules(unsigned owners, unsigned visits, bool held) {
    std::vector<std::string> all;
    std::string now;
    std::function<void(unsigned, bool, bool, unsigned)> grow = [&](unsigned writes, bool closed,
                                                                  bool sent, unsigned used) {
        if (writes == 2 && closed && sent && used == visits) return all.push_back(now);
        const auto next = [&](char what, unsigned w, bool c, bool s, unsigned v) {
            now.push_back(what);
            grow(w, c, s, v);
            now.pop_back();
        };
        if (writes < 2) next('W', writes + 1, closed, sent, used);
        if (!closed) next('C', writes, true, sent, used);
        if (!sent) next('S', writes, closed, true, used);
        for (unsigned i = 0; sent && used < visits && i < owners; ++i)
            next(char('0' + i), writes, closed, sent, used + 1);
    };
    grow(0, !held, false, 0);
    return all;
}

// `order`: the keys in the order the reader names them. Counts the schedules in which it saw
// neither write, only a's, or both. What is left is wrong: b's without a's, two values for one
// key, a write missed that was over before the reader was sent, or one from after its cut.
template <class Send>
bool order(const char* what, bool one_owner, const std::string& order, bool torn, Send&& send) {
    Owners w;
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, one_owner ? 0 : 1, "b");
    unsigned neither = 0, first = 0, both = 0, wrong = 0, left = 0, runs = 0, held_up = 0;
    for (const bool held : {false, true}) {
        Committer other(w.s);
        for (const auto& schedule : schedules(one_owner ? 1 : 2, 5, held)) {
            ++runs;
            for (const auto& key : {a, b}) w.set(key, "0");
            if (held) {
                other.open();
                w.versioned({"SET", a, "0"});
            }
            std::unique_ptr<Reader> reader;
            Write sets[] = {{w, a}, {w, b}};
            unsigned writes = 0, before = 0, until = 2;
            const auto write = [&] {
                if (writes == 2) return;
                if (reader && reader->drawn()) until = std::min(until, writes);
                if (sets[writes].offer(w.s)) ++writes;
                else ++held_up;
            };
            for (const char step : schedule) {
                if (step == 'S') {
                    reader = send(w, a, b);
                    before = writes;
                } else if (step == 'C') {
                    other.close();
                } else if (step == 'W') {
                    write();
                } else {
                    reader->visit(step - '0');
                }
            }
            for (int turn = 0; turn < 100 && !(writes == 2 && reader->done()); ++turn) {
                write();
                for (unsigned i : {0u, 1u})
                    if (!reader->done()) reader->visit(i);
            }
            require(writes == 2 && reader->done(), "everybody finishes");
            const auto values = bulks(reader->finish());
            char seen[2] = {};  // of a and b
            bool bad = values.size() != order.size();
            for (size_t i = 0; !bad && i < order.size(); ++i) {
                char& value = seen[order[i] == 'b'];
                bad = value && value != values[i];
                value = values[i];
            }
            const unsigned count = (seen[0] == '1') + (seen[1] == '1');
            bad |= seen[1] > seen[0] || count < before || count > until;
            if (bad && ++wrong <= 3 && !torn)
                std::printf("  %s: %s%s saw %s\n", what, held ? "held " : "", schedule.c_str(),
                            values.c_str());
            if (!bad) ++(count == 0 ? neither : count == 1 ? first : both);
            left += !tidy(w.s);
        }
    }
    std::printf("%s: %u schedules: saw neither write %u, the first %u, both %u, wrong %u%s\n", what,
                runs, neither, first, both, wrong, left ? ", versions left" : "");
    if (held_up) std::printf("  a write had to wait %u times\n", held_up);
    return neither && first && both && !left && (torn ? wrong != 0 : !wrong);
}
const char kScriptReads[] = "local r={}for i=1,2 do r[#r+1]=redis.call('GET',KEYS[2])"
                            "r[#r+1]=redis.call('GET',KEYS[1])end return r";
using KeyName = const std::string&;
bool order_exec() {
    return order("EXEC, two owners", false, "babaa", false, [](Owners& w, KeyName a, KeyName b) {
        return std::make_unique<ExecReader>(
            w, std::vector<Args>{{"GET", b}, {"MGET", a, b}, {"GET", a}, {"GET", a}});
    });
}
bool order_one() {
    return order("EXEC, one owner", true, "babaa", false, [](Owners& w, KeyName a, KeyName b) {
        return std::make_unique<ExecReader>(
            w, std::vector<Args>{{"GET", b}, {"MGET", a, b}, {"GET", a}, {"GET", a}});
    });
}
// It also writes, so it claims its keys instead.
bool order_write() {
    return order("EXEC that writes", false, "baba", false, [](Owners& w, KeyName a, KeyName b) {
        const auto c = key_on(w.s, 0, "c");
        return std::make_unique<ExecReader>(
            w, std::vector<Args>{{"GET", b}, {"INCR", c}, {"MGET", a, b}, {"GET", a}});
    });
}
bool order_script() {
    return order("script, two owners", false, "baba", false, [](Owners& w, KeyName a, KeyName b) {
        return std::make_unique<FanoutReader>(w, Args{"EVAL_RO", kScriptReads, "2", a, b});
    });
}
// The control. An MGET takes no part in this, so these schedules tear it.
bool order_mget() {
    return order("MGET, two owners", false, "ab", true, [](Owners& w, KeyName a, KeyName b) {
        return std::make_unique<FanoutReader>(w, Args{"MGET", a, b});
    });
}

// Another unit sets both keys at once, and both are stepped at random.
// A script that only read last time can start as a reader. On a write it
// must go back through IO and read again under claims before installing.
// Readers must see a whole result even across the change of attempt.
bool whole() {
    Owners w;
    // Both clients enter on worker 0. No parse loop here can grow the
    // window after boot. Keep room to open a reader beside a two-key writer.
    fixed_window(w.s, 2 + 1);
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, 1, "b");
    const auto script = [&](const Args& words) { return std::make_unique<FanoutReader>(w, words); };
    const auto exec = [&](const std::vector<Args>& commands) {
        return std::make_unique<ExecReader>(w, commands);
    };
    const auto writing = [&](const char* write) {
        return script({"EVAL", "redis.call('GET',KEYS[1])if ARGV[1]=='1'then "
                       "redis.call('SET',KEYS[1],'1')redis.call('SET',KEYS[2],'1')end return 1",
                       "2", a, b, write});
    };
    std::mt19937 random(20261222);
    unsigned failed = 0;
    for (const std::string writes : {"late script", "script", "MSET", "EXEC"}) {
        for (const std::string reads : {"EXEC", "script"}) {
            const auto escalations = w.s.script_escalations();
            unsigned none = 0, all = 0, wrong = 0, left = 0, waits = 0, overlaps = 0;
            for (unsigned run = 0; run < 5000; ++run) {
                for (const auto& key : {a, b}) w.set(key, "0");
                std::unique_ptr<Reader> writer, reader;
                if (writes == "late script") {
                    writing("0")->finish();
                    writer = writing("1");
                } else if (writes == "script")
                    writer = script({"EVAL", "redis.call('SET',KEYS[1],'1')"
                                     "redis.call('SET',KEYS[2],'1')return 1", "2", a, b});
                else if (writes == "MSET")
                    writer = script({"MSET", a, "1", b, "1"});
                else
                    writer = exec({{"SET", a, "1"}, {"SET", b, "1"}});
                const unsigned start = random() % 16;
                bool over = false, ahead = false;
                for (unsigned step = 0; !(reader && reader->done() && writer->done()); ++step) {
                    require(step < 5000, "both units finish");
                    if (step == start) {
                        over = writer->done();
                        overlaps += !over;
                        if (reads == "EXEC")
                            reader = exec({{"GET", b}, {"MGET", a, b}, {"GET", a}});
                        else
                            reader = script({"EVAL_RO", kScriptReads, "2", a, b});
                    }
                    const unsigned pick = random() % 4;
                    auto& unit = pick < 2 ? writer : reader;
                    if (unit && !unit->done()) unit->visit(pick % 2);
                    ahead |= reader && !reader->done() && reader->drawn() &&
                             reader->cut() > w.s.atomic_snapshot();
                }
                waits += ahead;
                const auto values = bulks(reader->finish());
                writer->finish();
                const auto ones = std::count(values.begin(), values.end(), '1');
                if (values.size() != 4 || (ones && ones != 4) || (over && !ones)) {
                    if (++wrong <= 3)
                        std::printf("  %s beside %s, run %u saw %s%s\n", reads.c_str(),
                                    writes.c_str(), run, values.c_str(),
                                    over ? " of a finished one" : "");
                } else
                    ++(ones ? all : none);
                left += !tidy(w.s);
            }
            std::printf("%s that reads beside %s that writes: 5000 runs, saw nothing %u, all %u, "
                        "wrong %u%s; the cut lay above the watermark in %u\n", reads.c_str(),
                        writes.c_str(), none, all, wrong, left ? ", versions left" : "", waits);
            failed += !overlaps || !none || !all || wrong || left;
            if (writes == "late script")
                require(w.s.script_escalations() > escalations, "script really retried under claims");
        }
    }
    return !failed;
}

// One commit is always open, and in every turn a client sets a, then b, to the next number. The
// reader names b before a. Whatever it waited for, a is at the same number or one ahead.
template <class Send>
bool endless(const char* what, bool one_owner, Send&& send) {
    Owners w;
    const auto a = key_on(w.s, 0, "a"), b = key_on(w.s, one_owner ? 0 : 1, "b");
    for (const auto& key : {a, b}) w.set(key, "0");
    Overlap overlap(w.s);
    unsigned most = 0, number = 0, wrong = 0;
    for (unsigned round = 0; round < 200; ++round) {
        auto reader = send(w, a, b);
        const unsigned n = turns(overlap, [&] {
            number = (number + 1) % 10;  // `a` always has a version above the watermark
            w.versioned({"SET", a, std::to_string(number)});
            if (round % 2) reader->visit(0);
            w.set(b, std::to_string(number));
            reader->visit(1);
            reader->visit(0);
            return reader->done();
        });
        if (!n) {
            std::printf("%s: still waiting after 1000 turns and 1000 commits\n", what);
            return false;
        }
        most = std::max(most, n);
        const auto values = bulks(reader->finish());
        bool bad = values.size() < 2;
        for (size_t i = 0; !bad && i < values.size(); ++i) bad = values[i] != values[i % 2];
        bad = bad || (values[1] - values[0] + 10) % 10 > 1;
        if (bad && ++wrong <= 3) std::printf("  %s saw %s\n", what, values.c_str());
    }
    std::printf("%s: at most %u turns while commits overlap and both keys are written, wrong %u\n",
                what, most, wrong);
    return most <= 12 && !wrong;
}
std::unique_ptr<ExecReader> two_gets(Owners& w, KeyName a, KeyName b) {
    return std::make_unique<ExecReader>(w, std::vector<Args>{{"GET", b}, {"GET", a}});
}
bool endless_exec() { return endless("EXEC, two owners", false, two_gets); }
bool endless_one() { return endless("EXEC, one owner", true, two_gets); }
bool endless_script() {
    return endless("script, two owners", false, [](Owners& w, KeyName a, KeyName b) {
        return std::make_unique<FanoutReader>(w, Args{"EVAL_RO", kScriptReads, "2", a, b});
    });
}

struct Scenario {
    const char* name;
    bool (*run)();
};
const Scenario kScenarios[] = {
    {"exec-wait", exec_wait},
    {"group-wait", group_wait},
    {"flush-wait", flush_wait},
    {"turn", turn},
    {"order-mget", order_mget},
    {"order-exec", order_exec},
    {"order-one", order_one},
    {"order-write", order_write},
    {"order-script", order_script},
    {"whole", whole},
    {"endless-exec", endless_exec},
    {"endless-one", endless_one},
    {"endless-script", endless_script},
};
}  // namespace

int main(int argc, char** argv) {
    unsigned failed = 0, ran = 0;
    for (const auto& scenario : kScenarios) {
        if (argc == 2 && std::string_view(argv[1]) != scenario.name) continue;
        ++ran;
        std::fflush(stdout);
        const pid_t pid = fork();
        require(pid >= 0, "fork");
        if (!pid) {
            const bool passed = scenario.run();
            std::fflush(stdout);
            _exit(passed ? 0 : 1);
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "waitpid");
        const bool passed = WIFEXITED(status) && !WEXITSTATUS(status);
        failed += !passed;
        std::printf("%s %s%s\n", passed ? "PASS" : "FAIL", scenario.name,
                    WIFSIGNALED(status) ? " CRASH" : "");
    }
    require(ran, "unknown scenario");
    std::printf("%u of %u scenarios failed\n", failed, ran);
    return failed ? 1 : 0;
}
