// EXEC in place when one command, against all rules, reports that it did not run; and the blocks
// that transactions keep for reuse, visit by visit. Real owner code, no workers.
static const char* refuse_in_place = nullptr;
#define TOMO_EXEC_IN_PLACE_REFUSE(command) \
    (refuse_in_place && (command).op->cmd_name().eq_icase(refuse_in_place))
#define TOMO_EXECONEWAVE_FIXTURE
#include "tests/execonewave_unit.cc"

namespace {
uint64_t stat(Server& s, const std::string& field) {
    const auto info = local(s, {"INFO", "everything"});
    const auto at = info.find("\r\n" + field + ":");
    require(at != std::string::npos, "INFO has the field");
    return std::strtoull(info.c_str() + at + field.size() + 3, nullptr, 10);
}

void refused(Server& s) {
    const auto a = key_on(s, 3, "refused:a"), b = key_on(s, 3, "refused:b");
    local(s, {"SET", b, "old"});
    const auto before = stat(s, "exec_in_place");
    refuse_in_place = "append";
    ExecWave wave(s, {{"RPUSH", a, "1"}, {"APPEND", b, "new"}, {"RPUSH", a, "2"}, {"LLEN", a}});
    wave.finish();
    refuse_in_place = nullptr;
    require(stat(s, "exec_in_place") == before + 1, "the unit ran in place");
    require(!wave.state->decision.aborted.load() &&
                wave.state->decision.epoch.load() != kAtomicCancelledEpoch,
            "the unit is decided");
    const auto reply = wave.reply();
    require(reply == "*4\r\n:1\r\n-ERR internal error, the command did not run\r\n:2\r\n:2\r\n",
            "one error, the others ran");
    wave.retire();
    require(local(s, {"GET", b}) == "$3\r\nold\r\n", "the refused command changed nothing");
    require(local(s, {"LRANGE", a, "0", "-1"}) == "*2\r\n$1\r\n1\r\n$1\r\n2\r\n", "the others are visible");
    require(stat(s, "exec_in_place_refused") == 1, "INFO counts it");
    ExecWave next(s, {{"APPEND", b, "+"}, {"RPUSH", a, "3"}});
    next.finish();
    require(next.reply() == "*2\r\n:4\r\n:3\r\n", "the next unit is not disturbed");
    next.retire();
    require(stat(s, "exec_in_place_refused") == 1, "and is not counted");
}

// Hold a read claim on one shard while the writer of a different key still has to place.
// A second writer can read the same key in the meantime.
void shared_read(Server& s) {
    const auto read = key_on(s, 3, "shared-read"), here = key_on(s, 3, "write-here");
    local(s, {"SET", read, "old"});
    const auto before = stat(s, "atomic_txn_order_violations");
    const auto places = stat(s, "exec_in_place");
    Client reader{-1};
    reader.set_id(982);
    auto* other = fixture_allocate_state(s, reader, 0, MultiStateKind::Execute);
    require(other, "reader state");
    other->decision.age_ns = 1;
    txn_add_claim(other->claims[3], slice(read), TxnClaimMode::Read);
    Shard::WatchReservation held{other, &other->decision.epoch, &other->decision.aborted,
                                 &other->watch_refs, &reader, 0, false, true};
    held.unit_kind = 1;
    require(s.shard(3).watch_place_unit(other->claims[3], held), "another unit holds a read claim");
    ExecWave mine(s, {{"GET", read}, {"INCR", here}});
    mine.finish();
    require(mine.reply() == "*2\r\n$3\r\nold\r\n:1\r\n", "second reader can run");
    require(stat(s, "atomic_txn_order_violations") == before, "shared reads are not conflicting writes");
    require(stat(s, "exec_in_place") == places + 1, "the disjoint write ran in place");
    other->decision.epoch.store(s.atomic_commit());
    s.shard(3).watch_finish_unit(other->claims[3], other);
    destroy_multi_state(other);
    mine.retire();
}

void spares(Server& s) {
    auto& store = s.shard(5).store();
    const auto a = key_on(s, 5, "spares:a"), b = key_on(s, 6, "spares:b");
    auto cached = [&] {
        store.publish_retained_bytes();
        return store.calendar_stats().published_cached.load();
    };
    auto drain = [&] {
        for (unsigned i = 0; store.reclaim_due(); ++i) {
            require(i < 10000, "the maintenance turn ends");
            store.reclaim_step();
        }
    };
    auto unit = [&] {
        ExecWave wave(s, {{"SET", a, std::string(200, 'x')}, {"SET", b, std::string(200, 'y')}});
        wave.finish(); wave.reply();
        for (unsigned shard : {5, 6})  // two owners, so the unit writes versions
            while (s.shard(shard).store().atomic_pending_entries())
                s.shard(shard).store().atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
        destroy_multi_state(std::exchange(wave.state, nullptr));  // retire() would drop the pools
        drain();
    };
    for (unsigned i = 0; i < 8; ++i) unit();
    const auto kept = cached();
    require(kept, "units leave blocks for reuse");
    // At rest: the first visit sees what was asked for before it, the second that nobody has asked since.
    store.atomic_visit_spares();
    require(!store.reclaim_due() && cached() == kept, "one visit proves nothing");
    store.atomic_visit_spares();
    require(store.reclaim_due() && cached() == kept, "the timer itself frees nothing");
    uint32_t charged = 0;
    require(store.reclaim_batch(1, charged) == 1 && charged == 1 && cached() < kept,
            "one block for one step");
    drain();
    require(!cached() && !store.spares_due(), "at rest the pools empty");
    // In use between any two visits: the record that every unit takes stays, however often the
    // timer comes. The replaced values, which these units never ask for, are freed at once.
    unit();
    const auto& pools = *FlatStoreRegressionTest::pending(store);
    const auto value = pools.cached_value_bytes;
    auto fresh_record = [&] {
        const AtomicEntry* found = nullptr;
        for (const auto* entry : pools.free_entries) if (entry) found = entry;
        return found;
    };
    const auto* record = fresh_record();
    require(record && !value, "the record is kept, the value that nobody asks for is not");
    for (unsigned i = 0; i < 32; ++i) {
        store.atomic_visit_spares();
        unit();
        require(pools.cached_entries == 1 && fresh_record() == record, "a block in use is kept");
        require(!pools.cached_value_bytes, "a block without a use is not kept");
    }
    // The demand alone decides how much that is, for small and for large blocks: 6,000 records of 100 bytes and
    // 200 values of 64 KB (13 MB) that were asked for between two visits all stay for the next round, and no more.
    for (const bool large : {false, true}) {
        const size_t bytes = large ? 65536 : 100, blocks = large ? 200 : 6000;
        std::vector<void*> held;
        for (size_t i = 0; i < blocks; ++i) {
            held.push_back(FlatStoreRegressionTest::take_spare(store, !large, bytes));
            require(held.back(), "a block");
        }
        for (void* block : held) FlatStoreRegressionTest::give_spare(store, !large, block, bytes);
        require(large ? pools.cached_value_bytes == blocks * good_size(bytes) : pools.cached_entries >= blocks,
                "all that was asked for stays");
        const size_t before = pools.cached_value_bytes + pools.cached_entry_bytes;
        void* const extra = alloc_raw(good_size(bytes));
        if (large) {
            FlatStoreRegressionTest::give_spare(store, false, extra, bytes);
            require(pools.cached_value_bytes + pools.cached_entry_bytes == before, "one more than that does not");
        } else {
            free_sized(extra, good_size(bytes));
        }
        store.atomic_visit_spares();
        store.atomic_visit_spares();
        drain();
        require(!cached(), "and at rest it goes back");
    }
}
}  // namespace

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1; cfg.shards = 16;
    cfg.thread_mode = ThreadMode::Fused;
    cfg.atomic = 1;
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.net_io = NetIoEngine::Epoll;
    cfg.key_lb = cfg.client_lb = 0; cfg.save.clear();
    Server s;
    require(s.prepare_boot(cfg) && s.init(cfg), "serverless topology");
    command_bind_server(&s);
    std::string acl_error;
    require(acl_initialize(s, cfg, acl_error), "default ACL setup");
    if (argc < 2 || !std::strcmp(argv[1], "refused")) refused(s);
    if (argc < 2 || !std::strcmp(argv[1], "shared")) shared_read(s);
    if (argc < 2 || !std::strcmp(argv[1], "spares")) spares(s);
    std::puts("PASS inplace");
}
