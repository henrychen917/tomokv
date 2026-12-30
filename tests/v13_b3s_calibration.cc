// The shipping auto probe with deterministic ticks. Keep the historical
// three-segment and packed-tail controls separate in v13-b5-socket.
#define TOMO_B5_SOCKET
#define TOMO_B5_C1_IOV send_limits().vectors
#include "src/net/zc_calibrate.h"
#include <cassert>
#include <cstdio>

using namespace tomo;
using namespace tomo::zc;

int main() {
    auto ticks = [time=0ull]() mutable { return ++time; };
    Receipt receipt;
    const auto limits = send_limits();
    constexpr uint32_t sizes[] = {1024, 1280, 1535, 1536, 1537, 1792, 2048};
    SocketTrial wire(receipt, sizes[std::size(sizes)-1], kRobWindow, limits.bytes);
    for (uint32_t n : sizes) {
        for (auto count : {1u, kRobWindow}) {
            for (bool remote : {false, true}) {
                assert(wire.run(n, count, Arm::Loan, remote, ticks));
                assert(wire.verify(n, count) && wire.released == count);
                assert(wire.segments == 2 * count + 1 && wire.sends == 1);
                assert(!output_limit::outstanding());
            }
        }
    }
    // Exercise the production price over both orders without timing a workload.
    for (uint32_t n : sizes)
        assert(!study::price(wire, receipt, sysconf(_SC_LEVEL1_DCACHE_LINESIZE), 1, n, Arm::Loan, ticks,
                             [] { return false; }).clear());
    assert(!receipt.failure && receipt.trials == 32 * std::size(sizes));
    wire.close_peer();
    assert(!wire.run(1280, kRobWindow, Arm::Loan, true, ticks));
    assert(receipt.failure && receipt.peak && wire.released == kRobWindow);
    assert(!output_limit::outstanding());
    // The probe itself, on a machine that names no caches (a small VM) and on one without a third
    // level (a small board). It once gave up there, and -1 meant "no loans".
    assert(study::flush_line());
    for (unsigned levels : {0u, 2u}) {
        tomokv_hw::Facts facts;
        facts.page_bytes = ::getpagesize();
        facts.monotonic_ns = 1;
        facts.max_rw_bytes = limits.bytes;
        facts.iov_max = limits.vectors;
        facts.cpus.resize(1);
        for (unsigned level = 1; level <= levels; ++level) {
            auto& cache = facts.cpus[0].caches.emplace_back();
            cache.level = level;
            cache.bytes = 32768 << level;
            cache.line_bytes = 64;
        }
        const auto probed = prepare(-1, [&](Receipt& r) { study::probe(r, facts); }, study::now);
        assert(!probed.failure && probed.tested && probed.trials && probed.peak);
        std::printf("PASS probe with %u cache levels: %s, loans from %u bytes\n", levels, probed.status(),
                    probed.effective);
    }
    std::printf("PASS B5 shipping frames, %llu priced runs and failed send\n",
                static_cast<unsigned long long>(receipt.trials));
}
