// Deterministic worker shares and barrier doorbells on real rings, without listeners.
#include "tests/fixed_window.h"
#include <barrier>
#include <thread>
#include "src/core/io_loop.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sched.h>

using namespace tomo;
namespace tomo {
struct CoreConcurrencyTest {
    static void need(bool yes, const char* why) {
        if (!yes) {
            std::fprintf(stderr, "FAIL: %s\n", why);
            std::exit(1);
        }
    }
    // Wakes delivered to `ring`: run its deferred task work, then count the Wake tags.
    static unsigned wakes(Ring& ring) {
        ring.submit_and_reap();
        unsigned n = 0;
        ring.for_each_cqe([&](io_uring_cqe* cqe) {
            if (ur_kind(cqe->user_data) == UrKind::Wake) ++n;
        });
        return n;
    }
    static void run(bool epoll) {
        g_ring_epoll_mode = epoll;
        Server server;
        cpu_set_t mask;
        CPU_ZERO(&mask);
        need(sched_getaffinity(0, sizeof(mask), &mask) == 0, "affinity");
        std::string domain;
        unsigned count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; cpu++)
            if (CPU_ISSET(cpu, &mask)) {
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
        need(count == 8 && server.topo_.declare(domain.c_str()), "eight CPUs in the affinity mask");
        need(server.placement_.build_fused(server.topo_, nullptr), "fused placement");
        need(server.placement_.total_threads() == 8, "runtime roles");
        Config cfg;
        cfg.databases = TOMO_SINGLE_DATABASE ? 1 : 16;
        cfg.shards = 1;
        cfg.atomic = 1;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.read_local = 0;
        cfg.save.clear();
        cfg.latency_monitor_threshold = 0;
        if (epoll) cfg.net_io = NetIoEngine::Epoll;
        need(server.init(cfg), "server init");
        for (unsigned tid = 0; tid < 8; tid++)
            need(server.thread(tid).init_task_inbox_local_fused(), "inbox");
        Ring rings[3];
        for (unsigned i = 0; i < 3; i++) {
            need(rings[i].init(64), "ring init");
            server.thread(i).set_ring(&rings[i]);
        }
        fixed_window(server);
        auto bits = [&] { return server.atomic_credit_waiters_.load(); };
        // Hold every worker full simultaneously. Each can finish its current visit,
        // must refuse a fresh one, and returns exactly its own two receipts.
        std::barrier phase(8);
        std::vector<std::thread> workers;
        for (unsigned i = 0; i < 8; ++i)
            workers.emplace_back([&, i] {
                auto& local = server.thread(i).atomic_admission_state();
                const uint32_t limit = server.window_climb().limit;
                for (unsigned round = 0; round < 128; ++round) {
                    uint64_t a, b, rejected;
                    local.visit = atomic_window::Visit::Fresh;
                    need(server.atomic_try_admit(i, a, limit + 1 + i) && a == limit + 1 + i,
                         "idle worker admits a wider group");
                    phase.arrive_and_wait();
                    need(server.atomic_try_admit(i, b, 2 + i) && b == 2 + i && local.keys == a + b,
                         "same visit admits the suffix");
                    local.visit = atomic_window::Visit::Fresh;
                    need(!server.atomic_try_admit(i, rejected, 1) && !rejected,
                         "fresh visit respects the limit");
                    server.atomic_retire_group(i, a);
                    need(local.keys == b && local.active == 1 && server.atomic_window_room(i),
                         "out-of-order return reopens this window");
                    server.atomic_retire_group(i, b);
                    need(!local.active && !local.keys, "no stranded keys");
                    local.visit = atomic_window::Visit::None;
                }
            });
        for (auto& worker : workers) worker.join();
        need(!server.atomic_inflight(), "balanced global activity");
        // The IO park path: arm_blocked(), then publish and re-check (true: room, do not wait).
        auto park = [&](unsigned io) {
            server.thread(io).arm_blocked();
            return server.atomic_credit_wait_arm(io);
        };
        auto wake_up = [&](unsigned io) { server.thread(io).clear_blocked(); };
        for (bool awake : {false, true}) {
            server.set_snapshot_atomic_barrier(true);
            need(!park(1) && !park(2) && bits() == 6, "barrier waiters published");
            if (awake) wake_up(1);
            server.set_snapshot_atomic_barrier(false);
            server.atomic_ring_credit_waiters(0, &rings[0]);
            rings[0].submit_and_reap();
            (void)wakes(rings[0]);
            need(wakes(rings[1]) == unsigned(!awake) && wakes(rings[2]) == 1 && !bits(),
                 "barrier release rings each parked waiter once");
            wake_up(1);
            wake_up(2);
            need(park(1) && !bits(), "release before publication prevents park");
            wake_up(1);
        }
        // A worker with no local completions is asleep behind a full window.
        // The limit goes up on another worker, with the barrier still up.
        using atomic_window::Wait;
        auto& line = server.thread(1).atomic_admission_state().queued;
        auto& climb = server.window_climb();
        climb.limit = 1;
        server.set_snapshot_atomic_barrier(true);
        uint64_t read;
        need(server.atomic_try_admit(1, read, 1, false, true), "read ignores barrier");
        line.change(Wait::None, Wait::Group);
        line.change(Wait::None, Wait::Read);
        need(!park(1) && bits() == 2, "park with a read behind a barred group");
        server.thread(0).window_patience().took_ns = 1;
        climb.held_back(1, 1);
        server.window_turn(1, 0);
        rings[0].submit_and_reap();
        (void)wakes(rings[0]);
        need(climb.limit > 1 && !bits() && wakes(rings[1]) == 1,
             "limit rise rings the reader through the barrier");
        wake_up(1);
        need(park(1) && !bits(), "rise before subscription prevents park");
        wake_up(1);
        line.change(Wait::Read, Wait::None);
        need(!server.atomic_line_ready(1), "remaining group still barred");
        line.change(Wait::Group, Wait::None);
        server.atomic_retire_group(1, read);
        server.set_snapshot_atomic_barrier(false);
        // W5 changes room on exactly one worker. Use two real subscribers so
        // that ringing everyone or consuming either subscription is observable.
        climb.limit = 1;
        uint64_t one, two;
        need(server.atomic_try_admit(1, one, 2, true) &&
                 server.atomic_try_admit(2, two, 3, true), "fill two independent windows");
        line.change(Wait::None, Wait::Group);
        auto& other = server.thread(2).atomic_admission_state().queued;
        other.change(Wait::None, Wait::Group);
        need(!park(1) && !park(2) && bits() == 6, "two workers need room");
        atomic_window::ReturnedRoom mark;
        server.atomic_return_room(1, one, mark, 0);
        rings[0].submit_and_reap();
        (void)wakes(rings[0]);
        need(wakes(rings[1]) == 1 && !wakes(rings[2]) && bits() == 6 &&
                 server.atomic_line_ready(1) && !server.atomic_line_ready(2),
             "the first refusal wakes just the admitter");
        wake_up(1);
        need(park(1), "a return before subscription prevents sleep");
        wake_up(1);
        server.atomic_return_room(1, one, mark, 0);
        server.atomic_reclaim_room(1, one, mark);
        need(!server.atomic_window_room(1), "one reclaim balances both refusals");
        wake_up(2);
        line.change(Wait::Group, Wait::None);
        other.change(Wait::Group, Wait::None);
        server.atomic_retire_group(1, one);
        server.atomic_retire_group(2, two);
        server.atomic_credit_doorbell(0);
        rings[0].submit_and_reap();
        (void)wakes(rings[0]);
        need(!bits() && !wakes(rings[1]) && !wakes(rings[2]) && !server.atomic_inflight(),
             "no wake or receipt leaked");
        for (unsigned i = 0; i < 3; i++) server.thread(i).set_ring(nullptr);
        std::printf("PASS atomwake (%s): independent shares, receipts, barrier clear, limit rise\n",
                    epoll ? "epoll" : "uring");
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    if (argc != 2 || (std::strcmp(argv[1], "uring") && std::strcmp(argv[1], "epoll"))) {
        std::fprintf(stderr, "usage: %s uring|epoll\n", argv[0]);
        return 2;
    }
    if (!command_registry_init(false)) return 3;
    CoreConcurrencyTest::run(std::strcmp(argv[1], "epoll") == 0);
    return 0;
}
