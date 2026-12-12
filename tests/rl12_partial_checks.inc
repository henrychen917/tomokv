// Real partial demotion, at the exact cut after private suffix replies are cleared.
const uint64_t first = r.rob().dispatch_id();
auto& q = reader.read_local_impl();
auto clear = [&](uint64_t id) {
    const auto& op = r.rob().at(id);
    return op.reply.size() == 0 && op.direct_len == 0 && op.reply_code_ == 0 &&
           op.zc_ptr == nullptr && op.zc_len == 0;
};
if (klass == "partial-suffix" || klass == "partial-refusal") {
    input(r, wire({"GET", y}) + wire({"GET", x}) + wire({"GET", c_key}) +
             wire({"GET", x}) + wire({"GET", c_key}));
    parse(r);
    require(q.lane_count == 5 && q.lane_demotion_demand == 5,
            "partial schedule actually arms five local reads");
    auto& store = f.server.shard(sid).store();
    const uint64_t hash = FlatStore::hash_key(slice(x));
    store.foreign_read_scope_open(hash);
    uint32_t reserved = 0;
    if (klass == "partial-refusal") {
        reserved = f.server.thread(0).task_free_slots(f.io_id);
        require(reserved && f.server.thread(0).reserve_task_slots(f.io_id, reserved),
                "partial refusal reserves every owner credit");
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            reader.drain_local_reads_bounded(5);
            require(r.rob().at(first).state.load() == OpState::Done &&
                    q.lane_demotion_demand == 4, "refused demotion publishes only the independent prefix");
            for (uint64_t id = first + 1; id < first + 5; ++id)
                require(r.rob().pending_read_local(id) && clear(id),
                        "refused demotion retains pending bits but clears every private reply");
        }
        f.server.thread(0).cancel_task_reservation(f.io_id, reserved);
    }
    // A refused attempt already published the prefix: freeze exactly the four
    // remaining entries, without spending a fifth slot re-executing a kept read.
    reader.drain_local_reads_bounded(q.lane_count);
    require(r.rob().at(first).state.load() == OpState::Done,
            "partial demotion commits the independent prefix");
    for (unsigned offset : {1u, 3u})
        require(!r.rob().pending_read_local(first + offset) && clear(first + offset),
                "partial demotion closes the same-key owner set");
    for (unsigned offset : {2u, 4u})
        require(r.rob().pending_read_local(first + offset) && clear(first + offset),
                "partial demotion retains disjoint suffix reads with empty replies");
    require(q.lane_demotion_demand == 2, "partial demotion releases exactly its selected demand");
    store.foreign_read_scope_close(hash);
    set(c_key, value("new", c_key));
    lane(); owners();
    require(retire(r) == std::vector<std::string>{bulk(value("old", y)), bulk(value("old", x)),
            bulk(value("new", c_key)), bulk(value("old", x)), bulk(value("new", c_key))},
            "retained suffix executes afresh, once, without stale or duplicated reply bytes");
    require(hits() - hits_before == 3, "partial demotion has one prefix and two fresh local completions");
} else {
    input(r, wire({"GET", x}) + wire({"GET", y}) + wire({"GET", x}) +
             wire({"GET", c_key}) + wire({"GET", x}) + wire({"GET", y}));
    parse(r);
    require(q.lane_count == 6 && q.lane_demotion_demand == 6, "tombstone schedule is armed");
    input(r, wire({"GETRANGE", x, "0", "-1"})); parse(r);
    for (unsigned offset : {0u, 2u, 4u})
        require(!r.rob().pending_read_local(first + offset), "parser creates interior lane tombstones");
    for (unsigned offset : {1u, 3u, 5u})
        require(r.rob().pending_read_local(first + offset), "parser leaves interleaved disjoint reads local");
    require(q.lane_has_tombstones && q.lane_demotion_demand == 3,
            "tombstone flag and remaining demand match the selected set");
    if (klass == "partial-compact") {
        reader.compact_local_read_tombstones();
        require(q.lane_count == 3 && !q.lane_has_tombstones,
                "compaction retains exactly the three live generations");
    }
    lane();
    require(retire(r).empty(), "ROB holds younger local replies behind unfinished owner reads");
    owners();
    require(retire(r) == std::vector<std::string>{bulk(value("old", x)), bulk(value("old", y)),
            bulk(value("old", x)), bulk(value("old", c_key)), bulk(value("old", x)),
            bulk(value("old", y)), bulk(value("old", x))},
            "tombstones neither lose nor duplicate replies");
    require(hits() - hits_before == 3, "tombstone pass completed exactly three retained reads");
}
require(q.lane_count == 0 && q.lane_demotion_demand == 0 && r.rob().quiesced(),
        "partial schedule empties lane, demand, and ROB");
for (uint32_t shard = 0; shard < f.server.nshards(); ++shard)
    require(f.server.shard(shard).store().outstanding_borrows() == 0,
            "partial retirement releases borrowed owner replies");
std::printf("ARMED rl12partial %s %s bytes=%u retained=2-or-3 replies_exact=1\n",
            klass.c_str(), arm.c_str(), value_size);
