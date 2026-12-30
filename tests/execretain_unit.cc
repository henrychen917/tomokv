#define TOMO_EXECSETUP_MAIN execsetup_fixture_main
#include "tests/execsetup_unit.cc"
#include "src/net/idle_buffers.h"

// What a connection may still hold after a burst in these tests.
constexpr size_t kOutputRetain = 64 * 1024;

Counts allocation_transaction(Server& server, Client& client, std::vector<std::unique_ptr<Request>>& requests,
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
    client.rob().publish();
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
    std::string expected = "*" + std::to_string(requests.size() - 2) + "\r\n";
    for (size_t i = 2; i < requests.size(); ++i) expected += "+OK\r\n";
    require(requests.back()->reply() == expected, "EXEC reply");
    destroy_multi_state(state);
    result.io.count += exec1s_allocated.count;
    result.io.bytes += exec1s_allocated.bytes;
    carrier->state.store(OpState::Done);
    client.rob().drain([](Op&) {});
    return result;
}
// The real IO-owner visit against every order of the five events that can make a visit useful.
// The second command still owns its slot. The first has left a heap in the preceding one.
static void idle_orders() {
    enum Step { Quiet, Retire, Unpin, Covered, Parsed };
    Step order[] = {Quiet, Retire, Unpin, Covered, Parsed};
    unsigned orders = 0;
    do {
        ++orders;
        Client c(-1);
        IdleBuffers idle;
        c.set_last_interaction_s(10);
        // Even with a retired prefix, the parser can have an earlier cut for buffered input.
        require(c.rbuf(), "input storage");
        c.rbuf()[0] = '\n';
        c.commit_read(1);
        auto& rob = c.rob();
        auto* first = rob.acquire();
        first->sink().reserve(1500);
        first->sink().advance(1500);
        rob.publish();
        first->state.store(OpState::Done, std::memory_order_release);
        rob.drain([](Op&) {});
        auto* writes = rob.start_open_writes(0);
        const auto key = [](uint32_t i) { return uint64_t(i); };
        writes->add(1, 1, 500, key, [] {});
        auto* pending = rob.acquire();
        rob.publish();
        require(first->reply.cap() >= 1500 && writes->bytes(), "idle model armed");
        bool quiet = false, retired = false, pinned = true, parsed = false;
        uint64_t cut = 6;
        for (auto step : order) {
            switch (step) {
            case Quiet: quiet = true; break;
            case Retire:
                pending->state.store(OpState::Done, std::memory_order_release);
                rob.drain([&](Op&) { writes->mset_over(7); });
                retired = true;
                break;
            case Unpin: pinned = false; break;
            case Covered: cut = 7; break;
            case Parsed: c.advance_parse(1); parsed = true; break;
            }
            idle.visit(c, quiet ? 13000 : 12000, false, pinned, cut);
            const bool release = quiet && !pinned && retired;
            require((first->reply.cap() == kInlineReply) == release, "only retired, idle and unpinned replies");
            require((writes->bytes() == 0) == (release && parsed && cut == 7), "only covered write keys");
            if (!retired)
                require(writes->find(1, 1, key, [](uint32_t) { return false; }) == OwnWrite::UnderWay,
                        "an overlapping blind group still waits");
            if (retired && cut < 7)
                require(writes->find(2, 1, key, [](uint32_t) { return false; }) == OwnWrite::Over,
                        "retired write above the cut still found");
        }
        require(writes->empty() && writes->ticket() == 7, "only the ticket remains at rest");
        writes->add(2, 2, 1, key, [] {});
        require(writes->find(2, 1, key, [](uint32_t) { return false; }) == OwnWrite::UnderWay,
                "next write still on record");
    } while (std::next_permutation(std::begin(order), std::end(order)));
    require(orders == 120, "all five-event orders");
}

void pipeline(const char* shape, bool split) {
    require(command_registry_init(false), "pipeline registry");
    Config cfg;
    cfg.databases = 1; cfg.shards = 16;
    cfg.thread_mode = split ? ThreadMode::Fused : ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = 0; cfg.save.clear(); cfg.zc_min = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "pipeline topology");
    command_bind_server(&server);
    uint64_t expected = 0;
    for (uint32_t t = 0; t < server.nthreads(); ++t) {
        server.sample_retention(t, TxnCounter::RetainedExecBytes, 123);
        server.sample_retention(t, TxnCounter::RetainedReplyBytes, 123);
        if (server.serves_clients(t)) expected += 123;
    }
    require(server.txn_counter(TxnCounter::RetainedExecBytes) == expected &&
            server.txn_counter(TxnCounter::RetainedReplyBytes) == expected,
            "retention gauges exclude non-IO roles");
    const std::string key = "retain-pipeline";
    const std::string payload(128 * 1024, 'x');
    const bool list = std::string_view(shape) == "LRANGE";
    require(!local(server, {list ? "RPUSH" : "SET", key, payload}).starts_with("-"), "seed pipeline data");
    Client client(-1);
    const std::vector<std::string> args{shape, key, "0", "-1"};
    auto& shard = server.shard(sid(server, key));
    for (unsigned i = 0; i < 64; ++i) {
        auto* op = client.rob().acquire();
        require(op, "pipeline slot");
        for (const auto& arg : args) require(op->push_arg(slice(arg)), "pipeline arguments");
        op->spec = command_lookup(op->arg(0));
        op->shard = shard.id();
        op->hash = FlatStore::hash_key(op->arg(1));
        op->spec->handler(shard, *op);
        require(op->reply.size() > payload.size(), "real handler produced large copied reply");
        client.rob().publish();
        op->state.store(OpState::Done);
    }
    require(client.rob().drain([&](Op& op) { client.fill_buf().append(op.reply.data(), op.reply.size()); }) == 64,
            "all pipeline replies retired");
    client.swap_buffers();
    const auto bytes = client.send_buf().size();
    client.commit_write(bytes - 1);
    require(client.send_buf().size() == bytes && !client.write_drained(), "partial send preserves storage");
    client.commit_write(1);
    IdleBuffers idle;
    idle.visit(client, 4000, false, false);
    require(client.write_drained() && client.send_buf().cap() <= kOutputRetain, shape);
    require(reply_retention_releases, "send release witness");
}

int main(int argc, char** argv) {
    require(argc == 2, "named scenario");
    const std::string_view mode(argv[1]);
    if (mode == "steady" || mode == "alternating" || mode == "r1-steady" ||
        mode == "r1-alternating" || mode == "burst" || mode == "idle" ||
        mode == "children" || mode == "r1-children") {
        if (mode.ends_with("children")) {
            std::vector<std::unique_ptr<Op>> children;
            for (unsigned i = 0; i < 8; ++i) children.push_back(std::make_unique<Op>());
            size_t growths = 0;
            for (unsigned round = 0; round < 10; ++round) {
                for (auto& op : children) {
                    op->clear_reply();
                    if (op->reply.cap() < 8204 && round) ++growths;
                    op->sink().reserve(8204);
                    op->sink().advance(8204);
                    op->release_recycled_burst();
                    if (mode == "r1-children" && op->reply.cap() > 4096) op->shrink();
                }
            }
            std::printf("child allocations per EXEC after warmup=%zu/9\n", growths);
            require(growths == 0, "child working replies retained");
        } else {
            Client client(-1);
            auto send = [&](size_t bytes) {
                client.fill_buf().reserve(bytes);
                client.fill_buf().advance(bytes);
                client.swap_buffers();
                client.commit_write(bytes);
                if (mode.starts_with("r1-") && client.send_buf().cap() > kOutputRetain) {
                    client.send_buf().shrink_to_inline();
                    ++reply_retention_releases;
                }
            };
            if (mode == "burst" || mode == "idle") {
                // Grow both halves, including the case of a quiet connection immediately after a burst.
                send(256 * 1024 * 1024); send(256 * 1024 * 1024);
                if (mode == "burst") {
                    // Buffers uses the owner cron peak window. Keep the
                    // connection active so idle trimming cannot mask a miss.
                    IdleBuffers audit;
                    client.set_last_interaction_s(1);
                    audit.visit(client, 1000, false, false);
                    for (unsigned i = 0; i < 17; ++i) send(100);
                    client.set_last_interaction_s(6);
                    audit.visit(client, 6000, false, false);
                    require(!reply_retention_releases, "burst peak preserved for one window");
#ifndef TOMO_EXECRETAIN_REMOVED
                    audit.visit(client, 6100, false, false);
#endif
                } else {
                    IdleBuffers idle;
                    idle.visit(client, 2000, false, false);
                    require(reply_retention_releases == 0, "idle grace preserves buffers");
                    idle.visit(client, 3000, false, true);
                    require(reply_retention_releases == 0, "TLS pin preserves output");
                    auto* pending = client.rob().acquire();
                    require(pending, "idle direct-pointer fence slot");
                    client.rob().publish();
                    idle.visit(client, 3000, false, false);
                    require(reply_retention_releases == 0, "ROB pin preserves output");
                    pending->state.store(OpState::Done);
                    client.rob().drain([](Op&) {});
                    idle.visit(client, 3000, false, false);
                }
                require(client.retained_reply_heap_bytes() <= 2 * kOutputRetain,
                        "both burst buffers released");
            } else {
                send(100 * 1024); send(100 * 1024);
                const char* first = client.send_buf().data();
                const char* second = client.fill_buf().data();
                for (unsigned i = 0; i < 1000; ++i) {
                    const bool small = mode.ends_with("alternating") && (i & 1);
                    send(small ? 7 : 100 * 1024);
                    require(reply_retention_releases == 0, "steady sends zero releases");
                    require(client.send_buf().data() == ((i & 1) ? first : second),
                            "steady sends zero regrowth copies");
                }
            }
        }
    } else if (mode == "pipeline" || mode == "list" || mode == "pipeline-split" || mode == "list-split") {
        pipeline(mode.starts_with("list") ? "LRANGE" : "GETRANGE", mode.ends_with("split"));
    } else if (mode == "exec") {
        auto pool = std::make_shared<MultiStatePool>();
        auto* state = new MultiExecState;
        state->recycling = pool;
        const std::string payload(128 * 1024, 'x');
        for (unsigned i = 0; i < 64; ++i) {
            auto command = std::make_unique<MultiCommand>();
            command->op = std::make_unique<Op>();
            reply_bulk(command->op->sink(), Slice(payload));
            state->commands.push_back(std::move(command));
        }
        Client client(-1);
        auto* carrier = client.rob().acquire();
        set_state_reply(*state, *carrier);
        client.rob().publish();
        carrier->state.store(OpState::Done);
        client.rob().drain([&](Op& op) { client.fill_buf().append(op.reply.data(), op.reply.size()); });
        require(carrier->reply.cap() <= Op::kShrinkKeep, "assembled EXEC reply released at retirement");
        client.swap_buffers();
        client.commit_write(client.send_buf().size());
        IdleBuffers idle;
        idle.visit(client, 4000, false, false);
        recycle_multi_state(state);
        require(pool->idle, "64 command pool remains reusable");
        size_t retained = 0;
        for (const auto& command : pool->idle->spare_commands) retained += command->op->reply.cap();
        require(retained <= 64 * Op::kShrinkKeep, "EXEC child retention bound");
        require(exec_retention_releases == 64, "EXEC release witness");
        require(client.retained_reply_heap_bytes() <= 448 * 1024, "EXEC connection reply bound");
        MultiSession session; session.pool = pool;
        require(multi_recycled_bytes(&session) <= 2 * 1024 * 1024, "recycled EXEC total bound and gauge");
    } else if (mode == "sealed") {
        Client client(-1);
        client.fill_buf().reserve(128 * 1024);
        client.fill_buf().append("old");
        auto* op = client.rob().acquire();
        op->direct = client.fill_buf().data();
        client.rob().publish();
        const auto* allocation = client.fill_buf().data();
        client.seal_fill_segment();
        require(client.fill_buf().data() == allocation, "seal preserves live direct pointer");
        client.consume_segments(3, [](int32_t, const char*) {});
        require(client.fill_buf().data() == allocation, "segment consumption preserves live direct pointer");
        op->state.store(OpState::Done);
        client.rob().drain([](Op&) {});
        client.append_static_segment("end", 3);
        client.consume_segments(3, [](int32_t, const char*) {});
        IdleBuffers idle;
        idle.visit(client, 4000, false, false);
        require(client.fill_buf().cap() <= kOutputRetain, "quiescent segmented fill released");
    } else if (mode == "state-limit") {
        auto pool = std::make_shared<MultiStatePool>();
        auto* state = new MultiExecState;
        state->recycling = pool;
        state->commands.reserve(65);
        for (unsigned i = 0; i < 65; ++i) state->commands.push_back(std::make_unique<MultiCommand>());
        recycle_multi_state(state);
        require(!pool->idle, "oversized command cache rejected");
    } else if (mode == "metadata-limit") {
        auto pool = std::make_shared<MultiStatePool>();
        auto* state = new MultiExecState;
        state->recycling = pool;
        state->shard_slots.reserve(2 * 1024 * 1024);
        recycle_multi_state(state);
        require(!pool->idle, "aggregate metadata cache rejected");
    } else if (mode == "arena") {
        MultiSession session;
        session.arena = std::make_shared<MultiArgArena>();
        session.arena->bytes.resize(256 * 1024);
        auto published = session.arena;
        session.clear_queue();
        require(!session.arena && published->bytes.size() == 256 * 1024, "arena released without invalidating published generation");
    } else if (mode == "allocations" || mode == "txnorder-claims" || mode == "silent") {
        require(command_registry_init(false), "registry");
        Config cfg;
        cfg.databases = 1; cfg.shards = 16; cfg.thread_mode = ThreadMode::Fused;
        cfg.key_lb = cfg.client_lb = 0; cfg.save.clear(); cfg.zc_min = 0;
        Server server;
        require(server.prepare_boot(cfg) && server.init(cfg), "topology");
        command_bind_server(&server);
        std::string error;
        require(acl_initialize(server, cfg, error), "ACL");
        if (mode == "txnorder-claims") {
            txnorder_checks(server, "txnorder_claims");
            return 0;
        }
        if (mode == "silent") {
            idle_orders();
            // What an EXEC leaves for the next one goes when the client has been silent, and only then.
            Client client(-1); client.set_id(920000);
            std::vector<std::unique_ptr<Request>> requests;
            requests.push_back(std::make_unique<Request>(std::vector<std::string>{"MULTI"}));
            for (unsigned i = 0; i < 8; ++i)
                requests.push_back(std::make_unique<Request>(std::vector<std::string>{"SET", "silent:" + std::to_string(i), "v"}));
            requests.push_back(std::make_unique<Request>(std::vector<std::string>{"EXEC"}));
            allocation_transaction(server, client, requests);
            auto& session = *client.multi_session();
            const auto kept = [&] { return session.pool && session.pool->idle && session.arena && session.queue.capacity(); };
            require(kept(), "something is left for the next EXEC");
            IdleBuffers idle;
            client.set_last_interaction_s(10);
            idle.visit(client, 11000, false, false);
            require(kept(), "an active client keeps it");
            session.active = true;
            idle.visit(client, 20000, false, false);
            require(kept(), "and one whose transaction is open");
            session.active = false;
            idle.visit(client, 20000, false, true);
            require(kept(), "and one whose output is pinned");
            idle.visit(client, 20000, false, false);
            require(!session.pool && !session.arena && !session.queue.capacity() && !multi_recycled_bytes(&session),
                    "a silent client keeps nothing");
            require(!multi_release_idle(&session), "once");
            allocation_transaction(server, client, requests);
            require(kept(), "and it goes on as before");
            // The last EXEC has retired but its versions still hold it. Complete cleanup on both
            // sides of a new command. Neither can put the old state into the client's new pool.
            for (bool late : {false, true}) {
                auto* old = std::exchange(session.pool->idle, nullptr);
                old->recycling = session.pool;
                std::weak_ptr<MultiStatePool> generation = session.pool;
                idle.visit(client, 20000, false, false);
                require(!session.pool && !generation.expired(), "detached while cleanup still owns it");
                if (!late) recycle_multi_state(old);
                allocation_transaction(server, client, requests);
                if (late) recycle_multi_state(old);
                require(generation.expired() && kept(), "only the new pool remains");
            }
            std::puts("PASS execretain");
            return 0;
        }
        for (unsigned n : {8u, 32u}) for (unsigned value_size : {256u, 1024u})
          for (bool same_owner : {false, true}) {
            Client client(-1); client.set_id(910000 + n);
            std::vector<std::unique_ptr<Request>> requests;
            requests.push_back(std::make_unique<Request>(std::vector<std::string>{"MULTI"}));
            for (unsigned i = 0; i < n; ++i)
                requests.push_back(std::make_unique<Request>(std::vector<std::string>{"SET", key_on(server, same_owner ? 0 : i % 16, ("retain-small:" + std::to_string(i)).c_str()), std::string(value_size, 'v')}));
            requests.push_back(std::make_unique<Request>(std::vector<std::string>{"EXEC"}));
            allocation_transaction(server, client, requests);
            auto counts = allocation_transaction(server, client, requests);
            std::printf("allocations %u value=%u placement=%s IO=%zu owner=%zu\n", n, value_size,
                        same_owner ? "same" : "spread", counts.io.count, counts.owners.count);
        }
    } else if (mode == "small") {
        for (unsigned n : {8u, 32u}) {
            auto pool = std::make_shared<MultiStatePool>();
            auto* state = new MultiExecState;
            state->recycling = pool;
            for (unsigned i = 0; i < n; ++i) {
                auto command = std::make_unique<MultiCommand>();
                command->op = std::make_unique<Op>();
                command->op->sink().reserve(2048);
                state->commands.push_back(std::move(command));
            }
            recycle_multi_state(state);
            exec1s_allocated = {};
            for (unsigned pass = 0; pass < 3; ++pass) {
                state = std::exchange(pool->idle, nullptr);
                state->recycling = pool;
                state->commands.swap(state->spare_commands);
                for (auto& command : state->commands) {
                    // SmallBuf uses malloc, outside the existing new counter.
                    // A retained capacity check proves reserve cannot allocate.
                    require(command->op->reply.cap() >= 1024, "warmed small reply allocation retained");
                    command->op->sink().reserve(1024);
                    command->op->sink().advance(1024);
                }
                recycle_multi_state(state);
            }
            require(exec1s_allocated.count == 0, "8 and 32 small command recycle paths allocate zero");
            std::printf("%u small recycle allocations=%zu\n", n, exec1s_allocated.count);
        }
    } else require(false, "known scenario");
    std::puts("PASS execretain");
}
