// Use the wave 1 eight-worker, 16-shard in-memory fixture and production D6 scope.
#define TOMO_PROBEADAPTER_TEST
#define TOMO_FOREIGN_READ_SAFETY_TEST
#define main wave1_fixture_main
#include "v13_d_w5_native.cc"
#undef main
#include <functional>
#include <sys/wait.h>

namespace tomo {
struct CoreConcurrencyTest {
    using R = ReadLocalFallbackReason;
    using F = FusedDrainTest;
    using Store = FlatStore;
    static void require(bool ok, const char* why) { F::check(ok, why); }

    F f;
    ExLoop reader;
    inline static std::function<void()> action;
    inline static unsigned walks, copies;
    static void captured(const Store&) {
        if (++walks == 1 && action) action();
    }
    static void copied() {
        if (++copies == 1 && action) action();
    }
    void arm(std::function<void()> fn, bool after_copy = false) {
        walks = copies = 0;
        action = std::move(fn);
        Store::test_read_local_captured = after_copy ? count_walk : captured;
        ExLoop::test_local_read_copied_ = after_copy ? copied : count_copy;
    }
    static void count_walk(const Store&) { ++walks; }
    static void count_copy() { ++copies; }
    void disarm() {
        Store::test_read_local_captured = nullptr;
        ExLoop::test_local_read_copied_ = nullptr;
        action = {};
    }

    static uint64_t hash(const std::string& k) { return Store::hash_key(Slice(k)); }
    int sid(const std::string& k) { return f.server->router().shard_of(hash(k)); }
    Store& store(const std::string& k) { return f.server->shard(sid(k)).store(); }
    std::string key(int shard, std::string prefix, const std::string& avoid = {}) {
        for (unsigned i = 0; i < kNumBuckets; ++i) {
            auto name = prefix + std::to_string(i);
            if (sid(name) == shard && (avoid.empty() ||
                Store::foreign_read_filter_index(hash(name)) != Store::foreign_read_filter_index(hash(avoid))))
                return name;
        }
        require(false, "bounded key placement");
        return {};
    }
    void seed(const std::string& k, int value) {
        auto* obj = kvobj_new_int(Slice(k), value);
        require(obj && store(k).insert(hash(k), obj) == Store::InsertResult::Inserted, "seed");
    }
    struct Decision {
        std::atomic<uint64_t> epoch{0};
        std::atomic<uint32_t> refs{0};
        std::atomic<bool> aborted{false};
    };
    void* prepare(const std::string& k, Decision& d) {
        void* rec = nullptr;
        require(store(k).atomic_prepare_transaction(Slice(k), hash(k), 1, &d.epoch, &d.refs,
                                                    &d.aborted, nullptr, rec) && rec, "prepare");
        return rec;
    }
    void install(const std::string& k, Decision& d, int v) {
        void* rec = prepare(k, d);
        auto* object = kvobj_new_int(Slice(k), v);
        require(object && store(k).atomic_admit(Slice(k), object), "admit");
        ++d.refs;
        store(k).atomic_install_transaction(hash(k), Slice(k), rec, object);
        require(!rec && !object && store(k).foreign_read_key_unsafe(hash(k)), "linked candidate");
    }
    void finish(Decision& d, bool abort, const std::string& a, const std::string& b) {
        if (abort) d.aborted.store(true, std::memory_order_release);
        else d.epoch.store(1, std::memory_order_release);
        for (auto* s : {&store(a), &store(b)}) {
            if (s->atomic_pending_entries())
                require(s->atomic_collapse(UINT64_MAX, UINT64_MAX), "owner collapse");
        }
        require(!d.refs && !store(a).atomic_pending_entries() && !store(b).atomic_pending_entries(),
                "all owner references closed");
    }
    void publish(const std::string& a, const std::string& b, bool abort = false) {
        Decision d;
        install(a, d, 2);
        install(b, d, 2);
        finish(d, abort, a, b);
    }
    void args(Op& op, std::initializer_list<Slice> argv) {
        for (auto arg : argv) require(op.push_arg(arg), "argv");
        op.spec = command_lookup(op.cmd_name());
        require(op.spec, "registry");
        op.hash = Store::hash_key(op.arg(1));
        op.shard = f.server->router().shard_of(op.hash);
    }
    static std::string reply(Op& op) { return {op.reply.data(), op.reply.size()}; }
    std::string point(const std::string& k) {
        Op op;
        args(op, {Slice("GET"), Slice(k)});
        auto result = reader.prepare_local_read(op, &store(k), false);
        require(result.fallback == R::None, "point read");
        return reply(op);
    }
    void group(const std::string& a, const std::string& b, bool abort, bool pending) {
        seed(a, 1);
        seed(b, 1);
        const auto hold = key(sid(a), "hold", a);
        require(sid(a) != sid(b) || Store::foreign_read_filter_index(hash(b)) !=
                Store::foreign_read_filter_index(hash(hold)), "pending control is unrelated");
        if (pending) store(a).foreign_read_scope_open(hash(hold));
        const auto draw = reader.foreign_touch_random_;
        Op op;
        args(op, {Slice("MGET"), Slice(a), Slice(b)});
        arm([&] { publish(a, b, abort); });
        const auto result = reader.prepare_captured_local_special(op);
        disarm();
        require(walks == 2, "exactly one walk per key across publication");
        f.expect(result.fallback != R::None && !op.reply.size() &&
                 !result.keyspace_hits && draw == reader.foreign_touch_random_,
                 abort ? "abort after exchange discards private bytes and LFU" :
                 (sid(a) == sid(b) ? "one-owner group invalidates both copies" :
                                     "two-owner group invalidates both copies"));
        if (pending) store(a).foreign_read_scope_close(hash(hold));
        const auto expected = abort ? "$1\r\n1\r\n" : "$1\r\n2\r\n";
        require(point(a) == expected && point(b) == expected, "commit or rollback complete");
        seed(a, 1);
        seed(b, 1);
        auto left = point(a);
        publish(a, b);
        auto right = point(b);
        f.expect(left + right == "$1\r\n1\r\n$1\r\n2\r\n", "per-key control tears");
    }
    // The tests already hold a real D6 scope. Use the same preflight,
    // validation and prefix publication as a lane command inside that pin.
    ExLoop::PreparedLocalRead accounted(Op& op) {
        ExLoop::AccessPrefix prefix;
        reader.begin_access(prefix);
        auto result = reader.prepare_captured_local_special(op);
        reader.finish_access(prefix, result);
        if (prefix.cursor != prefix.first) reader.publish_access(prefix);
        return result;
    }

    void unrelated(const std::string& a, const std::string& b) {
        auto& s = store(a);
        seed(a, 1);
        auto hold = s.foreign_read_key_guard(hash(b));
        const auto before = s.read_local_state_acquire();
        auto change = [&] { Decision d; install(b, d, 9); finish(d, false, b, b); };
        Op op;
        args(op, {Slice("GET"), Slice(a)});
        arm(change);
        auto result = reader.prepare_local_read(op, &s, false);
        disarm();
        require(walks == 1, "point window fired once");
        f.expect(s.read_local_state_acquire() == before, "unrelated atomic install leaves W alone");
        f.expect(result.fallback == R::None && reply(op) == "$1\r\n1\r\n",
                 "point accepts unrelated atomic install while pending");
        for (bool account : {false, true}) {
            reader.maxmemory_enabled_ = account;
            Op many;
            args(many, {Slice("MGET"), Slice(a)});
            std::string expected = "*200\r\n$1\r\n1\r\n";
            for (unsigned i = 1; i < 200; ++i) {
                require(many.push_arg(Slice(a)), "wide argv");
                expected += "$1\r\n1\r\n";
            }
            const auto draw = reader.foreign_touch_random_;
            arm(change);
            result = account ? accounted(many) : reader.prepare_captured_local_special(many);
            disarm();
            f.expect(walks == 200 && copies == 1 && result.fallback == R::None &&
                     result.keyspace_hits == 200 && reply(many) == expected &&
                     draw == reader.foreign_touch_random_ &&
                     f.server->local_access_pending(0) == account &&
                     f.server->drain_local_access(0) == (account ? 200u : 0u) &&
                     !f.server->local_access_pending(0),
                     account ? "200 occurrences with access accounting" : "200-key unrelated atomic exchange");
        }
        const auto scoped = s.read_local_state_acquire();
        { auto one = s.foreign_read_key_guard(hash(b)); }
        f.expect(scoped == s.read_local_state_acquire(), "nested scoped write leaves W alone");
    }
    void first_and_shared(const std::string& a, const std::string& b) {
        auto& s = store(a);
        require(!s.foreign_read_unsafe_refs(), "initially empty shard");
        const auto before = s.read_local_state_acquire();
        Decision d;
        void* rec = prepare(b, d);
        s.atomic_discard_plain(rec);
        f.expect(!Store::read_local_generation_equal(before, s.read_local_state_acquire()),
                 "first publication survives prepare and discard");
        std::string colliding;
        for (unsigned i = 0; i < kNumBuckets * ForeignReadSafety::kCellCount; ++i) {
            auto name = "collision" + std::to_string(i);
            if (sid(name) == sid(a) && Store::foreign_read_filter_index(hash(a)) ==
                Store::foreign_read_filter_index(hash(name)) && Store::foreign_read_filter_fingerprint(hash(a)) !=
                Store::foreign_read_filter_fingerprint(hash(name))) {
                colliding = name;
                break;
            }
        }
        require(!colliding.empty(), "forced different fingerprint sharing one cell");
        void* left = prepare(a, d);
        void* right = prepare(colliding, d);
        s.atomic_discard_plain(left);
        f.expect(s.foreign_read_wildcard_cells() == 1 && s.foreign_read_key_unsafe(hash(a)) &&
                 s.foreign_read_key_unsafe(hash(colliding)) && s.foreign_read_unsafe_refs() == 1,
                 "shared cell stays unsafe until last close");
        Op read;
        args(read, {Slice("GET"), Slice(a)});
        arm({});
        auto result = reader.prepare_local_read(read, &s, false);
        disarm();
        f.expect(result.fallback == R::AtomicPending && !walks && !copies && !read.replied(),
                 "shared wildcard declines before slot access while another participant remains");
        s.atomic_discard_plain(right);
        require(!s.foreign_read_unsafe_refs() && !s.foreign_read_wildcard_cells(), "shared drain");
    }
    void resize(const std::string& a, const std::string& b) {
        auto& s = store(a);
        seed(a, 1);
        seed(b, 1);
        Op op;
        args(op, {Slice("MGET"), Slice(a), Slice(b)});
        const auto draw = reader.foreign_touch_random_;
        arm([&] {
            require(!s.rehashing() && s.start_rehash(s.cap_[0] * 2) && s.rehashing(), "actual resize");
        });
        const auto result = reader.prepare_captured_local_special(op);
        disarm();
        require(walks == 2 && s.rehashing(), "resize paused after one slot");
        f.expect(result.fallback != R::None && !op.reply.size() && reader.foreign_touch_random_ == draw,
                 "structural change between keys invalidates entire command");
        require(point(a) == "$1\r\n1\r\n" && point(b) == "$1\r\n1\r\n", "dual table");
        const auto* pair = &s.read_local_store_state_required().resize_retirement->lookup;
        ReadLocalTopology snapshot;
        require(s.read_local_snapshot_topology(snapshot) &&
                snapshot.tables[0].slots == s.tab_[0] && snapshot.tables[1].slots == s.tab_[1],
                "immutable pair was the published topology");
        const auto old = s.read_local_prefetch_capture(hash(a), Slice(a));
        const auto limit = s.cap_[1];
        for (unsigned i = 0; i < limit && s.rehashing(); ++i) s.rehash_step();
        require(!s.rehashing() && old.object && old.object->int_value() == 1 && old.slot &&
                *old.slot == Store::kTombBit && !f.queue.drain_ready(), "QSBR pins old table");
        f.expect(!std::memcmp(pair, &snapshot, sizeof(snapshot)) &&
                 s.read_local_validate(hash(a), old.state, old.epoch) == Store::ReadLocalCheck::Changed,
                 "pinned descriptor and both geometries stay immutable after migration");
        f.expect(point(a) == "$1\r\n1\r\n", "stable post-migration hit");
    }
    // Pin the actual descriptor and one slot in each table across two
    // successive replacements. Both readers must be inside each window.
    void snapshot_growth() {
        Store s(64);
        require(f.queue.empty() && s.prepare_read_local(), "snapshot reader fixture");
        s.configure_read_local(true, *f.queue.sink());
        auto put = [&](Slice key, int value) {
            auto* o = kvobj_new_int(key, value);
            require(o && s.insert(Store::hash_key(key), o) == Store::InsertResult::Inserted,
                    "snapshot insertion");
        };
        put(Slice("frozen"), 1);
        require(s.snapshot_prepare(1, 100) == Store::SnapshotWriteResult::Ready &&
                s.snapshot_mark(0, 100), "snapshot marked");
        put(Slice("current"), 2);
        const auto* frozen = s.tab_[1];
        auto& lookup = s.read_local_store_state_required().lookup;
        std::barrier sync(3);
        auto observe = [&](int tid, Slice key, int value) {
            ReadLocalScope pin(f.server->thread(tid), *f.server);
            const auto h = Store::hash_key(key);
            for (int round = 0; round < 2; ++round) {
                const auto root = lookup.load(std::memory_order_acquire);
                require(root && !(root & ~Store::kPtrMask), "published pair");
                const auto* pair = reinterpret_cast<const ReadLocalTopology*>(root);
                const auto before = *pair;
                const auto read = s.read_local_prefetch_capture(h, key);
                require(read.slot && read.object && read.object->int_value() == value &&
                        before.tables[1].slots == frozen, "both tables readable before growth");
                sync.arrive_and_wait();
                sync.arrive_and_wait();
                ReadLocalTopology next;
                require(s.read_local_snapshot_topology(next) && lookup.load() != root &&
                        next.tables[1].slots == frozen &&
                        next.tables[0].slots != before.tables[0].slots &&
                        next.tables[0].cap > before.tables[0].cap &&
                        !std::memcmp(pair, &before, sizeof(before)) &&
                        Store::ptr_of(Store::read_local_slot_load(read.slot)) == read.object &&
                        read.object->int_value() == value, "old pair and slot survive under QSBR");
                require(s.read_local_validate(h, read.state, read.epoch) == Store::ReadLocalCheck::Changed &&
                        s.read_local_probe(h, key).object == read.object,
                        "crossing capture declines and fresh probe succeeds");
            }
        };
        std::thread source(observe, 2, Slice("frozen"), 1);
        std::thread destination(observe, 3, Slice("current"), 2);
        for (unsigned round = 0; round < 2; ++round) {
            sync.arrive_and_wait();
            // Reserve the old capacity and make a plain insert around it.
            const auto n = s.cap_[0];
            Store::SlotPromise held(s, n);
            require(held && s.slot_promises() == n, "growth preserves the whole promise");
            put(round ? Slice("second") : Slice("first"), 3);
            require(s.snapshot_active() && s.tab_[1] == frozen && !s.rehash_pos_ &&
                    s.slot_room() >= 0 && f.queue.size() == round + 1 &&
                    !f.queue.drain_ready(), "only the displaced destination waits for grace");
            sync.arrive_and_wait();
        }
        source.join();
        destination.join();
        require(!s.slot_promises() && f.queue.drain_ready() == 2 && f.queue.empty(),
                "both old destinations reclaimed after readers leave");
        s.snapshot_cancel();
        for (unsigned i = 0; i < 64 && s.rehashing(); ++i) {
            const auto before = s.read_local_state_acquire();
            s.evacuate(1);
            require(!Store::read_local_generation_equal(before, s.read_local_state_acquire()) &&
                    (!s.rehashing() || s.rehash_pos_ == i + 1), "one-slot migration generation");
        }
        require(!s.rehashing() && s.size() == 4 && f.queue.drain_ready() == 1 && f.queue.empty(),
                "last pair retired with frozen source");
        std::puts("PASS snapshot growth with two pinned foreign readers");
    }
    // The captured hook above runs before c1's per-key end check. Move
    // the writer into the distinct gap *after* that check, before k2.
    void gap(const std::string& a, const std::string& b) {
        auto& s = store(a);
        Op op;
        args(op, {Slice("MGET"), Slice(a), Slice(b)});
        const auto draw = reader.foreign_touch_random_;
        arm([&] { require(s.start_rehash(s.cap_[0] * 2) && s.rehashing(), "second resize"); }, true);
        ExLoop::test_local_read_copied_ = count_copy;
        Store::test_read_local_capture_entered = [](const Store&) {
            if (walks == 1) action();
        };
        const auto result = reader.prepare_captured_local_special(op);
        Store::test_read_local_capture_entered = nullptr;
        disarm();
        require(s.rehashing() && walks == 2 && copies == 1, "between-walk resize fired");
        f.expect(result.fallback != R::None && !op.reply.size() && reader.foreign_touch_random_ == draw,
                 "resize after k1 validation and before k2 capture discards bytes and LFU");
        auto budget = s.cap_[1];
        while (s.rehashing() && budget--) s.rehash_step();
        require(!s.rehashing(), "gap resize completes");
    }
    void script(const std::string& a, const std::string& b) {
        seed(a, 1);
        seed(b, 1);
        Op read;
        args(read, {Slice("MGET"), Slice(a), Slice(b)});
        arm([&] {
            Op eval;
            args(eval, {Slice("EVAL"), Slice("redis.call('SET',KEYS[1],'3'); "
                                            "redis.call('SET',KEYS[2],'3'); return 1"),
                        Slice("2"), Slice(a), Slice(b)});
            auto& sh = f.server->shard(sid(a));
            eval.shard = sid(a);
            eval.hash = hash(a);
            PlainForeignReadScope scope;
            require(xshard_plain_prepare(*f.server, sh, eval, 9, scope) && scope.active &&
                    store(a).foreign_read_key_unsafe(hash(a)) && store(b).foreign_read_key_unsafe(hash(b)),
                    "real script publication covers both keys");
            eval.spec->handler(sh, eval);
            xshard_plain_finish(sh, scope);
            require(reply(eval) == ":1\r\n", "Lua executed both SETs");
        });
        auto result = reader.prepare_captured_local_special(read);
        disarm();
        f.expect(walks == 2 && result.fallback != R::None && !read.reply.size() &&
                 !store(a).foreign_read_unsafe_refs(), "single owner script scope invalidates command");
        require(point(a) == "$1\r\n3\r\n" && point(b) == "$1\r\n3\r\n", "script committed");
    }
    void hashes(const std::string& k) {
        auto& s = store(k);
        auto command = [&](std::initializer_list<Slice> argv) {
            Op op;
            args(op, argv);
            op.spec->handler(f.server->shard(op.shard), op);
            return reply(op);
        };
        require(command({Slice("HSET"), Slice(k), Slice("a"), Slice("old")}) == ":1\r\n", "seed hash");
        auto hold = s.foreign_read_key_guard(hash(key(sid(k), "hold", k)));
        for (bool txn : {false, true}) {
            command({Slice("HGETALL"), Slice(k)});
            auto expected = command({Slice("HGETALL"), Slice(k)});
            auto* old = s.hash_view_acquire(hash(k));
            require(old && old->key_hash == hash(k), "armed hash view");
            auto* cache = s.hash_view_cache_owner();
            const auto slot = cache->index(hash(k));
            cache->mark_used(slot, false);
            const auto bytes = [](const HashReadView* view) {
                std::array<char, sizeof(HashReadView)> image;
                std::memcpy(image.data(), static_cast<const void*>(view), image.size());
                return image;
            };
            const auto before = bytes(old);
            Op op;
            args(op, {Slice("HGETALL"), Slice(k)});
            const auto draw = reader.foreign_touch_random_;
            arm([&] {
                if (txn) {
                    Decision d;
                    install(k, d, 3);
                    finish(d, true, k, k);
                } else {
                    require(command({Slice("HSET"), Slice(k), Slice("a"), Slice("new")}) == ":0\r\n",
                            "real HSET");
                }
            }, true);
            const auto result = reader.prepare_captured_local_special(op);
            disarm();
            require(walks == 1 && copies == 1 && s.hash_view_acquire(hash(k)) != old,
                    "hash changed after copy");
            f.expect(result.fallback != R::None && !op.reply.size() &&
                     reader.foreign_touch_random_ == draw && bytes(old) == before &&
                     !f.server->local_access_pending(0),
                     txn ? "EXEC rollback rejects old hash once" : "HSET drops stale view before accounting");
            command({Slice("HGETALL"), Slice(k)});
            expected = command({Slice("HGETALL"), Slice(k)});
            auto* current = s.hash_view_acquire(hash(k));
            require(current, "replacement hash view");
            cache->mark_used(slot, false);
            const auto header = bytes(current);
            auto accepted = reader.prepare_captured_local_special(op);
            const bool used = cache->used(slot);
            cache->mark_used(slot, false);
            f.expect(accepted.fallback == R::None && reply(op) == expected && used &&
                     bytes(current) == header, "accepted hash marks its view and nothing else");
        }
    }
    void wide(const std::string& a, const std::string& b) {
        auto& s = store(a);
        std::array<std::string, 200> keys;
        std::string expected = "*200\r\n";
        Op op;
        require(op.push_arg(Slice("MGET")), "wide command");
        for (size_t i = 0; i < keys.size(); ++i) {
            auto& name = keys[i];
            name = key(sid(a), "wide-" + std::to_string(i) + "-", b);
            seed(name, 7);
            expected += "$1\r\n7\r\n";
            require(op.push_arg(Slice(name)), "200 distinct arguments");
        }
        op.spec = command_lookup(op.cmd_name());
        op.shard = sid(a);
        op.hash = hash(keys.front());
        auto& q = reader.read_local_impl().deferred;
        auto& stats = reader.self_->read_local_capture_stats();
        const size_t required = good_size(keys.size() * sizeof(ExLoop::LocalMgetWindow::Key));
        auto hold = s.foreign_read_key_guard(hash(b));
        const auto refused = stats.scratch.commands.load();
        const auto draw = reader.foreign_touch_random_;
        q.set_credit(required - 1);
        arm({});
        auto result = accounted(op);
        disarm();
        f.expect(result.fallback == R::ContextRoute && !walks && !copies && !op.reply.size() &&
                 !stats.live_bytes && stats.scratch.commands == refused + 1 &&
                 !stats.scratch.bytes && draw == reader.foreign_touch_random_ && !f.server->local_access_pending(0),
                 "insufficient scratch refuses before first capture");
        q.set_credit(required);
        const auto bytes = stats.accepted.bytes.load();
        arm([&] {
            require(stats.live_bytes == required, "full scratch charged through last copy");
            Decision d;
            install(b, d, 5);
            finish(d, false, b, b);
        }, true);
        result = accounted(op);
        disarm();
        f.expect(result.fallback == R::None && walks == keys.size() && copies == 1 &&
                 reply(op) == expected && result.keyspace_hits == keys.size() &&
                 stats.accepted.bytes == bytes + expected.size() && !stats.live_bytes &&
                 stats.peak_bytes >= required && f.server->drain_local_access(0) == keys.size(), "200 distinct keys validate at exact credit");
        const auto discarded = stats.generation.bytes.load();
        const auto accepted_draw = reader.foreign_touch_random_;
        arm([&] {
            auto last = s.foreign_read_key_guard(hash(keys.back()));
        }, true);
        result = accounted(op);
        disarm();
        f.expect(result.fallback == R::Generation && !op.reply.size() &&
                 walks == keys.size() && copies == 1 && !result.keyspace_hits &&
                 stats.generation.bytes == discarded + expected.size() && !stats.live_bytes &&
                 accepted_draw == reader.foreign_touch_random_ && !f.server->local_access_pending(0),
                 "last-cell change discards 200 copied replies and all staged touches");
        q.set_credit(SIZE_MAX);
    }

    void rollover(const std::string& a, const std::string& b) {
        Store s(64);
        require(s.prepare_read_local(), "narrow store");
        s.configure_read_local(true, *f.queue.sink());
        auto& root = s.read_local_store_state_required().lookup;
        const auto supported = root.exchange(0);
        arm({});
        const auto unsupported = s.read_local_prefetch_capture(hash(a), Slice(a));
        disarm();
        root.store(supported);
        f.expect(supported && unsupported.result == Store::ReadLocalProbeResult::Churn &&
                 !walks && !unsupported.slot, "unrepresentable topology declines before probing");
        {
            auto hold = s.foreign_read_key_guard(hash(b));
            auto& cells = s.read_local_store_state_required().foreign_reads;
            cells.test_set_cell_epoch(hash(a), UINT64_MAX - 1);
            const auto old = s.read_local_prefetch_capture(hash(a), Slice(a));
            { auto one = s.foreign_read_key_guard(hash(a)); }
            const auto next = s.read_local_prefetch_capture(hash(a), Slice(a));
            f.expect(old.result == Store::ReadLocalProbeResult::Missing &&
                     cells.cell_epoch(hash(a)) == UINT64_MAX &&
                     s.read_local_validate(hash(a), old.state, old.epoch) == Store::ReadLocalCheck::Changed &&
                     next.result == Store::ReadLocalProbeResult::Churn,
                     "saturated epoch refuses pending reads without ABA");
        }
        constexpr uint64_t limit = (1u << 2) - 1;
        const auto before = s.read_local_prefetch_capture(hash(a), Slice(a));
        require(Store::read_local_generation(before.state) < limit, "force rollover from live state");
        s.read_local_advance_generation<limit>();
        const auto last = s.read_local_state_acquire();
        s.read_local_advance_generation<limit>();
        s.read_local_advance_generation();
        arm({});
        const auto after = s.read_local_prefetch_capture(hash(a), Slice(a));
        disarm();
        f.expect(Store::read_local_generation(last) == limit &&
                 Store::read_local_generation_poisoned(s.read_local_state_acquire()) &&
                 s.read_local_validate(hash(a), before.state, before.epoch) == Store::ReadLocalCheck::Changed &&
                 !walks && after.result == Store::ReadLocalProbeResult::Churn,
                 "two-bit generation exhausts permanently before any slot walk");
    }

    void prefix(const std::string& a, const std::string& k) {
        // Keep the invalidated hint alive past the actual reader's prefix close.
        ReadLocalScope observer(f.server->thread(3), *f.server);
        auto& lane = reader.read_local_impl();
        lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
        lane.lane_fallbacks = std::make_unique<R[]>(kInboxSlots);
        Client client(-1);
        client.set_id(1);
        client.set_ifid_thread(reader.self_->id());
        auto& rob = client.rob();
        Op* commands[3];
        bool completed = false;
        reader.bind_fused_completion(&completed, [](void* p, Client*) {
            require(!*static_cast<bool*>(p), "single Done notification");
            *static_cast<bool*>(p) = true;
        });
        for (size_t i = 0; i < std::size(commands); ++i) {
            auto* op = commands[i] = rob.acquire_read_local();
            require(op, "ROB slot");
            if (i == 1) args(*op, {Slice("HGETALL"), Slice(k)});
            else args(*op, {Slice("GET"), Slice(a)});
            op->mark_read_local();
            op->state.store(OpState::Issued, std::memory_order_release);
            const auto id = rob.dispatch_id();
            rob.mark_current_read_local_hash(id, op->hash);
            rob.publish();
            reader.enqueue_local_read(&client, id, 1);
        }
        bool demoted = false;
        reader.bind_read_local_demotion(&demoted, [](void* p, Client*, const uint64_t*,
                const R* reasons, uint32_t count, uint32_t&) {
            require(!*static_cast<bool*>(p) && count == 1 && reasons[0] == R::HashView,
                    "single invalidated hash offered for demotion");
            *static_cast<bool*>(p) = true;
            return false;
        });
        auto& s = store(k);
        auto* old = s.hash_view_acquire(hash(k));
        require(old, "prefix view");
        const std::string header(reinterpret_cast<const char*>(old), sizeof(*old));
        auto* log = f.server->local_access_log(reader.self_->id(), SIZE_MAX);
        require(log, "access log for the prefix");
        const auto reports = log->committed.next.load();
        const auto& stats = reader.self_->read_local_capture_stats();
        const auto accepted = stats.accepted.commands.load();
        const auto declined = stats.view.bytes.load();
        uint64_t draw = 0;
        size_t bytes = 0;
        arm([&] {
            draw = reader.foreign_touch_random_;
            bytes = commands[1]->reply.size();
            Op put;
            args(put, {Slice("HSET"), Slice(k), Slice("a"), Slice("prefix")});
            put.spec->handler(f.server->shard(put.shard), put);
            require(reply(put) == ":0\r\n" && s.hash_view_acquire(hash(k)) != old,
                    "HSET invalidated prefix view");
        }, true);
        ExLoop::test_local_read_copied_ = [] { if (++copies == 2) action(); };
        const auto done = reader.drain_local_reads_bounded(std::size(commands));
        disarm();
        require(copies == 2 && walks == 2 && bytes && completed && demoted, "prefix pause fired");
        f.expect(done == 1 && commands[0]->state.load() == OpState::Done &&
                 commands[1]->state.load() == OpState::Issued && !commands[1]->reply.size() &&
                 commands[2]->state.load() == OpState::Issued && !commands[2]->reply.size() &&
                 stats.accepted.commands == accepted + 1 && stats.view.bytes == declined + bytes &&
                 draw == reader.foreign_touch_random_ && !std::memcmp(old, header.data(), header.size()) &&
                 log->committed.next.load() == reports + 1 && f.server->drain_local_access(0) == 1 &&
                 ThreadCtx::read_local_publication_parked(reader.self_->read_local_publication()),
                 "GET commits once, hash declines, suffix stays unattempted and quiescent");
        s.hash_view_clear_all();
        observer.close();
    }

    void point_edges(const std::string& a, const std::string& b) {
        auto& s = store(a);
        Op op;
        args(op, {Slice("GET"), Slice(a)});
        auto& stats = reader.self_->read_local_capture_stats();
        const auto draw = reader.foreign_touch_random_;
        const auto before = stats.topology.bytes.load();
        constexpr std::string_view expected = "$1\r\n3\r\n";
        char direct[sizeof(Op)];  // reply_bulk reserves maximum header space
        op.arm_direct(direct, sizeof(direct));
        arm([&] {
            require(std::string_view(direct, op.direct_len) == expected && op.reply.empty(),
                    "direct copy complete");
            s.read_local_advance_generation();
        }, true);
        auto result = reader.prepare_local_read(op, &s, false);
        disarm();
        f.expect(walks == 1 && copies == 1 && result.fallback == R::SeqChurn &&
                 !op.replied() && draw == reader.foreign_touch_random_ &&
                 stats.topology.bytes == before + expected.size(),
                 "generation invalidates one direct reply before commit");
        op.direct = nullptr;
        op.direct_cap = 0;
#if TOMO_STRICT_BUILD
        arm([&] { s.strict_expired(s.strict_expired_through() + 1); }, true);
        result = reader.prepare_local_read(op, &s, false);
        disarm();
        f.expect(walks == 1 && copies == 1 && result.fallback == R::SeqChurn &&
                 !op.replied() && draw == reader.foreign_touch_random_,
                 "strict owner expiry invalidates an in-flight capture once");
#endif
        auto hold = s.foreign_read_key_guard(hash(b));
        arm([&] {
            Decision d;
            void* rec = prepare(a, d);
            s.atomic_discard_plain(rec);
        }, true);
        result = reader.prepare_local_read(op, &s, false);
        disarm();
        f.expect(walks == 1 && copies == 1 && result.fallback != R::None &&
                 !op.replied() && draw == reader.foreign_touch_random_,
                 "pending point decline on epoch change without structural churn");
        for (bool rollback : {false, true}) {
            Decision d;
            unsigned fired = 0;
            arm([&] {
                require(!walks && !fired++, "after safety and before slot load");
                install(a, d, 9);
                if (rollback) finish(d, true, a, a);
            }, true);
            Store::test_read_local_capture_entered = [](const Store&) { action(); };
            ExLoop::test_local_read_copied_ = count_copy;
            result = reader.prepare_local_read(op, &s, false);
            Store::test_read_local_capture_entered = nullptr;
            disarm();
            if (!rollback) finish(d, true, a, a);
            f.expect(fired == 1 && walks == 1 && copies == 1 && !op.replied() &&
                     result.fallback == (rollback ? R::SeqChurn : R::AtomicPending) &&
                     draw == reader.foreign_touch_random_,
                     rollback ? "pre-slot exchange and rollback declines after one walk" :
                                "pre-slot undecided candidate never escapes the private copy");
        }
    }

    template<class Fn>
    void must_abort(Fn fn, const char* label) {
        auto child = fork();
        require(child >= 0, "control fork");
        if (!child) { fn(); std::_Exit(0); }
        int status;
        require(waitpid(child, &status, 0) == child, "control wait");
        f.expect(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, label);
    }
    void edges(const std::string& a) {
        must_abort([&] {
            Decision d;
            d.epoch.store(1);
            install(a, d, 9);
        }, "reject decision before exchange");
        must_abort([&] {
            Decision d;
            install(a, d, 9);
            auto* entry = store(a).atomic_pending_->head;
            store(a).read_local_pending_unpublish(*entry);
        }, "reject unpublish before decision");
    }
    int run() {
        f.setup();
        f.enter();
        snapshot_growth();
        reader.srv_ = f.server.get();
        reader.self_ = &f.server->thread(2);
        reader.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        require(reader.read_local_impl().deferred.init(f.server.get(), reader.self_), "reader credit");
        reader.cached_now_ms_ = 1;
        reader.maxmemory_enabled_ = true;
        reader.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        auto a = f.foreign_key('a');
        auto b = key(sid(a), "b", a);
        auto c = key(f.server->thread(1).shards().front()->id(), "c");
        auto h = key(sid(a), "hash");
        ReadLocalScope pin(*reader.self_, *f.server);
        ForeignReadSafety cells;
        cells.test_set_cell_epoch(hash(a), UINT32_MAX);
        cells.add_span(1, [&](uint32_t) { return hash(a); });
        f.expect(cells.cell_epoch(hash(a)) == uint64_t{UINT32_MAX} + 1, "epoch carries bit 32");
        first_and_shared(a, b);
        for (auto& other : {b, c}) {
            group(a, other, false, false);
            group(a, other, true, true);
        }
        unrelated(a, b);
        resize(a, b);
        gap(a, b);
        wide(a, b);
        rollover(a, b);
        script(a, b);
        point_edges(a, b);
        hashes(h);
        edges(a);
        pin.close();
        prefix(a, h);
        f.leave();
        f.queue.drain_shutdown();
        f.other.drain_shutdown();
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
        return f.failures != 0;
    }
};
} // namespace tomo

int main() {
    setbuf(stdout, nullptr);
    tomo::FusedDrainTest::check(tomo::command_registry_init(false, true, true), "registry");
    return tomo::CoreConcurrencyTest().run();
}
