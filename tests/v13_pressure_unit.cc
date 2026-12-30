// Real KEYS registration and owner installs. No worker or listener runs.
#define main survivor_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "src/core/ex_loop.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void apply(Server& s) {
        for (uint32_t tid = 0; tid < s.nthreads(); ++tid) {
            ExLoop loop;
            loop.srv_ = &s;
            loop.self_ = &s.thread(tid);
            loop.apply_memory_config();
        }
    }
};
}

namespace {
unsigned failures;
void check(bool ok, const char* name) {
    std::fprintf(stderr, "%s %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}
void init(Server& s, uint64_t quota = 0, bool armed = false) {
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.atomic = 1;
    cfg.read_local = armed;
    cfg.maxmemory = quota;
    cfg.key_lb = cfg.client_lb = 0;
    require(s.prepare_boot(cfg) && s.init(cfg), "owner graph");
    command_bind_server(&s);
}

void cut() {
    Server server;
    init(server);
    constexpr size_t participants = 4;
    CollapseDecision decisions[participants];
    KvObj* bases[participants];
    std::string keys[participants];
    for (unsigned i = 0; i < participants; ++i) {
        auto& s = server.shard(i).store();
        keys[i] = key_on(server, i, "cut-");
        auto k = slice(keys[i]);
        auto before = std::string(size_t{1} << (4 * i), 'a' + i);
        bases[i] = kvobj_new_string(k, slice(before));
        require(bases[i] && s.insert(FlatStore::hash_key(k), bases[i]) ==
                    FlatStore::InsertResult::Inserted, "seed predecessor");
    }
    server.atomic_commit();
    Request request({"KEYS", "*"});
    Client client(-1);
    client.set_id(777);
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    require(xshard_prepare(server, request.op, pool, 0, client.id(), dispatch, false) ==
                ScatterPrepare::Ready, "KEYS prepared");
    auto& scan = *dispatch.state;
    scan.now_cut_ms = now_realtime_ms();
    require(scan.snapshot_registered && scan.snapshot != UINT64_MAX &&
                server.atomic_read_floor() == scan.snapshot + 1, "KEYS held the cut");
    size_t min_bytes = SIZE_MAX, max_bytes = 0;
    for (unsigned i = 0; i < participants; ++i) {
        auto& s = server.shard(i).store();
        auto& d = decisions[i];
        const auto k = slice(keys[i]);
        const auto h = FlatStore::hash_key(k);
        void* entry = nullptr;
        require(s.atomic_prepare_transaction(k, h, i + 1, &d.epoch, &d.refs, &d.aborted,
                                              nullptr, entry), "reserve");
        auto* obj = kvobj_new_string(k, Slice("winner"));
        require(obj && s.atomic_admit(k, obj), "admit");
        s.atomic_install_transaction(h, k, entry, obj);
        s.atomic_finish_plain();
        d.epoch.store(server.atomic_commit());
        require(s.atomic_resolve(h, k, scan.snapshot) == bases[i] &&
                    s.atomic_resolve(h, k, UINT64_MAX)->str_value().key_eq(Slice("winner")),
                "old and fresh reads remain available");
        const auto held = FlatStoreRegressionTest::versions(s);
        min_bytes = std::min(min_bytes, held);
        max_bytes = std::max(max_bytes, held);
    }
    require(min_bytes && min_bytes < max_bytes, "unequal retained predecessor bytes");
    unsigned blocked = 0;
    for (unsigned i = 0; i < participants; ++i) {
        auto& shard = server.shard(i);
        ScatterTaskResult result;
        unsigned steps = 0;
        do {
            require(++steps <= kNumBuckets, "KEYS scan progress");
            result = xshard_execute(Task{&client, 0, static_cast<int>(i), &scan}, shard,
                                    request.op, server.worker_of_shard(i));
        } while (result == ScatterTaskResult::Retry);
        require(result == ScatterTaskResult::Complete && scan.groups[i].cut_released &&
                    !scan.groups[i].reload_installed && scan.groups[i].aux &&
                    scan.groups[i].aux->keys_result == std::vector<std::string>{keys[i]},
                "one shard completed KEYS at its cut");
        pool.refresh_snapshot_floor(server, 0);
        const auto cutoff = server.atomic_snapshot();
        const auto floor = server.atomic_read_floor();
        for (unsigned j = i; j < participants; ++j) {
            auto& s = server.shard(j).store();
            xshard_cleanup_shard_at(server.shard(j), floor, cutoff, 1);
            if (j == i)
                blocked += s.atomic_pending_entries() != 0;
            else
                require(s.atomic_pending_entries() == 1 &&
                            s.atomic_resolve(FlatStore::hash_key(slice(keys[j])), slice(keys[j]),
                                             scan.snapshot) == bases[j], "remaining cut intact");
        }
    }
    std::fprintf(stderr, "KEYS pinned %u/%zu finished stores, retained range %zu..%zu\n",
                 blocked, participants, min_bytes, max_bytes);
    check(!blocked, "B.B31 each finished store released");
    pool.unregister_snapshot(server, &scan, 0);
    for (unsigned i = 0; i < participants; ++i) {
        auto& s = server.shard(i).store();
        s.atomic_sweep(server.atomic_read_floor(), server.atomic_snapshot(), 1);
        require(!s.atomic_pending_entries() && !FlatStoreRegressionTest::versions(s), "released");
    }
    xshard_destroy(&scan, pool, 0);
    pool.reap_deferred();
    check(true, "cut release drains all versions");
}

void sweep() {
    Server server;
    init(server);
    CollapseDecision d[4];
    CollapseFixture f(server, false, 0);
    require(f.seed()->encoding() == Enc::Raw, "inline predecessor is recyclable");
    for (unsigned i = 0; i < std::size(d); ++i)
        f.install(d[i], "new", 1 + i, 2 + i);
    auto& s = f.s();
    require(!s.atomic_sweep(2, UINT64_MAX, 1) && s.atomic_pending_entries() == std::size(d),
            "old floor holds the full suffix");
    const auto before = s.atomic_pending_entries();
    s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
    check(before - s.atomic_pending_entries() <= 1, "K.M2 one visit cannot remove four entries");
    for (size_t i = 0; i < std::size(d) && s.atomic_pending_entries(); ++i)
        s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
    require(!s.atomic_pending_entries(), "released floor makes progress");
    f.winner("new");
    auto& p = *FlatStoreRegressionTest::pending(s);
    require(p.cached_entries && p.cached_entry_bytes && p.cached_value_bytes,
            "both free lists populated");
    const size_t cached = p.cached_entry_bytes + p.cached_value_bytes;
    CollapseDecision last;
    f.install(last, "new", 9, 9, true);
    require(s.configure_maxmemory(true, 1, MaxmemoryPolicy::NoEviction, 1),
            "limit decreased below existing charge");
    s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
    size_t entries = 0, values = 0;
    uint32_t count = 0;
    for (auto* node : p.free_entries)
        for (; node; node = node->pool_next) {
            entries += node->allocation;
            ++count;
        }
    for (const auto& size : FlatStoreRegressionTest::state(s).spare_values) values += size.held * size.bytes;
    require(entries == p.cached_entry_bytes && values == p.cached_value_bytes &&
                count == p.cached_entries, "cache counts match physical chains");
    check(entries + values < cached, "M.M23 release spare blocks under pressure");
    f.winner("new");
}

void flush() {
    Server server;
    init(server, 0, true);
    CollapseDecision d;
    CollapseFixture f(server, true, 0);
    f.seed();
    f.install(d, "new", 1, 2);
    auto& s = f.s();
    s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
    auto& p = *FlatStoreRegressionTest::pending(s);
    require(!p.live && p.cached_entries == 1 && p.cached_entry_bytes && f.deferred,
            "armed collapse retained reusable entry and deferred value");
    s.clear();
    check(!p.cached_entries && !p.cached_entry_bytes, "M.M23 armed clear trims free entry");
    require(f.deferred && !f.reclaimed, "clear did not free a retired object early");
    f.drain();
}

// Drive the actual COPY destination owner through the fallible APPLY pass.
// The limit includes the candidate, its slot, and all but one byte of the
// prepared entry. The other arm fails the first deadline-table allocation.
void refusal(bool quota, bool armed) {
    KvBlockCache blocks;
    Server server;
    init(server);
    const auto src = key_on(server, 0, "apply-src"), dst = key_on(server, 1, "apply-dst");
    ScatterRun run(server, {"COPY", src, dst, "REPLACE"});
    auto& state = *run.state;
    require(state.atomic_apply && state.apply, "atomic COPY");
    const uint32_t destination = 1;
    reset_groups(state);
    build_groups(state, &destination, 1);
    state.phase = 2;
    require(initialize_owner_completion(state) == 1 && state.record_refs == 1,
            "one destination owner");
    auto* group = group_for(state, 1);
    require(group && group->count == 1 &&
                state.key_order[group->begin] == 1, "COPY destination group");
    auto& shard = server.shard(1);
    auto& s = shard.store();
    if (armed) {
        require(s.prepare_read_local(), "prepare read-local");
        s.configure_read_local(true, {nullptr, [](void*, void* owner, void* p, size_t n,
                                                   ReadLocalRetireSink::ReclaimFn fn) {
            fn(owner, p, n);
        }, &blocks});
    }
    require(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "clock");
    const auto base = s.accounted_bytes();
    const auto entry = good_size(sizeof(AtomicEntry) + sizeof(KvObj*));
    state.apply[1].present = true;
    auto& key = state.keys[1];
    auto* value = kvobj_new_string(slice(dst), Slice("fresh"), INT64_MAX);
    require(value && !s.expire_count(), "private expiring replacement");
    key.stable_object = key.key_anchor = value;
    if (quota) {
        ExpireIndex expected;
        require(expected.insert(key.hash, slice(dst), uint64_t{INT64_MAX} + 1, 0),
                "price destination filing separately");
        // The record of the write is not charged.
        s.script_exchange_memory_limit(base + FlatStore::kSlotOverheadPerKey +
                                       kvobj_size(value) + expected.memory_bytes() - 1);
    }
    else
        flatstore_debug_fail_table_allocations(1);
    require(execute_atomic_apply(Task{&run.client, 0, 1, &state}, shard, run.request.op,
                                 server.worker_of_shard(1)) == ScatterTaskResult::Complete &&
                !g_flatstore_table_alloc_failures.load(), "reached the admission fault");
    const auto* p = FlatStoreRegressionTest::pending(s);
    check(group->error == (quota ? WorkError::Maxmemory : WorkError::Oom) &&
              state.aborted.load() && key.key_anchor == value && !s.size() && !s.expire_count() &&
              !s.slot_promises() && !s.atomic_pending_entries() && !s.foreign_read_unsafe_refs() &&
              !s.embed_fit_stats().metadata_bytes && p && p->cached_entries == 1 &&
              s.accounted_bytes() == base + entry,
          quota ? "APPLY discards prepared group on quota refusal"
                : "APPLY discards prepared group on allocation failure");
    if (armed) s.configure_read_local(false, {});
    blocks.release_all();
}

void quota() {
    Server server;
    init(server, 3);
    CoreConcurrencyTest::apply(server);
    uint64_t sum = 0;
    for (unsigned i = 0; i < server.nshards(); ++i) {
        auto& s = server.shard(i).store();
        auto share = s.script_exchange_memory_limit(0);
        s.script_exchange_memory_limit(share);
        sum += share;
    }
    const auto& budget = server.memory_budget();
    const uint64_t limit = budget.limit.load(), leased = budget.leased.load();
    std::fprintf(stderr, "a budget of %lu for 3 configured bytes, %lu of them leased\n", limit, leased);
    check(limit == 3 && sum == leased && leased <= limit,
          "K.H5 finite smaller-than-shard-count quota conserved");
}
}
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    auto selected = [&](const char* name) { return argc == 1 || !std::strcmp(name, argv[1]); };
    if (selected("cut")) cut();
    if (selected("sweep")) sweep();
    if (selected("flush")) flush();
    if (selected("quota")) quota();
    if (selected("reload")) {
        Server server;
        init(server);
        txnorder_checks(server, "txnorder_f5");
        check(true, "RELOAD and LOADAOF preserve the cut and install once");
    }
    if (selected("admission")) {
        {
            Server server;
            init(server);
            admission(server);
        }
        for (bool armed : {false, true}) {
            refusal(true, armed);
            refusal(false, armed);
        }
    }
    return failures || !(selected("reload") || selected("admission") || selected("cut") ||
                         selected("sweep") || selected("flush") || selected("quota"));
}
