// kvobj.h — object layout, construction and lifetime helpers shared by FlatStore and commands.
// The header and key occupy one allocation, followed by inline string/compact bytes, an integer,
// or an external pointer. External ownership is explicit; these helpers do not publish objects.
//
// Layout, contiguous, in this order:
//   [ hdr 8B ][ klen_ext u32? ][ expire_at i64? ][ key bytes ][ value: bytes | ptr | i64 | compact ]
//
// A shard owns each resident object without a refcount or shared-integer cache. Values move or
// are copied between keys, never shared; a cross-thread refcount would add a shared-line write.
// Read-local readers can borrow eligible strings under QSBR, and sends can borrow value bytes;
// replacement and reclamation must respect those lifetimes. Header/key embedding avoids separate small-value
// allocations. FlatStore's slot stores the 15-bit hash tag; KvObj stores no hash. Beside the layout
// flags in one byte stand five bits for the eviction policy: the step of the last use (use_steps.h)
// or an LFU count. Only the owner writes them.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <new>
#include "../base/slice.h"
#include "../base/alloc.h"
#include "../net/resp.h"
#include "store_ttl.h"
#include "typeval.h"

namespace tomo {

// Owner-local suppression while executing a reserved-key mutation.
inline thread_local bool word_publish_suppressed = false;

inline bool word_publish_aligned(const void* p) {
    return (reinterpret_cast<uintptr_t>(p) & (alignof(int64_t) - 1)) == 0;
}
inline int64_t word_publish_load(const char* p) {
    if (word_publish_aligned(p))
        return __atomic_load_n(reinterpret_cast<const int64_t*>(p), __ATOMIC_ACQUIRE);
    int64_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}
inline void word_publish_store(char* p, int64_t value) {
    // The caller checks the byte address before forming any typed pointer.
    if (!word_publish_aligned(p)) std::abort();
    __atomic_store_n(reinterpret_cast<int64_t*>(p), value, __ATOMIC_RELEASE);
}

enum class Type : uint8_t {
    String = 0,
    Hash = 1,
    List = 2,
    Set = 3,
    Zset = 4,
    Stream = 5,
};

enum class Enc : uint8_t {
    Raw = 0,      // value bytes inline in this block
    Int = 1,      // value IS an int64 held in the block; no bytes, no allocation
    Extern = 2,   // value lives in a separate block; the slot holds a void*
    Compact = 3,  // collection metadata and packed bytes live in the KvObj tail
};

// The setting `embed-max`, in bytes: a string of up to that many lives in the block of its key's
// object, a longer one in a block of its own. One block saves an allocation and, for a read, the
// miss behind a pointer. A block of its own is written anew without the key. Where the two cross in
// cost depends on the machine and on the commands, so it is a setting, 0 for never in one block.
// It decides for the values that are built from now on. An object's header says where its value is,
// so every layout can be read whatever the setting is, and nothing that is saved depends on it.
// Every SET reads it and only CONFIG SET writes it, so it has a cache line to itself.
inline constexpr uint32_t kEmbedMaxDefault = 1024;
struct alignas(64) EmbedMax {
    std::atomic<uint32_t> bytes{kEmbedMaxDefault};
};
inline constinit EmbedMax g_embed_max;
// An empty value has no bytes to put elsewhere, so it always lives in its object's block.
inline bool string_embeds(uint32_t length) {
    return length <= g_embed_max.bytes.load(std::memory_order_relaxed);
}

struct KvObjFlags {
    // Physical layout bit: an eight-byte deadline slot follows klen_ext.  PERSIST writes -1 into
    // that slot; logical volatility is KvObj::has_ttl(), not this bit alone.
    static constexpr uint8_t HasTtl = 1u << 0;
    static constexpr uint8_t KeyExt =
        1u << 1;  // long key or nonzero namespace; u32 length follows hdr
    // Re-headering a collection moves this ownership bit to the replacement before FlatStore
    // retires the old header. Both headers briefly name the pointer; exactly one may destroy it.
    static constexpr uint8_t OwnsExtern = 1u << 2;
    // Bits 3..7 are the optional five-bit eviction metadata. They are never written while
    // maxmemory is disabled. See KvObj::eviction_meta().
    static constexpr uint8_t LayoutMask = HasTtl | KeyExt | OwnsExtern;
};

// Layout and the eviction score share this byte. Readers can load it
// during capture but never update the object: they report what they read, and
// the owner writes the score. The table slot publishes the object
// and QSBR protects the allocation. Relaxed flag loads suffice for immutable
// published layout bits. Compound assignments are relaxed load/store pairs
// and require owner serialization.
class KvObjFlagByte {
    friend struct KvObj;
    uint8_t value_;

public:
    KvObjFlagByte() = default;
    KvObjFlagByte(const KvObjFlagByte&) = delete;
    KvObjFlagByte& operator=(const KvObjFlagByte&) = delete;
    operator uint8_t() const { return __atomic_load_n(&value_, __ATOMIC_RELAXED); }
    KvObjFlagByte& operator=(uint8_t value) {
        __atomic_store_n(&value_, value, __ATOMIC_RELAXED);
        return *this;
    }
    KvObjFlagByte& operator&=(uint8_t mask) {
        *this = static_cast<uint8_t>(static_cast<uint8_t>(*this) & mask);
        return *this;
    }
    KvObjFlagByte& operator|=(uint8_t mask) {
        *this = static_cast<uint8_t>(static_cast<uint8_t>(*this) | mask);
        return *this;
    }
};
static_assert(sizeof(KvObjFlagByte) == 1 && alignof(KvObjFlagByte) == 1);

// Eight-byte positional header for a separately sized allocation. FlatStore/command construction
// owns mutations; foreign string readers use read_local accessors under the store's QSBR protocol.
// Accessors borrow the key/value, and no accessor extends their lifetime. Layout/encoding must
// match the allocated tail; setters do not check capacity or publish the object. Extern values
// are destroyed by kvobj_free_with_capacity only when OwnsExtern is set; compact values live in
// the tail. Read-local-eligible published string contents require replacement, not in-place writes.
struct KvObj {
    uint8_t type;         // Type
    uint8_t enc;          // Enc
    KvObjFlagByte flags;  // KvObjFlags and eviction score
    uint8_t klen8;        // short DB-0 length, or namespace-1 when KeyExt is set (255 = DB 0)
    uint32_t vlen;        // inline value length, or external length when Enc::Extern

    Enc encoding() const { return static_cast<Enc>(enc); }

    uint32_t raw_length_relaxed() const { return vlen; }
    void init_raw_length(uint32_t length) { vlen = length; }
    void init_nonraw_length(uint32_t length) { vlen = length; }
    void store_raw_length_relaxed(uint32_t length) { vlen = length; }

    bool has_ttl_slot() const { return (flags & KvObjFlags::HasTtl) != 0; }

    uint8_t eviction_meta() const { return static_cast<uint8_t>(flags >> 3); }
    void set_eviction_meta(uint8_t meta) {
        flags = static_cast<uint8_t>((flags & KvObjFlags::LayoutMask) | ((meta & 0x1f) << 3));
    }
    // Foreign fused readers load the byte atomically and use only its layout bits, which never
    // change on a published object. Their score changes reach the owner through LocalAccessLog.
    uint8_t read_local_flags() const { return __atomic_load_n(&flags.value_, __ATOMIC_ACQUIRE); }
    // Owner only, on a published object: the five score bits change in place.
    void set_eviction_meta_atomic(uint8_t meta) {
        const uint8_t layout =
            __atomic_load_n(&flags.value_, __ATOMIC_RELAXED) & KvObjFlags::LayoutMask;
        __atomic_store_n(&flags.value_, static_cast<uint8_t>(layout | ((meta & 0x1f) << 3)),
                         __ATOMIC_RELEASE);
    }
    // ---- layout arithmetic -------------------------------------------------------------------
    // Everything after the header is optional and positional, so all offsets are computed rather
    // than stored. Kept in one place: get these wrong and every accessor is wrong together.
    uint32_t klen_ext_bytes() const { return (flags & KvObjFlags::KeyExt) ? 4u : 0u; }
    uint32_t ttl_bytes() const { return (flags & KvObjFlags::HasTtl) ? 8u : 0u; }

    char* tail() { return reinterpret_cast<char*>(this) + sizeof(KvObj); }
    const char* tail() const { return reinterpret_cast<const char*>(this) + sizeof(KvObj); }

    uint32_t klen() const {
        if (flags & KvObjFlags::KeyExt) {
            uint32_t k;
            std::memcpy(&k, tail(), 4);
            return k;
        }
        return klen8;
    }

    char* key_ptr() { return tail() + klen_ext_bytes() + ttl_bytes(); }
    const char* key_ptr() const { return tail() + klen_ext_bytes() + ttl_bytes(); }
    // Nonzero namespaces use KeyExt even for short keys. klen8 encodes ns-1;
    // DB-0 extended keys use 255, which decodes to namespace zero.
    uint8_t key_namespace() const {
        if constexpr (kSingleDatabase) return 0;
        return (flags & KvObjFlags::KeyExt) ? static_cast<uint8_t>(klen8 + 1) : 0;
    }
    Slice key() const {
        if constexpr (kSingleDatabase) return Slice(key_ptr(), klen());
        return probe_key<false>(flags);
    }

    uint32_t read_local_klen(uint8_t stable_flags) const {
        if (stable_flags & KvObjFlags::KeyExt) {
            uint32_t k;
            std::memcpy(&k, tail(), 4);
            return k;
        }
        return klen8;
    }
    const char* read_local_key_ptr(uint8_t stable_flags) const {
        const uint32_t ext = (stable_flags & KvObjFlags::KeyExt) ? 4u : 0u;
        const uint32_t ttl = (stable_flags & KvObjFlags::HasTtl) ? 8u : 0u;
        return tail() + ext + ttl;
    }
    Slice read_local_key(uint8_t stable_flags) const {
        if constexpr (kSingleDatabase)
            return Slice(read_local_key_ptr(stable_flags), read_local_klen(stable_flags));
        return probe_key<true>(stable_flags);
    }

    template <bool Stable>
    __attribute__((always_inline)) Slice probe_key(uint8_t layout) const {
        // A short key is necessarily DB 0: its identity is just the zero-extended
        // length. The branch tests KeyExt, with a local ELF symbol
        // (no allocated bytes) for the exact-layout kind-A measurement twin.
#if defined(__GNUC__) && defined(__x86_64__)
        asm goto(
            "testb %1, %0\n\t"
            ".local tomo_multidb2_pad_%=\n"
            "tomo_multidb2_pad_%=:\n\t"
            "jnz %l[extended]"
            :
            : "q"(layout), "i"(KvObjFlags::KeyExt)
            : "cc"
            : extended);
#else
        if (layout & KvObjFlags::KeyExt) goto extended;
#endif
        return Slice(tail() + ((layout & KvObjFlags::HasTtl) ? 8u : 0u), klen8);
    extended:
        // Keep the general decoder independent of the short-key branch. Changing JNZ to JMP
        // routes every PAD probe through it without moving a single text byte.
        // The compiler must not specialize this block for KeyExt being set.
        asm("" : "+r"(layout));
        if constexpr (!Stable) return Slice(key_ptr(), klen(), key_namespace());
        return Slice(read_local_key_ptr(layout), read_local_klen(layout),
                     (layout & KvObjFlags::KeyExt) ? static_cast<uint8_t>(klen8 + 1) : 0);
    }

    // Header and TTL slot are multiples of eight: only base, extended length field,
    // and key length affect the residue. Do not decode TTL or form a typed pointer.
    bool int_word_aligned() const {
        const uint32_t ext = klen_ext_bytes();
        return ((reinterpret_cast<uintptr_t>(this) + ext + klen()) & 7u) == 0;
    }

    char* val_ptr() { return key_ptr() + klen(); }
    const char* val_ptr() const { return key_ptr() + klen(); }

    int64_t expire_at_ms() const {
        if (!has_ttl_slot()) return -1;
        int64_t t;
        std::memcpy(&t, tail() + klen_ext_bytes(), 8);
        return t;
    }
    bool has_ttl() const { return expire_at_ms() >= 0; }
    int64_t read_local_expire_at_ms(uint8_t stable_flags) const {
        if (!(stable_flags & KvObjFlags::HasTtl)) return -1;
        const uint32_t ext = (stable_flags & KvObjFlags::KeyExt) ? 4u : 0u;
        return word_publish_load(tail() + ext);
    }
    void set_expire_at_ms(int64_t t) {
        // Only valid when the object was built with HasTtl — the slot must already exist.
        std::memcpy(tail() + klen_ext_bytes(), &t, 8);
    }

    // ---- value access ------------------------------------------------------------------------
    Slice str_value() const {
        if (encoding() == Enc::Extern) {
            void* p;
            std::memcpy(&p, val_ptr(), sizeof(void*));
            return Slice(static_cast<const char*>(p), vlen);
        }
        return Slice(val_ptr(), raw_length_relaxed());  // Enc::Raw
    }
    const char* str_data() const {
        if (encoding() == Enc::Extern) {
            void* p;
            std::memcpy(&p, val_ptr(), sizeof(void*));
            return static_cast<const char*>(p);
        }
        return val_ptr();
    }
    Slice read_local_str_value(uint8_t stable_flags) const {
        const char* value = read_local_key_ptr(stable_flags) + read_local_klen(stable_flags);
        if (encoding() == Enc::Extern) {
            void* p;
            std::memcpy(&p, value, sizeof(void*));
            return Slice(static_cast<const char*>(p), vlen);
        }
        return Slice(value, raw_length_relaxed());
    }
    int64_t int_value() const {
        int64_t v;
        std::memcpy(&v, val_ptr(), 8);
        return v;
    }
    int64_t read_local_int_value(uint8_t stable_flags) const {
        const char* value = read_local_key_ptr(stable_flags) + read_local_klen(stable_flags);
        return word_publish_load(value);
    }
    void set_int_value(int64_t v) { std::memcpy(val_ptr(), &v, 8); }

    void* external_ptr() const {
        void* p;
        std::memcpy(&p, val_ptr(), sizeof(void*));
        return p;
    }
    void set_external_ptr(void* p) { std::memcpy(val_ptr(), &p, sizeof(void*)); }

    bool is_int() const { return encoding() == Enc::Int; }
    bool is_type(Type t) const { return static_cast<Type>(type) == t; }
};

static_assert(sizeof(KvObj) == 8, "KvObj header must stay 8 bytes");

inline size_t kvobj_alloc_size(KeyIdentity key_identity, uint32_t vlen, bool has_ttl_slot, Enc enc);

// Metadata inside an Enc::Compact KvObj tail, followed by entries in Compact's exact
// [ULEB128 length][payload] format. Bytes are memcpy'd to/from Compact::data(), and CompactView
// carries its own copy of the codec; keep both formats identical.
// The enclosing object owns both; this overlay has no destructor, vector or external owner.
// Callers serialize mutations and provide sufficient tail capacity; memcpy accessors tolerate
// the key-dependent unaligned position. No bounds checks or publication operations are supplied.
// Hash/list/set/zset/stream share this one-allocation form. aux0/aux1 carry hash logical bytes/PRNG,
// set small-encoding metadata, or stream last-live ID components; list and zset leave them zero.
struct EmbeddedCompact {
    // val_ptr() follows a variable-length key and is not naturally aligned. Keep the metadata as
    // bytes and use memcpy loads/stores, just like KvObj's TTL and external pointer accessors.
    // This preserves the dense layout without relying on x86's permissive unaligned accesses.
    uint8_t bytes[32];

    uint32_t entries() const { return load<uint32_t>(0); }
    uint32_t encoded_bytes() const { return load<uint32_t>(4); }
    uint64_t payload_bytes() const { return load<uint64_t>(8); }
    uint64_t aux0() const { return load<uint64_t>(16); }
    uint64_t aux1() const { return load<uint64_t>(24); }

    void set_entries(uint32_t value) { store(0, value); }
    void set_encoded_bytes(uint32_t value) { store(4, value); }
    void set_payload_bytes(uint64_t value) { store(8, value); }
    void set_aux0(uint64_t value) { store(16, value); }
    void set_aux1(uint64_t value) { store(24, value); }

    uint8_t* data() { return bytes + sizeof(bytes); }
    const uint8_t* data() const { return bytes + sizeof(bytes); }

private:
    template <typename T>
    T load(uint32_t offset) const {
        T value;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    }
    template <typename T>
    void store(uint32_t offset, T value) {
        std::memcpy(bytes + offset, &value, sizeof(value));
    }
};
static_assert(sizeof(EmbeddedCompact) == 32, "embedded collection metadata must stay compact");

// Resident packed bytes above this size move one-way to the ordinary external wrapper. The limit
// is independent of string policy; allocator-class slack below it is usable in place.
inline constexpr uint32_t kCollectionEmbedMax = 192;

inline EmbeddedCompact* embedded_compact(KvObj* o) {
    return reinterpret_cast<EmbeddedCompact*>(o->val_ptr());
}
inline const EmbeddedCompact* embedded_compact(const KvObj* o) {
    return reinterpret_cast<const EmbeddedCompact*>(o->val_ptr());
}

inline uint32_t embedded_compact_capacity(const KvObj* o) {
    const size_t prefix = static_cast<size_t>(o->val_ptr() - reinterpret_cast<const char*>(o)) +
                          sizeof(EmbeddedCompact);
    const size_t allocation = good_size(kvobj_alloc_size(
        o->key().identity(), o->vlen, (o->flags & KvObjFlags::HasTtl) != 0, Enc::Compact));
    const size_t slack = allocation > prefix ? allocation - prefix : 0;
    return static_cast<uint32_t>(std::min<size_t>(slack, kCollectionEmbedMax));
}

// A non-owning facade over either the current external Compact or embedded bytes. Entry.offset
// remains absolute for external gap buffers and zero-based for embedded buffers; logical() is the
// only sanctioned conversion, as in Compact; never derive a logical offset from Entry.offset
// directly. Embedded small-N access rescans linearly without a side index. Use on a
// caller-serialized collection, or privately during construction;
// neither the view nor its iterators retain storage or publish it. Mutations invalidate borrowed
// entries. A default view must be bound before use; invalid boundaries/capacity return false.
// External operations delegate allocation/failure handling to Compact; embedded mutations do not
// allocate and require input bytes that are not invalidated by their memmove.
class CompactView {
public:
    using Entry = Compact::Entry;

    // Borrows the same representation as its view. Dereference/advance require a current,
    // non-end position; construction of a temporary view does not extend the backing lifetime.
    // As in Compact::Iterator the entry under the cursor is decoded once, on arrival, and serves
    // both the read and the step past it.
    class Iterator {
    public:
        Iterator() = default;
        const Entry& operator*() const { return entry_; }  // as Compact::Iterator
        Iterator& operator++() {
            logical_ += entry_.span;
            index_++;
            arrive();
            return *this;
        }
        bool operator==(const Iterator& rhs) const {
            return external_ == rhs.external_ && embedded_ == rhs.embedded_ && index_ == rhs.index_;
        }
        bool operator!=(const Iterator& rhs) const { return !(*this == rhs); }

    private:
        friend class CompactView;
        Iterator(Compact* external, EmbeddedCompact* embedded, uint32_t capacity, uint32_t index,
                 uint32_t logical)
            : external_(external),
              embedded_(embedded),
              capacity_(capacity),
              index_(index),
              logical_(logical) {
            arrive();
        }
        // At the end, or on bytes that do not decode, the entry is empty with a zero span.
        void arrive() {
            const bool decoded =
                external_
                    ? external_->at_known_offset(logical_, index_, entry_)
                    : CompactView(embedded_, capacity_).decode_inline(logical_, index_, entry_);
            if (!decoded) entry_ = Entry{};
        }
        Compact* external_ = nullptr;
        EmbeddedCompact* embedded_ = nullptr;
        uint32_t capacity_ = 0;
        uint32_t index_ = 0;
        uint32_t logical_ = 0;
        Entry entry_;
    };

    CompactView() = default;
    explicit CompactView(Compact* external) : external_(external) {}
    CompactView(EmbeddedCompact* embedded, uint32_t capacity)
        : embedded_(embedded), capacity_(capacity) {}

    uint32_t size() const { return external_ ? external_->size() : embedded_->entries(); }
    uint64_t payload_bytes() const {
        return external_ ? external_->payload_bytes() : embedded_->payload_bytes();
    }
    // As Compact::listpack_bytes; an embedded value is short enough to be counted each time.
    uint64_t listpack_bytes() const {
        if (external_) return external_->listpack_bytes();
        uint64_t bytes = Compact::kListpackFrame;
        for (const Entry& entry : *this) bytes += Compact::listpack_entry_bytes(entry.value);
        return bytes;
    }
    size_t encoded_bytes() const {
        return external_ ? external_->encoded_bytes() : embedded_->encoded_bytes();
    }
    size_t capacity_bytes() const { return external_ ? external_->capacity_bytes() : 0; }
    bool empty() const { return size() == 0; }
    const uint8_t* data() const { return external_ ? external_->data() : embedded_->data(); }
    uint32_t logical(const Entry& entry) const {
        return external_ ? external_->logical(entry) : entry.offset;
    }

    Iterator begin() const { return Iterator(external_, embedded_, capacity_, 0, 0); }
    Iterator end() const {
        return Iterator(external_, embedded_, capacity_, size(),
                        static_cast<uint32_t>(encoded_bytes()));
    }

    bool at(uint32_t index, Entry& out) const {
        if (external_) return external_->at(index, out);
        if (index >= embedded_->entries()) return false;
        uint32_t offset = 0;
        for (uint32_t i = 0; i <= index; i++) {
            if (!decode_inline(offset, i, out)) return false;
            if (i != index) offset += out.span;
        }
        return true;
    }
    bool first(Entry& out) const { return at(0, out); }
    bool last(Entry& out) const { return size() && at(size() - 1, out); }
    bool next(const Entry& current, Entry& out) const {
        if (external_) return external_->next(current, out);
        if (current.index + 1 >= embedded_->entries()) return false;
        Entry checked;
        return decode_inline(current.offset, current.index, checked) &&
               checked.span == current.span &&
               decode_inline(current.offset + current.span, current.index + 1, out);
    }
    bool at_known_offset(uint32_t logical, uint32_t index, Entry& out) const {
        return external_ ? external_->at_known_offset(logical, index, out)
                         : decode_inline(logical, index, out);
    }
    bool at_offset(uint32_t logical_offset, Entry& out) const {
        if (external_) return external_->at_offset(logical_offset, out);
        uint32_t offset = 0;
        for (uint32_t index = 0; index < embedded_->entries(); index++) {
            if (offset == logical_offset) return decode_inline(offset, index, out);
            Entry entry;
            if (!decode_inline(offset, index, entry) || offset > logical_offset) return false;
            offset += entry.span;
        }
        return false;
    }

    bool append(Slice value) { return insert(static_cast<uint32_t>(encoded_bytes()), value); }
    bool prepend(Slice value) { return insert(0, value); }

    bool insert(uint32_t logical_offset, Slice value) {
        if (external_) return external_->insert(logical_offset, value);
        const uint32_t old_entries = embedded_->entries();
        const uint32_t old_encoded = embedded_->encoded_bytes();
        if (old_entries == std::numeric_limits<uint32_t>::max()) return false;
        if (logical_offset > old_encoded) return false;
        if (logical_offset != old_encoded) {
            Entry boundary;
            if (!at_offset(logical_offset, boundary)) return false;
        }
        const uint32_t header = varint_size(value.n);
        const uint64_t next = static_cast<uint64_t>(old_encoded) + header + value.n;
        if (next > capacity_) return false;
        const uint32_t span = header + value.n;
        uint8_t* bytes = embedded_->data();
        std::memmove(bytes + logical_offset + span, bytes + logical_offset,
                     old_encoded - logical_offset);
        encode_varint(bytes + logical_offset, value.n);
        if (value.n) std::memcpy(bytes + logical_offset + header, value.p, value.n);
        embedded_->set_encoded_bytes(old_encoded + span);
        embedded_->set_entries(old_entries + 1);
        embedded_->set_payload_bytes(embedded_->payload_bytes() + value.n);
        return true;
    }

    bool replace(const Entry& old_entry, Slice value) {
        if (external_) return external_->replace(old_entry, value);
        Entry checked;
        if (!at(old_entry.index, checked) || checked.offset != old_entry.offset ||
            checked.span != old_entry.span)
            return false;
        const uint32_t new_span = varint_size(value.n) + value.n;
        const uint32_t old_encoded = embedded_->encoded_bytes();
        const uint64_t old_payload = embedded_->payload_bytes();
        const uint64_t next = static_cast<uint64_t>(old_encoded) - checked.span + new_span;
        if (next > capacity_) return false;
        uint8_t* bytes = embedded_->data();
        const uint32_t tail = old_encoded - checked.offset - checked.span;
        std::memmove(bytes + checked.offset + new_span, bytes + checked.offset + checked.span,
                     tail);
        encode_varint(bytes + checked.offset, value.n);
        const uint32_t header = varint_size(value.n);
        if (value.n) std::memcpy(bytes + checked.offset + header, value.p, value.n);
        embedded_->set_encoded_bytes(static_cast<uint32_t>(next));
        embedded_->set_payload_bytes(old_payload - checked.value.n + value.n);
        return true;
    }

    bool insert_before(const Entry& entry, Slice value) {
        Entry checked;
        if (!at(entry.index, checked) || checked.offset != entry.offset ||
            checked.span != entry.span)
            return false;
        return insert(logical(checked), value);
    }
    bool insert_after(const Entry& entry, Slice value) {
        Entry checked;
        if (!at(entry.index, checked) || checked.offset != entry.offset ||
            checked.span != entry.span)
            return false;
        return insert(logical(checked) + checked.span, value);
    }

    bool erase(const Entry& entry) {
        if (external_) return external_->erase(entry);
        Entry checked;
        if (!at(entry.index, checked) || checked.offset != entry.offset ||
            checked.span != entry.span)
            return false;
        uint8_t* bytes = embedded_->data();
        const uint32_t old_encoded = embedded_->encoded_bytes();
        const uint32_t old_entries = embedded_->entries();
        const uint64_t old_payload = embedded_->payload_bytes();
        const uint32_t tail = old_encoded - checked.offset - checked.span;
        std::memmove(bytes + checked.offset, bytes + checked.offset + checked.span, tail);
        embedded_->set_encoded_bytes(old_encoded - checked.span);
        embedded_->set_entries(old_entries - 1);
        embedded_->set_payload_bytes(old_payload - checked.value.n);
        return true;
    }
    bool pop_front(uint32_t* payload_size = nullptr) {
        if (external_) return external_->pop_front(payload_size);
        Entry entry;
        if (!first(entry)) return false;
        if (payload_size) *payload_size = entry.value.n;
        return erase(entry);
    }
    bool pop_back(uint32_t* payload_size = nullptr) {
        if (external_) return external_->pop_back(payload_size);
        Entry entry;
        if (!last(entry)) return false;
        if (payload_size) *payload_size = entry.value.n;
        return erase(entry);
    }

    bool erase_range(uint32_t first_logical, uint32_t last_logical) {
        if (external_) return external_->erase_range(first_logical, last_logical);
        const uint32_t old_encoded = embedded_->encoded_bytes();
        if (first_logical > last_logical || last_logical > old_encoded) return false;
        if (first_logical == last_logical) return true;
        Entry first;
        if (!at_offset(first_logical, first)) return false;
        uint32_t offset = first_logical;
        uint32_t removed = 0;
        uint64_t payload = 0;
        while (offset < last_logical) {
            Entry entry;
            if (!at_offset(offset, entry) || offset + entry.span > last_logical) return false;
            offset += entry.span;
            removed++;
            payload += entry.value.n;
        }
        if (offset != last_logical) return false;
        std::memmove(embedded_->data() + first_logical, embedded_->data() + last_logical,
                     old_encoded - last_logical);
        embedded_->set_encoded_bytes(old_encoded - (last_logical - first_logical));
        embedded_->set_entries(embedded_->entries() - removed);
        embedded_->set_payload_bytes(embedded_->payload_bytes() - payload);
        return true;
    }

private:
    static uint32_t varint_size(uint32_t value) {
        uint32_t size = 1;
        while (value >= 0x80) {
            value >>= 7;
            size++;
        }
        return size;
    }
    static void encode_varint(uint8_t* destination, uint32_t value) {
        while (value >= 0x80) {
            *destination++ = static_cast<uint8_t>((value & 0x7f) | 0x80);
            value >>= 7;
        }
        *destination = static_cast<uint8_t>(value);
    }
    bool decode_inline(uint32_t offset, uint32_t index, Entry& out) const {
        const uint32_t encoded = embedded_->encoded_bytes();
        if (offset >= encoded) return false;
        uint32_t value = 0;
        uint32_t shift = 0;
        uint32_t position = offset;
        for (uint32_t count = 0; count < 5 && position < encoded; count++, position++) {
            const uint8_t byte = embedded_->data()[position];
            if (shift == 28 && (byte & 0xf0)) return false;
            value |= static_cast<uint32_t>(byte & 0x7f) << shift;
            if (!(byte & 0x80)) {
                const uint32_t header = position - offset + 1;
                if (static_cast<uint64_t>(offset) + header + value > encoded) return false;
                out =
                    Entry{Slice(reinterpret_cast<const char*>(embedded_->data() + offset + header),
                                value),
                          offset, header + value, index};
                return true;
            }
            shift += 7;
        }
        return false;
    }

    Compact* external_ = nullptr;
    EmbeddedCompact* embedded_ = nullptr;
    uint32_t capacity_ = 0;
};

// Borrows either a collection KvObj (embedded or external) or a CompactValue wrapper. The caller
// serializes mutations and keeps the selected representation alive; this facade does not publish,
// free or retain it. compact() requires compact encoding; aux access requires embedded storage.
// Guarded mutation methods return false for an expanded encoding or delegate capacity/allocation
// failures to CompactView. Replacing compact bytes can invalidate existing entries/iterators.
class CollectionRef {
public:
    explicit CollectionRef(KvObj* object) : object_(object) {
        if (static_cast<Enc>(object->enc) == Enc::Compact)
            embedded_ = embedded_compact(object);
        else
            external_ = static_cast<CompactValue*>(object->external_ptr());
    }
    explicit CollectionRef(CompactValue* external) : external_(external) {}

    bool is_embedded() const { return embedded_ != nullptr; }
    CollectionEncoding encoding() const {
        return embedded_ ? CollectionEncoding::Compact : external_->encoding();
    }
    uint32_t entries() const { return embedded_ ? embedded_->entries() : external_->entries(); }
    uint64_t payload_bytes() const {
        return embedded_ ? embedded_->payload_bytes() : external_->payload_bytes();
    }
    // Inlined, so that the three words of the view stay in registers: a lookup among a few members
    // would wait for them on their way through memory.
    [[gnu::always_inline]] CompactView compact() const {
        return embedded_ ? CompactView(embedded_, embedded_compact_capacity(object_))
                         : CompactView(&external_->mutable_compact());
    }
    CompactView::Iterator begin() const { return compact().begin(); }
    CompactView::Iterator end() const { return compact().end(); }

    bool append(Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().append(value);
    }
    bool prepend(Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().prepend(value);
    }
    bool insert(uint32_t logical, Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().insert(logical, value);
    }
    bool replace(const Compact::Entry& entry, Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().replace(entry, value);
    }
    bool insert_before(const Compact::Entry& entry, Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().insert_before(entry, value);
    }
    bool insert_after(const Compact::Entry& entry, Slice value) {
        return encoding() == CollectionEncoding::Compact && compact().insert_after(entry, value);
    }
    bool erase(const Compact::Entry& entry) {
        return encoding() == CollectionEncoding::Compact && compact().erase(entry);
    }
    bool pop_front(uint32_t* payload = nullptr) {
        return encoding() == CollectionEncoding::Compact && compact().pop_front(payload);
    }
    bool pop_back(uint32_t* payload = nullptr) {
        return encoding() == CollectionEncoding::Compact && compact().pop_back(payload);
    }
    bool erase_range(uint32_t first, uint32_t last) {
        return encoding() == CollectionEncoding::Compact && compact().erase_range(first, last);
    }
    bool replace_compact(Compact&& replacement) {
        if (encoding() != CollectionEncoding::Compact) return false;
        if (!embedded_) return external_->replace_compact(std::move(replacement));
        if (replacement.encoded_bytes() > embedded_compact_capacity(object_)) return false;
        embedded_->set_entries(replacement.size());
        embedded_->set_encoded_bytes(static_cast<uint32_t>(replacement.encoded_bytes()));
        embedded_->set_payload_bytes(replacement.payload_bytes());
        if (embedded_->encoded_bytes())
            std::memcpy(embedded_->data(), replacement.data(), embedded_->encoded_bytes());
        return true;
    }

    bool compact_fits(const CompactLimit& limit, uint32_t resulting_entries,
                      uint32_t incoming_max) const {
        return encoding() == CollectionEncoding::Compact &&
               resulting_entries <= limit.max_entries && incoming_max <= limit.max_value;
    }
    bool list_fits(const CompactLimit& limit, uint32_t resulting_entries,
                   uint64_t resulting_payload) const {
        return encoding() == CollectionEncoding::Compact &&
               resulting_entries <= limit.max_entries && resulting_payload <= limit.max_value;
    }
    bool embedded_bytes_fit(uint64_t resulting_encoded) const {
        return !embedded_ || resulting_encoded <= embedded_compact_capacity(object_);
    }

    template <typename T>
    T* external_as() const {
        return static_cast<T*>(external_);
    }
    uint64_t aux0() const { return embedded_->aux0(); }
    uint64_t aux1() const { return embedded_->aux1(); }
    void set_aux0(uint64_t value) { embedded_->set_aux0(value); }
    void set_aux1(uint64_t value) { embedded_->set_aux1(value); }
    KvObj* object() const { return object_; }

private:
    KvObj* object_ = nullptr;
    CompactValue* external_ = nullptr;
    EmbeddedCompact* embedded_ = nullptr;
};

// ---- construction ----------------------------------------------------------------------------
// Compute header, optional fields, key and physical representation bytes. Construction policy
// selects the encoding first; the caller rounds this request with good_size.
inline size_t kvobj_alloc_size(KeyIdentity key_identity, uint32_t vlen, bool has_ttl_slot,
                               Enc enc) {
    size_t n = sizeof(KvObj);
    if (key_identity >= 255) n += 4;
    if (has_ttl_slot) n += 8;
    n += static_cast<uint32_t>(key_identity);
    switch (enc) {
        case Enc::Int:
            n += 8;
            break;
        case Enc::Extern:
            n += sizeof(void*);
            break;
        case Enc::Compact:
            n += vlen;
            break;
        case Enc::Raw:
            n += vlen;
            break;
    }
    return n;
}

// The allocator classes, including positional key/TTL fields, determine the cost.
// This predicate is used only when a private string block is about to be built.
inline const char* string_encoding_name(const KvObj* object) {
    if (object->is_int()) return "int";
    return object->encoding() == Enc::Extern ? "raw" : "embstr";
}

// Initialize the complete positional header before any TTL/key/value pointer is decoded.
// KeyExt is determined by identity, not length: a short namespaced key also needs
// klen_ext, with namespace-1 in klen8 (255 denotes namespace zero for long keys).
// In the single-database image a private replacement reuses the source's flags/klen8 (with TTL
// adjusted, the same bytes recomputation would give) to preserve that image's existing code
// generation; the extended-length write is shared.
__attribute__((always_inline)) inline void kvobj_init_header(KvObj* object, Slice key, uint8_t type,
                                                             uint8_t enc, uint32_t length,
                                                             bool has_ttl_slot,
                                                             uint8_t extra_flags = 0,
                                                             const KvObj* source = nullptr) {
    object->type = type;
    object->enc = enc;
    if (kSingleDatabase && source) {
        object->flags = static_cast<uint8_t>((source->flags & ~KvObjFlags::HasTtl) |
                                             (has_ttl_slot ? KvObjFlags::HasTtl : 0));
        object->klen8 = source->klen8;
    } else {
        if (source) extra_flags = source->flags & ~(KvObjFlags::HasTtl | KvObjFlags::KeyExt);
        object->flags =
            static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                 (key.identity() >= 255 ? KvObjFlags::KeyExt : 0) | extra_flags);
        object->klen8 =
            static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    }
    object->init_nonraw_length(length);
    if (key.identity() >= 255) {
        const uint32_t key_length = key.n;
        std::memcpy(object->tail(), &key_length, sizeof(key_length));
    }
}

inline uint32_t kvobj_read_local_raw_length(const KvObj* object) {
    return object->raw_length_relaxed();
}

inline uint32_t kvobj_string_length(const KvObj* object) {
    if (object->encoding() == Enc::Raw) return kvobj_read_local_raw_length(object);
    return object->vlen;
}

inline void kvobj_read_local_copy_raw(const KvObj* object, uint8_t stable_flags, uint32_t length,
                                      char* destination) {
    const char* source =
        object->read_local_key_ptr(stable_flags) + object->read_local_klen(stable_flags);
    if (length) std::memcpy(destination, source, length);
}

// Compatibility scratch parameter for string-value callers; kvobj_string_value returns a
// borrowed object Slice and does not copy bytes into this buffer or extend the object's lifetime.
struct alignas(uint64_t) KvObjRawReadBuffer {
    std::array<char, 1> bytes;
};

inline Slice kvobj_string_value(const KvObj* object, KvObjRawReadBuffer&) {
    return object->str_value();
}

// Initialize an unpublished raw string in caller-owned mem, sized for the header, optional
// TTL/extended key and copied key/value. Returns nullptr for null mem;
// no allocation or publication occurs. The caller must supply non-overlapping source bytes and
// keep mem private until insertion. Forced inlining avoids an extra call on first insertion.
__attribute__((always_inline)) inline KvObj* /* TOMO_TOOL_BIND kvobj_init_raw_string */
kvobj_init_raw_string(void* mem, Slice key, Slice val, int64_t expire_at_ms = -1,
                      bool reserve_ttl_slot = false) {
    if (!mem) return nullptr;
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    auto* o = static_cast<KvObj*>(mem);
    o->type = static_cast<uint8_t>(Type::String);
    o->enc = static_cast<uint8_t>(Enc::Raw);
    o->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                    (key.identity() >= 255 ? KvObjFlags::KeyExt : 0));
    o->klen8 =
        static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    o->init_raw_length(val.n);
    if (key.identity() >= 255) {
        uint32_t k = key.n;
        std::memcpy(o->tail(), &k, 4);
    }
    if (has_ttl_slot) o->set_expire_at_ms(expire_at_ms);
    // Copy the key through the short-copy helper (which falls back for long keys). The value
    // uses library memcpy for the complete payload in the checked allocation.
    if (key.n) bytes_copy(o->key_ptr(), key.p, key.n);
    if (val.n) std::memcpy(o->val_ptr(), val.p, val.n);
    return o;
}

inline KvObj* /* TOMO_TOOL_BIND kvobj_init_int */ kvobj_init_int(void* mem, Slice key,
                                                                 int64_t value,
                                                                 int64_t expire_at_ms = -1,
                                                                 bool reserve_ttl_slot = false) {
    if (!mem) return nullptr;
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    auto* o = static_cast<KvObj*>(mem);
    o->type = static_cast<uint8_t>(Type::String);
    o->enc = static_cast<uint8_t>(Enc::Int);
    o->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                    (key.identity() >= 255 ? KvObjFlags::KeyExt : 0));
    o->klen8 =
        static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    o->init_nonraw_length(0);
    if (key.identity() >= 255) {
        uint32_t k = key.n;
        std::memcpy(o->tail(), &k, 4);
    }
    if (has_ttl_slot) o->set_expire_at_ms(expire_at_ms);
    if (key.n) bytes_copy(o->key_ptr(), key.p, key.n);
    o->set_int_value(value);
    return o;
}

// Allocate a class-rounded object, laid out as by an owner's SET (embed-max).
// force_raw requests external storage for special commands. Allocation can fail
// without throwing, freeing any partial allocation; callers can report OOM without unwinding.
inline KvObj* /* TOMO_TOOL_BIND kvobj_new_string */ kvobj_new_string(Slice key, Slice val,
                                                                     int64_t expire_at_ms = -1,
                                                                     bool reserve_ttl_slot = false,
                                                                     bool force_raw = false) {
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    const Enc enc = !force_raw && string_embeds(val.n) ? Enc::Raw : Enc::Extern;
    // Request the class-rounded size explicitly. try_overwrite may use good_size(request) bytes;
    // allocators that do not round like jemalloc (including ASAN) must still reserve that space.
    // Requesting just the raw size can let a class-slack overwrite exceed the allocation.
    const size_t n = good_size(kvobj_alloc_size(key.identity(), val.n, has_ttl_slot, enc));

    void* mem = alloc_raw(n);
    if (!mem) return nullptr;

    if (enc == Enc::Raw) {
        return kvobj_init_raw_string(mem, key, val, expire_at_ms, reserve_ttl_slot);
    }
    auto* o = static_cast<KvObj*>(mem);
    o->type = static_cast<uint8_t>(Type::String);
    o->enc = static_cast<uint8_t>(enc);
    o->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                    (key.identity() >= 255 ? KvObjFlags::KeyExt : 0) |
                                    KvObjFlags::OwnsExtern);
    o->klen8 =
        static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    o->init_nonraw_length(val.n);
    if (key.identity() >= 255) {
        uint32_t k = key.n;
        std::memcpy(o->tail(), &k, 4);
    }
    if (has_ttl_slot) o->set_expire_at_ms(expire_at_ms);
    if (key.n) bytes_copy(o->key_ptr(), key.p, key.n);
    // An empty raw string needs a stable address, but no external allocation.
    void* ext = val.n ? alloc_raw(good_size(val.n)) : o->val_ptr();
    if (!val.n) o->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
    if (!ext) {
        free_sized(mem, n);
        return nullptr;
    }
    if (val.n) std::memcpy(ext, val.p, val.n);
    std::memcpy(o->val_ptr(), &ext, sizeof(void*));
    return o;
}

inline KvObj* kvobj_new_int(Slice key, int64_t value, int64_t expire_at_ms = -1,
                            bool reserve_ttl_slot = false) {
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    const size_t n = good_size(kvobj_alloc_size(key.identity(), 0, has_ttl_slot, Enc::Int));
    void* mem = alloc_raw(n);
    if (!mem) return nullptr;

    return kvobj_init_int(mem, key, value, expire_at_ms, reserve_ttl_slot);
}

inline KvObj* /* TOMO_TOOL_BIND kvobj_new_typeval */ kvobj_new_typeval(
    Slice key, Type type, void* value, uint32_t value_size, int64_t expire_at_ms = -1,
    bool owns = true, bool reserve_ttl_slot = false) {
    if (type == Type::String || !value) return nullptr;
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    const size_t n =
        good_size(kvobj_alloc_size(key.identity(), value_size, has_ttl_slot, Enc::Extern));
    void* mem = alloc_raw(n);
    if (!mem) return nullptr;

    auto* o = static_cast<KvObj*>(mem);
    o->type = static_cast<uint8_t>(type);
    o->enc = static_cast<uint8_t>(Enc::Extern);
    o->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                    (key.identity() >= 255 ? KvObjFlags::KeyExt : 0) |
                                    (owns ? KvObjFlags::OwnsExtern : 0));
    o->klen8 =
        static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    o->init_nonraw_length(value_size);
    if (key.identity() >= 255) {
        uint32_t k = key.n;
        std::memcpy(o->tail(), &k, 4);
    }
    if (has_ttl_slot) o->set_expire_at_ms(expire_at_ms);
    bytes_copy(o->key_ptr(), key.p, key.n);
    o->set_external_ptr(value);
    return o;
}

inline KvObj* /* TOMO_TOOL_BIND kvobj_new_embedded_typeval */ kvobj_new_embedded_typeval(
    Slice key, Type type, const Compact& compact, uint64_t aux0 = 0, uint64_t aux1 = 0,
    int64_t expire_at_ms = -1, bool reserve_ttl_slot = false) {
    if (type == Type::String || compact.encoded_bytes() > kCollectionEmbedMax) return nullptr;
    const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
    const uint32_t tail_bytes =
        static_cast<uint32_t>(sizeof(EmbeddedCompact) + compact.encoded_bytes());
    const size_t n =
        good_size(kvobj_alloc_size(key.identity(), tail_bytes, has_ttl_slot, Enc::Compact));
    void* memory = alloc_raw(n);
    if (!memory) return nullptr;

    auto* object = static_cast<KvObj*>(memory);
    object->type = static_cast<uint8_t>(type);
    object->enc = static_cast<uint8_t>(Enc::Compact);
    object->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                         (key.identity() >= 255 ? KvObjFlags::KeyExt : 0));
    object->klen8 =
        static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
    object->init_nonraw_length(tail_bytes);
    if (key.identity() >= 255) {
        uint32_t length = key.n;
        std::memcpy(object->tail(), &length, 4);
    }
    if (has_ttl_slot) object->set_expire_at_ms(expire_at_ms);
    if (key.n) std::memcpy(object->key_ptr(), key.p, key.n);

    EmbeddedCompact* embedded = embedded_compact(object);
    embedded->set_entries(compact.size());
    embedded->set_encoded_bytes(static_cast<uint32_t>(compact.encoded_bytes()));
    embedded->set_payload_bytes(compact.payload_bytes());
    embedded->set_aux0(aux0);
    embedded->set_aux1(aux1);
    if (embedded->encoded_bytes())
        std::memcpy(embedded->data(), compact.data(), embedded->encoded_bytes());
    return object;
}

inline KvObj* kvobj_new_hash(Slice key, HashVal* value, int64_t expire_at_ms = -1,
                             bool reserve_ttl_slot = false) {
    return kvobj_new_typeval(key, Type::Hash, value, sizeof(*value), expire_at_ms, true,
                             reserve_ttl_slot);
}
inline KvObj* kvobj_new_list(Slice key, ListVal* value, int64_t expire_at_ms = -1,
                             bool reserve_ttl_slot = false) {
    return kvobj_new_typeval(key, Type::List, value, sizeof(*value), expire_at_ms, true,
                             reserve_ttl_slot);
}
inline KvObj* kvobj_new_set(Slice key, SetVal* value, int64_t expire_at_ms = -1,
                            bool reserve_ttl_slot = false) {
    return kvobj_new_typeval(key, Type::Set, value, sizeof(*value), expire_at_ms, true,
                             reserve_ttl_slot);
}
inline KvObj* kvobj_new_zset(Slice key, ZsetVal* value, int64_t expire_at_ms = -1,
                             bool reserve_ttl_slot = false) {
    return kvobj_new_typeval(key, Type::Zset, value, sizeof(*value), expire_at_ms, true,
                             reserve_ttl_slot);
}
inline KvObj* kvobj_new_stream(Slice key, StreamVal* value, int64_t expire_at_ms = -1,
                               bool reserve_ttl_slot = false) {
    return kvobj_new_typeval(key, Type::Stream, value, sizeof(*value), expire_at_ms, true,
                             reserve_ttl_slot);
}

// These five adopt helpers are the only wrapper-to-embedded attach points. A Compact-encoded
// wrapper whose encoded bytes fit kCollectionEmbedMax is copied into one allocation and deleted.
// Deleting it drops wrapper-only state such as HashVal::ttls; callers with field TTLs use
// kvobj_new_hash. Otherwise the wrapper attaches with OwnsExtern. Success consumes ownership and
// nulls the caller's pointer; failure leaves it with the caller.
inline KvObj* kvobj_adopt_hash(Slice key, HashVal*& value, int64_t expire_at_ms = -1,
                               bool reserve_ttl_slot = false) {
    KvObj* object = value->encoding() == CollectionEncoding::Compact &&
                            value->compact().encoded_bytes() <= kCollectionEmbedMax
                        ? kvobj_new_embedded_typeval(
                              key, Type::Hash, value->compact(), value->compact_payload_bytes,
                              value->random_state, expire_at_ms, reserve_ttl_slot)
                        : kvobj_new_hash(key, value, expire_at_ms, reserve_ttl_slot);
    if (!object) return nullptr;
    if (static_cast<Enc>(object->enc) == Enc::Compact) delete value;
    value = nullptr;
    return object;
}

inline KvObj* kvobj_adopt_list(Slice key, ListVal*& value, int64_t expire_at_ms = -1,
                               bool reserve_ttl_slot = false) {
    KvObj* object = value->encoding() == CollectionEncoding::Compact &&
                            value->compact().encoded_bytes() <= kCollectionEmbedMax
                        ? kvobj_new_embedded_typeval(key, Type::List, value->compact(), 0, 0,
                                                     expire_at_ms, reserve_ttl_slot)
                        : kvobj_new_list(key, value, expire_at_ms, reserve_ttl_slot);
    if (!object) return nullptr;
    if (static_cast<Enc>(object->enc) == Enc::Compact) delete value;
    value = nullptr;
    return object;
}

inline uint64_t pack_embedded_set_metadata(const SetVal& value) {
    return static_cast<uint64_t>(value.max_member_bytes) |
           (static_cast<uint64_t>(value.int_width) << 32) |
           (static_cast<uint64_t>(value.small_encoding) << 40);
}

inline KvObj* kvobj_adopt_set(Slice key, SetVal*& value, int64_t expire_at_ms = -1,
                              bool reserve_ttl_slot = false) {
    KvObj* object = value->encoding() == CollectionEncoding::Compact &&
                            value->compact().encoded_bytes() <= kCollectionEmbedMax
                        ? kvobj_new_embedded_typeval(key, Type::Set, value->compact(),
                                                     pack_embedded_set_metadata(*value), 0,
                                                     expire_at_ms, reserve_ttl_slot)
                        : kvobj_new_set(key, value, expire_at_ms, reserve_ttl_slot);
    if (!object) return nullptr;
    if (static_cast<Enc>(object->enc) == Enc::Compact) delete value;
    value = nullptr;
    return object;
}

inline KvObj* kvobj_adopt_zset(Slice key, ZsetVal*& value, int64_t expire_at_ms = -1,
                               bool reserve_ttl_slot = false) {
    KvObj* object = value->encoding() == CollectionEncoding::Compact &&
                            value->compact().encoded_bytes() <= kCollectionEmbedMax
                        ? kvobj_new_embedded_typeval(key, Type::Zset, value->compact(), 0, 0,
                                                     expire_at_ms, reserve_ttl_slot)
                        : kvobj_new_zset(key, value, expire_at_ms, reserve_ttl_slot);
    if (!object) return nullptr;
    if (static_cast<Enc>(object->enc) == Enc::Compact) delete value;
    value = nullptr;
    return object;
}

inline KvObj* kvobj_adopt_stream(Slice key, StreamVal*& value, int64_t expire_at_ms = -1,
                                 bool reserve_ttl_slot = false) {
    KvObj* object =
        value->encoding() == CollectionEncoding::Compact &&
                value->compact().encoded_bytes() <= kCollectionEmbedMax
            ? kvobj_new_embedded_typeval(key, Type::Stream, value->compact(), value->last_live.ms,
                                         value->last_live.seq, expire_at_ms, reserve_ttl_slot)
            : kvobj_new_stream(key, value, expire_at_ms, reserve_ttl_slot);
    if (!object) return nullptr;
    if (static_cast<Enc>(object->enc) == Enc::Compact) delete value;
    value = nullptr;
    return object;
}

// Creates the immutable replacement needed by armed TTL changes. A first TTL adds the positional
// slot; later changes retain it even when the logical deadline becomes -1. Strings are copied
// because their bytes may be borrowed by a zero-copy send. Collections are single-owner and move
// their external ownership in FlatStore::rewrite_expire().
inline KvObj* /* TOMO_TOOL_BIND kvobj_reheader */ kvobj_reheader(KvObj* src, int64_t expire_at_ms) {
    const Type type = static_cast<Type>(src->type);
    const bool reserve_ttl_slot = src->has_ttl_slot();
    KvObj* replacement = nullptr;
    if (type == Type::String) {
        KvObjRawReadBuffer raw;
        replacement = src->is_int() ? kvobj_new_int(src->key(), src->int_value(), expire_at_ms,
                                                    reserve_ttl_slot)
                                    : kvobj_new_string(src->key(), kvobj_string_value(src, raw),
                                                       expire_at_ms, reserve_ttl_slot);
    } else if (static_cast<Enc>(src->enc) == Enc::Compact) {
        const EmbeddedCompact* embedded = embedded_compact(src);
        const Slice key = src->key();
        const bool has_ttl_slot = reserve_ttl_slot || expire_at_ms >= 0;
        const uint32_t tail_bytes =
            static_cast<uint32_t>(sizeof(EmbeddedCompact)) + embedded->encoded_bytes();
        const size_t bytes =
            good_size(kvobj_alloc_size(key.identity(), tail_bytes, has_ttl_slot, Enc::Compact));
        void* memory = alloc_raw(bytes);
        if (!memory) return nullptr;
        replacement = static_cast<KvObj*>(memory);
        replacement->type = src->type;
        replacement->enc = static_cast<uint8_t>(Enc::Compact);
        replacement->flags = static_cast<uint8_t>((has_ttl_slot ? KvObjFlags::HasTtl : 0) |
                                                  (key.identity() >= 255 ? KvObjFlags::KeyExt : 0));
        replacement->klen8 =
            static_cast<uint8_t>(key.identity() >= 255 ? static_cast<uint8_t>(key.ns - 1) : key.n);
        replacement->init_nonraw_length(tail_bytes);
        if (key.identity() >= 255) {
            const uint32_t length = key.n;
            std::memcpy(replacement->tail(), &length, sizeof(length));
        }
        if (has_ttl_slot) replacement->set_expire_at_ms(expire_at_ms);
        if (key.n) std::memcpy(replacement->key_ptr(), key.p, key.n);
        std::memcpy(embedded_compact(replacement), embedded, tail_bytes);
    } else {
        replacement = kvobj_new_typeval(src->key(), type, src->external_ptr(), src->vlen,
                                        expire_at_ms, false, reserve_ttl_slot);
    }
    return replacement;
}

// What this object ASKED the allocator for. Used to free it (sized free) and as the basis for its
// capacity. Recomputed rather than stored: a size field would cost every key 4 bytes to save a
// multiply, and the computation is a pure function of the header.
inline size_t kvobj_request_size(const KvObj* o) {
    const Enc encoding = o->encoding();
    const uint32_t length = encoding == Enc::Raw ? kvobj_read_local_raw_length(o) : o->vlen;
    return kvobj_alloc_size(o->key().identity(), length, (o->flags & KvObjFlags::HasTtl) != 0,
                            encoding);
}

// What the allocator actually handed back. The slack between request and class is already paid for,
// and exposing it is what lets a SET whose value grew by a few bytes still avoid allocating.
inline size_t kvobj_capacity(const KvObj* o) { return good_size(kvobj_request_size(o)); }

// Bytes this object holds OUTSIDE its own block: the external string block or the collection's
// backing structures. Zero for every inline encoding.
// Store-only fixtures do not link the command registry. The optional callback
// is consulted exclusively for logical retirement of an external stream.
void blocking_stream_removed(const void* store, Slice key, const KvObj* replacement)
    __attribute__((weak));
void blocking_key_created(const void* store, Slice key) __attribute__((weak));
template <bool Retiring = false>
inline size_t kvobj_external_bytes(const KvObj* o, const void* store = nullptr,
                                   const KvObj* replacement = nullptr) {
    if (static_cast<Enc>(o->enc) != Enc::Extern) return 0;
    if constexpr (Retiring) {
        if (o->is_type(Type::Stream) && blocking_stream_removed)
            blocking_stream_removed(store, o->key(), replacement);
        if (!o->is_type(Type::String))
            return static_cast<const CompactValue*>(o->external_ptr())->charged.bytes;
    }
    switch (static_cast<Type>(o->type)) {
        case Type::String:
            return good_size(o->vlen);
        case Type::Hash:
            return static_cast<HashVal*>(o->external_ptr())->allocation_bytes() +
                   good_size(sizeof(HashVal)) - sizeof(CompactValue);
        case Type::List:
            return static_cast<ListVal*>(o->external_ptr())->allocation_bytes() +
                   good_size(sizeof(ListVal)) - sizeof(CompactValue);
        case Type::Set:
            return static_cast<SetVal*>(o->external_ptr())->allocation_bytes() +
                   good_size(sizeof(SetVal)) - sizeof(CompactValue);
        case Type::Zset:
            return static_cast<ZsetVal*>(o->external_ptr())->allocation_bytes() +
                   good_size(sizeof(ZsetVal)) - sizeof(CompactValue);
        case Type::Stream:
            return static_cast<StreamVal*>(o->external_ptr())->allocation_bytes() +
                   good_size(sizeof(StreamVal)) - sizeof(CompactValue) +
                   stream_groups_allocation_bytes(
                       static_cast<StreamVal*>(o->external_ptr())->groups);
    }
    return 0;
}

// Real footprint, for the store's resident estimate: the size CLASS, not the request, plus any
// external value block.
inline size_t kvobj_size(const KvObj* o) { return kvobj_capacity(o) + kvobj_external_bytes(o); }

// Install or settle a resident. Only the external payload can change
// without a slot exchange. The immutable header supplies the other part.
inline size_t kvobj_charge(KvObj* o) {
    const size_t external = kvobj_external_bytes(o);
    if (o->encoding() == Enc::Extern && !o->is_type(Type::String))
        static_cast<CompactValue*>(o->external_ptr())->charged.bytes = external;
    return kvobj_capacity(o) + external;
}

inline size_t kvobj_charged_size(const KvObj* o) {
    if (o->encoding() == Enc::Extern && !o->is_type(Type::String))
        return kvobj_capacity(o) +
               static_cast<const CompactValue*>(o->external_ptr())->charged.bytes;
    return kvobj_size(o);
}

// `capacity` is kvobj_capacity(o), the class this block was requested at. The store computes it
// for accounting on every retire; handing it back here saves decoding the header a second time on
// the replace/delete path. A caller that has not already computed it uses kvobj_free().
inline void kvobj_free_with_capacity(KvObj* o, size_t capacity) {
    if (static_cast<Enc>(o->enc) == Enc::Extern && (o->flags & KvObjFlags::OwnsExtern)) {
        void* ext = o->external_ptr();
        switch (static_cast<Type>(o->type)) {
            case Type::String:
                free_sized(ext, good_size(o->vlen));
                break;
            case Type::Hash:
                delete static_cast<HashVal*>(ext);
                break;
            case Type::List:
                delete static_cast<ListVal*>(ext);
                break;
            case Type::Set:
                delete static_cast<SetVal*>(ext);
                break;
            case Type::Zset:
                delete static_cast<ZsetVal*>(ext);
                break;
            case Type::Stream:
                delete static_cast<StreamVal*>(ext);
                break;
        }
    }
    // Sized free: ordinary free() has to look up how big the block was; we already know.
    free_sized(o, capacity);
}

inline void kvobj_free(KvObj* o) {
    if (!o) return;
    kvobj_free_with_capacity(o, kvobj_capacity(o));  // compute BEFORE the value block is released
}

// A raw string of `length` bytes in its final block, for the caller to fill before anybody sees it.
// A command that composes a value from an old one and a change needs no buffer of its own.
inline KvObj* kvobj_new_raw_string(Slice key, uint32_t length, int64_t expire_at_ms,
                                   bool reserve_ttl_slot) {
    KvObj* o = kvobj_new_string(key, Slice("", 0), expire_at_ms, reserve_ttl_slot, true);
    if (!o || !length) return o;
    void* bytes = alloc_raw(good_size(length));
    if (!bytes) {
        kvobj_free(o);
        return nullptr;
    }
    o->init_nonraw_length(length);
    o->flags |= KvObjFlags::OwnsExtern;
    std::memcpy(o->val_ptr(), &bytes, sizeof(bytes));
    return o;
}

template <typename Sink>
inline bool obj_type_check(const KvObj* o, Type wanted, Sink&& sink) {
    if (!o || static_cast<Type>(o->type) == wanted) return true;
    reply_wrongtype(sink);
    return false;
}

}  // namespace tomo
