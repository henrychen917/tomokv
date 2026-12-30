// Stop an IO that has already acknowledged the old route after the last room check.
// Complete the old owner's handoff there. Only a *masked* drain may find the tasks.
#include <string_view>
namespace {
void before_commit(std::string_view);
}
#define TOMO_TEST_BLOCKED(site, ...) (before_commit(#site), (__VA_ARGS__))
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
using namespace tomo;
namespace {
void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s\n", what);
    std::exit(1);
}
Slice slice(const std::string& s) { return Slice(s.data(), s.size()); }
std::string key_on(Server& s, int sid, const char* prefix) {
    for (uint32_t i = 0; i != kNumBuckets; ++i) {
        auto key = prefix + std::to_string(i);
        if (s.router().shard_of(FlatStore::hash_key(slice(key))) == sid) return key;
    }
    std::abort();
}
}

namespace {
Server* cut;
bool pending;
}
namespace tomo {
struct CoreConcurrencyTest {
    static void start(Server& s) {
        Config cfg;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.shards = 16;
        cfg.databases = 1;
        cfg.key_lb = 1;
        cfg.client_lb = cfg.read_local = 0;
        cfg.atomic = 1;
        cfg.save.clear();
        cpu_set_t mask;
        CPU_ZERO(&mask);
        require(!sched_getaffinity(0, sizeof(mask), &mask), "affinity");
        std::string domain, workers;
        unsigned n = 0;
        for (int i = 0; i < CPU_SETSIZE && n < 8; ++i) {
            if (!CPU_ISSET(i, &mask)) continue;
            if (n++) { domain += '+'; workers += ','; }
            domain += std::to_string(i);
            workers += "ifid@" + std::to_string(i);
        }
        require(n == 8 && s.topo_.declare(domain.c_str()) &&
                s.placement_.build_fused(s.topo_, workers.c_str()) && s.init(cfg), "8 workers");
        command_bind_server(&s);
        std::string error;
        require(acl_initialize(s, cfg, error), "ACL");
        static bool notify[kMaxThreads];
        for (uint32_t i = 0; i < s.nthreads(); ++i) {
            s.bind_owner_notify_pending(i, &notify[i]);
            require(s.thread(i).init_task_inbox_local_fused(task_lane_slots(s.nthreads(), s.nshards())),
                    "task lanes");
        }
    }

#ifdef TOMO_C1P_PRE
    static void deadline(Server& s) {
        s.lb_epoch_.store(1);
        const auto limit = now_ns() + s.lb_move_timeout_ns(false);
        s.lb_deadline_ns_.store(limit);
        s.lb_start_shard_drain();
        require(s.lb_ack_observed(0, s.lb_observe(0)), "new IO ACK");
        std::printf("K.L2 allowance=%llu ACK extended=%d\n",
                    (unsigned long long)s.lb_move_timeout_ns(false), s.lb_deadline_ns() > limit);
        require(s.lb_deadline_ns() > limit, "participant progress did not renew deadline");
    }
#endif
    static void drain(Server& s) {
        s.lb_epoch_.store(1);
        s.lb_stage_.store(LbStage::IoDrain);
        for (unsigned i = 0; i < s.nthreads(); ++i) s.lb_ack(i);
        require(s.lb_begin_ex_drain(), "earlier IO acknowledgement");
        for (unsigned i = 0; i < s.nthreads(); ++i) s.lb_ack(i);
        require(s.lb_all_ex_acked() && s.reserve_shard_capacity(2, 1), "owner acknowledgement");
        cut = &s;
    }

    static void change_route() {
        auto& s = *std::exchange(cut, nullptr);
        require(s.worker_of_shard(0) == 0 && s.worker_of_shard(1) == 1 &&
                s.transfer_shard_quiesced(1, 1, 2), "1 -> 2");
        s.lb_stage_.store(LbStage::Idle);
    }
};
}
namespace {
void before_commit(std::string_view site) {
    if (cut && site == "blocking_commit") {
        pending = true;
        CoreConcurrencyTest::change_route();
    }
}
}
int main(int argc, char** argv) {
    require(argc == 2 && command_registry_init(false), "command registry");
    Server s;
    CoreConcurrencyTest::start(s);
#ifdef TOMO_C1P_PRE
    if (std::string_view(argv[1]) == "deadline") {
        CoreConcurrencyTest::deadline(s);
        return 0;
    }
#endif
    Client client(-1);
    client.set_id(84);
    Ring ring;
    ScatterArenaPool pool;
    const auto a = key_on(s, 0, "left-"), b = key_on(s, 1, "right-");
    const bool stream = std::string_view(argv[1]) == "XREAD";
    using Args = std::vector<std::string>;
    const Args args = stream ? Args{"XREAD", "BLOCK", "0", "STREAMS", a, b, "0", "0"}
                             : Args{"BLMOVE", a, b, "LEFT", "RIGHT", "0"};
    Op& op = *client.rob().acquire();
    for (const auto& arg : args) require(op.push_arg(slice(arg)), "argument");
    op.spec = command_lookup(op.arg(0));
    BlockingDispatch d;
    require(blocking_prepare(s, client, op, 0, d) == BlockingPrepare::Ready, "prepare");
    client.set_blocked(true);
    client.barrier_acquire(BarrierOwner::Blocking);
    op.attach_blocking_state(d.state);
    client.rob().publish();
    d.state->phase.store(BlockingPhase::MoveRequested);
    auto retry = [&] { return blocking_resume_move(s, s.thread(0), ring, client, pool); };
    CoreConcurrencyTest::drain(s);
    const bool crossed = retry();
    if (!crossed) {
        require(op.blocking_state() == d.state && !s.atomic_inflight() &&
                !s.atomic_apply_inflight() && d.state->phase == BlockingPhase::MoveRequested,
                "no provisional state on refusal");
        for (unsigned i = 0; i < s.nthreads(); ++i)
            require(!s.thread(i).drain_tasks_unmasked([](Task) {}), "no early post");
        if (cut) CoreConcurrencyTest::change_route();
        require(retry(), "retry under the new route");
    }
    unsigned masked = 0, forgotten = 0;
    for (unsigned i = 0; i < s.nthreads(); ++i) {
        auto& owner = s.thread(i);
        masked += owner.drain_tasks([&](const Task& t) {
            require(t.client == &client && s.worker_of_shard(t.shard) == i, "current owner");
        });
        forgotten += owner.drain_tasks_unmasked([](Task) {});
    }
    std::printf("%s post-ACK=%d cut-inside=%d notified=%u unannounced=%u\n",
                argv[1], crossed, pending, masked, forgotten);
    require(!crossed && !cut && masked == 2 && !forgotten && !retry(), "post and wake same owners");
    // This schedule ends at publication. Dispose of the two collected, unexecuted tasks.
    auto* scatter = op.scatter_state();
    require(scatter && scatter->blocking_origin == d.state, "one transfer");
    scatter->blocking_origin = nullptr;
    op.detach_scatter_state();
    if (scatter->atomic_group) client.atomic_group_finished();
    xshard_abandon_unpublished(scatter, pool, 0);
    blocking_destroy_unpublished(d.state);
}
