// Every interleaving of a walk, a migration and a private delete with rollback.
// Reuse the actual slot, version, expiry and immediate-grace-period fixtures.
#define main store_cases_main
#include "store_regression.cc"
#undef main
#include <set>

namespace {
using Access = FlatStoreRegressionTest;
constexpr uint32_t width = 2 * FlatStore::kMinCap;

void order(const std::string& steps, uint32_t next, bool armed, uint32_t budget) {
    FlatStore store(width);
    arm(store, armed);
    store.set_cached_now_ms(2);
    // Several runs, one around slot zero. Every run straddles some slice boundary.
    std::vector<std::string> keys;
    for (uint32_t home : {width - 1, 1u, width / 2 - 1, width / 2 + 1})
        for (unsigned j = 0; j < 8; ++j)
            keys.push_back(keys_at_slots(width, home, 1, "k" + std::to_string(j) + "-")[0]);
    for (const auto& key : keys) put(store, key);
    put(store, "elapsed", "v", 1);
    put(store, "equal", "v", 2);
    keys.emplace_back("equal");
    const std::set<std::string> expected(keys.begin(), keys.end());
    require(expected.size() == keys.size(), "distinct fixture keys");
    Group group({keys[0], keys[11], keys[19], "private"});
    bool installed = false;
    unsigned moves = 0;
    uint64_t cursor = 0;
    std::set<std::string> names;
    auto take = [&](uint32_t n) {
        const auto first = uint32_t(cursor);
        uint64_t progress[2]{};
        cursor = store.atomic_list_keys(0, cursor, n, 0, progress, [&](Slice key) {
            require(names.emplace(key.p, key.n).second, "key named twice");
        });
        require(!cursor || ((cursor >> 32) == width && uint32_t(cursor) > first),
                "advance in initial homes");
        const auto end = cursor ? uint32_t(cursor) : width;
        const auto prefix = std::count_if(keys.begin(), keys.end(), [&](const auto& key) {
            return (mix64(hash(key)) & (width - 1)) < end;
        });
        require(size_t(prefix) == names.size(), "exact prefix cardinality");
        for (const auto& key : names)
            require(expected.contains(key) && (mix64(hash(key)) & (width - 1)) < end,
                    "name belongs to the visible prefix");
        require(progress[0] && progress[1] >= progress[0], "work charged");
    };
    take(1);
    for (char step : steps) {
        if (step == 'w') {
            if (cursor) take(budget);
        } else if (step == 'm') {
            if (!moves++) Access::resize(store, next);
            else if (moves == 2) Access::step(store);
            else {
                for (unsigned i = 0; i < width && store.rehashing(); ++i) Access::step(store);
                require(!store.rehashing(), "finish migration");
            }
        } else if (!installed) {
            group.prepare(store);
            for (unsigned i = 0; i < 3; ++i) group.install(store, i, nullptr);
            auto* value = string_object("private");
            require(store.atomic_admit(slice(group.state.keys[3]), value), "admit private key");
            group.install(store, 3, value);
            group.publish(store);
            installed = true;
        } else {
            group.finish(store, true);
        }
    }
    while (cursor) take(budget);
    require(names == expected, "one of every name");
}
}  // namespace

int main() {
    for (uint64_t cap = 1; cap <= 4096; cap *= 2)
        for (uint64_t x = 0; x < cap; ++x)
            for (auto cursor : {x, x | ~(cap - 1)}) {
                const auto reversed = scan_cursor_reverse_bits(cursor | ~(cap - 1));
                require(scan_cursor_next(cursor, cap - 1) == scan_cursor_reverse_bits(reversed + 1),
                        "same public cursor, including high input bits");
            }
    unsigned orders = 0;
    for (bool armed : {false, true})
        for (auto next : {width / 2, width, width * 2})
            for (auto budget : {1u, width / 2, width - 1}) {
                std::string steps = "ggmmmwww";
                do {
                    order(steps, next, armed, budget);
                    ++orders;
                } while (std::next_permutation(steps.begin(), steps.end()));
            }
    std::printf("PASS key walk: %u orders and cursor carry\n", orders);
}
