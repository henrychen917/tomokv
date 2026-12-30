// Stats rows from e6b94823b749 au13wrap. Always require corrected values.
// R0 retires the split sampling producer. Retain the forced helper case.
#include "src/core/server.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include "src/core/weighted_lb.h"
#include "src/core/wb_rule.h"
#include "src/net/resp.h"
#include "src/cmd/command.h"
#include "src/cmd/slowlog.h"
#include "src/core/lbsignals.h"
#include "src/core/shard.h"
#include "src/core/signal.h"
#include "src/exec/masked_queue.h"
#include "src/net/conn.h"
#include "src/store/flatstore.h"
namespace {
using namespace tomo;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "line %d failed %s\n", __LINE__, #expr); std::exit(2); \
} } while (false)

std::string run(Shard& sh, std::initializer_list<const char*> args) {
    Op op;
    for (const char* arg : args) CHECK(op.push_arg(Slice(arg, std::strlen(arg))));
    op.spec = command_lookup(op.cmd_name());
    CHECK(op.spec && op.spec->handler);
    op.hash = FlatStore::hash_key(op.key());
    op.spec->handler(sh, op);
    CHECK(!op.reply.empty());
    return {op.reply.data(), op.reply.size()};
}


int deviations;
void evidence(const char* id, bool baseline, bool fixed) {
    CHECK(baseline != fixed);
    std::printf("%s %s\n", id, fixed ? "PASS" : "FAIL");
    deviations += !fixed;
}

void rollups() {
    LbRoleRollup r{};
    // Eight threads, each reporting 2^60 busy and 2^60 idle nanoseconds.
    // No individual or per-component total has overflowed.
    r.busy_ns = r.idle_ns = uint64_t{1} << 63;
    const double fraction = r.busy_frac();
    evidence("W01", fraction == 0, fraction == 0.5);

    MaskedSpscArray<unsigned, 2> q;
    CHECK(q.init_local_fused<256>(2));
    for (unsigned i = 0; i < 256; ++i) CHECK(q.push(0, i));
    CHECK(q.depth(0) == 256 && q.depth(1) == 0);
    // Every observation has had precisely one of two equal lanes full.
    auto& p = q.lanes_[0].producer;
    p.lane_full_events = (uint64_t{1} << 55) - 1;
    p.arena_capacity_at_lane_full_sum = p.lane_full_events * 512;
    p.arena_occupancy_at_lane_full_sum = p.lane_full_events * 256;
    CHECK(q.diagnostics().arena_occupancy_at_lane_full() == 0.5);
    CHECK(!q.push(0, 1));
    const auto boundary = q.diagnostics();
    CHECK(boundary.lane_full_events == (uint64_t{1} << 55));
    CHECK(!q.push(0, 1));
    const double after = q.diagnostics().arena_occupancy_at_lane_full();
    evidence("W02", boundary.arena_occupancy_at_lane_full() == 0 && after > 1,
             boundary.arena_occupancy_at_lane_full() == 0.5 && after == 0.5);
}

void held_reply_time() {
    // Two IO rows have a constant held-prefix population. Equal populations
    // mean the per-IO and elapsed-weighted aggregate means must all agree.
    wblat::Thread rows[2]{};
    constexpr uint64_t population = 1u << 15;
    constexpr uint64_t half = uint64_t{1} << 48;
    static_assert(half * population == (uint64_t{1} << 63));
    auto report = [&](uint64_t elapsed) {
        for (auto& row : rows) {
            row.held_replies = population;
            row.pass(1 + elapsed);
            row.publish();
        }
        std::string text;
        wblat::info(text, rows, 2);
        return text;
    };
    auto has = [](const std::string& text, const char* stem, unsigned count) {
        return text.find(std::string(stem) + "replies_held_time_weighted:" +
                         std::to_string(count) + ".000000\r\n") != std::string::npos;
    };
    report(0);
    CHECK(has(report(half / 2), "wb_", population));
    const auto aggregate = report(half);
    CHECK(has(aggregate, "wb_thread_0_", population));
    CHECK(has(aggregate, "wb_thread_1_", population));
    const auto single = report(2 * half);
    evidence("W13", has(aggregate, "wb_", 0) && has(single, "wb_thread_0_", 0) &&
                       has(single, "wb_thread_1_", 0) && has(single, "wb_", 0),
             has(aggregate, "wb_", population) && has(single, "wb_thread_0_", population) &&
                       has(single, "wb_thread_1_", population) && has(single, "wb_", population));
}

void latency(Shard& shard) {
    const SlowlogArm arm{.slowlog_us = -1, .latency_ms = 1};
    const Op op;
    auto sample = [&](uint64_t ms) {
        slowlog_record(0, 0, op, ms * 1000000, 123000, arm, true, 0);
    };
    auto graph = [&] {
        const auto result = run(shard, {"LATENCY", "GRAPH", "command"});
        CHECK(result.find("command - high") != std::string::npos);
        return std::count(result.begin(), result.end(), '#');
    };
    auto reset = [&] { CHECK(run(shard, {"LATENCY", "RESET"}) == ":1\r\n"); };
    sample((1u << 29) - 1);
    CHECK(graph() == 8);
    reset();
    sample(1u << 29);
    auto bars = graph();
    evidence("W03", bars == 0, bars == 8);
    reset();
    sample(uint64_t{1} << 32);
    auto history = run(shard, {"LATENCY", "HISTORY", "command"});
    const std::string prefix = "*1\r\n*2\r\n:123\r\n:";
    evidence("W04", history == prefix + "0\r\n", history == prefix + "4294967296\r\n");
    reset();
}

void low_words(Shard& shard) {
    pull::Account account(2, 1);
    account.slice(0, UINT32_MAX - 3);
    auto before = account.data().shards[0].exact;
    CHECK(before == UINT32_MAX - 3);
    account.slice(0, 11);
    CHECK(account.data().shards[0].exact - before == 11);

    LoopSignals signals{};
    signals.configure_age_sampling(1);
    constexpr uint64_t turn = uint64_t{1} << 32;
    signals.cached_now_us = turn - 2;
    const uint32_t stamp = signals.next_age_stamp();
    CHECK(stamp == UINT32_MAX - 1);
    signals.cached_now_us = turn;
    CHECK(signals.next_age_stamp() == 0);
    uint64_t age = 0;
    CHECK(signals.sampled_age(stamp, age) && age == 2);
    signals.cached_now_us = stamp + turn / 2 - 1;
    CHECK(signals.sampled_age(stamp, age) && age == kLbAgeSaneMaxUs);
    ++signals.cached_now_us;
    CHECK(!signals.sampled_age(stamp, age));
    signals.cached_now_us = stamp + turn + 5;
    const bool visible = signals.sampled_age(stamp, age);
    evidence("W09", visible && age == 5, !visible || age == kLbAgeSaneMaxUs);

    // The queue and the owner reuse the low word, but never the same copy.
    Task queued{nullptr, 1, ~int32_t{2}, nullptr};
    queued.stamp(signals.next_age_stamp());
    CHECK(queued.enqueue_us() == signals.cached_now_us && queued.shard == -3);
    Task owner = queued;
    owner.consumed();
    CHECK(!owner.enqueue_us() && !owner.cost_resumed());
    owner.mark_cost_started();
    CHECK(owner.cost_resumed() && queued.enqueue_us() == signals.cached_now_us);
    owner.stamp(0);
    CHECK(!owner.cost_resumed() && !owner.enqueue_us());

    // C3 records exact service per shard in place of weighted samples.
    const uint64_t expected = turn + 17;
    account.slice(1, turn - 1);
    account.slice(1, 18);
    const auto delta = account.data().shards[1].exact;
    evidence("W10", delta == expected - turn, delta == expected);
}
}  // namespace

int main() {
    CHECK(LoopSignals{}.age_sample_rate == 0);
    CHECK(command_registry_init(false));
    Shard sh;
    sh.init_private(nullptr, 0, {}, {});
    rollups();
    held_reply_time();
    latency(sh);
    low_words(sh);
    return deviations != 0;
}
