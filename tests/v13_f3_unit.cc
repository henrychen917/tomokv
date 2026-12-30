// Real parser-independent scatter preparation, owner execution and reply assembly.
// No listener or workload driver. The include overlay counts the actual route probes.
#include <malloc.h>
#include <cstdio>
#include <bit>
#include <thread>
static size_t f3_probes;
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"

using namespace tomo;
namespace {
int fail_new_after = -1;
bool fail_next_array = false;
void require(bool ok, const char* why) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s\n", why);
    std::exit(1);
}
struct Request {
    std::vector<std::string> args;
    Op op;
    explicit Request(std::vector<std::string> a) : args(std::move(a)) {
        op.reset();
        for (const auto& v : args) require(op.push_arg(Slice(v.data(), v.size())), "argv");
        op.spec = command_lookup(op.arg(0));
        require(op.spec, "command");
    }
    std::string reply() const { return {op.reply.data(), op.reply.size()}; }
};
std::string key_on(Server& s, int id, const char* prefix) {
    for (unsigned i = 0; i < 100000; ++i) {
        auto key = prefix + std::to_string(i);
        if (s.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size()))) == id)
            return key;
    }
    std::abort();
}
std::string local(Server& s, std::vector<std::string> args) {
    Request r(std::move(args));
    r.op.hash = FlatStore::hash_key(r.op.arg(1));
    r.op.shard = s.router().shard_of(r.op.hash);
    Shard& shard = s.shard(r.op.shard);
    shard.set_cached_now_ms(now_realtime_ms());
    r.op.spec->handler(shard, r.op);
    return r.reply();
}
}

extern "C" void* __real__Znwm(size_t);
extern "C" void* __real__Znam(size_t);
extern "C" void* __wrap__Znwm(size_t n) {
    if (fail_new_after >= 0 && !fail_new_after--) throw std::bad_alloc();
    return __real__Znwm(n);
}
extern "C" void* __wrap__Znam(size_t n) {
    if (std::exchange(fail_next_array, false)) throw std::bad_alloc();
    if (fail_new_after >= 0 && !fail_new_after--) throw std::bad_alloc();
    return __real__Znam(n);
}

namespace tomo {
struct CoreConcurrencyTest {
    static ScatterArenaPool& bind(IoLoop& io, Server& s) {
        io.srv_ = &s;
        io.self_ = &s.thread(0);
        return io.scatter_pool_;
    }
    static void transfer(IoLoop& io, Server& s) {
        Client client(-1);
        client.set_id(1);
        client.set_ifid_thread(0);
        client.set_wb_slot(io.self_->assign_wb_slot(&client));
        io.self_->add_client(&client);
        command_client_connected(&client, "unit", "unit", false, 1);
        io.climon_track_client(&client);
        IoLoop target;
        target.srv_ = &s;
        target.self_ = &s.thread(1);
        require(target.prepare_client_transfer_capacity(1), "destination space");
        std::string error;
        require(io.request_client_transfer(&client, 1, error) && client.ifid_thread() == 1,
                "transfer committed");
        require(target.self_->drain_client_transfers([&](const ClientTransfer& t) {
            require(t.client == &client && t.source == 0 &&
                    command_client_migration_install(t.catalog) &&
                    target.client_routing_install(t.routing, t.client, t.source), "install");
        }) == 1, "transfer delivered");
        command_client_disconnected(&client);
    }
    static void discard(Server& s, bool assembled) {
        IoLoop io;
        io.srv_ = &s;
        io.self_ = &s.thread(0);
        io.epoll_ = io.initialized_ = true;
        auto* client = new Client(-1);
        client->set_id(11);
        client->set_ifid_thread(0);
        client->set_wb_slot(io.self_->assign_wb_slot(client));
        io.self_->add_client(client);
        s.client_accepted();
        const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
        require(local(s, {"SET", a, std::string(s.cfg().zc_min, 'x')}) == "+OK\r\n", "seed loan");
        auto* op = client->rob().acquire();
        require(op && op->push_arg(Slice("MGET")) && op->push_arg(Slice(a.data(), a.size())) &&
                op->push_arg(Slice(b.data(), b.size())), "joined arguments");
        op->spec = command_lookup(op->arg(0));
        ScatterDispatch d;
        ScatterRoom room;
        require(xshard_prepare_head(s, *client, *op, io.scatter_pool_, 0, d, 0, room)
                 == ScatterPrepare::Ready && !room.full, "joined prepare");
        const auto& window = io.self_->atomic_admission_state();
        require(window.reads == !kStrictBuild && !window.active, "parser read receipt");
        op->attach_scatter_state(d.state);
        op->state.store(OpState::Issued);
        client->rob().publish();
        require(xshard_execute(Task{client, 0, 0, d.state}, s.shard(0), *op, s.worker_of_shard(0))
                 == ScatterTaskResult::Complete, "first group finished");
        auto& store = s.shard(0).store();
        require(store.outstanding_borrows() == 1, "published pin before shutdown");
        if (assembled) {
            require(xshard_execute(Task{client, 0, 1, d.state}, s.shard(1), *op, s.worker_of_shard(1))
                     == ScatterTaskResult::Complete, "second group finished");
            assemble_mget(*client, *op, *d.state, nullptr, nullptr, nullptr);
            require(d.state->values[0].kind == ValueKind::Nil && store.outstanding_borrows() == 1,
                    "pin moved to connection");
        }
        io.shutdown_clients_after_join();
        std::printf("unreturned=%llu\n", (unsigned long long)store.outstanding_borrows());
        require(!store.outstanding_borrows(), "joined shutdown leaked unassembled loan");
        require(!window.keys && !window.reads, "joined shutdown returned the read receipt");
    }
    static void init(Server& s, Config& cfg) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        require(!sched_getaffinity(0, sizeof(mask), &mask), "affinity");
        std::string domain, workers;
        unsigned n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < 8; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            if (n++) { domain += '+'; workers += ','; }
            domain += std::to_string(cpu);
            workers += "ifid@" + std::to_string(cpu);
        }
        require(n == 8 && s.topo_.declare(domain.c_str()) &&
                s.placement_.build_fused(s.topo_, workers.c_str()) && s.init(cfg),
                "eight fused workers");
        for (uint32_t i = 0; i < s.nthreads(); ++i)
            require(s.thread(i).init_task_inbox_local_fused(task_lane_slots(s.nthreads(), s.nshards())),
                    "task inbox");
    }
};
}

namespace {
struct Gather {
    Server& s;
    ScatterArenaPool& pool;
    Client client{-1};
    Request request;
    ScatterState* state;
    Gather(Server& server, ScatterArenaPool& p, std::vector<std::string> args, bool tls = false)
        : s(server), pool(p), request(std::move(args)) {
        client.set_id(1);
        if (tls) client.set_tls_slot(0);
        ScatterDispatch dispatch;
        f3_probes = 0;
        require(xshard_prepare(s, request.op, pool, 0, client.id(), dispatch, false, &client)
                    == ScatterPrepare::Ready, "prepare scatter");
        state = dispatch.state;
        require(state && state->nsub >= 2, "cross-shard groups");
    }
    void execute() {
        for (uint32_t i = state->nsub; i--;) {
            const int id = state->groups[i].shard;
            require(xshard_execute(Task{&client, 0, id, state}, s.shard(id), request.op,
                                   s.worker_of_shard(id)) == ScatterTaskResult::Complete, "owner");
        }
    }
    void wire(const std::string& expected) {
        assemble_mget(client, request.op, *state, nullptr, nullptr, nullptr);
        require(request.reply() == expected, "RESP in argument order");
    }
    ~Gather() {
        if (!state) return;
        if (state->kind == Kind::Mget) collect_mget(*state);
        for (unsigned i = 0; state->values && i < state->key_count; ++i) {
            auto& slot = state->values[i];
            if (slot.kind == ValueKind::Borrow) {
                s.shard(slot.shard).store().unborrow(slot.ptr);
                slot.kind = ValueKind::Nil;
            }
        }
        xshard_abandon_unpublished(state, pool, 0);
    }
};

std::string bulk(const std::string& v) { return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n"; }
void seed(Server& s, const std::string& key, const std::string& value) {
    require(local(s, {"SET", key, value}) == "+OK\r\n", "seed");
}

void wide(Server& s, bool probes) {
    ScatterArenaPool pool;
    const auto a = key_on(s, 15, "a"), b = key_on(s, 0, "b");
    seed(s, a, "x");
    seed(s, b, "y");
    const unsigned n = probes ? 512 : 10000;
    std::vector<std::string> args{"MGET"};
    std::string expected = "*" + std::to_string(n) + "\r\n";
    for (unsigned i = 0; i < n; ++i) {
        bool first = probes ? i < n / 2 : !(i & 1);
        args.push_back(first ? a : b);
        expected += bulk(first ? "x" : "y");
    }
    Gather g(s, pool, std::move(args));
    auto& st = *g.state;
    require(st.nsub == 2 && st.groups[0].shard == 0 && st.groups[1].shard == 15,
            "ascending shard order");
    for (unsigned i = 0; i < n; ++i)
        require(st.key_order[i] == (probes ? (i + n / 2) % n : 2 * (i % (n / 2)) + (i < n / 2)),
                "stable repeated-shard order");
    g.execute();
    g.wire(expected);
    std::printf("keys=%u probes=%zu layout=%u allocated=%zu wire=%zu\n",
                n, f3_probes, st.arena_bytes, malloc_usable_size(&st), expected.size());
    if (probes) require(f3_probes == n, "one distinct-shard probe per key");
    else require(st.arena_bytes < n * 1024, "tiny gather reserved KiB per key");
}

void layout() {
    auto bytes = [](unsigned n) { return arena_layout_bytes(Kind::Mget, n, 2, 16, false, false, 8, false); };
    const size_t slope = (bytes(20000) - bytes(10000)) / 10000;
    std::printf("slot=%zu slope=%zu\n", sizeof(ValueSlot), slope);
    require(slope < 1024 && sizeof(ValueSlot) <= 2 * sizeof(void*), "compact gather descriptors");
}

void values(Server& s, const std::string& test) {
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const uint32_t z = s.cfg().zc_min;
    const bool tls = test == "tls";
    const bool loans = test == "loans";
    const auto v = std::string(test == "threshold" ? z - 1 : z, 'v');
    seed(s, a, v);
    seed(s, b, "");
    Gather g(s, pool, {"MGET", a, b, a, key_on(s, 0, "missing")}, tls);
    g.execute();
    auto& st = *g.state;
    const auto held = s.shard(0).store().outstanding_borrows();
    std::printf("Z=%u n=%zu tls=%d held=%llu\n", z, v.size(), tls, (unsigned long long)held);
    collect_mget(st);
    require((st.values[0].kind == ValueKind::Borrow) == loans, "only eligible values at Z lend");
    require((st.values[2].kind == ValueKind::Borrow) == loans, "duplicate follows threshold");
    seed(s, a, "changed");
    if (loans) {
        require(held != 0, "owner pinned");
        assemble_mget(g.client, g.request.op, st, nullptr, nullptr, nullptr);
        unsigned releases = 0;
        g.client.release_all_segments([&](int id, const char* p) {
            require(id == 0 && std::string(p, v.size()) == v, "stable loan");
            s.shard(id).store().unborrow(p);
            ++releases;
        });
        require(releases == 2 && !s.shard(0).store().outstanding_borrows(), "return each loan once");
    } else {
        require(!held, "copies never pin");
        g.wire("*4\r\n" + bulk(v) + bulk("") + bulk(v) + "$-1\r\n");
    }
}

// Room for the values comes with the state, as much as the last commands needed. Too little costs blocks
// and never a wrong reply, too much is given back, and a long command guesses no more than 64 KB.
void room(Server& s) {
    ScatterArenaPool pool;
    Ring ring;
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    // One MGET of two values of n bytes, answered and retired: how many owners had to take a block?
    auto blocks = [&](size_t n) {
        const std::string v(n, 'v');
        seed(s, a, v);
        seed(s, b, v);
        Gather g(s, pool, {"MGET", b, a});
        g.request.op.attach_scatter_state(g.state);
        g.execute();
        const unsigned taken = bool(g.state->groups[0].spill) + bool(g.state->groups[1].spill);
        xshard_retire(s, s.thread(0), ring, g.client, g.request.op, pool, 0, nullptr, nullptr, nullptr);
        g.state = nullptr;
        require(g.request.reply() == "*2\r\n" + bulk(v) + bulk(v), "whatever room there was");
        return taken;
    };
    require(blocks(256) == 2 && !blocks(256) && !blocks(100), "the second one has room");
    require(blocks(1000) == 2 && !blocks(1000) && !blocks(FlatStore::kValueHint), "more is taken at once, in whole lines");
    // Short ones between long ones: the long ones keep their room.
    for (unsigned i = 0; i < 3 * rounds::samples; ++i)
        require(!blocks(i % 8 ? 10 : 1000), "no guess is wrong because of its neighbours");
    for (unsigned i = 0; i < 2 * rounds::samples; ++i) require(!blocks(10), "short ones need none");
    require(blocks(256) == 2, "and in the end the room goes");
    if (s.cfg().zc_min > FlatStore::kValueHint + 1)
        require(!blocks(256) && blocks(s.cfg().zc_min - 1) == 2 && blocks(s.cfg().zc_min - 1) == 2 && !blocks(256),
                "a long value is worth a block");
    // A long command does not multiply a guess that can be wrong.
    std::vector<std::string> args{"MGET"};
    for (unsigned i = 0; i < 4000; ++i) args.push_back(i & 1 ? a : b);
    seed(s, a, "x");
    seed(s, b, "y");
    size_t with, without;
    { Gather g(s, pool, args); with = g.state->arena_bytes; }
    { ScatterArenaPool fresh; Gather g(s, fresh, args); without = g.state->arena_bytes; }
    std::printf("4000 keys: %zu bytes, %zu with nothing learnt\n", with, without);
    require(with <= without + 64 * 1024, "no more than 64 KB for a guess");
}

void overflow(Server& s) {
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    for (int id : {0, 1}) s.shard(id).set_zc_min(0);
    const std::string huge(1u << 20, 'h');
    for (const auto& v : {huge, std::string("x"), huge, std::string("-9223372036854775808")}) {
        seed(s, a, v);
        seed(s, b, "small");
        Gather g(s, pool, {"MGET", b, a, a, b});
        g.execute();
        require(!s.shard(0).store().outstanding_borrows(), "disabled");
        seed(s, a, "replaced");
        g.wire("*4\r\n" + bulk("small") + bulk(v) + bulk(v) + bulk("small"));
    }
}

// A fully copied MGET consumes one exact reservation. Exercise nulls,
// decimal-width changes, inline bytes, heap bytes and an embedded NUL.
void copied_frame(Server& s) {
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "copy-a"), b = key_on(s, 1, "copy-b");
    const auto absent = key_on(s, 1, "missing");
    const auto integer = key_on(s, 1, "copy-int");
    const auto minimum = std::to_string(std::numeric_limits<int64_t>::min());
    seed(s, integer, minimum);
    const std::string x("x\0y", 3), y(100, 'b');
    seed(s, a, x);
    seed(s, b, y);
    for (bool resp3 : {false, true}) {
        const auto nil = resp3 ? "_\r\n" : "$-1\r\n";
        const auto wire = "*5\r\n" + bulk(x) + nil + bulk(y) + bulk(x) + bulk(minimum);
        for (bool fits : {false, true}) {
            output_limit::Account account;
            account.hard.store(wire.size() + fits);
            Gather g(s, pool, {"MGET", a, absent, b, a, integer});
            if (resp3) g.request.op.mark_resp3();
            g.request.op.bind_output(account);
            g.execute();
            if (fits) {
                g.wire(wire);
                require(account.charged == wire.size() && !account.refused, "exact copied charge");
            } else {
                assemble_mget(g.client, g.request.op, *g.state, nullptr, nullptr, nullptr);
                require(account.refused && !account.charged && g.request.op.reply.failed() &&
                            g.request.op.reply.empty(), "refuse whole copy at hard limit");
            }
        }
    }
}

void classes(Server& s) {
    copied_frame(s);
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    // Exercise a narrow walk and both sides of a class boundary for
    // wide requests. Probe absent shards too, including after arena reuse.
    {
        Gather g(s, pool, {"MGET", a, b});
        require(!g.state->shard_groups, "shorter walk than map initialization");
    }
    bool mapped = false, walked = false;
    std::vector<std::string> keys;
    for (unsigned i = 0; i < 8; ++i) keys.push_back(key_on(s, i, "dense"));
    for (unsigned n = keys.size(); n <= 256 && !(mapped && walked); ++n) {
        std::vector<std::string> args{"MGET"};
        for (unsigned i = 0; i < n; ++i) args.push_back(keys[i % keys.size()]);
        Gather g(s, pool, std::move(args));
        auto& state = *g.state;
        size_t end = state.arena_bytes;
        carve_size<uint16_t>(end, s.nshards());
        const auto fits = end <= std::bit_ceil(size_t(state.arena_bytes));
        require(bool(state.shard_groups) == fits, "only reuse existing arena space");
        mapped |= fits;
        walked |= !fits;
        g.execute();  // every cell may be written before the last shard lookup
        for (uint32_t i = 0; i < s.nshards(); ++i)
            require(group_for(state, i) == (i < keys.size() ? state.groups + i : nullptr),
                    "dense and absent shard lookup");
    }
    require(mapped && walked, "exercise both map and walk");
    bool exact = true;
    for (unsigned n : {7, 8, 9, 32}) {
        std::vector<std::string> args{"MGET"};
        for (unsigned i = 0; i < n; ++i) args.push_back(i & 1 ? a : b);
        void* first = nullptr;
        for (unsigned turn = 0; turn < 2; ++turn) {
            Gather g(s, pool, args);
            size_t actual = malloc_usable_size(g.state);
            std::printf("keys=%u requested=%u actual=%zu reused=%d\n", n,
                        g.state->arena_bytes, actual, first == g.state);
            exact &= actual == std::bit_ceil(size_t(g.state->arena_bytes)) && (!turn || first == g.state);
            first = g.state;
        }
    }
    require(exact, "smallest fitting class and reuse");
}

void reaping(Server& s, bool fail) {
    ScatterArenaPool pool;
    constexpr unsigned n = 97;
    ScatterState* states[n];
    for (unsigned i = 0; i < n; ++i) {
        void* memory = nullptr;
        require(!posix_memalign(&memory, alignof(ScatterState), sizeof(ScatterState)), "state");
        auto* st = states[i] = new (memory) ScatterState;
        st->server = &s;
        (i & 1 ? st->watch_refs : st->record_refs).store(1);
        if (!i && fail) fail_new_after = 0;
        xshard_destroy(st, pool, 0);
        fail_new_after = -1;
        require(pool.deferred_waiting() == i + 1, "retirement must not drop state on OOM");
    }
    require(!pool.reap_deferred(), "no early release");
    std::printf("retired=%u pinned=%zu examined=%zu\n", n, pool.deferred_waiting(),
                pool.deferred_last_examined());
    require(pool.deferred_last_examined() == n, "one tour after retirement burst");
    states[n - 1]->record_refs.store(0, std::memory_order_release);
    unsigned released = 0;
    for (unsigned i = 0; i < n; ++i) {
        released += pool.reap_deferred();
        require(pool.deferred_last_examined() == 1, "one extra check without retirements");
    }
    require(released == 1, "find late tail within one tour");
    for (unsigned i = 0; i < n - 1; ++i)
        (i & 1 ? states[i]->watch_refs : states[i]->record_refs).store(0, std::memory_order_release);
    for (unsigned i = 0; i < 2; ++i) {
        Gather g(s, pool, {"MGET", key_on(s, 0, "a"), key_on(s, 1, "b")});
    }
    require(pool.reap_deferred() == 3 && pool.deferred_last_examined() == 3,
            "immediate retirements plus one catch-up");
    require(pool.reap_deferred(UINT32_MAX) == n - 4 && !pool.deferred_waiting(), "full joined drain");
}
#include "v13_f3_lifetime.inc"
}

int main(int argc, char** argv) {
    require(argc == 2 && command_registry_init(false), "schedule and registry");
    const std::string test = argv[1];
    Config cfg;
    cfg.shards = 16;
    cfg.databases = TOMO_SINGLE_DATABASE ? 1 : 16;
    cfg.thread_mode = ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = cfg.read_local = 0;
    cfg.client_lb = test == "transfer";
    if (test == "nonatomic") cfg.atomic = 0;
#if TOMO_STRICT_BUILD
    cfg.strict_order = 1;
#endif
    cfg.save.clear();
    Server server;
    CoreConcurrencyTest::init(server, cfg);
    command_bind_server(&server);
    if (test == "cells") cells(server);
    else if (test == "grouping" || test == "tiny") wide(server, test == "grouping");
    else if (test == "nonatomic") wide(server, true);
    else if (test == "discard" || test == "queued")
        CoreConcurrencyTest::discard(server, test == "queued");
    else if (test == "writes") writes(server);
    else if (test == "claims") claims(server);
    else if (test == "cuts") cuts(server);
    else if (test == "prefetch") prefetch(server);
    else if (test == "layout") layout();
    else if (test == "classes") classes(server);
    else if (test == "reap" || test == "queue") reaping(server, test == "queue");
    else if (test == "room") room(server);
    else if (test == "overflow") overflow(server);
    else if (test == "threshold" || test == "tls" || test == "loans") values(server, test);
    else lifetime(server, test);
    std::printf("PASS %s\n", test.c_str());
}
