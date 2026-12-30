// W08 from the pinned e6b94823b749 au13wrap fixture.
// Exercise strict INFO using a virtual monotonic clock in a standalone process.
#include "src/core/order_watermark.h"
#include <cstdio>
#include <ctime>
#include <string_view>

namespace {
uint64_t usec = 0;
constexpr uint64_t lap = uint64_t{1} << 32;
}

extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (!usec || id != CLOCK_MONOTONIC) return __real_clock_gettime(id, ts);
    ts->tv_sec = usec / 1000000;
    ts->tv_nsec = (usec % 1000000) * 1000;
    return 0;
}

int main() {
    tomo::order::Iop iop;
    iop.configure(2, nullptr, nullptr);
    iop.parked(0, 1, 11, 1, 10000, "first");
    iop.parked(1, 1, 12, 2, 20000, "second");
    auto check = [&](unsigned owner, uint64_t age) {
        const auto fields = iop.info();
        return fields.find("strict_stall_owner:" + std::to_string(owner) + "\r\n") != std::string::npos &&
               fields.find("strict_stall_age_us:" + std::to_string(age) + "\r\n") != std::string::npos;
    };
    usec = lap + 9999;
    if (tomo::order::clock_us() != usec || !check(0, lap - 1)) return 2;
    ++usec;
    const bool baseline = check(1, lap - 10000);
    const bool fixed = check(0, lap);
    if (baseline == fixed) return 2;
    std::printf("W08 %s\n", baseline ? "observed at c1" : "corrected");
    return !fixed;
}
