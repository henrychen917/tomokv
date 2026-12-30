#pragma once
// Include after the atomic_survivors owner fixture. Step the actual published
// tasks so a pause cannot skip admission, expiry stamping or cut registration.
namespace {
// IO 0, which all units of a process belong to. Its one pool publishes the lowest cut that any of
// them holds. The owners' inboxes are shared too, so a task goes to the unit that it belongs to.
struct UnitIo {
    ScatterArenaPool pool;
    std::unordered_map<Client*, std::vector<Task>*> units;
    uint64_t connections = 7000;  // one for each unit: a connection always sees its own writes
    void open(Client& client, std::vector<Task>& tasks) {
        client.set_id(++connections);
        units[&client] = &tasks;
    }
    void deliver(Server& server) {
        for (unsigned i = 0; i < server.nthreads(); ++i)
            server.thread(i).drain_tasks_unmasked([&](const Task& task) {
                const auto unit = units.find(task.client);
                require(unit != units.end() && task.op_id == 0, "a task of an open unit");
                unit->second->push_back(task);
            });
    }
};
UnitIo& unit_io() {
    static UnitIo io;
    return io;
}
struct PublishedExec {
    Server& server;
    Client client{-1};
    ScatterArenaPool& pool = unit_io().pool;
    Request request{{"EXEC"}};
    MultiExecState* state = nullptr;
    std::vector<Task> tasks;
    std::vector<bool> done;

    PublishedExec(Server& s, const std::vector<std::vector<std::string>>& commands,
                  const std::string& watched = {}) : server(s) {
        unit_io().open(client, tasks);
        if (!watched.empty())
            require(multi_io(server, client, {"WATCH", watched}) == "+OK\r\n", "WATCH");
        require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "begin EXEC");
        for (const auto& args : commands)
            require(multi_io(server, client, args) == "+QUEUED\r\n", "queue EXEC child");
        auto* carrier = client.rob().acquire();
        require(carrier, "reserve ROB slot");
        carrier->spec = request.op.spec;
        require(multi_handle_io(server, client, request.op, 0, state) == MultiIoAction::Dispatch &&
                    state, "prepare EXEC");
        bool touched[kMaxThreads] = {};
        uint32_t list[kMaxThreads], count = 0;
        auto publish = [&] { client.rob().publish(); };
        require(multi_dispatch_attempt<false>(server, server.thread(0), pool, client, *carrier,
                    state, 0, touched, list, count, publish), "publish EXEC");
        unit_io().deliver(server);
        require(tasks.size() == state->shards.size() && !tasks.empty(), "all fragments posted");
        done.resize(tasks.size());
    }

    // One owner's visit to its fragment.
    void visit(size_t i) {
        if (done[i]) return;
        const auto& task = tasks[i];
        const auto result = multi_execute_task(server, task, server.shard(task.shard),
                                               server.worker_of_shard(task.shard), 0, nullptr);
        done[i] = !multi_task_retry(result);
    }
    void step() {
        for (size_t i = 0; i < tasks.size(); ++i) visit(i);
    }

    // Owners finish every fragment. The reply is still unretired, as behind an
    // older slot or a client that does not read.
    void complete() {
        state->debug_fanout_deadline = 0;
        for (size_t pass = 0; pass <= state->commands.size() * MultiCommand::kXshardStages +
                                         tasks.size(); ++pass) {
            if (std::find(done.begin(), done.end(), false) == done.end()) break;
            step();
        }
        require(std::find(done.begin(), done.end(), false) == done.end(), "all fragments joined");
    }

    // `release` drops every shard's versions the way a shutdown does. Not beside another open
    // unit: then this object has to stay until tidy(), because versions still name its state.
    std::string finish(bool release = true) {
        complete();
        set_state_reply(*state, request.op);
        if (state->snapshot_registered) pool.unregister_snapshot(server, state, 0);
        client.rob().at(0).attach_multi_state(nullptr);
        if (release) {
            release_records(server);
            destroy_multi_state(state);
            state = nullptr;
        }
        return request.reply();
    }
    ~PublishedExec() {
        unit_io().units.erase(&client);
        if (!state) return;
        require(multi_records_done(*state), "an EXEC outlives its versions");
        destroy_multi_state(state);
    }
};

// The owners' own cleanup. False: something still holds on to a version, or to a key.
bool tidy(Server& server) {
    bool clean = true;
    for (unsigned i = 0; i < server.nshards(); ++i) {
        auto& shard = server.shard(i);
        for (int pass = 0; pass < 8 && shard.store().atomic_has_records(); ++pass)
            xshard_cleanup_shard(server, shard, UINT32_MAX);
        clean &= !shard.store().atomic_has_records();
    }
    return clean;
}

// A cross-owner command outside EXEC, wave by wave through its owner steps.
struct Fanout {
    Server& s;
    Client client{-1};
    const std::vector<std::string> words;
    Op& op;  // slot 0 of the client, where a queued commit looks for it
    ScatterArenaPool& pool = unit_io().pool;
    Ring ring;
    ScatterState* state = nullptr;
    std::vector<Task> waiting;
    bool final = false;

    Fanout(Server& server, std::vector<std::string> args)
        : s(server), words(std::move(args)), op(*client.rob().acquire()) {
        unit_io().open(client, waiting);
        for (const auto& word : words) require(op.push_arg(slice(word)), "argument");
        op.spec = command_lookup(op.arg(0));
        ScatterDispatch dispatch;
        require(xshard_prepare(s, op, pool, 0, client.id(), dispatch, false, &client) ==
                    ScatterPrepare::Ready, "prepare fan-out");
        state = dispatch.state;
        for (uint32_t i = 0; i < state->nsub; ++i)
            waiting.push_back(Task{&client, 0, state->groups[i].shard, state});
        op.attach_scatter_state(state);
        if (state->atomic_group) client.atomic_group_started();
    }
    ~Fanout() { unit_io().units.erase(&client); }
    // There is no executor rotation in this driver. Finish the continuation of a paused
    // gather before joining its owner, or the last owner's answer before retirement.
    static void finish_slices() {
        std::unique_ptr<LongRequest> request(std::exchange(long_yield_hook.request, nullptr));
        require(request && request->work, "paused fan-out left work");
        run_to_end(request->first, std::move(request->work));
    }
    void collect() {
        // Both FLUSH and a script that must take claims come back via
        // their IO. All steps in this driver run on the same thread.
        // Never consume a different unit's retry.
        auto& head = s.multi_retry_lane(0).head;
        if (auto* node = head.load(); node && node->unit == state) {
            require(waiting.empty() && state->group_attempt() &&
                        node == &state->group_attempt()->retry, "completed wave handed to IO");
            head.store(node->next);
            node->next = nullptr;
            if (state->kind == Kind::Script) {
                script_escalate_redispatch<false>(s, s.thread(0), ring, pool, *state);
                state = op.scatter_state();  // redispatch replaced the old attempt
                require(state && state->script_phase == ScriptPhase::Place, "script takes claims");
            } else {
                require(state->kind == Kind::Flush && state->phase == 2 &&
                            flush_redispatch<false>(s, s.thread(0), ring, *state), "FLUSH phase two");
            }
        }
        unit_io().deliver(s);
    }
    // One owner's visit to its fragment. `after` sees it if it completed.
    template <class After>
    void visit(const Task& task, After&& after) {
        auto& shard = s.shard(task.shard);
        auto& owner = s.thread(s.worker_of_shard(task.shard));
        const auto phase = state->script_phase;
        const auto result = xshard_execute(task, shard, op, owner.id());
        if (result == ScatterTaskResult::Paused) {
            finish_slices();
        } else if (result != ScatterTaskResult::Complete) {
            waiting.push_back(task);
            return;
        }
        after(task, phase);
        const auto finish = xshard_complete(s, owner, ring, task, op);
        if (finish == ScatterFinish::Paused) finish_slices();
        final |= finish == ScatterFinish::Final || finish == ScatterFinish::Paused;
        if (finish != ScatterFinish::CommitQueued) return;
        xshard_queue_commit(s, owner, task);
        xshard_flush_commits(s, owner, ring, &final, [](void* done, Client*) {
            *static_cast<bool*>(done) = true;
        });
    }
    // One of the waiting fragments, if there is any.
    template <class After>
    void one(size_t which, After&& after) {
        collect();
        if (waiting.empty()) return;
        const auto at = waiting.begin() + which % waiting.size();
        const Task task = *at;
        waiting.erase(at);
        visit(task, after);
    }
    // Every waiting fragment once.
    template <class After>
    void wave(After&& after) {
        collect();
        std::vector<Task> now;
        now.swap(waiting);
        for (const Task& task : now) visit(task, after);
    }
    template <class After>
    void run(After&& after) {
        for (int n = 0; n < 64 && !final; ++n) wave(after);
        require(final, "fan-out completed");
    }
    // Let this shard's fragment run before the others.
    void first(int shard) {
        std::stable_partition(waiting.begin(), waiting.end(),
                              [&](const Task& task) { return task.shard == shard; });
    }
    std::string retire(bool release = true) {
        xshard_retire(s, s.thread(0), ring, client, op, pool, 0, nullptr, nullptr, nullptr);
        if (release) release_records(s);
        pool.reap_deferred();
        return std::string(op.reply.data(), op.reply.size());
    }
};
}
