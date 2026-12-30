// One instant per cross-owner unit, against owners whose clock has moved on.
//
// The real owner steps run on this thread and the deadline clock is wrapped. A
// scenario stops one owner between two fragments, lets one millisecond pass and
// lets a real removal path run. Each expiry scenario also keeps a key that had
// lapsed before the unit's instant. That key must still go while the unit is
// open, so a store that merely stopped expiring cannot pass.
#define main atomic_survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "v13_children_owner.h"
#include "fixed_window.h"
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

static std::atomic<int64_t> instant{0};  // zero leaves the real clock in place
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    const int64_t now = instant.load();
    if (id != CLOCK_REALTIME || !now) return __real_clock_gettime(id, ts);
    ts->tv_sec = now / 1000;
    ts->tv_nsec = (now % 1000) * 1000000;
    return 0;
}

namespace {
using Args = std::vector<std::string>;
const std::string kValue = "$1\r\nv\r\n", kNil = "$-1\r\n";
const std::string kPair = "*2\r\n" + kValue + kValue;

std::string text(std::string reply) {
    for (char& c : reply)
        if (c == '\r' || c == '\n') c = ' ';
    return reply;
}
uint64_t hash_of(const std::string& key) { return FlatStore::hash_key(slice(key)); }

// Two owners. `a` and `b` share one deadline, the instant every unit will read.
struct Bed {
    std::unique_ptr<Server> server = std::make_unique<Server>();
    Server& s = *server;
    std::string a, b, peer, past;
    FlatStore* late = nullptr;  // the owner that is held between two fragments
    uint64_t expired() const { return s.shard(1).stats().expired; }
    const bool armed;

    // Read-local stores have their own insert, erase and eviction paths. Nobody reads
    // from another thread here, so retired objects go at once. Call it again after a
    // unit retires: the shared driver drops records through the shutdown path, which
    // also frees the sidecar such a store owns from boot.
    void arm() {
        static KvBlockCache blocks;  // outlives the stores: the process exits
        for (int shard = 0; armed && shard < 2; ++shard) {
            auto& store = s.shard(shard).store();
            require(store.prepare_read_local(), "armed store");
            store.configure_read_local(true, {nullptr, [](void*, void* owner, void* p, size_t n,
                ReadLocalRetireSink::ReclaimFn reclaim) { reclaim(owner, p, n); }, &blocks});
        }
    }

    explicit Bed(MaxmemoryPolicy policy = MaxmemoryPolicy::NoEviction, bool read_local = false)
        : armed(read_local) {
        require(command_registry_init(false), "registry");
        Config cfg;
        cfg.databases = 16;
        cfg.shards = 16;
        cfg.key_lb = cfg.client_lb = 0;
        if (policy != MaxmemoryPolicy::NoEviction) {
            cfg.maxmemory = 1ull << 30;
            cfg.maxmemory_policy = policy;
        }
        require(s.prepare_boot(cfg) && s.init(cfg), "owner state");
        // No worker grows the one-key boot window here. The reader and intervening writes must coexist.
        fixed_window(s);
        command_bind_server(&s);
        std::string error;
        require(acl_initialize(s, cfg, error), "ACL");
        for (unsigned i = 0; i < s.nthreads(); ++i)
            require(s.thread(i).init_task_inbox_local_fused(), "owner inbox");
        require(s.active_expire_enabled() && s.worker_of_shard(0) != s.worker_of_shard(1),
                "active timer and two owners");
        arm();
        instant = now_realtime_ms();
        late = &s.shard(1).store();
        a = key_on(s, 0, "early");
        b = key_on(s, 1, "late");
        peer = key_on(s, 1, "peer");
        past = key_on(s, 1, "past");
        put(a, instant);
        put(b, instant);
        put(peer, instant);
        put(past, instant - 1);
    }
    void put(const std::string& key, int64_t deadline) {
        auto& shard = s.shard(sid(s, key));
        shard.set_cached_now_ms(instant);
        auto* value = kvobj_new_string(slice(key), Slice("v"), deadline);
        require(value && shard.store().insert(hash_of(key), value) ==
                             FlatStore::InsertResult::Inserted, "insert");
    }
    bool stored(const std::string& key) const {
        return late->find_resident(hash_of(key), slice(key)) != nullptr;
    }
    void pass_one_ms() {
        ++instant;
        for (unsigned i = 0; i < s.nshards(); ++i) s.shard(i).set_cached_now_ms(instant);
    }
    void reap() {
        for (int pass = 0; pass < 4; ++pass) late->active_expire(late->capacity());
    }
};

enum class Removal { Active, Lazy, Notify, Scan, Evict };
const char* name_of(Removal how) {
    const char* names[] = {"active", "lazy", "notify", "scan", "evict"};
    return names[static_cast<int>(how)];
}

// One real removal pass by the late owner while a unit still needs `b`.
// Returns what is wrong with it, or nothing.
std::string remove(Bed& bed, Removal how) {
    auto& store = *bed.late;
    std::string wrong;
    if (how == Removal::Evict) {
        require(store.configure_maxmemory(true, 0, MaxmemoryPolicy::AllKeysRandom, 64),
                "arm owner eviction");
        uint32_t victims = 0;
        for (int step = 0; step < 64; ++step) victims += store.evict_over_limit();
        store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
        require(victims, "the owner evicts");
        if (bed.stored(bed.peer) || bed.stored(bed.past)) wrong += " unnamed key kept";
        if (!bed.stored(bed.b)) wrong += " named key evicted";
        return wrong;
    }
    std::vector<std::pair<NotifyEventId, std::string>> events;
    FlatNotifySink sink{&events, [](void*, uint32_t) { return true; },
                        [](void* context, uint32_t, NotifyEventId event, Slice key) {
                            static_cast<decltype(events)*>(context)->emplace_back(
                                event, std::string(key.p, key.n));
                        }};
    const auto binding = store.notify_binding();
    if (how == Removal::Notify) notify_bind_flat_store(&store, &sink);
    std::vector<std::string> seen;
    if (how == Removal::Active) bed.reap();
    if (how == Removal::Lazy || how == Removal::Notify)
        for (const auto& key : {bed.past, bed.b, bed.peer})
            if (how == Removal::Lazy ? store.find(hash_of(key), slice(key))
                                     : store.find_notify(hash_of(key), slice(key), &sink))
                seen.push_back(key);
    if (how == Removal::Scan) {
        uint64_t cursor = 0;
        do cursor = store.scan(cursor, 1024, [&](KvObj* o) {
                seen.emplace_back(o->key().p, o->key().n);
            });
        while (cursor);
    }
    if (!seen.empty()) wrong += " later reader sees a lapsed key";
    if (bed.stored(bed.past)) wrong += " key lapsed before the instant kept";
    if (!bed.stored(bed.b)) wrong += " key of the open unit removed";
    const uint64_t gone = !bed.stored(bed.past) + !bed.stored(bed.b) + !bed.stored(bed.peer);
    if (bed.expired() != gone)
        wrong += " expired count";
    if (how == Removal::Notify) {
        store.bind_notify(binding);
        // Expired is announced by the pass that removes the key, never before.
        unsigned announced = 0;
        for (const auto& [event, key] : events)
            if (event == NotifyEventId::Expired) {
                ++announced;
                if (bed.stored(key)) wrong += " event for a stored key";
            }
        if (announced != bed.expired()) wrong += " event count";
    }
    return wrong;
}

// After the unit: whatever was held back goes, once.
std::string drained(Bed& bed) {
#ifdef TOMO_EXPIRY_CUTS
    ExpiryCuts::settle(0);  // the IO's next pass
#endif
    bed.pass_one_ms();
    bed.reap();
    std::string wrong;
    if (bed.stored(bed.b) || bed.stored(bed.peer) || bed.stored(bed.past)) wrong += " debt left";
    if (bed.expired() != 3) wrong += " expired " + std::to_string(bed.expired()) + " of 3";
    return wrong;
}

void lead(PublishedExec& exec, int shard) {
    exec.state->debug_fanout_lead = shard;
    exec.state->debug_fanout_deadline = UINT64_MAX;
}

// EXEC reads both keys twice. The late owner has started its fragment and waits.
bool exec_reads(Removal how, bool armed = false, bool enable_late = false) {
    Bed bed(how == Removal::Evict && !enable_late ? MaxmemoryPolicy::AllKeysRandom
                                                 : MaxmemoryPolicy::NoEviction, armed);
    PublishedExec exec(bed.s, {{"MGET", bed.a, bed.b}, {"MGET", bed.a, bed.b}});
    auto& first = *exec.state->commands.front();
    require(exec.state->now_cut_ms == instant, "the unit reads the shared deadline");
    lead(exec, 0);
    for (size_t pass = 0; pass <= exec.tasks.size() && !first.values[0].present; ++pass)
        exec.step();
    require(first.values[0].present && first.shard_done[0] && !first.shard_done[1],
            "one owner has read, the other has not");
    bed.pass_one_ms();
    if (enable_late) {
        // A one-byte global limit gives shard 1 a finite zero-byte share.
        // Publish it between owner turns, then apply that share in remove().
        require(!bed.s.maxmemory_configured(), "EXEC began with maxmemory off");
        bed.s.set_maxmemory_config(1, MaxmemoryPolicy::AllKeysRandom, 64);
        require(bed.s.maxmemory_configured(), "maxmemory enabled during EXEC");
    }
    std::string wrong = remove(bed, how);
    const auto reply = exec.finish();
    if (reply != "*2\r\n" + kPair + kPair) wrong += " torn " + text(reply);
    if (how != Removal::Evict) wrong += drained(bed);
    std::printf("EXEC %s:%s\n", name_of(how), wrong.empty() ? " one instant" : wrong.c_str());
    return wrong.empty();
}

// The same hash field on both sides of a cross-owner child.
bool exec_field(bool lazy) {
    Bed bed;
    auto& s = bed.s;
    const auto p0 = key_on(s, 0, "plain"), p1 = key_on(s, 1, "plain");
    const auto held = key_on(s, 1, "hash"), old = key_on(s, 1, "old");
    for (const auto& key : {p0, p1}) require(local(s, {"SET", key, "v"}) == "+OK\r\n", "plain");
    const auto field = [&](const std::string& key) {
        require(local(s, {"HSET", key, "f", "v", "keep", "v"}) == ":2\r\n", "hash");
        require(local(s, {"HPEXPIREAT", key, std::to_string(instant + 1), "FIELDS", "1", "f"}) ==
                    "*1\r\n:1\r\n", "field deadline");
    };
    field(old);
    bed.pass_one_ms();  // `old` lapses before the unit's instant
    field(held);
    PublishedExec exec(s, {{"HGET", held, "f"}, {"MGET", p0, p1}, {"HGET", held, "f"}});
    lead(exec, 1);
    exec.step();
    exec.step();
    require(exec.state->commands[0]->finished && !exec.state->commands[1]->finished,
            "first field read done, second behind the other owner");
    bed.pass_one_ms();
    std::string wrong;
    if (lazy) {
        for (const auto& key : {old, held})
            if (local(s, {"HGET", key, "f"}) != kNil) wrong += " later reader sees the field";
        if (local(s, {"HGET", held, "keep"}) != kValue) wrong += " live field lost";
    } else
        bed.reap();
    if (bed.late->field_expired() != 1)
        wrong += " fields removed " + std::to_string(bed.late->field_expired()) + " of 1";
    const auto reply = exec.finish();
    if (reply != "*3\r\n" + kValue + kPair + kValue) wrong += " torn " + text(reply);
#ifdef TOMO_EXPIRY_CUTS
    ExpiryCuts::settle(0);
#endif
    bed.pass_one_ms();
    bed.reap();
    if (bed.late->field_expired() != 2) wrong += " field debt left";
    std::printf("EXEC field %s:%s\n", lazy ? "lazy" : "active",
                wrong.empty() ? " one instant" : wrong.c_str());
    return wrong.empty();
}

bool fanout(const Args& verb, const char* label) {
    Bed bed;
    Args args = verb;
    args.push_back(bed.a);
    args.push_back(bed.b);
    Fanout op(bed.s, args);
    std::string wrong;
    bool raced = false;
    op.run([&](const Task& task, ScriptPhase phase) {
        const bool reading = op.state->kind != Kind::Script || phase == ScriptPhase::Read;
        if (raced || !reading) return;
        require(task.shard == 0, "the early owner reads first");
        raced = true;
        bed.pass_one_ms();
        wrong = remove(bed, Removal::Active);
    });
    require(raced, "removal between two reads");
    const auto reply = op.retire();
    if (reply != kPair) wrong += " torn " + text(reply);
    wrong += drained(bed);
    std::printf("%s:%s\n", label, wrong.empty() ? " one instant" : wrong.c_str());
    return wrong.empty();
}
bool mget() { return fanout({"MGET"}, "MGET"); }

// Equal deadlines under memory pressure. volatile-ttl prefers the lapsed keys, which
// are the ones the unit still sees. They are the last to go, but they do go: a hold
// must not turn into an out-of-memory error.
bool mget_evict(bool armed) {
    Bed bed(MaxmemoryPolicy::VolatileTtl, armed);
    auto& store = *bed.late;
    const auto x = key_on(bed.s, 1, "live-x"), y = key_on(bed.s, 1, "live-y");
    for (const auto& key : {x, y}) bed.put(key, instant + 1000);
    const auto limit = [&](uint64_t bytes) {
        require(store.configure_maxmemory(true, bytes, MaxmemoryPolicy::VolatileTtl, 64), "limit");
    };
    limit(1 << 30);  // the first call also builds the idle clock, which is charged
    const auto evict_one = [&] {
        limit(store.accounted_bytes() - 1);
        return store.evict_over_limit() == 1;
    };
#ifdef TOMO_EXPIRY_CUTS
    uint16_t ticket = 0;  // a second unit with the same instant, open past the first
    ExpiryCuts::enter(6, ticket, [] { return instant.load(); });
#endif
    Fanout op(bed.s, {"MGET", bed.a, bed.b});
    std::string wrong;
    bool raced = false;
    op.run([&](const Task& task, ScriptPhase) {
        if (raced) return;
        require(task.shard == 0, "the early owner reads first");
        raced = true;
        bed.pass_one_ms();
        for (int i = 0; i < 3; ++i) require(evict_one(), "a victim");
        if (bed.stored(bed.past) || bed.stored(x) || bed.stored(y)) wrong += " free victim kept";
        if (!bed.stored(bed.b)) wrong += " key of the open unit evicted";
    });
    require(raced, "eviction between two reads");
    const auto reply = op.retire();
    bed.arm();
    if (reply != kPair) wrong += " torn " + text(reply);
#ifdef TOMO_EXPIRY_CUTS
    if (!evict_one() || !evict_one() || store.size()) wrong += " no last resort";
    ExpiryCuts::leave(ticket);
#endif
    std::printf("MGET evict%s:%s\n", armed ? " armed" : "",
                wrong.empty() ? " one instant" : wrong.c_str());
    return wrong.empty();
}
bool script() {
    return fanout({"EVAL_RO", "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}", "2"},
                  "EVAL_RO");
}

// Another client's MSETNX, for which `b` is gone, installs a new value over it. Its other
// owner refuses. The key goes back, and the open unit must still see it. The second form
// has the key named by a second refused write too, which the clean-up treats separately.
bool undone(bool twice, bool armed) {
    Bed bed(MaxmemoryPolicy::NoEviction, armed);
    auto& s = bed.s;
    const auto taken = key_on(s, 0, "taken");
    bed.put(taken, -1);
    Fanout op(s, {"MGET", bed.a, bed.b});
    std::string wrong;
    bool raced = false;
    op.run([&](const Task& task, ScriptPhase) {
        if (raced) return;
        require(task.shard == 0, "the early owner reads first");
        raced = true;
        bed.pass_one_ms();
        std::vector<std::unique_ptr<Fanout>> refused;
        for (int i = 0; i <= twice; ++i) {
            refused.push_back(std::make_unique<Fanout>(s, Args{"MSETNX", bed.b, "n", taken, "n"}));
            refused.back()->first(0);  // the last to arrive runs first, with all claims placed
            refused.back()->run([](const Task&, ScriptPhase) {});
        }
        for (auto& write : refused)
            if (const auto reply = write->retire(false); reply != ":0\r\n")
                wrong += " not refused " + text(reply);
        release_records(s);
        bed.arm();
        if (!bed.stored(bed.b)) wrong += " key of the open unit removed";
    });
    require(raced, "a refused write between two reads");
    const auto reply = op.retire();
    bed.arm();
    if (reply != kPair) wrong += " torn " + text(reply);
    std::printf("MGET undo%s%s:%s\n", twice ? " twice" : "", armed ? " armed" : "",
                wrong.empty() ? " one instant" : wrong.c_str());
    return wrong.empty();
}

// A lookup leaves a lapsed key in its slot while the shard has versions of other keys. Three
// refused MSETNX must still end the key once, although each of them wrote and was undone.
bool refused_once() {
    Bed bed;
    auto& s = bed.s;
    const auto taken = key_on(s, 0, "taken"), busy = key_on(s, 1, "busy");
    bed.put(taken, -1);
    std::string wrong;
    for (int i = 0; i < 3; ++i) {
        require(bed.late->atomic_script_pin(hash_of(busy), slice(busy)), "reserve another key");
        require(local(s, {"SET", busy, "v"}) == "+OK\r\n" &&
                    bed.late->atomic_has_record(hash_of(busy), slice(busy)), "its version");
        bed.late->atomic_script_unpin(hash_of(busy), slice(busy));
        Fanout write(s, {"MSETNX", bed.past, "n", taken, "n"});
        write.first(0);
        write.run([](const Task&, ScriptPhase) {});
        if (const auto reply = write.retire(); reply != ":0\r\n") wrong += " " + text(reply);
    }
    bed.reap();
    if (bed.stored(bed.past)) wrong += " key kept";
    if (bed.expired() != 1) wrong += " expired " + std::to_string(bed.expired()) + " of 1";
    std::printf("MSETNX refused:%s\n", wrong.empty() ? " the key ends once" : wrong.c_str());
    return wrong.empty();
}

#ifdef TOMO_EXPIRY_CUTS
// The bound moves on when owners finish, however long the reply stays queued,
// and no path that ends a unit keeps its instant.
bool release() {
    Bed bed;
    auto& s = bed.s;
    std::string wrong;
    const auto open = [&](uint32_t units, const char* what) {
        if (ExpiryCuts::outstanding(0) != units)
            wrong += std::string(" ") + what + "=" + std::to_string(ExpiryCuts::outstanding(0));
    };
    open(0, "idle");
    {
        PublishedExec exec(s, {{"MGET", bed.a, bed.b}, {"MGET", bed.a, bed.b}});
        open(1, "published EXEC");
        exec.complete();
        open(0, "completed EXEC, reply unretired");
        exec.finish();
        open(0, "retired EXEC");
    }
    {
        PublishedExec exec(s, {{"MGET", bed.a, bed.b}, {"SET", bed.peer, "x"}});
        auto& decision = exec.state->decision;
        decision.phase.store(TxnPhase::Wounded);
        decision.epoch.store(kAtomicCancelledEpoch);
        decision.aborted.store(true);
        exec.complete();
        open(0, "wounded attempt");
        require(s.multi_retry_lane(0).head.exchange(nullptr) == &exec.state->retry, "one retry");
        exec.finish();
    }
    {
        // Lowered children belong to the EXEC. Unpublished it owns nothing.
        Client client{-1};
        client.set_id(719);
        require(multi_io(s, client, {"MULTI"}) == "+OK\r\n", "MULTI");
        require(multi_io(s, client, {"SUNION", bed.a, bed.b}) == "+QUEUED\r\n", "child");
        Request request({"EXEC"});
        MultiExecState* state = nullptr;
        require(multi_handle_io(s, client, request.op, 0, state) == MultiIoAction::Dispatch &&
                    state->commands.front()->scatter, "lowered child");
        open(0, "unpublished EXEC");
        client.multi_session()->pending = nullptr;
        multi_abandon_unpublished(state);
        open(0, "abandoned EXEC");
    }
    {
        Fanout op(s, {"MGET", bed.a, bed.b});
        open(1, "published MGET");
        op.run([](const Task&, ScriptPhase) {});
        open(0, "completed MGET, reply unretired");
        op.retire();
        open(0, "retired MGET");
    }
    {
        Request request({"MGET", bed.a, bed.b});
        Client client{-1};
        client.set_id(720);
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        require(xshard_prepare(s, request.op, pool, 0, client.id(), dispatch, false, &client) ==
                    ScatterPrepare::Ready, "prepare");
        open(1, "prepared MGET");
        xshard_abandon_unpublished(dispatch.state, pool, 0);
        open(0, "refused MGET");
    }
    ExpiryCuts::settle(0);
    if (ExpiryCuts::reap_bound(instant + 1) != instant + 1) wrong += " bound left behind";
    std::printf("release:%s\n", wrong.empty() ? " every end path" : wrong.c_str());
    return wrong.empty();
}

// The bookkeeping alone, with a clock of its own. Lane 5 is used by nobody here.
bool lane() {
    std::string wrong;
    int64_t clock = 100, probe = 1000;
    const auto now = [&] { return clock; };
    const auto bound = [&](int64_t want, const char* what) {
        const int64_t got = ExpiryCuts::reap_bound(++probe);
        if (got != std::min(want, probe)) wrong += std::string(" ") + what;
    };
    const int64_t none = INT64_MAX;
    uint16_t a = 0, b = 0, c = 0, d = 0;
    bound(none, "idle");
    if (ExpiryCuts::enter(5, a, now) != 100) wrong += " instant";
    bound(100, "first");
    clock = 105;
    ExpiryCuts::enter(5, b, now);
    clock = 107;
    ExpiryCuts::enter(5, c, now);
    bound(100, "oldest");
    ExpiryCuts::leave(a);
    ExpiryCuts::leave(a);
    bound(100, "unsettled");
    if (!ExpiryCuts::settle(5)) wrong += " settle";
    bound(105, "second group");
    clock = 110;
    ExpiryCuts::enter(5, d, now);
    ExpiryCuts::leave(b);
    ExpiryCuts::settle(5);
    bound(105, "shared group");
    ExpiryCuts::leave(c);
    ExpiryCuts::settle(5);
    bound(110, "third group");
    clock = 90;  // set back below a running unit
    if (ExpiryCuts::enter(5, a, now) != 90) wrong += " instant after set back";
    bound(90, "set back");
    ExpiryCuts::leave(d);
    ExpiryCuts::settle(5);
    bound(90, "set back, other group");
    ExpiryCuts::leave(a);
    ExpiryCuts::settle(5);
    bound(none, "drained");
    // A lookup announces a removal and then performs it, with two questions. An owner
    // that meets an announcement must get one answer to both, whatever the IO does next.
    int64_t met = 0;
    ++probe;
    ExpiryCuts::enter(5, a, [&] {
        met = ExpiryCuts::reap_bound(probe);
        return clock;
    });
    ExpiryCuts::leave(a);
    ExpiryCuts::settle(5);
    if (met != INT64_MIN || ExpiryCuts::reap_bound(probe) != met) wrong += " two answers";
    bound(none, "next clock value");
    if (ExpiryCuts::settle(5) || ExpiryCuts::outstanding(5)) wrong += " not idle";
    std::printf("lane:%s\n", wrong.empty() ? " groups, set back and drain" : wrong.c_str());
    return wrong.empty();
}

// The handshake under real threads. Owners remove everything the bound allows
// and record how far they went. No removal may reach an open unit's instant.
// The control reads its clock before it announces, which must be caught.
uint64_t race(bool clock_first, int ms) {
    std::atomic<int64_t> clock{1}, removed{0};
    std::atomic<uint64_t> violations{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    threads.emplace_back([&] { while (!stop) clock.fetch_add(1); });
    for (int owner = 0; owner < 3; ++owner)
        threads.emplace_back([&] {
            while (!stop) {
                const int64_t now = clock.load();
                const int64_t bound = ExpiryCuts::reap_bound(now);
                for (int64_t prior = removed.load();
                     prior < bound && !removed.compare_exchange_weak(prior, bound);) {}
            }
        });
    for (uint32_t io = 10; io < 12; ++io)
        threads.emplace_back([&, io] {
            while (!stop) {
                uint16_t tickets[4] = {};
                int64_t cuts[4] = {};
                for (int i = 0; i < 4; ++i) {
                    const int64_t early = clock.load();
                    if (clock_first)
                        for (int spin = 0; spin < 64; ++spin) __builtin_ia32_pause();
                    cuts[i] = ExpiryCuts::enter(io, tickets[i], [&] {
                        return clock_first ? early : clock.load();
                    });
                    for (int spin = 0; spin < 32; ++spin) __builtin_ia32_pause();
                    for (int k = 0; k <= i; ++k)
                        if (tickets[k] && removed.load() > cuts[k]) ++violations;
                    if (i == 1) ExpiryCuts::leave(tickets[0]), ExpiryCuts::settle(io);
                }
                for (auto& ticket : tickets) ExpiryCuts::leave(ticket);
                ExpiryCuts::settle(io);
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    stop = true;
    for (auto& thread : threads) thread.join();
    require(removed.load() > 1, "owners removed something");
    return violations;
}
bool handshake() {
    const auto good = race(false, 1500);
    uint64_t control = 0;
    for (int round = 0; round < 8 && !control; ++round) control = race(true, 250);
    std::printf("handshake: violations %lu, clock-first control %lu\n", good, control);
    return !good && control;
}
}
#include "v13_expirycut_twin.h"
#include "v13_execcut_twin.h"
namespace {
#endif

// The same two reads of one read-only EXEC, with another client's plain SET between them
// instead of a removal. `between` does this with every kind of write.
bool plain_write() {
    Bed bed;
    auto& s = bed.s;
    const auto p0 = key_on(s, 0, "plain"), p1 = key_on(s, 1, "plain"), q = key_on(s, 1, "twice");
    for (const auto& key : {p0, p1, q})
        require(local(s, {"SET", key, "v"}) == "+OK\r\n", "plain");
    PublishedExec exec(s, {{"GET", q}, {"MGET", p0, p1}, {"GET", q}});
    lead(exec, 1);
    exec.step();
    exec.step();
    require(exec.state->commands[0]->finished && !exec.state->commands[1]->finished,
            "first read done, second behind the other owner");
    require(local(s, {"SET", q, "w"}) == "+OK\r\n", "another client's SET");
    const auto reply = exec.finish();
    std::printf("read-only EXEC around a plain SET: %s\n", text(reply).c_str());
    return reply == "*3\r\n" + kValue + kPair + kValue;
}

// With maxmemory on, an EXEC of one SET overwrites a value of the same length where it lies, but
// not while any other EXEC is open.
bool exec_overwrite() {
    Bed bed(MaxmemoryPolicy::AllKeysRandom);
    auto& s = bed.s;
    const auto p0 = key_on(s, 0, "plain"), p1 = key_on(s, 1, "plain"), q = key_on(s, 1, "twice");
    for (const auto& key : {p0, p1, q})
        require(local(s, {"SET", key, "v"}) == "+OK\r\n", "plain");
    PublishedExec exec(s, {{"GET", q}, {"MGET", p0, p1}, {"GET", q}});
    lead(exec, 1);
    exec.step();
    exec.step();
    PublishedExec other(s, {{"SET", q, "w"}});
    require(other.finish(false) == "*1\r\n+OK\r\n", "another client's EXEC");
    const auto reply = exec.finish(false);
    std::printf("read-only EXEC around an EXEC of one SET: %s\n", text(reply).c_str());
    return tidy(s) && reply == "*3\r\n" + kValue + kPair + kValue &&
           local(s, {"GET", q}) == "$1\r\nw\r\n";
}

// An EXEC that is not refused never reads a watched key as gone. The key passes the check on its
// own owner, and lapses before the other owner gets to the EXEC.
bool watch_deadline() {
    Bed bed;
    auto& s = bed.s;
    const auto plain = key_on(s, 0, "plain");
    require(local(s, {"SET", plain, "v"}) == "+OK\r\n", "plain");
    PublishedExec exec(s, {{"GET", bed.b}, {"GET", plain}}, bed.b);
    require(exec.state->now_cut_ms == instant, "alive for the last time");
    const size_t late = exec.tasks[0].shard == 1 ? 0 : 1;
    exec.visit(late);
    require(!s.shard(1).stats().expired, "the check saw it alive");
    bed.pass_one_ms();
    const auto reply = exec.finish();
    std::printf("EXEC with a watched key that lapses before the reads: %s\n", text(reply).c_str());
    return reply == "*-1\r\n" || reply == kPair;
}

static bool nested_clock() {
    Bed bed;
    auto& shard = bed.s.shard(1);
    const auto owner = shard.now_ms();
    const auto both = [&](int64_t value) {
        return shard.now_ms() == value && shard.store().reap_bound() == value;
    };
    {
        PinnedNowMs outer(shard, owner - 1);
        if (!both(owner - 1)) return false;
        {
            PinnedNowMs same(shard, owner - 1);
            PinnedNowMs zero(shard, 0);
            if (!both(owner - 1)) return false;
            shard.set_cached_now_ms(owner + 1);
        }
        if (!both(owner - 1)) return false;
    }
    return both(owner);
}

struct Scenario {
    const char* name;
    bool (*run)();
};
const Scenario kScenarios[] = {
    {"nested-clock", nested_clock},
    {"exec-active", [] { return exec_reads(Removal::Active); }},
    {"exec-lazy", [] { return exec_reads(Removal::Lazy); }},
    {"exec-notify", [] { return exec_reads(Removal::Notify); }},
    {"exec-scan", [] { return exec_reads(Removal::Scan); }},
    {"exec-evict", [] { return exec_reads(Removal::Evict); }},
    {"exec-evict-armed", [] { return exec_reads(Removal::Evict, true); }},
    {"exec-enable", [] { return exec_reads(Removal::Evict, false, true); }},
    {"exec-enable-armed", [] { return exec_reads(Removal::Evict, true, true); }},
    {"field-active", [] { return exec_field(false); }},
    {"field-lazy", [] { return exec_field(true); }},
    {"mget", mget},
    {"mget-evict", [] { return mget_evict(false); }},
    {"mget-evict-armed", [] { return mget_evict(true); }},
    {"script", script},
    {"undo", [] { return undone(false, false); }},
    {"undo-armed", [] { return undone(false, true); }},
    {"undo-twice", [] { return undone(true, false); }},
    {"undo-twice-armed", [] { return undone(true, true); }},
    {"refused-once", refused_once},
#ifdef TOMO_EXPIRY_CUTS
    {"release", release},
    {"lane", lane},
    {"handshake", handshake},
    {"twin", [] { return twin(false); }},
    {"twin-armed", [] { return twin(true); }},
    {"between", [] { return between(false); }},
    {"between-armed", [] { return between(true); }},
#endif
    {"plain-write", plain_write},
    {"exec-overwrite", exec_overwrite},
    {"watch-deadline", watch_deadline},
};
}

int main(int argc, char** argv) {
    unsigned failed = 0, ran = 0;
    for (const auto& scenario : kScenarios) {
        if (argc == 2 && std::string_view(argv[1]) != scenario.name) continue;
        ++ran;
        std::fflush(stdout);
        const pid_t pid = fork();
        require(pid >= 0, "fork");
        if (!pid) {
            const bool passed = scenario.run();
            std::fflush(stdout);
            _exit(passed ? 0 : 1);
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "waitpid");
        const bool passed = WIFEXITED(status) && !WEXITSTATUS(status);
        failed += !passed;
        std::printf("%s %s%s\n", passed ? "PASS" : "FAIL", scenario.name,
                    WIFSIGNALED(status) ? " CRASH" : "");
    }
    require(ran, "unknown scenario");
    std::printf("%u of %u scenarios failed\n", failed, ran);
    return failed ? 1 : 0;
}
