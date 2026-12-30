// Park and slow-start in either order on real CQ rings or eventfd mailboxes.
// No listeners, worker loops, traffic, timing assumptions or park timeouts.
#include "src/core/io_loop.h"
#include <array>
#include <optional>

namespace tomo {
struct CoreConcurrencyTest {
    static void check(bool ok, const char* message) {
        if (ok) return;
        std::fprintf(stderr, "FAIL slow wait: %s\n", message);
        std::exit(1);
    }

    static unsigned received(Ring& ring) {
        if (ring.wake_fd() >= 0) ring.drain_wake_fd();
        // One DEFER_TASKRUN enter can deliver just a prefix of a burst.
        // Drain to the first empty poll, with no more producers running.
        unsigned total = 0;
        do {
            check(ring.submit_and_reap() >= 0, "reap");
            unsigned count = ring.for_each_cqe([](io_uring_cqe* cqe) {
                check(ur_kind(cqe->user_data) == UrKind::Wake && cqe->res == 0, "successful wake");
            });
            if (!count) return total;
            total += count;
        } while (total <= n);
        check(false, "unexpected extra wakes");
        return total;
    }

    static constexpr unsigned n = 128, hot = 64;
    Server server;
    Ring quiet, low, high, completion;
    std::array<std::optional<wblat::SlowWait>, n> parks;
    std::array<IdleStats, n> idle;
    wblat::Thread* rows = nullptr;

    CoreConcurrencyTest() {
        for (Ring* sink : {&quiet, &low, &high, &completion}) check(sink->init(256), "ring");
        server.wblat_threads_ = std::make_unique<wblat::Thread[]>(n);
        rows = server.wb_group_thread(0);
        for (unsigned i = 0; i < n; ++i) {
            rows[i].threads = rows;
            rows[i].nthreads = n;
            rows[i].notify = [](void*, Client*) { check(false, "unexpected subscription"); };
            auto& ctx = *server.threads_.emplace_back(std::make_unique<ThreadCtx>());
            ctx.init(i, Role::Ifid, n, 0);
            ctx.set_ring(&quiet);
        }
    }

    void park(unsigned io) {
        check(!parks[io], "single active park");
        server.thread(io).arm_blocked();
        parks[io].emplace(rows + io, idle[io], io);
    }
    void resume(unsigned io) {
        check(parks[io].has_value(), "withdraw an armed park");
        server.thread(io).clear_blocked();
        parks[io].reset();
    }

    // Use real group formation and policy decisions, including a missing first
    // result (dormant with no ready prefix) and an unfinished heavy suffix.
    void hash_group() {
        auto& row = rows[1];
        wblat::Binding bind(&row);
        Client c(-1);
        c.set_wb_slot(0);
        row.attach(c, 1);
        auto* spec = command_lookup(Slice("HGETALL"));
        check(spec && spec->wb_class() == wblat::Read, "HGETALL starts as an ordinary read");
        {
            wblat::GroupScope group(c, true);
            for (unsigned i = 0; i < 16; ++i) {
                auto* op = c.rob().acquire<false>();
                check(op, "hash group slot");
                wblat::prepare(*op);
                wblat::command(*op, *spec);
                wblat::route_first(*op, hot);
                check(op->wb_class == wblat::Heavy, "cold owner predicts late HGETALL");
                c.rob().publish();
                op->state.store(OpState::Issued);
            }
        }
        row.begin_visit(c);
        check(wb_rule::defer(c), "first reply missing");
        row.end_visit(c);
        row.hold(c);
        check(c.wb_dormant() && !(row.watched[0] | row.watched[1]), "no prefix to release");
        park(1);
        check(!rows[0].routes.waiting_ios[0].load(), "empty prefix never subscribes");
        resume(1);
        row.wake(c);
        c.rob().at(0).state.store(OpState::Done);
        row.begin_visit(c);
        check(!wb_rule::defer(c) && wblat::send_end == 1 &&
              wblat::partial_reason == 1, "heavy suffix already releases one reply");
        row.end_visit(c);
        row.detach(c);
    }

    template<bool Fused>
    void exercise() {
        auto loop = std::make_unique<ExLoop>();
        loop->srv_ = &server;
        loop->self_ = &server.thread(hot);
        auto& sender = *loop->self_;
        check(loop->ring_.init(256), "owner ring");
        // All idle peers share one counting sink. Reproduce the old scan
        // before testing the new one so an unarmed ring fails the fixture.
        for (unsigned workers : {16u, 32u, 48u, 64u, 128u}) {
            unsigned armed = 0;
            for (unsigned i = 0; armed < workers - 1; ++i) {
                if (i == hot) continue;
                park(i);
                ++armed;
                send_wake(loop->ring_, sender.sig(), server.thread(i).ring());
            }
            check(received(loop->ring_) == (g_ring_epoll_mode ? 0 : workers - 1) &&
                  received(quiet) == workers - 1, "broadcast control reaches every parked peer");
            const auto before = sender.sig().wakes_sent;
            {
                auto scope = loop->wb_slow_scope(true);
                check(rows[hot].slow.running.load() && received(quiet) == 0 &&
                      sender.sig().wakes_sent == before, "no unrelated slow starts");
            }
            for (unsigned i = 0; i < n; ++i) if (parks[i]) resume(i);
        }

        // Worst case: all other workers really do have an interest in
        // this owner. Removing one subscriber must leave its neighbors set.
        for (unsigned i = 0; i < n; ++i) {
            if (i == hot) continue;
            rows[i].watched[1] = 1;
            park(i);
        }
        for (unsigned i : {63u, 127u}) resume(i);
        {
            auto scope = loop->wb_slow_scope(true);
            check(received(quiet) == n - 3, "withdraw only the two high bits");
        }
        for (unsigned i : {63u, 127u}) park(i);
        {
            auto scope = loop->wb_slow_scope(true);
            check(received(quiet) == n - 1, "wake all matching subscribers");
        }
        for (unsigned i = 0; i < n; ++i) {
            if (i == hot) continue;
            resume(i);
            rows[i].watched[1] = 0;
        }

        // An actual held prefix. Arm at the last IO and watch an owner in
        // word one. Also arm IO 0, unrelated owner 0 (same bit as 64), and
        // an ordinary ready-mask recipient with no held reply.
        server.thread(0).set_ring(&low);
        server.thread(127).set_ring(&high);
        server.thread(63).set_ring(&completion);
        auto& row = rows[127];
        cost::Hints hints;
        auto* get = command_lookup(Slice("GET"));
        const auto cell = get->id * cost::widths;
        hints.init(n, command_ordinal_extent() * cost::widths);
        hints.publish(hot, cell, 1, true);
        hints.collect(1);
        row.hints = &hints;
        wblat::Binding bind(&row);
        Client c(-1);
        c.set_wb_slot(0);
        row.attach(c, 1);
        row.notify = [](void*, Client* client) { wblat::local->wake(*client); };
        {
            wblat::GroupScope group(c, true);
            for (unsigned i = 0; i < 2; ++i) {
                auto* op = c.rob().acquire<false>();
                check(op, "held group slot");
                wblat::prepare(*op);
                op->spec = get;
                op->cost_width = 1;
                wblat::command(*op, *get);
                wblat::route_first(*op, hot);
                check(op->wb_class == wblat::Read, "hot owner predicts ordinary GET");
                c.rob().publish();
                op->state.store(i ? OpState::Issued : OpState::Done);
            }
        }
        row.pass(1);
        row.begin_visit(c);
        check(wb_rule::defer(c), "ordinary hold");
        row.end_visit(c);
        row.hold(c);
        check(c.wb_dormant() && row.watched[1] == 1 && row.held_replies == 1, "real hold armed");
        rows[0].watched[1] = 1;
        rows[2].watched[0] = 1;
        for (unsigned io : {0u, 2u, 63u, 127u}) park(io);
        check(!row.busy_changed(), "clear final recheck");
        loop->notify_batch_[0] = {63, 3};
        loop->notify_batch_n_ = 1;
        {
            auto scope = loop->wb_slow_scope(true);
            auto nested = loop->wb_slow_scope(true);
            check(received(low) == 1 && received(high) == 1 && received(quiet) == 0,
                  "both IO words, one owner, no nested duplication");
            check(received(completion) == 1 && server.thread(63).ready().take(0) == 8,
                  "previous completion submitted before heavy body");
            check(row.busy_changed(), "recheck catches busy owner");
            row.pass(2);
            row.poll();
            check(!c.wb_dormant() && row.counters[wblat::OwnerNews] == 1, "poll unlinks once");
            row.begin_visit(c);
            check(!wb_rule::defer(c) && wblat::send_end == 1 && wblat::partial_reason,
                  "release only the ready prefix");
            row.end_visit(c);
        }
        for (unsigned io : {0u, 2u, 63u, 127u}) resume(io);
        check(!rows[0].routes.waiting_ios[0].load() && !rows[0].routes.waiting_ios[1].load(),
              "withdraw even after watched changed in callback");
        row.detach(c);
        // Start between the parked flag and the subscription. The final
        // recheck alone must refuse the park, even with a cached idle owner.
        row.watched[1] = 1;
        row.poll();
        check(!row.busy[1], "idle sampled");
        server.thread(127).arm_blocked();
        {
            auto scope = loop->wb_slow_scope(true);
            parks[127].emplace(&row, idle[127], 127);
            check(received(high) == 0 && row.busy_changed(), "start before registration");
            resume(127);
        }
        // Rearm for owner zero. The previous mask must not leak into this
        // attempt. Exercise the IO-local entry as well as executor dispatch.
        row.watched[1] = 0;
        row.watched[0] = 1;
        park(127);
        {
            auto scope = loop->wb_slow_scope(true);
            check(received(high) == 0, "previous subscription retired");
        }
        auto io = std::make_unique<IoLoop>();
        io->srv_ = &server;
        io->self_ = &server.thread(0);
        check(io->ring_.init(64), "IO ring");
        {
            auto scope = io->wb_slow_scope(true);
            check(received(high) == 1 && received(quiet) == 0, "new low owner wakes high IO");
        }
        resume(127);
        io->self_ = nullptr;
        io->srv_ = nullptr;
        check(!rows[0].routes.waiting_ios[1].load(), "no waiter left");
        std::printf("PASS slow wait %s %s %s %s\n", Fused ? "fused" : "split",
                    kStrictBuild ? "strict" : "default", kSingleDatabase ? "db0" : "multi",
                    g_ring_epoll_mode ? "epoll" : "uring");
    }
};
}  // namespace tomo

int main() {
    using namespace tomo;
    CoreConcurrencyTest::check(command_registry_init(false), "registry");
    for (bool epoll : {false, true}) {
        g_ring_epoll_mode = epoll;
        auto test = std::make_unique<CoreConcurrencyTest>();
        test->hash_group();
        test->exercise<true>();
    }
}
