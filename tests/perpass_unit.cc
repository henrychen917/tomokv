// Production cold-channel empty guards, including a deliberately missing notify.
// No listeners, sleeps or wall-clock arming. Also exercises high producer bits.
#include "src/core/thread.h"
#include "tests/post_from.h"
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
struct SampleDue { using Type = uint64_t ThreadCtx::*; friend Type member(SampleDue); };
template struct Access<TaskMask, &ThreadCtx::task_notify_>;
template struct Access<ClientMask, &ThreadCtx::client_notify_>;
template struct Access<ReleaseMask, &ThreadCtx::release_notify_>;
template struct Access<TransferMask, &ThreadCtx::transfer_notify_>;
template struct Access<SampleDue, &ThreadCtx::depth_sample_next_us_>;
int main() {
    static_assert(sizeof(ThreadCtx) == 1408);
    auto ctx = std::make_unique<ThreadCtx>();
    ctx->init(0, Role::Ifid, 128, 0);
    ctx->bind_fused_executor_hooks(ctx.get(), nullptr, nullptr);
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
            check(post_from<Door::Client>(*ctx, 73, client, ring, signals), "client post");
            check(post_from<Door::Release>(*ctx, 73, {7, nullptr}, ring, signals), "release post");
            check(ctx->post_client_transfer(73, {client, nullptr, nullptr, 73}, ring, signals), "transfer post");
        }
        check(!post_from<Door::Client>(*ctx, 73, client, ring, signals), "full client lane");
        check(!post_from<Door::Release>(*ctx, 73, {7, nullptr}, ring, signals), "full release lane");
        check(!ctx->post_client_transfer(73, {}, ring, signals), "full transfer lane");
        if (!round) {
            ctx->sig().configure_age_sampling(1);
            signals.configure_age_sampling(1);
            signals.cached_now_us = 920;
            check(ctx->post_task_quiet(1, {nullptr, 17, -1, nullptr}, signals) &&
                  ctx->post_task_quiet(73, {nullptr, 18, -1, nullptr}, signals), "quiet task window");
            signals.configure_age_sampling(0);
            check(ctx->sample_depth(1000), "first depth beat");
            check(ctx->sig().depth_sum == 3 * kInboxSlots + 2 && ctx->sig().depth_samples == 1,
                  "sample includes every family and quiet task lane");
            check(ctx->sig().oldest_age_us == 80 && ctx->sig().oldest_age_samples == 1,
                  "nonempty lanes supply an age sample");
            check(!ctx->sample_depth(1099) && ctx->sig().cached_now_us == 1099 &&
                  ctx->sig().depth_samples == 1,
                  "between beats refresh the clock without sampling");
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
    // Draining the two tasks also observes their age. Preserve the value
    // after those observations until the first scan of the now empty inbox.
    const auto age = ctx->sig().oldest_age_us;
    const auto ages = ctx->sig().oldest_age_samples;
    // Exercise the actual measured boundary even if the first scan was preempted.
    const auto due = (*ctx).*member(SampleDue{});
    check(due >= 1100 && !ctx->sample_depth(due - 1) && ctx->sig().cached_now_us == due - 1 &&
          ctx->sig().depth_samples == 1 && age && ctx->sig().oldest_age_us == age &&
          ctx->sig().oldest_age_samples == ages &&
          (*ctx).*member(SampleDue{}) == due, "early pass updates time alone, without postponing the scan");
    check(ctx->sample_depth(due) && ctx->sig().depth_sum == 3 * kInboxSlots + 2 &&
          ctx->sig().depth_samples == 2, "empty beat retains sum and advances sample count");
    check(!ctx->sample_depth(due) && ctx->sig().depth_samples == 2 &&
          (*ctx).*member(SampleDue{}) >= due + 100, "only the first pass at the deadline can scan");
    check(!ctx->sig().oldest_age_us && ctx->sig().oldest_age_samples == ages,
          "empty lanes clear the gauge without resampling retired timestamps");
    check(ctx->post_task(73, {nullptr, 19, -1, nullptr}, ring, signals), "notified task before audit");
    check(ctx->drain_tasks_unmasked([&](const Task&) {
        check(ctx->post_task(1, {nullptr, 20, -1, nullptr}, ring, signals), "publication during audit");
    }) == 1, "audit captures initial lane");
    auto& task_mask = (*ctx).*member(TaskMask{});
    check(task_mask.peek(1) == 0 && task_mask.peek(0) == 2,
          "audit clears old bits and retains a new earlier-lane publication");
    check(ctx->drain_tasks([](const Task& t) { check(t.op_id == 20, "racing task identity"); }) == 1,
          "next masked turn consumes the racing task");
    // Capacity refusal leaves the sampling countdown unchanged.
    // Inspect the published slots before drain_tasks clears their stamps.
    const auto capacity = ctx->task_line().capacity(73);
    signals.cached_now_us = (uint64_t{1} << 32) + 17;
    for (unsigned rate : {0u, 3u}) {
        check(capacity >= rate, "lane spans the sampling period");
        signals.configure_age_sampling(rate);
        for (unsigned i = 0; i < capacity; ++i) {
            check(ctx->post_task_quiet(73, {client, i, 7, nullptr}, signals), "fill quiet lane");
            const Task& item = ctx->task_line().peek(73, i);
            const auto stamp = rate && (i + 1) % rate == 0 ? signals.cached_now_us : 0;
            check(item.enqueue_us() == stamp && item.client == client && item.op_id == i &&
                      item.shard == 7 && !item.scatter, "quiet payload and age cadence");
        }
        const auto remaining = signals.age_sample_countdown;
        check(!ctx->post_task_quiet(73, {}, signals) && signals.age_sample_countdown == remaining,
              "no sample for a refused post");
        check(ctx->drain_tasks_unmasked([](const Task&) {}) == capacity, "every quiet post drained");
    }
    constexpr unsigned total = 100000;
    std::thread producer([&] {
        LoopSignals sig; Ring own;
        for (unsigned i = 0; i < total; ++i)
            while (!post_from<Door::Release>(*ctx, 73, {7, nullptr}, own, sig)) std::this_thread::yield();
    });
    unsigned got = 0;
    while (got != total) got += ctx->drain_releases_unmasked(r);
    producer.join();
    check(!ctx->drain_releases(r) && !ctx->drain_releases_unmasked(r), "racing drain retires exactly once");
    std::puts("PASS perpass cold channels: full/refused/reuse, masked/lost-notify, high bit, 100000 racing releases");
}
