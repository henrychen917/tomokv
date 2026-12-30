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
static void fill(Client& c, unsigned n, unsigned done, unsigned bytes, bool borrow = false) {
    wblat::GroupScope group(c, true);
    for (unsigned i = 0; i < n; ++i) {
        Op* op = c.rob().acquire<false>(); check(op, "capacity"); c.rob().publish();
        wblat::prepare(*op);
        op->wb_class = wblat::Read;
        if (borrow) {
            op->zc_ptr = reinterpret_cast<const char*>(1); op->zc_shard = 0; op->zc_len = bytes - 2;
        } else op->sink().append(std::string(bytes, 'x').data(), bytes);
        op->state.store(i < done ? OpState::Done : OpState::Issued);
    }
}
static void equivalence() {
    unsigned cells = 0;
    // Independent arithmetic oracle. Staged bytes can leave separately from the arriving group.
    for (unsigned n : {0u, 1u, 4u, 16u, 17u, 32u, 64u})
        for (unsigned done = 0; done <= n; ++done)
            for (unsigned bytes : {5u, 71u, 264u, 1032u})
                    for (bool borrowed : {false, true})
                        for (unsigned staged : {0u, 1u, 70u, 511u, 512u, 4096u}) {
                            Client c(-1); fill(c, n, done, bytes, borrowed);
                            c.fill_buf().append(std::string(staged, 's').data(), staged);
                            const bool prefix = n == kRobWindow && done;
                            const bool ready = done == n || staged || prefix;
                            check(wb_rule::defer(c) == !ready, "default verdict oracle");
                            check(wblat::send_end == (done == n || prefix ? done : 0), "exact whole-group cut");
                            ++cells;
                        }
    std::printf("default oracle cells=%u\n", cells);
}
static unsigned scripted(unsigned n, unsigned size) {
    Client c(-1); fill(c, n, 0, size);
    unsigned serves = 0;
    for (unsigned i = 0; i < n; ++i) {
        c.rob().at(i).state.store(OpState::Done);
        if (!wb_rule::defer(c)) {
            ++serves; c.wb_wait_clear(); c.rob().drain([](Op&) {});
        }
    }
    check(c.rob().quiesced(), "script drains"); return serves;
}
static void matrix() {
    for (unsigned bytes : {5u, 71u, 264u, 1032u})
        for (unsigned n : {4u, 16u, 32u})
            check(scripted(n, bytes) == 1, "one serve per complete arrival");
}
static void progress() {
    wb_rule::Reason reason;
    for (bool borrow : {false, true}) {
        Client large(-1); fill(large, 16, 1, 65536, borrow);
        check(wb_rule::defer(large, &reason), "large prefix waits");
        large.set_blocked(true);
        check(!wb_rule::defer(large, &reason) && wblat::send_end == 1,
              "blocked tail releases prefix");
    }
    Client c(-1); fill(c, 16, 15, 5);
    for (unsigned i = 0; i < 1024; ++i) check(wb_rule::defer(c), "revisits keep group intact");
    usleep(5000);
    check(wb_rule::defer(c, &reason) &&
          reason == wb_rule::Reason::Deferred, "legacy timeout cannot split group");
    for (bool inflight : {false, true}) {
        Client staged(-1); fill(staged, 16, 0, 0);
        staged.fill_buf().append(std::string(512, 's').data(), 512);
        staged.set_send_inflight(inflight);
        check(!wb_rule::defer(staged, &reason) &&
              reason == wb_rule::Reason::Single && !wblat::send_end,
              "already staged bytes release");
    }
}
static void reasons() {
    wb_rule::Reason why;
    for (unsigned n : {1u, 4u, 32u}) {
        Client c(-1); fill(c, n, n, 5);
        check(!wb_rule::defer(c, &why) && why == wb_rule::Reason::Complete,
              "complete arrival");
    }
    Client c(-1); fill(c, 16, 8, 264);
    check(wb_rule::defer(c, &why) && why == wb_rule::Reason::Deferred, "wait for whole pipeline");
    c.set_blocked(true);
    check(!wb_rule::defer(c, &why) && why == wb_rule::Reason::Other &&
          wblat::send_end == 8, "late member releases exactly ready prefix");
}
int main() {
    progress(); matrix(); equivalence(); reasons(); std::puts("PASS wbbytes");
}
