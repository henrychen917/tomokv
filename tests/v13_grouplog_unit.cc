// Drive the same owner joins as atomic_survivors_unit, without starting workers.
// -DV13_GROUPLOG_BASE compiles the same schedules against the T0 source for the before run.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#define V13_LOG_CASES "v13_grouplog_cases.inc"
#include "v13_writer_fixture.h"
using namespace tomo;
namespace {
enum Stage { Idle, Begin, Image, Finish, Decide };
const char* stage_name[] = {"", "begin", "image", "finish", "decide"};
Stage armed;
int target;
unsigned hits;
#ifndef V13_GROUPLOG_BASE
FlatStore* voting;
uint32_t expected_slots, expected_deadlines, candidates;
void check_reservations() {
    require(voting->slot_promises() == expected_slots &&
                voting->expire_count() == expected_deadlines,
            "local slots and deadlines held during staging");
}
#endif
AofManager* log;
bool reject(AofProducer* p, Stage stage) {
    if (stage != armed || p->sid() != target) return false;
    ++hits;
    return true;
}
// Every fragment is staged. The log closes before the group's decision.
void close_log() {
    ++hits;
    log->fail("closed between staging and decision");
}
}
// The refusals are injected at the producer's interface, by its mangled names in either engine.
#if TOMO_STRICT_BUILD
#define PRODUCER(name) _ZN11tomo_strict11AofProducer##name
#else
#define PRODUCER(name) _ZN4tomo11AofProducer##name
#endif
#define BEGIN PRODUCER(11begin_groupERKSt10shared_ptrINS_16AofGroupDecisionEE)
#define IMAGE PRODUCER(23record_group_post_imageERNS_9FlatStoreEmNS_5SliceE)
#define CANDIDATE PRODUCER(22record_group_candidateENS_5SliceEPKNS_5KvObjE)
#define VISIBLE PRODUCER(31record_group_visible_post_imageERNS_9FlatStoreEmNS_5SliceE)
#define FLUSH PRODUCER(18record_group_flushEi)
#define FINISH PRODUCER(12finish_groupEv)
#define GLUE_(a, b) a##b
#define GLUE(a, b) GLUE_(a, b)
#define REAL(symbol) GLUE(__real_, symbol)
#define WRAP(symbol) GLUE(__wrap_, symbol)
extern "C" {
bool REAL(BEGIN)(AofProducer*, const std::shared_ptr<AofGroupDecision>&);
bool WRAP(BEGIN)(AofProducer* p, const std::shared_ptr<AofGroupDecision>& d) {
#ifndef V13_GROUPLOG_BASE
    if (voting) check_reservations();
#endif
    return !reject(p, Begin) && REAL(BEGIN)(p, d);
}
#ifndef V13_GROUPLOG_BASE
bool REAL(CANDIDATE)(AofProducer*, Slice, const KvObj*);
bool WRAP(CANDIDATE)(AofProducer* p, Slice key, const KvObj* object) {
    if (voting && ++candidates == 2 && reject(p, Image)) return false;
    return REAL(CANDIDATE)(p, key, object);
}
#endif
bool REAL(IMAGE)(AofProducer*, FlatStore&, uint64_t, Slice);
bool WRAP(IMAGE)(AofProducer* p, FlatStore& store, uint64_t hash, Slice key) {
    return !reject(p, Image) && REAL(IMAGE)(p, store, hash, key);
}
bool REAL(VISIBLE)(AofProducer*, FlatStore&, uint64_t, Slice);
bool WRAP(VISIBLE)(AofProducer* p, FlatStore& store, uint64_t hash, Slice key) {
    return !reject(p, Image) && REAL(VISIBLE)(p, store, hash, key);
}
bool REAL(FLUSH)(AofProducer*, int);
bool WRAP(FLUSH)(AofProducer* p, int db) { return !reject(p, Image) && REAL(FLUSH)(p, db); }
bool REAL(FINISH)(AofProducer*);
bool WRAP(FINISH)(AofProducer* p) {
#ifndef V13_GROUPLOG_BASE
    if (voting) check_reservations();
#endif
    const bool staged = REAL(FINISH)(p) && !reject(p, Finish);
    if (armed == Decide && p->sid() == target) close_log();
    return staged;
}
}

namespace tomo {
struct CoreConcurrencyTest {
    static void init(PersistFixTest& f) {
        auto& s = f.server;
        PersistFixTest::place_owners(s.topo_, s.placement_);
        Config cfg;
        cfg.shards = 2;
        cfg.databases = 1;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.appendonly = true;
        cfg.appendfsync = AppendFsyncPolicy::No;
        cfg.read_local = cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        require(s.init(cfg), "serverless owners");
        g_ring_epoll_mode = true;
        require(f.ring.init(8), "epoll wake");
        acl_shutdown();  // as at process exit: the registry still names the previous case's Server
        command_bind_server(&s);
        std::string error;
        require(acl_initialize(s, cfg, error), "default ACL");
        for (int sid : {0, 1}) s.shard(sid).store().aof().init(&f.aof, sid, 0);
        require(s.worker_of_shard(0) != s.worker_of_shard(1), "separate owners");
    }
};
}
namespace {
struct Request {
    std::vector<std::string> args;
    Op op;
    explicit Request(std::vector<std::string> a) : args(std::move(a)) {
        op.reset();
        for (auto& arg : args) require(op.push_arg(Slice(arg.data(), arg.size())), "argument");
        op.spec = command_lookup(op.arg(0));
        require(op.spec, "command registered");
    }
    std::string reply() { return {op.reply.data(), op.reply.size()}; }
};
std::string key(Server& s, int shard, size_t len) {
    std::string k(len, 'k');
    for (unsigned suffix = 0; suffix <= UINT16_MAX; ++suffix) {
        std::memcpy(k.data(), &suffix, sizeof(uint16_t));
        if (s.router().shard_of(FlatStore::hash_key(Slice(k.data(), k.size()))) == shard)
            return k;
    }
    require(false, "key placement");
    return {};
}
std::string local(Server& s, std::vector<std::string> args, AofOwnerContext* context = nullptr) {
    Request r(std::move(args));
    auto& op = r.op;
    op.hash = FlatStore::hash_key(op.arg(1));
    op.shard = s.router().shard_of(op.hash);
    Shard& shard = s.shard(op.shard);
    shard.set_cached_now_ms(now_realtime_ms());
    if (context) op.mark_local_xshard();
    PlainForeignReadScope scope;
    require(xshard_plain_prepare(s, shard, op, 0, scope), "plain preparation");
#ifndef V13_GROUPLOG_BASE
    bool changed = true;
    if (context) changed = aof_execute_handler(shard, op, *context);
    else
#endif
        op.spec->handler(shard, op);
    xshard_plain_finish(shard, scope);
    if (context && changed) xshard_aof_emit_local(shard, op, *context);
    return r.reply();
}
// Small: the unit shares a frame. Straddle: older records leave room for the first record only.
// Aligned: the first record fills a frame. Large: it needs several.
enum Size { Small, Straddle, Aligned, Large };
const char* size_name[] = {"small", "straddle", "aligned", "large"};
void cut(const std::string& verb, Size size) {
    PersistFixTest f;
    CoreConcurrencyTest::init(f);
    Server& s = f.server;
    f.bind_cut_ring();
    const auto tid = f.aof.writer_tid();
    const auto sid = s.thread(tid).shards().at(0)->id();
    const auto start = f.open_ordered_log();
    const bool mset = verb == "MSET";
    const auto a = key(s, sid, size < Aligned ? 2 : kAofChunkBytes - 40 - int(mset) +
                                                 int(size == Large) * kAofChunkBytes);
    const auto b = key(s, sid, 3);
    auto seed = [&] {
        require(local(s, {"SET", a, "a"}) == "+OK\r\n" && local(s, {"SET", b, "b"}) == "+OK\r\n",
                "seed source and destination");
    };
    auto read = [&] { return std::pair{local(s, {"GET", a}), local(s, {"GET", b})}; };
    seed();
    auto old = read();
    AofOwnerContext ctx{tid, &f.ring, &s.thread(tid).sig()};
    if (size == Straddle) {
        // One older record of 65536 - 60 bytes; each record of the unit takes 42 to 44.
        const auto c = key(s, sid, 4);
        require(local(s, {"SET", c, std::string(kAofChunkBytes - 60 - 44, 'v')}) == "+OK\r\n" &&
                    s.shard(sid).store().aof().record_post_image(
                        s.shard(sid).store(), FlatStore::hash_key(Slice(c.data(), c.size())),
                        Slice(c.data(), c.size()), ctx), "older record");
    }
    const auto reply = mset ? local(s, {verb, a, "x", b, "y"}, &ctx)
                            : local(s, {verb, a, b}, &ctx);
    const auto changed = read();
    require(reply == (verb == "DEL" ? ":2\r\n" : "+OK\r\n") &&
            old.first != changed.first && old.second != changed.second, "both effects");
    require(f.settle(), "whole log written");
    int fd = ::open(f.file, O_RDWR);
    require(fd >= 0, "open truncation copy");
    std::vector<uint64_t> end{start};
    const auto full = f.size();
    while (end.back() < full) {
        uint8_t h[40];
        require(::pread(fd, h, sizeof h, end.back()) == sizeof h, "frame header");
        end.push_back(end.back() + sizeof h + snapshot_get_u32(h + 16));
    }
    require(end.back() == full && end.size() >= (size == Small ? 2 : 3), "physical frame boundary");
    unsigned torn = 0;
    for (auto it = end.rbegin(); it != end.rend(); ++it) {
        require(!::ftruncate(fd, *it), "cut frame");
        std::string warning, error;
        bool exists = false;
        auto plan = aof_read_plan(f.file, 2, true, exists, warning, error);
        seed();
        require(plan && exists && aof_load_owned(*plan, s, s.thread(tid), error), "load prefix");
        auto pair = read();
        if (*it == full) require(pair == changed, "uncut command reloads both values");
        if (*it == start) require(pair == old, "empty log leaves original state");
        torn += pair != old && pair != changed;
    }
    ::close(fd);
    std::printf("C.C17 %s %s cuts=%zu torn=%u groups=%llu ", verb.c_str(), size_name[size],
                end.size(), torn, (unsigned long long)f.aof.groups_committed());
    check(!torn, "whole local command");
#if !defined(V13_GROUPLOG_BASE) && !TOMO_STRICT_BUILD
    check(f.aof.groups_committed() == (size >= Aligned),
          "a group, and its ticket, only for a unit larger than a frame");
#endif
}
#ifndef V13_GROUPLOG_BASE
// A local candidate must still be private when the log votes. Fail the second
// image to leave a staged prefix. RENAME reserves the destination TTL as well.
void refuse_local(bool mover, Stage stage) {
    PersistFixTest f;
    CoreConcurrencyTest::init(f);
    auto& s = f.server;
    const auto start = f.open_ordered_log();
    const auto a = key(s, 0, 2), b = key(s, 0, 3);
    auto& shard = s.shard(0);
    auto& store = shard.store();
    require(store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "quota");
    if (mover)
        require(local(s, {"SET", a, "old", "PX", "60000"}) == "+OK\r\n", "volatile source");
    const auto deadline = local(s, {"PEXPIRETIME", a});
    const auto bytes = store.accounted_bytes();
    Client watcher{-1};
    watcher.set_id(81);
    auto generation = watcher.next_watch_generation();
    require(shard.watch_add(Slice(a), &watcher, generation) &&
                shard.watch_add(Slice(b), &watcher, generation), "both watched");
    shard.set_notify_mask(NOTIFY_SAVE);
    watcher.clear_watch_dirty();
    const auto changes = shard.save_changes();
    const auto tid = s.worker_of_shard(0);
    AofOwnerContext ctx{tid, &f.ring, &s.thread(tid).sig()};
    const std::vector<std::string> args =
        mover ? std::vector<std::string>{"RENAME", a, b}
              : std::vector<std::string>{"MSET", a, "first", a, "last", b, "y"};
    log = &f.aof;
    voting = &store;
    expected_slots = mover ? 1 : 2;
    expected_deadlines = mover ? 2 : 0;
    candidates = hits = target = 0;
    armed = stage;
    const auto reply = local(s, args, &ctx);
    armed = Idle;
    voting = nullptr;
    require(hits == 1 && candidates == (stage == Begin ? 0u : 2u), "one armed local refusal");
    const bool intact = !store.slot_promises() && store.expire_count() == unsigned(mover) &&
        store.accounted_bytes() == bytes && !watcher.watch_dirty() && shard.save_changes() == changes &&
        local(s, {"GET", a}) == (mover ? "$3\r\nold\r\n" : "$-1\r\n") &&
        local(s, {"GET", b}) == "$-1\r\n" && local(s, {"PEXPIRETIME", a}) == deadline;
    const bool silent = f.settle() && f.size() == start;
    const bool retry = stage == Decide ? f.aof.failed() :
        local(s, args, &ctx) == "+OK\r\n" && watcher.watch_dirty() &&
        shard.save_changes() > changes && !store.slot_promises() &&
        local(s, {"GET", b}) == (mover ? "$3\r\nold\r\n" : "$1\r\ny\r\n") && f.settle();
    shard.watch_remove(Slice(a), &watcher, generation);
    shard.watch_remove(Slice(b), &watcher, generation);
    std::printf("Local %s %s intact=%d silent=%d retry/closed=%d ", args[0].c_str(),
                stage_name[stage], intact, silent, retry);
    check(reply.starts_with("-MISCONF") && intact && silent && retry,
          "log refusal returns slot, deadline and bytes, no observer changes");
}
#endif
void release(Server& s) {
    for (int i : {0, 1}) s.shard(i).store().atomic_shutdown_release_records();
}
enum Unit { Exec, Mset, Flushall };
const char* unit_name[] = {"E.E03 EXEC", "E.X05 MSET", "E.X05 FLUSHALL"};
void refuse(Unit unit, Stage stage, int sid) {
    PersistFixTest f;
    CoreConcurrencyTest::init(f);
    Server& s = f.server;
    f.open_ordered_log();
    auto a = key(s, 0, 2), b = key(s, 1, 2);
    const auto wanted = unit == Flushall ? "$3\r\nold\r\n" : "$-1\r\n";
    if (unit == Flushall)
        for (const auto& k : {a, b}) require(local(s, {"SET", k, "old"}) == "+OK\r\n", "seed");
    Client client{-1};
    client.set_id(777);
    log = &f.aof;
    target = sid;
    hits = 0;
    armed = stage;
    bool stopped = false;
    std::string reply;
    if (unit == Exec) {
        MultiExecState* state = nullptr;
        auto queue = [&](std::vector<std::string> args) {
            Request r(std::move(args));
            require(multi_handle_io(s, client, r.op, 0, state) == MultiIoAction::LocalDone &&
                    r.reply().starts_with("+"), "queue EXEC");
        };
        queue({"MULTI"});
        queue({"SET", a, "x"});
        queue({"SET", b, "y"});
        Request r({"EXEC"});
        require(multi_handle_io(s, client, r.op, 0, state) == MultiIoAction::Dispatch &&
                state && state->aof_group && state->shards.size() == 2, "two journaled participants");
        state->now_cut_ms = now_realtime_ms();
        initialize_multi_owner_record_refs(*state);
        multi_dispatch_started(client, state);
        auto* carrier = client.rob().acquire();
        require(carrier, "EXEC carrier");
        carrier->spec = r.op.spec;
        bool done[2]{};
        for (unsigned pass = 0; pass < 1000 && !(done[0] && done[1]); pass++) {
            for (int id : {0, 1}) {
                if (done[id]) continue;
                auto tid = s.worker_of_shard(id);
                AofOwnerContext ctx{tid, &f.ring, &s.thread(tid).sig()};
                done[id] = !multi_task_retry(multi_execute_task(s, multi_make_task(&client, 0, id, state),
                                                s.shard(id), tid, 0, &ctx));
            }
        }
        require(done[0] && done[1], "EXEC owner join");
        set_state_reply(*state, r.op);
        reply = r.reply();
        stopped = state->decision.aborted.load() && !state->aof_group->ticket.load() &&
                  state->aof_group->aborted.load() &&
                  local(s, {"GET", a}) == wanted && local(s, {"GET", b}) == wanted;
        stopped &= f.settle();
        release(s);
        destroy_multi_state(state);
    } else {
        ScatterArenaPool pool;
        Request r(unit == Mset ? std::vector<std::string>{"MSET", a, "x", b, "y"}
                               : std::vector<std::string>{"FLUSHALL"});
        auto* slot = client.rob().acquire();
        require(slot, "scatter carrier");
        for (auto& arg : r.args) require(slot->push_arg(Slice(arg.data(), arg.size())), "argument");
        slot->spec = r.op.spec;
        Op& op = *slot;
        ScatterDispatch dispatch;
        require(xshard_prepare(s, op, pool, 0, client.id(), dispatch, false) == ScatterPrepare::Ready,
                "two-owner scatter");
        ScatterState* state = dispatch.state;
        require(state->atomic_group && state->aof_group && state->nsub == 2, "journaled scatter");
        state->now_cut_ms = now_realtime_ms();
        ScatterFinish result{};
        bool done[2]{};
        for (unsigned pass = 0; pass < 1000 && !(done[0] && done[1]); pass++) {
            for (int id : {0, 1}) {
                if (done[id]) continue;
                auto tid = s.worker_of_shard(id);
                Task task{&client, 0, id, state};
                AofOwnerContext ctx{tid, &f.ring, &s.thread(tid).sig()};
                const auto ran = xshard_execute(task, s.shard(id), op, tid);
                if (ran == ScatterTaskResult::Defer) continue;
                require(ran == ScatterTaskResult::Complete, "execute fragment");
                xshard_aof_emit(task, s.shard(id), op, ctx);
                result = xshard_complete(s, s.thread(tid), f.ring, task, op);
                done[id] = true;
            }
        }
        require(done[0] && done[1] && result != ScatterFinish::Waiting, "scatter owner join");
        if (stage == Decide) {
            require(result == ScatterFinish::CommitQueued, "commit batch");
            auto& owner = s.thread(s.worker_of_shard(1));
            xshard_queue_commit(s, owner, Task{&client, 0, 1, state});
            xshard_flush_commits(s, owner, f.ring, nullptr, [](void*, Client*) {});
        }
        assemble_final(client, op, *state, nullptr, nullptr, nullptr);
        reply = {op.reply.data(), op.reply.size()};
        // The join is behind us: an abort is in place before any ticket could be drawn. The commit
        // batch draws one for the aborted group too, and the ticket never reaches its log group.
        stopped = state->aborted.load() && state->aof_group->aborted.load() &&
                  !state->aof_group->ticket.load() && (stage == Decide || !state->epoch.load()) &&
                  state->final_reply == FinalReply::Work &&
                  local(s, {"GET", a}) == wanted && local(s, {"GET", b}) == wanted;
        stopped &= f.settle();
        state->aborted.store(true);
        for (int id : {0, 1})
            if (unit == Flushall && state->groups[id].aux && state->groups[id].aux->flush_range) {
                s.shard(id).store().atomic_flush_release(state->groups[id].aux->flush_range);
                state->groups[id].aux->flush_range = nullptr;
            }
        release(s);
        xshard_destroy(state, pool, 0);
        pool.reap_deferred();
    }
    require(hits == 1, "exactly one selected staging failure");
    armed = Idle;
    auto plan = f.replay();
    std::printf("%s sid=%d %s reply=%.10s ", unit_name[unit], sid, stage_name[stage],
                reply.substr(0, reply.find('\r')).c_str());
    check(stopped && plan && plan->committed_groups.empty() &&
              reply.find("MISCONF Errors writing to the AOF file") != std::string::npos,
          "joined abort: MISCONF, nothing visible, staged over or replayed");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    require(command_registry_init(false), "command registry");
    for (auto verb : {"DEL", "RENAME", "MSET"})
        for (auto size : {Small, Straddle, Aligned, Large}) cut(verb, size);
    for (auto unit : {Exec, Mset, Flushall})
        for (int sid : {0, 1})
            for (auto stage : {Begin, Image, Finish}) refuse(unit, stage, sid);
#if TOMO_STRICT_BUILD
    // The strict log has one more say: the group's slot in the commit order.
    for (auto unit : {Exec, Mset}) refuse(unit, Decide, 1);
#endif
#ifndef V13_GROUPLOG_BASE
    for (bool mover : {false, true})
        for (auto stage : {Begin, Image, Finish, Decide}) refuse_local(mover, stage);
#endif
    PersistFixTest{}.commit_reserved();
    return !!failures;
}
