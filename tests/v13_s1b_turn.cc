// Verify the native class selector independently of service inside each callback.
// Every class starts each round full. Re-entry and a cut divide the same debit.
#include "src/core/round.h"
#include <cstdio>

namespace {
using M = tomo::rounds::Maintenance;
using tomo::rounds::width;
constexpr unsigned classes = M::Classes;
constexpr const char* names[] = {"keyless","blocking","expire","evict","reclaim","atomic","destroy","dirty"};
static_assert(std::size(names) == classes);

bool exercise(unsigned grant, unsigned blocked, bool reset) {
    M state;
    auto& turn = state.actions;
    std::array<unsigned,classes> last{}, longest{}, visits{};
    unsigned serviced = 0;
    const unsigned ready = classes - (blocked < classes);
    auto runnable = [=](unsigned c) { return c != blocked; };
    for (unsigned round = 1; round <= width*classes; ++round) {
        std::array<unsigned,classes> fronts;
        fronts.fill(width);
        turn.begin(fronts,0);
        // Model the remaining grant at a cut. Never increase a live grant.
        if (turn.remaining != width || grant > width) std::abort();
        turn.remaining = grant;
        if (reset) turn.cursor = 0;
        auto step = [&](unsigned c) {
            if (turn.cursor != (c+1)%classes || !runnable(c) ||
                turn.remaining != grant - serviced%grant - 1) std::abort();
            ++serviced;
            longest[c] = std::max(longest[c],round - last[c]);
            last[c] = round;
            ++visits[c];
        };
        if (!turn.one(runnable,[&](unsigned c) {
            step(c);
            // A nested opportunity cannot spend the same action twice.
            if (turn.one(runnable,step) != (grant > 1)) std::abort();
        })) std::abort();
        auto saved = turn.cursor;
        while (turn.one(runnable,step)) {}
        if (serviced != grant*round || turn.remaining ||
            (grant == 1 && turn.cursor != saved)) std::abort();
    }
    bool fair = true;
    for (unsigned c = 0; c < classes; ++c) {
        if (c == blocked) {
            if (visits[c]) std::abort();
            continue;
        }
        fair &= visits[c] >= serviced/ready && longest[c] <= (ready+grant-1)/grant;
        if (!reset) std::printf("grant=%u pinned=%s class=%s debit=%u max_turns=%u\n",
            grant, blocked < classes ? names[blocked] : "none", names[c], visits[c], longest[c]);
    }
    return fair;
}
}
int main() {
    tomo::rounds::Actions<4> grant;
    grant.begin({width, 1, width, 0}, 0);
    if (grant.share(0) != width/3 || grant.remaining != width-width/3 ||
        grant.due[0] != width-width/3 || grant.share(1) != 1 || grant.due[1] ||
        grant.share(2) != (width-width/3-1)/2) std::abort();
    if (exercise(1,M::Expire,true)) return 1;
    std::puts("PASS reset-to-first starves peers at debit one");
    for (auto grant : {1u, classes-1, width})
        for (auto blocked : {classes, unsigned(M::Expire)})
            if (!exercise(grant,blocked,false)) return 1;
    std::puts("PASS shared debit across nested entry and cut");
}
