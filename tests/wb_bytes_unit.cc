#include <cstdio>
#include <cstdlib>
#include <string>
#if defined(TOMO_WB_NO_CAP)
#include "build/wb-bytes-no-cap.h"
#elif defined(TOMO_WB_NO_LARGE)
#include "build/wb-bytes-no-large.h"
#else
#include "src/core/wb_rule.h"
#endif
using namespace tomo;
static void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL wbbytes: %s\n", what); std::exit(1); }
}
void tomo::multi_session_destroy(MultiSession* p) { check(!p, "unexpected MULTI"); }
static void stamp(Client& c, uint64_t now) {
    for (unsigned i = 0; i < c.rob().in_flight(); ++i)
        c.rob().at(c.rob().flush_id() + i).wb_dispatch_us = now;
}
static void fill(Client& c, unsigned n, unsigned done, unsigned bytes, bool borrow = false) {
    for (unsigned i = 0; i < n; ++i) {
        Op* op = c.rob().acquire<false>(); check(op, "capacity"); c.rob().publish();
        if (borrow) {
            op->zc_ptr = reinterpret_cast<const char*>(1); op->zc_shard = 0; op->zc_len = bytes - 2;
        } else op->reply.append(std::string(bytes, 'x').data(), bytes);
        op->state.store(i < done ? OpState::Done : OpState::Issued);
    }
}
static void equivalence() {
    unsigned cells = 0;
    // Independent arithmetic oracle. Byte units apply only after the complete bound.
    for (unsigned n : {0u, 1u, 4u, 16u, 17u, 32u, 64u})
        for (unsigned done = 0; done <= n; ++done)
            for (unsigned bytes : {5u, 71u, 264u, 1032u})
                for (bool expired : {false, true})
                    for (bool borrowed : {false, true})
                        for (unsigned staged : {0u, 1u, 70u, 511u, 512u, 4096u}) {
                            Client c(-1); fill(c, n, done, bytes, borrowed);
                            c.fill_buf().append(std::string(staged, 's').data(), staged);
                            stamp(c, 1000);
                            wb_rule::PassClock clock{expired ? 5001ull : 1000ull};
                            const bool ready = n <= 1 || staged >= 512 ||
                                done >= (expired ? (n + 1) / 2 : n) ||
                                staged + done * bytes >= 16384 ||
                                (expired && staged + done * std::min(bytes, 71u) >= 512);
                            check(wb_rule::defer(c, {}, nullptr, clock) == !ready, "default verdict oracle");
                            if (n) check(c.rob().at(c.rob().flush_id()).wb_dispatch_us == 1000, "visits preserve dispatch time");
                            ++cells;
                        }
    std::printf("default oracle cells=%u\n", cells);
}
static unsigned scripted(unsigned n, unsigned size, unsigned small) {
    Client c(-1); fill(c, n, 0, size);
    unsigned serves = 0;
    for (unsigned i = 0; i < n; ++i) {
        c.rob().at(i).state.store(OpState::Done);
        if (!wb_rule::defer(c, 1, small)) {
            ++serves; c.wb_wait_clear(); c.rob().drain([](Op&) {});
        }
    }
    check(c.rob().quiesced(), "script drains"); return serves;
}
static void matrix() {
    const unsigned half[4][3] = {{3,5,6}, {3,5,7}, {3,5,7}, {3,5,7}};
    unsigned row = 0;
    for (unsigned bytes : {5u, 71u, 264u, 1032u}) {
        unsigned col = 0;
        for (unsigned n : {4u, 16u, 32u}) {
            check(scripted(n, bytes, 0) == half[row][col++], "scripted serve count");
            check(scripted(n, bytes, 64) == (bytes == 1032 && n == 32 ? 2u : 1u),
                  "whole pipeline coalesces until large escape");
        }
        ++row;
    }
}
static void progress() {
    Client c(-1); fill(c, 16, 15, 5);
    for (unsigned i = 0; i < 1024; ++i) check(wb_rule::defer(c), "visits do not consume time bound");
    wb_rule::Reason reason;
    check(!wb_rule::defer(c, {}, &reason, wb_rule::PassClock{4002}) && reason == wb_rule::Reason::Half,
          "last command never completes: half releases");
    for (bool borrow : {false, true}) {
        Client large(-1); fill(large, 16, 1, 65536, borrow);
        check(!wb_rule::defer(large, wb_rule::Settings{}, &reason) && reason == wb_rule::Reason::Large,
              "large first reply releases");
    }
    Client four(-1); fill(four, 16, 4, 4104);
    check(!wb_rule::defer(four, wb_rule::Settings{}, &reason) && reason == wb_rule::Reason::Large,
          "four 4KiB replies escape");
    for (bool inflight : {false, true}) {
        Client staged(-1); fill(staged, 16, 0, 0);
        staged.fill_buf().append(std::string(512, 's').data(), 512);
        staged.set_send_inflight(inflight);
        check(!wb_rule::defer(staged, wb_rule::Settings{}, &reason) && reason == wb_rule::Reason::Units,
              "already staged bytes release");
    }
}
static void reasons() {
    wb_rule::Reason why;
    for (unsigned n : {1u, 4u, 32u}) {
        Client c(-1); fill(c, n, n, 5);
        check(!wb_rule::defer(c, wb_rule::Settings{}, &why), "ready serve");
        check(why == (n == 1 ? wb_rule::Reason::Single : wb_rule::Reason::Complete), "serve reason");
    }
    Client c(-1); fill(c, 16, 8, 264);
    check(wb_rule::defer(c, {}, &why) && why == wb_rule::Reason::Deferred, "units wait for whole pipeline");
    check(!wb_rule::defer(c, {1, 0, -1}, &why) && why == wb_rule::Reason::Units, "unit reason");
}
int main() {
    // Keep deletion controls' first failure on their dedicated assertions.
    progress(); matrix(); equivalence(); reasons(); std::puts("PASS wbbytes");
}
