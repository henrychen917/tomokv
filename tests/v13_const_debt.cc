// Standalone witness for the S1 owner. No workers, listeners or command traffic.
// An explicit failure means maintenance did not cover the new ready work.
#include "src/core/ex_loop.h"
#include "netcmd_unit.h"
#include <sched.h>

// Only step the monotonic clock while the owner spends a turn. The first
// sample measures the command interval, the rest measure maintenance.
static uint64_t tick;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (!tick || id != CLOCK_MONOTONIC) return __real_clock_gettime(id, ts);
    ts->tv_sec = tick / 1000000000;
    ts->tv_nsec = tick++ % 1000000000;
    return 0;
}

namespace tomo {
struct FusedDrainTest {
    Server server;
    ExLoop loop;
    bool run(std::string_view mode) {
        cpu_set_t set;
        check(!sched_getaffinity(0, sizeof set, &set), "affinity");
        std::string cpus;
        unsigned workers = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && workers < 8; ++cpu)
            if (CPU_ISSET(cpu, &set)) {
                ++workers;
                if (!cpus.empty()) cpus += '+';
                cpus += std::to_string(cpu);
            }
        check(server.topo_.declare(cpus.c_str()) &&
              server.placement_.build_fused(server.topo_, nullptr), "placement");
        Config cfg;
        const bool timed = mode.starts_with("fair-");
        if (timed) mode.remove_prefix(5);
        const bool all = mode == "all";
        const bool grace = all || mode == "grace";
        cfg.read_local = grace;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        cfg.shards = server.placement_.total_threads() * (all ? 4 : 1);
        check(server.init(cfg), "in-memory fixture");
        loop.srv_ = &server;
        loop.self_ = &server.thread(0);
        auto& sh = *loop.self_->shards().front();
        auto& store = sh.store();
        auto& shards = loop.self_->shards();
        check(!all || shards.size() >= 4, "separate eviction, grace and MVCC stores");
        auto& quota = all ? shards[1]->store() : store;
        auto& retire = all ? shards[2]->store() : store;
        auto& sweep = *server.fused_drain_budget(0).sweep;
        const bool events = all || mode == "keyless";
        const bool expiry = all || mode == "expiry";
        const bool parked = all || mode == "parked";
        const bool evict = all || mode == "evict";
        check(events || expiry || evict || parked || grace || mode == "destroy", "unknown witness");
        if (grace) {
            for (unsigned i = 0; i < server.nthreads(); ++i)
                server.thread(i).publish_read_local_parked(server.read_local_epoch());
            loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            auto& queue = loop.read_local_impl().deferred;
            check(queue.init(&server, loop.self_), "retirement queue");
            retire.configure_read_local(true, *queue.sink());
        }
        std::vector<std::unique_ptr<Client>> clients;
        if (parked) {
            command_set_local_context(nullptr, loop.self_);
            loop.bind_fused_completion(this, [](void*, Client*) {});
        }
        const std::string big(4096, 'v');
        if (events) sh.set_notify_mask(NOTIFY_TRACKING);
        unsigned serial = 0;
        bool paid = true;
        for (unsigned turn = 0; turn < 2; ++turn) {
            const int64_t now = 1000 + turn * 2;
            for (auto* owner : shards) owner->set_cached_now_ms(now);
            // In the mixed case create the queues after the turn opens.
            std::optional<ExLoop::MaintenanceTurn> grant;
            std::atomic<uint64_t> epoch{0};
            std::atomic<uint32_t> refs{1};
            std::atomic<bool> aborted{false};
            if (all) {
                auto& versions = shards[3]->store();
                const Slice key("mvcc");
                const auto hash = FlatStore::hash_key(key);
                void* slot = nullptr;
                check(versions.atomic_prepare_transaction(key, hash, turn+1, &epoch, &refs,
                      &aborted, nullptr, slot), "version slot");
                auto* value = kvobj_new_string(key, Slice("v"), -1);
                check(value && versions.atomic_admit(key, value), "admit version");
                versions.atomic_install_transaction(hash, key, slot, value);
                server.atomic_commit_batch(1, [&](uint64_t first) { epoch.store(first); });
                sh.bind_notify_pending(&loop.notify_keyless_pending_);
                loop.maxmemory_enabled_ = true;
                grant.emplace(loop, true, false);
            }
            if (evict)
                check(quota.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::AllKeysRandom, 1),
                      "raise quota");
            // One wide operation can create more than one obligation per task.
            const unsigned count = timed ? rounds::width * 3 : rounds::width + 1;
            for (unsigned i = 0; i < count; ++i) {
                const auto key = std::to_string(++serial);
                if (parked) {
                    auto& c = *clients.emplace_back(std::make_unique<Client>(-1));
                    c.set_id(serial);
                    c.set_ifid_thread(0);
                    c.set_wb_slot(loop.self_->assign_wb_slot(&c));
                    auto* op = c.rob().acquire<false>();
                    check(op, "slot");
                    args(*op, {"GET", "absent"});
                    op->shard = sh.id();
                    op->state.store(OpState::Issued);
                    c.rob().publish();
                    loop.park_atomic_task({&c, 0, op->shard, nullptr});
                }
                if (events) {
                    check(notify_record_keyless(sh, NOTIFY_EVICTED, NotifyEventId::Evicted,
                                                Slice(key)), "queued reap");
                }
                if (grace) {
                    const auto hash = FlatStore::hash_key(Slice(key));
                    check(retire.insert(hash, kvobj_new_int(Slice(key), i)) ==
                          FlatStore::InsertResult::Inserted && retire.erase(hash, Slice(key)),
                          "retired string");
                }
                auto put = [&](FlatStore& target, int64_t at) {
                    check(target.insert(FlatStore::hash_key(Slice(key)),
                                        kvobj_new_string(Slice(key), Slice("v"), at)) ==
                          FlatStore::InsertResult::Inserted, "live key");
                };
                if (evict) put(quota, -1);
                if (expiry) put(store, now + 1);
                if (all || mode == "destroy") {
                    const auto key = (all ? "hash-" : "") + std::to_string(serial);
                    check(execute(sh, {"HSET", key.c_str(), "f", big.c_str()}) == ":1\r\n" &&
                          execute(sh, {"DEL", key.c_str()}) == ":1\r\n", "retired hash");
                }
            }
            if (evict) {
                loop.maxmemory_enabled_ = true;
                check(quota.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom, 1),
                      "lower quota below one key");
            }
            if (all) {
                check(loop.live_versions() == 1 && quota.size() == count &&
                      store.expire_count() == count && store.reclaim_due() >= count &&
                      loop.read_local_impl().deferred.size() >= count &&
                      loop.atomic_deferred_.connections() == count &&
                      sh.notify_state_slot()->keyless.size() == count, "all classes armed");
            }
            const auto debt = [&]() -> size_t {
                if (all) return loop.live_versions() + quota.size() + store.expire_count() +
                    store.reclaim_due() + loop.read_local_impl().deferred.size() +
                    loop.atomic_deferred_.connections() + sh.notify_state_slot()->keyless.size();
                if (evict) return quota.size();
                if (grace) return loop.read_local_impl().deferred.size();
                if (parked) return loop.atomic_deferred_.connections();
                if (events) return sh.notify_state_slot()->keyless.size();
                return expiry ? store.expire_count() : store.reclaim_due();
            };
            const auto before = debt();
            check(before >= count, "full population armed");
            if (evict) check(quota.accounted_bytes() > 1, "quota exceeded");
            loop.cached_now_ms_ = now + 2;
            sweep.cost.eligible += parked ? count : 1;
            if (!all) grant.emplace(loop, true, false);
            if (parked) loop.service_atomic_deferred();
            if (!parked || all) {
                // HSET/DEL can also leave versions for the atomic sweep.
                // Isolate the service under test from those independent grants.
                if (timed) {
                    auto& state = grant->state;
                    using M = rounds::Maintenance;
                    state.capture = false;
                    state.limit = rounds::width * rounds::width;
                    std::array<uint32_t, M::Classes> due{};
                    due[expiry ? M::Expire : evict ? M::Evict : M::Destroy] = rounds::width;
                    state.actions.begin(due, rounds::width);
                }
                const auto spent = grant->state.spent;
                const uint64_t start = now_ns();
                tick = start;
                // Two samples per victim/expiry probe, one per reclamation batch.
                auto budget = mode == "destroy" ? 1 : 2 * rounds::width - 1;
                grant->state.left_ns = start - (timed ? budget : 1000000);
                loop.spend_maintenance();
                auto elapsed = grant->state.left_ns - start;
                tick = 0;
                if (timed) {
                    std::printf("short %s elapsed=%lu spent=%lu left=%zu\n", mode.data(), elapsed, grant->state.spent - spent, debt());
                    check(elapsed == budget + 2 && grant->state.spent - spent == rounds::width &&
                          debt() &&
                          (mode == "destroy" || debt() < before),
                          "stop at equality with command time");
                    grant.reset();
                    ++sweep.cost.eligible;
                    grant.emplace(loop, true, false);
                    tick = now_ns();
                    grant->state.left_ns = tick - 1000000;
                    loop.spend_maintenance();
                    tick = 0;
                }
            }
            if (all) {
                std::printf("mixed residual versions=%lu quota=%u expiry=%u destroy=%u "
                            "grace=%u parked=%zu keyless=%zu\n", loop.live_versions(), quota.size(),
                            store.expire_count(), store.reclaim_due(), loop.read_local_impl().deferred.size(),
                            loop.atomic_deferred_.connections(), sh.notify_state_slot()->keyless.size());
                check(!debt(), "all paid before another grant");
                const auto spent = grant->state.spent;
                check(notify_record_keyless(sh, NOTIFY_EVICTED, NotifyEventId::Evicted,
                                            Slice("late")), "suffix");
                ExLoop::MaintenanceTurn nested(loop, true, false);
                loop.spend_maintenance();
                check(grant->state.spent == spent && debt() == 1, "no nested refill");
                check(loop.drain_notify_keyless(loop.self_->sig()) == 1, "suffix retained");
            }
            std::printf("%s turn=%u ready=%zu residual=%zu\n", mode.data(), turn, before, debt());
            paid &= !debt();
        }
        if (parked) {
            // All captured heads must remain resumable.
            if (!loop.atomic_deferred_.empty()) loop.service_atomic_deferred();
            for (auto& c : clients)
                check(c->rob().drain([](Op&) {}) == 1, "one resumed completion");
            command_set_local_context(nullptr, nullptr);
        }
        if (grace) {
            loop.read_local_impl().deferred.drain_ready();
            check(loop.read_local_impl().deferred.empty(), "no pinned retirements");
        }
        if (evict) {
            // A full admission tour must be able to remove every residual key.
            (void)quota.budget_admit(Slice("absent"));
            check(!quota.size(), "all residual victims eligible");
        }
        return paid;
    }
};
}
int main(int argc, char** argv) {
    check(argc == 2 && tomo::command_registry_init(false), "select a witness");
    return !std::make_unique<tomo::FusedDrainTest>()->run(argv[1]);
}
