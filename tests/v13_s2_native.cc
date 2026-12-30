// Real handlers and owner drain without sockets, server threads or live traffic.
#include "src/core/ex_loop.h"
#include "src/core/reorder.h"
#include <cstdio>
#include <map>
#include <sched.h>

namespace tomo {
struct FusedDrainTest {
    static constexpr unsigned B = rounds::width;
    static void require(bool ok, const char* why) {
        if (!ok) { std::fprintf(stderr, "fixture failed: %s\n", why); std::abort(); }
    }
    unsigned failures = 0;
    void check(bool ok, const char* why) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", why);
        failures += !ok;
    }
    std::map<Client*, uint32_t> paused_reads;  // of each connection, at its last notice
    std::unique_ptr<Server> srv = std::make_unique<Server>();
    ExLoop loop;
    Client client{-1};
    std::string key;
    uint32_t done = 0;

    explicit FusedDrainTest(bool reorder, bool pulls = false) {
        cpu_set_t affinity;
        require(!sched_getaffinity(0, sizeof affinity, &affinity), "affinity");
        std::string cpus;
        unsigned count = 0;
        for (int i = 0; i < CPU_SETSIZE && count < 8; ++i) {
            if (!CPU_ISSET(i,&affinity)) continue;
            if (count++) cpus += '+';
            cpus += std::to_string(i);
        }
        require(count == 8 && srv->topo_.declare(cpus.c_str()) &&
                srv->placement_.build_fused(srv->topo_,nullptr), "eight workers");
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.strict_order = kStrictBuild;
        cfg.reorder = reorder;
        cfg.key_lb = pulls; cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.shards = 16;
        cfg.slowlog_log_slower_than = -1;
        cfg.save.clear();
        require(srv->init(cfg), "in-memory fixture");
        command_bind_server(srv.get());
        loop.srv_ = srv.get();
        loop.self_ = &srv->thread(0);
        command_set_local_context(nullptr,loop.self_);
        require(loop.self_->init_task_inbox_local_fused(), "inbox");
        g_ring_epoll_mode = true;
        require(loop.ring_.init(kInboxSlots), "eventfd");
        loop.refresh_live_config();
        loop.bind_fused_completion(this, [](void* raw, Client* c) {
            // A read that pauses gives notice too (Client::paused_reads). That is no completion.
            auto& f = *static_cast<FusedDrainTest*>(raw);
            const uint32_t now = c->paused_reads().load();
            if (std::exchange(f.paused_reads[c], now) >= now) ++f.done;
        });
        client.set_id(1);
        client.set_ifid_thread(0);
        client.set_wb_slot(loop.self_->assign_wb_slot(&client));
        for (unsigned i = 0; i < kInboxSlots; ++i) {
            key = "s2:" + std::to_string(i);
            if (!srv->worker_of_shard(shard())) break;
        }
        require(!srv->worker_of_shard(shard()), "local hash");
        // A virtual resolution floor keeps these tests independent of host scheduling.
        sweep().cost.seed(1000000000, 0);
        std::printf("reorder=%u strict=%d db=%u\n", unsigned(reorder), int(kStrictBuild), unsigned(cfg.databases));
    }
    ~FusedDrainTest() {
        command_set_local_context(nullptr,nullptr);
        command_bind_server(nullptr);
    }
    int32_t shard() { return srv->router().shard_of(FlatStore::hash_key(Slice(key))); }
    FusedDrainBudget::Sweep& sweep() { return *srv->fused_drain_budget(0).sweep; }
    void init(Op& op, const char* verb) {
        op.spec = command_lookup(Slice(verb));
        require(op.spec && op.push_arg(Slice(verb)) && op.push_arg(Slice(key)), "args");
        op.shard = shard();
        op.hash = FlatStore::hash_key(op.key());
    }
    Task post(const char* verb, const char* extra = nullptr) {
        auto& rob = client.rob();
        Op* op = rob.acquire<false>();
        require(op, "slot");
        init(*op,verb);
        if (extra) require(op->push_arg(Slice(extra)), "extra");
        op->state.store(OpState::Issued);
        // Deliberately outdated IO hint. The current owner must decide.
        Task t{&client,rob.dispatch_id(),~int32_t{1},nullptr};
        rob.publish();
        require(loop.self_->post_task_quiet(0,t,loop.self_->sig()), "owner post");
        return t;
    }
    // The ordered engine sets aside what it does not know as short, also a shape that nobody has timed yet.
    void begin_held() {
        if (auto* held = srv->held_owner(0)) while (held->size) loop.held_admit_unit(loop.held_clock());
    }
    void visit(unsigned n, bool hashes = false) {
        loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
        const auto took = srv->cfg().reorder ? loop.r7_drain_tasks<>() : loop.drain_tasks<>();
        require(took == n, "captured tasks");
        begin_held();
        const auto retired = client.rob().drain([&](Op& op) {
            if (hashes) require(std::string_view(op.reply.data(),op.reply.size()).starts_with("*20\r\n"),
                                "ten fields and ten values");
            else require(op.reply.size() && op.reply.data()[0] != '-', "point reply");
        });
        require(retired == n && done == n && loop.self_->task_in_->all_quiesced(), "FIFO completion");
        done = 0;
    }
    void run() {
        auto single = [&](const Task& t) { return ExLoop::RoundHooks{loop,sweep(),false}.single(&t); };
#if __has_include("src/core/cost_table.h")
        // Keep the initial GET outside the first selection. HGETALL must
        // supply the first evidence in the already-open partial block.
        uint64_t seed = 0;
        while ((std::mt19937_64(seed)() & (B-1)) != 1) ++seed;
        worker().sampler = cost::Sampler(seed);
#endif
        auto t = post("GET");
        check(single(t), "unknown point isolated despite short IO hint");
        visit(1);

        Op hset;
        init(hset,"HSET");
        for (const char* f : {"a","b","c","d","e","f","g","h","i","j"})
            require(hset.push_arg(Slice(f)) && hset.push_arg(Slice("v")), "field");
        hset.spec->handler(srv->shard(shard()),hset);
        const auto begin = sweep().units;
        const auto before = sweep().cost.eligible;
        for (unsigned batch = 0; batch < B; ++batch) {
            for (unsigned j = 0; j < B; ++j) post("HGETALL");
            visit(B,true);
        }
        check(sweep().cost.eligible-before == B*B && sweep().cost.filled == 1,
              "1024 ten-field HGETALLs include isolated completions and refresh GET once");
        check(sweep().units-begin <= 2*B-1, "HGETALL joins gathers after first cheap sample");
        Op set;
        init(set,"SET");
        require(set.push_arg(Slice(nullptr,1u<<28)), "large shape");
        wblat::prepare(set);
        wblat::command(set,*set.spec);
        wblat::route_first(set,0);
        check(set.wb_class == wblat::Heavy, "unknown huge SET defaults late");
#if __has_include("src/core/cost_table.h")
        additional();
#endif
    }
#if __has_include("src/core/cost_table.h")
#include "v13_s2_owner.inc"
#endif
};
}
int main() {
    using namespace tomo;
    FusedDrainTest::require(command_registry_init(false), "registry");
    unsigned failures = 0;
    for (bool reorder : {false,true}) {
        FusedDrainTest fixture(reorder);
        fixture.run();
        failures += fixture.failures;
    }
    return failures != 0;
}
