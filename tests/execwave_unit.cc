// Serverless production helpers and bounded EXEC witness; no worker or socket.
#define TOMO_EXECSETUP_MAIN execsetup_fixture_main
#include "execsetup_unit.cc"
#undef TOMO_EXECSETUP_MAIN

int main(int argc, char** argv) {
    require(command_registry_init(false), "wave registry");
    Config cfg;
    cfg.databases = 1; cfg.shards = 16;
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.thread_mode = argc > 1 && std::string_view(argv[1]) == "2s"
                         ? ThreadMode::Split : ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0; cfg.save.clear();
    if (argc == 4) cfg.atomic = std::strtoul(argv[3], nullptr, 10);
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "wave topology");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "wave ACL");
    if (argc >= 3) {
        const std::string regression = argv[2];
        if (regression.starts_with("txnorder_")) txnorder_checks(server, regression);
        else if (regression == "txn_help") txn_help(server);
        else if (regression == "txn_intents") txn_intents(server);
        else if (regression == "watch_cycle") watch_cycle(server);
        else if (regression == "write_latest") write_latest(server);
        else if (regression == "rename_overlay") rename(server, false);
        else if (regression == "watch_parent") rename(server, true);
        else require(false, "known existing transaction regression");
        release_records(server);
        std::printf("PASS %s atomic=%d\n", regression.c_str(), cfg.atomic);
        return 0;
    }
    require(alignof(MultiParticipantSlot) == 64 && sizeof(MultiParticipantSlot) % 64 == 0,
            "participant slot layout contract");
    MultiExecState state;
    state.server = &server;
    for (unsigned i = 0; i < server.nshards(); ++i) state.shards.push_back(i);
    allocate_participant_state(state, server.nshards());
    require(server.txn_counter(TxnCounter::ExecWaveSlots) == server.nshards(), "slot allocation evidence");
    for (unsigned i = 0; i < server.nshards(); ++i) {
        auto address = reinterpret_cast<uintptr_t>(&state.participants[i]);
        require(address % 64 == 0, "aligned participant slot");
        if (i) require(address / 64 != reinterpret_cast<uintptr_t>(&state.participants[i-1]) / 64,
                       "participants never share a cache line");
        state.shard_cursors[i] = i + 1;
        require(state.participants[i].cursor == i + 1, "projection addresses slot");
    }
    std::printf("participant bytes=%zu alignment=%zu; owner refs bytes=%zu\n",
                sizeof(MultiParticipantSlot), alignof(MultiParticipantSlot), sizeof(MultiOwnerRecordRefs));
    if (cfg.thread_mode == ThreadMode::Fused) {
        const uint32_t caller = server.worker_of_shard(0);
        bool owners[kMaxThreads] = {};
        unsigned remote = 0;
        for (auto sid : state.shards) {
            auto owner = server.worker_of_shard(sid);
            if (owner != caller && !owners[owner]) ++remote;
            owners[owner] = true;
            fused_owner_bells[owner].runnable.store(false);
        }
        require(remote > 0, "remote participant exists");
        multi_ring_participants(state, caller, false);
        require(server.txn_counter(TxnCounter::ExecWaveBells) == 0, "no ring before barrier opens");
        // A bounded waiting-participant model: the release event must make every
        // remote owner runnable without another unrelated command arriving.
        multi_ring_participants(state, caller, true, MultiWaveBell::Placement);
        for (unsigned owner = 0; owner < server.nthreads(); ++owner)
            if (owners[owner] && owner != caller)
                require(fused_owner_bells[owner].runnable.load(), "barrier wakes waiting participant");
        require(!fused_owner_bells[caller].runnable.load(), "caller is already running");
        require(server.txn_counter(TxnCounter::ExecWaveBells) == remote, "one store per remote owner");
        multi_ring_participants(state, caller);
        require(server.txn_counter(TxnCounter::ExecWaveBells) == remote, "already rung bells are skipped");
        require(server.txn_counter(TxnCounter::ExecWaveBellSkips) > 0, "skip evidence");
        std::printf("wave bells=%llu skips=%llu legacy stores per event=%zu\n",
            (unsigned long long)server.txn_counter(TxnCounter::ExecWaveBells),
            (unsigned long long)server.txn_counter(TxnCounter::ExecWaveBellSkips), state.shards.size());
        uint32_t target = server.worker_of_shard(1);
        require(target != caller, "distinct command owner");
        std::vector<int32_t> affected;
        for (auto sid : state.shards) {
            const auto owner = server.worker_of_shard(sid);
            fused_owner_bells[owner].runnable.store(false);
            if (owner == target) affected.push_back(sid);
        }
        const auto scoped_before = server.txn_counter(TxnCounter::ExecWaveBells);
        multi_ring_participants(state, caller, true, MultiWaveBell::General, &affected);
        require(server.txn_counter(TxnCounter::ExecWaveBells) == scoped_before + 1,
                "shared command rings only its affected owner once");
        for (uint32_t owner = 0; owner < server.nthreads(); ++owner)
            if (owners[owner])
                require(fused_owner_bells[owner].runnable.load() == (owner == target),
                        "unrelated command participants are not rung");
    }
    Client client(-1); client.set_id(900009);
    std::vector<std::unique_ptr<Request>> requests;
    requests.push_back(std::make_unique<Request>(std::vector<std::string>{"MULTI"}));
    for (unsigned i = 0; i < 8; ++i)
        requests.push_back(std::make_unique<Request>(std::vector<std::string>{"SET", key_on(server, i, "execwave:"), "value"}));
    requests.push_back(std::make_unique<Request>(std::vector<std::string>{"EXEC"}));
    for (unsigned mask : {5u}) {
        const auto bells_before = server.txn_counter(TxnCounter::ExecWaveBells);
        transaction(server, client, requests, true);
        const auto bells = server.txn_counter(TxnCounter::ExecWaveBells) - bells_before;
        if (cfg.thread_mode == ThreadMode::Fused && (mask & 1)) {
            // This fixed shape has eight participants, eight one-participant
            // commands, eight arrival events, one placement and one decision.
            constexpr unsigned legacy_stores = (8 + 8 + 2) * 8;
            require(bells > 0 && bells < legacy_stores, "actual EXEC rings fewer bells");
            std::printf("8-SET mask=%u bells=%llu legacy stores=%u\n", mask,
                        (unsigned long long)bells, legacy_stores);
        } else require(bells == 0, "off/split leaves wave store counter unchanged");
    }
    for (unsigned mask : {5u}) {
        const auto key = key_on(server, 0, "wave-replace:");
        const auto before = server.txn_counter(TxnCounter::ExecWaveBlindSets);
        auto replace = [&](std::vector<std::string> args, const std::string& expected) {
            Client c(-1); c.set_id(910000 + mask);
            require(multi_io(server, c, {"MULTI"}) == "+OK\r\n", "begin replacing transaction");
            require(multi_io(server, c, std::move(args)) == "+QUEUED\r\n", "queue replacing write");
            require(multi_io(server, c, {"EXEC"}) == expected, "replacing EXEC reply");
        };
        require(local(server, {"SET", key, "old"}) == "+OK\r\n", "seed string");
        replace({"SET", key, "new"}, "*1\r\n+OK\r\n");
        require(local(server, {"GET", key}) == "$3\r\nnew\r\n", "string replaced");
        require(local(server, {"DEL", key}) == ":1\r\n", "clear string");
        require(local(server, {"RPUSH", key, "one", "two"}) == ":2\r\n", "seed list");
        replace({"SET", key, "42"}, "*1\r\n+OK\r\n");
        require(local(server, {"GET", key}) == "$2\r\n42\r\n", "list replaced by integer string");
        require(local(server, {"SET", key, "old", "PX", "60000"}) == "+OK\r\n", "seed TTL");
        replace({"SET", key, "new"}, "*1\r\n+OK\r\n");
        require(local(server, {"PTTL", key}) == ":-1\r\n", "SET clears TTL");
        for (const auto& seed : {
                std::vector<std::string>{"HSET", key, "field", "value"},
                std::vector<std::string>{"SADD", key, "member"},
                std::vector<std::string>{"ZADD", key, "1", "member"},
                std::vector<std::string>{"XADD", key, "1-0", "field", "value"},
                std::vector<std::string>{"PFADD", key, "member"}}) {
            require(local(server, {"DEL", key}) == ":1\r\n", "clear predecessor type");
            require(!local(server, seed).starts_with("-"), "seed other predecessor type");
            replace({"SET", key, "new"}, "*1\r\n+OK\r\n");
            require(local(server, {"GET", key}) == "$3\r\nnew\r\n", "other type replaced");
        }
        const auto after = server.txn_counter(TxnCounter::ExecWaveBlindSets);
        require(after - before == ((mask & 4) ? 8u : 0u), "blind SET mechanism evidence");
        replace({"SET", key, "bad", "NX"}, "*1\r\n$-1\r\n");
        replace({"SET", key, "next", "GET"}, "*1\r\n$3\r\nnew\r\n");
        require(server.txn_counter(TxnCounter::ExecWaveBlindSets) == after, "NX and GET retain clone path");
        auto& store = server.shard(0).store();
        require(store.configure_maxmemory(true, 1 << 25, MaxmemoryPolicy::NoEviction, 5), "arm admission fallback");
        replace({"SET", key, "budgeted"}, "*1\r\n+OK\r\n");
        require(server.txn_counter(TxnCounter::ExecWaveBlindSets) == after, "maxmemory retains old admission path");
        require(store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5), "disarm admission fallback");
    }
    const auto info = local(server, {"INFO", "stats"});
    for (const auto* counter : {"exec_wave_slots:", "exec_wave_bells:",
                                "exec_wave_bell_skips:", "exec_wave_blind_sets:"})
        require(info.find(counter) != std::string::npos, "INFO exposes wave counters");
    std::puts("PASS execwave production mask 5");
}
