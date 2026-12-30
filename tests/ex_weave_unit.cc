#include <cstdint>
#include "src/core/scan_spread.h"
#define TOMO_OWNER_BATCH_TEST
#include "owner_prefetch_unit.cc"

void tomo::CoreConcurrencyTest::batch_checks() {
    require(command_registry_init(false), "registry");
    // Render the actual command handlers on the eight-thread 6:2 fixture, no sockets.
    {
        Fixture f(ThreadMode::Fused, false);
        command_bind_server(&f.server);
        auto render = [&](std::initializer_list<Slice> args) {
            Op op;
            for (auto arg : args) require(op.push_arg(arg), "diagnostic argument");
            command_lookup(op.arg(0))->handler(f.server.shard(0), op);
            return std::string(op.reply.data(), op.reply.size());
        };
        auto& stat = f.server.ex_weave_stats(6);
        for (unsigned i = 0; i < std::size(stat.counts); ++i) {
            auto& word = stat.counts[stat.slot(i)];
            word.store(100 + i);
            const bool ordinary = i != 4 && i != 9 && i != 10;
            require((uintptr_t(&word) / kCacheLine == uintptr_t(&stat) / kCacheLine) == ordinary,
                    "one counter line for an ordinary gather");
        }
        for (unsigned i = 0; i < std::size(stat.counts); ++i)
            require(f.server.ex_weave_total(i) == 100 + i, "all INFO counters stay distinct");
        // DEBUG permissions are exercised through the ordinary boot configuration.
        f.server.cfg_.enable_debug_command = DebugCommandMode::Yes;
        for (const char* word : {"EX-WEAVE", "EX-WEAVE-STATE", "LONG-YIELD", "LONG-YIELD-SCAN", "LONG-YIELD-QUANTUM", "LONG-YIELD-RULE"}) {
            const auto reply = render({Slice("DEBUG"), Slice(word), Slice("1")});
            require(reply.find("-ERR") == 0 && reply.find("unknown subcommand") != std::string::npos,
                    "removed study word is an unknown subcommand");
        }
        auto info = render({Slice("INFO"), Slice("STATS")});
#ifdef TOMO_EX_WEAVE_INFO_BLOAT
        // Negative control prints one old-style line per provisionable owner.
        for (unsigned i = 0; i < kMaxThreads; ++i)
            info += "ex_weave_owner_" + std::to_string(i) + "_mode:0\r\n";
#endif
        size_t bytes = 0, lines = 0;
        for (size_t pos = 0; (pos = info.find("ex_weave_", pos)) != std::string::npos;) {
            const auto end = info.find("\r\n", pos);
            bytes += end + 2 - pos; ++lines; pos = end + 2;
        }
        require(bytes < 1024, "weave INFO contribution below 1024 bytes");
        require(lines == 11 && info.find("ex_weave_owner_") == std::string::npos, "INFO has totals only");
        std::printf("INFO STATS: %zu bytes about the staged prefetch\n", bytes);
        command_bind_server(nullptr);
    }
    for (auto mode : {ThreadMode::Fused})
    for (bool local : {false, true}) {
        Fixture f(mode, local);
        // S2 starts every unseen shape late. Seed ordinary commands on this
        // owner only, leaving LRANGE and HGETALL cold for the long controls.
        auto& history = f.server.reorder_learning()->workers[f.owner].table;
        for (auto name : {"GET", "SET", "DEL", "INCR", "HGET", "MGET", "MSET"}) {
            const auto id = command_lookup(Slice(name))->id;
            for (unsigned w = 0; w < cost::widths; ++w)
                history.cells[id * cost::widths + w].observe(0,32);
        }
        command_bind_server(&f.server);

        f.loop.refresh_live_config();
        Client c(-1);
        f.client(c, 31);
        const std::string small = f.key(), large = f.key(), missing = f.key();
        const std::string expired = f.key(), wrong = f.key(), tomb = f.key();
        const std::string a(64, 'a'), b(2048, 'b');
        enum class Hints { Batch, None, Staged };
        auto run = [&](std::initializer_list<std::vector<Slice>> commands, Hints hints = Hints::Batch) {
            Task batch[32];
            unsigned n = 0;
            for (const auto& args : commands) {
                // Fixture prepare accepts an initializer_list; these tests use up to three args.
                batch[n++] = args.size() == 2 ? f.prepare(c, {args[0], args[1]})
                                             : f.prepare(c, {args[0], args[1], args[2]});
            }
            if (hints == Hints::Staged) f.loop.prefetch_weave_batch(batch, n);
            if (hints == Hints::None) f.loop.exec_batch_body(batch, n);
            else f.loop.exec_batch(batch, n);
            std::vector<std::string> replies;
            for (unsigned i = 0; i < n; ++i) {
                auto& op = c.rob().at(batch[i].op_id);
                require(op.state.load() == OpState::Done, "completed weave batch");
                replies.emplace_back(op.reply.data(), op.reply.size());
            }
            c.rob().drain([](Op&) {});
            return replies;
        };
        const auto S = slice(small), L = slice(large), M = slice(missing);
        std::vector<std::string> baseline;
        auto& store = f.server.shard(f.sid()).store();
        unsigned floor_serial = 0;
        auto fill = [&](FlatStore& target, unsigned size) {
            while (target.size() < size) {
                const auto key = "weave-floor-" + std::to_string(floor_serial++);
                require(target.insert(FlatStore::hash_key(slice(key)), target.make_set_string(slice(key), Slice("v"))) ==
                        FlatStore::InsertResult::Inserted, "floor seed");
            }
        };
        fill(store, 1024); f.server.shard(f.sid()).publish_size();
        // Stop exactly at resize admission: subsequent sweeps inspect both physical tables.
        for (bool resizing : {false, true}) {
            if (resizing) {
                for (unsigned i = 0; !store.rehashing() && i < 10000; ++i) {
                    const auto key = f.key();
                    require(store.insert(FlatStore::hash_key(slice(key)),
                        store.make_set_string(slice(key), slice(a))) == FlatStore::InsertResult::Inserted,
                        "populate until incremental rehash");
                }
                require(store.rehashing(), "incremental rehash is active");
                Task hints[2] = {f.prepare(c, {Slice("GET"), S}), f.prepare(c, {Slice("GET"), L})};
                const auto before = f.server.ex_weave_total(0);
                f.loop.prefetch_weave_batch(hints, 2);
                f.loop.prefetch_owner_batch(hints, 2);
                require(store.rehashing() && f.server.ex_weave_total(0) > before,
                        "owner sweeps active dual tables without advancing migration");
                // Whichever table holds it: the hint names the object that the command will find.
                for (const auto& key : {small, large}) {
                    const auto hash = FlatStore::hash_key(slice(key));
                    require(store.prefetch_object(hash) == store.find(hash, slice(key)), "hint names the object");
                }
                require(!store.prefetch_object(FlatStore::hash_key(M)) ||
                            !store.find(FlatStore::hash_key(M), M), "a hint decides nothing");
                f.loop.exec_batch(hints, 2);
                c.rob().drain([](Op&) {});
            }
            for (auto hints : {Hints::None, Hints::Batch, Hints::Staged}) {
                const bool on = hints == Hints::Staged;
                run({{Slice("SET"), S, slice(a)}, {Slice("SET"), L, slice(b)}});
                run({{Slice("SET"), slice(expired), slice(b)},
                     {Slice("LPUSH"), slice(wrong), Slice("item")},
                     {Slice("SET"), slice(tomb), slice(a)}, {Slice("DEL"), slice(tomb)}});
                store.set_expire(FlatStore::hash_key(slice(expired)), slice(expired), 1);
                const auto before = f.server.ex_weave_total(2);
                const auto objects = f.server.ex_weave_total(0);
                const auto lines = f.server.ex_weave_total(1);
                const auto writes = f.server.ex_weave_total(4);
                auto replies = run({{Slice("GET"), S}, {Slice("GET"), L}, {Slice("GET"), M},
                                    {Slice("GET"), slice(expired)}, {Slice("GET"), slice(wrong)},
                                    {Slice("GET"), slice(tomb)},
                                    {Slice("SET"), L, slice(b)}, {Slice("DEL"), S},
                                    {Slice("GET"), S}, {Slice("SET"), L, slice(a)},
                                    {Slice("GET"), L}}, hints);
                if (hints == Hints::None) baseline = replies;
                else require(replies == baseline, "hints change no reply, no deletion and no replacement");
                require(f.server.ex_weave_total(2) == before + on, "weave batch counter");
                if (on) require(f.server.ex_weave_total(0) > objects, "object hints ran");
                require((f.server.ex_weave_total(4) > writes) == bool(on && !local),
                        "write intent only on unarmed external SET");
                if (on) require(f.server.ex_weave_total(1) > lines, "value hints ran");
            }
        }
        // Hashes of every size, embedded, packed and expanded, read whole and by field.
        for (unsigned fields : {1u, 8u, 9u, 40u, 200u}) {
            const auto name = f.key();
            auto finish = [&](const Task& task) {
                auto& op = c.rob().at(task.op_id);
                for (unsigned i = 0; i < 4096 && op.state.load() != OpState::Done; ++i) {
                    f.loop.long_yield_begin_rotation();
                    f.loop.long_yield_rotation();
                }
                require(op.state.load() == OpState::Done, "hash command completes");
                return std::string(op.reply.data(), op.reply.size());
            };
            for (unsigned i = 0; i < fields; ++i) {
                const auto field = "field" + std::to_string(i), value = std::string(100, char('a' + i % 26));
                Task one = f.prepare(c, {Slice("HSET"), slice(name), slice(field), slice(value)});
                f.loop.exec_batch_body(&one, 1);
                finish(one);
                c.rob().drain([](Op&) {});
            }
            std::vector<std::string> plain, hinted;
            for (auto* replies : {&plain, &hinted}) {
                Task batch[4] = {f.prepare(c, {Slice("HGETALL"), slice(name)}),
                                 f.prepare(c, {Slice("HGET"), slice(name), Slice("field0")}),
                                 f.prepare(c, {Slice("GET"), L}), f.prepare(c, {Slice("HGETALL"), slice(name)})};
                if (replies == &plain) f.loop.exec_batch_body(batch, 4);
                else f.loop.exec_batch(batch, 4);
                for (const auto& task : batch) replies->push_back(finish(task));
                c.rob().drain([](Op&) {});
            }
            require(plain == hinted && plain[0].size() > fields * 100, "the way to a hash changes no reply");
            const auto* object = store.find(FlatStore::hash_key(slice(name)), slice(name));
            if (object->encoding() == Enc::Extern) {
                const auto& value = *static_cast<const HashVal*>(
                    static_cast<const CompactValue*>(object->external_ptr()));
                uint32_t all = 0, one = 0;
                while (hash_prefetch(value, all, true)) require(++all < 6, "the way has an end");
                while (hash_prefetch(value, one, false)) require(++one < 3, "a field needs no rows");
                require(value.encoding() == CollectionEncoding::Compact || all >= one, "steps");
            }
        }
        for (unsigned length : {64u, 256u, 1024u, 2048u, 65536u}) {
            const auto key = f.key();
            const std::string value(length, 'v');
            auto* object = store.make_set_string(slice(key), slice(value));
            require(store.insert(FlatStore::hash_key(slice(key)), object) == FlatStore::InsertResult::Inserted,
                    "value cap fixture");
            const auto bytes = object->str_value();
            const auto expected = std::min<uint64_t>(17, (reinterpret_cast<uintptr_t>(bytes.p) % 64 + length + 63) / 64);
            for (bool intent : {false, true}) {
                uint64_t lines = 0, writes = 0;
                store.prefetch_weave_value(object, slice(key), intent, length, lines, writes);
                require(lines == (local && intent ? 0 : expected), "length-aware line cap; armed SET omits old value");
                require(writes == (intent && !local && object->encoding() == Enc::Extern ? expected : 0), "write line cap");
            }
        }
        if (local) {
            // Exercise the actual batch sweep on SET-only traffic: key hints move,
            // old-value counters do not. Hints remain owner-only until execution.
            const std::string value(256, 's');
            run({{Slice("SET"), S, slice(value)}, {Slice("SET"), L, slice(value)}});
            Task batch[2] = {f.prepare(c, {Slice("SET"), S, slice(value)}),
                             f.prepare(c, {Slice("SET"), L, slice(value)})};
            auto* cache = f.loop.read_local_impl().deferred.sink()->block_cache;
            const auto keys_before = cache->owner_counters[KvBlockCache::KeyHints];
            const auto lines_before = f.server.ex_weave_total(1);
            f.loop.prefetch_weave_batch(batch, 2);
            require(cache->owner_counters[KvBlockCache::KeyHints] > keys_before &&
                        f.server.ex_weave_total(1) == lines_before,
                    "armed SET-only batch warms keys without old values");
            f.loop.exec_batch(batch, 2);
            c.rob().drain([](Op&) {});
        }
        // Every batch of plain commands enters its prefetch once, a single command never.
        auto entered = f.passes();
        run({{Slice("GET"), L}});
        require(f.passes() == entered, "one command alone has nothing to overlap with");
        run({{Slice("GET"), L}, {Slice("GET"), S}});
        require(f.passes() == entered + 1, "a batch does, once");
        // The staged prefetch asks in a shard of a few keys, too: how many make it worth asking would depend
        // on the caches of the machine and on the size of the values, and where they are near it costs nothing.
        store.clear(); fill(store, 2); f.server.shard(f.sid()).publish_size();
        run({{Slice("SET"), L, Slice("l")}, {Slice("SET"), S, Slice("s")}});
        const auto objects_few = f.server.ex_weave_total(0);
        run({{Slice("GET"), L}, {Slice("GET"), S}}, Hints::Staged);
        require(f.server.ex_weave_total(0) == objects_few + 4, "hints in a shard of a few keys");
        fill(store, 1024); f.server.shard(f.sid()).publish_size();
        // Genuine MGET/MSET fragments on two shards belonging to this owner.
        const auto other_sid = f.server.thread(f.owner).shards().back()->id();
        require(other_sid != f.sid(), "second owner-local shard");
        std::string other;
        for (unsigned k = 0; other.empty() && k < 10000; ++k) {
            auto candidate = "fragment-other-" + std::to_string(k);
            if (f.server.router().shard_of(FlatStore::hash_key(slice(candidate))) == other_sid)
                other = candidate;
        }
        require(!other.empty(), "find second shard key");
        auto& other_store = f.server.shard(other_sid).store();
        require(other_store.insert(FlatStore::hash_key(slice(other)),
            other_store.make_set_string(slice(other), slice(b))) == FlatStore::InsertResult::Inserted,
            "seed other fragment shard");
        fill(other_store, 1024); f.server.shard(other_sid).publish_size();
        bool fragment_rehash_checked[2] = {};
        for (bool atomic : {false, true}) for (bool write : {false, true})
        for (unsigned count : {2u, 8u, 32u}) {
            run({{Slice("SET"), L, slice(b)}, {Slice("SET"), slice(expired), slice(b)},
                 {Slice("DEL"), M}, {Slice("DEL"), slice(wrong)},
                 {Slice("LPUSH"), slice(wrong), Slice("item")}});
            store.set_expire(FlatStore::hash_key(slice(expired)), slice(expired), 1);
            std::vector<std::string> keys;
            keys.reserve(count);
            for (unsigned k = 0; k < count; ++k)
                keys.push_back(k == count - 1 ? other :
                    k % 4 == 0 ? large : k % 4 == 1 ? missing : k % 4 == 2 ? expired : wrong);
            std::string baseline_fragment;
            for (bool on : {false, true}) {
                f.server.set_atomic_enabled(atomic);
                ScatterArenaPool pool;
                Op* carrier = c.rob().acquire<false>();
                require(carrier != nullptr, "fragment ROB");
                Op& op = *carrier;
                require(op.push_arg(write ? Slice("MSET") : Slice("MGET")), "fragment command");
                for (const auto& key : keys) {
                    require(op.push_arg(slice(key)), "fragment key");
                    if (write) require(op.push_arg(slice(b)), "fragment value");
                }
                op.spec = command_lookup(op.arg(0));
                op.state.store(OpState::Issued);
                const auto id = c.rob().dispatch_id();
                c.rob().publish();
                ScatterDispatch dispatch;
                require(xshard_prepare(f.server, op, pool, 0, c.id(), dispatch, false) ==
                        ScatterPrepare::Ready, "prepare fragment");
                op.attach_scatter_state(dispatch.state);
                c.atomic_group_started();
                Task tasks[2] = {{&c, id, f.sid(), dispatch.state}, {&c, id, other_sid, dispatch.state}};
                WeaveKey found[128];
                const auto n = xshard_weave_keys(tasks[0], op, f.sid(), found, 128);
                require(n == count - 1, "fragment accessor selects exact shard count");
                for (unsigned k = 0; k < n; ++k)
                    require(f.server.router().shard_of(found[k].hash) == f.sid() &&
                            found[k].write == write, "fragment accessor selects owner keys and intent");
                if (on && count == 32) {
                    if (!fragment_rehash_checked[write]) {
                        for (unsigned k = 0; !store.rehashing() && k < 20000; ++k) {
                            const auto key = f.key();
                            require(store.insert(FlatStore::hash_key(slice(key)),
                                store.make_set_string(slice(key), slice(a))) ==
                                FlatStore::InsertResult::Inserted, "fragment rehash seed");
                        }
                        require(store.rehashing(), "fragment incremental rehash active");
                        fragment_rehash_checked[write] = true;
                    }
                    const bool rehash_before = store.rehashing();
                    Task crowded[5] = {tasks[0], tasks[0], tasks[0], tasks[0], tasks[0]};
                    const auto before_cap = f.server.ex_weave_total(6);
                    const auto covered = f.loop.prefetch_weave_batch(crowded, 5);
                    require(covered == 5 && f.server.ex_weave_total(6) == before_cap + 128,
                            "the task that fills the key window stays in this batch");
                    require(store.rehashing() == rehash_before, "fragment hints do not advance rehash");
                }
                const auto fragments = f.server.ex_weave_total(5);
                const auto swept_keys = f.server.ex_weave_total(6);
                // A batch asks for the keys of its fragments by itself. The body alone does not.
                if (on && count == 8 && !write && !atomic) {
                    Task mixed[5] = {f.prepare(c, {Slice("GET"), L}),
                        f.prepare(c, {Slice("INCR"), S}),
                        f.prepare(c, {Slice("HGET"), slice(wrong), Slice("field")}), tasks[0], tasks[1]};
                    f.server.shard(other_sid).publish_size();
                    f.loop.exec_batch(mixed, 5);
                } else if (on) f.loop.exec_batch(tasks, 2);
                else f.loop.exec_batch_body(tasks, 2);
                f.loop.flush_xshard_commits();
                require(op.state.load() == OpState::Done, "fragment completes");
                const bool fragment_on = on;
                require(f.server.ex_weave_total(5) == fragments + (fragment_on ? 2 : 0) &&
                        f.server.ex_weave_total(6) == swept_keys + (fragment_on ? count : 0),
                        "fragment sweeps counted exactly once");
                xshard_retire(f.server, f.server.thread(0), f.loop.ring_, c, op, pool, 0,
                              nullptr, nullptr, nullptr);
                const std::string reply(op.reply.data(), op.reply.size());
                if (!on) baseline_fragment = reply;
                else require(reply == baseline_fragment, "fragment replies unchanged");
                c.rob().drain([](Op&) {});
                f.loop.atomic_cleanup_cycle(256);
                pool.reap_deferred();
            }
        }
        f.server.set_atomic_enabled(true);
        // No test budget overrides in this translation unit: prove fresh-boot admission.
#if defined(__AVX512F__)
        constexpr unsigned vector_bytes = 64;
#elif defined(__AVX2__)
        constexpr unsigned vector_bytes = 32;
#else
        constexpr unsigned vector_bytes = 8;
#endif
        slices::targets[slices::Bits] = {};
        require(f.loop.long_yield_limit_ == vector_bytes && f.loop.long_yield_scan_limit_ == 1 &&
                kLongYieldRule == 2, "built-in long budgets");
        const auto bitkey = f.key();
        const std::string bitvalue(262145, char(255));
        run({{Slice("SET"), slice(bitkey), slice(bitvalue)}});
        Task bit_task = f.prepare(c, {Slice("BITCOUNT"), slice(bitkey)});
        f.loop.exec_batch_prefetched(&bit_task, 1);
        require(c.rob().at(bit_task.op_id).state.load() != OpState::Done,
                "boot BITCOUNT suspends above 262144 bytes");
        // S3 starts with one native vector and can learn larger issues.
        for (unsigned i = 0; i < bitvalue.size() / vector_bytes + 1 &&
                c.rob().at(bit_task.op_id).state.load() != OpState::Done; ++i) {
            f.loop.long_yield_begin_rotation(); f.loop.long_yield_rotation();
        }
        require(c.rob().at(bit_task.op_id).state.load() == OpState::Done &&
                std::string(c.rob().at(bit_task.op_id).reply.data(), c.rob().at(bit_task.op_id).reply.size()) ==
                    ":2097160\r\n", "boot BITCOUNT resumes with exact result");
        c.rob().drain([](Op&) {});
        f.loop.long_yield_rotation(true);
        const auto cursor = std::to_string(ScanCursor{unsigned(f.sid()), unsigned(f.sid()), 0, true}.encode());
        Task scan_task = f.prepare(c, {Slice("SCAN"), slice(cursor), Slice("COUNT"), Slice("512")});
        auto& scan_op = c.rob().at(scan_task.op_id);
        scan_op.hash = std::stoull(cursor);
        const auto scan_slices = f.server.long_yield_scan_stats(f.owner).slices.load();
        f.loop.exec_batch_prefetched(&scan_task, 1);
        require((scan_op.state.load() != OpState::Done) == (mode == ThreadMode::Fused),
                "boot SCAN slices only fused");
        require((f.server.long_yield_scan_stats(f.owner).slices.load() > scan_slices) ==
                (mode == ThreadMode::Fused), "boot SCAN slice evidence by mode");
        for (unsigned i = 0; i < (1u << 20) && scan_op.state.load() != OpState::Done; ++i) {
            f.loop.long_yield_begin_rotation(); f.loop.long_yield_rotation();
        }
        require(scan_op.state.load() == OpState::Done, "boot SCAN completes");
        c.rob().drain([](Op&) {}); f.loop.long_yield_rotation(true);
        // Metadata naming a different owner must be rejected before any table walk.
        Task batch[2] = {f.prepare(c, {Slice("GET"), L}), f.prepare(c, {Slice("GET"), L})};
        const int32_t moved = f.sid();
        const uint32_t destination = mode == ThreadMode::Fused ? 1 : 7;
        bool destination_pending = false;
        f.server.bind_owner_notify_pending(destination, &destination_pending);
        ReadLocalDeferredQueue destination_queue;
        if (local) {
            require(destination_queue.init(&f.server, &f.server.thread(destination)), "destination QSBR");
            f.server.thread(destination).bind_read_local_retire_sink(*destination_queue.sink());
            f.server.thread(f.owner).bind_read_local_retire_sink(*f.loop.read_local_impl().deferred.sink());
        }
        require(f.server.reserve_shard_capacity(destination, 1), "reserve migration capacity");
        require(f.server.transfer_shard_quiesced(moved, f.owner, destination), "move shard");
        batch[0].shard = batch[1].shard = moved;
        auto objects = f.server.ex_weave_total(0), lines = f.server.ex_weave_total(1);
        f.loop.prefetch_owner_batch(batch, 2);
        f.loop.prefetch_weave_batch(batch, 2);
        require(f.server.ex_weave_total(0) == objects && f.server.ex_weave_total(1) == lines,
                "stale owner excluded");
        require(f.server.reserve_shard_capacity(f.owner, 1), "reserve return migration");
        require(f.server.transfer_shard_quiesced(moved, destination, f.owner), "restore fixture owner");
        // The first part can still be local while another part has moved. Both keys exist:
        // a stale probe would count two extra object lines even with local reads armed.
        {
            ScatterArenaPool pool;
            auto task = f.prepare(c, {Slice("MGET"), L, slice(other)});
            auto& op = c.rob().at(task.op_id);
            ScatterDispatch dispatch;
            dispatch.by_worker = true;
            require(xshard_prepare(f.server, op, pool, 0, c.id(), dispatch) == ScatterPrepare::Ready &&
                        dispatch.nshards == 1, "one task spanning two shards");
            task.scatter = dispatch.state;
            task.shard = xshard_dispatch_shard(dispatch, 0);
            const auto later = task.shard == moved ? other_sid : moved;
            auto probe = [&](unsigned expected) {
                const auto before = f.server.ex_weave_total(0);
                const auto keys = f.server.ex_weave_total(6);
                require(f.loop.prefetch_weave_batch(&task, 1, false) == 1 &&
                            f.server.ex_weave_total(6) == keys + 2 &&
                            f.server.ex_weave_total(0) == before + expected,
                        "count both keys but probe only owned parts");
            };
            probe(4);
            require(f.server.transfer_shard_quiesced(later, f.owner, destination), "move later part");
            probe(2);
            require(f.server.transfer_shard_quiesced(later, destination, f.owner), "return later part");
            probe(4);
            uint16_t shards[2];
            bool split = false;
            require(xshard_open_unit(f.server, task, f.owner, shards, split) == 2 && !split,
                    "open both local parts before the next gather");
            Task opened[2] = {task, task};
            opened[1].shard = later;
            const auto before = f.server.ex_weave_total(0);
            const auto fragments = f.server.ex_weave_total(5);
            const auto keys = f.server.ex_weave_total(6);
            require(f.loop.prefetch_weave_batch(opened, 2, false) == 2 &&
                        f.server.ex_weave_total(0) == before + 4 &&
                        f.server.ex_weave_total(5) == fragments + 2 &&
                        f.server.ex_weave_total(6) == keys + 2,
                    "each opened part now names only its own key");
            xshard_abandon_unpublished(task.scatter, pool, 0);
        }
        if (local) destination_queue.drain_shutdown();
        f.server.bind_owner_notify_pending(destination, nullptr);
        command_bind_server(nullptr);
    }
    std::puts("PASS ex weave");
}
int main() { tomo::CoreConcurrencyTest::batch_checks(); }
