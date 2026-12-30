// The list of keys that the commands under way write (src/net/open_writes.h) against a plain copy of it:
// commands of many sizes are sent and retired in random steps, over few keys and over many, and after
// each step the two have to agree on every key. Also commands with keys that nobody knows, and numbers
// and positions that come round.
#include "../src/net/open_writes.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <utility>
#include <vector>

using namespace tomo;

static void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "open_writes: %s\n", what);
    std::exit(1);
}

static void run(uint64_t first, uint32_t keys, uint32_t most, uint64_t steps, uint64_t seed) {
    std::mt19937_64 random(seed);
    // Two hashes of each bucket, and some that differ in their upper half only.
    const auto hash_of = [&](uint32_t key) { return uint64_t{key / 2} | uint64_t{key & 1} << 40; };
    uint64_t oldest = first, next = first;
    std::deque<std::pair<uint64_t, std::vector<uint32_t>>> open;  // no keys: not known
    std::vector<uint32_t> written(keys + 2);  // by how many commands under way
    std::vector<uint8_t> kept(keys + 2);      // by one that is over, since the last time that all was forgotten
    uint32_t unknown = 0;
    bool kept_unknown = true;
    const auto forget = [&] {
        std::fill(kept.begin(), kept.end(), 0);
        kept_unknown = false;
    };
    OpenWrites writes(next, 0);
    uint64_t hits = 0, misses = 0;
    for (uint64_t step = 0; step < steps; ++step) {
        const bool full = next - oldest == kRobWindow;
        if (!full && random() % 5 < 3) {
            const uint64_t kind = random() % 16;
            if (kind == 0) {
                writes.add_unknown(next);
                open.push_back({next, {}});
                ++unknown;
            } else if (kind < 12) {  // the others write nothing
                std::vector<uint32_t> named(1 + random() % most);
                for (auto& key : named) key = static_cast<uint32_t>(random() % keys);
                writes.add(oldest, next, static_cast<uint32_t>(named.size()), [&](uint32_t i) { return hash_of(named[i]); }, forget);
                for (uint32_t key : named) ++written[key];
                open.push_back({next, std::move(named)});
            }
            ++next;
        } else {
            for (uint64_t n = random() % (next - oldest + 1); n; --n) ++oldest;
            for (; !open.empty() && open.front().first < oldest; open.pop_front()) {
                unknown -= open.front().second.empty();
                kept_unknown |= open.front().second.empty();
                for (uint32_t key : open.front().second) --written[key], kept[key] = 1;
            }
        }
        if (random() % 4) continue;
        if (random() % 2) {
            writes.forget(oldest);
            forget();
        }
        require(!writes.empty() || (open.empty() && !kept_unknown), "whether anything is left");
        // Some of what is under way has been executed: every third command.
        const auto executed = [&](uint32_t command) { return command % 3 == 0; };
        for (uint32_t key = 0; key < keys + 2; ++key) {
            bool waits = unknown;
            if (written[key])
                for (const auto& [command, named] : open)
                    waits |= static_cast<uint32_t>(command) % 3 && std::find(named.begin(), named.end(), key) != named.end();
            const OwnWrite want = waits                                        ? OwnWrite::UnderWay
                                  : kept_unknown || kept[key] || written[key] ? OwnWrite::Over
                                                                              : OwnWrite::None;
            require(writes.find(oldest, 1, [&](uint32_t) { return hash_of(key); }, executed) == want, "whether a key is written");
            ++(want == OwnWrite::None ? misses : hits);
        }
    }
    require(hits > steps / 100 && misses > steps / 100, "both answers have been seen");
}

static constexpr auto never = [](uint32_t) { return false; };

// Two published slots, one read and one write. Try both orders, with a known or
// opaque write, and every interleaving of completion, retirement and first lookup.
// Replay the history directly for the answer, including a cut behind retired work.
enum class Omit { Nothing, Identify, Writer, Retired };
static unsigned first_lookup(Omit omit) {
    enum Step { FinishFirst, FinishSecond, RetireFirst, RetireSecond, Lookup };
    unsigned wrong = 0;
    for (const uint64_t first : {uint64_t{0}, (uint64_t{1} << 32) - 1})
        for (unsigned writer : {0u, 1u})
            for (bool opaque : {false, true}) {
                Step order[] = {FinishFirst, FinishSecond, RetireFirst, RetireSecond, Lookup};
                do {
                    bool done[2]{};
                    unsigned retired = 0;
                    for (const Step step : order) {
                        if (step == FinishFirst || step == FinishSecond) {
                            done[step] = true;
                        } else if (step == RetireFirst || step == RetireSecond) {
                            if (step != RetireFirst + retired || !done[retired]) break;
                            ++retired;
                        } else {
                            const uint64_t oldest = first + retired;
                            OpenWrites writes(first + 2, 1);
                            if (omit != Omit::Identify)
                                writes.identify(oldest, [&](uint64_t id) {
                                    if (id != first + writer || omit == Omit::Writer) return;
                                    if (opaque) return writes.add_unknown(id);
                                    writes.add(oldest, id, 1, [](uint32_t) { return 1; }, [] {});
                                });
                            for (bool covered : {false, true}) {
                                if (covered || omit == Omit::Retired) writes.forget(oldest);
                                for (unsigned key : {1u, 2u}) {
                                    const bool hit = writer >= retired && (opaque || key == 1);
                                    const auto want = hit && (opaque || !done[writer]) ? OwnWrite::UnderWay
                                                      : hit || (oldest && !covered) ? OwnWrite::Over
                                                                                   : OwnWrite::None;
                                    const auto got = writes.find(
                                        oldest, 1, [&](uint32_t) { return key; },
                                        [&](uint32_t id) { return done[id - static_cast<uint32_t>(first)]; });
                                    wrong += got != want;
                                }
                            }
                        }
                    }
                } while (std::next_permutation(std::begin(order), std::end(order)));
            }
    return wrong;
}

int main() {
    require(!first_lookup(Omit::Nothing), "first lookup agrees with the live slots and retired prefix");
    require(first_lookup(Omit::Identify), "a read treated as a write must block an independent lookup");
    require(first_lookup(Omit::Writer), "dropping live writes must lose a conflict");
    require(first_lookup(Omit::Retired), "dropping the retired prefix must lose its ticket");
    run(0, 6, 3, 200000, 1);
    run(1000, 300, 40, 40000, 2);
    run((uint64_t{1} << 32) - 5000, 40, 8, 100000, 3);  // command numbers pass 2^32
    run(5, 3000, 200, 6000, 4);                          // and a ring of thousands
    {
        // What came before the list is not known until it is over.
        OpenWrites writes(10, 7);
        const auto one = [](uint32_t) { return uint64_t{1}; };
        writes.mset_over(5);
        require(writes.ticket() == 7, "the ticket never goes down");
        require(writes.find(9, 1, one, never) == OwnWrite::UnderWay, "before the list");
        require(writes.find(10, 1, one, never) == OwnWrite::Over, "before the list, over");
        writes.forget(10);
        require(writes.empty() && writes.find(10, 1, one, never) == OwnWrite::None, "before the list, forgotten");
    }
    {
        // More keys than the ring takes: every key counts as named, until the command is over.
        OpenWrites writes(0, 0);
        writes.forget(0);
        const auto many = [](uint32_t i) { return uint64_t{i}; };
        const auto other = [](uint32_t) { return uint64_t{1} << 50; };
        writes.add(0, 0, 30000, many, [] {});
        require(writes.find(0, 1, other, never) == OwnWrite::None, "30000 keys fit");
        require(writes.find(0, 1, many, never) == OwnWrite::UnderWay, "one of 30000 keys");
        writes.add(0, 1, 30000, many, [] {});
        require(writes.find(0, 1, other, never) == OwnWrite::UnderWay, "60000 keys do not fit");
        writes.forget(2);
        require(writes.empty(), "all over");
    }
    std::puts("open_writes_unit: ok");
}
