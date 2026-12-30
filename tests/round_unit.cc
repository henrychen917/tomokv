// Same drain as ThreadCtx, with a deterministic producer and virtual monotonic clock.
// No server, timing benchmark or clock interposition.
#include "src/core/fused_drain_budget.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace tomo;
constexpr unsigned B = kGenthreadExBatchOps;
unsigned failures;
void check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", name);
    failures += !ok;
}

struct Lanes {
    static constexpr unsigned kWords = 2;
    struct Lane { unsigned head{}, tail{}, retired{}; };
    std::array<Lane, 64*kWords> lanes{};
    uint64_t words[kWords]{};
    unsigned depth(unsigned p) const { return lanes[p].tail - lanes[p].head; }
    void post(unsigned p, unsigned n) {
        lanes[p].tail += n;
        restore(p/64, 1ULL << (p%64));
    }
    uint64_t take(unsigned i) { auto set = words[i]; words[i] = 0; return set; }
    void restore(unsigned i, uint64_t mask) { words[i] |= mask; }
    const Lane* front(unsigned p) const { return depth(p) ? &lanes[p] : nullptr; }
    void retire(unsigned p) { ++lanes[p].retired; }
    FusedDrainBudget owner;
    std::vector<unsigned> ids, batches;
    unsigned clocks = 0;
    uint64_t now = 0;
    template<class Callback, class Hooks = std::nullptr_t>
    unsigned visit(Callback callback, bool audit = false, Hooks progress = nullptr) {
        auto receive = [&](unsigned p, unsigned) {
            if (!depth(p)) return false;
            ids.push_back(p * kInboxSlots + lanes[p].head++);
            return true;
        };
        auto execute = [&](unsigned n) {
            batches.push_back(n);
            callback(n);
            return FusedDrainBudget::Service{};
        };
        auto clock = [&] { ++clocks; return now; };
        return owner.drain(*this, *this, lanes.size(), audit, receive, execute, clock, progress);
    }
};

void prefixes(bool audit) {
    Lanes q;
    q.post(0, B); q.post(1, 1); q.post(65, 1);
    auto taken = q.visit([&](unsigned) {
        if (q.batches.size() != 1) return;
        q.post(0, B);
        q.post(1, 500);
        q.post(65, 1);
        q.post(66, 1);
    }, audit);
    check(taken == B+2 && q.ids[B] == kInboxSlots && q.ids[B+1] == 65*kInboxSlots &&
          q.depth(1) == 500 && q.depth(65) == 1 && q.depth(66) == 1,
          audit ? "audit freezes every lane before dispatch" : "mask freezes every lane before dispatch");
    auto rest = q.visit([](unsigned) {});
    check(rest == B+502 && q.lanes[1].retired == 501 && q.lanes[66].retired == 1,
          "later arrivals retain wake and retire once");
}

void hot() {
    Lanes q;
    q.post(0, B); q.post(1, 1);
    q.visit([&](unsigned) { if (q.batches.size() <= B) q.post(0, B); });
    check(q.ids.size() == B+1 && q.ids.back() == kInboxSlots && q.depth(0) == 2*B,
          "continuous refill cannot delay sparse peer");
    Lanes sparse;
    for (unsigned i = 0; i != 2*B; ++i) sparse.post(i, 1);
    sparse.visit([&](unsigned n) { sparse.now += n; });
    check(sparse.batches == std::vector<unsigned>{B,B} && sparse.clocks == 3 &&
          sparse.owner.batches == 2, "64 singleton lanes share two units and three endpoints");
    Lanes full;
    for (unsigned i = 0; i < 8; ++i) full.post(i, kInboxSlots);
    check(full.visit([](unsigned) {}) == 8*kInboxSlots &&
          full.batches.size() == 8*kInboxSlots/B, "eight full prefixes without competition");
}

#if __has_include("src/core/round.h")
#include "v13_s1_round_checks.inc"
#endif
}
int main() {
    prefixes(false);
    prefixes(true);
    hot();
#if __has_include("src/core/round.h")
    round_checks();
#endif
    return failures != 0;
}
