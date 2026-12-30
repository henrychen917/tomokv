// Frozen clocks, real registry, S1 grants, stream codec and handlers. No IO or worker threads.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include <cassert>
#include <cstdio>

unsigned long e5_decodes;
static int64_t wall_ms = -1;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_REALTIME || wall_ms < 0) return __real_clock_gettime(id, ts);
    ts->tv_sec = wall_ms / 1000;
    ts->tv_nsec = wall_ms % 1000 * 1000000 + 750000;
    return 0;
}
static size_t moved_bytes;
static bool measuring;
extern "C" void* __real_memmove(void*, const void*, size_t);
extern "C" void* __wrap_memmove(void* to, const void* from, size_t bytes) {
    if (measuring) moved_bytes += bytes;
    return __real_memmove(to, from, bytes);
}

namespace tomo {
struct CoreConcurrencyTest {
    Server server;
    ExLoop ex;
    Ring ring;
    unsigned failures = 0;
    static constexpr int64_t start = 10000;
    Shard& shard() { return server.shard(0); }
    ThreadCtx& owner() { return *ex.self_; }
    BlockingRegistry& registry() { return *blocking_registry_get(shard(), true); }

    void check(bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        failures += !ok;
    }
    std::string run(std::initializer_list<std::string_view> args, unsigned key = 1) {
        Op op;
        op.reset();
        for (auto word : args) assert(op.push_arg(Slice(word)));
        op.spec = command_lookup(op.arg(0));
        assert(op.spec);
        op.mark_no_borrow();
        op.hash = FlatStore::hash_key(op.arg(key));
        op.shard = 0;
        op.spec->handler(shard(), op);
        return {op.reply.data(), op.reply.size()};
    }
    uint64_t turn(int64_t now, uint32_t cap = UINT32_MAX) {
        ex.cached_now_ms_ = now;
        ExLoop::MaintenanceTurn grant(ex, false, false);
        // S1 now recaptures destructive work on first spend. This schedule
        // isolates the blocking list already captured by MaintenanceTurn.
        if (cap == 1) grant.state.capture = false;
        auto& remaining = grant.state.actions.remaining;
        remaining = std::min(remaining, cap);
        auto before = grant.state.spent;
        ex.spend_maintenance();
        return grant.state.spent - before;
    }
    // Hold a registrar, as in the Waiters fixtures, so an offer never needs a live IO.
    void add(BlockingState& s, Client& c, const char* name, int64_t deadline = 0,
             BlockingKind kind = BlockingKind::Blpop) {
        if (!c.rob().dispatch_id()) {
            c.set_id(9);
            auto* op = c.rob().acquire<false>();
            assert(op && op->push_arg(Slice("BLPOP")) &&
                   op->push_arg(Slice(name, std::strlen(name))) && op->push_arg(Slice("1")));
            op->spec = command_lookup(op->arg(0));
            op->state.store(OpState::Issued);
            c.rob().publish();
        }
        s.client = &c;
        s.server = &server;
        s.kind = kind;
        s.active_tasks.store(1);
        s.deadline_ms = deadline;
        s.phase.store(BlockingPhase::Parked);
        auto& k = s.keys.emplace_back();
        k.key = name;
        k.hash = FlatStore::hash_key(Slice(k.key));
        k.shard = 0;
        assert(registry().add(shard(), s, 0));
    }
    void cleanup() {
        while (shard().has_blocking_waiters()) {
            const auto before = shard().blocking_waiters();
            shard().set_blocking_dirty();
            blocking_owner_cycle(server, owner(), ring, start, true);
            assert(shard().blocking_waiters() < before);
        }
        (void)shard().take_blocking_dirty();
    }
    template<class Owner>
    static int64_t idle_deadline(Owner& self) {
        if constexpr (requires { blocking_owner_deadline(self); })
            return blocking_owner_deadline(self);
        else
            return blocking_owner_deadline(self, start + 10);  // original owner beat
    }
    void clocks() {
        Client a(-1), b(-1), c(-1);
        BlockingState head, timed, ready;
        add(head, a, "q");
        add(timed, b, "q", start + 2);
        add(ready, c, "other");
        turn(start);
        assert(timed.phase == BlockingPhase::Parked);
        assert(blocking_owner_deadline(owner(), INT64_MAX) == start + 2);
        // A foreign commit supplies a level without an owner-side publisher.
        assert(run({"RPUSH", "other", "v"}) == ":1\r\n");
        shard().signal_blocking_ready();
        turn(start + 1);
        check(ready.phase == BlockingPhase::Completed && !ready.unblock_reply, "busy foreign publication next turn");
        assert(timed.phase == BlockingPhase::Parked);
        turn(start + 2);
        check(timed.phase == BlockingPhase::Completed && timed.unblock_reply == 1, "busy deadline behind infinity");
        if (timed.phase == BlockingPhase::Parked)
            blocking_owner_cycle(server, owner(), ring, start + 2, true);
        check(idle_deadline(owner()) == INT64_MAX, "idle infinite wait has no beat");
        check(head.phase == BlockingPhase::Parked && timed.phase == BlockingPhase::Completed &&
              !blocking_end_wait(timed, owner(), ring), "one timeout winner, late cancel loses");
        head.phase.store(BlockingPhase::Finished);
        ready.phase.store(BlockingPhase::Finished);
        cleanup();
    }
    void idle() {
        IoLoop io;
        io.self_ = &owner();
        io.srv_ = &server;
        io.bind_fused_executor(&ex);
        io.client_cron_beat_ms_ = UINT64_MAX;
        io.boundary_pass_begin();
        constexpr uint64_t stamp = 1000000000;
        wall_ms = start;
        const auto free = io.idle_deadline_ns(stamp);
        std::printf("idle stamp=%lu free=%lu expiry=%ld cron=%lu other=%lu\n", stamp, free,
                    shard().store().next_expiry_ms(), io.next_cron_ms(stamp / 1000000),
                    server.idle_deadlines(owner().id()).next());
        assert(free > stamp + 1000000);
        Client c(-1), d(-1);
        BlockingState forever, finite;
        add(forever, c, "idle");
        check(io.idle_deadline_ns(stamp) == free, "idle infinite waiter leaves park unchanged");
        add(finite, d, "idle", start + 1);
        check(io.idle_deadline_ns(stamp) == stamp + 250000,
              "idle finite deadline retains the fraction of the wall tick");
        ++wall_ms;
        check(io.idle_deadline_ns(stamp) == stamp, "idle due now cannot park");
        turn(wall_ms);
        check(finite.phase == BlockingPhase::Completed && finite.unblock_reply == 1 &&
              io.idle_deadline_ns(stamp) == free, "idle deadline served and withdrawn");
        wall_ms = -1;
        finite.phase.store(BlockingPhase::Finished);
        forever.phase.store(BlockingPhase::Finished);
        cleanup();
    }
    void overlap() {
        Client c(-1), d(-1);
        BlockingState move, follower;
        add(move, c, "hold", start + 3, BlockingKind::Blmove);
        move.phase.store(BlockingPhase::Serving);
        add(follower, d, "hold", start + 3);
        shard().signal_blocking_ready();
        uint32_t spent = 0;
        for (unsigned i = 0; i < 2 * rounds::Maintenance::Classes &&
                             follower.phase == BlockingPhase::Parked; ++i) {
            auto used = turn(start + 3, 1);
            assert(used <= 1);
            spent += used;
        }
        check(follower.phase == BlockingPhase::Completed && follower.unblock_reply == 1 &&
              move.phase == BlockingPhase::Serving && spent && spent <= 2 * rounds::Maintenance::Classes,
              "grant one reaches timeout behind an active move");
        blocking_unclaim(move, owner(), ring);
        check(move.phase == BlockingPhase::Completed && move.unblock_reply == 1 &&
              !blocking_end_wait(move, owner(), ring), "deadline survives a returned claim");
        move.phase.store(BlockingPhase::Finished);
        follower.phase.store(BlockingPhase::Finished);
        cleanup();
        check(idle_deadline(owner()) == INT64_MAX, "no timer left after both owners settle");
    }
    void returned_alias() {
        Client c(-1);
        BlockingState s;
        add(s, c, "alias", start + 4);
        // Another owner holds a tentative extraction. A local dirty pass
        // cannot assume that the claimant will actually take an element.
        s.phase.store(BlockingPhase::Serving);
        shard().signal_blocking_ready();
        blocking_owner_cycle(server, owner(), ring, start + 3, false);
        check(s.refs == 2 && blocking_owner_deadline(owner(), INT64_MAX) == start + 4,
              "foreign Serving retains the alias and timer");
        blocking_unclaim(s, owner(), ring);
        blocking_owner_cycle(server, owner(), ring, start + 4, true);
        check(s.phase == BlockingPhase::Completed && s.unblock_reply == 1,
              "unused foreign claim returns to a live timer");
        s.phase.store(BlockingPhase::Finished);
        cleanup();
    }
    void pressure() {
        auto& store = shard().store();
        for (unsigned i = 0; i < 4 * rounds::width; ++i) {
            auto key = std::to_string(i);
            auto* object = kvobj_new_string(Slice(key), Slice("v"), start + 21);
            assert(object && store.insert(FlatStore::hash_key(Slice(key)), object) ==
                             FlatStore::InsertResult::Inserted);
        }
        assert(store.snapshot_prepare(1, start) == FlatStore::SnapshotWriteResult::Ready);
        assert(store.snapshot_mark(0, start));
        std::atomic<uint64_t> pause{UINT64_MAX};
        auto* prior = client_pause_expiry_clock.exchange(&pause);
        for (unsigned step = 0; step < 3; ++step) {
            const auto due = start + 21 + step * 20;
            Client c(-1);
            BlockingState s;
            add(s, c, "empty", due);
            turn(due - 1);
            assert(s.phase == BlockingPhase::Parked);
            turn(due);
            check(s.phase == BlockingPhase::Completed && s.unblock_reply == 1,
                  step == 0 ? "timeout in capture" : step == 1 ? "timeout in PAUSE" : "timeout beside expiry debt");
            if (s.phase == BlockingPhase::Parked) blocking_owner_cycle(server, owner(), ring, due, true);
            assert(store.expire_count() && !shard().has_blocking_waiters());
            if (!step) store.snapshot_cancel();
            if (step == 1) client_pause_expiry_clock.store(prior);
        }
        while (store.expire_count()) turn(start + 100);
    }
    // As the worker of the connection does when a wait ends (blocking_cancel_client).
    void end(BlockingState& s) {
        assert(blocking_end_wait(s, owner(), ring));
        blocking_note(server, s, s.keys[0], owner(), nullptr);
    }
    // The steps that the owner takes until nothing is due.
    unsigned upkeep() {
        unsigned steps = 0;
        for (uint32_t next = 0; blocking_owner_step(owner(), ring, start, false, next);) ++steps;
        return steps;
    }
    // A wake costs the clients it serves and one look more, and an ended wait is found by its name.
    void looks() {
        constexpr size_t count = 1000;
        auto states = std::make_unique<BlockingState[]>(2 * count);
        Client idle(-1);
        for (size_t i = 0; i < count; ++i) add(states[i], idle, "one");
        shard().signal_blocking_ready();
        check(upkeep() == 1, "a signal asks the first of 1000 clients at a key and nobody behind it");
        end(states[count / 2]);
        check(upkeep() == 1 && !states[count / 2].keys[0].place && states[count / 2].refs == 1 &&
                  server.blocking_waiters() == count - 1,
              "a wait in the middle of them ends in one step");
        end(states[0]);
        check(upkeep() == 2 && server.blocking_waiters() == count - 2,
              "when the first one ends, the next is asked");
        // A note that is still standing when the wait changes again covers that change too.
        blocking_note(server, states[1], states[1].keys[0], owner(), nullptr);
        end(states[1]);
        check(upkeep() == 2 && !states[1].keys[0].place && states[1].refs == 1,
              "two changes of one wait leave one note");
        for (size_t i = count; i < 2 * count; ++i)
            add(states[i], idle, ("key" + std::to_string(i)).c_str());
        blocking_bind_executor(&server, &owner(), &ring);
        assert(run({"RPUSH", "elsewhere", "v"}) == ":1\r\n");
        check(upkeep() == 0, "a new key beside 1000 keys with waiting clients asks none of them");
        assert(run({"RPUSH", "key1500", "v"}) == ":1\r\n");
        check(states[1500].phase == BlockingPhase::Completed && upkeep() == 0,
              "a push serves its key's client at once and leaves nothing to look at");
        blocking_bind_executor(nullptr, nullptr, nullptr);
        for (size_t i = 0; i < 2 * count; ++i) states[i].phase.store(BlockingPhase::Finished);
        cleanup();
    }
    // Clients of one key that wait for different things do not stand in each other's way.
    void lines() {
        Client z(-1), first(-1), second(-1), third(-1);
        BlockingState zset, one, two, three;
        add(zset, z, "mixed", 0, BlockingKind::Bzpopmin);
        add(one, first, "mixed");
        add(two, second, "mixed");
        blocking_bind_executor(&server, &owner(), &ring);
        assert(run({"RPUSH", "mixed", "a"}) == ":1\r\n");
        check(one.phase == BlockingPhase::Completed && two.phase == BlockingPhase::Parked &&
                  zset.phase == BlockingPhase::Parked, "an element goes to the first who waits for a list");
        add(three, third, "mixed");
        assert(run({"RPUSH", "mixed", "b", "c"}) == ":2\r\n");
        check(two.phase == BlockingPhase::Completed && three.phase == BlockingPhase::Completed,
              "two elements serve two clients");
        (void)upkeep();
        assert(run({"ZADD", "mixed", "1", "m"}) == ":1\r\n");
        check(zset.phase == BlockingPhase::Completed, "a member goes to the client that waits for a sorted set");
        blocking_bind_executor(nullptr, nullptr, nullptr);
        for (auto* s : {&zset, &one, &two, &three}) s->phase.store(BlockingPhase::Finished);
        cleanup();
        check(!server.blocking_waiters() && !shard().has_blocking_waiters(), "no client and no note is left");
    }
    void cancellation() {
        constexpr size_t count = 100000;
        auto states = std::make_unique<BlockingState[]>(count);
        Client first(-1), second(-1), idle(-1);
        for (size_t i = 0; i < count; ++i) {
            add(states[i], i == 1 ? first : i == 3 ? second : idle, "many");
            if (!(i % 2)) end(states[i]);
        }
        // Cancellation notes now count as waiters too. Count removed aliases separately from notes.
        const auto outstanding = count + count / 2;
        assert(server.blocking_waiters() == outstanding);
        measuring = true;
        const auto spent = turn(start + 200);
        const auto dropped = outstanding - server.blocking_waiters();
        size_t aliases = 0, notes = 0;
        for (size_t i = 0; i < count; i += 2) {
            aliases += !states[i].keys[0].place;
            notes += !states[i].keys[0].noted;
        }
        check(aliases && aliases <= spent && notes <= spent && dropped == aliases + notes &&
              spent <= rounds::width, "one cancellation visit per debit");
        size_t turns = 1;
        while (server.blocking_waiters() > count / 2 && turns <= count) {
            turn(start + 200);
            ++turns;
        }
        measuring = false;
        std::printf("waiters=%zu first=%zu debits=%lu turns=%zu moved_bytes=%zu\n",
                    count, dropped, spent, turns, moved_bytes);
        check(moved_bytes <= count * sizeof(BlockingEntry) && turns <= count, "linear cancellation");
        bool retained = true;
        for (size_t i = 0; i < count; ++i)
            retained &= states[i].refs.load() == 1 + (i % 2);
        check(retained, "all and only live aliases retained");
        assert(run({"RPUSH", "many", "a", "b"}) == ":2\r\n");
        shard().signal_blocking_ready();
        turn(start + 201);
        auto gets = [](Client& c, char v) {
            auto& op = c.rob().at(0);
            return std::string_view(op.reply.data(), op.reply.size()).ends_with(std::string(1, v) + "\r\n");
        };
        check(gets(first, 'a') && gets(second, 'b'), "next eligible FIFO after compaction");
        for (size_t i = 1; i < count; i += 2) states[i].phase.store(BlockingPhase::Finished);
        cleanup();
    }
    void stream() {
        // Load through the real restore hook. A tombstone at the tail makes
        // the generated id different from the last deliverable one.
        constexpr unsigned n = 100000;
        std::vector<uint8_t> image(64 + n * 31);
        auto* p = image.data();
        snapshot_put_u32(p, 1);
        snapshot_put_u64(p + 4, 1);
        snapshot_put_u64(p + 20, n);
        snapshot_put_u64(p + 36, n);
        snapshot_put_u64(p + 52, n);
        snapshot_put_u32(p + 60, n);
        p += 64;
        for (unsigned i = 1; i <= n; ++i, p += 31) {
            snapshot_put_u64(p, i);
            p[16] = i == n;
            snapshot_put_u32(p + 17, 1);
            snapshot_put_u32(p + 21, 1);
            p[25] = 'f';
            snapshot_put_u32(p + 26, 1);
            p[30] = 'v';
        }
        KvObj* object = nullptr;
        const Slice key("stream");
        const auto hash = FlatStore::hash_key(key);
        assert(stream_snapshot_hooks().load(key, 2, -1, Slice(reinterpret_cast<char*>(image.data()),
               image.size()), {}, 0, object) == SnapshotHookStatus::Ok);
        assert(shard().store().insert(hash, object) == FlatStore::InsertResult::Inserted);
        assert(run({"XGROUP", "CREATE", "stream", "g", "99999-0"}, 2) == "+OK\r\n");
        e5_decodes = 0;
        assert(run({"XRANGE", "stream", "-", "+", "COUNT", "1"}).starts_with("*1\r\n"));
        assert(e5_decodes);
        e5_decodes = 0;
        assert(stream_group_prepare_waiter(shard(), key, hash, Slice("g"), Slice("c")) ==
               StreamGroupProbe::Empty);
        assert(stream_group_probe(shard(), key, hash, Slice("g")) == StreamGroupProbe::Empty);
        std::printf("entries=%u group_decodes=%lu\n", n, e5_decodes);
        check(!e5_decodes, "XREADGROUP constant readiness");
        e5_decodes = 0;
        StreamID plus{UINT64_MAX, UINT64_MAX}, dollar{};
        assert(stream_resolve_xread_id(object, plus) && plus.ms == n - 2 && plus.seq == UINT64_MAX);
        assert(stream_resolve_xread_id(object, dollar) && dollar.ms == n);
        assert(stream_object_has_live_after(object, plus));
        assert(!stream_object_has_live_after(object, {n - 1, 0}));
        std::printf("entries=%u read_decodes=%lu\n", n, e5_decodes);
        check(!e5_decodes, "XREAD + and cursor constant readiness");
        assert(run({"XDEL", "stream", "99999-0"}) == ":1\r\n");
        assert(run({"XSETID", "stream", "100001-0"}) == "+OK\r\n");
        assert(!stream_object_has_live_after(object, {n - 2, 0}));
        assert(stream_object_has_live_after(object, {n - 3, 0}));
        assert(run({"XADD", "stream", "MAXLEN", "1", "100002-0", "f", "v"}).starts_with("$"));
        assert(stream_group_probe(shard(), key, hash, Slice("g")) == StreamGroupProbe::Ready);
        assert(run({"XTRIM", "stream", "MAXLEN", "0"}) == ":1\r\n");
        check(!stream_object_has_live_after(object, {}) && !stream_object_live_length(object),
              "restore, XDEL, XSETID, XADD with trim, trim to empty");
    }
    void fanout() {
        constexpr size_t readers = 1000;
        auto states = std::make_unique<BlockingState[]>(readers);
        Client idle(-1);
        for (size_t i = 0; i < readers; ++i)
            add(states[i], idle, "fan", 0, BlockingKind::Xread);
        blocking_bind_executor(&server, &owner(), &ring);
        assert(run({"XADD", "fan", "1-0", "f", "v"}).starts_with("$"));
        assert(run({"XDEL", "fan", "1-0"}) == ":1\r\n");
        blocking_bind_executor(nullptr, nullptr, nullptr);
        bool delivered = true;
        for (size_t i = 0; i < readers; ++i) {
            const auto& k = states[i].keys.front();
            delivered &= states[i].phase == BlockingPhase::MovePending && k.wake_bounded &&
                         k.wake_upper.ms == 1 && !k.wake_payload.empty() &&
                         k.wake_payload == states[0].keys[0].wake_payload;
        }
        check(delivered && !shard().blocking_waiters(), "1000 XREAD captures survive following XDEL");
    }
    void swap() {
        std::string key;
        int32_t target = -1;
        for (unsigned i = 0; i < server.nshards() * server.nshards(); ++i) {
            key = "swap" + std::to_string(i);
            if (server.router().shard_of(FlatStore::hash_key(Slice(key))) != 0) continue;
            target = server.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size(), 1)));
            if (server.worker_of_shard(target) != owner().id()) break;
        }
        Client c(-1);
        BlockingState s;
        assert(target >= 0 && server.worker_of_shard(target) != owner().id());
        add(s, c, key.c_str(), start + 1, BlockingKind::Xread);
        for (uint32_t i = 0; i < server.nshards(); ++i) server.shard(i).set_cached_now_ms(start);
        assert(server.databases().swap(0, 1));
        for (auto stage : {BoundaryStage::DatabaseMove, BoundaryStage::DatabasePlace,
                           BoundaryStage::DatabaseServe})
            for (unsigned i = 0; i < server.nthreads(); ++i)
                blocking_swap_step(server, server.thread(i), ring, stage);
        auto& receiver = server.thread(server.worker_of_shard(target));
        assert(s.keys[0].shard == target && s.keys[0].ns == 1);
        check(blocking_owner_deadline(owner(), INT64_MAX) == INT64_MAX &&
              blocking_owner_deadline(receiver, INT64_MAX) == start + 1,
              "SWAPDB moves the deadline and queue together");
        blocking_owner_cycle(server, receiver, ring, start + 1, true);
        check(s.phase == BlockingPhase::Completed && s.unblock_reply == 1 &&
              !server.blocking_waiters(), "stream timeout on new owner");
    }
    unsigned test() {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        assert(server.prepare_boot(cfg) && server.init(cfg));
        command_bind_server(&server);
        ex.self_ = &server.thread(server.worker_of_shard(0));
        assert(owner().init_task_inbox_local_fused());
        ex.srv_ = &server;
        ex.refresh_live_config();
        shard().set_cached_now_ms(start);
        idle();
        clocks();
        overlap();
        returned_alias();
        pressure();
        looks();
        lines();
        cancellation();
        stream();
        fanout();
        swap();
        command_bind_server(nullptr);
        return failures;
    }
};
}  // namespace tomo

int main() {
    std::setbuf(stdout, nullptr);
    assert(tomo::command_registry_init(false));
    return std::make_unique<tomo::CoreConcurrencyTest>()->test() != 0;
}
