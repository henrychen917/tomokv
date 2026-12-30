// Which keys a FLUSH has detached. A flush takes its keys out of sight in one step, whatever their
// number; they stay in their slots until the reclaim has withdrawn them one by one. Each table has
// one index, for its slots. Owner only: a foreign reader follows only the separately owned words.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#include "../base/database_variant.h"
#include "../base/tomo_assert.h"

namespace tomo {

struct FlushFree {
    void operator()(void* p) const { std::free(p); }
};

// One database: a flush detaches the whole table. There are two maps of one bit per slot, one of
// the keys and one of the detached keys, and a flush exchanges them.
struct FlushMaps {
    static constexpr unsigned bits = 64;
    // Every nonzero word sets one bit in its parent. At most six words
    // locate a key even if one key has a table of 2^31 slots.
    struct Word {
        uint64_t generation[2];
    };
    std::unique_ptr<Word[], FlushFree> map;
    uint32_t offset[7]{};
    uint32_t count = 0, remaining = 0;
    uint8_t levels = 0, color = 0;

    size_t bytes() const { return map ? size_t(offset[levels]) * sizeof(Word) : 0; }
    bool init(uint32_t cap) {
        for (uint32_t n = cap; n > 1;) {
            n = (n + bits - 1) / bits;
            offset[levels + 1] = offset[levels] + n;
            ++levels;
        }
        map.reset(static_cast<Word*>(alloc_zeroed(offset[levels], sizeof(Word))));
        return map != nullptr;
    }
    void clear() {
        std::memset(map.get(), 0, size_t(offset[levels]) * sizeof(Word));
        count = remaining = 0;
    }
    static uint64_t bit(uint32_t i) { return uint64_t{1} << (i % bits); }
    uint32_t next_detached() const {
        uint32_t i = 0;
        for (unsigned level = levels; level; --level) {
            const auto word = map[offset[level - 1] + i].generation[!color];
            TOMO_ASSERT(word);
            i = i * bits + std::countr_zero(word);
        }
        return i;
    }
    bool hidden(uint32_t i, uint8_t) const { return map[i / bits].generation[!color] & bit(i); }
    void attach(uint32_t i, uint8_t, bool old = false) {
        if (old)
            ++remaining;
        else
            ++count;
        for (unsigned level = 0; level < levels; ++level) {
            auto& word = map[offset[level] + i / bits].generation[color ^ old];
            const auto before = word;
            word |= bit(i);
            if (before) break;
            i /= bits;
        }
    }
    void unlink(uint32_t i, uint8_t, bool old = false) {
        if (old)
            --remaining;
        else
            --count;
        for (unsigned level = 0; level < levels; ++level) {
            auto& word = map[offset[level] + i / bits].generation[color ^ old];
            word &= ~bit(i);
            if (word) break;
            i /= bits;
        }
    }
    void detach(int) {
        if (remaining) std::abort();
        remaining = std::exchange(count, 0);
        color ^= 1;
    }
};

// Several databases share the table, and a flush can name one of them. Each database has a color,
// and each slot one bit: the color of its database when the key came into the slot. A flush turns
// the color, and every key the database has in the table is detached. The keys themselves are found
// by the index of their database or slot by slot (FlatStore::next_detached).
struct FlushColors {
    static constexpr unsigned bits = 64;
    struct Map {
        uint32_t count[256];  // the keys of each database here that are not detached
        uint64_t color[4];    // one bit for each database
        uint64_t* slots() { return reinterpret_cast<uint64_t*>(this + 1); }
    };
    std::unique_ptr<Map, FlushFree> map;
    uint32_t words = 0;
    uint32_t remaining = 0;  // detached keys that are still in their slots
    uint32_t swept = 0;      // where the search slot by slot goes on

    size_t bytes() const { return map ? sizeof(Map) + size_t(words) * sizeof(uint64_t) : 0; }
    bool init(uint32_t cap) {
        words = (cap + bits - 1) / bits;
        map.reset(
            static_cast<Map*>(alloc_zeroed(1, sizeof(Map) + size_t(words) * sizeof(uint64_t))));
        return map != nullptr;
    }
    void clear() {
        std::memset(map.get(), 0, bytes());
        remaining = swept = 0;
    }
    bool color(uint8_t ns) const { return map->color[ns / bits] >> (ns % bits) & 1; }
    bool hidden(uint32_t i, uint8_t ns) const {
        return bool(map->slots()[i / bits] >> (i % bits) & 1) != color(ns);
    }
    void attach(uint32_t i, uint8_t ns, bool old = false) {
        auto& word = map->slots()[i / bits];
        word = (word & ~(uint64_t{1} << (i % bits))) | uint64_t{color(ns) != old} << (i % bits);
        if (old)
            ++remaining;
        else
            ++map->count[ns];
    }
    // The bit of an empty slot means nothing.
    void unlink(uint32_t, uint8_t ns, bool old = false) {
        if (old)
            --remaining;
        else
            --map->count[ns];
    }
    void detach(int ns) {
        if (remaining) std::abort();
        swept = 0;
        for (unsigned db = ns < 0 ? 0 : ns, end = ns < 0 ? 256 : ns + 1; db < end; ++db) {
            if (!map->count[db]) continue;
            remaining += std::exchange(map->count[db], 0);
            map->color[db / bits] ^= uint64_t{1} << (db % bits);
        }
    }
};

using FlushIndex = std::conditional_t<kSingleDatabase, FlushMaps, FlushColors>;
}  // namespace tomo
