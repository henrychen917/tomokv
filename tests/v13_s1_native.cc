// Real fused inbox, batch executor, ROB retirement and reorder selection. The
// completion hook publishes behind both captured tails synchronously.
#include "src/core/ex_loop.h"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sched.h>

namespace tomo {
struct FusedDrainTest {
    static void check(bool ok, const char* reason) {
        if (!ok) { std::fprintf(stderr, "FAIL %s\n", reason); std::abort(); }
    }
    std::unique_ptr<Server> server = std::make_unique<Server>();
    ExLoop loop;
    std::vector<std::unique_ptr<Client>> clients;
    std::vector<uint64_t> completed;
    inline static unsigned failures;
    static void expect(bool ok, const char* name, uint64_t got, uint64_t expected) {
        std::printf("%s %s got=%lu expected=%lu\n", ok ? "ok" : "FAIL", name, got, expected);
        failures += !ok;
    }
    void post(unsigned lane, unsigned owner = 0) {
        auto client = std::make_unique<Client>(-1);
        auto& self = *loop.self_;
        client->set_id(clients.size()+1);
        client->set_ifid_thread(0);
        client->set_wb_slot(self.assign_wb_slot(client.get()));
        Op* op = client->rob().acquire<false>();
        check(op && op->push_arg(Slice("GET")) && op->push_arg(Slice("absent")), "arguments");
        op->spec = command_lookup(op->arg(0));
        check(op->spec, "registered GET");
        auto& history = server->reorder_learning()->workers[0].table.cells[cost::shape(*op)];
        if (!history.seen) history.observe(0,32);
        op->shard = server->thread(owner).shards().front()->id();
        op->hash = FlatStore::hash_key(op->arg(1));
        op->state.store(OpState::Issued);
        client->rob().publish();
        check(self.post_task_quiet(lane, {client.get(), 0, op->shard, nullptr}, self.sig()), "post");
        self.flush_task_notify(lane, loop.ring_, self.sig());
        clients.push_back(std::move(client));
    }
    void versions() {
        constexpr unsigned width = rounds::width, owners = 8;
        auto& sweep = *server->fused_drain_budget(0).sweep;
        const auto& shards = loop.self_->shards();
        check(shards.size() == owners && !loop.live_versions(), "eight clean shards");
        // One multi-key command per row. Its decision stays alive through the sweep.
        struct Decision {
            std::atomic<uint64_t> epoch{0};
            std::atomic<uint32_t> refs{1};
            std::atomic<bool> aborted{false};
        };
        for (unsigned pass = 0; pass < 12; ++pass) {
            Decision rows[width];
            for (unsigned i = 0; i < width; ++i) {
                const std::string bytes = "row-" + std::to_string(i);
                const Slice key(bytes);
                const auto hash = FlatStore::hash_key(key);
                auto& d = rows[i];
                for (auto* sh : shards) {
                    auto& store = sh->store();
                    void* slot = nullptr;
                    check(store.atomic_prepare_transaction(key, hash, i+1, &d.epoch, &d.refs,
                          &d.aborted, nullptr, slot), "prepare row");
                    KvObj* value = kvobj_new_string(key, Slice("v"), -1);
                    check(value && store.atomic_admit(key, value), "admit row");
                    store.atomic_install_transaction(hash, key, slot, value);
                    check(!slot && !value, "install row");
                }
            }
            sweep.cost.eligible += width;
            check(loop.live_versions() == width * owners, "eight versions per completion");
            if (!pass) {
                // Revisit the same open groups. No newly made allowance on this pass.
                ExLoop::MaintenanceTurn turn(loop, true, false);
                auto& a = turn.state.actions;
                turn.state.versions_left = loop.live_versions();
                check(a.remaining == width, "full grant");
                check(!loop.spend_maintenance() && !a.due[ExLoop::Maintenance::Atomic] &&
                      a.remaining == width-owners && loop.live_versions() == width * owners,
                      "blocked sweep pays one probe per shard and refunds the balance");
            }
            server->atomic_commit_batch(width, [&](uint64_t first) {
                for (unsigned i = 0; i < width; ++i) rows[i].epoch.store(first+i);
            });
            // The first, previously blocked, population has only the normal grant.
            for (unsigned i = 0; i < (pass ? 1u : owners) && loop.live_versions(); ++i) {
                ExLoop::MaintenanceTurn turn(loop, true, false);
                check(loop.spend_maintenance(), "decided sweep makes progress");
            }
            check(!loop.live_versions(), "no backlog after each turn");
        }
        sweep.cost.eligible = sweep.maintenance.last_completed = 0;
        puts("PASS eight-shard version sweep and blocked share refund");
    }
    void run(bool reorder, bool audit, bool mixed = false) {
        cpu_set_t affinity;
        check(!sched_getaffinity(0, sizeof affinity, &affinity), "affinity");
        std::string cpus;
        unsigned count = 0;
        for (int i = 0; i < CPU_SETSIZE && count < 8; ++i) {
            if (!CPU_ISSET(i,&affinity)) continue;
            if (count++) cpus += '+';
            cpus += std::to_string(i);
        }
        check(count == 8 && server->topo_.declare(cpus.c_str()) &&
              server->placement_.build_fused(server->topo_,nullptr), "eight fused workers");
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.strict_order = kStrictBuild;
        cfg.reorder = reorder;
        cfg.read_local = mixed;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.shards = !mixed && audit && !reorder ? 64 : 16;
        cfg.slowlog_log_slower_than = -1;
        cfg.save.clear();
        check(server->init(cfg), "in-memory fixture");
        command_bind_server(server.get());
        loop.srv_ = server.get();
        loop.self_ = &server->thread(0);
        g_ring_epoll_mode = true;
        check(loop.ring_.init(kInboxSlots), "owner mailbox");
        server->fused_drain_budget(0).sweep->cost.seed(1000000,0);
        command_set_local_context(nullptr,loop.self_);
        check(loop.self_->init_task_inbox_local_fused(), "inbox");
        if (cfg.shards == 64) versions();
        if (!mixed && audit) {
            auto& sh = *loop.self_->shards().back();
            const auto before = server->tracking_flushes();
            check(!sh.notify_state_slot() && !sh.notify_output_pending(), "no notification queue");
            sh.owe_tracking_flush(true);
            {
                ExLoop::MaintenanceTurn turn(loop, true, false);
                check(turn.state.actions.due[ExLoop::Maintenance::Keyless] == 1,
                      "one whole-cache invalidation due without a queue");
                loop.spend_maintenance();
                check(!sh.notify_state_slot() && !sh.tracking_flush_owed() &&
                      !loop.notify_keyless_pending_ && server->tracking_flushes() == before+1,
                      "audit services the unqueued invalidation");
            }
            ExLoop::MaintenanceTurn next(loop, true, false);
            check(!next.state.actions.due[ExLoop::Maintenance::Keyless],
                  "no second charge for the completed invalidation");
        }
        if (mixed) {
            check(server->thread(1).init_task_inbox_local_fused(), "forward destination");
            for (int i = 0; i < 8; ++i)
                server->thread(i).publish_read_local_parked(server->read_local_epoch());
            loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            check(loop.read_local_impl().deferred.init(server.get(), loop.self_), "retire queue");
            loop.refresh_live_config();
            auto& s = *server->fused_drain_budget(0).sweep;
            loop.bind_fused_completion(this, [](void* raw, Client* client) {
                static_cast<FusedDrainTest*>(raw)->completed.push_back(client->id());
            });
            post(0);
            post(0,1);
            post(0);
            check(loop.self_->post_task_quiet(0, {nullptr, UINT64_MAX,
                int32_t(loop.self_->shards().front()->id()), nullptr}, loop.self_->sig()), "cleanup");
            post(0);
            check((reorder ? loop.r7_drain_tasks<>(audit) : loop.drain_tasks<>(audit)) == 5,
                  "five mixed pops");
            check(completed == std::vector<uint64_t>{1,3,4} && loop.stale_tasks_.empty(),
                  "three ordinary replies");
            check(server->thread(1).drain_tasks([](const Task& t) {
                check(t.client && t.client->id() == 2, "actual successful stale forward");
            }) == 1, "exactly one forward");
            expect(s.cost.eligible == 3, "ordinary neighbors survive forward and cleanup", s.cost.eligible, 3);
            expect(s.excluded == 2, "internal exclusions", s.excluded, 2);
            auto& queue = loop.read_local_impl().deferred;
            unsigned freed = 0;
            for (unsigned i = 0; i < 2*kExecBatch; ++i)
                queue.defer(&freed, new unsigned(i), sizeof(unsigned), [](void* p, void* v, size_t) {
                    check((*static_cast<unsigned*>(p))++ == *static_cast<unsigned*>(v), "FIFO free");
                    delete static_cast<unsigned*>(v);
                });
            loop.fused_sweep_impl<kExecBatch,false>();
            expect(freed && freed <= kExecBatch, "idle maintenance bounded by B", freed, kExecBatch);
            for (unsigned i = 0; i < 2*kExecBatch && !queue.empty(); ++i)
                loop.fused_sweep_impl<kExecBatch,false>();
            check(queue.empty() && freed == 2*kExecBatch, "reclamation makes progress");
            command_set_local_context(nullptr,nullptr);
            command_bind_server(nullptr);
            return;
        }
        loop.refresh_live_config();
        loop.bind_fused_completion(this, [](void* raw, Client* client) {
            auto& f = *static_cast<FusedDrainTest*>(raw);
            f.completed.push_back(client->id());
            if (f.completed.size() == 1) {
                f.post(0);
                f.post(1);
            }
        });
        for (unsigned i = 0; i < kExecBatch; ++i) post(0);
        post(1);
        auto visit = [&] {
            return reorder ? loop.r7_drain_tasks<>(audit) : loop.drain_tasks<>(audit);
        };
        check(visit() == kExecBatch+1 && completed.size() == kExecBatch+1,
              "two original tails only");
        check(visit() == 2 && completed.size() == clients.size(), "refill completion");
        for (unsigned i = 0; i < clients.size(); ++i) {
            check(completed[i] == i+1, "FIFO");
            check(clients[i]->rob().drain([](Op& op) {
                check(std::string_view(op.reply.data(),op.reply.size()) == "$-1\r\n", "reply");
            }) == 1, "exactly one reply");
        }
        check(loop.self_->task_in_->all_quiesced(), "no debt");
        command_set_local_context(nullptr,nullptr);
        command_bind_server(nullptr);
        std::printf("ok native refill reorder=%d audit=%d strict=%d db=%u\n",
                    reorder, audit, int(kStrictBuild), unsigned(cfg.databases));
    }
};
}
int main() {
    tomo::FusedDrainTest::check(tomo::command_registry_init(false), "command registry");
    for (bool reorder : {false,true})
        for (bool audit : {false,true}) {
            tomo::FusedDrainTest{}.run(reorder,audit);
            tomo::FusedDrainTest{}.run(reorder,audit,true);
        }
    return tomo::FusedDrainTest::failures != 0;
}
