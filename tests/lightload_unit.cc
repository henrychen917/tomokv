// Deterministic scheduling components, real SPSC lanes and eventfd wake transport.
// No sockets, worker threads, clock sampling, waits or server startup.
#include "src/core/thread.h"
#include "src/core/step_wait.h"
#include "tests/post_from.h"
#include <cstdio>
#include <cstdlib>

using namespace tomo;
static void require(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "FAIL lightload: %s\n", message);
        std::exit(1);
    }
}
static void schedule(bool fused) {
    ThreadCtx io, owner;
    io.init(0, Role::Ifid, 2, 0);
    owner.init(1, Role::Ifid, 2, 0);
    require(io.init_task_inbox_local_fused() && owner.init_task_inbox_local_fused(), "lanes");
    Ring io_ring, owner_ring;
    require(io_ring.init(8) && owner_ring.init(8), "eventfd mailboxes");
    io.set_ring(&io_ring);
    owner.set_ring(&owner_ring);
    AwakeSpell spell;
    spell.cost = 5000;
    require(!spell.begin(1, 0, 0) && !spell.until, "nobody waits here: sleep after the first empty pass");
    // S4 arms the recheck on the first empty rotation.
    owner.arm_blocked();
    require(!owner.any_ex_inbound(), "owner idle at park boundary");
    io.arm_blocked();
    Task task{nullptr, 193, 7, nullptr};
    require(owner.post_task_quiet(0, task, io.sig()), "arrival");
    owner.flush_task_notify(0, io_ring, io.sig());
    owner.flush_task_notify(0, io_ring, io.sig());
    require(io.sig().wakes_sent == 1, "one owner wake, repeated flush coalesced");
    require(owner.any_ex_inbound(), "post-arm recheck sees arrival");
    unsigned wake = owner_ring.for_each_cqe([](io_uring_cqe* cqe) {
        require(ur_kind(cqe->user_data) == UrKind::Wake, "owner wake tag");
    });
    require(wake == 1, "one received owner wake");
    require(owner.since_rung() != 0, "the sleeper sees when its message was sent");
    owner.clear_blocked();
    unsigned tasks = 0;
    require(owner.drain_tasks([&](const Task& got) {
        require(got.op_id == 193, "task identity");
        ++tasks;
    }) == 1 && tasks == 1, "one task drained");
    require(io.ready().set(0), "completion edge");
    send_wake(owner_ring, owner.sig(), io.ring());
    require(owner.sig().wakes_sent == 1, "one reply wake");
    require(io_ring.for_each_cqe([](io_uring_cqe*) {}) == 1, "one received reply wake");
    io.clear_blocked();
    io.ready().take(0);
    // Awake consumers owe no wake, even when a fresh task mask edge is raised.
    require(owner.post_task(0, task, io_ring, io.sig()), "awake arrival");
    require(io.sig().wakes_sent == 1, "awake owner not woken");
    require(owner.drain_tasks([](const Task&) {}) == 1, "awake task drained");
    // All cold channel families share the same parked worker, and a quiet task
    // published before its delayed notify remains visible to the full recheck.
    owner.arm_blocked();
    require(owner.since_rung() == 0, "the message of an earlier sleep does not count");
    require(owner.post_task_quiet(0, task, io.sig()), "quiet arrival before notify");
    require(owner.any_ex_inbound(), "unnotified task survives the park recheck");
    require(owner.drain_tasks_unmasked([](const Task&) {}) == 1, "independent task audit");
    owner.flush_task_notify(0, io_ring, io.sig());
    require(post_from<Door::Release>(owner, 0, {7, nullptr}, io_ring, io.sig()), "parked release arrival");
    require(post_from<Door::Client>(owner, 0, nullptr, io_ring, io.sig()), "parked client arrival");
    require(owner.post_client_transfer(0, {}, io_ring, io.sig()), "parked transfer arrival");
    require(io.sig().wakes_sent == 5, "one edge wake per inbound family");
    require(owner_ring.for_each_cqe([](io_uring_cqe*) {}) == 4, "all family wake tags received");
    owner.clear_blocked();
    require(!owner.drain_tasks([](const Task&) {}) &&
            owner.drain_releases([](const BorrowRelease&) {}) == 1 &&
            owner.drain_clients([](Client*) {}) == 1 &&
            owner.drain_client_transfers([](const ClientTransfer&) {}) == 1,
            "drain all family arrivals and the stale quiet-task hint");
    require(!spell.begin(2, 0, 0), "the next time without work");
    std::printf("PASS lightload %s: sleeps after the first empty pass, 6 remote wakes\n", fused ? "1s" : "2s");
}
int main() {
    g_ring_epoll_mode = true;  // Explicitly test the production eventfd transport.
    for (bool fused : {false, true})
        schedule(fused);
}
