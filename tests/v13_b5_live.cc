// No listeners or worker loops. Drive the actual CONFIG scatter, adoption,
// GET handlers and MGET gather. Inspect storage on its owning thread.
#include "netcmd_unit.h"
#include "src/cmd/xshard.cc"
#include "tests/post_from.h"
#include <cassert>
#include <sys/mman.h>

static bool refuse_mapping;
extern "C" void* __real_mmap(void*, size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* p, size_t n, int prot, int flags, int fd, off_t off) {
    if (refuse_mapping) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(p, n, prot, flags, fd, off);
}

using namespace tomo;

static int failures;
static void expect(bool result, const char* what) {
    std::printf("%s %s\n", result ? "PASS" : "FAIL", what);
    failures += !result;
}

#include "v13_b3s_mget.inc"

struct Wave {
    Server& s;
    Client c{-1};
    Op op;
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    explicit Wave(Server& server, std::initializer_list<const char*> argv) : s(server) {
        c.set_id(77);
        args(op, argv);
        check(xshard_prepare(s, op, pool, 0, c.id(), dispatch) == ScatterPrepare::Ready, "prepare");
        op.attach_scatter_state(dispatch.state);
    }
    ScatterTaskResult run(int sid) {
        return xshard_execute(Task{&c, 0, sid, dispatch.state}, s.shard(sid), op,
                              s.worker_of_shard(sid));
    }
    bool apply() {
        check(dispatch.state->nsub == s.nshards(), "all CONFIG owners");
        for (int sid = int(s.nshards())-1; sid >= 0; --sid)
            check(run(sid) == ScatterTaskResult::Complete, "CONFIG completed");
        return !command_config_apply_reply(op);
    }
    ~Wave() {
        auto& state = *dispatch.state;
        for (unsigned i = 0; state.owner_record_refs && i < state.owner_slots; ++i)
            while (state.owner_record_refs[i].remaining) complete_owner_record_wave(state, i);
        op.detach_scatter_state();
        xshard_destroy(&state, pool, 0);
        pool.reap_deferred();
    }
};

int main() {
    check(command_registry_init(false), "registry");
    mixed_mget();
    Server s;
    Config cfg;
    expect(int64_t(cfg.zc_min) == 2048, "shipping threshold before calibration");
    cfg.zc_min = 0;
    cfg.shards = 16;
    cfg.key_lb = cfg.client_lb = 0;
    check(s.prepare_boot(cfg) && s.init(cfg), "serverless placement");
    command_bind_server(&s);
    auto& shard = s.shard(0);
    auto storage = [&] {
        unsigned mapped = 0;
        for (unsigned t = 0; t < s.nthreads(); ++t) mapped += bool(s.thread(t).release_in_);
        return mapped;
    };
    auto request = [&](const std::string& value) {
        std::vector<std::pair<std::string,std::string>> items;
        command_config_snapshot(items);
        const auto wire = execute(shard, {"CONFIG", "GET", "zc-min"});
        return std::count(items.begin(), items.end(), std::make_pair(std::string("zc-min"), value)) == 1 &&
               wire == "*2\r\n$6\r\nzc-min\r\n$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    };
    expect(shard.zc_min() == 0 && !storage() && request("0"), "off with no return mesh");
    for (auto key : {"-2", "4294967296", "9223372036854775808", "1x"}) {
        Op invalid;
        args(invalid, {"CONFIG", "SET", "zc-min", key});
        expect(!command_validate_config_set(invalid) && request("0"), "range rollback");
    }
    // The crossover is measured before anyone is served. A running server says so and changes nothing,
    // neither this setting nor the others of the same command.
    for (bool among_others : {false, true}) {
        Op automatic;
        if (among_others) args(automatic, {"CONFIG", "SET", "timeout", "17", "zc-min", "-1"});
        else args(automatic, {"CONFIG", "SET", "zc-min", "-1"});
        const bool refused = !command_validate_config_set(automatic);
        const std::string reply(automatic.reply.data(), automatic.reply.size());
        expect(refused && reply.find("argument 'zc-min'") != reply.npos &&
               reply.find("measured at boot only (--zc-min -1)") != reply.npos && request("0") && !storage() &&
               execute(shard, {"CONFIG", "GET", "timeout"}).ends_with("\r\n0\r\n"),
               "measuring on a running server is refused");
    }
    {
        Wave change(s, {"CONFIG", "SET", "zc-min", "1280"});
        refuse_mapping = true;
        bool failed = !change.apply();
        refuse_mapping = false;
        expect(failed && !storage() && request("0"), "failed activation rolls back");
    }
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "4294967295"}).apply() &&
           shard.zc_min() == UINT32_MAX && request("4294967295") && storage() == s.nthreads(),
           "maximum fixed value is enabled");
    check(Wave(s, {"CONFIG", "SET", "zc-min", "1536"}).apply(), "positive activation");
    bool pending = false;
    const auto dst = (s.worker_of_shard(0) + 1) % s.nthreads();
    s.bind_owner_notify_pending(dst, &pending);
    shard.set_zc_min(23);
    s.adopt_shard_owner_state(shard, dst);
    expect(pending && shard.zc_min() == 1536, "adoption refreshes current generation");
    shard.set_zc_min(1536);
    std::string keys[2];
    for (unsigned n = 0; n < kNumBuckets && (keys[0].empty() || keys[1].empty()); ++n) {
        std::string k = "v" + std::to_string(n);
        unsigned id = s.router().shard_of(FlatStore::hash_key({k.data(), uint32_t(k.size())}));
        if (id < 2) keys[id] = k;
    }
    check(!keys[0].empty() && !keys[1].empty(), "two shards");
    for (unsigned n : {0u, 1u, 1024u, 1280u, 1535u, 1536u, 1537u, 1792u, 2048u}) {
        const std::string value(n, 'x');
        for (int i : {0, 1})
            check(execute(s.shard(i), {"SET", keys[i].c_str(), value.c_str()}) == "+OK\r\n", "seed");
        Op get;
        args(get, {"GET", keys[0].c_str()});
        get.spec->handler(shard, get);
        bool correct = bool(get.zc_ptr) == (n >= 1536);
        if (get.zc_ptr) shard.store().unborrow(get.zc_ptr);
        for (bool tls : {false, true}) {
            Wave gather(s, {"MGET", keys[1].c_str(), keys[0].c_str()});
            if (tls) gather.c.tls_slot_ = 0;
            for (int sid : {0, 1}) check(gather.run(sid) == ScatterTaskResult::Complete, "gather");
            collect_mget(*gather.dispatch.state);
            gather.c.tls_slot_ = Client::kNoTlsSlot;
            for (unsigned i : {0, 1}) {
                auto& slot = gather.dispatch.state->values[i];
                const bool loan = slot.kind == ValueKind::Borrow;
                correct &= loan == (!tls && n >= 1536) && slot.len == n;
                if (loan) {
                    s.shard(slot.shard).store().unborrow(slot.ptr);
                    slot.kind = ValueKind::Nil;
                }
            }
            if (tls || n < 1536) {
                if (!gather.dispatch.state->values[0].len && n) continue;
                if (!correct) continue;
                assemble_mget(gather.c, gather.op, *gather.dispatch.state, nullptr, nullptr, nullptr);
                const auto bulk = "$" + std::to_string(n) + "\r\n" + value + "\r\n";
                correct &= std::string(gather.op.reply.data(), gather.op.reply.size()) ==
                           "*2\r\n" + bulk + bulk;
            }
        }
        expect(correct, ("GET, MGET and TLS at " + std::to_string(n)).c_str());
    }
    // A loan that is out when loans are turned off: a reply that its client has not read yet. The
    // command answers at once, and what the loan needs to come back stays.
    const char pin[] = "pending";
    shard.store().borrow(pin);
    const auto* mesh = s.thread(0).release_in_.get();
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "0"}).apply() && !shard.zc_min() && request("0") &&
           storage() == s.nthreads() && shard.store().outstanding_borrows() == 1,
           "off stops new loans and answers while one is out");
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "1792"}).apply() && shard.zc_min() == 1792 &&
           storage() == s.nthreads() && s.thread(0).release_in_.get() == mesh,
           "on again takes the return mesh that was kept");
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "0"}).apply() && storage() == s.nthreads(),
           "off once more, the loan still out");
    shard.store().unborrow(pin);
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "0"}).apply() && !storage() &&
           !shard.store().borrows_.capacity() && request("0"),
           "off with nothing out frees registry and return mesh");
    check(Wave(s, {"CONFIG", "SET", "zc-min", "1792"}).apply(), "on for the return below");
    // An unmasked return leaves the original notify bit behind. The next
    // masked pass must consume that bit without dereferencing a retired lane.
    auto& owner = s.thread(s.worker_of_shard(0));
    Ring ring;
    shard.store().borrow(pin);
    check(post_from<Door::Release>(owner, 0, {0, pin}, ring, owner.sig()), "post real return");
    check(owner.drain_releases_unmasked([&](auto r) { shard.store().unborrow(r.ptr); }) == 1,
          "unmasked return");
    expect(Wave(s, {"CONFIG", "SET", "zc-min", "0"}).apply() && !storage() &&
           !owner.drain_releases([](auto) { std::abort(); }), "stale return bit after disable");
    ReleaseBacklog pending_returns;
    for (int i = 0; i < 2 * int(kRobWindow); ++i) pending_returns.push_back({i, pin});
    for (int i = 0; i < 2 * int(kRobWindow); ++i) {
        check(pending_returns.front().shard == i, "release FIFO order");
        pending_returns.pop_front();
    }
    expect(pending_returns.empty(), "inline, spill and retirement FIFO");
    command_bind_server(nullptr);
    return failures != 0;
}
