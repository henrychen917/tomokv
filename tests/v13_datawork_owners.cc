// No listener or worker. Use the existing EXEC driver, its allocation
// counter and the actual SORT and collection handlers.
#include <cstddef>
#include <bit>
#include <map>
#include <set>
thread_local std::size_t exec1s_allocated = 0;
unsigned long dw_walk, dw_probe, dw_blind, dw_force, dw_rank;
#define TOMO_EXEC1S_ALLOCATIONS
#define main atomic_survivors_main
#include "atomic_survivors_unit.cc"
#undef main
#undef TOMO_EXEC1S_ALLOCATIONS

namespace {
unsigned checks, failures;
void check(bool ok, const char* label) {
    ++checks;
    failures += !ok;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", label);
}
using Args = std::vector<std::string>;
#if TOMO_STRICT_BUILD
// The atomic survivor's dispatcher intentionally tears down its stores
// after each decision. Keep the strict expiry watermark alive across
// commands and drive rejected reads through the production retry queue.
void drain(Server& server) {
    for (unsigned i = 0; i < server.nshards(); ++i)
        server.shard(i).store().atomic_sweep(UINT64_MAX, UINT64_MAX, UINT32_MAX);
}

std::string drive(Server& server, Client& client, Args args, uint64_t lookups = UINT64_MAX,
                  bool change_weight = false) {
    Request r(std::move(args));
    MultiExecState* state = nullptr;
    const auto action = multi_handle_io(server, client, r.op, 0, state);
    if (action == MultiIoAction::LocalDone) return r.reply();
    require(action == MultiIoAction::Dispatch && state, "strict dispatch");
    auto* carrier = client.rob().acquire();
    require(carrier != nullptr, "strict carrier");
    carrier->spec = r.op.spec;
    ScatterArenaPool cuts;
    bool changed = false;
    for (;;) {
        const auto before = server.sort_deref_lookups();
        state->exec_op_id = 0;
        state->now_cut_ms = now_realtime_ms();
        const bool read = state->strict_reads != nullptr;
        if (read) {
            state->snapshot = server.atomic_snapshot();
            require(cuts.register_snapshot(server, state, 0), "strict registered cut");
        }
        for (auto& cmd : state->commands)
            if (cmd->scatter) {
                cmd->scatter->now_cut_ms = state->now_cut_ms;
                if (read) cmd->scatter->snapshot = state->snapshot;
            }
        multi_dispatch_started(client, state);
        carrier->attach_multi_state(state);
        std::vector<bool> done(state->shards.size());
        size_t remaining = done.size();
        // Each pass can advance a placement, command stage or join.
        const auto bound = (state->commands.size() + 1) * (MultiCommand::kXshardStages + 1) *
                           (state->shards.size() + 1);
        for (size_t pass = 0; remaining && pass < bound; ++pass) {
            for (unsigned i = 0; i < done.size(); ++i) {
                if (done[i]) continue;
                const int id = state->shards[i];
                const auto result = multi_execute_task(server, multi_make_task(&client, 0, id, state),
                    server.shard(id), server.worker_of_shard(id), 0, nullptr);
                // A real conflicting writer between waves must reject the
                // mixed strict read. Only a new attempt may pick a new row.
                if (change_weight && !changed) {
                    auto* scatter = state->commands.front()->scatter;
                    require(scatter && scatter->sort_deref, "strict SORT scatter");
                    if (scatter->sort_deref->wave == SortDerefWave::Projection) {
                        require(read && !state->attempt, "first attempt in projection");
                        require(local(server, {"SET", "w:0", "0"}) == "+OK\r\n", "weight write");
                        changed = true;
                    }
                }
                if (!multi_task_retry(result)) {
                    done[i] = true;
                    --remaining;
                }
            }
        }
        require(!remaining, "strict owner progress");
        if (lookups != UINT64_MAX) {
            const auto actual = server.sort_deref_lookups() - before;
            std::printf("strict attempt=%u lookups=%lu rejected=%d\n",
                        state->attempt, actual, int(state->doomed));
            require(actual == lookups, "page lookups on every strict attempt");
        }
        carrier->detach_scatter_state();
        if (read) cuts.unregister_snapshot(server, state, 0);
        if (!state->doomed) break;
        require(read && state->strict_collect_failed.load() &&
                    state->attempt < order::kReadCollectAttempts, "bounded strict rejection");
        auto* node = server.multi_retry_lane(0).head.exchange(nullptr);
        require(node == &state->retry && !node->next, "single rejected read");
        auto* next = multi_rebuild_attempt(*state);
        require(next, "strict rebuild");
        destroy_multi_state(state);
        state = next;
    }
    if (change_weight)
        require(changed && state->attempt, "strict weight change forced a fresh projection");
    set_state_reply(*state, r.op);
    if (state->reset_watch) {
        client.next_watch_generation();
        client.clear_watch_dirty();
    }
    drain(server);
    destroy_multi_state(state);
    return r.reply();
}
#else
void drain(Server& server) { release_records(server); }
std::string drive(Server& server, Client& client, Args args, uint64_t lookups = UINT64_MAX) {
    const auto before = server.sort_deref_lookups();
    auto reply = multi_io(server, client, std::move(args));
    if (lookups != UINT64_MAX)
        require(server.sort_deref_lookups() - before == lookups, "R.C15 exact page work");
    return reply;
}
#endif

std::string exec(Server& server, std::initializer_list<Args> commands,
                 uint64_t lookups = UINT64_MAX) {
    Client client{-1};
    client.set_id(87);
    require(drive(server, client, {"MULTI"}) == "+OK\r\n", "MULTI");
    for (const auto& args : commands)
        require(drive(server, client, args) == "+QUEUED\r\n", "queue child");
    return drive(server, client, {"EXEC"}, lookups);
}

void reset_work() {
    dw_walk = dw_probe = dw_blind = dw_force = dw_rank = exec1s_allocated = 0;
}

void work(const char* name) {
    std::printf("%s visits=%lu probes=%lu blind=%lu ranks=%lu new_bytes=%zu\n",
                name, dw_walk, dw_probe, dw_blind, dw_rank, exec1s_allocated);
}

// RANDOMKEY asks one shard, drawn by the published counts, so every key has the same chance and no
// table is walked. A shard without a key sends the request on, also to one whose count still says
// zero, and the answer is nil only after all of them.
std::string random_draw(Server& server, unsigned& asked, unsigned& turns) {
    Request r({"RANDOMKEY"});
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    require(xshard_prepare(server, r.op, pool, 0, 37, dispatch) == ScatterPrepare::Ready,
            "RANDOMKEY plan");
    auto& state = *dispatch.state;
    state.now_cut_ms = now_realtime_ms();
    require(state.nsub == 1 && state.snapshot_registered, "one shard, at a registered cut");
    Client client{-1};
    client.set_id(37);
    std::string key;
    asked = turns = 0;
    do {
        ++asked;
        const int32_t sid = state.groups[0].shard;
        auto& sh = server.shard(sid);
        for (unsigned turn = 1; xshard_execute(Task{&client, 0, sid, &state}, sh, r.op,
                                               server.worker_of_shard(sid)) !=
                                ScatterTaskResult::Complete; ++turn) {
            require(turn <= sh.store().capacity(), "RANDOMKEY bounded progress");
            ++turns;
        }
        if (state.groups[0].aux->randomkey.seen) key = state.groups[0].aux->randomkey.key;
    } while (randomkey_next(state));
    r.op.detach_scatter_state();
    xshard_destroy(&state, pool, 0);
    pool.reap_deferred();
    return key;
}

// Every arrival order of three owners in the count and fallback stages.
// The published weight can name an empty shard or miss the only live one.
void random_stages() {
    unsigned orders = 0;
    Request request({"RANDOMKEY"});
    for (bool writing : {false, true})
        for (unsigned chosen = 0; chosen < 3; ++chosen)
            for (unsigned live = 0; live < 8; ++live) {
                std::array<unsigned, 3> first{0, 1, 2};
                do {
                    std::array<unsigned, 3> last{0, 1, 2};
                    do {
                        ShardGroup groups[3];
                        GroupAux aux[3];
                        ScatterState state{};
                        state.kind = Kind::RandomKey;
                        state.multi_child = true;
                        state.groups = groups;
                        state.nsub = 3;
                        for (unsigned i = 0; i < 3; ++i) groups[i].shard = i;
                        if (!writing) state.selected = chosen;
                        state.pending = writing ? 3 : 1;
                        unsigned probed = 0;
                        for (unsigned stage = 0;; ++stage) {
                            require(stage < MultiCommand::kXshardStages, "bounded child stages");
                            const bool counts = writing && !stage;
                            const bool fallback = stage > unsigned(writing);
                            std::array<uint64_t, 4> mask{};
                            xshard_multi_child_capture_groups(state, mask);
                            const auto active = unsigned(mask[0]);
                            require(active == (counts ? 7u : fallback ? 7u ^ (1u << chosen)
                                                                      : 1u << chosen),
                                    "exact membership of each stage");
                            unsigned left = std::popcount(active);
                            MultiChildFinish result = MultiChildFinish::Waiting;
                            for (auto i : fallback ? last : first) {
                                if (!(active & (1u << i))) continue;
                                if (counts) {
                                    groups[i].random_weight = i == chosen;
                                } else {
                                    require(!(probed & (1u << i)), "no owner probed twice");
                                    probed |= 1u << i;
                                    groups[i].aux = &aux[i];
                                    aux[i].randomkey.seen = (live >> i) & 1u;
                                }
                                result = xshard_multi_child_complete(state, request.op, 0);
                                require((result == MultiChildFinish::Waiting) == bool(--left),
                                        "only the last owner advances");
                            }
                            if (result == MultiChildFinish::Final) break;
                        }
                        require(probed == (live & (1u << chosen) ? 1u << chosen : 7u),
                                "one probe on hit, all on miss");
                        ++orders;
                    } while (std::next_permutation(last.begin(), last.end()));
                } while (std::next_permutation(first.begin(), first.end()));
            }
    std::printf("RANDOMKEY EXEC stage orders=%u\n", orders);
}

void random_exec(Server& server) {
    random_stages();
    const auto a = key_on(server, 0, "draw:");
    const auto b = key_on(server, 1, "draw:");
    const auto bulk = [](const std::string& key) {
        return "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
    };
    const auto before = slices::targets[slices::Census];
    // With the clock off in this owner fixture a sparse fallback otherwise
    // takes one home per pass and exceeds the fixture's dispatch limit.
    slices::targets[slices::Census].units = server.shard(0).store().capacity();
    check(exec(server, {{"RANDOMKEY"}}) == "*1\r\n$-1\r\n", "empty RANDOMKEY in EXEC");
    check(exec(server, {{"SET", a, "v"}, {"RANDOMKEY"}, {"DEL", a}, {"RANDOMKEY"},
                        {"SET", b, "v"}, {"RANDOMKEY"}, {"DEL", b}}) ==
              "*7\r\n+OK\r\n" + bulk(a) + ":1\r\n$-1\r\n+OK\r\n" + bulk(b) + ":1\r\n",
          "RANDOMKEY includes private writes and excludes private erases");
    check(exec(server, {{"SET", a, "v"}, {"PEXPIREAT", a, "1"}, {"SET", b, "v"},
                        {"RANDOMKEY"}, {"DEL", b}}) ==
              "*5\r\n+OK\r\n:1\r\n+OK\r\n" + bulk(b) + ":1\r\n",
          "RANDOMKEY excludes elapsed keys at the EXEC instant");
    auto info = exec(server, {{"SET", a, "v"}, {"INFO", "keyspace"}, {"DEL", a},
                              {"INFO", "keyspace"}});
    check(info.find("db0:keys=1,expires=0,") != std::string::npos &&
              info.find("db0:") == info.rfind("db0:"),
          "EXEC INFO accounts for each visible version once");
    slices::targets[slices::Census] = before;
}

void random_key(Server& server) {
    random_exec(server);
    unsigned asked, turns;
    check(random_draw(server, asked, turns).empty() && asked == server.nshards(),
          "RANDOMKEY of an empty database asks every shard");
    const auto a = key_on(server, 0, "rk:");
    require(local(server, {"SET", a, "x"}) == "+OK\r\n", "rk first");
    server.shard(0).publish_size();
    std::set<std::string> rest;
    for (auto prefix : {"a:", "b:", "c:"}) {
        rest.insert(key_on(server, 1, prefix));
        require(local(server, {"SET", key_on(server, 1, prefix), "x"}) == "+OK\r\n", "rk second");
    }
    require(local(server, {"DEL", a}, 91, true) == ":1\r\n", "rk first gone");
    // The counts still say 1 and 0. The keys are 0 and 3.
    const auto late = random_draw(server, asked, turns);
    check(rest.contains(late) && asked > 1, "RANDOMKEY goes on to a shard with a stale count");

    require(local(server, {"SET", a, "x"}) == "+OK\r\n", "rk first again");
    for (int32_t sid : {0, 1}) server.shard(sid).publish_size();
    std::map<std::string, unsigned> drawn;
    bool one = true;
    for (unsigned i = 0; i < 4000; ++i) {
        ++drawn[random_draw(server, asked, turns)];
        one &= asked == 1;
    }
    bool even = drawn.size() == 4;
    for (const auto& [key, times] : drawn) {
        std::printf("%s %u\n", key.c_str(), times);
        even &= times > 850 && times < 1150;  // 5.5 standard deviations
    }
    check(one && even, "RANDOMKEY gives each of 1 and 3 keys on two shards the same chance");

    // A table in use answers from a random slot: no walk, whatever its size.
    std::vector<std::string> many;
    for (unsigned i = 0; many.size() < 20000; ++i) {
        auto key = "many:" + std::to_string(i);
        if (sid(server, key) != 2) continue;
        require(local(server, {"SET", key, "x"}) == "+OK\r\n", "rk many");
        many.push_back(std::move(key));
    }
    server.shard(2).publish_size();
    unsigned walked = 0;
    for (unsigned i = 0; i < 4000; ++i) {
        (void)random_draw(server, asked, turns);
        walked += turns != 0;
    }
    std::printf("RANDOMKEY walks=%u of 4000\n", walked);
    check(walked < 40, "RANDOMKEY does not walk a table in use");
    for (const auto& key : rest)
        require(local(server, {"DEL", key}, 91, true) == ":1\r\n", "cleanup");
    require(local(server, {"DEL", a}, 91, true) == ":1\r\n", "cleanup");
    // Leave only the populated shard. Give a census one home per turn. It
    // cannot finish in the fixture's owner-turn bound, but a slot draw can.
    for (int32_t sid : {0, 1}) server.shard(sid).publish_size();
    const auto saved = slices::targets[slices::Census];
    slices::targets[slices::Census].units = 1;
    check(exec(server, {{"RANDOMKEY"}}).find("\r\nmany:") != std::string::npos,
          "EXEC samples the populated shard without a census");
    slices::targets[slices::Census] = saved;
    for (const auto& key : many)
        require(local(server, {"DEL", key}, 91, true) == ":1\r\n", "cleanup");
    for (int32_t sid : {0, 1, 2}) server.shard(sid).publish_size();
}

void hash_exec(Server& server) {
    // The same update must cost the same at both populations. Use an
    // existing field, a new field and an unrelated witnessed WATCH abort.
    for (unsigned count : {1000u, 1000000u}) {
        const auto key = key_on(server, count == 1000 ? 0 : 1, "dw-h:");
        for (unsigned i = 0; i < count; ++i)
            require(local(server, {"HSET", key, std::to_string(i), "old"}) == ":1\r\n", "hash seed");
        require(local(server, {"PEXPIREAT", key, "4000000000000"}) == ":1\r\n", "hash TTL");
        for (bool insert : {false, true}) {
            auto& store = server.shard(count == 1000 ? 0 : 1).store();
            while (store.reclaim_due()) require(store.reclaim_step(), "retire preceding version");
            std::string field = insert ? "fresh" : "0";
            reset_work();
            const auto result = exec(server, {{"HSET", key, field, "new"}});
            work(insert ? "E.E02 insert" : "E.E02 update");
            check(dw_walk == 0 && dw_probe && exec1s_allocated < count * sizeof(std::string) &&
                      result == (insert ? "*1\r\n:1\r\n" : "*1\r\n:0\r\n") &&
                      local(server, {"HGET", key, field}) == "$3\r\nnew\r\n" &&
                      local(server, {"HGET", key, "1"}) == "$3\r\nold\r\n" &&
                      local(server, {"PEXPIRETIME", key}) == ":4000000000000\r\n",
                  "E.E02 changed-field work, value and deadline");
        }
        {
            auto& store = server.shard(count == 1000 ? 0 : 1).store();
            while (store.reclaim_due()) require(store.reclaim_step(), "retire preceding version");
            reset_work();
            auto result = exec(server, {{"HSET", key, "1", "x", "a", "2", "1", "y", "b", "3"}});
            work("batched EXEC HSET");
            check(dw_walk == 0 && dw_probe && exec1s_allocated < count * sizeof(std::string) &&
                      result == "*1\r\n:2\r\n" &&
                      local(server, {"HMGET", key, "a", "1", "b", "2"}) ==
                      "*4\r\n$1\r\n2\r\n$1\r\ny\r\n$1\r\n3\r\n$3\r\nold\r\n" &&
                      local(server, {"PEXPIRETIME", key}) == ":4000000000000\r\n",
                  "batched EXEC HSET preserves untouched fields, last duplicate and deadline");
            while (store.reclaim_due()) require(store.reclaim_step(), "retire batch predecessor");
            check(local(server, {"HINCRBY", key, "b", "1"}) == ":4\r\n" &&
                      local(server, {"HGET", key, "1"}) == "$1\r\ny\r\n",
                  "fold batch on next write");
        }
        Client watcher{-1};
        watcher.set_id(999);
        require(drive(server, watcher, {"WATCH", key}) == "+OK\r\n", "WATCH");
        require(drive(server, watcher, {"MULTI"}) == "+OK\r\n", "MULTI");
        require(drive(server, watcher, {"HSET", key, "0", "bad"}) == "+QUEUED\r\n", "queue");
        require(local(server, {"HSET", key, "1", "other"}) == ":0\r\n", "invalidate");
        check(drive(server, watcher, {"EXEC"}) == "*-1\r\n" &&
                  local(server, {"HGET", key, "0"}) == "$3\r\nnew\r\n", "E.E02 abort");
    }
}

// Delay record retirement across the decision. Read the same field at
// both cuts, then fold the new row through scan, delete and expiry.
void hash_views(Server& server) {
    auto& shard = server.shard(4);
    auto& store = shard.store();
    const auto key = key_on(server, 4, "dw-version:");
    const auto hash = FlatStore::hash_key(slice(key));
    const std::string field(shard.type_limits().hash.max_value + 1, 'x');
    require(local(server, {"HSET", key, field, "old"}) == ":1\r\n", "expanded seed");
    auto* original = store.find_resident(hash, slice(key));
    KvObj* candidate = nullptr;
    fail_new_after = 0;
    const bool prepared = hash_exec_clone(shard, original, candidate);
    fail_new_after = -1;
    check(allocation_failed && !prepared && !candidate &&
              local(server, {"HGET", key, field}) == "$3\r\nold\r\n", "E.E02 clone OOM");
    const uint64_t before = server.atomic_snapshot();
    Client client{-1};
    client.set_id(88);
    require(drive(server, client, {"MULTI"}) == "+OK\r\n", "version MULTI");
    require(drive(server, client, {"HSET", key, field, "new"}) == "+QUEUED\r\n", "version queue");
    Request request({"EXEC"});
    MultiExecState* state = nullptr;
    require(multi_handle_io(server, client, request.op, 0, state) == MultiIoAction::Dispatch &&
                state && state->shards.size() == 1, "version dispatch");
    state->now_cut_ms = now_realtime_ms();
    initialize_multi_owner_record_refs(*state);
    multi_dispatch_started(client, state);
    auto* carrier = client.rob().acquire();
    require(carrier != nullptr, "version carrier");
    carrier->spec = request.op.spec;
    const auto result = multi_execute_task(server, multi_make_task(&client, 0, 4, state),
                                          shard, server.worker_of_shard(4), 0, nullptr);
    require(!multi_task_retry(result), "version decision");
    const auto after = state->decision.epoch.load();
    auto* prior = store.atomic_resolve(hash, slice(key), before);
    auto* current = store.atomic_resolve(hash, slice(key), after);
    Slice first, second;
    check(after > before && store.atomic_has_record(hash, slice(key)) && prior != current &&
              hash_field_value_ro(prior, slice(field), first) && first == Slice("old") &&
              hash_field_value_ro(current, slice(field), second) && second == Slice("new"),
          "E.E02 both sides of the commit cut");
    set_state_reply(*state, request.op);
    drain(server);
    destroy_multi_state(state);
    require(exec(server, {{"HSET", key, "extra", "row"}}) == "*1\r\n:1\r\n", "delta insert");
    const auto scan = local(server, {"HSCAN", key, "0", "COUNT", "10000"});
    const auto rows = local(server, {"HGETALL", key});
    check(scan.starts_with("*2\r\n$1\r\n0\r\n*4\r\n") && rows.starts_with("*4\r\n") &&
              scan.find("extra\r\n$3\r\nrow") != std::string::npos &&
              rows.find("extra\r\n$3\r\nrow") != std::string::npos &&
              scan.find(field + "\r\n$3\r\nnew") != std::string::npos, "E.E02 scan and walk");
    check(local(server, {"HDEL", key, "extra"}) == ":1\r\n" &&
              exec(server, {{"HSET", key, field, "yes"}}) == "*1\r\n:0\r\n" &&
              local(server, {"HPEXPIREAT", key, "4000000000000", "FIELDS", "1", field}) ==
                  "*1\r\n:1\r\n" &&
              local(server, {"HPEXPIRETIME", key, "FIELDS", "1", field}) ==
                  "*1\r\n:4000000000000\r\n" &&
              exec(server, {{"HSET", key, field, "end"}}) == "*1\r\n:0\r\n" &&
              local(server, {"HPEXPIRETIME", key, "FIELDS", "1", field}) == "*1\r\n:-1\r\n",
          "E.E02 delete, install and clear field TTL");
}

void projection(Server& server) {
    const auto src = key_on(server, 0, "dw-l:");
    const auto dst = key_on(server, 1, "dw-d:");
    constexpr unsigned rows = 64, patterns = 16;
    for (unsigned i = 0; i < rows; ++i) {
        const auto id = std::to_string(i);
        require(local(server, {"RPUSH", src, id}).front() == ':', "list");
        require(local(server, {"SET", "w:" + id, std::to_string(rows-i)}) == "+OK\r\n", "weight");
    }
    require(local(server, {"HSET", "h:63", "f", "ok"}) == ":1\r\n", "winner");
    for (bool by : {false, true}) {
        for (bool empty : {false, true}) {
            Args args{"SORT_RO", src, "BY", by ? "w:*" : "nosort", "LIMIT",
                      by ? "0" : "63", empty ? "0" : "1", "GET", "#", "GET", "h:*->f"};
            std::string expected = "*1\r\n*" + std::to_string(patterns+2) + "\r\n$2\r\n63\r\n$2\r\nok\r\n";
            for (unsigned p = 0; p < patterns; ++p) {
                args.insert(args.end(), {"GET", "missing" + std::to_string(p) + ":*"});
                expected += "$-1\r\n";
            }
            const auto before = server.sort_deref_lookups();
            reset_work();
            auto result = exec(server, {args}, (by ? rows : 0) + (empty ? 0 : patterns+1));
            work("R.C15");
            const auto seen = server.sort_deref_lookups() - before;
            std::printf("BY=%d empty=%d lookups=%lu\n", by, empty, seen);
            if (result != (empty ? "*1\r\n*0\r\n" : expected))
                std::fprintf(stderr, "unexpected SORT reply (%zu bytes) %s\n", result.size(), result.c_str());
            check(result == (empty ? "*1\r\n*0\r\n" : expected), "R.C15 page lookups and nil positions");
        }
    }
    require(local(server, {"SET", dst, "keep"}) == "+OK\r\n", "sentinel");
    require(local(server, {"SET", "w:1", "bad"}) == "+OK\r\n", "bad weight");
    const auto before = server.sort_deref_lookups();
    auto error = exec(server, {{"SORT", src, "BY", "w:*", "GET", "h:*->f", "LIMIT", "0", "1",
                                "STORE", dst}, {"GET", dst}});
    check(error == "*2\r\n-ERR One or more scores can't be converted into double\r\n$4\r\nkeep\r\n" &&
              server.sort_deref_lookups() - before == rows, "R.C15 refuse STORE before projection");
    require(local(server, {"SET", "w:1", "99"}) == "+OK\r\n", "good weight");
    auto stored = exec(server, {{"SORT", src, "BY", "w:*", "GET", "#", "GET", "h:*->f", "GET",
                                 "gone:*", "LIMIT", "0", "1", "STORE", dst},
                                {"LRANGE", dst, "0", "-1"}});
    check(stored == "*2\r\n:3\r\n*3\r\n$2\r\n63\r\n$2\r\nok\r\n$0\r\n\r\n",
          "R.C15 cross-owner STORE and same EXEC read");
#if TOMO_STRICT_BUILD
    Client reader{-1};
    reader.set_id(89);
    require(drive(server, reader, {"MULTI"}) == "+OK\r\n", "strict MULTI");
    require(drive(server, reader, {"SORT_RO", src, "BY", "w:*", "GET", "#", "GET", "h:*->f",
                                    "LIMIT", "0", "1"}) == "+QUEUED\r\n", "strict queue");
    check(drive(server, reader, {"EXEC"}, rows + 1, true) == "*1\r\n*2\r\n$1\r\n0\r\n$-1\r\n",
          "R.C15 strict weight conflict discards first projection");
#endif
}

void geo_points(Server& server) {
    const auto key = key_on(server, 2, "dw-g:");
    unsigned seeded = 0;
    for (unsigned n : {512u, 8192u}) {
        for (; seeded < n; ++seeded)
            require(local(server, {"ZADD", key, "0", std::to_string(seeded)}) == ":1\r\n", "geo seed");
        require(local(server, {"PEXPIREAT", key, "4000000000000"}) == ":1\r\n", "geo TTL");
        for (const auto* verb : {"GEOPOS", "GEOHASH", "GEODIST", "GEOADD"}) {
            Args args{verb, key, "1", "absent"};
            if (args[0] == "GEOADD") args = {verb, key, "XX", "CH", "1", "2", "1"};
            reset_work();
            auto reply = local(server, args);
            work(verb);
            bool wire = args[0] == "GEOADD" ? reply == ":1\r\n" :
                        args[0] == "GEODIST" ? reply == "$-1\r\n" :
                        reply.starts_with("*2\r\n") && reply.ends_with("-1\r\n");
            check(wire && dw_walk == 0 && dw_probe && dw_probe < n &&
                      exec1s_allocated < n * sizeof(double), "R.C23 indexed hit and miss or update");
        }
        check(local(server, {"GEOADD", key, "NX", "CH", "3", "4", "1"}) == ":0\r\n" &&
              local(server, {"GEOADD", key, "XX", "CH", "3", "4", "absent"}) == ":0\r\n" &&
              local(server, {"GEOADD", key, "CH", "3", "4", "1", "5", "6", "1"}) == ":2\r\n" &&
              local(server, {"PEXPIRETIME", key}) == ":4000000000000\r\n" &&
              local(server, {"ZCARD", key}) == ":" + std::to_string(n) + "\r\n", "R.C23 NX XX duplicates TTL");
    }
    auto& store = server.shard(2).store();
    // What is unlinked and waits for its destruction goes before a write is refused: no part of the limit.
    const auto limit = store.memory_use().data();
    require(store.configure_maxmemory(true, limit, MaxmemoryPolicy::NoEviction, 1), "GEO limit");
    reset_work();
    const auto updated = local(server, {"GEOADD", key, "XX", "CH", "2", "1", "1"});
    const auto refused = local(server, {"GEOADD", key, "5", "6", "new"});
    check(updated == ":1\r\n" && refused.starts_with("-OOM") &&
              store.accounted_bytes() <= limit && !dw_walk &&
              local(server, {"ZSCORE", key, "new"}) == "$-1\r\n" &&
              local(server, {"PEXPIRETIME", key}) == ":4000000000000\r\n",
          "R.C23 finite update and rejected insertion");

}

void sparse(Server& server) {
    const auto key = key_on(server, 3, "dw-z:");
    constexpr unsigned initial = 4096;
    for (unsigned i = 0; i < initial; ++i)
        require(local(server, {"ZADD", key, std::to_string(i), std::to_string(i)}) == ":1\r\n", "sparse seed");
    unsigned live = initial;
    for (unsigned left : {9u, 1u}) {
        require(local(server, {"ZREMRANGEBYRANK", key, std::to_string(left), "-1"}) ==
                    ":" + std::to_string(live-left) + "\r\n", "sparse erase");
        live = left;
        for (int count : {0, -8, 2}) {
            Args args{"ZRANDMEMBER", key};
            if (count) args.insert(args.end(), {std::to_string(count), "WITHSCORES"});
            reset_work();
            dw_force = initial;
            auto bytes = local(server, args);
            work("R.C31");
            const unsigned draws = count < 0 ? -count : count ? std::min(live, unsigned(count)) : 1;
            bool ok = dw_blind <= draws * std::bit_width(live) && dw_rank <= draws;
            if (count <= 0) ok &= dw_rank == draws && dw_blind > 0;
            if (count) ok &= bytes.starts_with("*" + std::to_string(2*draws) + "\r\n");
            std::set<unsigned> selected;
            for (unsigned i=0; i<draws; ++i) {
                auto pos = bytes.find("$1\r\n");
                if (pos == std::string::npos) { ok = false; break; }
                bytes.erase(0, pos);
                const auto value = bytes.at(4) - '0';
                ok &= unsigned(value) < live && (count <= 0 || selected.insert(value).second);
                if (count) ok &= bytes.substr(0, 7) == bytes.substr(7, 7);
                bytes.erase(0, count ? 14 : 7);
            }
            check(ok && bytes.empty(), "R.C31 bounded forced misses, ranks, scores and distinctness");
            dw_force = 0;
        }
        const auto scan = local(server, {"ZSCAN", key, "0", "COUNT", std::to_string(initial * 4)});
        check(scan.starts_with("*2\r\n$1\r\n0\r\n*" + std::to_string(2*live) + "\r\n"), "R.C31 ZSCAN");
    }
}
} // namespace

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
#if TOMO_STRICT_BUILD
    cfg.strict_order = true;
#endif
    cfg.shards = 16;
    cfg.databases = kSingleDatabase ? 1 : 16;
    cfg.key_lb = cfg.client_lb = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "owners");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    const std::string focus = argc > 1 ? argv[1] : "";
    if (focus.empty() || focus == "random") random_key(server);
    if (focus.empty() || focus == "hash") hash_exec(server);
    if (focus.empty() || focus == "views") hash_views(server);
    if (focus.empty() || focus == "sort") projection(server);
    if (focus.empty() || focus == "geo") geo_points(server);
    if (focus.empty() || focus == "sparse") sparse(server);
    command_bind_server(nullptr);
    std::printf("%u/%u passed\n", checks - failures, checks);
    return !checks || failures != 0;
}
