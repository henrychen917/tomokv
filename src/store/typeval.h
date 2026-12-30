// typeval.h — collection values and their compact encoding.
//
// Included normally by kvobj.h, command handlers and persistence code. External collection
// wrappers own the representations below; small collections can instead live in a KvObj tail.
// The outer Type tag selects destruction/accounting without a base-class vtable. Mutating a
// resident collection requires shard ownership; private construction requires caller exclusivity.
// These containers supply no cross-thread publication or reclamation barrier.
#pragma once
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include "../base/alloc.h"
#include "../base/numeric.h"
#include "../base/slice.h"
#include "pinned_rows.h"
#include "stepped_table.h"

namespace tomo {

inline size_t string_heap_bytes(const std::string& s) {
    return s.capacity() <= std::string{}.capacity() ? 0 : good_size(s.capacity() + 1);
}

// Redis-compatible starting points. Lists are the one intentional translation: Redis/Valkey's
// default -2 is an 8 KiB listpack NODE budget rather than an element-length limit. A single Compact
// is our whole small list, so list.max_value is its aggregate payload budget and max_entries is
// unlimited. List callers must use CompactValue::list_fits(), not compact_fits().
struct CompactLimit {
    uint32_t max_entries;
    uint32_t max_value;
};

// Redis list-max-listpack-size is signed: negative values select 4/8/16/32/64 KiB,
// values below -5 clamp to 64 KiB, zero allows one element, positives bound the count.
// Count mode retains the reference's 8 KiB safety ceiling. The small representation keeps
// aggregate payload accounting, so -2 selects TypeLimits' default 8 KiB list budget.
inline constexpr CompactLimit list_compact_limit(int32_t fill) {
    if (fill < 0) {
        const uint32_t level = fill < -5 ? 5 : static_cast<uint32_t>(-fill);
        return {UINT32_MAX, uint32_t{2048} << level};
    }
    return {fill == 0 ? 1u : static_cast<uint32_t>(fill), 8192};
}

struct TypeLimits {
    CompactLimit hash{512, 64};
    CompactLimit list{std::numeric_limits<uint32_t>::max(), 8 * 1024};
    CompactLimit set{128, 64};
    CompactLimit zset{128, 64};
    uint32_t set_intset_max_entries = 512;
};

// Stream node budgets are roll-over limits, not compact-promotion thresholds. Zero disables the
// corresponding axis, matching Redis's stream-node-max-* knobs.
struct StreamLimits {
    uint32_t node_max_bytes = 4096;
    uint32_t node_max_entries = 100;
};

struct StreamID {
    uint64_t ms = 0;
    uint64_t seq = 0;
};

struct StreamHeader {
    StreamID base_id{};
    StreamID last_id{};
    StreamID max_deleted_entry_id{};
    uint64_t entries_added = 0;
};
static_assert(sizeof(StreamHeader) == 56, "stream packed header must remain 56 bytes");

// Owns a gap-at-the-ends byte vector of [ULEB128 payload length][payload] entries, with no
// container header/back-length. Caller-serialized use is required, on the collection's owner or
// during private construction. No atomics publish its storage. The circular offset index is
// allocated after kIndexCutover entries and retained until clear; interior mutations move suffixes.
// Every mutation can invalidate borrowed Entry slices/offsets, even a failed growth sequence that
// has already relocated the buffer. Input slices must survive relocation and not alias writes;
// encoded spans must fit uint32_t. Checked bounds/allocation failures return false; no retry/wait
// is performed. Vector copying/allocation outside those guarded paths can still throw.
class Compact {
public:
    static constexpr uint32_t kIndexCutover = 16;
    // Borrowed payload and absolute buffer coordinates, valid until the next mutation.
    struct Entry {
        Slice value;
        uint32_t offset = 0;
        uint32_t span = 0;  // varint + payload
        uint32_t index = 0;
    };

    // Borrows its Compact; dereference/advance require a current, non-end position. No lifetime
    // retention or mutation detection is provided. The entry under the cursor is decoded once, when
    // the cursor arrives: reading it and stepping past it both use that one decode, so a walk
    // costs one decode per entry.
    class Iterator {
    public:
        Iterator() = default;
        // By reference, valid until the next step: the decode has just written the entry field by
        // field, and a copy of the whole would have to wait for all of those writes.
        const Entry& operator*() const { return entry_; }
        Iterator& operator++() {
            logical_ += entry_.span;
            index_++;
            arrive();
            return *this;
        }
        bool operator==(const Iterator& rhs) const {
            return owner_ == rhs.owner_ && index_ == rhs.index_;
        }
        bool operator!=(const Iterator& rhs) const { return !(*this == rhs); }

    private:
        friend class Compact;
        Iterator(const Compact* owner, uint32_t index, uint32_t logical)
            : owner_(owner), index_(index), logical_(logical) {
            arrive();
        }
        // At the end, or on bytes that do not decode, the entry is empty with a zero span, as a
        // failed decode always left it.
        void arrive() {
            if (!owner_->at_known_offset(logical_, index_, entry_)) entry_ = Entry{};
        }
        const Compact* owner_ = nullptr;
        uint32_t index_ = 0;
        uint32_t logical_ = 0;
        Entry entry_;
    };

    uint32_t size() const { return entries_; }
    uint64_t payload_bytes() const { return payload_bytes_; }
    size_t encoded_bytes() const { return end_ - begin_; }
    // Logical offset of an entry (0 = first byte). Entry.offset is ABSOLUTE (buffer-internal);
    // public offset-taking APIs use LOGICAL coordinates. The private three-argument decode takes
    // an absolute offset plus index; its two-argument overload accepts a logical offset. Zset's
    // ordered inserts use logical(), the only sanctioned conversion between the spaces; never
    // derive a logical offset from Entry.offset directly.
    uint32_t logical(const Entry& entry) const { return entry.offset - begin_; }
    size_t capacity_bytes() const {
        return (data_.capacity() ? good_size(data_.capacity()) : 0) +
               (offsets_.capacity() ? good_size(offsets_.capacity() * sizeof(uint32_t)) : 0);
    }
    bool empty() const { return entries_ == 0; }
    const uint8_t* data() const { return data_.data() + begin_; }
    // The same entries as one of Redis's listpacks, with its header and its end mark. Lists tell by
    // it which form they report. All entries are counted when it is first asked for. From then on
    // every change keeps the count by the entries that it adds and removes.
    uint64_t listpack_bytes() const {
        if (listpack_) return listpack_;
        uint64_t bytes = kListpackFrame;
        for (const Entry& entry : *this) bytes += listpack_entry_bytes(entry.value);
        if (bytes <= std::numeric_limits<uint32_t>::max()) listpack_ = static_cast<uint32_t>(bytes);
        return bytes;
    }
    bool listpack_counted() const { return listpack_ != 0; }
    static constexpr uint32_t kListpackFrame = 7;  // a header of six bytes and the end mark
    // A number in its canonical spelling takes the few bytes that it needs, any text its length and a
    // header of one, two or five bytes; and either a length for walking back, seven bits to a byte.
    static uint32_t listpack_entry_bytes(Slice value) {
        uint64_t encoded = uint64_t{value.n} + (value.n < 64 ? 1 : value.n < 4096 ? 2 : 5);
        int64_t number;
        if (value.n && (value.p[0] == '-' || (value.p[0] >= '0' && value.p[0] <= '9')) &&
            parse_canonical_i64(value, number))
            encoded = number >= 0 && number <= 127                 ? 1
                      : number >= -4096 && number <= 4095          ? 2
                      : number >= INT16_MIN && number <= INT16_MAX ? 3
                      : number >= -8388608 && number <= 8388607    ? 4
                      : number >= INT32_MIN && number <= INT32_MAX ? 5
                                                                   : 9;
        const uint32_t back = encoded <= 127        ? 1
                              : encoded < 16383     ? 2
                              : encoded < 2097151   ? 3
                              : encoded < 268435455 ? 4
                                                    : 5;
        return static_cast<uint32_t>(encoded) + back;
    }

    static uint32_t entry_encoded_size(uint32_t payload_size) {
        return varint_size(payload_size) + payload_size;
    }

    Iterator begin() const { return Iterator(this, 0, 0); }
    Iterator end() const { return Iterator(this, entries_, end_ - begin_); }

    bool at(uint32_t index, Entry& out) const {
        if (index >= entries_) return false;
        if (!offsets_.empty()) return decode(offset_at(index), index, out);
        uint32_t offset = begin_;
        for (uint32_t i = 0; i <= index; i++) {
            if (!decode(offset, i, out)) return false;
            if (i != index) offset += out.span;
        }
        return true;
    }
    bool first(Entry& out) const { return at(0, out); }
    bool last(Entry& out) const { return entries_ && at(entries_ - 1, out); }
    bool next(const Entry& cur, Entry& out) const {
        if (cur.index + 1 >= entries_) return false;
        Entry checked;
        return decode(cur.offset, cur.index, checked) && checked.span == cur.span &&
               decode(cur.offset + cur.span, cur.index + 1, out);
    }

    // Sequential cursors already know both coordinates. Avoid sending them through the arbitrary
    // logical-offset lookup, which intentionally rescans while the lazy side index is absent.
    bool at_known_offset(uint32_t logical, uint32_t index, Entry& out) const {
        return index < entries_ && logical < end_ - begin_ && decode(begin_ + logical, index, out);
    }

    bool append(Slice value) {
        if (entries_ == std::numeric_limits<uint32_t>::max()) return false;
        const uint32_t hdr = varint_size(value.n);
        const uint32_t span = hdr + value.n;
        if (!ensure_space(0, span) || !ensure_offset_space(entries_ + 1)) return false;
        encode_varint(data_.data() + end_, value.n);
        if (value.n) std::memcpy(data_.data() + end_ + hdr, value.p, value.n);
        offset_push_back(end_);
        end_ += span;
        entries_++;
        payload_bytes_ += value.n;
        listpack_adds(value);
        return true;
    }

    // Room at one end for `more` further entries of `encoded` bytes together (their length
    // prefixes included), taken in one step by whoever knows what is coming: the entries that follow
    // there cannot fail, and neither grow the buffer nor move what is in it.
    bool reserve(bool front, uint32_t more, uint64_t encoded) {
        if (encoded > std::numeric_limits<uint32_t>::max() ||
            more > std::numeric_limits<uint32_t>::max() - entries_)
            return false;
        const auto bytes = static_cast<uint32_t>(encoded);
        return ensure_space(front ? bytes : 0, front ? 0 : bytes) &&
               ensure_offset_space(entries_ + more);
    }
    bool reserve_append(uint32_t more, uint64_t encoded) { return reserve(false, more, encoded); }
    // What capacity_bytes() is after that, for asking whether there may be so much.
    size_t capacity_with(uint32_t more, uint64_t encoded) const {
        const uint64_t bytes = encoded_bytes() + encoded, entries = uint64_t{entries_} + more;
        const bool indexed = !offsets_.empty() || entries > kIndexCutover;
        return (bytes > data_.size() ? grown_bytes(data_.size(), bytes)
                : data_.capacity()   ? good_size(data_.capacity())
                                     : 0) +
               (indexed && entries > offsets_.size()
                    ? grown_entries(offsets_.size(), entries) * sizeof(uint32_t)
                : offsets_.capacity() ? good_size(offsets_.capacity() * sizeof(uint32_t))
                                      : 0);
    }

    bool prepend(Slice value) {
        if (entries_ == std::numeric_limits<uint32_t>::max()) return false;
        const uint32_t hdr = varint_size(value.n);
        const uint32_t span = hdr + value.n;
        if (!ensure_space(span, 0) || !ensure_offset_space(entries_ + 1)) return false;
        begin_ -= span;
        encode_varint(data_.data() + begin_, value.n);
        if (value.n) std::memcpy(data_.data() + begin_ + hdr, value.p, value.n);
        offset_push_front(begin_);
        entries_++;
        payload_bytes_ += value.n;
        listpack_adds(value);
        return true;
    }

    // Insert at a LOGICAL entry boundary. Set's integer compact uses this to retain numeric order;
    // the offset is derived arithmetically from its fixed-width entries. As with every Compact
    // mutation, prior Entries are invalidated.
    // Maintain both the two-ended byte buffer and its optional circular index. offset_slot takes
    // modulo offsets_.size(), so guard every offset_at/offset_set with !offsets_.empty() to avoid
    // division by zero; ensure_offset_space may create the index during this insert. ensure_space
    // may move begin_, so recompute the splice from at_index after both calls and update every
    // shifted offset. Index fix-up is O(entries), bounded by the caller's compact limits; byte
    // movement is O(bytes).
    bool insert(uint32_t logical, Slice value) {
        if (entries_ == std::numeric_limits<uint32_t>::max()) return false;
        if (logical == end_ - begin_) return append(value);
        const uint32_t offset = logical;
        Entry boundary;
        if (!decode(offset, boundary)) return false;
        const uint32_t at_index = boundary.index;
        const uint32_t hdr = varint_size(value.n);
        const uint32_t span = hdr + value.n;
        if (!ensure_space(0, span) || !ensure_offset_space(entries_ + 1)) return false;
        uint8_t* base = data_.data();
        // ensure_space may have shifted begin_; recompute the splice point from the entry index.
        Entry splice;
        if (!at(at_index, splice)) return false;
        const uint32_t off = splice.offset;
        listpack_adds(value);
        std::memmove(base + off + span, base + off, end_ - off);
        encode_varint(base + off, value.n);
        if (value.n) std::memcpy(base + off + hdr, value.p, value.n);
        end_ += span;
        entries_++;
        payload_bytes_ += value.n;
        // Index fix-up: one new slot at the back, then slide [at_index, entries_-1) up by one
        // position and shift their byte offsets by span; finally place the new entry's offset.
        if (!offsets_.empty()) {
            for (uint32_t i = entries_ - 1; i > at_index; i--)
                offset_set(i, offset_at(i - 1) + span);
            offset_set(at_index, off);
        }
        return true;
    }

    bool replace(const Entry& old_entry, Slice value) {
        Entry checked;
        if (!at(old_entry.index, checked) || checked.offset != old_entry.offset ||
            checked.span != old_entry.span)
            return false;

        const uint32_t hdr = varint_size(value.n);
        const uint32_t new_span = hdr + value.n;
        const uint32_t old_span = checked.span;
        if (new_span > old_span) {
            if (!ensure_space(0, new_span - old_span)) return false;
            if (!at(old_entry.index, checked)) return false;  // ensure_space may relocate.
        }

        listpack_drops(checked.value);
        listpack_adds(value);
        uint8_t* base = data_.data();
        const uint32_t tail = end_ - checked.offset - old_span;
        if (new_span != old_span) {
            std::memmove(base + checked.offset + new_span, base + checked.offset + old_span, tail);
            const int64_t delta = static_cast<int64_t>(new_span) - old_span;
            if (!offsets_.empty())
                for (uint32_t i = checked.index + 1; i < entries_; i++)
                    offset_set(i,
                               static_cast<uint32_t>(static_cast<int64_t>(offset_at(i)) + delta));
            end_ = static_cast<uint32_t>(static_cast<int64_t>(end_) + delta);
        }
        encode_varint(base + checked.offset, value.n);
        if (value.n) std::memcpy(base + checked.offset + hdr, value.p, value.n);
        payload_bytes_ = payload_bytes_ - checked.value.n + value.n;
        return true;
    }

    bool insert_before(const Entry& entry, Slice value) {
        return insert_at(entry.index, entry, value, false);
    }
    bool insert_after(const Entry& entry, Slice value) {
        return insert_at(entry.index + 1, entry, value, true);
    }

    bool erase(const Entry& entry) {
        Entry checked;
        if (!at(entry.index, checked) || checked.offset != entry.offset ||
            checked.span != entry.span)
            return false;
        const uint32_t tail = end_ - checked.offset - checked.span;
        listpack_drops(checked.value);
        std::memmove(data_.data() + checked.offset, data_.data() + checked.offset + checked.span,
                     tail);
        if (!offsets_.empty())
            for (uint32_t i = checked.index + 1; i < entries_; i++)
                offset_set(i - 1, offset_at(i) - checked.span);
        end_ -= checked.span;
        entries_--;
        payload_bytes_ -= checked.value.n;
        return true;
    }

    bool pop_front(uint32_t* payload_size = nullptr) {
        Entry entry;
        if (!first(entry)) return false;
        if (payload_size) *payload_size = entry.value.n;
        listpack_drops(entry.value);
        begin_ += entry.span;
        offset_pop_front();
        entries_--;
        payload_bytes_ -= entry.value.n;
        if (!entries_) begin_ = end_;
        return true;
    }

    bool pop_back(uint32_t* payload_size = nullptr) {
        Entry entry;
        if (!last(entry)) return false;
        if (payload_size) *payload_size = entry.value.n;
        listpack_drops(entry.value);
        end_ = entry.offset;
        entries_--;
        payload_bytes_ -= entry.value.n;
        if (!entries_) begin_ = end_;
        return true;
    }

    // Erase the half-open LOGICAL byte interval [first_logical,last_logical). Both bounds must be
    // entry boundaries of the current container (last_logical == encoded_bytes() erases the tail).
    // ZREMRANGEBY{RANK,SCORE,LEX} on compact zsets. Accounting walks only the removed entries; the
    // index fix-up slides the surviving tail slots down, same O(entries) bound as insert.
    bool erase_range(uint32_t first_logical, uint32_t last_logical) {
        if (first_logical > last_logical || last_logical > end_ - begin_) return false;
        if (first_logical == last_logical) return true;
        Entry head;
        if (!decode(first_logical, head)) return false;
        const uint32_t first_abs = begin_ + first_logical;
        const uint32_t last_abs = begin_ + last_logical;
        uint32_t removed = 0, packed = 0;
        uint64_t payload = 0;
        uint32_t off = first_abs;
        while (off < last_abs) {
            Entry e;
            if (!decode(off - begin_, e) || e.offset + e.span > last_abs) return false;
            removed++;
            payload += e.value.n;
            if (listpack_) packed += listpack_entry_bytes(e.value);
            off += e.span;
        }
        const uint32_t span = last_abs - first_abs;
        listpack_ -= packed;
        std::memmove(data_.data() + first_abs, data_.data() + last_abs, end_ - last_abs);
        end_ -= span;
        if (!offsets_.empty())
            for (uint32_t i = head.index; i + removed < entries_; i++)
                offset_set(i, offset_at(i + removed) - span);
        entries_ -= removed;
        payload_bytes_ -= payload;
        if (!entries_) begin_ = end_;
        return true;
    }

    void clear() {
        std::vector<uint8_t>().swap(data_);
        std::vector<uint32_t>().swap(offsets_);
        begin_ = end_ = 0;
        offset_head_ = 0;
        entries_ = 0;
        payload_bytes_ = listpack_ = 0;
    }

    bool at_offset(uint32_t offset, Entry& out) const { return decode(offset, out); }

private:
    // One entry comes or goes: nothing to do while nobody has asked for the count.
    void listpack_adds(Slice value) {
        if (listpack_) listpack_ += listpack_entry_bytes(value);
    }
    void listpack_drops(Slice value) {
        if (listpack_) listpack_ -= listpack_entry_bytes(value);
    }

    static uint32_t varint_size(uint32_t value) {
        uint32_t n = 1;
        while (value >= 0x80) {
            value >>= 7;
            n++;
        }
        return n;
    }

    static void encode_varint(uint8_t* dst, uint32_t value) {
        while (value >= 0x80) {
            *dst++ = static_cast<uint8_t>((value & 0x7f) | 0x80);
            value >>= 7;
        }
        *dst = static_cast<uint8_t>(value);
    }

    uint32_t offset_slot(uint32_t index) const {
        return static_cast<uint32_t>((static_cast<uint64_t>(offset_head_) + index) %
                                     offsets_.size());
    }
    uint32_t offset_at(uint32_t index) const { return offsets_[offset_slot(index)]; }
    void offset_set(uint32_t index, uint32_t value) { offsets_[offset_slot(index)] = value; }

    // The next buffer, and the next index, when `have` is too small: half as much again at least, in
    // whole allocator classes.
    static uint64_t grown_bytes(uint64_t have, uint64_t required) {
        return good_size(std::max(have ? have * 3 / 2 : uint64_t{32}, required));
    }
    static uint64_t grown_entries(uint64_t have, uint64_t required) {
        return good_size(std::max(have * 3 / 2, required) * sizeof(uint32_t)) / sizeof(uint32_t);
    }

    bool ensure_offset_space(uint32_t resulting_entries) {
        if (offsets_.empty() && resulting_entries <= kIndexCutover) return true;
        if (resulting_entries <= offsets_.size()) return true;
        const uint64_t wanted = grown_entries(offsets_.size(), resulting_entries);
        if (wanted > std::numeric_limits<uint32_t>::max()) return false;
        std::vector<uint32_t> next_offsets;
        try {
            next_offsets.resize(static_cast<size_t>(wanted));
        } catch (const std::bad_alloc&) {
            return false;
        }
        if (offsets_.empty()) {
            uint32_t offset = begin_;
            for (uint32_t i = 0; i < entries_; i++) {
                next_offsets[i] = offset;
                Entry entry;
                if (!decode(offset, i, entry)) return false;
                offset += entry.span;
            }
        } else {
            for (uint32_t i = 0; i < entries_; i++) next_offsets[i] = offset_at(i);
        }
        offsets_.swap(next_offsets);
        offset_head_ = 0;
        return true;
    }

    void offset_push_back(uint32_t value) {
        if (!offsets_.empty()) offset_set(entries_, value);
    }
    void offset_push_front(uint32_t value) {
        if (offsets_.empty()) return;
        offset_head_ = offset_head_ ? offset_head_ - 1 : static_cast<uint32_t>(offsets_.size() - 1);
        offsets_[offset_head_] = value;
    }
    void offset_pop_front() {
        if (offsets_.empty()) return;
        offset_head_++;
        if (offset_head_ == offsets_.size()) offset_head_ = 0;
    }
    bool ensure_space(uint32_t front, uint32_t back) {
        if (front <= begin_ && static_cast<uint64_t>(end_) + back <= data_.size()) return true;
        const uint64_t active = end_ - begin_;
        const uint64_t required = active + front + back;
        if (required > std::numeric_limits<uint32_t>::max()) return false;
        uint64_t wanted = data_.size();
        if (wanted < required) wanted = grown_bytes(wanted, required);
        if (wanted > std::numeric_limits<uint32_t>::max())
            wanted = std::numeric_limits<uint32_t>::max();

        uint64_t new_begin = (wanted - active) / 2;
        if (new_begin < front) new_begin = front;
        if (wanted - active - new_begin < back) new_begin = wanted - active - back;
        if (new_begin < front) return false;

        const int64_t delta = static_cast<int64_t>(new_begin) - begin_;
        if (wanted == data_.size()) {
            if (active) std::memmove(data_.data() + new_begin, data_.data() + begin_, active);
        } else {
            std::vector<uint8_t> next_data;
            try {
                next_data.resize(static_cast<size_t>(wanted));
            } catch (const std::bad_alloc&) {
                return false;
            }
            if (active) std::memcpy(next_data.data() + new_begin, data_.data() + begin_, active);
            data_.swap(next_data);
        }
        if (!offsets_.empty())
            for (uint32_t i = 0; i < entries_; i++)
                offset_set(i, static_cast<uint32_t>(static_cast<int64_t>(offset_at(i)) + delta));
        begin_ = static_cast<uint32_t>(new_begin);
        end_ = static_cast<uint32_t>(new_begin + active);
        return true;
    }

    bool insert_at(uint32_t index, const Entry& old_entry, Slice value, bool after) {
        if (entries_ == std::numeric_limits<uint32_t>::max() || index > entries_) return false;
        Entry checked;
        if (!at(old_entry.index, checked) || checked.offset != old_entry.offset ||
            checked.span != old_entry.span)
            return false;
        const uint32_t span = entry_encoded_size(value.n);
        if (!ensure_space(0, span) || !ensure_offset_space(entries_ + 1)) return false;
        if (!at(old_entry.index, checked)) return false;
        const uint32_t pos = after ? checked.offset + checked.span : checked.offset;
        const uint32_t tail = end_ - pos;
        listpack_adds(value);
        std::memmove(data_.data() + pos + span, data_.data() + pos, tail);
        if (!offsets_.empty()) {
            for (uint32_t i = entries_; i > index; i--) offset_set(i, offset_at(i - 1) + span);
            offset_set(index, pos);
        }
        end_ += span;
        const uint32_t hdr = varint_size(value.n);
        encode_varint(data_.data() + pos, value.n);
        if (value.n) std::memcpy(data_.data() + pos + hdr, value.p, value.n);
        entries_++;
        payload_bytes_ += value.n;
        return true;
    }

    // LOGICAL-offset decode for callers that track offsets rather than indexes (including set's
    // fixed-width index*span arithmetic). Logical offset 0 is the first entry regardless of the
    // two-ended buffer's begin_ -- absolute offsets shift whenever ensure_space recenters, so
    // exposing absolute offsets as logical ones would silently invalidate stored positions.
    // Without the lazy index this rescans; after cutover the Entry's
    // index is derived by binary search over the circular offset index.
    bool decode(uint32_t logical, Entry& out) const {
        if (entries_ == 0) return false;
        const uint32_t abs = begin_ + logical;
        if (offsets_.empty()) {
            uint32_t offset = begin_;
            for (uint32_t index = 0; index < entries_; index++) {
                if (offset == abs) return decode(offset, index, out);
                Entry entry;
                if (!decode(offset, index, entry) || offset > abs) return false;
                offset += entry.span;
            }
            return false;
        }
        uint32_t lo = 0, hi = entries_ - 1;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (offset_at(mid) < abs)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (offset_at(lo) != abs) return false;
        return decode(abs, lo, out);
    }
    bool decode(uint32_t offset, uint32_t index, Entry& out) const {
        if (offset < begin_ || offset >= end_) return false;
        uint32_t value = 0;
        uint32_t shift = 0;
        uint32_t pos = offset;
        for (uint32_t n = 0; n < 5 && pos < end_; n++, pos++) {
            const uint8_t byte = data_[pos];
            if (shift == 28 && (byte & 0xf0)) return false;
            value |= static_cast<uint32_t>(byte & 0x7f) << shift;
            if (!(byte & 0x80)) {
                const uint32_t hdr = pos - offset + 1;
                const uint64_t end = static_cast<uint64_t>(offset) + hdr + value;
                if (end > end_) return false;
                out =
                    Entry{Slice(reinterpret_cast<const char*>(data_.data() + offset + hdr), value),
                          offset, hdr + value, index};
                return true;
            }
            shift += 7;
        }
        return false;
    }

    std::vector<uint8_t> data_;
    std::vector<uint32_t> offsets_;
    uint32_t begin_ = 0;
    uint32_t end_ = 0;
    uint32_t offset_head_ = 0;
    uint32_t entries_ = 0;
    uint32_t payload_bytes_ = 0;     // less than end_ - begin_
    mutable uint32_t listpack_ = 0;  // see listpack_bytes(); zero: not counted
};

enum class CollectionEncoding : uint8_t {
    Compact = 0,
    Hashtable = 1,
    Deque = 2,
    Btree = 3,
};

// Owns Compact storage and representation counters; derived wrappers own expanded structures.
// Use under the same caller serialization as Compact. promote requires the expanded structure
// to own copies before clearing compact bytes, and publishes no cross-thread state. The command
// handlers maintain expanded counts alongside mutations so encoding choices need no scan.
// Guarded compact mutations return false when expanded or when Compact refuses the operation;
// this class has no demotion operation or waiting policy. A handler may demote only by resetting
// the base: list demote_shrunk_list assigns CompactValue{} then replace_compact, so every counter
// must be valid in its default state.
class CompactValue {
public:
    // Owner-only physical debit, independent of the mutable representation.
    // Copies describe a new value. Assignment changes the contents of an
    // existing one (e.g. list demotion), preserving its debit until recharge.
    struct Charge {
        size_t bytes = 0;
        Charge() = default;
        Charge(const Charge&) {}
        Charge& operator=(const Charge&) { return *this; }
    } charged;

    // Only after unlink and reader grace. The wrapper no longer describes
    // a live value. Reuse its expanded counters for the owner's intrusive
    // queue so retirement needs no allocation, including at OOM.
    // A row's share of the payload goes with every row that is freed, so that a write that needs
    // room frees as many rows as it needs and no more (FlatStore::reclaim_batch). The rest, what
    // the rows' own blocks and the table take, goes with the last step: the charge is never ahead
    // of the memory.
    void retire_rows() {
        const uint32_t rows = entries();
        const size_t payload = std::min<size_t>(payload_bytes(), charged.bytes);
        expanded_entries_ =
            rows ? static_cast<uint32_t>(std::min<size_t>(payload / rows, UINT32_MAX)) : 0;
    }
    size_t retire_row() {
        const size_t share = std::min<size_t>(expanded_entries_, charged.bytes);
        charged.bytes -= share;
        return share;
    }
    void retire_link(void* next) { expanded_payload_bytes_ = uintptr_t(next); }
    void* retire_next() const { return reinterpret_cast<void*>(expanded_payload_bytes_); }
    void retire_fence(uint64_t* pending) { expanded_allocation_bytes_ = uintptr_t(pending); }
    uint64_t* retire_fence() const {
        return reinterpret_cast<uint64_t*>(expanded_allocation_bytes_);
    }

    CollectionEncoding encoding() const { return encoding_; }
    uint32_t entries() const {
        return encoding_ == CollectionEncoding::Compact ? compact_.size() : expanded_entries_;
    }
    uint64_t payload_bytes() const {
        return encoding_ == CollectionEncoding::Compact ? compact_.payload_bytes()
                                                        : expanded_payload_bytes_;
    }
    uint64_t allocation_bytes() const {
        return sizeof(*this) + compact_.capacity_bytes() + expanded_allocation_bytes_;
    }

    const Compact& compact() const { return compact_; }
    Compact& mutable_compact() { return compact_; }
    Compact::Iterator begin() const { return compact_.begin(); }
    Compact::Iterator end() const { return compact_.end(); }

    bool append(Slice value) { return is_compact() && compact_.append(value); }
    bool reserve_append(uint32_t more, uint64_t encoded) {
        return is_compact() && compact_.reserve_append(more, encoded);
    }
    bool insert(uint32_t offset, Slice value) {
        return is_compact() && compact_.insert(offset, value);
    }
    bool prepend(Slice value) { return is_compact() && compact_.prepend(value); }
    bool replace(const Compact::Entry& entry, Slice value) {
        return is_compact() && compact_.replace(entry, value);
    }
    bool insert_before(const Compact::Entry& entry, Slice value) {
        return is_compact() && compact_.insert_before(entry, value);
    }
    bool insert_after(const Compact::Entry& entry, Slice value) {
        return is_compact() && compact_.insert_after(entry, value);
    }
    bool erase(const Compact::Entry& entry) { return is_compact() && compact_.erase(entry); }
    bool pop_front(uint32_t* payload_size = nullptr) {
        return is_compact() && compact_.pop_front(payload_size);
    }
    bool pop_back(uint32_t* payload_size = nullptr) {
        return is_compact() && compact_.pop_back(payload_size);
    }
    bool erase_range(uint32_t first_logical, uint32_t last_logical) {
        return is_compact() && compact_.erase_range(first_logical, last_logical);
    }
    bool replace_compact(Compact&& replacement) {
        if (!is_compact()) return false;
        compact_ = std::move(replacement);
        return true;
    }

    bool compact_fits(const CompactLimit& limit, uint32_t resulting_entries,
                      uint32_t incoming_max_value) const {
        return is_compact() && resulting_entries <= limit.max_entries &&
               incoming_max_value <= limit.max_value;
    }
    bool list_fits(const CompactLimit& limit, uint32_t resulting_entries,
                   uint64_t resulting_payload_bytes) const {
        return is_compact() && resulting_entries <= limit.max_entries &&
               resulting_payload_bytes <= limit.max_value;
    }

    // Hashes only: a field of this one has had a deadline. Redis keeps the name of the form that a
    // small hash then takes (listpackex) also when the last deadline is gone.
    bool deadlines_seen() const { return deadlines_seen_; }
    void note_deadlines() { deadlines_seen_ = true; }

    void promote(CollectionEncoding to, uint64_t expanded_allocation_bytes) {
        // Call only AFTER the expanded structure owns copies of every compact entry.
        expanded_entries_ = compact_.size();
        expanded_payload_bytes_ = compact_.payload_bytes();
        expanded_allocation_bytes_ = expanded_allocation_bytes;
        compact_.clear();
        encoding_ = to;
    }

    // Hash Compact entries each hold one encoded field/value pair. The outer Compact entry count
    // is therefore already the logical hash length, but its payload includes the pair's small
    // field-length prefix. Let the hash handler install its maintained logical payload total without
    // teaching the type-independent container about a hash-specific inner format.
    void promote(CollectionEncoding to, uint64_t expanded_allocation_bytes,
                 uint32_t logical_entries, uint64_t logical_payload_bytes) {
        expanded_entries_ = logical_entries;
        expanded_payload_bytes_ = logical_payload_bytes;
        expanded_allocation_bytes_ = expanded_allocation_bytes;
        compact_.clear();
        encoding_ = to;
    }

    void note_expanded_insert(uint32_t payload_bytes, uint64_t allocation_bytes) {
        expanded_entries_++;
        expanded_payload_bytes_ += payload_bytes;
        expanded_allocation_bytes_ = allocation_bytes;
    }
    void note_expanded_delete(uint32_t payload_bytes, uint64_t allocation_bytes) {
        expanded_entries_--;
        expanded_payload_bytes_ -= payload_bytes;
        expanded_allocation_bytes_ = allocation_bytes;
    }
    void note_expanded_delete_many(uint32_t entries, uint64_t payload_bytes,
                                   uint64_t allocation_bytes) {
        expanded_entries_ -= entries;
        expanded_payload_bytes_ -= payload_bytes;
        expanded_allocation_bytes_ = allocation_bytes;
    }
    void note_expanded_replace(uint32_t old_bytes, uint32_t new_bytes, uint64_t allocation_bytes) {
        expanded_payload_bytes_ = expanded_payload_bytes_ - old_bytes + new_bytes;
        expanded_allocation_bytes_ = allocation_bytes;
    }
    void note_expanded_allocation(uint64_t allocation_bytes) {
        expanded_allocation_bytes_ = allocation_bytes;
    }

protected:
    // Set's sorted integer compact is binary (2/4/8-byte payloads), so its logical member byte
    // total differs from Compact::payload_bytes(). These two hooks keep the common representation
    // and promotion ordering while allowing that one type-specific distinction.
    void promote_with_payload(CollectionEncoding to, uint64_t expanded_allocation_bytes,
                              uint64_t logical_payload_bytes) {
        expanded_entries_ = compact_.size();
        expanded_payload_bytes_ = logical_payload_bytes;
        expanded_allocation_bytes_ = expanded_allocation_bytes;
        compact_.clear();
        encoding_ = to;
    }

private:
    bool is_compact() const { return encoding_ == CollectionEncoding::Compact; }

    CollectionEncoding encoding_ = CollectionEncoding::Compact;
    bool deadlines_seen_ = false;  // see deadlines_seen(); in the padding, so it costs no memory
    Compact compact_;
    uint32_t expanded_entries_ = 0;
    uint64_t expanded_payload_bytes_ = 0;
    uint64_t expanded_allocation_bytes_ = 0;
};

// A pinned version owns its rows until the last slice releases them.
enum class ReclaimResult { Pinned, Progress, Empty };

// Concrete collection types own their expanded storage; KvObj's Type selects their destructors.
class HashFieldMap;
class HashFieldTtl;

// Owns fields and optional field-TTL state; ~HashVal deletes both. The hash handler serializes
// access and maintains compact_payload_bytes/ttl_bytes separately from Compact's encoded totals.
// Construction does not allocate those side tables; their failure handling belongs to handlers.
struct HashVal : CompactValue {
    explicit HashVal(uint64_t seed = 0);
    ~HashVal();
    ReclaimResult reclaim_one();
    HashVal(const HashVal&) = delete;
    HashVal& operator=(const HashVal&) = delete;

    uint64_t random_bounded(uint64_t bound);

    // kvobj_size() dispatches statically on HashVal*, so hiding the base accessor here is enough to
    // fold the field-TTL side table into the store's byte accounting. `ttl_bytes` is a cached total
    // maintained by the field-TTL helpers: a call into HashFieldTtl here would put an out-of-line call on
    // every hash footprint sample, and a TTL-free hash must not pay for one.
    uint64_t allocation_bytes() const { return CompactValue::allocation_bytes() + ttl_bytes; }

    // Exact field+value bytes for the packed-pair representation. Compact::payload_bytes() also
    // includes each pair's inner field-length prefix, so it cannot serve as the hash logical total.
    uint64_t compact_payload_bytes = 0;
    uint64_t random_state = 0;
    HashFieldMap* fields = nullptr;
    // Field TTLs. Null for every hash that has never seen HEXPIRE, and null again once the last
    // field TTL is removed — the off state costs one pointer in a side allocation and nothing else.
    HashFieldTtl* ttls = nullptr;
    uint64_t ttl_bytes = 0;
};
// The next step on a batch's way to an expanded hash, once its header is here: the map, the table,
// and, for a command that reads all rows, the directory, the rows and their values. Each is a trip to
// memory that waits for the one before. False when nothing is left to ask for (t_hash.cc).
bool hash_prefetch(const HashVal& hash, uint32_t step, bool rows);
// Owns packed entries; prev/next are non-owning links managed by the containing ListVal.
struct ListNode {
    ListNode* prev = nullptr;
    ListNode* next = nullptr;
    Compact values;
};
class ListPins;

// Owns the head-to-tail ListNode chain; destruction deletes it. List handlers serialize changes
// to links, values and allocation totals. Allocation/refusal is handled before attaching nodes;
// this wrapper provides no publication barrier or concurrent traversal protection.
struct ListVal : CompactValue {
    ListVal() = default;
    ListVal(const ListVal&) = delete;
    ListVal& operator=(const ListVal&) = delete;
    static void destroy_chain(ListNode* node) {
        while (node) {
            ListNode* next = node->next;
            delete node;
            node = next;
        }
    }
    ~ListVal() {
        if (pins) leave_to_readers();
        destroy_own();
    }

    ListNode* head = nullptr;
    ListNode* tail = nullptr;
    uint64_t node_allocation_bytes = 0;  // of the nodes from head to tail

    // The versions of readers that go on in slices (list_pins.h); null while nobody paused on this
    // list. A writer says what it is about to do; without readers that is one test.
    ListPins* pins = nullptr;
    void keep(ListNode* node);        // its pack changes in place
    void keep_links(ListNode* node);  // only a link of it changes; null: no such neighbour
    void born(ListNode* node);        // it is new
    void drop(ListNode* node);  // it has left the list: freed, or what the readers need of it kept
    void leave_to_readers() noexcept;  // all of them go, with this value
    // The nodes go to another value as they are, those shared with other versions as well.
    void give_nodes(ListVal& other) noexcept;

    // A move between shards makes its candidate without touching the nodes that readers of older
    // versions still have. The versions share the chain, which then does not change. Each has the
    // range of it that it still shows, and nodes of its own in front of that and behind it: copies of
    // chain nodes that lost or gained an element, and new ones. The next move starts from copies of
    // those, so it costs them and not the list. When nobody else has the chain any more, take_chain()
    // makes one ordinary list of it.
    struct Chain {
        ListNode* first = nullptr;
        ~Chain() { destroy_chain(first); }
    };
    std::shared_ptr<Chain> chain;
    ListNode* from = nullptr;  // the range; null when nothing of the chain is left in this version
    ListNode* to = nullptr;
    ListNode* before = nullptr;  // the own node next to the range on either side
    ListNode* behind = nullptr;
    uint64_t left_out = 0;  // bytes of the chain's nodes outside the range

    // The range's outward links belong to the version that had the nodes first. All other links
    // are right in every version that shows both nodes.
    const ListNode* next(const ListNode* n) const { return n == to ? behind : n->next; }
    const ListNode* prev(const ListNode* n) const { return n == from ? before : n->prev; }
    bool owns(const ListNode* n) const { return n != from && n != to; }  // of head and tail

    void share_chain() {
        auto shared = std::make_shared<Chain>();
        shared->first = from = head;
        to = tail;
        chain = std::move(shared);
    }
    // On the last owner's thread the joins at the ends of the range become ordinary
    // links again. Also used before incremental reclamation, when expanded
    // counters already carry the retire queue and must not be written.
    bool take_chain() {
        if (!chain) return true;
        if (chain.use_count() != 1) return false;
        ListNode* node = std::exchange(chain->first, nullptr);
        while (node != from) delete std::exchange(node, node->next);
        if (from) {
            destroy_chain(to->next);
            from->prev = before;
            to->next = behind;
        }
        chain.reset();
        from = to = before = behind = nullptr;
        left_out = 0;
        return true;
    }
    // This version is given up while others go on with the chain.
    void leave_chain() {
        destroy_own();
        chain.reset();
        head = tail = from = to = before = behind = nullptr;
        left_out = node_allocation_bytes = 0;
    }

private:
    void destroy_own() {
        if (!from) return destroy_chain(head);
        if (before) {
            before->next = nullptr;
            destroy_chain(head);
        }
        destroy_chain(behind);
    }
};
}  // namespace tomo
#include "list_pins.h"
namespace tomo {

// Owns one packed stream log; the StreamVal deque owns the node. Stream handlers serialize log
// and counter changes. log entry 0 supplies the fixed header used by the record codec.
struct StreamNode {
    Compact log;  // entry 0 is a fixed StreamHeader record
    StreamID base_id{};
    StreamID last_id{};
    uint32_t physical_entries = 0;
    uint32_t deleted_entries = 0;
    uint64_t wire_bytes = 0;  // Redis listpack size; native records remain Compact
};

// A circular directory keeps the nodes stable. A new directory can be
// allocated and priced privately before a rollover publishes either the
// new log or its index. Retiring one node never walks unused slots.
class StreamNodes {
    std::vector<StreamNode*> slots_;
    size_t head_ = 0;
    size_t count_ = 0;
    StreamNode*& slot(size_t i) { return slots_[(head_ + i) & (slots_.size() - 1)]; }

public:
    StreamNodes() = default;
    StreamNodes(const StreamNodes&) = delete;
    ~StreamNodes() {
        while (count_) pop_back();
    }
    size_t size() const { return count_; }
    bool empty() const { return !count_; }
    StreamNode& operator[](size_t i) const { return *slots_[(head_ + i) & (slots_.size() - 1)]; }
    StreamNode& front() { return (*this)[0]; }
    StreamNode& back() { return (*this)[count_ - 1]; }
    void swap(StreamNodes& other) noexcept {
        slots_.swap(other.slots_);
        std::swap(head_, other.head_);
        std::swap(count_, other.count_);
    }
    size_t allocation_bytes() const {
        return good_size(slots_.capacity() * sizeof(StreamNode*)) +
               count_ * good_size(sizeof(StreamNode));
    }
    template <class Admit>
    bool append(std::unique_ptr<StreamNode> node, Admit admit) {
        std::vector<StreamNode*> bigger;
        if (count_ == slots_.size()) bigger.resize(count_ ? count_ * 2 : 8);
        const auto delta =
            good_size(sizeof(StreamNode)) +
            (bigger.empty() ? 0
                            : good_size(bigger.capacity() * sizeof(StreamNode*)) -
                                  good_size(slots_.capacity() * sizeof(StreamNode*)));
        if (!admit(delta)) return false;
        if (!bigger.empty()) {
            for (size_t i = 0; i < count_; ++i) bigger[i] = slot(i);
            slots_.swap(bigger);
            head_ = 0;
        }
        slot(count_++) = node.release();
        return true;
    }
    StreamNodes& operator=(const StreamNodes& other) {
        StreamNodes copy;
        for (size_t i = 0; i < other.size(); ++i)
            copy.append(std::make_unique<StreamNode>(other[i]), [](size_t) { return true; });
        swap(copy);
        return *this;
    }
    void pop_back() { delete slot(--count_); }
    std::unique_ptr<StreamNode> take_front() {
        std::unique_ptr<StreamNode> node(slot(0));
        head_ = (head_ + 1) & (slots_.size() - 1);
        --count_;
        return node;
    }
    void pop_front() { take_front(); }
    void erase(size_t i) {
        if (!i) return pop_front();
        delete slot(i);
        for (; i + 1 < count_; ++i) slot(i) = slot(i + 1);
        --count_;
    }
};

struct StreamNodeIndex {
    StreamID base_id{};
};

// The base IDs of the nodes in the order of the nodes: entry i is the base of nodes[i], and a
// binary search finds the node that can hold an ID. A stream held at a size retires its head node
// again and again, so retiring must not move the rest: a plain vector, erased at the front and
// renumbered, cost the whole directory at every node dropped. Retired entries stay in place as a
// dead prefix and are cleared out when they are as many as the live ones, so an entry moves once
// while the count of entries before it halves. The storage is a vector that never allocates in
// push_back: the stream prices a larger one (grown) before it adopts it.
class StreamIndex {
    std::vector<StreamNodeIndex> slots_;
    size_t gone_ = 0;

public:
    size_t size() const { return slots_.size() - gone_; }
    bool empty() const { return slots_.size() == gone_; }
    const StreamNodeIndex& operator[](size_t i) const { return slots_[gone_ + i]; }
    // How many entries, counted from the first, have a base that is not above `id`; the search
    // starts at entry `from`. The node that can hold `id` is the one before this position.
    size_t after(const StreamID& id, size_t from = 0) const {
        size_t low = gone_ + from, high = slots_.size();
        while (low < high) {
            const size_t middle = low + (high - low) / 2;
            const StreamID& base = slots_[middle].base_id;
            if (id.ms != base.ms ? id.ms < base.ms : id.seq < base.seq)
                high = middle;
            else
                low = middle + 1;
        }
        return low - gone_;
    }
    size_t capacity() const { return slots_.capacity(); }
    bool full() const { return slots_.size() == slots_.capacity(); }
    // The live entries with room for as many again. The dead prefix is shorter than the live
    // part, so this is always larger than what it replaces.
    std::vector<StreamNodeIndex> grown() const {
        std::vector<StreamNodeIndex> bigger;
        bigger.reserve(empty() ? 8 : size() * 2);
        bigger.assign(slots_.begin() + gone_, slots_.end());
        return bigger;
    }
    void adopt(std::vector<StreamNodeIndex>& bigger) {
        slots_.swap(bigger);
        gone_ = 0;
    }
    void push_back(const StreamID& base) { slots_.push_back(StreamNodeIndex{base}); }
    void pop_front(size_t n) {
        gone_ += n;
        if (gone_ < size()) return;
        slots_.erase(slots_.begin(), slots_.begin() + gone_);
        gone_ = 0;
    }
    void erase(size_t i) { slots_.erase(slots_.begin() + gone_ + i); }
    void swap(StreamIndex& other) noexcept {
        slots_.swap(other.slots_);
        std::swap(gone_, other.gone_);
    }
};

// Streams deliberately reuse CompactValue for the embedded-to-external one-way transition. Once
// external, the authoritative log is the deque below and the base class's expanded counters track
// live entries/payload for the common footprint/accounting machinery. Owns nodes, index, field
// dictionaries and optional groups; ~StreamVal delegates group destruction to the command layer.
// Stream handlers serialize mutation and handle allocation failures; no publication barrier lives
// in this wrapper, and callers must keep it alive through any borrowed node/log access.
struct StreamVal : CompactValue {
    StreamVal() = default;
    StreamVal(const StreamVal&) = delete;
    StreamVal& operator=(const StreamVal&) = delete;
    ~StreamVal();
    ReclaimResult reclaim_one();

    StreamHeader header{};
    StreamID first_id{};
    StreamID last_live{};  // header.last_id can name a tombstone or a later XSETID
    StreamNodes nodes;
    uint64_t allocation_bytes() const {
        return CompactValue::allocation_bytes() +
               (encoding() == CollectionEncoding::Compact ? nodes.allocation_bytes() : 0);
    }
    StreamIndex index;
    // Field dictionary immediately preceding the first record after a partial head trim. Keeping
    // it once per stream lets the head Compact advance its front gap without rewriting the node.
    std::vector<std::string> head_fields;
    std::vector<std::string> tail_fields;
    uint64_t node_allocation_bytes = 0;
    void* groups = nullptr;  // opaque consumer-group state, created on demand
    // Readers that go on in slices (t_stream.cc); null while there are none. An entry never changes
    // and IDs only grow, so all that a writer owes them is what it removes and they have yet to read.
    struct StreamPins* pins = nullptr;
};
void stream_pins_keep(StreamVal& value);  // the value goes, its readers stay

// Consumer-group state is intentionally opaque here: streams that never use XGROUP keep the
// pointer null and allocate nothing. These two cold hooks let the generic value lifetime and
// resident accounting remain correct without pulling maps/strings into the store header.
void stream_groups_destroy(void* groups);
uint64_t stream_groups_allocation_bytes(const void* groups);

// Expanded SET backing. The members stand in the slots of a SteppedTable (stepped_table.h: it grows,
// shrinks and is rebuilt in bounded steps), so a lookup is one trip to memory. A dense side
// index, position -> slot, serves uniform random selection, removal and paused readers; positions
// are stable across a change of table. SSCAN walks the table's homes: members may be reported twice
// across a change, never missed. Owns member strings, slots and the dense index; set handlers
// serialize access. Returned Slices borrow slots and can be invalidated by insert/erase.
// InsertResult distinguishes duplicate/OOM; reserve returns false on checked allocation/capacity
// failure. No atomic publication or wait is supplied.
struct SetVal;
class SetMemberTable {
    enum : uint8_t { Empty = 0, Live = 1, Tomb = 2 };
    struct Members {
        // The string exists while the slot is Live. dense_pos is the member's position in the
        // dense index.
        struct Slot {
            alignas(std::string) unsigned char text[sizeof(std::string)];
            uint64_t hash;
            uint32_t dense_pos;
            uint8_t state;
            std::string& value() { return *std::launder(reinterpret_cast<std::string*>(text)); }
            const std::string& value() const {
                return *std::launder(reinterpret_cast<const std::string*>(text));
            }
        };
        static bool free(const Slot& slot) { return slot.state == Empty; }
        static bool live(const Slot& slot) { return slot.state == Live; }
        static uint64_t home(const Slot& slot) { return slot.hash; }
        static uint32_t row(const Slot& slot) { return slot.dense_pos; }
        static bool maybe(const Slot& slot, uint64_t home) {
            return slot.hash == home && live(slot);
        }
        static void bury(Slot& slot) { slot.state = Tomb; }
        static void clear(Slot& slot) { slot.state = Empty; }
        static bool continue_change(KvObj* object);
        static void move(Slot& to, Slot& from) {
            new (to.text) std::string(std::move(from.value()));
            std::destroy_at(&from.value());
            to.hash = from.hash;
            to.dense_pos = from.dense_pos;
            to.state = Live;
        }
    };
    using Table = SteppedTable<Members>;
    using Slot = Members::Slot;

public:
    enum class InsertResult : uint8_t { Inserted, Exists, Oom };
    static constexpr uint32_t npos = Table::npos;

    // One bounded step in taking a withdrawn table apart: one member that owns memory. What is
    // left then, slots and positions, goes in one piece each.
    ReclaimResult reclaim_one() {
        if (versions_.release_one()) return ReclaimResult::Progress;
        if (over_)
            return over_->base.use_count() == 1 ? over_->base->reclaim_one() : ReclaimResult::Empty;
        if (!string_bytes_) return ReclaimResult::Empty;
        const uint32_t name = dense_[table_.size() - 1];
        string_bytes_ -= string_heap_bytes(table_[name].value());
        std::destroy_at(&table_[name].value());
        table_.forget(name);
        return ReclaimResult::Progress;
    }

    // Negative SRANDMEMBER holds the dense positions across owner turns.
    auto pin() { return versions_.pin(size()); }
    SetMemberTable() = default;
    ~SetMemberTable() {
        if (!string_bytes_) return;  // every member stands in its slot: the tables go as they are
        table_.for_each([](Slot& slot, uint32_t) { std::destroy_at(&slot.value()); });
    }
    SetMemberTable(const SetMemberTable&) = delete;
    SetMemberTable& operator=(const SetMemberTable&) = delete;
    SetMemberTable(SetMemberTable&& other) noexcept { swap(other); }
    SetMemberTable& operator=(SetMemberTable&& other) noexcept {
        SetMemberTable gone(std::move(other));
        swap(gone);
        return *this;
    }
    friend struct SetBatch;
    friend struct SetVal;
    bool fork_member(SetVal& old, Slice member, bool add);
    bool can_release() const { return shared_ && !versions_.has_readers(); }
    bool has_base() const { return bool(over_); }
    // More has changed since the base than there is: a copy costs no more than the changes do.
    bool differs_most() const { return over_ && over_->changes() > size(); }
    // A version that nobody can ask any more lets go of a base that others go on with, so that
    // the newest of them can join its changes to it.
    bool leave_base() {
        if (!over_ || over_->base.use_count() == 1 || versions_.has_readers()) return false;
        over_.reset();
        return true;
    }

    uint32_t size() const;
    // The places that a walk over the whole set visits, in memory order: positions, not slots.
    uint32_t slot_count() const;
    Slice member_at_place(uint32_t place, bool& live) const;
    template <typename Fn>
    void for_each(Fn&& fn) const;
    // Counts the tables this set has had.
    uint32_t generation() const { return table_.generation(); }
    bool changing() const { return table_.changing(); }
    uint64_t allocation_bytes() const;

    bool reserve(uint32_t entries);
    uint32_t find(Slice value, uint64_t hash) const;
    InsertResult insert(Slice value, uint64_t hash);
    bool erase(Slice value, uint64_t hash, uint32_t& erased_bytes);
    bool erase_at(uint32_t slot, uint32_t& erased_bytes);
    uint32_t random_slot(uint64_t random) const;
    uint32_t slot_for_dense(uint32_t dense_index) const;
    bool live_at(uint32_t slot) const;
    Slice value_at(uint32_t slot) const;
    // For a reader that knows its next slots: the dense index names them in no order. Always inlined:
    // to GCC a function that only prefetches has no effect, and it drops the call.
    [[gnu::always_inline]] void prefetch_position(uint32_t dense_index) const {
        if (!over_) __builtin_prefetch(&dense_[dense_index]);
    }
    [[gnu::always_inline]] void prefetch(uint32_t name) const {
        if (over_) return;
        // A slot can lie on two lines, and its state is at the end.
        __builtin_prefetch(&table_[name]);
        __builtin_prefetch(&table_[name].state);
    }
    uint64_t scan(uint64_t cursor, uint64_t count, std::vector<uint32_t>& members) const;
    struct ScanRows;

private:
    // The name of a member that an overlay adds to its base: this and its number. No slot has the
    // bit, since a table has at most kMaxCapacity slots.
    static constexpr uint32_t kExtra = static_cast<uint32_t>(table_rule::kMaxCapacity);
    static bool is_extra(uint32_t name) { return name != npos && (name & kExtra); }

    // What further members need beyond what the table has: slots, and a position for every member
    // that they take, so no insertion between two changes has to ask for one. Prepared apart: a
    // refusal (an allocation, or the memory limit) leaves the table as it was.
    struct Growth {
        Table::Growth slots;
        SegmentedArray<uint32_t>::Growth positions;
        uint64_t before = 0, after = 0;  // allocation_bytes() without and with the growth
        bool prepare(const SetMemberTable& table, uint64_t more);
    };
    void install(Growth& growth);
    void insert_reserved(std::string&& value, uint64_t hash);
    void swap(SetMemberTable& other) noexcept;
    // The table moved a member: its position names the new slot.
    auto moved() {
        return [this](Slot& slot, uint32_t name) { dense_[slot.dense_pos] = name; };
    }

    // A move between shards makes its candidate without touching the table that readers of older
    // versions still have. The candidate has that table as its base and what differs from it: the
    // members that it does not have, the slots of those that have left, and the positions at which
    // another member stands. The next move starts from its predecessor's differences, so it costs
    // those and not the set. When nobody else has the base any more, the differences are joined to it
    // (SetVal::join), and the room for that was made with the candidate.
    struct Overlay {
        struct Extra {
            std::string text;
            uint64_t hash;
            uint32_t position;
        };
        std::shared_ptr<SetMemberTable> base;
        std::vector<Extra> extra;
        std::vector<uint32_t> hidden;                       // slots, ascending
        std::vector<std::pair<uint32_t, uint32_t>> placed;  // position and name, ascending
        std::unique_ptr<Growth> growth;

        Overlay() = default;
        Overlay(const Overlay& other)
            : base(other.base), extra(other.extra), hidden(other.hidden), placed(other.placed) {}
        uint32_t size() const {
            return base->size() - static_cast<uint32_t>(hidden.size()) +
                   static_cast<uint32_t>(extra.size());
        }
        size_t changes() const { return extra.size() + hidden.size(); }
        bool hides(uint32_t slot) const {
            return std::binary_search(hidden.begin(), hidden.end(), slot);
        }
        uint32_t find(Slice value, uint64_t hash) const;
        uint32_t at(uint32_t position) const;
        void place(uint32_t position, uint32_t name);
        void add(Slice value, uint64_t hash);
        void remove(uint32_t name);
        uint64_t bytes() const;
    };

    std::unique_ptr<Overlay> over_;
    Table table_;
    SegmentedArray<uint32_t> dense_;
    PinnedRows<std::string> versions_;
    uint64_t string_bytes_ = 0;  // members too long to stand in their slot
    bool shared_ = false;        // an overlay references this table
};

inline uint32_t SetMemberTable::size() const { return over_ ? over_->size() : table_.size(); }

inline uint64_t SetMemberTable::Overlay::bytes() const {
    using Block = std::_Sp_counted_ptr_inplace<SetMemberTable, std::allocator<void>,
                                               __gnu_cxx::__default_lock_policy>;
    uint64_t own = good_size(extra.capacity() * sizeof(Extra)) +
                   good_size(hidden.capacity() * sizeof(uint32_t)) +
                   good_size(placed.capacity() * sizeof(placed[0]));
    for (const Extra& member : extra) own += string_heap_bytes(member.text);
    return base->allocation_bytes() + good_size(sizeof(Block)) + good_size(sizeof(Overlay)) + own +
           (growth ? good_size(sizeof(Growth)) + growth->after - growth->before : 0);
}

inline uint64_t SetMemberTable::allocation_bytes() const {
    return over_ ? over_->bytes() : table_.bytes() + dense_.bytes() + string_bytes_;
}

template <typename Fn>
void SetMemberTable::for_each(Fn&& fn) const {
    if (!over_)
        return table_.for_each([&](const Slot& slot, uint32_t) { fn(Slice(slot.value())); });
    over_->base->table_.for_each([&](const Slot& slot, uint32_t name) {
        if (!over_->hides(name)) fn(Slice(slot.value()));
    });
    for (const auto& member : over_->extra) fn(Slice(member.text));
}

enum class SetSmallEncoding : uint8_t { Integer = 0, Generic = 1 };

// Owns the expanded member table alongside CompactValue's small representation. Set handlers
// serialize updates and call finish_table_promotion after copying all members. Small integer
// payload accounting is distinct from encoded bytes; table/Compact operations report failures.
struct SetVal : CompactValue {
    void finish_table_promotion(uint64_t logical_payload_bytes) {
        promote_with_payload(CollectionEncoding::Hashtable, table.allocation_bytes(),
                             logical_payload_bytes);
    }

    SetSmallEncoding small_encoding = SetSmallEncoding::Integer;
    uint8_t int_width = 2;
    uint32_t max_member_bytes = 0;  // conservative high-water mark; never requires a delete scan
    SetMemberTable table;
    std::shared_ptr<SetMemberTable> pinned;
    SetMemberTable& members() { return pinned ? *pinned : table; }
    const SetMemberTable& members() const { return pinned ? *pinned : table; }
    bool writable();
    bool join();
    auto pin_table() {
        if (!pinned) pinned = std::make_shared<SetMemberTable>(std::move(table));
        return pinned;
    }
};
struct ZsetData;
// Owns expanded when present; ~ZsetVal deletes it. Zset handlers serialize mutations and finish
// expansion before clearing compact storage. The pointer itself provides no publication or
// reader-lifetime mechanism; handler allocation paths report construction failures.
struct ZsetVal : CompactValue {
    ZsetData* expanded = nullptr;
    // Transfer destruction to this holder on the first negative-count pin.
    std::shared_ptr<std::unique_ptr<ZsetData>> pinned;
    ~ZsetVal();
    ReclaimResult reclaim_one();
    ZsetVal() = default;
    ZsetVal(const ZsetVal&) = delete;
    ZsetVal& operator=(const ZsetVal&) = delete;
};

}  // namespace tomo
