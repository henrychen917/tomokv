// How the claim lists of an EXEC are built: claims compared, allocations, and the lists themselves.
// Counts, not times. The file also builds on the sources from before the index.
#include <cstddef>
struct AllocationCount {
    size_t count = 0, bytes = 0;
    void operator+=(size_t n) { ++count; bytes += n; }
};
thread_local AllocationCount exec1s_allocated;
#define TOMO_EXEC1S_ALLOCATIONS
#define main claim_index_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
using Command = std::vector<std::string>;

// The rule the lists must follow, spelled with the plain scan: first use decides the place, the
// strongest use decides the mode.
std::vector<std::vector<TxnClaim>> plain(const MultiExecState& state) {
    std::vector<std::vector<TxnClaim>> lists(state.claims.size());
    for (const auto& command : state.commands) {
        const auto* child = command->scatter;
        const bool writes =
            (command->queued.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) ||
            (child && child->atomic_group);
        const auto mode = writes ? TxnClaimMode::Write : TxnClaimMode::Read;
        for (size_t i = 0; i < command->key_args.size(); ++i)
            txn_add_arena_claim(lists[state.slot(command->key_shards[i])],
                                command->op->arg(command->key_args[i]), mode);
        for (uint32_t i = 0; child && i < child->key_count; ++i)
            txn_add_arena_claim(lists[state.slot(child->keys[i].shard)],
                                command->op->arg(child->keys[i].arg), mode);
        if (command->queued.verb == MultiVerb::V_scan)
            for (int32_t sid : command->participants)
                txn_add_arena_claim(lists[state.slot(sid)], {}, TxnClaimMode::Read, true);
    }
    return lists;
}

bool linear = true;  // judged at the end, so that a run on the old sources still prints every size

std::string run(Server& s, Client& c, const std::vector<Command>& commands, size_t keys,
                const char* what) {
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n", "MULTI");
    for (const auto& command : commands)
        require(multi_io(s, c, command) == "+QUEUED\r\n", "queued");
    Request exec({"EXEC"});
    MultiExecState* state = nullptr;
    exec1s_allocated = {};
    const auto before = registry_visits.load();
    require(multi_handle_io(s, c, exec.op, 0, state) == MultiIoAction::Dispatch && state, "EXEC");
    const auto compared = registry_visits.load() - before;
    const auto allocated = exec1s_allocated;
    std::printf("%s keys=%zu comparisons=%llu allocations=%zu bytes=%zu\n", what, keys,
                (unsigned long long)compared, allocated.count, allocated.bytes);
    // Two searches per key, each a short scan or one found claim.
    linear &= compared <= 8 * keys;
    const auto expected = plain(*state);
    for (size_t slot = 0; slot < expected.size(); ++slot) {
        const auto& claims = state->claims[slot];
        require(claims.size() == expected[slot].size(), "one claim per key");
        for (size_t i = 0; i < claims.size(); ++i)
            require(claims[i].key == expected[slot][i].key && claims[i].hash == expected[slot][i].hash &&
                        claims[i].mode == expected[slot][i].mode,
                    "claims in the order and mode of the plain scan");
    }
    for (const auto& key : state->write_keys) require(key.claim_finalizes, "written keys are claimed");
    // The rest of multi_io, whose staging half ran above.
    state->now_cut_ms = now_realtime_ms();
    for (auto& command : state->commands)
        if (command->scatter) command->scatter->now_cut_ms = state->now_cut_ms;
    initialize_multi_owner_record_refs(*state);
    multi_dispatch_started(c, state);
    auto* carrier = c.rob().acquire();
    require(carrier, "carrier");
    carrier->spec = exec.op.spec;
    std::vector<int32_t> left(state->shards.begin(), state->shards.end());
    for (unsigned pass = 0; !left.empty() && pass < 1000; ++pass)
        std::erase_if(left, [&](int32_t sid) {
            return !multi_task_retry(multi_execute_task(s, multi_make_task(&c, 0, sid, state),
                                                        s.shard(sid), s.worker_of_shard(sid), 0,
                                                        nullptr));
        });
    require(left.empty(), "owner turns finish");
    set_state_reply(*state, exec.op);
    release_records(s);
    destroy_multi_state(state);
    return exec.reply();
}
}

int main() {
    require(command_registry_init(false), "command registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 16;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "sixteen shards");
    g_hash_seed = 20261222;  // the same shards on every run, so that two builds can be compared
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "default ACL");
    uint64_t digest = 14695981039346656037ull;
    const auto note = [&](const std::string& reply) {
        for (unsigned char ch : reply) digest = (digest ^ ch) * 1099511628211ull;
    };
    for (size_t n : {1, 2, 8, 64, 5000, 40000}) {
        std::vector<Command> commands;
        for (size_t i = 0; i < n; ++i) commands.push_back({"SET", "claim:" + std::to_string(i), "v"});
        Client c(-1);
        for (const char* what : {"cold", "warm"}) {
            const auto reply = run(server, c, commands, n, what);
            require(reply.starts_with("*" + std::to_string(n) + "\r\n+OK\r\n"), "reply");
            note(reply);
        }
    }
    // Repeats, reads that become writes, two-key children, and whole-shard claims between them.
    std::vector<Command> mixed;
    for (size_t i = 0; i < 600; ++i) {
        const auto key = "mixed:" + std::to_string(i % 200), other = "mixed:" + std::to_string(i % 77);
        mixed.push_back({"GET", key});
        if (i % 3 == 0) mixed.push_back({"SET", other, std::to_string(i)});
        if (i % 50 == 0) mixed.push_back({"MSET", key, "a", other, "b"});
        if (i % 100 == 0) mixed.push_back({"SCAN", "0", "COUNT", "1"});
    }
    Client c(-1);
    note(run(server, c, mixed, mixed.size(), "mixed"));
    std::printf("reply digest %016llx\n", (unsigned long long)digest);
    require(linear, "comparisons grow with the keys, not with their square");
    std::puts("PASS claim index");
}
