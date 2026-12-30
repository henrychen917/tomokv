// Native fds and production RESP/segment/borrow code. No calibration clock,
// workload driver, listener or server. Short writes are structural caps.
#include "src/net/zc_calibrate.h"
#include <cassert>
#include <cstdio>
#include <string>

void startup_controls() {
    using namespace tomo;
    using namespace tomo::zc;
    Config cfg;
    tomokv_hw::Facts empty;
    for (int64_t n : {int64_t(0), int64_t(1), int64_t(UINT32_MAX)}) {
        zc_boot_request = n;
        startup(cfg, empty);
        assert(boot.request == n && !boot.failure && boot_generation == 1);
        assert(cfg.zc_min == n && !boot.trials && !boot.peak && !boot.elapsed);
        std::string body;
        auto appendf = [](std::string& body, const char* fmt, auto... args) {
            char out[1024];
            const int len = std::snprintf(out, sizeof(out), fmt, args...);
            assert(len > 0 && size_t(len) < sizeof(out));
            body.append(out, len);
        };
        // As in src/cmd/info_counters.inc:
        {
            const auto& z = zc::boot;
            appendf(body, "zc_boot_request:%lld\r\nzc_boot_effective:%u\r\n"
                          "zc_boot_generation:%llu\r\nzc_boot_status:%s\r\n"
                      "zc_boot_tested:%u\r\nzc_boot_upper:%u\r\n"
                          "zc_boot_trials:%llu\r\nzc_boot_ns:%llu\r\n"
                          "zc_boot_scratch:%llu\r\nzc_boot_peak:%llu\r\nzc_boot_null_ns:%llu\r\n",
                    static_cast<long long>(z.request), z.effective,
                    static_cast<unsigned long long>(zc::boot_generation),
                    z.status(), z.tested, z.upper,
                    static_cast<unsigned long long>(z.trials),
                    static_cast<unsigned long long>(z.elapsed),
                    static_cast<unsigned long long>(z.scratch),
                    static_cast<unsigned long long>(z.peak),
                    static_cast<unsigned long long>(z.null_error));
        }
        // (tests/source_excerpts.py compares)
        assert(body.find("zc_boot_request:" + std::to_string(n) + "\r\n") != body.npos);
        assert(body.find("zc_boot_effective:" + std::to_string(n) + "\r\n") != body.npos);
    }
}

using namespace tomo;
using namespace tomo::zc;

int main() {
    startup_controls();
    Receipt r;
    auto ticks = [time=0ull]() mutable { return ++time; };
    SocketTrial wire(r, 1792, kRobWindow, 4096);
    for (uint32_t depth : {1u, kRobWindow}) {
        for (uint32_t n : {1u, 1280u, 1536u, 1792u}) {
            for (bool remote : {false, true}) {
                for (auto arm : {Arm::Copy, Arm::Loan, Arm::Packed}) {
                    wire.condition(n, depth, 64, remote);
                    assert(wire.run(n, depth, arm, remote, ticks) == 1);
                    assert(wire.verify(n, depth));
                    assert(wire.released == (arm == Arm::Copy ? 0 : depth));
                    assert(wire.segments == (arm == Arm::Copy ? 1 :
                        arm == Arm::Loan ? 3 * depth : 2 * depth));
                    if (depth == kRobWindow && n > 1) assert(wire.sends > 1);
                }
            }
        }
    }
    assert(r.peak && !r.failure);
    // Every situation and order of the startup price with deterministic ticks: all tie, and a tie
    // does not pay.
    for (auto arm : {Arm::Loan, Arm::Packed}) {
        unsigned rounds = 1;
        r.trials = 0;
        const auto p = study::price(wire, r, 64, 1, 1, arm, ticks, [&] { return rounds++ < 3; });
        assert(!r.failure && !p.gain && p.error > 0 && !p.pays() && r.trials == 3 * 32);
    }
    // What is under way is bounded in bytes: 64 small values at once, one that fills the batch.
    {
        Receipt bounded;
        SocketTrial large(bounded, 65536, kRobWindow, 1 << 20, TOMO_B5_C1_IOV, 65536 + kInlineReply);
        assert(large.deepest(1) == kRobWindow && large.deepest(65536) == 1);
        for (uint32_t n : {1u, 4096u, 32000u, 65536u}) {
            const auto depth = large.deepest(n);
            large.condition(n, depth, 64, true);
            assert(large.run(n, depth, Arm::Loan, false, ticks) && large.verify(n, depth) && !bounded.failure);
            assert(!large.run(n, depth + 1, Arm::Loan, false, ticks));
        }
    }
    // Force failure after setup, before the first kernel send. Every loan
    // returns even if the socket fails while the whole queue is outstanding.
    wire.close_peer();
    assert(!wire.run(1792, kRobWindow, Arm::Packed, true, ticks));
    assert(wire.released == kRobWindow && r.failure && r.peak);
    std::puts("PASS B5 socketpair c1/packed bytes, vector limits, partial and failed sends, releases");
}
