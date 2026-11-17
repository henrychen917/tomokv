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
#include "tests/wb_bytes_baseline.h"
using namespace tomo;
static void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL wbbytes: %s\n", what); std::exit(1); }
}
void tomo::multi_session_destroy(MultiSession* p) { check(!p, "unexpected MULTI"); }
static void fill(Client& c, unsigned n, unsigned done, unsigned bytes, bool borrow = false) {
    for (unsigned i = 0; i < n; ++i) {
        Op* op = c.rob().acquire<false>();
        check(op, "capacity");
        c.rob().publish();
        if (borrow) {
            op->zc_ptr = reinterpret_cast<const char*>(1);
            op->zc_shard = 0;
            op->zc_len = bytes - 2;
        } else {
            std::string value(bytes, 'x');
            op->reply.append(value.data(), value.size());
        }
        op->state.store(i < done ? OpState::Done : OpState::Issued);
    }
}
static void equivalence() {
    unsigned cells = 0;
    for (unsigned n : {0u, 1u, 4u, 16u, 17u, 32u, 64u})
        for (unsigned done = 0; done <= n; ++done)
            for (unsigned bytes : {5u, 71u})
                for (unsigned waits = 0; waits <= 3; ++waits)
                    for (bool borrowed : {false, true})
                      for (unsigned staged : {0u, 1u, 70u, 511u, 512u, 4096u}) {
                        Client a(-1), b(-1);
                        fill(a, n, done, bytes, borrowed);
                        fill(b, n, done, bytes, borrowed);
                        std::string pending(staged, 's');
                        a.fill_buf().append(pending.data(), staged);
                        b.fill_buf().append(pending.data(), staged);
                        a.wb_deferrals() = b.wb_deferrals() = waits;
                        check(wb_rule::defer(a, wb_rule::Settings{}) ==
                              wb_original::defer(b, wb_original::Settings{}), "default verdict oracle");
                        check(a.wb_deferrals() == b.wb_deferrals(), "default counter oracle");
                        ++cells;
                    }
    for (unsigned bytes : {0u, 511u, 512u, 4096u}) {
        Client a(-1), b(-1);
        fill(a, 16, 1, 5); fill(b, 16, 1, 5);
        std::string value(bytes, 'x');
        a.fill_buf().append(value.data(), bytes); b.fill_buf().append(value.data(), bytes);
        check(wb_rule::defer(a) == wb_original::defer(b), "staged oracle");
    }
    std::printf("default oracle cells=%u\n", cells);
}
static unsigned scripted(unsigned n, unsigned size) {
    Client c(-1); fill(c, n, 0, size);
    unsigned serves = 0;
    for (unsigned i = 0; i < n; ++i) {
        c.rob().at(i).state.store(OpState::Done);
        if (!wb_rule::defer(c, wb_rule::Settings{})) {
            ++serves;
            c.wb_deferrals() = 0;
            c.rob().drain([](Op&) {});
        }
    }
    // Remaining Done replies must release even without another completion.
    for (unsigned i = 0; c.rob().in_flight() && i < 4; ++i)
        if (!wb_rule::defer(c, wb_rule::Settings{})) {
            ++serves; c.rob().drain([](Op&) {});
        }
    check(c.rob().quiesced(), "script drains");
    return serves;
}
static void matrix() {
    // One completion per visit, drain the ready prefix on each policy admission.
    const unsigned expected[4][3] = {{1,3,4}, {1,3,5}, {1,3,5}, {1,3,5}};
    unsigned row = 0;
    for (unsigned bytes : {5u, 71u, 264u, 1032u}) {
        unsigned col = 0;
        for (unsigned n : {4u, 16u, 32u})
            check(scripted(n, bytes) == expected[row][col++], "scripted serve count");
        ++row;
    }
    std::puts("scripted completion cells=12");
}
static void progress() {
    Client c(-1); fill(c, 16, 15, 5);
    for (unsigned i = 0; i < 3; ++i) check(wb_rule::defer(c), "bounded visits");
    wb_rule::Reason reason;
    check(!wb_rule::defer(c, wb_rule::Settings{}, &reason) && reason == wb_rule::Reason::Half,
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
        std::string pending(512, 's');
        staged.fill_buf().append(pending.data(), pending.size());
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
        check(why == (n == 1 ? wb_rule::Reason::Single : n == 4 ? wb_rule::Reason::Complete : wb_rule::Reason::Half), "serve reason");
    }
    Client c(-1); fill(c, 16, 8, 264);
    check(!wb_rule::defer(c, wb_rule::Settings{}, &why) && why == wb_rule::Reason::Units, "unit reason");
    Client held(-1); fill(held, 16, 1, 1032);
    check(wb_rule::defer(held, wb_rule::Settings{}, &why) && why == wb_rule::Reason::Deferred, "defer reason");
}
int main() { equivalence(); matrix(); progress(); reasons(); std::puts("PASS wbbytes"); }
