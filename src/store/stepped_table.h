// The table behind every collection that outgrew its packed form: the members of a set, the fields
// of a hash, the members of a sorted set, the deadlines of fields.
//
// THE RULE: a table grows, shrinks and is rebuilt in bounded steps, and a collection that has lost
// its members has given their table back. It is the keyspace's own rule (FlatStore::make_slots,
// maybe_start_shrink), here once for all collections:
//   - Members and tombstones fill at most kLoadPct of the front table, the one that takes
//     insertions. When there is no room left, an empty table is installed in front of it. When
//     the members have become fewer than a quarter of what it may hold, the same.
//   - The new table is the smallest that is at least half empty. So growing doubles, losing members
//     halves, and a table that is full of tombstones gets one of its own size or a smaller one.
//   - The table behind is emptied by the writes that follow. Each looks at kSlotsPerWrite slots of
//     it, or at more if the room that is left asks for it: the slots that were not looked at yet,
//     over the writes of this kind that the front table takes before it has to change in turn.
//     The sizes above leave room to both sides, so that is never more than sixteen. One change is
//     therefore always finished when the next falls due (docs/design/tables-and-collections.md has the proof, and
//     tests/v13_tables_model.py tries every order of writes). That matters most when a collection
//     empties: its last members would otherwise keep a table that was sized for the first.
//   - A change that no write finishes, because nobody writes any more, is finished by the owner's
//     maintenance, as the keyspace's is (table_change_started, FlatStore::note_table_change).
// Until the table behind is empty, a lookup asks both.
//   - Growing is best effort. Without memory for a larger table members go on into the slots that are
//     free, and every further one asks for the table again. Only the last free slot stays: probes end
//     there. So a member is refused when there is no place for it, not when the table should be larger.
//
// Open addressing with linear probing, over slots that the collection defines (Kind). A free slot
// is all zero bytes, so installing a table is an alloc_zeroed and no walk. Owner thread only; no
// publication, no waiting. What can fail is asked for apart (prepare) and nothing after it fails.
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>
#include "../base/alloc.h"
#include "scan_index.h"

namespace tomo {

// Next cursor of a walk over homes in bit-reversed order (derivation in flatstore.h).
inline uint64_t scan_cursor_next(uint64_t cursor, uint64_t mask);

// One step of the change that a collection's table is in; true while there is more to do.
struct KvObj;
using TableStep = bool (*)(KvObj*);
// Set by a write that left a table behind with members in it, for the store that settles the write
// (FlatStore::recharge): it knows the key, and the table does not.
inline constinit thread_local TableStep table_change_started = nullptr;

// The numbers of the rule. They are ratios between things that scale together, so they hold on
// any machine and for any size of collection.
namespace table_rule {
// How full a table gets, in percent. Linear probing looks at (1 + 1/(1-a)^2)/2 slots to find that
// a member is absent: 2.5 at half full, 6 here, 13 at eight tenths. Less wastes memory.
inline constexpr uint32_t kLoadPct = 70;
// Slots of the table behind that a write looks at. The least that keeps ahead of the front table
// is two while a collection grows (the old size over seven tenths of it in new room), and with that
// a set that stops growing keeps two tables at most sizes. With eight a change is over after a
// fifth of the room, and moves at most eight members: as many trips to memory as the write that
// pays for them makes itself, on a fast machine and on a slow one.
inline constexpr uint32_t kSlotsPerWrite = 8;
inline constexpr uint32_t kMinCapacity = 8;
// So that a slot can be named in 31 bits, and no slot is named npos.
inline constexpr uint64_t kMaxCapacity = uint64_t{1} << 30;

// The members and tombstones that a table of this size may hold.
constexpr uint64_t limit(uint64_t capacity) {
    return capacity ? (capacity * kLoadPct - 1) / 100 : 0;
}
// The members at which it is left for a smaller one: growing leaves a table at half of
// kLoadPct, so a quarter is far enough away that a collection cannot swing between two sizes.
constexpr uint64_t sparse(uint64_t capacity) {
    return capacity > kMinCapacity ? capacity * kLoadPct / 400 : 0;
}
// The size to change to for a collection of `live` members that is about to hold `count`; 0 when
// there is none. The first half leaves the new table at least half empty, which gives the writes
// that follow time to empty the old one in either direction. A collection that is built at once
// (live is 0) gets exactly what it needs.
constexpr uint64_t size_for(uint64_t live, uint64_t count, uint64_t most = kMaxCapacity) {
    uint64_t capacity = std::bit_ceil(std::max<uint64_t>(2 * live, kMinCapacity));
    while (capacity <= most && limit(capacity) < count) capacity *= 2;
    if (capacity <= most) return capacity;
    return limit(most) >= count ? most : 0;
}
}  // namespace table_rule

struct FreeBlock {
    void operator()(void* p) const { std::free(p); }
};

// Kind:
//   Slot                          what the table stores; zero bytes are a free slot
//   free(slot), live(slot)        neither: a tombstone
//   home(slot)                    of a live slot: the hash whose low bits are its home
//   bury(slot), clear(slot)       makes it a tombstone, or free; its content is gone already
//   move(to, from)                `to` is not live; takes the content of `from`
//   maybe(slot, home)             optional: false when what the slot keeps of its home, or its not
//                                 being live, already says that it is not the one looked for
//   continue_change(object)       optional: a TableStep for the object that owns such a table
// A slot is named by its index and, in the top bit, by a mark of its table. The two tables have
// different marks and keep them when the front one falls behind, so that renames nothing.
// `moved(slot, name)` is told of every member that got a new name.
template <class Kind>
class SteppedTable {
public:
    using Slot = typename Kind::Slot;
    static constexpr uint32_t npos = std::numeric_limits<uint32_t>::max();

    // Only collections with a public cursor need to pin the index.
    static constexpr bool scannable = requires(const Slot& s) { Kind::row(s); };
    static ScanSlot entry(const Slot& s) {
        if (!Kind::live(s)) return {Kind::free(s) ? ScanSlot::empty : ScanSlot::tomb, 0};
        return {Kind::row(s), static_cast<uint32_t>(Kind::home(s))};
    }
    struct Table {
        std::unique_ptr<Slot[], std::conditional_t<scannable, RetireIndex, FreeBlock>> at;
        void preserve(uint32_t i) {
            if constexpr (scannable) {
                auto& index = at.get_deleter().index;
                if (__builtin_expect(bool(index), false)) {
                    if (index.use_count() == 1)
                        index.reset();
                    else
                        index->versions.preserve(i, [&] { return entry(at[i]); });
                }
            }
        }
        uint32_t cap = 0, live = 0, tombs = 0;
        uint32_t mark = 0;  // the top bit of its slots' names
        uint64_t bytes() const { return cap ? good_size(uint64_t(cap) * sizeof(Slot)) : 0; }
        uint32_t name(const Slot* slot) const { return static_cast<uint32_t>(slot - at.get()) | mark; }
        bool allocate(uint32_t capacity) {
            at.reset(capacity ? static_cast<Slot*>(alloc_zeroed(capacity, sizeof(Slot))) : nullptr);
            cap = at ? capacity : 0;
            live = tombs = 0;
            return cap != 0;
        }
        void release() {
            at.reset();
            cap = live = tombs = 0;
        }
    };

    uint32_t size() const { return size_; }
    bool changing() const { return behind().cap != 0; }
    // How many tables there have been; whoever keeps something per table compares it.
    uint32_t generation() const { return generation_; }
    // What the front table may hold.
    uint32_t room() const { return grow_at_; }
    // Both tables, in memory order: a place is no name, and changes with every table.
    uint32_t places() const { return front().cap + behind().cap; }
    uint32_t name_of(uint32_t place) const {
        return place < front().cap ? place | front().mark
                                   : (place - front().cap) | behind().mark;
    }
    uint64_t bytes() const { return bytes_; }

    Slot& operator[](uint32_t name) const { return holder(name).at[name & ~kMark]; }
    bool live_at(uint32_t name) const {
        const Table& table = holder(name);
        return (name & ~kMark) < table.cap && Kind::live(table.at[name & ~kMark]);
    }

    // The live slot with this home for which equal(slot) holds, by name, or npos.
    template <class Equal>
    uint32_t find(uint64_t home, Equal&& equal) const {
        if (!size_) return npos;
        if (const Slot* slot = probe(front(), home, equal)) return front().name(slot);
        if (__builtin_expect(!changing(), true)) return npos;
        const Slot* slot = probe(behind(), home, equal);
        return slot ? behind().name(slot) : npos;
    }
    // The same as a pointer, valid until the next write, for who needs the slot and not its name.
    template <class Equal>
    Slot* seek(uint64_t home, Equal&& equal) const {
        if (!size_) return nullptr;
        Slot* slot = probe(front(), home, equal);
        if (slot || __builtin_expect(!changing(), true)) return slot;
        return probe(behind(), home, equal);
    }

    // The room for `more` further members, made apart: an empty Growth when the front table has it, or has
    // to do. `frees` is what install() gives back. False: neither memory nor free slots.
    struct Growth {
        Table table;
        uint64_t frees = 0;
        explicit operator bool() const { return table.cap != 0; }
    };
    bool full(uint64_t more = 1) const { return size_ + front().tombs + more > grow_at_; }
    bool prepare(uint64_t more, Growth& growth) const {
        if (!full(more)) return true;
        if (growth.table.allocate(table_rule::size_for(size_, size_ + more))) {
            growth.frees = behind().bytes() + (size_ ? 0 : front().bytes());
            return true;
        }
        return size_ + front().tombs + more < front().cap;
    }
    template <class Moved>
    void install(Growth& growth, Moved&& moved) {
        if (!growth) return;
        // One change at a time. A single insertion never finds the last one unfinished; a command
        // that brings many members can. There are at most ten slots left per free slot, and there
        // are fewer free slots than members to come, so finishing costs each of them ten at most.
        if (changing()) advance(behind().cap, moved);
        change_to(growth.table);
    }

    // A slot for a member that the table does not hold; the caller fills it. There is room.
    template <class Moved>
    uint32_t take(uint64_t home, Moved&& moved) {
        if (changing()) {
            const uint32_t used = size_ + front().tombs;
            step(used < grow_at_ ? grow_at_ - used : 1, moved);
        }
        Table& table = front();
        const uint32_t mask = table.cap - 1;
        uint32_t at = static_cast<uint32_t>(home) & mask;
        while (Kind::live(table.at[at])) at = (at + 1) & mask;
        table.preserve(at);
        if (!Kind::free(table.at[at])) --table.tombs;
        ++table.live;
        ++size_;
        return at | table.mark;
    }

    // Before a writer changes the row number of a member without moving its slot.
    void renumbering(uint32_t name) { holder(name).preserve(name & ~kMark); }

    // The member in this slot leaves; its content is gone already.
    template <class Moved>
    void remove(uint32_t name, Moved&& moved) {
        Table& table = holder(name);
        const uint32_t mask = table.cap - 1;
        uint32_t at = name & ~kMark;
        table.preserve(at);
        if (Kind::free(table.at[(at + 1) & mask])) {
            // A tombstone sends probes on to the next slot. Here they would find it free: this slot
            // can be free itself, and then so can the tombstones that lead up to it. A table that
            // gains and loses members is rebuilt that much less often.
            for (;;) {
                Kind::clear(table.at[at]);
                at = (at - 1) & mask;
                if (Kind::free(table.at[at]) || Kind::live(table.at[at])) break;
                table.preserve(at);
                --table.tombs;
            }
        } else {
            Kind::bury(table.at[at]);
            ++table.tombs;
        }
        --table.live;
        --size_;
        if (changing()) step(size_ >= shrink_at_ ? size_ - shrink_at_ + 1 : 1, moved);
        if (__builtin_expect(size_ <= shrink_at_, false) && size_ && !changing()) {
            // Without the memory for a smaller table the larger one stays in use, and the next
            // removal asks again.
            Table smaller;
            if (smaller.allocate(table_rule::size_for(size_, size_ + 1))) change_to(smaller);
        }
    }

    // For a withdrawn table that is taken apart member by member: this one leaves, and nothing else
    // happens. No insertion and no lookup may follow.
    void forget(uint32_t name) {
        Kind::bury((*this)[name]);
        --holder(name).live;
        --size_;
    }

    // A write that changed no slot can still do its share of a change.
    template <class Moved>
    void nudge(Moved&& moved) {
        if (__builtin_expect(changing(), false)) advance(table_rule::kSlotsPerWrite, moved);
    }

    template <class Fn>
    void for_each(Fn&& fn) const {
        for (const Table& table : table_)
            for (uint32_t at = 0; at < table.cap; ++at)
                if (Kind::live(table.at[at])) fn(table.at[at], at | table.mark);
    }

    struct PinnedTable {
        std::shared_ptr<ScanIndex> owner;
        std::shared_ptr<PinnedRows<ScanSlot>::Version> version;
        const Slot* at = nullptr;
        uint32_t cap = 0, mark = 0;
        ScanSlot read(uint32_t i) const {
            if (const auto* saved = version->lookup(i)) return *saved;
            return entry(at[i]);
        }
    };
    struct Scan {
        PinnedTable first, back;
        uint32_t generation = 0;

        // Called once per slice, also before using a slot found by an earlier
        // slice. Array identity covers retirement, even if the generation wraps.
        bool current(const SteppedTable& table) const {
            return generation == table.generation() && first.at == table.front().at.get() &&
                   back.at == table.behind().at.get() &&
                   (!first.version || !first.version->has_saved()) &&
                   (!back.version || !back.version->has_saved());
        }
        uint64_t mask() const { return (back.cap ? std::min(first.cap, back.cap) : first.cap) - 1; }
        template <class Fn>
        uint64_t step(uint64_t cursor, Fn&& fn, uint64_t& homes, uint64_t& slots) const {
            return scan_pair(first, back, cursor, fn, homes, slots);
        }
    };
    Scan pin_scan() {
        auto pin = [](Table& t) -> PinnedTable {
            if (!t.cap) return {};
            auto& index = t.at.get_deleter().index;
            if (!index) index = std::make_shared<ScanIndex>();
            return {index, index->versions.pin(t.cap), t.at.get(), t.cap, t.mark};
        };
        return {pin(front()), pin(behind()), generation()};
    }

    // One step of a walk over homes, in the order that survives a change of table: every member
    // whose home it is, wherever probing put it. While there are two tables a step takes one home
    // of the smaller and the homes of the larger one that it splits into, as Redis's dictScan
    // does. A member that is there for the whole walk is reported, at times twice. fn(slot, name).
    template <class Fn>
    uint64_t scan_step(uint64_t cursor, Fn&& fn, uint64_t& homes, uint64_t& slots) const {
        return scan_pair(front(), behind(), cursor, fn, homes, slots);
    }
    // The same identities as Scan::step, straight from the slots.
    template <class Fn>
    uint64_t scan_rows(uint64_t cursor, Fn&& fn, uint64_t& homes, uint64_t& slots) const {
        return scan_step(cursor, [&](const Slot& s, uint32_t name) { fn(Kind::row(s), name); },
                         homes, slots);
    }
    // The mask of the homes that a step names: for a member that is not in the table yet.
    uint64_t scan_mask() const {
        return (changing() ? std::min(front().cap, behind().cap) : front().cap) - 1;
    }

private:
    static constexpr uint32_t kMark = uint32_t{1} << 31;

    Table& front() { return table_[0]; }
    const Table& front() const { return table_[0]; }
    Table& behind() { return table_[1]; }
    const Table& behind() const { return table_[1]; }
    // The table that a name belongs to.
    Table& holder(uint32_t name) { return table_[(name ^ front().mark) >> 31]; }
    const Table& holder(uint32_t name) const { return table_[(name ^ front().mark) >> 31]; }

    // A table is never full, so a probe ends at a free slot.
    template <class Equal>
    static Slot* probe(const Table& table, uint64_t home, Equal& equal) {
        const uint32_t mask = table.cap - 1;
        for (uint32_t at = static_cast<uint32_t>(home) & mask;; at = (at + 1) & mask) {
            Slot& slot = table.at[at];
            if (maybe(slot, home) && equal(slot)) return &slot;
            if (Kind::free(slot)) return nullptr;
        }
    }
    static bool maybe(const Slot& slot, uint64_t home) {
        if constexpr (requires { Kind::maybe(slot, home); }) return Kind::maybe(slot, home);
        else return Kind::live(slot);
    }
    // Live and pinned steps advance by exactly the same group of homes.
    template <class Part, class Fn>
    static uint64_t scan_pair(const Part& first, const Part& back, uint64_t cursor,
                              Fn& fn, uint64_t& homes, uint64_t& slots) {
        if (!back.cap) {
            const uint64_t mask = first.cap - 1;
            slots += scan_home(first, static_cast<uint32_t>(cursor & mask), fn);
            ++homes;
            return scan_cursor_next(cursor, mask);
        }
        const bool grown = back.cap < first.cap;
        const Part& small = grown ? back : first;
        const Part& large = grown ? first : back;
        const uint64_t narrow = small.cap - 1, wide = large.cap - 1;
        slots += scan_home(small, static_cast<uint32_t>(cursor & narrow), fn);
        ++homes;
        do {
            slots += scan_home(large, static_cast<uint32_t>(cursor & wide), fn);
            ++homes;
            cursor = scan_cursor_next(cursor, wide);
        } while (cursor & (narrow ^ wide));
        return cursor;
    }
    template <class Fn>
    static uint64_t scan_home(const PinnedTable& table, uint32_t home, Fn& fn) {
        const uint32_t mask = table.cap - 1;
        uint64_t looked = 1;
        for (uint32_t at = home;; at = (at + 1) & mask, ++looked) {
            const auto slot = table.read(at);
            if (slot.row == ScanSlot::empty) return looked;
            if (slot.row != ScanSlot::tomb && (slot.hash & mask) == home)
                fn(slot.row, at | table.mark);
        }
    }
    template <class Fn>
    static uint64_t scan_home(const Table& table, uint32_t home, Fn& fn) {
        const uint32_t mask = table.cap - 1;
        uint64_t looked = 1;
        for (uint32_t at = home; !Kind::free(table.at[at]); at = (at + 1) & mask, ++looked)
            if (Kind::live(table.at[at]) &&
                (static_cast<uint32_t>(Kind::home(table.at[at])) & mask) == home)
                fn(table.at[at], at | table.mark);
        return looked;
    }

    void change_to(Table& next) {
        next.mark = front().mark ^ kMark;
        std::swap(front(), behind());  // nothing was behind it
        std::swap(front(), next);
        cursor_ = 0;
        ++generation_;
        grow_at_ = table_rule::limit(front().cap);
        shrink_at_ = table_rule::sparse(front().cap);
        if (!behind().live) {
            behind().release();
        } else if constexpr (requires { &Kind::continue_change; }) {
            table_change_started = &Kind::continue_change;
        }
        bytes_ = front().bytes() + behind().bytes();
    }

    // One write's share: enough slots that `room` writes, this one included, see all of them.
    template <class Moved>
    void step(uint32_t room, Moved& moved) {
        const uint32_t left = behind().cap - cursor_;
        advance(std::max(table_rule::kSlotsPerWrite, (left + room - 1) / room), moved);
    }
    // Looks at the next slots of the table behind and moves the members it finds. Doubling or
    // halving sends neighbours to neighbours, so both tables are walked in memory order.
    template <class Moved>
    void advance(uint32_t slots, Moved& moved) {
        Table& from = behind();
        Table& to = front();
        const uint32_t mask = to.cap - 1;
        for (uint32_t end = cursor_ + std::min(slots, from.cap - cursor_); cursor_ < end && from.live;
             ++cursor_) {
            Slot& slot = from.at[cursor_];
            if (!Kind::live(slot)) continue;
            uint32_t at = static_cast<uint32_t>(Kind::home(slot)) & mask;
            while (Kind::live(to.at[at])) at = (at + 1) & mask;
            if (!Kind::free(to.at[at])) --to.tombs;
            from.preserve(cursor_);
            to.preserve(at);
            Kind::move(to.at[at], slot);
            Kind::bury(slot);  // probes of this table go on past it
            ++from.tombs;
            --from.live;
            ++to.live;
            moved(to.at[at], at | to.mark);
        }
        if (from.live) return;
        from.release();
        cursor_ = 0;
        bytes_ = to.bytes();
    }

    Table table_[2];           // the front table, and the one behind it while that has members
    uint32_t cursor_ = 0;      // the table behind holds no member before this slot
    uint32_t size_ = 0;        // members, in both
    uint32_t grow_at_ = 0;     // limit() and sparse() of the front table
    uint32_t shrink_at_ = 0;
    uint32_t generation_ = 0;
    uint64_t bytes_ = 0;
};

// An array that grows without moving what it holds: segments of 8, 16, 32... elements, each as
// large as all before it. For what a table is read by in another order (the dense index of a set,
// the rows of a hash, the heap of field deadlines), where doubling one block would copy an
// element per member in one step. Elements are plain bytes; new ones are not initialized.
template <class T>
class SegmentedArray {
    static constexpr uint32_t kFirst = table_rule::kMinCapacity;
    static_assert(std::is_trivially_copyable_v<T> && std::has_single_bit(kFirst));
    static constexpr int kShift = std::bit_width(kFirst);
    using Segment = std::unique_ptr<T[], FreeBlock>;
    std::vector<Segment> segments_;
    uint64_t bytes_ = 0;

    static size_t segments_for(uint64_t n) { return std::bit_width((n + kFirst - 1) / kFirst); }
    static uint64_t segment_bytes(size_t i) { return good_size((uint64_t(kFirst) << i) * sizeof(T)); }
    void account() {
        bytes_ = segments_.capacity() ? good_size(segments_.capacity() * sizeof(Segment)) : 0;
        for (size_t i = 0; i < segments_.size(); ++i) bytes_ += segment_bytes(i);
    }

public:
    T& operator[](uint32_t i) const {
        const uint32_t at = i + kFirst;
        const int segment = std::bit_width(at) - kShift;
        return segments_[segment][at ^ (kFirst << segment)];
    }
    // Including the list of segments, which has at most 28 entries.
    uint64_t bytes() const { return bytes_; }

    // Room for n elements, made apart; installing it cannot fail. `adds`: by how much bytes() grows.
    struct Growth {
        std::vector<Segment> list, made;
        uint64_t adds = 0;
    };
    bool prepare(uint64_t n, Growth& growth) const try {
        const size_t have = segments_.size(), need = segments_for(n);
        if (need <= have) return true;
        growth.list.reserve(need);
        growth.made.reserve(need - have);
        growth.adds = good_size(growth.list.capacity() * sizeof(Segment)) -
                      (segments_.capacity() ? good_size(segments_.capacity() * sizeof(Segment)) : 0);
        for (size_t i = have; i < need; ++i) {
            Segment segment(static_cast<T*>(std::malloc(segment_bytes(i))));
            if (!segment) return false;
            growth.made.push_back(std::move(segment));
            growth.adds += segment_bytes(i);
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
    void install(Growth& growth) noexcept {
        if (growth.made.empty()) return;
        for (auto& segment : segments_) growth.list.push_back(std::move(segment));
        for (auto& segment : growth.made) growth.list.push_back(std::move(segment));
        segments_ = std::move(growth.list);
        growth.made.clear();
        account();
    }
    bool reserve(uint64_t n) {
        if (segments_for(n) <= segments_.size()) return true;
        Growth growth;
        if (!prepare(n, growth)) return false;
        install(growth);
        return true;
    }
    // Gives back the segments that n elements do not need.
    void fit(uint64_t n) {
        const size_t need = segments_for(n);
        if (segments_.size() <= need) return;
        segments_.resize(need);
        account();
    }
};

}  // namespace tomo
