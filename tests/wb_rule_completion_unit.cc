// Exhaustive pass-clock decisions and real FIFO lifetime; no socket or wall-clock reads.
#include <array>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "src/core/wb_rule.h"
using namespace tomo;
static const char* selected;
static void require(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL wb-completion %s: %s\n", selected, why);
        std::exit(1);
    }
}
void tomo::multi_session_destroy(MultiSession* p) { require(!p, "unexpected MULTI"); }
static void stamp(Client& c, uint64_t now) {
    for (unsigned i = 0; i < c.rob().in_flight(); ++i)
        c.rob().at(c.rob().flush_id() + i).wb_dispatch_us = now;
}
static void fill(Client& c, unsigned n, unsigned done, uint64_t dispatched = 1000) {
    for (unsigned i = 0; i < n; ++i) {
        Op* op = c.rob().acquire<false>();
        require(op, "ROB capacity");
        op->wb_dispatch_us = dispatched;
        c.rob().publish();
        op->state.store(i < done ? OpState::Done : OpState::Issued, std::memory_order_release);
    }
}
static void finish(Client& c) {
    for (unsigned i = 0; i < c.rob().in_flight(); ++i)
        c.rob().at(c.rob().flush_id() + i).state.store(OpState::Done, std::memory_order_release);
    c.rob().drain([](Op&) {});
}
static void table() {
    static_assert(wb_rule::kSmallPipe == kRobWindow && kRobWindow == 64);
    unsigned cells = 0;
    for (unsigned small : {16u, 64u})
        for (unsigned start : {0u, 61u})
            for (unsigned n = 0; n <= 64; ++n)
                for (unsigned done = 0; done <= n; ++done)
                    for (uint64_t elapsed : {0ull, 3999ull, 4000ull, 4001ull}) {
                        Client c(-1);
                        fill(c, start, start); finish(c); fill(c, n, done);
                        stamp(c, 1000);
                        wb_rule::PassClock clock{1000 + elapsed};
                        require(!wb_rule::defer(c, 0, small, -1, clock), "policy zero bypass");
                        const unsigned need = n <= small && elapsed <= 4000 ? n : (n + 1) / 2;
                        require(wb_rule::defer(c, 1, small, -1, clock) == (n > 1 && done < need),
                                "bounded decision table");
                        if (n) require(c.rob().at(c.rob().flush_id()).wb_dispatch_us == 1000, "visits never restart dispatch time");
                        ++cells;
                    }
    // Full-width dispatch time survives the old uint32 microsecond wrap.
    for (uint64_t start : {uint64_t{0}, uint64_t{UINT32_MAX} - 50}) {
        Client c(-1); fill(c, 8, 1, start);
        wb_rule::PassClock clock{start};
        require(wb_rule::defer(c, {}, nullptr, clock) && c.wb_wait_active(), "zero/wrapped dispatch timestamp");
        clock.now_us = start + 4000;
        require(wb_rule::defer(c, {}, nullptr, clock) && c.wb_wait_active(), "wrap keeps inclusive bound");
        clock.now_us++;
        require(wb_rule::defer(c, {}, nullptr, clock) && !c.wb_wait_active(), "old hole permits parking without half prefix");
        clock.now_us = start + (uint64_t{1} << 32);
        for (unsigned i = 1; i < 4; ++i) c.rob().at(i).state.store(OpState::Done);
        require(!wb_rule::defer(c, {}, nullptr, clock), "old op never becomes young at 32-bit wrap");
    }
    std::printf("table_cells=%u wraps=0,61 boundary=4000us inclusive\n", cells);
}
static void cohorts() {
    // The first cohort has waited a full round trip. The second cohort is young:
    // neither the connection tenure nor the age of a Done slot may release it.
    Client c(-1); fill(c, 16, 8, 1000);
    for (unsigned i = 8; i < 16; ++i) c.rob().at(i).wb_dispatch_us = 6000;
    wb_rule::PassClock clock{6000};
    for (unsigned i = 0; i < 100; ++i)
        require(wb_rule::defer(c, {}, nullptr, clock), "young second cohort merges after old first cohort");
    clock.now_us = 10000;
    require(wb_rule::defer(c, {}, nullptr, clock), "second cohort inclusive age boundary");
    clock.now_us++;
    require(!wb_rule::defer(c, {}, nullptr, clock), "old second cohort releases first cohort");
    // Progress to a different, younger hole must recompute age, not latch expiry.
    c.rob().at(8).state.store(OpState::Done);
    c.rob().at(9).wb_dispatch_us = clock.now_us;
    require(wb_rule::defer(c, {}, nullptr, clock), "new hole receives its own age budget");
    for (unsigned i = 9; i < 16; ++i) c.rob().at(i).state.store(OpState::Done);
    require(!wb_rule::defer(c, {}, nullptr, clock), "complete cohorts serve together");
    // Dispatch can precede the first WB visit by more than the fixed age bound.
    Client old(-1); fill(old, 16, 8, 1000);
    require(!wb_rule::defer(old, 1, 64, 200, wb_rule::PassClock{1201}), "first visit already old releases prefix");
}
static void learning() {
    wb_rule::LatencyWindow latency;
    require(latency.bound_us() == 4000, "untrained auto uses cap");
    for (uint64_t now = 10000; now <= 300000; now += 10000) latency.observe(now, 1);
    require(latency.bound_us() == 1000, "elapsed-time decay reaches floor");
    latency.observe(300001, 750);
    require(latency.bound_us() == 3000, "auto follows dispatch latency high water");
    for (unsigned i = 0; i < 100000; ++i) latency.observe(300001, 1);
    require(latency.bound_us() == 3000, "traffic volume cannot collapse bound");
    latency.observe(300002, 5000);
    require(latency.bound_us() == 3000, "slow outlier excluded");
    latency.observe(300003, 1500);
    require(latency.bound_us() == 4000, "auto hard cap");
    // Only the first acquired Done observation consumes the sample; repeated
    // walks of a held prefix must not teach time spent coalescing that prefix.
    latency.peak_us = 250;
    Client c(-1); fill(c, 8, 4, 1000);
    for (unsigned i = 0; i < 8; ++i) c.rob().at(i).wb_latency_sample = true;
    wb_rule::PassClock clock{1500, 4000, false, UINT32_MAX, &latency};
    require(wb_rule::defer(c, {}, nullptr, clock) && latency.bound_us() == 2000, "Done age trains auto");
    require(c.rob().at(4).wb_latency_sample, "incomplete operation cannot train");
    clock.now_us = 2000;
    require(wb_rule::defer(c, {}, nullptr, clock) && latency.bound_us() == 2000, "each operation sampled once");
    c.rob().at(4).state.store(OpState::Done);
    require(wb_rule::defer(c, {}, nullptr, clock) && latency.bound_us() == 4000, "new Done updates high water");
    c.rob().at(5).wb_latency_sample = false;
    c.rob().at(5).state.store(OpState::Done);
    latency.peak_us = 250;
    require(wb_rule::defer(c, {}, nullptr, clock) && latency.bound_us() == 1000, "nonordinary operation excluded");
}
static void knobs() {
    for (unsigned small : {0u, 1u, 2u, 8u, 16u, 17u, 64u})
        for (int wait : {-1, 0, 1, 200, INT32_MAX})
            for (uint64_t learned : {8ull, 1500ull, 8000ull}) {
                const uint64_t bound = wait < 0 ? std::clamp<uint64_t>(learned, 1000, 4000)
                                               : uint64_t(wait);
                for (unsigned n = 0; n <= 64; ++n)
                    for (unsigned done = 0; done <= n; ++done)
                        for (uint64_t elapsed : {uint64_t{0}, bound, bound + 1}) {
                            Client c(-1); fill(c, n, done);
                            wb_rule::PassClock clock{1000 + elapsed, static_cast<uint16_t>(learned)};
                            const bool complete = n <= small && (!wait || elapsed <= bound);
                            const bool expected = n > 1 && done < (complete ? n : (n + 1) / 2);
                            require(!wb_rule::defer(c, 0, small, wait, clock), "knobs preserve policy zero");
                            require(wb_rule::defer(c, 1, small, wait, clock) == expected,
                                    "runtime knob decision table");
                            require(c.wb_wait_active() == (expected && complete && wait != 0),
                                    "only a young finite hole arms a deadline");
                        }
            }
}
static void exits() {
    for (bool expired : {false, true}) {
        wb_rule::PassClock clock{expired ? 5001ull : 1000ull};
        Client c(-1); fill(c, 32, 8); stamp(c, 1000);
        std::string value(264, 'x');
        for (unsigned i = 0; i < 8; ++i) c.rob().at(i).reply.append(value.data(), value.size());
        wb_rule::Reason reason;
        require(wb_rule::defer(c, {}, &reason, clock) == !expired,
                "units do not early serve while completing");
        if (expired) require(reason == wb_rule::Reason::Units, "expired wait admits units");
        c.rob().at(0).reply.clear();
        c.rob().at(0).reply.append(std::string(16384, 'L').data(), 16384);
        require(!wb_rule::defer(c, {}, &reason, clock) && reason == wb_rule::Reason::Large,
                "16384 Done bytes exit during complete wait");
        c.rob().at(0).state.store(OpState::Issued);
        require(wb_rule::defer(c, {}, &reason, clock), "head hole blocks every threshold");
        c.fill_buf().append(std::string(512, 's').data(), 512);
        require(!wb_rule::defer(c, {}, &reason, clock), "512 staged bytes exit");
        c.swap_buffers(); c.set_send_inflight(true);
        require(wb_rule::defer(c, {}, &reason, clock), "submitted bytes excluded");
    }
}
struct ServerStub {
    static constexpr unsigned kClimonReply = 1, kClimonTracking = 2;
};
struct WbStub {
    unsigned calls = 0;
    template <bool, bool, bool> bool serve(Client&) { ++calls; return false; }
};
struct Loop {
    std::deque<Client*> pending_serve_;
    ServerStub* srv_ = nullptr;
    unsigned climon_armed_cached_ = 0;
    WbStub wb_;
    wb_rule::Settings wb_config_;
    wb_rule::PassClock wb_clock_{1000};
    bool climon_reply_suppressed(Client*) { return false; }
    unsigned climon_serve_suppressed(Client*) { return 0; }
};
static bool visit(Loop& loop) {
    const unsigned before = loop.wb_.calls;
    wb_rule::Phase2::serve<false, false>(loop);
    return loop.wb_.calls != before;
}
static void enqueue(Loop& loop, Client& c) {
    c.set_serve_pending(true); loop.pending_serve_.push_back(&c);
}
static void deadlines() {
    wb_rule::PassClock clock;
    clock.defer_for(3001);
    require(clock.park_timeout_ms(50, 1000) == 3 && clock.park_timeout_ms(50, 1001) == 2,
            "park discounts elapsed pass work before rounding");
    require(clock.park_timeout_ms(50, 3001) == 1 && clock.park_timeout_ms(50, 3002) == 0,
            "park rechecks a deadline that expired during pass work");
    for (int wait : {-1, 0, 1, 999, 1000, 1001, 20000, INT32_MAX}) {
        const uint64_t bound = wait < 0 ? 4000 : uint64_t(wait);
        for (uint64_t elapsed : {uint64_t{0}, bound / 2, bound, bound + 1}) {
            Loop loop;
            loop.wb_config_.complete_wait_us = wait;
            loop.wb_clock_.now_us = 1000 + elapsed;
            Client c(-1); fill(c, 8, 4); enqueue(loop, c);
            const bool young = wait && elapsed <= bound;
            const auto work = wb_rule::Phase2::serve<false, false>(loop);
            require(work == unsigned(wait && !young), "finite deferral parks without work");
            const uint64_t remaining = young ? std::max<uint64_t>(bound - elapsed, 1) : 0;
            const unsigned expected = young ? (remaining + 999) / 1000 : UINT32_MAX;
            require(loop.wb_clock_.park_timeout_ms(UINT32_MAX) == expected,
                    "deadline rounds up with full fixed-bound range");
            require(loop.wb_clock_.park_timeout_ms(50) == std::min(50u, expected),
                    "existing park ceiling still applies");
            if (young) {
                loop.wb_clock_.now_us += uint64_t(expected) * 1000;
                // A timer firing exactly at the inclusive boundary gets one
                // positive millisecond; it never creates a zero-time busy loop.
                if (loop.wb_clock_.now_us == 1000 + bound) {
                    require(!visit(loop) && loop.wb_clock_.park_timeout_ms(50) == 1,
                            "equality parks for a positive timeout");
                    loop.wb_clock_.now_us += 1000;
                }
                require(visit(loop), "deadline expiry rechecks without completion");
            } else if (!wait) {
                loop.wb_clock_.now_us += 1'000'000;
                require(!visit(loop) && loop.wb_clock_.park_timeout_ms(50) == 50,
                        "unbounded keeps parking without deadline");
            }
        }
    }
    for (bool reverse : {false, true}) {
        Loop loop; loop.wb_clock_.now_us = 9000;
        Client early(-1), late(-1);
        fill(early, 8, 4, 6001); fill(late, 8, 4, 8000);
        enqueue(loop, reverse ? late : early); enqueue(loop, reverse ? early : late);
        require(!visit(loop) && loop.wb_clock_.park_timeout_ms(50) == 2,
                "earliest deferred connection wins regardless of FIFO order");
        loop.wb_clock_.now_us = 11000;
        require(visit(loop) && loop.wb_clock_.park_timeout_ms(50) == 1,
                "expiry releases only the eligible connection");
        finish(late); fill(late, 8, 8);
        require(visit(loop) && loop.wb_clock_.park_timeout_ms(50) == 50,
                "early completion removes the last deadline");
    }
}
static void lifetime() {
    for (int exit = 0; exit < 6; ++exit) {
        Loop loop; loop.wb_clock_.now_us = 1300;
        Client c(-1); c.wb_wait_set(true);
        fill(c, exit == 1 ? 1 : 8, exit == 1 ? 0 : 8);
        if (exit == 2) c.fill_buf().append(std::string(512, 's').data(), 512);
        if (exit == 3) {
            c.rob().at(0).zc_ptr = reinterpret_cast<const char*>(1);
            c.rob().at(0).zc_shard = Op::kScatterStateMarker;
        }
        if (exit == 4) loop.wb_config_.policy = 0;
        if (exit == 5) c.mark_dead();
        enqueue(loop, c);
        require(visit(loop) == (exit != 5), "serve/dead exit");
        require(!c.serve_pending() && loop.pending_serve_.empty(), "FIFO pin released");
        if (exit != 5) {
            if (exit == 3) c.rob().at(0).zc_ptr = nullptr;
            finish(c); c.fill_buf().clear(); fill(c, 8, 4, loop.wb_clock_.now_us);
            loop.wb_config_.policy = 1; enqueue(loop, c);
            require(!visit(loop), "served connection completes again next pipe");
        } else require(!c.wb_wait_active(), "dead exit resets revisit flag");
    }
    Loop loop;
    Client slow(-1), younger(-1);
    fill(slow, 8, 4); fill(younger, 1, 1);
    enqueue(loop, slow); enqueue(loop, younger);
    require(visit(loop), "younger eligible connection passes deferred head");
    for (unsigned i = 0; i < 1024; ++i) {
        require(!visit(loop), "visits without time cannot expire bound");
        require(slow.wb_wait_active() && slow.serve_pending(), "young-hole revisit and FIFO pin");
    }
    loop.wb_clock_.now_us = 5000;
    require(!visit(loop), "exact bound remains complete");
    loop.wb_clock_.now_us++;
    require(visit(loop) && !slow.wb_wait_active(), "fallback serves and clears revisit flag");
}
static void knob_lifetime() {
    for (unsigned small : {0u, 8u, 64u})
        for (int wait : {-1, 0, 1, 255}) {
            Loop loop; loop.wb_config_ = {1, static_cast<uint8_t>(small), wait};
            Client c(-1); fill(c, 8, 4); enqueue(loop, c);
            if (!small) require(visit(loop), "zero small cutoff uses half immediately");
            else {
                require(!visit(loop), "first visit completes whole pipeline");
                for (unsigned i = 0; i < 1024; ++i)
                    require(!visit(loop), "runtime completion is independent of visit count");
                loop.wb_clock_.now_us += wait < 0 ? 4001 : uint64_t(wait) + 1;
                if (wait) require(visit(loop), "runtime half admits after time bound");
                else {
                    require(!visit(loop) && !c.wb_wait_active(), "unbounded wait arms no timer");
                    finish(c); fill(c, 8, 8);
                    require(visit(loop), "unbounded completion admits finished pipe");
                }
            }
            require(!c.serve_pending() && !c.wb_wait_active(), "admission clears revisit flag and pin");
        }
}
static constexpr unsigned wait_limit = 3;
static wb_rule::PassClock trace_clock{1000};
static void count(Client& c, unsigned cut) {
    require(cut <= wait_limit, "trace time cut");
    static constexpr uint64_t elapsed[] = {0, 3999, 4000, 4001};
    stamp(c, 1000); trace_clock.now_us = 1000 + elapsed[cut];
}
static unsigned threshold(unsigned n, unsigned cut) { return cut < 3 ? n : (n + 1) / 2; }
extern "C" __attribute__((noinline, noclone)) bool wb_completion_defer(Client* c, int policy) {
    return wb_rule::defer(*c, policy, 64, -1, trace_clock);
}
static void trace(const std::string& name) {
    unsigned n, done, bytes, policy, scatter, cut;
    require(std::sscanf(name.c_str(), "trace-%u-%u-%u-%u-%u-%u", &n, &done, &bytes, &policy,
                        &scatter, &cut) == 6 && n <= 64 && done <= n, "trace grammar");
    Client c(-1); fill(c, n, done); count(c, cut);
    if (bytes) c.fill_buf().append(std::string(bytes, 's').data(), bytes);
    if (scatter) {
        require(done, "scatter Done");
        c.rob().at(0).zc_ptr = reinterpret_cast<const char*>(1);
        c.rob().at(0).zc_shard = Op::kScatterStateMarker;
    }
    require(wb_completion_defer(&c, policy) ==
            (policy && n > 1 && bytes < 512 && !scatter && done < threshold(n, cut)), "trace decision");
}
#include "wblat_checks.inc"
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    selected = argv[1]; const std::string name = selected;
    if (name == "table") { table(); cohorts(); learning(); deadlines(); wblat_checks::run(); }
    else if (name == "wblat") wblat_checks::run();
    else if (name == "deadlines") deadlines();
    else if (name == "cohorts") cohorts();
    else if (name == "learning") learning();
    else if (name == "knobs") knobs();
    else if (name == "exits") exits();
    else if (name == "lifetime" || name == "lifetime-serve") lifetime();
    else if (name == "knob-lifetime" || name == "knob-lifetime-serve") knob_lifetime();
    else if (name.starts_with("trace-")) trace(name);
    else require(false, "known fixture");
    std::printf("PASS wb-completion %s\n", selected);
}
