// Verify the combined owner path against physical clock reads, including
// selections straddling a gather boundary and an interrupted selection.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main

static uint64_t reads;
static bool count_reads;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (!count_reads || id != CLOCK_MONOTONIC) return __real_clock_gettime(id, ts);
    *ts = {0, static_cast<long>(++reads)};
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest {
    // C3 consumes each selected C2 sample. Use the account initialized
    // alongside the controller, as an owner with key balancing enabled does.
    static pull::Account& owner_account(FusedDrainTest& f) {
        auto* account = f.srv->fused_drain_budget(0).load_account();
        f.require(account && f.srv->shard_pulls() &&
                  account->data().shards.size() == f.srv->nshards(), "owner sampling state");
        return *account;
    }

    // The service clock can span an uninterrupted gather. The member
    // clocks must still follow the original random draw on both observers.
    static void fragments(std::string_view verb) {
        FusedDrainTest f(true, true);
        auto require = FusedDrainTest::require;
        constexpr unsigned B = cost::B;
        auto& w = f.worker();
        Op op;
        f.init(op, verb.data());
        std::string peer;
        for (unsigned i = 0; i < kInboxSlots; ++i) {
            peer = "peer:" + std::to_string(i);
            if (f.srv->worker_of_shard(f.srv->router().shard_of(FlatStore::hash_key(Slice(peer)))))
                break;
        }
        const bool write = verb != "MGET";
        require((!write || op.push_arg(Slice("one"))) && op.push_arg(Slice(peer)) &&
                (!write || op.push_arg(Slice("two"))), "fragment args");
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        require(xshard_prepare(*f.srv,op,pool,0,f.client.id(),dispatch,false,&f.client) ==
                ScatterPrepare::Ready && dispatch.nshards == 2, "fragment state");
        const bool terminal = verb != "MSETNX";
        auto& a = owner_account(f);
        pull::Binding binding(&a);
        pull::Unit unit;
        a.begin(unit,B);
        w.table.cells[cost::shape(op)].state = cost::State::Ordinary;  // known, see run()
        w.sampler = cost::Sampler(0);
        auto expected = w.sampler;
        const auto clocks = f.sweep().service_clocks;
        const auto before = reads;
        count_reads = true;
        {
            ExLoop::CostBatch batch(f.loop,B);
            for (unsigned i = 0; i < B; ++i) {
                Task task{&f.client, i, f.shard(), dispatch.state};
                require(xshard_terminal_fragment(*f.srv, task, op) == terminal, "retry boundary");
                auto sample = f.loop.sample_dispatch(task,op);
                require(bool(sample.ticket) == expected.select(), "fragment draw retained");
            }
        }
        count_reads = false;
        a.end(unit,B);
        const auto spans = terminal ? 1u : B;
        // A single-shard unit records the selected member, then charges
        // the entire span as exact service instead of estimating a share.
        require(w.starts == B && w.accepted == 1 && a.data().starts == B &&
                a.data().owner_tickets == 1 && unit.used == 1 && !a.data().censored &&
                unit.observations[0].sid == unsigned(f.shard()) && unit.observations[0].ns == 1 &&
                a.data().shards[f.shard()].exact == B && f.sweep().cost.eligible == B,
                "one observation and all starts and completions");
        require(f.sweep().service_clocks - clocks == 2 * spans && reads-before <= 2 * spans + 2,
                "physical clocks include only service spans and the selected draw");
        xshard_abandon_unpublished(dispatch.state,pool,0);
        std::printf("ok %s service spans=%u\n", verb.data(), spans);
    }

    // Real S1 unit spanning a mixed shard run, the exact draw and a
    // non-point boundary. Compare the consumed sampler to scalar replay.
    static void points() {
        FusedDrainTest f(false, true);
        auto require = FusedDrainTest::require;
        auto& a = owner_account(f);
        pull::Binding binding(&a);
        auto& w = f.worker();
        auto& rob = f.client.rob();
        auto& loop = f.loop;
        const auto first = f.shard();
        std::string other;
        int second = -1;
        for (unsigned i = 0; i < kInboxSlots; ++i) {
            other = "point:" + std::to_string(i);
            second = f.srv->router().shard_of(FlatStore::hash_key(Slice(other)));
            if (second != first && !f.srv->worker_of_shard(second)) break;
        }
        require(second != first && !f.srv->worker_of_shard(second), "mixed local shards");
        constexpr auto n = cost::B;
        Task tasks[n];
        for (unsigned i = 0; i < n; ++i) {
            auto& op = *rob.acquire();
            const auto key = i & 1 ? Slice(other) : Slice(f.key);
            f.init(op, i == n-1 ? "STRLEN" : "GET");
            if (i == n-1) op.spec = command_notify_variant(op.spec);  // takes the full dispatcher
            op.replace_arg(1, key);
            op.shard = i & 1 ? second : first;
            op.hash = FlatStore::hash_key(key);
            op.cost_width = 1 + cost::parsed_width(op);
            w.table.cells[cost::shape(op)].state = cost::State::Ordinary;
            tasks[i] = Task{&f.client, rob.dispatch_id(), -1, nullptr};
            rob.publish();
        }
        // The selected member must be away from both boundaries.
        unsigned seed = 0;
        while ((std::mt19937_64(seed)() & (n-1)) != n/2+1) ++seed;
        w.sampler = cost::Sampler(seed);
        auto expected = w.sampler;
        pull::Unit unit;
        a.begin(unit, n);
        ExLoop::RoundUnit gather(tasks, n);
        const auto before = reads;
        count_reads = true;
        {
            ExLoop::CostBatch service(loop, n, tasks);
            const auto issued = loop.execute_points(tasks, n);
            require(issued == n-1 && f.done == n-1 && service.eligible == n-1, "exact point prefix");
            require(loop.execute(tasks[issued]), "ordinary suffix");
        }
        count_reads = false;
        a.end(unit, n);
        for (unsigned i = 0; i < n; ++i) expected.select();
        require(gather.service.count == n && reads - before == 4 &&
                w.starts == n && w.accepted == 1 && a.data().starts == n &&
                a.data().owner_tickets == 1 && a.data().shards[second].hits == 1 &&
                a.data().shards[second].sample == 1 && !a.data().censored,
                "one selected member in the correct shard, two service clocks");
        for (unsigned i = 0; i < 3*n; ++i)
            require(expected.select() == w.sampler.select(), "draw sequence after mixed prefix");
        require(rob.drain([](Op&) {}) == n && f.done == n, "every completion");
    }

    static void run() {
        // C3 consumes the same shard samples. Boot its controller before
        // binding the deterministic two-shard account below.
        FusedDrainTest f(true, true);
        auto& w = f.worker();
        auto& clock = f.sweep().cost;
        auto require = FusedDrainTest::require;
        require(f.srv->shard_pulls() != nullptr, "shard sample receiver");
        constexpr unsigned B = cost::B;
        auto& a = owner_account(f);
        pull::Binding binding(&a);
        Op get;
        f.init(get, "GET");
        // A shape that nobody has timed is timed at once. This one is known: only draws select it.
        w.table.cells[cost::shape(get)].state = cost::State::Ordinary;
        w.sampler = cost::Sampler(0);
        auto expected = w.sampler;
        count_reads = true;
        unsigned hits[2]{}, optional = 0, prefixes = 0;
        for (unsigned n : {B-1, B, 1u, B/2, B/2}) {
            pull::Unit unit;
            a.begin(unit,n);
            {
                ExLoop::CostBatch batch(f.loop,n);
                for (unsigned i = 0; i < n; ++i) {
                    const int sid = i%2;
                    const bool draw = expected.select();
                    if (draw && n != 1) ++hits[sid];
                    const uint64_t before = reads;
                    {
                        Task task{&f.client, 0, sid, nullptr};
                        auto sample = f.loop.sample_dispatch(task, get);
                        require(bool(sample.ticket) == draw, "S2 draw at expected position");
                        require(a.data().owner_tickets == w.selected &&
                                a.data().starts == w.starts, "same C2 position");
                    }
                    const auto member = draw ? 2 : !i ? 1 : 0;
                    require(reads-before == unsigned(member), "no second start or end stamp");
                    if (!i) ++prefixes;
                    if (draw) optional += i ? 2 : 1;
                }
            }
            a.end(unit, n);
        }
        const auto& s = a.data();
        require(clock.eligible == 3*B && s.starts == 3*B && s.owner_tickets == 3 &&
                w.accepted == 3 && optional <= 6 && reads <= 2*prefixes+6, "one stream");
        for (unsigned sid : {0,1})
            require(s.shards[sid].hits == hits[sid] && s.shards[sid].sample == hits[sid],
                    "C2 receives the selected nanosecond on its actual shard");
        uint64_t seed = 0;
        while ((std::mt19937_64(seed)() & (B-1)) != 0) ++seed;
        w.sampler = cost::Sampler(seed);
        Task retry{&f.client, 0, 1, nullptr};
        const auto before = reads;
        { auto sample = f.loop.sample_dispatch(retry, get, true); sample.censor(); }
        { auto sample = f.loop.sample_dispatch(retry, get, true); }
        require(reads-before == 4 && s.censored == 1 && w.discarded == 1 &&
                s.starts == 3*B+1 && w.starts == s.starts && w.selected == s.owner_tickets,
                "standalone service reused, censors do not redraw");
        // Interrupt both a selected start and the following unselected
        // start. Service in the nested pass belongs to neither clock.
        w.sampler = cost::Sampler(seed);
        pull::Unit interrupted;
        a.begin(interrupted, 2);
        {
            ExLoop::CostBatch batch(f.loop, 2);
            for (unsigned i = 0; i < 2; ++i) {
                Task task{&f.client, i, 0, nullptr};
                auto sample = f.loop.sample_dispatch(task, get);
                const auto start = batch.start, own = sample.account.start;
                require(bool(sample.ticket) == !i && bool(own) == !i, "selected then unselected");
                {
                    ExLoop::CostBatch nested(f.loop, 1);
                    reads += B;
                }
                require(batch.start == start + B + 1 &&
                        sample.account.start == (own ? own + B + 1 : 0),
                        "nesting excludes the gap exactly once on each live clock");
            }
        }
        a.end(interrupted, 2);
        count_reads = false;
        std::puts("ok one shared owner draw, mixed service, partial blocks, standalone censor and retry");
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false), "registry");
    tomo::CoreConcurrencyTest::run();
    tomo::CoreConcurrencyTest::points();
    for (auto verb : {"MGET", "MSET", "MSETNX"}) tomo::CoreConcurrencyTest::fragments(verb);
}
