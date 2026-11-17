// Bounded allocation witness: real IO preparation and owner phases, no workers or sockets.
#include <cstddef>
struct AllocationCount {
    size_t count = 0, bytes = 0;
    void operator+=(size_t n) { ++count; bytes += n; }
};
thread_local AllocationCount exec1s_allocated;
#define TOMO_EXEC1S_ALLOCATIONS
#define main atomic_survivors_fixture_main
#include "tests/atomic_survivors_unit.cc"
#undef main
namespace {
struct Counts { AllocationCount io, owners; };
Counts transaction(Server& server, Client& client, std::vector<std::unique_ptr<Request>>& requests,
                   bool consume_owner_bells = false) {
    Counts result;
    exec1s_allocated = {};
    MultiExecState* state = nullptr;
    for (auto& pointer : requests) {
        auto& request = *pointer;
        request.op.reset();
        for (const auto& arg : request.args) require(request.op.push_arg(slice(arg)), "request args");
        request.op.spec = command_lookup(request.op.arg(0));
        const auto action = multi_handle_io(server, client, request.op, 0, state);
        require(action == (request.args[0] == "EXEC" ? MultiIoAction::Dispatch : MultiIoAction::LocalDone), "production MULTI path");
    }
    require(state, "EXEC state");
    state->now_cut_ms = now_realtime_ms();
    initialize_multi_owner_record_refs(*state);
    multi_dispatch_started(client, state);
    auto* carrier = client.rob().acquire();
    require(carrier, "carrier");
    carrier->spec = requests.back()->op.spec;
    result.io = exec1s_allocated;
    exec1s_allocated = {};
    std::vector<bool> done(state->shards.size(), false);
    unsigned remaining = done.size();
    for (unsigned pass = 0; remaining && pass < 1000; ++pass)
        for (unsigned i = 0; i < done.size(); ++i) {
            if (done[i]) continue;
            auto sid = state->shards[i];
            if (consume_owner_bells && server.thread_mode() == ThreadMode::Fused)
                fused_owner_bells[server.worker_of_shard(sid)].runnable.store(false);
            auto outcome = multi_execute_task(server, multi_make_task(&client, 0, sid, state), server.shard(sid), server.worker_of_shard(sid), 0, nullptr);
            if (!multi_task_retry(outcome)) { done[i] = true; --remaining; }
        }
    require(!remaining && state->decision.epoch.load() != kAtomicCancelledEpoch, "transaction committed");
    release_records(server);
    result.owners = exec1s_allocated;
    exec1s_allocated = {};
    set_state_reply(*state, requests.back()->op);
    require(requests.back()->reply() == "*8\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n", "EXEC reply");
    destroy_multi_state(state);
    result.io.count += exec1s_allocated.count;
    result.io.bytes += exec1s_allocated.bytes;
    carrier->state.store(OpState::Done);
    client.rob().drain([](Op&) {});
    return result;
}
}
void cold_arena_growth() {
    Request request({"PING"});
    auto arena = std::make_shared<MultiArgArena>();
    MultiQueuedCommand queued;
    MultiArgs first;
    const auto before = exec1s_allocated;
    for (unsigned i = 0; i < 64; ++i) {
        require(queued_copy(request.op, queued, arena), "cold arena append");
        if (!i) first = queued.argv;
    }
    const size_t allocations = exec1s_allocated.count - before.count;
    std::printf("cold arena 64 records allocations=%zu\n", allocations);
    // Two vectors, each growing at sizes 1,2,4,8,16,32,64: at most 14 new calls.
    require(allocations <= 14, "cold arena growth is amortized, at most 14 allocations");
    require(first[0] == "PING" && queued.argv[0] == "PING" && queued.argv.first == 63 && arena->ranges.back().offset == 252, "offset records survive arena relocation");
}
void watch_finalize_no_allocation(Server& server) {
    Client watcher(-1); watcher.set_id(900010);
    const std::string key(256, 'w');
    const auto bytes = Slice(key);
    auto& shard = server.shard(sid(server, key));
    require(shard.watch_add(bytes, &watcher, watcher.watch_generation()), "long WATCH installed");
    std::atomic<uint64_t> epoch{0};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{0};
    auto name = TxnKeyName::borrowed(bytes, FlatStore::hash_key(bytes));
    Shard::WatchReservation reservation{&refs, &epoch, &aborted, &refs, nullptr, 0, true, false};
    require(shard.watch_append_reservation(name, reservation), "long WATCH reservation");
    epoch.store(1);
    const auto probes = server.txn_counter(TxnCounter::SetupKeyProbes);
    allocation_failed = false;
    fail_new_after = 0;
    bool ready = false;
    try {
        ready = shard.watch_finalize_reservation(name);
    } catch (const std::bad_alloc&) {
        // A deciding owner must not allocate here. Preserve the failure as an
        // assertion, so the control proves this without an intentional core.
    }
    fail_new_after = -1;
    require(ready && !allocation_failed && refs.load() == 0 && watcher.watch_dirty(), "WATCH finalization uses owned map key without allocation");
    require(server.txn_counter(TxnCounter::SetupKeyProbes) > probes, "WATCH owned-key probe witnessed");
    shard.watch_remove(bytes, &watcher, watcher.watch_generation());
}
void lifetime_checks(Server& server) {
    Client client(-1); client.set_id(900009);
    const std::string key = key_on(server, 0, "execsetup-lifetime:");
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI for DISCARD");
    require(multi_io(server, client, {"SET", key, std::string(8192, 'd')}) == "+QUEUED\r\n", "large queued arena");
    require(multi_io(server, client, {"DISCARD"}) == "+OK\r\n", "DISCARD");
    require(client.multi_session()->queue.empty(), "DISCARD releases queued references");
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI for queue error");
    require(multi_io(server, client, {"SET", key, "ignored"}) == "+QUEUED\r\n", "queued before error");
    multi_mark_queue_error(client);
    require(multi_io(server, client, {"EXEC"}).starts_with("-EXECABORT"), "queue-error EXEC");
    require(local(server, {"GET", key}) == "$-1\r\n", "queue-error value absent");
    require(multi_io(server, client, {"MULTI"}) == "+OK\r\n", "MULTI for retained generation");
    require(multi_io(server, client, {"SET", key, std::string(8192, 'x')}) == "+QUEUED\r\n", "large generation queued");
    Request exec({"EXEC"});
    MultiExecState* previous = nullptr;
    require(multi_handle_io(server, client, exec.op, 0, previous) == MultiIoAction::Dispatch, "retained generation EXEC");
    auto* replacement = multi_rebuild_attempt(*previous);
    require(replacement && replacement->attempt == 1, "production wound rebuild");
    const auto* arena = replacement->commands[0]->queued.argv.arena.get();
    require(arena == previous->commands[0]->queued.argv.arena.get(), "wound shares immutable generation");
    multi_dispatch_started(client, previous);
    client.mark_closing();
    require(!multi_prepare_close(server, client, 0), "disconnect after dispatch before decision");
    multi_session_destroy(client.multi_session());
    client.set_multi_session(nullptr);
    // Cancelled unpublished replacement and dispatched predecessor are now the
    // only storage owners. Drive a bounded owner cancellation before reclaiming.
    previous->decision.aborted.store(true);
    previous->decision.epoch.store(kAtomicCancelledEpoch);
    previous->now_cut_ms = now_realtime_ms();
    auto* carrier = client.rob().acquire();
    carrier->spec = exec.op.spec;
    for (unsigned pass = 0; previous->tasks_pending.load() && pass < 32; ++pass)
        for (auto sid : previous->shards)
            multi_execute_task(server, multi_make_task(&client, 0, sid, previous), server.shard(sid), server.worker_of_shard(sid), 0, nullptr);
    require(!previous->tasks_pending.load(), "disconnected owner tasks drained");
    release_records(server);
    require(replacement->commands[0]->op->arg(2).sv() == std::string(8192, 'x'), "replacement bytes survive disconnect");
    server.multi_retry_lane(0).head.store(nullptr);
    destroy_multi_state(previous);
    require(replacement->commands[0]->op->arg(2).sv() == std::string(8192, 'x'), "replacement bytes survive predecessor reclamation");
    multi_abandon_unpublished(replacement);
}
#ifndef TOMO_EXECSETUP_MAIN
#define TOMO_EXECSETUP_MAIN main
#endif
int TOMO_EXECSETUP_MAIN(int argc, char** argv) {
    {
        const std::string one = "collision-one", two = "collision-two";
        auto a = TxnKeyName::borrowed(Slice(one), 0);
        auto b = TxnKeyName::borrowed(Slice(two), 0);
        auto empty = TxnKeyName::borrowed(Slice("", 0), 0);
        std::unordered_map<TxnKeyName, unsigned, TxnKeyHash> keys;
        keys.emplace(a, 1); keys.emplace(b, 2); keys.emplace(empty, 3); keys.emplace(TxnKeyName{}, 4);
        require(keys.size() == 4 && keys.at(a) == 1 && keys.at(b) == 2 && keys.at(empty) == 3 && keys.at(TxnKeyName{}) == 4, "hash collision, empty key and wildcard identities");
        if constexpr (!kSingleDatabase) {
            auto foreign = TxnKeyName::borrowed(Slice(one.data(), one.size(), 1), 0);
            keys.emplace(foreign, 5);
            require(keys.size() == 5 && keys.at(foreign) == 5 && keys.at(a) == 1, "namespace remains in identity");
        }
    }
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1; cfg.shards = 16; cfg.thread_mode = ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0; cfg.save.clear();
    // This fixture reads replies from op.reply. Its arena-growth case stores 8,192-byte values,
    // which the default zc-min (8192 since lane zcmin) would send by reference, leaving only the
    // header there. The unit's subject is the EXEC argument arena, so borrowing is off here.
    cfg.zc_min = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "topology");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    if (argc == 2 && std::string_view(argv[1]) == "watch-only") {
        watch_finalize_no_allocation(server);
        std::puts("PASS execsetup WATCH finalization without allocation");
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "arena-only") {
        cold_arena_growth();
        return 0;
    }
    require(argc == 1, "allocation witness, watch-only or arena-only");
    {
        Request request({"SET", "moved-key", "value"});
        MultiQueuedCommand queued;
        require(queued_copy(request.op, queued), "copy queued arguments");
        auto copied = queued;
        auto moved = std::move(queued);
        require(queued.argv.empty() && copied.argv[1] == "moved-key" && moved.argv[2] == "value", "copied generation and empty moved-from record");
    }
    Client client(-1); client.set_id(900008);
    std::vector<std::unique_ptr<Request>> requests;
    requests.reserve(10);
    requests.push_back(std::make_unique<Request>(std::vector<std::string>{"MULTI"}));
    for (unsigned i = 0; i < 8; ++i)
        requests.push_back(std::make_unique<Request>(std::vector<std::string>{"SET", key_on(server, i, "execsetup-long-key:"), std::string(256, 'v')}));
    requests.push_back(std::make_unique<Request>(std::vector<std::string>{"EXEC"}));
    transaction(server, client, requests); // warm persistent store and harness storage
    auto counts = transaction(server, client, requests);
    std::printf("8-SET IO allocations=%zu bytes=%zu owners allocations=%zu bytes=%zu total=%zu\n", counts.io.count, counts.io.bytes, counts.owners.count, counts.owners.bytes, counts.io.count + counts.owners.count);
    require(counts.io.count + counts.owners.count <= 60, "at least 70 percent fewer allocations than baseline 201");
#ifndef TOMO_EXECSETUP_NO_REUSE
    require(server.txn_counter(TxnCounter::SetupArenaReuses) && server.txn_counter(TxnCounter::SetupStateReuses) && server.txn_counter(TxnCounter::SetupKeyProbes), "all setup mechanisms witnessed");
#endif
    for (unsigned i = 1; i <= 8; ++i) requests[i]->args[2].assign(8192, 'x');
    transaction(server, client, requests);
    for (unsigned i = 1; i <= 8; ++i)
        require(local(server, {"GET", requests[i]->args[1]}) == "$8192\r\n" + std::string(8192, 'x') + "\r\n", "grown arena contents committed intact");
    lifetime_checks(server);
    watch_finalize_no_allocation(server);
    cold_arena_growth();
    std::puts("PASS execsetup allocation and lifetime checks");
    return 0;
}
