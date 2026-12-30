// Deterministic owner phases; no server, worker, socket or ring is started.
#define main atomhot_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include <execinfo.h>
#include <csignal>

namespace {
void cancellation(Server& server, bool expect_skip) {
    const auto a = key_on(server, 0, "atomhot-a"), b = key_on(server, 1, "atomhot-b");
    auto& store = server.shard(0).store();
    ScatterRun run(server, {"MSET", a, "new", b, "new"});
    for (uint32_t i = 0; i < run.state->nsub; ++i) {
        const int shard = run.state->groups[i].shard;
        require(xshard_execute(Task{&run.client, 0, shard, run.state}, server.shard(shard),
                               run.request.op, server.worker_of_shard(shard)) ==
                    ScatterTaskResult::Complete, "MSET installs pending records");
    }
    require(store.atomic_pending_entries() != 0, "MSET pending witness");
    require(store.atomic_cancel_targets() == 0, "ordinary MSET contributes no scatter targets");
    const auto skipped = store.atomic_cancel_walks_skipped();
    const auto taken = store.atomic_cancel_walks_taken();
    for (unsigned i = 0; i < 8; ++i)
        cancel_applied_scripts(store, FlatStore::hash_key(slice(a)), slice(a), run.state);
    if (expect_skip)
        require(store.atomic_cancel_walks_skipped() == skipped + 8 &&
                store.atomic_cancel_walks_taken() == taken, "MSET stream skips all walks");
    else
        require(store.atomic_cancel_walks_taken() == taken + 8,
                "always-walk semantic control really visits");
    // A plain writer still needs the group visitor. Do not cancel this fixture's group;
    // assert the same admission predicate used by the production call instead.
    require(store.atomic_cancel_walk_needed(false), "plain writers retain group arbitration");

}

void exec_record(Server& server) {
    const auto a = key_on(server, 0, "atomhot-exec-a"), b = key_on(server, 1, "atomhot-exec-b");
    MultiExecState parent;
    parent.server = &server;
    parent.decision.owner = &parent;
    ScatterRun run(server, {"MSET", a, "new", b, "new"});
    run.state->multi_child = true;
    run.state->multi_parent = &parent;
    for (uint32_t i = 0; i < run.state->nsub; ++i) {
        const int shard = run.state->groups[i].shard;
        require(xshard_execute(Task{&run.client, 0, shard, run.state}, server.shard(shard),
                               run.request.op, server.worker_of_shard(shard)) ==
                    ScatterTaskResult::Complete, "EXEC child installed");
    }
    auto& store = server.shard(0).store();
    ScatterState writer{};
    const auto ticket = server.atomic_commit_reserve();
    parent.decision.epoch.store(ticket);
    cancel_applied_scripts(store, FlatStore::hash_key(slice(a)), slice(a), &writer);
    require(run.state->epoch.load() == ticket, "EXEC visitor helps decided parent into child");
    require(store.atomic_cancel_targets() == 1, "EXEC child is counted");
    server.atomic_commit_publish();
    const auto source = server.worker_of_shard(0);
    const auto destination = server.worker_of_shard(1);
    require(source != destination && server.reserve_shard_capacity(destination, 1) &&
            server.transfer_shard_quiesced(0, source, destination), "pending shard moved");
    require(&server.shard(0).store() == &store && store.atomic_cancel_targets() == 1,
            "owner transfer retains census with store");
    require(server.reserve_shard_capacity(source, 1) &&
            server.transfer_shard_quiesced(0, destination, source), "pending shard returned");
    // The other child owner is also decided before shutdown collapse.
    run.state->epoch.store(ticket);
}

void plain_record(Server& server) {
    FlatStore store(64);
    MultiExecState parent;
    parent.server = &server;
    parent.decision.owner = &parent;
    std::atomic<uint32_t> refs{1};
    const Slice key("atomhot-plain", 13);
    const auto hash = FlatStore::hash_key(key);
    void* record = nullptr;
    require(store.atomic_prepare_transaction(key, hash, 91, &parent.decision.epoch,
                &refs, &parent.decision.aborted, nullptr, record), "plain EXEC entry prepared");
    KvObj* value = nullptr;
    store.atomic_install_transaction(hash, key, record, value);
    require(store.atomic_cancel_targets() == 1, "plain EXEC install counted");
    parent.decision.epoch.store(kAtomicCancelledEpoch);
    parent.decision.aborted.store(true);
    require(store.atomic_promote_key(hash, key, UINT64_MAX, UINT64_MAX), "plain EXEC abort collapsed");
    require(!store.atomic_cancel_targets() && !refs.load(), "plain EXEC cleanup counted");
}

void intents(Server& server) {
    FlatStore store(64);
    MultiExecState parent;
    parent.server = &server;
    parent.decision.owner = &parent;
    const Slice key("intent", 6);
    const uint64_t hash = FlatStore::hash_key(key);
    UnitRef ref;
    ref.epoch = &parent.decision.epoch;
    ref.aborted = &parent.decision.aborted;
    ref.unit = &parent;
    require(store.atomic_unit_pin(ref, hash, key, false) == 1, "transaction intent installed");
    require(store.atomic_cancel_targets() == 1, "transaction intent counted");
    require(store.atomic_unit_pin(ref, hash, key, false) == 0 &&
            store.atomic_cancel_targets() == 1, "duplicate intent not double counted");
    parent.decision.epoch.store(kAtomicCancelledEpoch);
    parent.decision.aborted.store(true);
    store.atomic_cleanup_unit_intents();
    require(store.atomic_cancel_targets() == 0, "decided transaction intent removed");
}

void lifetime(Server& server) {
    ScatterArenaPool pool;
    constexpr unsigned n = 97;
    ScatterState* states[n];
    for (unsigned i = 0; i < n; ++i) {
        void* memory = nullptr;
        require(posix_memalign(&memory, alignof(ScatterState), sizeof(ScatterState)) == 0,
                "aligned state allocation");
        states[i] = new (memory) ScatterState{};
        states[i]->server = &server;
        states[i]->owner_io = 0;
        states[i]->pooled = false;
        if (i & 1) states[i]->watch_refs.store(1);
        else states[i]->record_refs.store(1);
        xshard_destroy(states[i], pool, 0);
    }
    require(pool.deferred_waiting() == n, "all referenced states deferred");
    for (unsigned pass = 0; pass < 4; ++pass) {
        require(pool.reap_deferred() == 0, "no state destroyed before last reference");
        require(pool.deferred_last_examined() == (pass ? 1 : n) && pool.deferred_waiting() == n,
                "F3 examines one per retirement plus one, capped by queue depth");
    }
    // Release only one state late, behind the rotating cursor, then find it.
    states[60]->record_refs.store(0, std::memory_order_release);
    unsigned destroyed = 0;
    for (unsigned pass = 0; pass < 4; ++pass) {
        destroyed += pool.reap_deferred(32);
        require(pool.deferred_last_examined() <= 32, "mixed ready/blocked work bounded");
    }
    require(destroyed == 1 && pool.deferred_waiting() == n - 1,
            "rotating cursor reaches late-ready state only");
    for (unsigned i = 0; i < n; ++i) {
        if (i == 60) continue;
        states[i]->record_refs.store(0, std::memory_order_release);
        states[i]->watch_refs.store(0, std::memory_order_release);
    }
    for (unsigned pass = 0; pass < 4; ++pass) {
        destroyed += pool.reap_deferred(32);
        require(pool.deferred_last_examined() <= 32, "ready passes bounded");
    }
    require(destroyed == n && !pool.deferred_waiting(), "all late references eventually reclaimed");
    const auto& stats = server.thread(0).atomic_admission_state();
    require(stats.deferred_examined_max == n && stats.deferred_waiting_hwm == n,
            "INFO counters witness bounded passes and high water");
    const auto info = local(server, {"INFO", "STATS"});
    require(info.find("atomic_deferred_examined_max:97\r\n") != std::string::npos &&
            info.find("atomic_deferred_waiting_hwm:97\r\n") != std::string::npos &&
            info.find("atomic_cancel_walks_skipped:") != std::string::npos &&
            info.find("atomic_cancel_walks_taken:") != std::string::npos,
            "INFO exposes mechanism counters");
}
}
int main(int argc, char** argv) {
    std::signal(SIGABRT, [](int) {
        void* frames[24];
        backtrace_symbols_fd(frames, backtrace(frames, 24), 2);
        std::_Exit(134);
    });
    require(command_registry_init(false), "commands");
    Config cfg;
    cfg.atomic = 1;
    cfg.databases = 1;
    cfg.shards = 16;


    cfg.key_lb = cfg.client_lb = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless owner setup");
    bool notify_pending[kMaxThreads] = {};
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        server.bind_owner_notify_pending(tid, &notify_pending[tid]);
    command_bind_server(&server);
    if (argc == 2 && std::string(argv[1]) == "lifetime") lifetime(server);
    else {
        std::fprintf(stderr, "atomhot: cancellation(server);\n");
        cancellation(server, !(argc == 2 && std::string(argv[1]) == "semantics"));
        std::fprintf(stderr, "atomhot: exec_record(server);\n");
        exec_record(server);
        std::fprintf(stderr, "atomhot: plain_record(server);\n");
        plain_record(server);
        std::fprintf(stderr, "atomhot: intents(server);\n");
        intents(server);
        std::fprintf(stderr, "atomhot: txn_help(server);\n");
        txn_help(server);
        std::fprintf(stderr, "atomhot: txn_intents(server);\n");
        txn_intents(server);
        release_records(server);
        for (unsigned i = 0; i < server.nshards(); ++i)
            require(!server.shard(i).store().atomic_cancel_targets(), "shutdown census drained");
    }
    std::puts("PASS atomhot");
}
