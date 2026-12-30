// PointerMap against std::unordered_map: random insertions, look-ups, removals and moves between
// two maps, with keys that collide.
#include "src/base/pointer_map.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <unordered_map>

static void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s\n", what);
    std::exit(1);
}

int main() {
    using Map = tomo::PointerMap<uint64_t>;
    std::mt19937_64 random(20261224);
    for (unsigned round = 0; round < 40; ++round) {
        Map map, other;
        std::unordered_map<const void*, uint64_t> model, other_model;
        // From a few keys to many, 64 bytes or a whole page apart.
        const uint64_t keys = uint64_t{1} << (1 + round % 11), stride = round & 1 ? 4096 : 64;
        auto key = [&] { return reinterpret_cast<const void*>((1 + random() % keys) * stride); };
        for (unsigned step = 0; step < 20000; ++step) {
            const void* k = key();
            switch (random() % 8) {
            case 0: case 1: {
                const uint64_t value = random();
                const auto [it, inserted] = map.try_emplace(k, value);
                check(inserted == model.try_emplace(k, value).second && it->first == k, "try_emplace");
                break;
            }
            case 2:
                map[k] = step;
                model[k] = step;
                break;
            case 3: case 4:
                check(map.erase(k) == model.erase(k), "erase");
                break;
            case 5: {
                auto node = map.extract(k);
                const auto it = model.find(k);
                check(node.empty() == (it == model.end()), "extract");
                if (node.empty()) break;
                check(node.mapped() == it->second, "what is extracted");
                const bool inserted = other.insert(std::move(node)).inserted;
                check(inserted == other_model.try_emplace(k, it->second).second, "insert a node");
                check(node.empty() == inserted, "a refused node keeps its entry");
                model.erase(it);
                break;
            }
            case 6:
                if (random() % 512) break;
                map.swap(other);
                model.swap(other_model);
                break;
            default:
                if (random() % 4096) break;
                map.clear();
                model.clear();
            }
            check(map.size() == model.size() && map.empty() == model.empty(), "size");
            const void* probe = key();
            const auto it = map.find(probe);
            const auto expected = model.find(probe);
            check((it == map.end()) == (expected == model.end()) &&
                      map.contains(probe) == (expected != model.end()), "find");
            if (it != map.end()) check(it->first == probe && it->second == expected->second, "value");
        }
        for (const auto& [k, v] : map) check(model.at(k) == v && map.at(k) == v, "all entries");
        bool thrown = false;
        try { (void)map.at(nullptr); } catch (const std::out_of_range&) { thrown = true; }
        check(thrown, "at without an entry");
    }
    tomo::PointerSet set;
    int a[64];
    for (auto& x : a) set.insert(&x), set.insert(&x);
    check(set.size() == 64 && set.contains(&a[7]) && !set.contains(a + 64), "set");
    set.erase(&a[7]);
    check(set.size() == 63 && !set.contains(&a[7]), "erase from a set");
    set.clear();
    check(set.empty() && !set.contains(&a[8]), "clear");
    std::puts("PASS pointer map");
}
