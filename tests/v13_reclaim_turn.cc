// Check the shared S1 grant independently of the fixture's class names.
// Model a pinned QSBR frontier beside independent owner destruction.
#include "src/core/round.h"
#include <array>
#include <cstdio>

namespace {
using M = tomo::rounds::Maintenance;
using tomo::rounds::width;
bool run(unsigned debit, bool pinned, bool reset) {
    M state;
    auto& turn = state.actions;
    const unsigned active = M::Classes - unsigned(pinned);
    std::array<unsigned, M::Classes> count{}, last{}, delay{};
    auto eligible = [&](unsigned c) { return !pinned || c != M::Reclaim; };
    for (unsigned pass = 1; pass <= width * active; ++pass) {
        std::array<uint32_t, M::Classes> due;
        due.fill(width);
        turn.begin(due, 0);
        if (turn.remaining < debit) return false;
        turn.remaining = debit;
        if (reset) turn.cursor = 0;
        unsigned spent = 0;
        auto act = [&](unsigned c) {
            ++spent;
            if (!eligible(c) || turn.remaining != debit - spent ||
                turn.cursor != (c + 1) % M::Classes) std::abort();
            ++count[c];
            delay[c] = std::max(delay[c], pass - last[c]);
            last[c] = pass;
        };
        if (!turn.one(eligible, [&](unsigned c) {
            act(c);
            if (turn.one(eligible, act) != (debit > 1)) std::abort();
        })) return false;
        // Save the cut after a nested pass. Resume from the same counters.
        const auto saved = turn;
        turn = {};
        turn = saved;
        while (turn.one(eligible, act)) {}
        if (spent != debit || turn.remaining) return false;
    }
    for (unsigned c = 0; c < M::Classes; ++c)
        if (count[c] != (eligible(c) ? debit * width : 0) ||
            delay[c] > (active + debit - 1) / debit) return false;
    if (!reset) {
        std::printf("debit=%u pinned=%d passes=%u", debit, pinned, width * active);
        for (unsigned c = 0; c < M::Classes; ++c) std::printf(" %u/%u", count[c], delay[c]);
        std::puts("");
    }
    return true;
}
}
int main() {
    for (unsigned debit : {1u, M::Classes - 1u, width})
        for (bool pinned : {false, true})
            if (!run(debit, pinned, false)) return 1;
    if (run(1, true, true)) return 1;
    std::puts("PASS shared debit and cursor across reentry, reset control rejected");
}
