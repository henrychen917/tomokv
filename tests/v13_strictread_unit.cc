// Count completed owner reads of the first key, including redispatches of
// the same ROB entry. Polls, validation and continuation turns are not reads.
#define main atomic_survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest {
    static ScatterArenaPool& bind(IoLoop& loop, Server& server) {
        loop.srv_ = &server;
        loop.self_ = &server.thread(0);
        return loop.scatter_pool_;
    }
};
}

namespace {
using Args = std::vector<std::string>;

std::vector<Task> posted(Server& s) {
    std::vector<Task> tasks;
    for (unsigned i = 0; i < s.nthreads(); ++i)
        s.thread(i).drain_tasks_unmasked([&](const Task& t) { tasks.push_back(t); });
    return tasks;
}

Op& frame(Client& c, const Args& args) {
    auto* op = c.rob().acquire();
    require(op, "ROB slot");
    for (const auto& a : args) require(op->push_arg(slice(a)), "frame argument");
    op->spec = command_lookup(op->arg(0));
    require(op->spec, "registered command");
    return *op;
}

struct Writer {
    Server& s;
    std::string key;
    bool member = false;  // adds to a set instead of replacing a string
    bool pending = true;
    bool parked = false;

    void try_once() {
        Request r(member ? Args{"SADD", key, "1"} : Args{"SET", key, "1"});
        auto& owner = s.shard(sid(s, key));
        if (!multi_plain_write_ready(owner, r.op)) {
            parked = true;
            return;
        }
        require(local(s, r.args) == (member ? ":1\r\n" : "+OK\r\n"), "producer publishes");
        pending = false;
    }
    void finish() {
        if (pending) try_once();
        require(!pending, "producer released");
        require(member ? local(s, {"SISMEMBER", key, "1"}) == ":1\r\n"
                       : local(s, {"GET", key}) == "$1\r\n1\r\n", "producer's value");
    }
};

// The most collections a read may take while one write falls between its fragments: one if it
// names all its keys to the EXEC machinery and starts with its claims, two optimistic ones for
// MGET, else an optimistic one and a claimed one.
unsigned allowed(std::string_view mode) {
    return mode == "lean" || mode == "random" || mode == "script" ? 2 : 1;
}
unsigned optimistic = 0;

MultiRetryNode* handed_over(Server& s) { return s.multi_retry_lane(0).head.exchange(nullptr); }

bool script(Server& s, const std::string& a, const std::string& b) {
    Client c{-1};
    c.set_id(524);
    ScatterArenaPool pool;
    ScatterDispatch d;
    const Args args{"EVAL_RO", "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}",
                    "2", a, b};  // the op borrows these
    auto& op = frame(c, args);
    require(xshard_prepare(s, op, pool, 0, c.id(), d, false, &c) == ScatterPrepare::Ready,
            "prepare EVAL_RO with real origin");
    c.rob().publish();
    auto* state = d.state;
    op.attach_scatter_state(state);
    c.atomic_group_started();
    require(state->nsub == 2 && !state->script_hint_live, "two owners, no writer hint");
    const auto before = s.script_run_attempts();
    Writer writer{s, a};
    Ring ring;
    std::vector<Task> tasks;
    for (uint32_t i = 0; i < state->nsub; ++i)
        tasks.push_back(Task{&c, 0, state->groups[i].shard, state});
    unsigned finals = 0, collections = 0;
    const auto phases = static_cast<unsigned>(ScriptPhase::Place) + 1;
    for (unsigned step = 0; !finals && step < phases * (order::kReadCollectAttempts + 1); ++step) {
        auto work = posted(s);
        for (const auto& task : tasks) work.push_back(task);
        tasks.clear();
        for (const auto& task : work) {
            auto& shard = s.shard(task.shard);
            auto& owner = s.thread(s.worker_of_shard(task.shard));
            auto phase = state->script_phase;
            auto result = xshard_execute(task, shard, op, owner.id());
            if (result == ScatterTaskResult::Retry || result == ScatterTaskResult::Defer) {
                tasks.push_back(task);
                continue;
            }
            require(result == ScatterTaskResult::Complete, "script owner completed");
            if ((phase == ScriptPhase::Read || phase == ScriptPhase::Place) && task.shard == 0) {
                require(!state->aborted && state->images[0].present &&
                            state->images[0].type == Type::String && !state->images[0].payload.empty(),
                        "first key staged");
                optimistic += phase == ScriptPhase::Read;
                if (++collections == 1) writer.try_once();
            }
            const auto finish = xshard_complete_impl<false>(s, owner, ring, task, op);
            if (finish == ScatterFinish::Final) ++finals;
            else require(finish == ScatterFinish::Waiting, "next script phase");
        }
        if (auto* node = handed_over(s)) {
            require(node == &state->group_attempt()->retry && tasks.empty(), "this script, idle");
            script_escalate_redispatch<false>(s, s.thread(0), ring, pool, *state);
            state = op.scatter_state();
            require(state->script_phase == ScriptPhase::Place, "claimed attempt");
        }
    }
    require(finals == 1 && tasks.empty() && !state->aborted && collections, "one script result");
    const auto runs = s.script_run_attempts() - before;
    xshard_retire(s, s.thread(0), ring, c, op, pool, 0, nullptr, nullptr, nullptr);
    writer.finish();
    release_records(s);
    pool.reap_deferred();
    const std::string reply(op.reply.data(), op.reply.size());
    const auto expected = std::string("*2\r\n$1\r\n") + (writer.parked ? "0" : "1") + "\r\n$1\r\n0\r\n";
    std::printf("script collections=%u optimistic=%u runs=%lu writer_parked=%d correct=%d\n",
                collections, optimistic, runs, writer.parked, reply == expected);
    require(reply == expected, "script reply");
    return collections <= allowed("script") && optimistic <= 1;
}

// Check the real dispatch filter and its exact comparison on a false positive.
void predecessor(IoLoop& loop, Server& s, Client& c, const Args& args) {
    const auto hash = strict_hold_hash(slice(args[1]));
    std::string other;
    for (uint32_t i = 0; i < UINT16_MAX; ++i) {
        other = "collision-" + std::to_string(i);
        if (strict_lean_filter_bit(hash) == strict_lean_filter_bit(strict_hold_hash(slice(other))))
            break;
    }
    Request request(args);
    MultiSession::StrictLeanHold hold;
    strict_lean_hold_build(hold, request.op, 1);
    auto other_hash = strict_hold_hash(slice(other));
    require(strict_lean_filter_has(hold, other_hash) && other_hash != hash &&
                !strict_lean_hold_names(hold, request.op, other_hash), "real filter collision");
    Args older{"SET", args[1], "0"};
    auto& op = frame(c, older);
    op.state.store(OpState::Issued);
    c.rob().publish();
    auto& read = frame(c, args);
    require(strict_read_dispatch_entry(loop, c, read, 0) && c.strict_order_parked() &&
                c.rob().dispatch_id() == 1 && posted(s).empty(), "older write parks reader");
    require(local(s, older, c.id()) == "+OK\r\n", "older write published");
    op.state.store(OpState::Done);
    require(!strict_order_still_held(c) && !strict_older_overlap_unfinished(c, read),
            "predecessor released");
    c.set_atomic_backpressure(false);
    c.set_strict_order_parked(false);
}

bool read(Server& s, std::string_view mode, const std::string& a, const std::string& b) {
    const bool random = mode == "random";
    const bool exec = mode == "exec";
    const bool keyed = mode == "keyed";
    const bool xread = mode == "xread";  // both streams on one owner (C.C04)
    const bool strings = !random && !keyed && !xread;
    Args args = random  ? Args{"RANDOMKEY"}
                : keyed ? Args{"SUNION", a, b}
                : xread ? Args{"XREAD", "STREAMS", a, b, "0", "0"}
                        : Args{"MGET", a, b};
    auto loop = std::make_unique<IoLoop>();
    auto& pool = CoreConcurrencyTest::bind(*loop, s);
    Client client{-1};
    client.set_id(528);
    client.set_ifid_thread(0);
    client.set_in_active(true);
    Writer writer{s, a, keyed};
    if (mode == "lean") predecessor(*loop, s, client, args);
    if (random) {
        auto& shard = s.shard(0);
        auto* value = kvobj_new_string(slice(a), Slice("0"), now_realtime_ms() - 1);
        require(value && shard.store().insert(FlatStore::hash_key(slice(a)), value) ==
                    FlatStore::InsertResult::Inserted, "expired resident");
        shard.publish_size();
    }
    Args command = exec ? Args{"EXEC"} : args;
    if (exec) {
        require(multi_io(s, client, {"MULTI"}) == "+OK\r\n", "MULTI");
        require(multi_io(s, client, args) == "+QUEUED\r\n", "queue MGET");
    }
    const auto id = client.rob().dispatch_id();
    auto& op = frame(client, command);
    auto dispatch = [&](MultiExecState* state, bool first) {
        bool touched[kMaxThreads] = {};
        uint32_t list[kMaxThreads], count = 0;
        require(multi_dispatch_attempt<false>(s, s.thread(0), pool, client, op, state, id,
                    touched, list, count, [&] { if (first) client.rob().publish(); }), "dispatch");
    };
    if (exec) {
        MultiExecState* state = nullptr;
        require(multi_handle_io(s, client, op, 0, state) == MultiIoAction::Dispatch && state,
                "prepare EXEC");
        dispatch(state, true);
    } else {
        // It asks the one owner with a published key first, and all of them when that key has lapsed.
        if (random) require(strict_random_probe_pick(s, op) == 0, "the owner with a key comes first");
        require(strict_read_dispatch_entry(*loop, client, op, 0) && client.rob().dispatch_id() == id + 1,
                "real strict reader dispatch");
    }
    unsigned collections = 0;
    std::string reply;
    if (op.has_scatter_state()) {
        auto* state = op.scatter_state();
        require(mode == "lean" && state->strict_lean, "lean gather path");
        Ring ring;
        for (bool gathering = true; gathering;) {
            auto tasks = posted(s);
            require(!tasks.empty(), "lean owner posts");
            for (const auto& t : tasks) {
                auto& shard = s.shard(t.shard);
                require(xshard_execute(t, shard, op, s.worker_of_shard(t.shard)) ==
                            ScatterTaskResult::Complete, "lean owner complete");
                if (t.shard == 0 && !state->strict_lean->wave) {
                    const auto& group = *group_for(*state, t.shard);
                    require(group.filled && state->key_order[group.begin] == 0 &&
                            group.cell[0].kind != ValueKind::Nil, "first key gathered");
                    if (!collections) require(group.cell[0].kind == ValueKind::Inline &&
                        group.cell[0].small[0] == '0', "saw predecessor value");
                    ++optimistic;
                    if (++collections == 1) writer.try_once();
                }
            }
            if (strict_lean_round2<false>(s, s.thread(0), ring, *state) == StrictLeanStep::Accept) {
                assemble_final(client, op, *state, nullptr, nullptr, nullptr);
                reply.assign(op.reply.data(), op.reply.size());
                op.detach_scatter_state();
                strict_lean_reset_values(*state);
                xshard_destroy(state, pool, 0);
                gathering = false;
            } else if (auto* node = handed_over(s)) {
                require(node == &state->strict_lean->node && posted(s).empty(), "handed over, idle");
                require(strict_lean_fallback(*loop, *state), "the IO dispatches the claimed read");
                gathering = false;
            }
        }
        pool.reap_deferred();
    }
    if (op.has_multi_state()) {
        for (unsigned attempt = 0; attempt <= order::kReadCollectAttempts; ++attempt) {
            auto* state = static_cast<MultiExecState*>(op.multi_state());
            require(state && state->strict_reads, "protected or optimistic read owner path");
            auto tasks = posted(s);
            require(tasks.size() == state->shards.size() && !tasks.empty(), "real participants");
            auto& cmd = *state->commands.front();
            bool seen = false;
            // RANDOMKEY's census walks each table in slices of at least one slot.
            size_t turns = s.nshards() * MultiCommand::kXshardStages;
            for (unsigned i = 0; random && i < s.nshards(); ++i)
                turns += s.shard(i).store().capacity();
            for (size_t pass = 0; !tasks.empty() && pass <= turns; ++pass) {
                std::vector<Task> waiting;
                for (const auto& t : tasks) {
                    auto& shard = s.shard(t.shard);
                    shard.set_cached_now_ms(now_realtime_ms());
                    auto result = multi_execute_task(s, t, shard, s.worker_of_shard(t.shard), 0, nullptr);
                    if (multi_task_retry(result)) waiting.push_back(t);
                    if (seen || t.shard != 0 || !state->strict_reads[state->slot(0)].started) continue;
                    if (strings ? !cmd.values[0].present : !cmd.finished && !cmd.shard_done[0])
                        continue;
                    if (strings && !collections)
                        require(cmd.values[0].value == "0", "saw predecessor value");
                    seen = true;
                    optimistic += !strict_read_fallback(*state);
                    if (++collections == 1 && (strings || keyed)) writer.try_once();
                }
                tasks.swap(waiting);
            }
            require(tasks.empty() && seen, "actual collection and final join");
            MultiExecState* next = nullptr;
            if (state->doomed) {
                require(s.multi_retry_lane(0).head.exchange(nullptr) == &state->retry,
                        "one retry of this frame");
                state->retry.next = nullptr;
                next = multi_rebuild_attempt(*state);
                require(next, "rebuild");
            } else {
                set_state_reply(*state, op);
                reply.assign(op.reply.data(), op.reply.size());
            }
            if (state->snapshot_registered) pool.unregister_snapshot(s, state, 0);
            op.attach_multi_state(nullptr);
            destroy_multi_state(state);
            if (!next) break;
            dispatch(next, false);
        }
    }
    if (strings || keyed) writer.finish();
    release_records(s);
    std::string expected;
    if (random) {
        expected = "$-1\r\n";
    } else if (keyed) {
        expected = writer.parked ? "*1\r\n$1\r\n0\r\n" : "*2\r\n$1\r\n1\r\n$1\r\n0\r\n";
    } else if (xread) {
        expected = "*2\r\n";
        for (const auto& key : {a, b})
            expected += "*2\r\n$" + std::to_string(key.size()) + "\r\n" + key +
                        "\r\n*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$1\r\nf\r\n$1\r\n0\r\n";
    } else {
        expected = std::string(exec ? "*1\r\n" : "") + "*2\r\n$1\r\n" +
                   (writer.parked ? "0" : "1") + "\r\n$1\r\n0\r\n";
    }
    std::printf("%s collections=%u optimistic=%u writer_parked=%d correct=%d\n",
                mode.data(), collections, optimistic, writer.parked, reply == expected);
    if (reply != expected) std::printf("answered %s", reply.c_str());
    require(reply == expected, "reply matches publication order");
    require(s.atomic_read_floor() == UINT64_MAX, "read floor drained");
    return collections <= allowed(mode) && optimistic <= (mode == "lean" ? 2 : 1);
}
}

int main(int argc, char** argv) {
    require(argc == 2, "expected lean, exec, keyed, xread, random or script");
    const std::string_view mode(argv[1]);
    require(mode == "lean" || mode == "exec" || mode == "keyed" || mode == "xread" ||
                mode == "random" || mode == "script", "mode");
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 16;
    cfg.strict_order = true;
    cfg.key_lb = cfg.client_lb = 0;
    Server s;
    require(s.prepare_boot(cfg) && s.init(cfg), "strict owner state");
    command_bind_server(&s);
    std::string error;
    require(acl_initialize(s, cfg, error), "ACL");
    for (unsigned i = 0; i < s.nthreads(); ++i)
        require(s.thread(i).init_task_inbox_local_fused(), "owner inbox");
    const auto a = key_on(s, 0, "first"), b = key_on(s, mode == "xread" ? 0 : 1, "second");
    require(s.worker_of_shard(0) != s.worker_of_shard(1), "independent owners");
    s.atomic_commit_publish(s.atomic_commit_reserve());
    if (mode == "keyed" || mode == "xread") {
        for (const auto& key : {a, b})
            require(mode == "keyed" ? local(s, {"SADD", key, "0"}) == ":1\r\n"
                                    : local(s, {"XADD", key, "1-0", "f", "0"}) == "$3\r\n1-0\r\n",
                    "seed");
    } else if (mode != "random")
        require(local(s, {"SET", a, mode == "lean" ? "x" : "0"}) == "+OK\r\n" && local(s, {"SET", b, "0"}) == "+OK\r\n",
                "two-key seed");
    return (mode == "script" ? script(s, a, b) : read(s, mode, a, b)) ? 0 : 1;
}
