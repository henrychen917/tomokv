// Drive the production IO owner, ROB and local lane without sockets or worker threads.
#include "src/core/ex_loop.h"
#include "src/core/io_loop.h"

namespace tomo {
namespace {
unsigned failures;
void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "fixture failure: %s\n", what);
        std::abort();
    }
}
void expect(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what.c_str());
    failures += !ok;
}
using Window = Rob<kRobWindow>;
bool conflict(Window& r, uint64_t h) {
    return r.read_local_write_conflicts(h, read_local_command_touches_hash);
}
uint64_t hash(const std::string& s) { return FlatStore::hash_key(Slice(s)); }
void stage(Window& r, uint64_t h, bool broad = false) {
    auto* op = r.acquire_read_local();
    require(op, "write slot");
    op->hash = h;
    r.mark_current_write();
    if (!broad) r.refine_current_write_hash(h);
}
void retire(Window& r) {
    require(!r.quiesced(), "retiring a real slot");
    r.at(r.flush_id()).state.store(OpState::Done);
    require(r.drain([](Op&) {}) == 1, "retiring exactly the head");
}
void ring() {
    Window r;
    ReadLocalArmStats stats;
    r.set_read_local_arm_stats(&stats);
    require(!conflict(r, 0), "arm");
    stage(r, 0);
    r.publish();
    expect(stats.write_ring_records == 1 && conflict(r, 0), "record at publication");
    retire(r);
    expect(!conflict(r, 0), "retirement before next acquire removes the record");

    Window cold;
    stage(cold, 1);
    cold.publish();
    stage(cold, 2);  // refused before publish
    require(cold.acquire_read_local(), "first local candidate");
    expect(conflict(cold, 1) && cold.read_local_arm_fence_live(),
           "abandoning an unarmed write preserves the last published fence");
    retire(cold);
    expect(!conflict(cold, 2), "unarmed refusal extends no fence");

    stage(r, 0, true);
    r.publish();
    stage(r, 1);  // abandoned precise write
    require(r.acquire_read_local(), "reparse");
    expect(conflict(r, 2), "abandoned write keeps the older all-keys slot");
    stage(r, 1);
    r.publish();
    require(r.acquire_read_local(), "following read");
    retire(r);
    expect(conflict(r, 1) && !conflict(r, 2), "only the all-keys slot retired");
    retire(r);

    stage(r, 0, true);
    r.publish();
    const uint64_t broad = r.flush_id();
    unsigned local = 0, reads = 0, mismatches = 0;
    for (unsigned i = 0; i < 10000; ++i) {
        if (r.in_flight() == 32) retire(r);
        if (i % 2) {
            require(r.acquire_read_local(), "interleaved read");
            const bool fenced = conflict(r, UINT64_MAX);
            ++reads;
            local += !fenced;
            mismatches += fenced != (r.flush_id() == broad);
        } else {
            stage(r, i);
        }
        r.publish();
    }
    std::printf("depth=32 local=%u/%u mismatches=%u\n", local, reads, mismatches);
    expect(reads == 5000 && local * 100 > reads * 99 && !mismatches,
           "10,000 operations do not extend a broad generation");
}

std::string frame(const std::vector<std::string>& args) {
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& arg : args)
        wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    return wire;
}
}  // namespace

struct CoreConcurrencyTest {
    Server server;
    ExLoop ex;
    IoLoop io;
    Client client{-1};
    Window& r = client.rob();
    ReadLocalArmStats stats;
    std::vector<std::string> keys;
    bool rl, reorder;

    CoreConcurrencyTest(bool local, bool reordered, bool eviction = false, bool atomic = true)
        : rl(local), reorder(reordered) {
        cpu_set_t mask;
        require(!sched_getaffinity(0, sizeof(mask), &mask), "affinity");
        std::string cpus;
        unsigned n = 0;
        for (int i = 0; i < CPU_SETSIZE && n < 8; ++i) {
            if (!CPU_ISSET(i, &mask)) continue;
            if (n++) cpus += '+';
            cpus += std::to_string(i);
        }
        require(n == 8 && server.topo_.declare(cpus.c_str()) &&
                    server.placement_.build_fused(server.topo_, nullptr), "eight workers");
        Config cfg;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.read_local = local;
        cfg.reorder = reordered;
        cfg.atomic = atomic;
        cfg.key_lb = cfg.client_lb = 0;
        if (eviction) {
            cfg.maxmemory = 1ULL << 30;
            cfg.maxmemory_policy = MaxmemoryPolicy::AllKeysRandom;
        }
        cfg.save.clear();
        require(server.init(cfg), "in-memory fixture");
        command_bind_server(&server);
        ex.srv_ = io.srv_ = &server;
        ex.self_ = io.self_ = &server.thread(0);
        io.fused_executor_ = &ex;
        require(ex.self_->init_task_inbox_local_fused(), "owner inbox");
        if (rl) {
            ex.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            auto& lane = ex.read_local_impl();
            lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
            lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
            require(lane.deferred.init(&server, ex.self_), "QSBR queue");
            for (auto* sh : ex.self_->shards())
                sh->store().configure_read_local(true, *lane.deferred.sink());
            for (uint32_t i = 0; i < server.nthreads(); ++i)
                server.thread(i).publish_read_local_parked(server.read_local_epoch());
            require(!conflict(r, 0), "arm before writing");
        }
        server.bind_owner_notify_pending(0, &ex.notify_keyless_pending_);
        ex.refresh_live_config();
        ex.bind_fused_completion(nullptr, [](void*, Client*) {});
        io.refresh_notify_config();
        client.set_id(1);
        client.set_ifid_thread(0);
        client.set_wb_slot(ex.self_->assign_wb_slot(&client));
        r.set_read_local_arm_stats(&stats);
        io.mark_active(&client);
        for (unsigned i = 0; i < kNumBuckets && keys.size() < kRobWindow; ++i) {
            auto k = "k" + std::to_string(i);
            if (server.router().shard_of(hash(k)) == ex.self_->shards().front()->id())
                keys.push_back(k);
        }
        require(keys.size() == kRobWindow, "same-shard keys");
    }
    ~CoreConcurrencyTest() {
        io.active_.erase(&client);
        if (rl) {
            ex.read_local_impl().deferred.drain_shutdown();
            for (auto* sh : ex.self_->shards()) sh->store().configure_read_local(false, {});
        }
    }
    void parse(const std::string& wire = {}) {
        if (!wire.empty()) {
            size_t available = 0;
            auto* dst = client.read_space(wire.size(), available, true);
            require(dst && available >= wire.size(), "wire capacity");
            std::memcpy(dst, wire.data(), wire.size());
            client.commit_read(wire.size());
        }
        if (reorder) io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client);
        else io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client);
    }
    std::string finish() {
        require(client.rpos() == client.rlen(), "consumed input");
        if (rl) ex.drain_local_reads();
        ex.drain_tasks(true);
        std::string wire;
        r.drain([&](Op& op) {
            if (op.direct_len) wire.append(op.direct, op.direct_len);
            op_materialise_code(op);
            wire.append(op.reply.data(), op.reply.size());
        });
        require(r.quiesced(), "retired complete prefix");
        return wire;
    }
    std::string wide(const std::string& name, unsigned count) {
        std::vector<std::string> args{name};
        for (unsigned i = 0; i < count; ++i) {
            args.push_back(keys[i]);
            if (name.starts_with("MSET")) args.push_back("value");
        }
        return frame(args);
    }
    void named(const std::string& name, unsigned count) {
        auto label = name + " " + std::to_string(count) + (reorder ? " R7" : "");
        parse(wide(name, count) + frame({"GET", keys[count - 1]}) + frame({"GET", keys[count]}));
        require(r.in_flight() == 3 && r.at(0).state.load() != OpState::Done, "live write and two reads");
        bool all = true;
        for (unsigned i = 0; i < count; ++i) all &= conflict(r, hash(keys[i]));
        expect(all && !r.pending_read_local(1), label + " overlap to owner");
        expect(!conflict(r, hash("value")) && !conflict(r, hash(keys[count])) &&
                   r.pending_read_local(2), label + " disjoint stays local");
        const std::string result = finish();
        const std::string expected = name == "MSET" ? "+OK\r\n$5\r\nvalue\r\n" :
            name == "MSETNX" ? ":1\r\n$5\r\nvalue\r\n" : ":0\r\n$-1\r\n";
        expect(result == expected + "$-1\r\n" && !conflict(r, hash(keys[0])), label + " replies and retire");
    }
    void parked(bool multikey) {
        const auto& key = keys[multikey ? 31 : 0];
        parse(frame({"GET", key}));
        require(r.pending_read_local(0), "local read entered lane");
        const auto room = io.self_->task_free_slots(0);
        require(room && io.self_->reserve_task_slots(0, room), "withhold all owner room");
        parse(multikey ? wide("MSET", 32) : frame({"SET", key, "v"}));
        require(r.in_flight() == 1 && r.pending_read_local(0) && client.has_frame() && client.has_input(),
                "write actually refused while demotion needed");
        expect(!conflict(r, hash(key)) && !stats.write_ring_records &&
                   (!multikey || (r.read_local_state_ && !r.read_local_state_->table)),
               multikey ? "park releases provisional keyset" : "park cancels provisional write");
        require(ex.drain_local_reads() == 1 && !r.has_pending_read_local(), "intervening local completion");
        io.self_->cancel_task_reservation(0, room);
        io.capacity_wait_forget(&client);
        parse();
        expect(r.in_flight() == 2 && conflict(r, hash(key)) && !conflict(r, hash(keys[32])) &&
                   !r.has_read_local_owner(), "resume rebuilt the live set");
        expect(finish() == "$-1\r\n+OK\r\n" && stats.write_ring_records == 1,
               multikey ? "resumed MSET published once" : "resumed SET published once after older read");
    }
    void pending() {
        parse(frame({"GET", keys[31]}) + frame({"GET", keys[32]}) + wide("MSET", 32));
        require(r.in_flight() == 3, "demotion input");
        expect(!r.pending_read_local(0) && r.pending_read_local(1),
               "32-key write selects only the intersecting pending read");
        expect(finish() == "$-1\r\n$-1\r\n+OK\r\n", "demotion before write");
    }
    void refused() {
        parse(frame({"MSET", keys[0], "v", keys[1]}) + frame({"GET", keys[0]}));
        require(r.in_flight() == 2 && r.at(0).state.load() == OpState::Done, "prebuilt error");
        expect(r.pending_read_local(1) && !stats.write_ring_records, "error reply carries no descriptor");
        require(finish().starts_with("-ERR"), "error reached the ROB");
    }
    void held() {
        parse(frame({"STRLEN", keys[0]}) + frame({"GET", keys[0]}) + frame({"GET", keys[1]}));
        require(r.in_flight() == 3 && r.at(0).state.load() != OpState::Done, "unfinished owner read");
        expect(!stats.write_ring_records && !r.pending_read_local(1) && r.pending_read_local(2),
               "earlier owner read fences only its key independently of writes");
        expect(finish() == ":0\r\n$-1\r\n$-1\r\n", "owner read order");
    }
    void reap(bool eviction) {
        auto& store = ex.self_->shards().front()->store();
        const Slice victim(keys[1]);
        const auto h = hash(keys[1]);
        store.set_cached_now_ms(1);
        auto* value = store.make_set_string(victim, Slice("old"), eviction ? -1 : 2);
        require(value && store.insert(h, value) == FlatStore::InsertResult::Inserted &&
                    store.find(h, victim) && store.size() == 1, "live victim");
        parse(frame({"SET", keys[0], "v"}));
        require(r.in_flight() == 1 && r.at(0).state.load() != OpState::Done, "outstanding SET");
        {
            ReadLocalScope scope(server.thread(1), server);
            require(store.read_local_prefetch_capture(h, victim).object == value, "visible before reap");
        }
        const auto topology = store.read_local_state_acquire();
        if (eviction) {
            require(store.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom,
                                              server.cfg().maxmemory_samples), "force pressure");
            for (unsigned i = 0; store.size() && i < kNumBuckets; ++i) store.evict_over_limit();
            require(store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction,
                                              server.cfg().maxmemory_samples), "release pressure");
        } else {
            store.set_cached_now_ms(3);
            require(!store.find(h, victim), "expiry");
        }
        require(!store.size(), "physical reap");
        parse(frame({"GET", keys[1]}));
        {
            ReadLocalScope scope(server.thread(1), server);
            require(store.read_local_prefetch_capture(h, victim).result ==
                        FlatStore::ReadLocalProbeResult::Missing, "absent after reap");
        }
        std::printf("reap=%s topology_changed=%u\n", eviction ? "eviction" : "expiry",
                    topology != store.read_local_state_acquire());
        expect(conflict(r, hash(keys[0])) &&
                   !conflict(r, h) && r.pending_read_local(1),
               eviction ? "eviction invalidates without a session conflict" :
                          "expiry invalidates without a session conflict");
        expect(finish() == "+OK\r\n$-1\r\n", "reaped value stays absent");
    }
    void policy() {
        parse(frame({"SET", keys[0], "v"}) + frame({"GET", keys[1]}));
        require(r.in_flight() == 2, "point policy input");
        if (rl) {
            expect(r.pending_read_local(1) && conflict(r, hash(keys[0])) && !conflict(r, hash(keys[1])),
                   "evicting policy leaves explicit keys precise");
        } else {
            expect(!r.has_pending_read_local() && !r.read_local_state_ptr() &&
                       !stats.arms && !stats.write_ring_records && !io.read_local_plan_constructions_,
                   "RL-off parser allocates and stages nothing");
        }
        expect(finish() == "+OK\r\n$-1\r\n", "policy replies");
    }
    // Same alternating version oracle as tests/ryow.py, one parser batch at
    // a time. Drain the local lane first so a missed hazard reads stale data.
    void ryow() {
        constexpr unsigned versions = 5000;
        constexpr unsigned width = kGenthreadIfidBatchOps / 2;
        // Lead with one pair. A following SET could demote the first GET,
        // letting the independent owner-route fence hide a broken write check.
        for (unsigned i = 0; i < versions;) {
            const unsigned end = i == 0 ? 1 : std::min(versions, i + width);
            std::string input, expected;
            for (unsigned n = i; n < end; ++n) {
                const auto value = "v" + std::to_string(n);
                input += frame({"SET", keys[0], value}) + frame({"GET", keys[0]});
                expected += "+OK\r\n$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
            }
            parse(input);
            if (!i) require(r.in_flight() == 2 && r.at(0).state.load() != OpState::Done,
                            "two live operations before local drain");
            if (finish() != expected) {
                expect(false, "RYOW stale SET/GET at batch " + std::to_string(i));
                return;
            }
            client.reset_rbuf_at_quiescence();
            i = end;
        }
        expect(stats.write_ring_records == versions && !conflict(r, hash(keys[0])),
               "RYOW 5000 SET/GET atomic=" + std::to_string(server.cfg().atomic) +
               " reorder=" + std::to_string(reorder) + " dbs=" +
               std::to_string(server.cfg().databases));
    }
    void decoder() {
        auto positions = [&](std::vector<std::string> args, std::vector<unsigned> expected) {
            Op op;
            for (auto& arg : args) require(op.push_arg(Slice(arg)), "I7 argv");
            op.spec = command_lookup(op.cmd_name());
            require(op.spec, "I7 registry");
            multidb_stamp(server, op, kSingleDatabase ? 0 : 1);
            const auto plan = command_keys(op);
            bool ok = plan.key_count == expected.size();
            for (unsigned i = 0; ok && i < expected.size(); ++i) {
                unsigned arg = expected[i];
                bool dest = i == 1 && (args[0] == "COPY" || args[0] == "MOVE");
                Slice wanted(args[arg]);
                wanted.set_namespace(dest ? 2 : 1);
                ok = command_key(op, plan, i).key_eq(wanted);
            }
            expect(ok && op.reply.size() == 0, "I7 " + args[0] + " keys=" +
                   std::to_string(expected.size()));
        };
        positions({"HSET", "key", "field", "value"}, {1});
        positions({"MSET", "a", "1", "b", "2"}, {1, 3});
        positions({"BITOP", "OR", "dst", "a", "b"}, {2, 3, 4});
        positions({"ZUNIONSTORE", "dst", "2", "a", "b", "WEIGHTS", "2", "3"}, {1, 3, 4});
        positions({"ZUNIONSTORE", "dst", "4294967295", "a"}, {});
        positions({"SORT", "src", "STORE", "dst"}, {3, 1});
        positions({"SORT", "src", "BY", "value_*", "STORE", "dst"}, {});
        positions({"EVAL", "return 1", "1", "key"}, {});
        positions({"EXEC"}, {});
        positions({"FLUSHDB"}, {});
        if constexpr (!kSingleDatabase) {
            positions({"MOVE", "same", "2"}, {1, 1});
            positions({"COPY", "same", "same", "DB", "2"}, {1, 2});
        }
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using namespace tomo;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    require(command_registry_init(false), "command registry");
    if (argc == 2 && std::string_view(argv[1]) == "ryow") {
        std::make_unique<CoreConcurrencyTest>(true, false)->ryow();
        return failures != 0;
    }
    ring();
    for (unsigned n : {16u, 17u, 32u})
        std::make_unique<CoreConcurrencyTest>(true, false)->named("MSET", n);
    for (auto name : {"MSET", "MSETNX", "DEL", "UNLINK"})
        std::make_unique<CoreConcurrencyTest>(true, true)->named(name, 32);
    std::make_unique<CoreConcurrencyTest>(true, false)->pending();
    for (bool multi : {false, true})
        std::make_unique<CoreConcurrencyTest>(true, false)->parked(multi);
    std::make_unique<CoreConcurrencyTest>(true, false)->refused();
    std::make_unique<CoreConcurrencyTest>(true, false, true)->policy();
    std::make_unique<CoreConcurrencyTest>(false, false)->policy();
    std::make_unique<CoreConcurrencyTest>(true, true)->held();
    for (bool evict : {false, true})
        std::make_unique<CoreConcurrencyTest>(true, false, evict)->reap(evict);
    std::make_unique<CoreConcurrencyTest>(true, false)->decoder();
    for (bool atomic : {false, true})
        for (bool reorder : {false, true})
            std::make_unique<CoreConcurrencyTest>(true, reorder, false, atomic)->ryow();
    return failures != 0;
}
