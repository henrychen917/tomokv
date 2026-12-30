// Real queues, registered handlers and DEBUG LBSIGNALS renderer. No sockets.
#include "src/core/ex_loop.h"
#include "src/core/lbsignals.h"
#include <cassert>
#include <cstdio>
#include <sched.h>
namespace tomo {
struct FusedDrainTest {
    static bool run(bool reorder, bool key, bool client) {
        auto server = std::make_unique<Server>();
        cpu_set_t affinity;
        assert(!sched_getaffinity(0, sizeof affinity, &affinity));
        std::string cpus;
        unsigned count = 0;
        for (int i = 0; i < CPU_SETSIZE && count < 8; ++i) {
            if (!CPU_ISSET(i, &affinity)) continue;
            if (count++) cpus += '+';
            cpus += std::to_string(i);
        }
        assert(count == 8 && server->topo_.declare(cpus.c_str()));
        assert(server->placement_.build_fused(server->topo_, nullptr));
        Config cfg;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.strict_order = kStrictBuild;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.reorder = reorder;
        cfg.read_local = 0;
        cfg.key_lb = key;
        cfg.client_lb = client;
        cfg.slowlog_log_slower_than = -1;
        cfg.save.clear();
        assert(server->init(cfg));
        command_bind_server(server.get());
        auto& worker = server->thread(0);
        command_set_local_context(nullptr, &worker);
        assert(worker.init_task_inbox_local_fused());
        ExLoop loop;
        loop.srv_ = server.get();
        loop.self_ = &worker;
        loop.refresh_live_config();
        unsigned done = 0;
        loop.bind_fused_completion(&done, [](void* raw, Client*) {
            ++*static_cast<unsigned*>(raw);
        });
        std::vector<std::unique_ptr<Client>> clients;
        auto sid = worker.shards().front()->id();
        for (unsigned i = 0; i < kExecBatch; ++i) {
            auto c = std::make_unique<Client>(-1);
            c->set_id(i+1);
            c->set_ifid_thread(0);
            c->set_wb_slot(worker.assign_wb_slot(c.get()));
            Op* op = c->rob().acquire<false>();
            assert(op && op->push_arg(Slice("GET")) && op->push_arg(Slice("absent")));
            op->spec = command_lookup(op->arg(0));
            assert(op->spec);
            op->shard = sid;
            op->hash = FlatStore::hash_key(op->arg(1));
            op->state.store(OpState::Issued);
            c->rob().publish();
            assert(worker.post_task_quiet(0, {c.get(), 0, op->shard, nullptr}, worker.sig()));
            clients.push_back(std::move(c));
        }
        worker.flush_task_notify(0, loop.ring_, worker.sig());
        std::string out;
#if __has_include("src/core/pull_measure.h")
        auto* a = server->fused_drain_budget(0).load_account();
        assert(bool(a) == (key || client));
        pull::Binding binding(a);
        if (a) {
            // A connection leaves because of its worker's owner work, so the shards are known with either switch. No
            // connection is sampled: what it takes goes by its exact command count (pull.h).
            assert(!a->data().shards.empty());
            a->start(now_ns(), server->lb_epoch());
            a->request();
        }
        {
            pull::OwnerSpan owner;
#endif
            auto n = reorder ? loop.r7_drain_tasks<>(true) : loop.drain_tasks<>(false);
            // Reorder can hold the whole GET batch. Finish the owner turn before counting replies.
            if (reorder) loop.held_admit_all<false>(r7::BarrierAdmissions);
            assert(n == kExecBatch && done == n);
#if __has_include("src/core/pull_measure.h")
        }
        if (a) {
            a->pass(now_ns(), pull::Pass::Demand, server->lb_epoch());
            const auto& s = a->data();
            assert(s.valid && s.owner_ns > 0);
            assert(s.starts == kExecBatch && s.owner_tickets == 1);
            assert(s.shards[sid].exact && s.shards[sid].exact == s.owner_exact);
            assert(s.owner_exact <= s.owner_ns && !s.owner_sample);
        }
#endif
        lbsignals_format(lbsignals_capture(*server), out);
        const bool captured = out.find("account 0 ") != std::string::npos;
        for (auto& c : clients) {
            assert(c->rob().drain([](Op& op) {
                assert(std::string_view(op.reply.data(), op.reply.size()) == "$-1\r\n");
            }) == 1);
        }
#if __has_include("src/core/pull_measure.h")
        if (a) {
            assert(out.find("io_service 0 sampled_ns=0 visits=0 tickets=0 censored=0 partial=0 clocks=0\n") != std::string::npos);
            assert(out.find("shard_service 0 " + std::to_string(sid) + " ") != std::string::npos);
            // Drive both real parked queues with a pre-dispatch dependency
            // and with a fragment whose first dispatch has already run.
            auto& c = *clients.front();
            for (bool atomic : {false, true}) for (bool ran : {false, true}) {
                auto* op = c.rob().acquire<false>();
                assert(op && op->push_arg(Slice("GET")) && op->push_arg(Slice("absent")));
                op->spec = command_lookup(op->arg(0));
                op->hash = FlatStore::hash_key(op->arg(1));
                op->shard = sid;
                op->state.store(OpState::Issued);
                Task task{&c, c.rob().dispatch_id(), op->shard, nullptr};
                task.enqueue_us_low = UINT32_MAX;
                c.rob().publish();
                auto before = a->data().starts;
                {
                    pull::OwnerSpan owner;
                    if (ran) {
                        pull::Member first(sid, &task);
                        first.censor();
                    }
                    if (atomic) {
                        loop.park_atomic_task(task, ran);
                        assert(loop.service_atomic_deferred<>() == 1 && loop.atomic_deferred_.empty());
                    } else {
                        loop.xshard_retries_.push_back(task, ran);
                        assert(loop.service_xshard_retries<>() == 1 && loop.xshard_retries_.empty());
                    }
                }
                a->pass(now_ns(), pull::Pass::Demand, a->route());
                assert(a->data().valid && a->data().starts == before+1);
                assert(c.rob().drain([](Op& op) {
                    assert(std::string_view(op.reply.data(), op.reply.size()) == "$-1\r\n");
                }) == 1);
            }
            assert(done == kExecBatch+4);
            auto& shard = server->shard(sid);
            bool pending = false;
            server->bind_owner_notify_pending(1, &pending);
            assert(server->reserve_shard_capacity(1, 1));
            const auto prior = a->data();
            auto* peer = server->fused_drain_budget(1).load_account();
            auto peer_route = peer->route();
            assert(!server->transfer_shard_quiesced(sid, 1, 0));
            assert(a->route() == prior.route && peer->route() == peer_route);
            assert(reorder ? server->transfer_bucket_range_quiesced(
                                shard.bucket_begin(), shard.bucket_end(), 0, 1)
                           : server->transfer_shard_quiesced(sid, 0, 1));
            assert(pending && server->worker_of_shard(sid) == 1);
            assert(a->route() != prior.route && peer->route() != peer_route);
            a->pass(now_ns(), pull::Pass::Demand, a->route());
            assert(a->data().route != prior.route);
            assert(peer->data().shards[sid].exact == 0);
        }
#endif
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
        bool ok = captured == (key || client);
        std::printf("%s native reorder=%d key=%d client=%d done=%u account=%d\n",
                    ok ? "ok" : "FAIL", reorder, key, client, done, captured);
        return ok;
    }
};
}
int main() {
    assert(tomo::command_registry_init(false));
    bool ok = true;
    for (bool reorder : {false, true})
        for (bool key : {false, true})
            for (bool client : {false, true}) ok &= tomo::FusedDrainTest::run(reorder, key, client);
    return !ok;
}
