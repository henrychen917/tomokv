// The receive blocks that a worker keeps at hand (ReceiveStats in src/net/recv_blocks.h): every
// sequence of steps up to a length, against the real header, with every allocation and release counted.
//
// - A block is handed out once, to one connection, and only after it came free. That is all that its
//   safety needs: it comes here at the place where it was freed before, when no command reads it.
// - It has the size that was asked for, or the next larger one that is at hand.
// - There are never more bytes at hand than the worker's connections have pinned when a block comes.
// - What the receives do not turn over goes back: two beats without a step in between leave nothing.
//   A beat takes nothing away that a receive has needed since the last one.
// - When memory is short, none that is larger than a connection's share stays or comes.
// - The figures are true after every step, and all is given back at the end.
#include "src/net/recv_blocks.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

using namespace tomo;

namespace {
std::map<void*, size_t> live;  // what malloc gave out and nobody has freed

[[noreturn]] void fail(const char* what, const std::vector<int>& steps) {
    std::printf("FAIL spares: %s, in the steps", what);
    for (int s : steps) std::printf(" %d", s);
    std::puts("");
    std::exit(1);
}
}  // namespace

extern "C" void __real_free(void*);
extern "C" void __wrap_free(void* p) {
    if (p && !live.erase(p)) {
        std::puts("FAIL spares: freed twice, or never allocated");
        std::exit(1);
    }
    __real_free(p);
}

int main() {
    const size_t small = kRbufInitial, large = 4 * kRbufInitial;
    enum { FreeSmall, FreeLarge, NeedSmall, NeedLarge, Beat, Scarcity, PinMore, PinLess, Steps };
    constexpr int length = 7;
    size_t sequences = 0, handed = 0, larger = 0, refused = 0, returned = 0;
    ReceiveStats& worker = receive_stats[0];
    std::vector<int> steps(length, 0);
    for (;;) {
        memory_room::per_connection = UINT64_MAX;
        worker.pinned = large + small;
        std::map<void*, size_t> at_hand;             // block and size
        std::map<size_t, uint32_t> count, least;     // of each size, and the least since the last beat
        unsigned quiet = 0;                          // beats in a row without a step of a receive
        auto check = [&](bool good, const char* what) { if (!good) fail(what, steps); };
        auto scarce = [&](size_t n) { return n > memory_room::per_connection.load(); };
        for (int step : steps) {
            const size_t n = step == FreeSmall || step == NeedSmall ? small : large;
            uint64_t bytes = 0;
            for (const auto& [block, size] : at_hand) bytes += size;
            if (step == FreeSmall || step == FreeLarge) {
                auto* block = static_cast<char*>(std::malloc(n));
                live[block] = n;
                worker.allocated += n;
                const bool wanted = !scarce(n) && bytes + n <= worker.pinned;
                const bool kept = worker.keep(block, n);
                check(kept == wanted, kept ? "kept a block that is of no use or too dear" : "refused a block without need");
                if (kept) {
                    at_hand[block] = n;
                    ++count[n];
                } else {
                    worker.allocated -= n;
                    std::free(block);
                    ++refused;
                }
                quiet = 0;
            } else if (step == NeedSmall || step == NeedLarge) {
                const size_t best = count[n] ? n : n == small && count[large] ? large : 0;
                size_t capacity = n;
                char* block = worker.take(capacity);
                check(bool(block) == bool(best), block ? "handed out what is not at hand" : "nothing given although a block is at hand");
                if (block) {
                    const auto it = at_hand.find(block);
                    check(it != at_hand.end() && it->second == best && capacity == best, "the wrong block, or the wrong size said");
                    at_hand.erase(it);
                    least[best] = std::min(least[best], --count[best]);
                    std::memset(block, step, capacity);  // the connection writes all of it
                    worker.allocated -= capacity;
                    std::free(block);
                    ++handed;
                    larger += best != n;
                }
                quiet = 0;
            } else if (step == Beat) {
                const auto before = live.size();
                const bool needed = (scarce(small) && count[small]) || (scarce(large) && count[large]);
                check(worker.beat() == needed, "asks for the pages if memory is short, and only then");
                returned += before - live.size();
                for (size_t size : {small, large}) {
                    const uint32_t stay = scarce(size) ? 0 : count[size] - least[size];
                    uint32_t found = 0;
                    std::erase_if(at_hand, [&](const auto& b) {
                        if (b.second != size) return false;
                        found += live.count(b.first);
                        return !live.count(b.first);
                    });
                    check(found == stay, "a beat keeps what a receive needed since the last one, and no more");
                    count[size] = least[size] = stay;
                }
                check(++quiet < 2 || at_hand.empty(), "kept what nobody turns over");
            } else if (step == Scarcity) {
                memory_room::per_connection = scarce(large) ? UINT64_MAX : small;
            } else if (step == PinMore) {
                worker.pinned += large;
            } else {
                worker.pinned -= std::min<uint64_t>(worker.pinned, large);
            }
            bytes = 0;
            for (const auto& [block, size] : at_hand) bytes += size;
            check(worker.spare == bytes && worker.allocated == bytes, "the figures are wrong");
        }
        worker.clear();
        check(live.empty() && !worker.spare && !worker.allocated, "something is left at the end");
        ++sequences;
        int at = length - 1;
        while (at >= 0 && ++steps[at] == Steps) steps[at--] = 0;
        if (at < 0) break;
    }
    std::printf("PASS spares: %zu sequences of %d steps, %zu blocks handed out again (%zu larger than asked), %zu refused, "
                "%zu given back by a beat\n", sequences, length, handed, larger, refused, returned);
}
