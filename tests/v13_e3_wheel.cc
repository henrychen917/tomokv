// No store or peer traffic. Force one hash and compare every due key with
// an ordered oracle across shortening, refresh, cancellation and reuse.
#include "src/store/flatstore.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <random>
#include <string>

using namespace tomo;

static void compact() {
    ExpireIndex index;
    constexpr uint64_t last = uint64_t(INT64_MAX) + 1;
    // File from temporary bytes, then read through a cascade. Include
    // embedded zeros, the compact boundary and the last physical DB.
    for (uint8_t db : {0, 255}) {
        for (uint32_t n : {0, 1, 6, 7, 8, 4096}) {
            std::string name(n, char(n));
            const Slice key(name.data(), n, db);
            const auto h = FlatStore::hash_key(key);
            assert(index.insert(h, key, last, 0));
            index.reserve(h, key, true);
        }
    }
    index.detach(255);
    assert(index.visible() == 6);
    for (uint32_t n : {0, 1, 6, 7, 8, 4096}) {
        std::string name(n, char(n));
        const Slice key(name.data(), n, 255);
        const auto h = FlatStore::hash_key(key);
        index.preserve(h, key);
        assert(index.reserved(h, key));
    }
    assert(index.visible() == 12);
    for (unsigned i = 0; index.size(); ++i) {
        assert(i < 32 && index.next() <= last);
        auto* e = index.step(last);
        if (!e) continue;
        const auto key = e->key();
        assert(e->when == last && e->reserved && e->hash() == FlatStore::hash_key(key));
        assert(key.sv() == std::string(key.n, char(key.n)));
        assert(e->external == (key.n > 7 || (key.n == 7 && key.ns)));
        assert(index.erase(e->hash(), key));
    }
    assert(!index.memory_bytes());
    std::puts("PASS compact and external copies, reserved across detach, INT64_MAX successor");
}

int main() {
    compact();
    constexpr uint64_t n = 1000000;
    ExpireIndex index;
    assert(!index.memory_bytes() && index.next() == UINT64_MAX);
    const Slice key("k", 1);
    assert(index.insert(42, key, 2, 1));
    const auto bytes = index.memory_bytes();
    for (uint64_t i = 0; i < n; ++i) {
        assert(index.insert(42, key, i + 3, 1));
        assert(index.size() == 1 && index.memory_bytes() == bytes && index.next() == 2);
    }
    assert(!index.step(2) && index.next() > 2);
    for (uint64_t i = n; i; --i) assert(index.insert(42, key, i + 2, 2));
    assert(index.next() == 3 && index.step(3)->key().key_eq(key));
    assert(index.erase(42, key) && !index.size() && !index.memory_bytes());
    std::puts("PASS 1M refreshes, 1M shortenings, one filing, zero residual bytes");

    std::mt19937_64 rnd(42);
    uint64_t now = 1;
    std::map<std::string, uint64_t> model;
    uint64_t actions = 0, fires = 0;
    for (unsigned round = 0; round < 1024; ++round) {
        for (unsigned i = 0; i < 64; ++i) {
            auto name = std::to_string(rnd() % 512);
            if ((rnd() & 7) == 0) {
                assert(index.erase(42, Slice(name)) == (model.erase(name) != 0));
            } else {
                auto at = now + (rnd() & ((uint64_t{1} << (rnd() % 63)) - 1));
                assert(index.insert(42, Slice(name), at, now));
                model[name] = at;
            }
        }
        now = round == 1023 ? INT64_MAX : now + (rnd() % 1024);
        // Leave cascades partway through on alternate rounds.
        const uint32_t limit = round % 2 ? UINT32_MAX : 1;
        for (uint32_t i = 0; index.next() <= now && i < limit; ++i) {
            assert(++actions < 1000000);
            auto* e = index.step(now);
            if (!e) continue;
            ++fires;
            const std::string name(e->key().sv());
            assert(e->when <= now && model.at(name) == e->when);
            assert(index.erase(e->hash(), e->key()));
            model.erase(name);
        }
        if (round % 2) for (auto& [_, at] : model) assert(at > now);
        assert(index.size() == model.size());
    }
    assert(model.empty() && !index.memory_bytes() && fires);
    std::printf("PASS constant hash, mixed generations, %lu actions, %lu fires\n", actions, fires);
    for (uint64_t i = 0; i < n; ++i) {
        const Slice name(reinterpret_cast<const char*>(&i), sizeof i);
        assert(index.insert(i, name, 4096, 1));
    }
    assert(index.size() == n);
    std::printf("coincident arrivals=%lu calendar_bytes=%zu\n", n, index.memory_bytes());
    assert(index.next() == 4096);
    for (uint64_t i = 0; i < n; ++i) {
        auto* e = index.step(4096);
        assert(e && e->hash() == i && index.erase(e->hash(), e->key()));
    }
    assert(!index.size() && !index.memory_bytes() && !index.migrating());
    std::puts("PASS 1M coincident fires in FIFO order, zero debt");
}
