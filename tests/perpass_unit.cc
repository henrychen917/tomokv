// Production cold-channel empty guards, including a deliberately missing notify.
// No listeners, sleeps or wall-clock arming. Also exercises high producer bits.
#include "src/core/thread.h"
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace tomo;
static void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL perpass: %s\n", why); std::exit(1); }
}
template<class Tag, typename Tag::Type Member> struct Access {
    friend typename Tag::Type member(Tag) { return Member; }
};
struct TaskMask { using Type = NotifyMask ThreadCtx::*; friend Type member(TaskMask); };
struct ClientMask { using Type = NotifyMask ThreadCtx::*; friend Type member(ClientMask); };
struct ReleaseMask { using Type = NotifyMask ThreadCtx::*; friend Type member(ReleaseMask); };
struct TransferMask { using Type = NotifyMask ThreadCtx::*; friend Type member(TransferMask); };
template struct Access<TaskMask, &ThreadCtx::task_notify_>;
template struct Access<ClientMask, &ThreadCtx::client_notify_>;
template struct Access<ReleaseMask, &ThreadCtx::release_notify_>;
template struct Access<TransferMask, &ThreadCtx::transfer_notify_>;
int main() {
    static_assert(sizeof(ThreadCtx) == 1408);
    auto ctx = std::make_unique<ThreadCtx>();
    ctx->init(0, Role::Ex, 128, 0, 0);
    check(ctx->init_task_inbox_local_fused(), "inbox initialization");
    check(ctx->wb_slot_words() == 0, "empty ready-slot cache");
    for (unsigned i = 0; i < ReadyMask::kSlots; ++i) {
        check(ctx->assign_wb_slot(nullptr) == i && ctx->wb_slot_words() == (i + 64) / 64,
              "ready-slot cache follows table growth");
    }
    check(ctx->assign_wb_slot(nullptr) == ThreadCtx::kNoWbSlot, "ready-slot overflow unchanged");
    ctx->release_wb_slot(73);
    check(ctx->assign_wb_slot(nullptr) == 73 && ctx->wb_slot_words() == ReadyMask::kWords,
          "ready-slot reuse preserves high-water word count");
    Ring ring; LoopSignals signals;
    auto client = reinterpret_cast<Client*>(uintptr_t{0x1234});
    auto c = [&](Client* value) { check(value == client, "client payload"); };
    auto r = [&](const BorrowRelease& value) { check(value.shard == 7, "release payload"); };
    auto t = [&](const ClientTransfer& value) { check(value.source == 73, "transfer payload"); };
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < kInboxSlots; ++i) {
            check(ctx->post_client(73, client, ring, signals), "client post");
            check(ctx->post_release(73, {7, nullptr}, ring, signals), "release post");
            check(ctx->post_client_transfer(73, {client, nullptr, nullptr, 73}, ring, signals), "transfer post");
        }
        check(!ctx->post_client(73, client, ring, signals), "full client lane");
        check(!ctx->post_release(73, {7, nullptr}, ring, signals), "full release lane");
        check(!ctx->post_client_transfer(73, {}, ring, signals), "full transfer lane");
        if (!round) {
            check(ctx->post_task_quiet(1, {nullptr, 17, -1, nullptr}, signals) &&
                  ctx->post_task_quiet(73, {nullptr, 18, -1, nullptr}, signals), "quiet task window");
            check(ctx->sample_depth(1000), "first depth beat");
            check(ctx->sig().depth_sum == 3 * kInboxSlots + 2 && ctx->sig().depth_samples == 1,
                  "sample includes every family and quiet task lane");
            check(!ctx->sample_depth(1099) && ctx->sig().depth_samples == 1,
                  "100us cadence is unchanged");
            check(ctx->drain_tasks([](const Task&) {}) == 2, "one beat repairs both mask words");
        }
        if (round != 1) {
            check(((*ctx).*member(ClientMask{})).take(1) == (1ull << 9), "lost client bit window");
            check(((*ctx).*member(ReleaseMask{})).take(1) == (1ull << 9), "lost release bit window");
            check(((*ctx).*member(TransferMask{})).take(1) == (1ull << 9), "lost transfer bit window");
            check(ctx->any_io_inbound() && ctx->any_ex_inbound() && ctx->any_fused_inbound() &&
                  ctx->long_yield_inbound_ready(), "actual cold depths survive missing masks");
            check(ctx->drain_clients_unmasked(c) == kInboxSlots, "recover all clients without notify");
            check(ctx->drain_releases_unmasked(r) == kInboxSlots, "recover all releases without notify");
            check(ctx->drain_client_transfers_unmasked(t) == kInboxSlots, "recover all transfers without notify");
        } else {
            check(ctx->drain_clients(c) == kInboxSlots, "masked clients");
            check(ctx->drain_releases(r) == kInboxSlots, "masked releases");
            check(ctx->drain_client_transfers(t) == kInboxSlots, "masked transfers");
        }
        check(!ctx->drain_clients_unmasked(c) && !ctx->drain_releases_unmasked(r) &&
              !ctx->drain_client_transfers_unmasked(t), "all retired counts return to zero");
        check(!ctx->any_fused_inbound(), "no stale mask busy-spin after drain");
    }
    check(ctx->sample_depth(1100) && ctx->sig().depth_sum == 3 * kInboxSlots + 2 &&
          ctx->sig().depth_samples == 2, "empty beat retains sum and advances sample count");
    check(ctx->post_task(73, {nullptr, 19, -1, nullptr}, ring, signals), "notified task before audit");
    check(ctx->drain_tasks_unmasked([&](const Task&) {
        check(ctx->post_task(1, {nullptr, 20, -1, nullptr}, ring, signals), "publication during audit");
    }) == 1, "audit captures initial lane");
    auto& task_mask = (*ctx).*member(TaskMask{});
    check(task_mask.peek(1) == 0 && task_mask.peek(0) == 2,
          "audit clears old bits and retains a new earlier-lane publication");
    check(ctx->drain_tasks([](const Task& t) { check(t.op_id == 20, "racing task identity"); }) == 1,
          "next masked turn consumes the racing task");
    constexpr unsigned total = 100000;
    std::thread producer([&] {
        LoopSignals sig; Ring own;
        for (unsigned i = 0; i < total; ++i)
            while (!ctx->post_release(73, {7, nullptr}, own, sig)) std::this_thread::yield();
    });
    unsigned got = 0;
    while (got != total) got += ctx->drain_releases_unmasked(r);
    producer.join();
    check(!ctx->drain_releases(r) && !ctx->drain_releases_unmasked(r), "racing drain retires exactly once");
    std::puts("PASS perpass cold channels: full/refused/reuse, masked/lost-notify, high bit, 100000 racing releases");
}
