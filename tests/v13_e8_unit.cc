// Exercise the actual owner handlers and the same foreign captures as D-W5.
#define main d_w5_original_main
#include "v13_d_w5_native.cc"
#undef main
#include "v13_local_fixture.h"
#include "src/net/zc_calibrate.h"

using namespace data_test;
namespace {
using Policy = MaxmemoryPolicy;
constexpr int64_t tick = 256000;
constexpr Policy clocks[] = {Policy::NoEviction, Policy::AllKeysRandom, Policy::VolatileRandom,
                             Policy::VolatileTtl, Policy::AllKeysLru, Policy::VolatileLru};
void at(Shard& sh, int64_t ms) {
    sh.set_cached_now_ms(ms);
}
void limit(FlatStore& s, Policy p, bool enabled = true) {
    require(s.configure_maxmemory(enabled, enabled ? UINT64_MAX : 0, p, 1), "configure");
    while (s.score_walk_due()) s.active_expire(1);  // the walk for new scores
}
void clocks_and_commands(Results& out) {
    for (auto policy : clocks) {
        Fixture f;
        auto& s = f.store;
        const std::string name = maxmemory_policy_name(policy);
        const auto idle = [&] { return f.call({"OBJECT","IDLETIME","key"}); };
        at(f.sh, 30*tick+1);
        limit(s, policy);
        require(f.call({"SET","key","value"}) == "+OK\r\n", "insert");
        auto* object = f.lookup(Slice("key"));
        require(object, "stored key");
        out.check(s.object_bytes() == kvobj_size(object), name + " no idle index");
        at(f.sh, 30*tick+500);
        out.check(idle() == ":0\r\n", name + " within a second");
        at(f.sh, 31*tick);
        out.check(idle() == ":255\r\n" && idle() == ":255\r\n", name + " whole seconds, OBJECT no touch");
        s.set_no_touch(true);
        require(f.call({"GET","key"}) == "$5\r\nvalue\r\n", "owner read");
        require(f.call({"SET","key","again"}) == "+OK\r\n", "owner write");
        out.check(idle() == ":255\r\n", name + " NO-TOUCH");
        s.set_no_touch(false);
        require(f.call({"GET","key"}) == "$5\r\nagain\r\n", "touch");
        out.check(idle() == ":0\r\n", name + " owner touch");
        at(f.sh, 32*tick);
        out.check(idle() == ":256\r\n", name + " after 256 seconds");
        at(f.sh, 63*tick);
        out.check(idle() == ":8192\r\n", name + " after 8,192, where five bits of a clock begin anew");
        at(f.sh, 5000*tick);
        out.check(idle() == ":" + std::to_string(4969*256) + "\r\n", name + " after two weeks");
        limit(s, Policy::AllKeysLfu);
        out.check(idle().starts_with("-ERR An LFU maxmemory policy is selected, idle time not tracked.") &&
                  f.call({"OBJECT","IDLETIME","missing"}) == "$-1\r\n", name + " LFU error after lookup");
        limit(s, policy);
        at(f.sh, 5001*tick);
        out.check(idle() == ":256\r\n", name + " leaving LFU starts a new clock");
        limit(s, policy, false);
        at(f.sh, 5002*tick);
        out.check(idle() == ":0\r\n", name + " maxmemory off");
        limit(s, policy);
        at(f.sh, 5003*tick);
        out.check(idle() == ":256\r\n", name + " re-enable");
    }
    Fixture f;
    at(f.sh, 32*tick);
    limit(f.store, Policy::AllKeysLru);
    require(f.call({"SET","key","v"}) == "+OK\r\n", "wrap insert");
    at(f.sh, 33*tick+1);
    f.store.set_no_touch(true);
    require(f.store.set_expire(FlatStore::hash_key(Slice("key")), Slice("key"), 34*tick)
             == FlatStore::TtlResult::Updated, "add TTL");
    f.store.set_no_touch(false);
    out.check(f.call({"OBJECT","IDLETIME","key"}) == ":256\r\n", "a new header keeps the date of its key");
    at(f.sh, 34*tick);
    out.check(f.call({"OBJECT","IDLETIME","key"}) == ":512\r\n", "deadline equality stays live");
    at(f.sh, 34*tick+1);
    out.check(f.call({"OBJECT","IDLETIME","key"}) == "$-1\r\n" && !f.store.size(),
              "past deadline expires");
}

void representation(Results& out) {
    FlatStore s;
    bool same = true;
    for (bool ttl : {false, true})
        for (unsigned k : {1u, 8u, 12u, 254u, 255u, 4096u})
            for (bool limited : {false, true}) {
                const std::string bytes(k, 'k');
                limit(s, Policy::NoEviction, limited);
                for (unsigned n = 1; n <= 2048; ++n) {
                    auto* o = s.make_set_string(Slice(bytes), Slice(std::string(n, 'v')), ttl ? 10000 : -1);
                    require(o, "string");
                    same &= (o->encoding() == Enc::Raw) == (n <= 1024);
                    s.discard_set_value(o);
                }
            }
    out.check(same, "the length alone decides where a string lives");
    out.check(!l4prebuild_policy(8191) && !l4prebuild_policy(8192) && l4prebuild_policy(8193),
              "initial SET route starts strictly above 8 KiB");
}
}  // namespace

namespace tomo {
struct CoreConcurrencyTest {
    // A report counts for the time of the read, however late it comes, and changes nothing when the key
    // has been used since. The second report of the same use does not write.
    static void reports(Results& out) {
        Fixture f;
        auto& store = f.store;
        at(f.sh, 100*tick);
        limit(store, Policy::AllKeysLru);
        std::string bytes(sysconf(_SC_PAGESIZE), 'v');
        require(f.call({"SET","key",bytes}) == "+OK\r\n", "seed");
        const auto idle = [&] { return store.object_idle_seconds(f.lookup(Slice("key"))); };
        for (int i = 1; i <= 20; ++i) {  // a step for each time, that another key stays in
            at(f.sh, (100+i)*tick);
            require(f.call({"SET","other" + std::to_string(i),"v"}) == "+OK\r\n", "time");
        }
        struct Case { const char* label; int64_t instant; uint32_t idle; };
        for (const Case& c : {Case{"older than recorded", 90*tick, 20*256}, Case{"late report", 110*tick, 10*256},
                              Case{"another one from before that", 105*tick, 10*256},
                              Case{"between two steps", 112*tick - 5000, 8*256},
                              Case{"at present", 120*tick, 0}, Case{"reader just ahead", 120*tick + 1, 0}}) {
            auto* o = f.lookup(Slice("key"));
            store.note_report(o, c.instant);
            const uint8_t flags = o->read_local_flags();
            store.note_report(o, c.instant);
            out.check(idle() == c.idle && o->read_local_flags() == flags, c.label);
            if (idle() != c.idle) std::printf("  idle %u, expected %u\n", idle(), c.idle);
        }
    }
    static void foreign(Results& out, bool ownership) {
        FusedDrainTest native;
        native.setup();
        const auto name = native.foreign_key('i');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        const auto sid = native.srv_->router().shard_of(h);
        auto& sh = native.srv_->shard(sid);
        auto& s = sh.store();
        ExLoop reader;
        reader.srv_ = native.srv_;
        reader.self_ = &native.srv_->thread(1);
        reader.maxmemory_enabled_ = true;
        const auto read = [&](int64_t ms, bool nt) {
            reader.cached_now_ms_ = ms;
            Op op;
            Client client(-1);
            client.set_no_touch(nt);
            op.reset(client.op_route_flags());
            require(op.push_arg(Slice("GET")) && op.push_arg(key), "local args");
            op.spec = command_lookup(op.cmd_name());
            op.hash = h;
            op.shard = sid;
            require(reader.strict_local_read(op) == ReadLocalFallbackReason::None &&
                        std::string_view(op.reply.data(),op.reply.size()) == "$1\r\nv\r\n",
                    "validated local hit, no owner fallback");
        };
        const auto drain = [&] {
            const auto owner = native.srv_->worker_of_shard(sid);
            require(native.srv_->local_access_pending(owner) &&
                    native.srv_->drain_local_access(owner) == 1 &&
                    !native.srv_->local_access_pending(owner), "owner applies one accepted report");
        };
        // A NO-TOUCH read leaves the owner nothing to do: the reader counts it itself.
        const auto unreported = [&] {
            require(!native.srv_->local_access_pending(native.srv_->worker_of_shard(sid)),
                    "NO-TOUCH read reports nothing");
        };
        int64_t start = 20*tick;
        for (auto p : clocks) {
            start += 10*tick;  // time does not go back
            // The owner asks for a use again when the step of the last one is 256 seconds old, and takes
            // the reports before it looks at its clock.
            reader.foreign_touch_policy_ = local_touch_policy(p);
            at(sh, start);
            limit(s, p);
            auto* value = s.make_set_string(key, Slice("v"));
            require(value && s.insert(h, value) == FlatStore::InsertResult::Inserted, "local seed");
            const auto idle = [&] { return s.object_idle_seconds(s.find_no_touch(h, key)); };
            read(start+tick, true);
            at(sh, start+tick);
            unreported();
            const bool preserved = idle() >= 255;
            // The owner never runs between these two observations. A
            // successful local reply cannot modify a published score.
            const auto prior = value->read_local_flags();
            read(start+tick+1, false);
            const bool untouched = value->read_local_flags() == prior;
            drain();
            at(sh, start+2*tick);
            if (ownership) {
                out.check(untouched && idle() >= 255 && idle() <= 256,
                          std::string(maxmemory_policy_name(p)) + " reader left flags immutable");
                continue;
            }
            const bool touched = untouched && idle() >= 255 && idle() <= 256;
            read(start+3*tick-1, false);
            drain();
            at(sh, start+3*tick-1);
            out.check(preserved && touched && idle() == 0,
                      std::string(maxmemory_policy_name(p)) + " local tick, NO-TOUCH and wrap");
        }
        limit(s, Policy::AllKeysLfu);
        reader.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        auto* value = s.make_set_string(key, Slice("v"));
        require(value && s.insert(h, value) == FlatStore::InsertResult::Inserted, "LFU seed");
        read(start+4*tick, true);
        unreported();
        const auto before = value->eviction_meta();
        read(start+4*tick, false);
        const bool untouched = before == 5 && s.eviction_score(value) == before;
        drain();
        out.check(untouched && s.eviction_score(value) == 6,
                  ownership ? "LFU reader left flags immutable" : "LFU local first trial and NO-TOUCH");
        native.queue.drain_shutdown();
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    require(command_registry_init(false, true, true), "registry");
    Results out;
    const bool ownership = argc == 2 && std::string_view(argv[1]) == "ownership";
    if (!ownership) {
        representation(out);
        clocks_and_commands(out);
        CoreConcurrencyTest::reports(out);
    }
    CoreConcurrencyTest::foreign(out, ownership);
    return out.finish();
}
