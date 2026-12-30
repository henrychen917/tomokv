// t_hash_ttl.h — the hash-field TTL side table and the narrow seam between the hash lane and the
// field-TTL lane.
//
// THE POINT OF THIS FEATURE IS THAT A HASH WITHOUT FIELD TTLs PAYS NOTHING.
//
//  * No layout growth. HashVal gains one pointer and one cached byte count; KvObj, Op and Client are
//    untouched, and an embedded (Enc::Compact) hash has no HashVal at all — the first HEXPIRE on
//    such a hash externalizes it first, exactly as Redis promotes listpack -> listpackex.
//  * No allocation. The table below is created on the first field TTL and destroyed again when the
//    last one goes away, so a hash that never sees HEXPIRE never touches this file's code.
//  * One predicted branch on the read path. Every hash command funnels through hash_lookup(), whose
//    gate is `store.field_expire_count() != 0` — a per-shard count of TTL-bearing hashes. On a shard
//    with none, that is one load and one predicted-false test; everything below is out of line.
//
// Deadlines are ABSOLUTE milliseconds. That is what makes persistence free: the snapshot/AOF payload
// carries the deadline, and replay drops anything already past without a single rewritten command.
#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#include "../base/alloc.h"
#include "../base/slice.h"
#include "../store/typeval.h"
#include "command.h"

namespace tomo {

class Shard;
struct Op;
struct KvObj;
class FlatStore;

class HashFieldTtl {
public:
    static constexpr int64_t kNone = -1;
    static constexpr int64_t kNever = std::numeric_limits<int64_t>::max();

    bool release_slot() {
        // The withdrawn table is never probed again. Only the heap owns nodes.
        if (!count_) return false;
        delete heap_[--count_];
        return true;
    }

    HashFieldTtl() = default;
    HashFieldTtl(const HashFieldTtl&) = delete;
    HashFieldTtl& operator=(const HashFieldTtl&) = delete;

    ~HashFieldTtl() {
        while (count_) delete heap_[--count_];
    }
    uint32_t size() const { return count_; }
    bool empty() const { return !count_; }

    // Both indexes share stable nodes. Removing the earliest field repairs
    // one heap path and never scans the hash, even on last-field teardown.
    int64_t min_expire_ms() const { return empty() ? kNever : heap_[0]->expire_ms; }
    Slice earliest() const { return Slice(heap_[0]->field); }
    // The next deadline after `now_ms`, or kNever. Looks at the fields that are over and at no more than two behind each.
    int64_t next_after(int64_t now_ms, uint32_t i = 0) const {
        if (i >= count_) return kNever;
        const int64_t at = heap_[i]->expire_ms;
        if (at > now_ms) return at;
        return std::min(next_after(now_ms, 2 * i + 1), next_after(now_ms, 2 * i + 2));
    }

    uint64_t allocation_bytes() const {
        return good_size(sizeof(HashFieldTtl)) + node_bytes_ + names_.bytes() + heap_.bytes();
    }
    int64_t get(Slice field) const {
        Slot* const* slot = seek(field, field_hash(field));
        return slot ? (*slot)->expire_ms : kNone;
    }

    bool set(Slice field, int64_t expire_ms) {
        const uint64_t hash = field_hash(field);
        if (Slot* const* there = seek(field, hash)) {
            (*there)->expire_ms = expire_ms;
            repair(*there);
            return true;
        }
        auto slot = std::unique_ptr<Slot>(new (std::nothrow) Slot);
        if (!slot) return false;
        try {
            slot->field.assign(field.p ? field.p : "", field.n);
        } catch (const std::bad_alloc&) {
            return false;
        } catch (const std::length_error&) {
            return false;
        }
        Names::Growth growth;
        if (!names_.prepare(1, growth) || !heap_.reserve(uint64_t(count_) + 1)) return false;
        names_.install(growth, kNoneMoved);
        slot->hash = hash;
        slot->expire_ms = expire_ms;
        slot->index = count_;
        node_bytes_ += bytes(slot.get());
        heap_[count_++] = slot.get();
        names_[names_.take(hash, kNoneMoved)] = slot.get();
        repair(slot.release());
        return true;
    }

    bool erase(Slice field) {
        const uint64_t hash = field_hash(field);
        const uint32_t name =
            names_.find(hash, [&](const Slot* e) { return e->hash == hash && same(*e, field); });
        if (name == Names::npos) return false;
        Slot* slot = names_[name];
        names_.remove(name, kNoneMoved);
        const uint32_t i = slot->index;
        Slot* tail = heap_[--count_];
        if (tail != slot) {
            tail->index = i;
            heap_[i] = tail;
            repair(tail);
        }
        // Room for as many again, so a hash cannot ask for a segment and give it back in turn.
        heap_.fit(2 * uint64_t(count_));
        node_bytes_ -= bytes(slot);
        delete slot;
        return true;
    }

    // One step of a change of table, for the owner's maintenance.
    bool continue_change() {
        names_.nudge(kNoneMoved);
        return names_.changing();
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (uint32_t i = 0; i < count_; ++i) fn(Slice(heap_[i]->field), heap_[i]->expire_ms);
    }

    // Calls fn(field) for every deadline at or before `now_ms` and for no other. The heap keeps
    // a parent at or before its children, so the walk turns back at the first later deadline of
    // a branch: it costs the deadlines that are due, not the deadlines the hash has. It allocates
    // nothing and keeps no state; fn must not change the table.
    template <typename Fn>
    void for_each_due(int64_t now_ms, Fn&& fn) const {
        const uint32_t n = count_;
        auto due = [&](uint32_t i) { return i < n && heap_[i]->expire_ms <= now_ms; };
        if (!due(0)) return;
        for (uint32_t i = 0;;) {
            fn(Slice(heap_[i]->field));
            if (due(2 * i + 1)) {
                i = 2 * i + 1;
                continue;
            }
            if (due(2 * i + 2)) {
                i = 2 * i + 2;
                continue;
            }
            // Everything under i is done. Go up; where the way up leaves a left child, its right
            // sibling is the next branch, if it is due.
            for (;;) {
                if (!i) return;
                if ((i & 1) && due(i + 1)) {
                    i++;
                    break;
                }
                i = (i - 1) / 2;
            }
        }
    }

private:
    struct Slot {
        std::string field;
        int64_t expire_ms;
        uint64_t hash;
        uint32_t index;
    };
    // By name, in a table that changes in bounded steps, and by deadline, in a binary heap.
    static inline Slot tomb_{};
    struct ByName {
        using Slot = HashFieldTtl::Slot*;
        static bool free(const Slot& slot) { return !slot; }
        static bool live(const Slot& slot) { return slot && slot != &tomb_; }
        static uint64_t home(const Slot& slot) { return slot->hash; }
        static void bury(Slot& slot) { slot = &tomb_; }
        static void clear(Slot& slot) { slot = nullptr; }
        static void move(Slot& to, Slot& from) { to = from; }
        static bool continue_change(KvObj* object);
    };
    using Names = SteppedTable<ByName>;
    static constexpr auto kNoneMoved = [](Slot*&, uint32_t) {};

    static size_t bytes(const Slot* slot) {
        return good_size(sizeof(Slot)) + string_heap_bytes(slot->field);
    }
    void repair(Slot* slot) {
        uint32_t i = slot->index;
        while (i && heap_[(i - 1) / 2]->expire_ms > slot->expire_ms) {
            heap_[i] = heap_[(i - 1) / 2];
            heap_[i]->index = i;
            i = (i - 1) / 2;
        }
        while (2 * i + 1 < count_) {
            uint32_t child = 2 * i + 1;
            if (child + 1 < count_ && heap_[child + 1]->expire_ms < heap_[child]->expire_ms)
                ++child;
            if (heap_[child]->expire_ms >= slot->expire_ms) break;
            heap_[i] = heap_[child];
            heap_[i]->index = i;
            i = child;
        }
        heap_[i] = slot;
        slot->index = i;
    }

    static uint64_t mix(uint64_t value) {
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33;
        value *= 0xc4ceb9fe1a85ec53ULL;
        value ^= value >> 33;
        return value;
    }
    static uint64_t field_hash(Slice field) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(field.p);
        uint32_t n = field.n;
        uint64_t hash = 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(n) * 0x100000001b3ULL);
        while (n >= 8) {
            uint64_t word;
            std::memcpy(&word, p, 8);
            hash = mix(hash ^ word);
            p += 8;
            n -= 8;
        }
        uint64_t tail = 0;
        if (n) std::memcpy(&tail, p, n);
        return mix(hash ^ tail ^ (static_cast<uint64_t>(field.n) << 32));
    }
    static bool same(const Slot& slot, Slice field) {
        return slot.field.size() == field.n &&
               (field.n == 0 || !std::memcmp(slot.field.data(), field.p, field.n));
    }

    Slot* const* seek(Slice field, uint64_t hash) const {
        return names_.seek(hash, [&](const Slot* e) { return e->hash == hash && same(*e, field); });
    }

    Names names_;
    SegmentedArray<Slot*> heap_;
    uint32_t count_ = 0;  // deadlines: the elements of the heap
    uint64_t node_bytes_ = 0;
};

// ---- seam: implemented in t_hash.cc, consumed by t_hash_ttl.cc ---------------------------------
// The hash lane owns the two representations (packed Compact pairs and the expanded field map);
// these five entry points are the whole surface the TTL lane needs, so neither file has to learn
// the other's internals.

// The hash's TTL table slot, or nullptr when the object cannot hold one (an embedded hash).
HashFieldTtl** hash_ttl_slot(KvObj* object);
// Cached allocation size of the TTL table, kept on HashVal so kvobj_size() stays branch-cheap.
void hash_ttl_note_bytes(KvObj* object);
bool hash_ttl_field_exists(const KvObj* object, Slice field);
bool hash_ttl_field_erase(KvObj* object, Slice field);
bool hash_prepare_erase(KvObj* object, Op& op);
uint32_t hash_ttl_field_count(const KvObj* object);
// Moves an embedded hash to the external representation so a TTL table can hang off it. Writes an
// error reply and returns false on failure.
bool hash_ttl_externalize(Shard& shard, Op& op, KvObj*& object, bool notify);

// ---- seam: implemented in t_hash_ttl.cc, consumed by t_hash.cc and flatstore.h -----------------

// Out-of-line lazy reap, called only behind the shard-level gate. Sets `object` to nullptr when the
// last live field expired and the key was deleted. Returns false when it already wrote the reply:
// during a snapshot capture a read answers from the reply-only view instead.
bool hash_ttl_on_access(Shard& shard, Op& op, KvObj*& object, bool notify);
// The unit that runs on this thread, if any, has looked at all the fields: what it has found holds until the next one ends
// (LiveUntil). A field is over at its deadline, a key only behind it.
void hash_ttl_judged(const FlatStore& store, const KvObj* object, int64_t now_ms);

// A hash that must be read as it stands: an immutable version under an undecided unit, or the
// stored hash while a capture, a write pause or a held field keeps lapsed fields from being
// removed. Such a read shows no field whose deadline is at or before `now_ms`, removes nothing,
// and draws its random numbers from its own generator, not from the hash's.
//
// It is answered by the readers of t_hash.cc themselves, given this view in place of "every
// field": one HGET, one HGETALL, one HRANDFIELD for both, with the same pauses and bounds.
struct HashReplyView {
    static constexpr bool kFiltered = true;
    const HashFieldTtl* ttls = nullptr;
    int64_t now_ms = 0;
    uint64_t random_state = 0;
    const FlatStore* store = nullptr;
    const KvObj* object = nullptr;
    bool field_live(Slice field) const;
    bool visible(Slice field) const {
        return __builtin_expect(ttls == nullptr, true) || field_live(field);
    }
    // True when no deadline of the hash is due: the view then shows what the hash holds.
    bool shows_all() const {
        if (ttls) hash_ttl_judged(*store, object, now_ms);
        return !ttls || ttls->min_expire_ms() > now_ms;
    }
    uint64_t random(uint64_t seed, uint64_t bound);
};

// Entered by a hash reader before its lookup (an undecided unit holds the key) and from the
// lookup itself (hash_ttl_on_access). False: not answered, the ordinary lookup goes on.
bool hash_parked_reply(Shard& shard, Op& op);
bool hash_capture_reply(Shard& shard, Op& op, KvObj* object);
// The readers of t_hash.cc for such a view, by command. False: the command is not a hash reader.
bool hash_view_reply(Op& op, KvObj* object, HashReplyView& view);
bool hash_field_value_ro(const KvObj* object, Slice field, Slice& value);
// A read-only visitor over the hash's physical cursor, for the builder of read-local views.
uint64_t hash_read_visit(const KvObj* object, uint64_t cursor, uint64_t count, void* context,
                         void (*visit)(void*, Slice, Slice));

// (The active-cycle reap hook, hash_ttl_active_reap, is declared in flatstore.h next to its caller.)
// HSET semantics: writing a field's value clears that field's TTL (Redis 7.4).
void hash_ttl_clear_field(Shard& shard, KvObj* object, Slice field);

CommandTable hash_ttl_command_table();

}  // namespace tomo
