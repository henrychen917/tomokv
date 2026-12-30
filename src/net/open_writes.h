// The keys that the last commands of one connection write, or look at to decide whether to write: for the
// reads over several keys behind them (own_writes_open, cmd/scatter_engine.inc). Such a read waits while
// one is under way. Of an MSET that is over it has to see all, too: its ticket can lie above the
// watermark (what other commands have made or found every cut covers, Client::seen). So a key stays here
// until every read has such a cut. A connection keeps this from the first such read on. IO owner only.
//
// A ring of keys in the order of their commands, and for each bucket of hashes its newest key; every key
// names the one before it in its bucket. Commands retire in their order, so what can be forgotten is
// the old end of the ring. Nothing is ever taken out: a chain ends where the ring begins. Positions
// have 16 bits and come round. An old one can then look like one in the ring, which costs a step:
// what counts is the hash, and every step goes back.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include "../base/geometry.h"

namespace tomo {

enum class OwnWrite : uint8_t { None, Over, UnderWay };

class OpenWrites {
    struct Key {
        uint64_t hash;
        uint32_t command;  // its number on the connection
        uint16_t before;   // position of the key before it in the bucket
    };
    static constexpr uint32_t kMost = 1u << 15;  // keys in the ring: half of the positions
    static constexpr uint32_t kBuckets = 4;      // for each place in the ring, so that few keys share one
    std::unique_ptr<Key[]> keys_;
    std::unique_ptr<uint16_t[]> newest_;  // position, by hash
    uint32_t mask_ = 0;
    uint16_t begin_ = 1, end_ = 1;  // positions; what is under way lies between them
    uint64_t unknown_ = 0;          // one past the newest command whose keys nobody knows, 0 = forgotten
    uint64_t ticket_;               // the highest of an MSET that is over

    uint32_t held() const { return static_cast<uint16_t>(end_ - begin_); }
    uint16_t& newest(uint64_t hash) const { return newest_[hash & (kBuckets * (mask_ + 1) - 1)]; }
    bool grow(uint32_t room) {
        if (room > kMost) return false;
        const uint32_t size = std::bit_ceil(room);
        std::unique_ptr<Key[]> keys(new (std::nothrow) Key[size]);
        std::unique_ptr<uint16_t[]> heads(new (std::nothrow) uint16_t[kBuckets * size]());
        if (!keys || !heads) return false;
        keys_.swap(keys);
        newest_.swap(heads);
        const uint16_t from = begin_, to = end_;
        const uint32_t old = mask_;
        mask_ = size - 1;
        begin_ = end_ = 1;
        for (uint16_t at = from; at != to; ++at) put(keys[at & old].command, keys[at & old].hash);
        return true;
    }
    static bool over(uint32_t command, uint64_t oldest) {
        return static_cast<int32_t>(command - static_cast<uint32_t>(oldest)) < 0;
    }
    template <typename Executed>
    [[gnu::noinline]] OwnWrite in_bucket(uint64_t oldest, uint64_t hash, uint16_t at, Executed& executed) const {
        OwnWrite found = OwnWrite::None;
        // Each step goes back, so it ends.
        for (uint32_t left = held(); static_cast<uint16_t>(at - begin_) < left; at = keys_[at & mask_].before) {
            left = static_cast<uint16_t>(at - begin_);
            const Key& key = keys_[at & mask_];
            if (key.hash != hash) continue;
            found = OwnWrite::Over;
            if (over(key.command, oldest)) break;
            if (!executed(key.command)) return OwnWrite::UnderWay;
        }
        return found;
    }
    void put(uint32_t command, uint64_t hash) {
        uint16_t& head = newest(hash);
        keys_[end_ & mask_] = {hash, command, head};
        head = end_++;
    }

public:
    // `next`: the number of the command that comes next. Nobody has written down what those before it write.
    // `drawn`: no ticket of one that is over is higher.
    OpenWrites(uint64_t next, uint64_t drawn) : unknown_(next), ticket_(drawn) {}

    // Once, at construction. The IO owner can still identify the writes in live slots. While
    // filling the empty ring, add() can grow it without settling anything: all entries are live.
    // Restore the retired prefix afterwards. Its keys are gone and its ticket may exceed the cut.
    template <typename Record>
    void identify(uint64_t oldest, Record&& record) {
        const uint64_t next = unknown_;
        unknown_ = 0;
        for (uint64_t id = oldest; id != next; ++id) record(id);
        if (!unknown_) unknown_ = oldest;
    }

    uint64_t ticket() const { return ticket_; }
    void mset_over(uint64_t ticket) { ticket_ = ticket_ < ticket ? ticket : ticket_; }
    // Forgets the commands below `oldest`, the oldest one under way. For a caller that knows that every
    // read from now on has a cut at ticket() or above.
    void forget(uint64_t oldest) {
        while (begin_ != end_ && over(keys_[begin_ & mask_].command, oldest)) ++begin_;
        if (unknown_ <= oldest) unknown_ = 0;
    }
    bool empty() const { return begin_ == end_ && !unknown_; }
    // IO owner, between commands of a silent connection. Even a retired MSET can be above the
    // watermark. Keep its exact keys until every future cut covers it. Then all are forgettable,
    // so drop both arrays without walking them. The next write records its keys as usual.
    void release_idle(uint64_t watermark) {
        if (keys_ && ticket_ <= watermark) *this = OpenWrites(0, ticket_);
    }
    // The commands that name one of these keys, or that may. UnderWay: one of them has not been executed. The
    // caller knows that of a command that has not retired: executed(number). To wait until it has retired
    // would send its replies without those of the read, and a pipeline cut in two stays cut (wblat::joins).
    template <typename HashAt, typename Executed>
    OwnWrite find(uint64_t oldest, uint32_t count, HashAt&& hash_at, Executed&& executed) const {
        if (unknown_ > oldest) return OwnWrite::UnderWay;
        OwnWrite found = unknown_ ? OwnWrite::Over : OwnWrite::None;
        const uint32_t held = this->held();
        if (!held) return found;
        const uint16_t* const heads = newest_.get();
        const uint64_t buckets = kBuckets * (mask_ + 1) - 1;
        const uint16_t begin = begin_;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t hash = hash_at(i);
            const uint16_t head = heads[hash & buckets];
            if (__builtin_expect(static_cast<uint16_t>(head - begin) >= held, true)) continue;
            const OwnWrite one = in_bucket(oldest, hash, head, executed);
            if (one == OwnWrite::UnderWay) return one;
            if (one == OwnWrite::Over) found = one;
        }
        return found;
    }

    // The keys of the command that comes next. Without memory, or beyond kMost, they count as not known. The
    // ring grows for what is under way only, so before that `settle` sees to it that the rest can be forgotten.
    template <typename HashAt, typename Settle>
    void add(uint64_t oldest, uint64_t command, uint32_t count, HashAt&& hash_at, Settle&& settle) {
        const uint32_t size = keys_ ? mask_ + 1 : 0;
        if (__builtin_expect(held() + count > size, false)) {
            settle();
            forget(oldest);
            const uint32_t room = held() + count;
            if (room > size && !grow(room > kRobWindow ? room : kRobWindow)) return add_unknown(command);
        }
        for (uint32_t i = 0; i < count; ++i) put(static_cast<uint32_t>(command), hash_at(i));
    }
    void add_unknown(uint64_t command) { unknown_ = command + 1; }

    size_t bytes() const { return keys_ ? size_t(mask_ + 1) * (sizeof(Key) + kBuckets * sizeof(uint16_t)) : 0; }
};

}  // namespace tomo
