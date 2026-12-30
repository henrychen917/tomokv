// These fixtures withhold the older writer, never a worker needed by FLUSH.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include "flushfix2_fixture.h"
#include "v13_save_fixture.h"
#include <fstream>
#include <sys/wait.h>

using namespace tomo;
using Fixture = CoreConcurrencyTest;
using Args = std::vector<std::string>;
static bool refuse_sync;

extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fdatasync(int fd) {
    if (!refuse_sync) return __real_fdatasync(fd);
    refuse_sync = false;
    errno = EIO;
    return -1;
}

struct Request {
    Args args;
    Op op;
    Request(Server& server, uint8_t db, Args a) : args(std::move(a)) {
        for (const auto& arg : args) check_save(op.push_arg(Slice(arg)), "argument");
        op.spec = command_lookup(op.cmd_name());
        check_save(op.spec, "verb");
        multidb_stamp(server, op, db);
    }
    std::string reply() { return {op.reply.data(), op.reply.size()}; }
};

static std::string local(Server& s, uint8_t db, Args args) {
    Request r(s, db, std::move(args));
    r.op.hash = FlatStore::hash_key(r.op.key());
    r.op.shard = s.router().shard_of(r.op.hash);
    r.op.mark_no_borrow();
    r.op.spec->handler(s.shard(r.op.shard), r.op);
    return r.reply();
}

static void seed(Server& s) {
    for (unsigned sid = 0; sid < s.nshards(); ++sid)
        s.shard(sid).set_notify_mask(NOTIFY_SAVE);
    for (int db : {0, 1})
        check_save(local(s, db, {"SET", "resident", std::to_string(db)}) == "+OK\r\n", "seed");
    check_save(s.databases().swap(0, 1), "nonidentity map");
    check_save(local(s, 0, {"FUNCTION", "LOAD", "#!lua name=saved\n"
                          "redis.register_function('saved',function() return 1 end)"})
                   .starts_with("$"), "saved library");
}

static std::vector<uint8_t> libraries() {
    std::vector<uint8_t> bytes;
    std::string error;
    check_save(function_snapshot_save(bytes, error) && !bytes.empty(), "function metadata");
    return bytes;
}

static void replace_library(Server& s) {
    check_save(local(s, 0, {"FUNCTION", "FLUSH"}) == "+OK\r\n", "flush functions");
    check_save(local(s, 0, {"FUNCTION", "LOAD", "#!lua name=live\n"
                          "redis.register_function('live',function() return 2 end)"})
                   .starts_with("$"), "live library");
}

static std::string flush(Fixture& f, uint8_t db, Args args) {
    auto& s = f.server;
    Request req(s, db, std::move(args));
    Client c(-1);
    c.set_id(71);
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    check_save(xshard_prepare(s, req.op, pool, f.writer().id(), c.id(), dispatch, false) ==
                   ScatterPrepare::Ready, "FLUSH preparation");
    auto& state = *dispatch.state;
    check_save(state.kind == Kind::Flush, "real FLUSH range");
    state.now_cut_ms = now_realtime_ms();
    for (int phase : {1, 2}) {
        check_save(state.phase == phase, "FLUSH phase");
        std::vector<bool> completed(state.nsub);
        unsigned left = state.nsub;
        while (left) {
            f.progress();
            for (unsigned id = 0; id < s.nshards(); ++id) {
                auto& store = s.shard(id).store();
                if (store.reclaim_due()) store.reclaim_step();
            }
            for (unsigned i = 0; i < state.nsub; ++i) {
                if (completed[i]) continue;
                int sid = state.groups[i].shard;
                auto owner = s.worker_of_shard(sid);
                if (xshard_execute(Task{&c, 0, sid, &state}, s.shard(sid), req.op, owner) !=
                    ScatterTaskResult::Complete) continue;
                completed[i] = true;
                auto finish = flushfix2_fixture_complete(s, c, state, req.op, owner, sid);
                if (!--left)
                    check_save(finish == (phase == 1 ? MultiChildFinish::PhaseAdvanced
                                                     : MultiChildFinish::Final), "FLUSH completion");
            }
        }
    }
    assemble_final(c, req.op, state, nullptr, nullptr, nullptr);
    for (unsigned i = 0; i < s.nshards(); ++i)
        s.shard(i).store().atomic_shutdown_release_records();
    xshard_destroy(&state, pool, f.writer().id());
    pool.reap_deferred();
    return req.reply();
}

static bool durable(Fixture& f, std::string_view which) {
    auto& s = f.server;
    seed(s);
    auto map = s.databases().capture();
    const bool disabled = which == "off", db = which == "db", fault = which == "sync-error";
    if (disabled) s.set_save_schedule({});
    check_save(s.save_schedule_armed() == !disabled, "schedule");
    check_save(f.start() == Fixture::Result::Started, "first SAVE");
    auto read = [&] {
        std::string error;
        auto plan = snapshot_read_plan(f.path().c_str(), s.nshards(), error);
        check_save(bool(plan), "complete dump");
        return plan;
    };
    auto saved = read();
    check_save(saved->functions == libraries() && saved->database_map == map, "saved metadata");
    check_save(f.start(false) == Fixture::Result::Started, "older capture");
    auto& m = s.snapshot();
    const auto older = m.epoch();
    check_save(older > saved->epoch && m.phase() == Fixture::Phase::Capture, "writer held");
    // S3 can start with only one chunk credit per owner. Drain enough
    // chunks to let its second shard through, withholding final publication.
    for (unsigned sid = 0; sid < s.nshards(); ++sid) {
        while (s.shard(sid).store().snapshot_active()) {
            check_save(!m.blocking() && m.phase() == Fixture::Phase::Capture, "capture held");
            m.writer_pass(f.writer(), f.ring, false);
            f.ring.submit_and_reap();
            f.progress();
        }
    }
    check_save(m.phase() == Fixture::Phase::Capture && read()->epoch == saved->epoch,
               "older frames await publication");
    replace_library(s);
    const auto functions = libraries();
    check_save(saved->functions != functions, "distinct live library");
    refuse_sync = fault;
    auto reply = flush(f, 0, {db ? "FLUSHDB" : "FLUSHALL", which == "async" ? "ASYNC" : "SYNC"});
    auto at_reply = read();
    const bool injected = !refuse_sync;
    refuse_sync = false;
    f.finish();
    auto restart = read();
    std::printf(" older=%llu reply=%llu final=%llu", (unsigned long long)older,
                (unsigned long long)at_reply->epoch, (unsigned long long)restart->epoch);
    if (fault) return injected && reply.starts_with("-") && at_reply->epoch == saved->epoch;
    if (reply != "+OK\r\n") return false;
    if (db || disabled)
        return at_reply->epoch == saved->epoch && restart->epoch == older &&
               contents(*restart) == contents(*saved);
    check_save(local(s, 0, {"SET", "later", "after"}) == "+OK\r\n", "post-cut write");
    check_save(f.start() == Fixture::Result::Started, "subsequent SAVE");
    auto next = read();
    const bool advanced = next->epoch > restart->epoch && contents(*next) != contents(*restart);
    auto fresh = std::make_unique<Fixture>();
    std::string error;
    bool empty = true;
    for (unsigned sid = 0; sid < s.nshards(); ++sid) {
        auto& sh = fresh->server.shard(sid);
        check_save(snapshot_load_shard(*restart, fresh->server, sh, error), "NOSAVE restart");
        empty &= sh.store().size() == 0 && !at_reply->frames[sid].bytes();
    }
    std::printf(" empty=%d", empty);
    return empty && advanced && at_reply->epoch > older && restart->epoch == at_reply->epoch &&
           fresh->server.databases().capture() == map && libraries() == functions &&
           at_reply->functions == functions;
}

static bool admission(Server& s) {
    check_save(s.loading_begin(), "first loader");
    bool second = s.loading_begin();
    if (second) s.loading_end();
    s.loading_end();
    std::printf(" second=%d", second);
    return !second && !s.loading();
}

// Damage the last nonempty section but keep framing, footer and checksums valid.
static void damage(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> data(std::istreambuf_iterator<char>(in), {});
    size_t offset = 0;
    for (size_t p = snapshot_get_u32(&data[12]); p + 32 < data.size();) {
        const size_t n = snapshot_get_u32(&data[p + 16]);
        if (n) offset = p;
        p += 32 + n;
    }
    check_save(offset != 0, "nonempty record frame");
    data[offset + 32] ^= 1;
    snapshot_put_u64(&data[offset + 20], snapshot_checksum(&data[offset + 32],
                                                           snapshot_get_u32(&data[offset + 16])));
    std::ofstream(path, std::ios::binary).write((char*)data.data(), data.size());
}

namespace tomo {
struct ScriptBusyTest {
    // The IO's retirement hook, with one tracked key. True if it dropped every tracked read.
    static bool flushes(Fixture& f, Op& op) {
        auto& s = f.server;
        auto loop = std::make_unique<IoLoop>();
        loop->srv_ = &s;
        loop->self_ = &f.writer();
        s.climon_set_tracking_io(f.writer().id(), true);
        loop->climon_armed_cached_ = Server::kClimonTracking;
        // Registration owns the connection entry, the IO index and the
        // shared route. A flush must withdraw all three together.
        auto& tracker = loop->climon_conn_[1];
        tracker.tracking_on = true;
        loop->tracking_register_key(1, "resident", {tracking_clock_commit(), 0});
        const auto routed = [&] { return tracking_route(Slice("resident")).contains(f.writer().id()); };
        check_save(loop->tracking_holds("resident") && tracker.tracking_enrolled.contains("resident") &&
                       routed(), "tracked resident before retirement");
        loop->climon_flush_completed(Client(-1), op);
        const bool flushed = loop->climon_track_keys_.empty();
        check_save(flushed == tracker.tracking_enrolled.empty() && flushed == !routed(),
                   "tracking indexes agree after retirement");
        loop->tracking_withdraw_all();  // a refused reload retains the enrollment
        s.climon_set_tracking_io(f.writer().id(), false);
        return flushed;
    }
    static bool flush(Fixture& f) {
        Request r(f.server, 0, {"FLUSHDB"});
        ScatterState state{};
        state.kind = Kind::Flush;
        state.server = &f.server;
        r.op.attach_scatter_state(&state);
        const bool flushed = flushes(f, r.op);
        r.op.detach_scatter_state();
        return flushed;
    }
};
}

// A DEBUG loader through preparation, every owner task, the retirement hook and the reply.
static std::string reload(Fixture& f, Args args, bool& flushed) {
    auto& s = f.server;
    Request req(s, 0, std::move(args));
    Client c(-1);
    c.set_id(71);
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    flushed = false;
    if (xshard_prepare(s, req.op, pool, f.writer().id(), c.id(), dispatch, false) ==
        ScatterPrepare::Error)
        return req.reply();
    auto& state = *dispatch.state;
    std::vector<bool> completed(state.nsub);
    for (unsigned left = state.nsub; left;) {
        f.progress();
        for (unsigned i = 0; i < state.nsub; ++i) {
            if (completed[i]) continue;
            const int sid = state.groups[i].shard;
            const auto owner = s.worker_of_shard(sid);
            if (xshard_execute(Task{&c, 0, sid, &state}, s.shard(sid), req.op, owner) !=
                ScatterTaskResult::Complete)
                continue;
            completed[i] = true;
            const auto finish = xshard_multi_child_complete(state, req.op, owner);
            if (!--left) check_save(finish == MultiChildFinish::Final, "loader completion");
        }
    }
    req.op.attach_scatter_state(&state);
    flushed = ScriptBusyTest::flushes(f, req.op);
    req.op.detach_scatter_state();
    assemble_final(c, req.op, state, nullptr, nullptr, nullptr);
    xshard_destroy(&state, pool, f.writer().id());
    pool.reap_deferred();
    return req.reply();
}

static constexpr unsigned key_count = 64;  // several in every one of the 16 shards
static void fill(Server& s, uint8_t db, const char* value) {
    for (unsigned i = 0; i < key_count; ++i)
        check_save(local(s, db, {"SET", "k:" + std::to_string(i), value}) == "+OK\r\n", "fill");
}
static unsigned holding(Server& s, uint8_t db, const std::string& value) {
    const std::string reply = "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    unsigned n = 0;
    for (unsigned i = 0; i < key_count; ++i)
        n += local(s, db, {"GET", "k:" + std::to_string(i)}) == reply;
    return n;
}
static unsigned residents(Server& s) {
    unsigned n = 0;
    for (unsigned sid = 0; sid < s.nshards(); ++sid) n += s.shard(sid).store().size();
    return n;
}

// The image on disk and the live server differ in keys, libraries and database map. A load leaves
// one of the two complete. Tracked reads are dropped exactly when the live image has gone.
static bool image(Fixture& f, std::string_view which) {
    auto& s = f.server;
    const bool aof = which == "loadaof" || which == "aof-late", absent = which == "absent";
    const bool late = which.ends_with("late"), refused = late || which == "duplicate";
    s.set_save_schedule({});
    seed(s);  // the residents and a library, under a swapped map
    fill(s, 0, "saved");
    const auto saved_map = s.databases().capture();
    const auto saved = libraries();
    std::string error, path = f.path();
    if (aof) {
        check_save(s.aof().request_rewrite() &&
                       s.aof().start_offline_rewrite(f.writer(), f.ring, error), "offline log");
        f.finish();
        for (const auto& entry : std::filesystem::directory_iterator(
                 std::string(f.directory) + "/appendonlydir"))
            if (entry.path().string().find(".base.") != std::string::npos)
                path = entry.path().string();
        check_save(path != f.path(), "log base");
    } else if (!absent)
        check_save(f.start() == Fixture::Result::Started, "saved image");
    if (late) damage(path);
    // Move on: another library, the map swapped back (the keys are now in database 1), new values.
    replace_library(s);
    check_save(s.databases().swap(0, 1), "live map");
    fill(s, 1, "live");
    const auto live_map = s.databases().capture();
    const auto live = libraries();
    const auto before = residents(s);
    bool flushed;
    const auto reply = reload(f, aof || absent ? Args{"DEBUG", "LOADAOF"} :
                              which == "duplicate" ? Args{"DEBUG", "RELOAD", "NOSAVE", "NOFLUSH"} :
                                                     Args{"DEBUG", "RELOAD", "NOSAVE"}, flushed);
    const bool old_map = s.databases().capture() == live_map, old_library = libraries() == live;
    const bool new_map = s.databases().capture() == saved_map, new_library = libraries() == saved;
    const unsigned old_keys = holding(s, new_map ? 0 : 1, "live");
    const unsigned new_keys = holding(s, new_map ? 0 : 1, "saved");
    std::printf(" ok=%d old=%u/%d/%d new=%u/%d/%d residents=%u->%u flushed=%d", reply == "+OK\r\n",
                old_keys, old_map, old_library, new_keys, new_map, new_library, before,
                residents(s), flushed);
    if (refused)
        return reply.starts_with("-ERR Error trying to load") && old_keys == key_count && old_map &&
               old_library && residents(s) == before && !flushed;
    if (absent)
        return reply.starts_with("-ERR Error trying to load") && !residents(s) && old_map &&
               old_library && flushed;
    return reply == "+OK\r\n" && new_keys == key_count && new_map && new_library &&
           residents(s) == before && flushed;
}

static bool options(Fixture& f) {
    auto& s = f.server;
    seed(s);
    check_save(f.start() == Fixture::Result::Started, "saved image");
    replace_library(s);
    auto live = libraries();
    unsigned refused = 0;
    auto forms = std::vector<Args>{{"DEBUG", "LOADAOF"}};
    for (unsigned mask = 0; mask < 8; ++mask) {
        auto& args = forms.emplace_back(Args{"DEBUG", "RELOAD"});
        if (mask & 1) args.push_back("NOSAVE");
        if (mask & 2) args.push_back("NOFLUSH");
        if (mask & 4) args.push_back("MERGE");
    }
    for (auto& args : forms) {
        Client c(-1);
        c.set_id(71);
        auto control = [&](Args a) {
            Request r(s, 0, std::move(a));
            MultiExecState* state = nullptr;
            check_save(multi_handle_io(s, c, r.op, f.writer().id(), state) ==
                           MultiIoAction::LocalDone, "transaction control");
            return r.reply();
        };
        check_save(control({"MULTI"}) == "+OK\r\n", "MULTI");
        c.set_watch_dirty();
        auto queued = control(args);
        if (queued.starts_with("-ERR Command not allowed")) {
            ++refused;
            check_save(control({"EXEC"}).starts_with("-EXECABORT"), "queue poisoned");
        } else {
            check_save(queued == "+QUEUED\r\n", "option queued");
            control({"DISCARD"});
        }
    }
    std::printf(" refused=%u/%zu", refused, forms.size());
    return refused == forms.size() && libraries() == live && s.snapshot().epoch() == 1;
}

static bool run(std::string_view test) {
    check_save(command_registry_init(false), "registry");
    auto fixture = std::make_unique<Fixture>();
    auto& f = *fixture;
    if (test == "L.D04") return admission(f.server);
    if (test == "L.D05") return options(f);
    if (test == "L.D06") {
        // Databases 0 and 1 hold one key each, database 2 none.
        seed(f.server);
        auto changes = [&](uint8_t db) {
            const auto before = f.server.save_change_total();
            check_save(flush(f, db, {"FLUSHDB"}) == "+OK\r\n", "FLUSHDB");
            return f.server.save_change_total() - before;
        };
        const auto empty = changes(2), own = changes(0), again = changes(0), other = changes(1);
        std::printf(" empty=%llu own=%llu again=%llu other=%llu", (unsigned long long)empty,
                    (unsigned long long)own, (unsigned long long)again, (unsigned long long)other);
        return empty == 0 && own == 1 && again == 0 && other == 1;
    }
    if (test == "tracking") return ScriptBusyTest::flush(f);
    if (test == "late" || test == "duplicate" || test == "aof-late" || test == "C.C20" ||
        test == "loadaof" || test == "absent")
        return image(f, test);
    return durable(f, test);
}

int main(int argc, char** argv) {
    unsigned total = 0, failures = 0;
    for (auto name : {"sync", "async", "db", "off", "sync-error", "L.D04", "late", "duplicate",
                      "aof-late", "L.D05", "L.D06", "tracking", "C.C20", "loadaof", "absent"}) {
        if (argc > 1 && strcmp(name, argv[1])) continue;
        ++total;
        std::printf("%s", name);
        fflush(stdout);
        auto pid = fork();
        check_save(pid >= 0, "child");
        if (!pid) {
            alarm(15);
            std::exit(run(name) ? 0 : 1);
        }
        int status = 0;
        check_save(waitpid(pid, &status, 0) == pid, "wait");
        if (status) ++failures;
        std::printf(" %s status=%d\n", status ? "FAIL" : "PASS", status);
    }
    return !total || failures ? 1 : 0;
}
