// Included in CoreConcurrencyTest after hang12_checks.inc.
// Same-key monotonicity and RYOW are required. Cross-key reads may execute out of
// program order. The forced schedule MUST exhibit that relaxation with local hits,
// so a surviving connection-wide fence cannot make this battery pass vacuously.
// Two distinct keys on one foreign-owned shard isolate the local/owner boundary.
// The writer writes y before x; first-new/second-old is allowed for distinct keys.
// The same-key classes independently require each parser/planner/drain protection.
//
// Every variant drives the production paths: the fused parser (plain parse_and_dispatch, or the
// reordered r7_parse_and_dispatch with the reorder learner allocated as a reorder boot does), the
// executor's local lane drain with the matching demotion entry bound, owner task execution, ROB
// retirement. No timing and no sleeps: each step is one deterministic call. The scenario places the
// writer's two SETs between the step that executes one of the reads and the step that executes the
// other, which is exactly the window an owner thread on another CPU opens in production.
//
// Classes (each names the command that makes a read leave the local lane):
//   owner-read          STRLEN x; GET x; GET y   -- an owner-routed read of x: GET x follows it to the
//                                                   owner by key overlap, GET y (other key) did not
//   owner-read-mget     STRLEN x; GET x; MGET y  -- the same with a one-key MGET as the younger read
//   own-write           PERSIST x; GET x; GET y  -- the reader's own write of x (changes nothing:
//                                                   x has no TTL): RYOW sends GET x to the owner
//   exec-demote         GET x; GET y             -- GET x fails its local attempt (an owner's
//                                                   foreign-read scope on x, which is what a
//                                                   single-shard multi-key write holds) and is
//                                                   demoted at execution time; GET y executed local
//   owner-read-second   GET x; GETRANGE y 0 -1   -- an OLDER local read and a younger owner-routed
//                                                   read: the owner can run the younger one first
//   write-demotes-read  GET x; GET y; SET y r    -- the reader's younger write demotes the pending
//                                                   GET y (overlap) and leaves the older GET x local
//   control-other-key   SET c 1; GET x; GET y    -- the reader's write of another key c of the SAME
//                                                   shard demotes nothing: both GETs stay local and
//                                                   the order holds (passes on every build)
// Arms: plain and r7 (read-local 1), rl0 (read-local 0: the owner path, which must pass).
static void rlorder_cycle(const std::string& klass, const std::string& arm, uint32_t value_size) {
    const bool read_local = arm != "rl0";
    const bool r7 = arm == "r7";
    const bool key_order = read_local;
    const bool same_key = klass.ends_with("-same") || klass == "write-then-read";
    const bool hash_case = klass == "hash-same";
    const std::string variant = "rlorder-" + klass + "-" + arm + "-" + std::to_string(value_size);
    Fixture<true> f(false, 8, 16, 1, 6, read_local);
    command_bind_server(&f.server);
    std::string error;
    require(acl_initialize(f.server, f.server.cfg(), error), "rlorder default ACL");
    require(f.server.reorder_learning(), "shared owner cost table from Server::init");
    auto& reader = f.loops[f.io_id];
    if (read_local) {
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            auto& loop = f.loops[tid];
            ThreadCtx& thread = f.server.thread(tid);
            loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            auto& lane = loop.read_local_impl();
            lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
            lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
            require(lane.deferred.init(&f.server, &thread), "rlorder lane reclamation queue");
            thread.bind_read_local_retire_sink(*lane.deferred.sink());
            for (Shard* shard : thread.shards()) {
                if (hash_case)
                    require(shard->store().hash_view_cache_owner() != nullptr, "rlorder hash view cache");
                shard->store().configure_read_local(true, *lane.deferred.sink());
            }
            loop.bind_fused_completion(nullptr, [](void*, Client*) {});
        }
        f.io.fused_executor_ = &reader;
        f.io.refresh_notify_config();
        f.server.thread(f.io_id).set_read_local_lane_active(true);
        if (r7)
            reader.bind_read_local_demotion(
                &f.io, [](void* p, Client* c, const uint64_t* ids,
                          const ReadLocalFallbackReason* why, uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->r7_fused_demote_local_read_batch(c, ids, why,
                                                                                      n, demoted);
                });
        else
            reader.bind_read_local_demotion(
                &f.io, [](void* p, Client* c, const uint64_t* ids,
                          const ReadLocalFallbackReason* why, uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, why, n,
                                                                                 demoted);
                });
    } else {
        f.io.refresh_notify_config();
    }
    require(f.server.read_local_enabled() == read_local, "rlorder requested read-local arm");

    // x, y and c on one shard owned by thread 0 (the reader's IO is thread 7).
    const int32_t sid = f.server.thread(0).shards().front()->id();
    std::vector<std::string> same;
    for (uint32_t i = 0; same.size() < 3 && i < 200000; i++) {
        std::string name = "rlorder-" + std::to_string(i);
        if (f.server.router().shard_of(FlatStore::hash_key(slice(name))) == sid)
            same.push_back(name);
    }
    require(same.size() == 3 && f.server.worker_of_shard(sid) == 0 && f.io_id != 0,
            "rlorder three keys on one foreign-owned shard");
    const std::string x = same[0], y = same[1], c_key = same[2];

    std::vector<std::unique_ptr<Client>> clients;
    // The catalog outlives this server; the next one uses the same connection numbers.
    struct Leave {
        std::vector<std::unique_ptr<Client>>& all;
        ~Leave() { for (auto& c : all) command_client_disconnected(c.get()); }
    } leave{clients};
    auto connect = [&](uint64_t id) -> Client& {
        clients.push_back(std::make_unique<Client>(-1));
        Client& c = *clients.back();
        f.client(c);
        c.set_id(id);
        command_client_connected(&c, "127.0.0.1:28299", "127.0.0.1:28200", false, 1000);
        return c;
    };
    auto wire = [](std::initializer_list<std::string> args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& s : args) out += "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
        return out;
    };
    auto input = [&](Client& c, const std::string& text) {
        require(c.rpos() == c.rlen(), "rlorder input lands after the parsed prefix");
        if (c.rob().in_flight() == 0) c.reset_rbuf_at_quiescence();
        size_t available = 0;
        require(c.read_space_impl<false>(text.size(), available, true, 1u << 20, 0) != nullptr &&
                    available >= text.size(),
                "rlorder receive space");
        std::memcpy(c.rbuf() + c.rlen(), text.data(), text.size());
        c.commit_read(text.size());
    };
    auto parse = [&](Client& c) {
        for (unsigned pass = 0; pass < 8 && c.has_input(); ++pass) {
            if (r7)
                (void)f.io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
            else
                (void)f.io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
        }
        require(c.rpos() == c.rlen(), "rlorder the whole pipeline parses");
    };
    // S1 also services the worker's own local lane during drain_tasks.
    // Visiting the remote owner alone leaves the reader's IO unscheduled.
    auto owners = [&](bool remote_only = false) {
        for (int round = 0; round < 4; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                if (remote_only && tid != f.server.worker_of_shard(sid)) continue;
                f.loops[tid].service_multi_retries();
                f.loops[tid].service_atomic_deferred();
                f.loops[tid].service_xshard_retries();
                if (f.loops[tid].xshard_retries_.empty())
                    f.loops[tid].service_ordered_deferred();
                f.loops[tid].drain_tasks(true);
                // Large GETRANGE replies pause on the owner. Finish its slices even when
                // the reader's IO is deliberately withheld during the remote-only turn.
                auto& owner = f.loops[tid];
                while (owner.long_yield_pending_ && !owner.long_yield_pending_->empty())
                    require(owner.long_yield_rotation(false, true) == 1, "rlorder owner slice progress");
                f.loops[tid].flush_xshard_commits();
            }
    };
    auto lane = [&] { return read_local ? reader.drain_local_reads() : 0u; };
    uint32_t borrowed_replies = 0;
    auto retire = [&](Client& c) {
        std::vector<std::string> replies;
        c.rob().drain([&](Op& op) {
            if (op.has_scatter_state())
                xshard_retire(f.server, f.server.thread(f.io_id), f.io.ring_, c, op,
                              f.io.scatter_pool_, f.io_id, nullptr, nullptr, nullptr);
            std::string s;
            if (op.direct_len) s.assign(op.direct, op.direct_len);
            s.append(op.reply.data(), op.reply.size());
            if (op.reply_code_) {
                char b[64];
                s.append(b, format_reply_code(b, op.reply_code_, op.reply_ival_));
            }
            // Owner-served GET can carry only its bulk header in direct/reply. Mirror
            // write-back's borrowed payload and terminator before releasing the store pin.
            // In particular, a demoted 4 KiB GET borrows at the default 2048-byte cutover.
            if (op.zc_ptr) {
                require(op.zc_shard >= 0, "rlorder borrowed reply names its shard");
                s.append(op.zc_ptr, op.zc_len);
                s.append("\r\n");
                f.server.shard(op.zc_shard).store().unborrow(op.zc_ptr);
                op.zc_ptr = nullptr;
                ++borrowed_replies;
            }
            replies.push_back(s);
        });
        return replies;
    };
    // The hash cache caps the whole encoded view at 4096 bytes, including its
    // index and RESP framing. Keep the large hash value admissible; string
    // variants retain the full 4096-byte borrowed-reply case.
    const uint32_t payload_size = hash_case ? std::min(value_size, 3072u) : value_size;
    auto value = [&](const char* tag, const std::string& key) {
        std::string v = std::string(tag) + ":" + key + ":";
        if (v.size() < payload_size) v.append(payload_size - v.size(), 'p');
        return v;
    };
    auto bulk = [](const std::string& v) {
        return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
    };
    // The writer: another connection whose commands execute on the owner at once.
    Client& writer = connect(30);
    auto set = [&](const std::string& key, const std::string& v) {
        const std::string reply = command(f, writer, {Slice("SET"), slice(key), slice(v)});
        require(reply == "+OK\r\n" || reply.empty(), "rlorder writer SET");
    };
    for (const auto& key : {x, y, c_key}) set(key, value("old", key));

    auto hash_write = [&](const char* tag) {
        const std::string v = value(tag, x);
        const auto reply = command(f, writer, {Slice("HSET"), slice(x), Slice("f"), slice(v)});
        require(reply == ":0\r\n" || reply == ":1\r\n", "rlorder writer HSET");
    };
    auto hash_warm = [&] {
        require(command_lookup(Slice("HGET"))->flags & CmdFlags::ReadLocalHash,
                "rlorder hash registry must be armed before first lookup");
        for (unsigned i = 0; i < 2; ++i)
            command(f, writer, {Slice("HGET"), slice(x), Slice("f")});
        if (!f.server.shard(sid).store().hash_view_present(FlatStore::hash_key(slice(x)))) {
            auto* cache = f.server.shard(sid).store().hash_view_cache_owner();
            std::fprintf(stderr, "hash view missing; flags=%u enabled=%d cache=%p live=%llu\n",
                         command_lookup(Slice("HGET"))->flags, f.server.shard(sid).store().read_local_enabled(),
                         static_cast<void*>(cache), static_cast<unsigned long long>(cache->live.load()));
        }
        require(f.server.shard(sid).store().hash_view_present(FlatStore::hash_key(slice(x))),
                "rlorder same-hash view is armed");
    };
    if (hash_case) {
        command(f, writer, {Slice("DEL"), slice(x)});
        hash_write("old");
        hash_warm();
    }
    Client& r = connect(21);
    auto hits = [&]() -> uint64_t {
        return read_local ? f.server.thread(f.io_id).read_local_stats().hits : 0;
    };
    // Warm-up: the connection's first read arms its read-local tracking (writes published before
    // arming fence every read until they retire, which would hide the classes below).
    input(r, wire({"GET", c_key}));
    parse(r);
    for (unsigned pass = 0; pass < 16 && r.rob().in_flight(); ++pass) {
        lane();
        owners();
    }
    require(retire(r) == std::vector<std::string>{bulk(value("old", c_key))}, "rlorder warm-up");
    const uint64_t hits_before = hits();
    // The writer writes the SECOND-read key first and the FIRST-read key second.
    auto writer_pair = [&](const std::string& first_read, const std::string& second_read) {
        set(second_read, value("new", second_read));
        set(first_read, value("new", first_read));
    };
    if (klass.starts_with("partial-")) {
#include "rl12_partial_checks.inc"
    } else {
    // Program-ordered replies of the two value reads, wherever they sit in the pipeline.
    std::string first_read_key = x, second_read_key = y;
    size_t first_index = 0, second_index = 0, expected = 0;
    if (klass == "owner-read-same" || klass == "mget-same" || hash_case) {
        second_read_key = x;
        first_index = 0; second_index = 1; expected = 2;
        if (hash_case) {
            // First hash read has no view, so production Phase 4 routes it to its owner.
            auto& store = f.server.shard(sid).store();
            store.hash_view_drop(FlatStore::hash_key(slice(x)), HashViewDrop::Write);
            input(r, wire({"HGET", x, "f"})); parse(r);
            require(!r.rob().has_pending_read_local(), "rlorder older hash read reached owner");
            hash_warm();
            input(r, wire({"HGET", x, "f"})); parse(r);
        } else {
            input(r, wire({"GETRANGE", x, "0", "-1"}) +
                     (klass == "mget-same" ? wire({"MGET", x, y}) : wire({"GET", x})));
            parse(r);
        }
        // Check the parser's own protection independently of the redundant drain backstop.
        require(!r.rob().has_pending_read_local(), "rlkey parse must route the same-key younger read");
        lane();
        if (hash_case) hash_write("new"); else set(x, value("new", x));
    } else if (klass == "owner-read-second-same") {
        second_read_key = x;
        input(r, wire({"GET", x}) + wire({"GETRANGE", x, "0", "-1"})); parse(r);
        first_index = 0; second_index = 1; expected = 2;
        require(!r.rob().has_pending_read_local(), "rlkey planner must move the older same-key read");
        owners(true); set(x, value("new", x)); lane();
    } else if (klass == "write-then-read") {
        second_read_key = x;
        input(r, wire({"SET", x, value("new", x)}) + wire({"GET", x})); parse(r);
        first_index = second_index = 1; expected = 2;
        lane(); owners();
    } else if (klass == "owner-read" || klass == "owner-read-mget" || klass == "own-write" ||
        klass == "control-other-key") {
        const std::string head = klass == "own-write" ? wire({"PERSIST", x})
                                 : klass == "control-other-key" ? wire({"SET", c_key, "1"})
                                                                : wire({"STRLEN", x});
        const std::string tail = klass == "owner-read-mget" ? wire({"MGET", y}) : wire({"GET", y});
        input(r, head + wire({"GET", x}) + tail);
        parse(r);
        first_index = 1;
        second_index = 2;
        expected = 3;
        // Production order on one IO: parse, then the IO's own lane drain, while the owner (another
        // CPU) has not reached the older owner-routed work yet. The writer then runs on the owner.
        lane();
        writer_pair(x, y);
    } else if (klass == "exec-demote" || klass == "exec-demote-rev" || klass == "exec-demote-same") {
        if (klass == "exec-demote-same") second_read_key = x;
        // The two value sizes mirror the probe's 100 B and 4 KiB cells; `rev` swaps the keys' roles.
        if (klass == "exec-demote-rev") std::swap(first_read_key, second_read_key);
        input(r, wire({"GET", first_read_key}) + wire({"GET", second_read_key}));
        parse(r);
        first_index = 0;
        second_index = 1;
        expected = 2;
        FlatStore& store = f.server.shard(sid).store();
        const uint64_t hash = FlatStore::hash_key(slice(first_read_key));
        // An owner's foreign-read scope on the first key only (a same-owner multi-key write holds
        // one over all of its keys; the scheduling of the real race leaves the second key's
        // capture outside it). The first local attempt must fail and demote.
        if (read_local) store.foreign_read_scope_open(hash);
        lane();
        if (read_local) store.foreign_read_scope_close(hash);
        if (klass == "exec-demote-same")
            require(!r.rob().has_pending_read_local(), "rlkey failure closes over younger same-key read");
        writer_pair(first_read_key, second_read_key);
    } else if (klass == "owner-read-second") {
        input(r, wire({"GET", x}) + wire({"GETRANGE", y, "0", "-1"}));
        parse(r);
        first_index = 0;
        second_index = 1;
        expected = 2;
        // The owner (another CPU) runs before the IO drains its lane.
        owners(true);
        require(r.rob().has_pending_read_local() == read_local, "rlorder remote owner precedes IO");
        writer_pair(x, y);
        lane();
    } else if (klass == "write-demotes-read") {
        input(r, wire({"GET", x}) + wire({"GET", y}) + wire({"SET", y, "r"}));
        parse(r);
        first_index = 0;
        second_index = 1;
        expected = 3;
        owners(true);
        require(r.rob().has_pending_read_local() == read_local, "rlorder remote owner precedes IO");
        writer_pair(x, y);
        lane();
    } else {
        require(false, "rlorder unknown class");
    }
    for (unsigned pass = 0; pass < 16 && r.rob().in_flight(); ++pass) {
        lane();
        owners();
    }
    const std::vector<std::string> replies = retire(r);
    require(replies.size() == expected, "rlorder every reply retired");
    auto decode = [&](const std::string& reply, const std::string& key) {
        std::string body = reply;
        if (body.rfind("*1\r\n", 0) == 0) body = body.substr(4);  // one-key MGET
        if (klass == "mget-same" && body.rfind("*2\r\n", 0) == 0) {
            body = body.substr(4);
            const auto end = body.find("\r\n");
            const size_t n = std::stoul(body.substr(1, end - 1));
            body.resize(end + 2 + n + 2);  // first member is x; the second is checked below
        }
        if (body == bulk(value("old", key))) return 0;
        if (body == bulk(value("new", key))) return 1;
        return -1;
    };
    const int first = decode(replies[first_index], first_read_key);
    const int second = decode(replies[second_index], second_read_key);
    const uint64_t local_hits = hits() - hits_before;
    std::printf("ARMED rlorder %s (%u-byte payload): first read %s=%s, second read %s=%s, local hits %llu, borrowed replies %u\n",
                variant.c_str(), payload_size, first_read_key.c_str(),
                first < 0 ? "?" : first ? "new" : "old", second_read_key.c_str(),
                second < 0 ? "?" : second ? "new" : "old",
                static_cast<unsigned long long>(local_hits), borrowed_replies);
    require(first >= 0 && second >= 0, "rlorder replies carry the old or the new value");
    if (klass == "control-other-key" && read_local)
        require(local_hits == 2, "rlorder a write of another key leaves both GETs local");
    if (read_local) {
        const ReadLocalStats& stats = f.server.thread(f.io_id).read_local_stats();
        require(stats.fallback_order_fence == 0 && stats.order_fence_opens == 0,
                "rlorder no connection-wide order fence");
        if (!same_key)
            require(local_hits > 0, "rlorder disjoint reads must be served locally");
    }
    const bool expect_regression = key_order && !same_key && klass != "control-other-key";
    if (first == 1 && second == 0 && !expect_regression)
        std::fprintf(stderr,
                     "rlorder %s: the second read returned the OLD %s after the first read "
                     "returned the NEW %s (the writer wrote %s first)\n",
                     variant.c_str(), second_read_key.c_str(), first_read_key.c_str(),
                     second_read_key.c_str());
    require((first == 1 && second == 0) == expect_regression,
            "rlorder forced cross-key relaxation or same-key order missing");
    if (klass == "write-then-read") require(second == 1, "rlkey read sees its own SET");
    if (klass == "mget-same")
        require(replies[second_index] == "*2\r\n" + bulk(value("new", x)) + bulk(value("old", y)),
                "rlkey whole same-key MGET reply");
    if (klass == "exec-demote-same") {
        // Isolate the drain backstop from the planner's redundant transitive closure. The normal
        // execution-failure schedule above already checks that closure. Here production ROB and
        // task publication create an older owner / younger local boundary after both admissions.
        // Without this boundary NC_DRAIN is masked by the planner (both GETs move together).
        Client& b = connect(22);
        input(b, wire({"GET", x})); parse(b); lane(); owners(); retire(b);
        input(b, wire({"GET", x}) + wire({"GET", x})); parse(b);
        const uint64_t id = b.rob().flush_id();
        require(b.rob().pending_read_local(id) && b.rob().pending_read_local(id + 1),
                "rlkey drain witness has two admitted local reads");
        b.rob().publish_pending_read_local_to_owner(id);
        reader.note_local_read_demoted(b.rob().at(id));
        require(f.server.thread(0).post_task_quiet(f.io_id, Task{&b, id, -1, nullptr},
                                                  f.server.thread(f.io_id).sig()),
                "rlkey drain witness publishes older owner task");
        lane();
        require(b.rob().at(id + 1).state.load(std::memory_order_acquire) != OpState::Done &&
                    !b.rob().pending_read_local(id + 1),
                "rlkey drain must reject younger same-key local read");
        owners(); retire(b);
    }
    for (uint32_t shard = 0; shard < f.server.nshards(); ++shard)
        require(f.server.shard(shard).store().outstanding_borrows() == 0,
                "rlorder retirement released every borrowed reply");
    }

    for (auto& c : clients) script_window_forget(f.server, f.io_id, *c);
    if (hash_case)
        for (uint32_t sid = 0; sid < f.server.nshards(); ++sid)
            f.server.shard(sid).store().hash_view_clear_all();
    if (read_local) f.leave_read_local();
    if (read_local)
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            f.loops[tid].read_local_impl().deferred.drain_shutdown();
            for (Shard* shard : f.server.thread(tid).shards())
                shard->store().configure_read_local(false, {});
        }
    for (auto& c : clients) f.server.thread(f.io_id).release_wb_slot(c->wb_slot());
    f.io.scatter_pool_.reap_deferred();
    acl_shutdown();
    command_bind_server(nullptr);
    std::printf("PASS rlorder %s\n", variant.c_str());
}
