// WATCH registrations.
//
// A connection's IO reserves everything one WATCH command needs before it posts the command: a
// single copy of each new logical key, and one record per physical namespace for the shard that
// owns the key there. Every namespace has a record so that SWAPDB is judged by the owners of both
// keys, from their own stores. Owners only link and unlink these records. An accepted WATCH
// therefore cannot fail on an owner, and its memory is known to the connection that caused it.
//
// The session, each staged command and every shard with a linked record hold the list. A shard with
// a linked record also pins the Client.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>
#include "../base/slice.h"

namespace tomo {
class Client;
struct WatchList;

// A key as its connection names it. All its namespace records share these bytes.
struct WatchKey {
    WatchList* list = nullptr;
    const char* data = nullptr;
    uint32_t size = 0;
    uint8_t db = 0;  // logical
};

// The key in one physical namespace. Everything above `hash` belongs to the shard's owner.
struct WatchRecord {
    WatchRecord* next = nullptr;
    WatchRecord** link = nullptr;  // what points here while the record is registered
    // The deadline the key carried at registration, in the watched database only. Expiry is an
    // owner-side mutation with no command behind it, so nothing reports it: this deadline is the
    // whole record of that change.
    int64_t expire_at_ms = -1;
    uint64_t hash = 0;  // routing hash in `ns`
    const WatchKey* key = nullptr;
    uint8_t ns = 0;

    Slice slice() const { return Slice(key->data, key->size, ns); }
    bool names(Slice other, uint64_t other_hash) const {
        return hash == other_hash && slice().key_mem_eq(other);
    }
    Client* client() const;
    uint64_t generation() const;
};

// The records of one shard. Private to its owner once the command is posted.
struct WatchGroup {
    int32_t shard = -1;
    uint32_t begin = 0, end = 0;
    uint32_t linked = 0;
    bool released = false;             // given up by the connection: nothing more registers
    std::shared_ptr<WatchList> pin{};  // set while a record is linked
};

struct WatchList {
    Client* client = nullptr;
    uint64_t generation = 0;
    size_t memory = 0;  // requested for this list
    std::unique_ptr<char[]> bytes;
    std::vector<WatchKey> keys;
    std::vector<WatchGroup> groups;    // ascending shard
    std::vector<WatchRecord> records;  // by group, in key order

    WatchGroup* group(int32_t shard) {
        const auto at = std::lower_bound(
            groups.begin(), groups.end(), shard,
            [](const WatchGroup& group, int32_t sid) { return group.shard < sid; });
        return at != groups.end() && at->shard == shard ? &*at : nullptr;
    }
    WatchGroup& group(const WatchRecord& record) {
        const auto at = static_cast<uint32_t>(&record - records.data());
        return *std::prev(std::upper_bound(
            groups.begin(), groups.end(), at,
            [](uint32_t index, const WatchGroup& group) { return index < group.begin; }));
    }
    std::span<WatchRecord> on(int32_t shard) {
        const WatchGroup* part = group(shard);
        if (!part) return {};
        return std::span(records).subspan(part->begin, part->end - part->begin);
    }
};
inline Client* WatchRecord::client() const { return key->list->client; }
inline uint64_t WatchRecord::generation() const { return key->list->generation; }

// One shard's registrations by physical key. Records of the same key are neighbours. Without
// memory for a larger table the chains grow instead.
class WatchIndex {
public:
    WatchIndex() = default;
    WatchIndex(const WatchIndex&) = delete;
    WatchIndex& operator=(const WatchIndex&) = delete;
    // After the workers have joined. The clients may be gone, only the storage is returned.
    ~WatchIndex() {
        for (uint64_t i = 0; i <= mask_; ++i)
            while (WatchRecord* record = buckets()[i]) {
                WatchGroup& group = record->key->list->group(*record);
                erase(*record);
                if (!--group.linked) {
                    const auto last = std::move(group.pin);  // may free the group itself
                }
            }
        delete[] table_;
    }

    bool empty() const { return !size_; }
    WatchRecord* find(Slice key, uint64_t hash) const {
        WatchRecord* record = buckets()[slot(hash)];
        while (record && !record->names(key, hash)) record = record->next;
        return record;
    }
    // The next registration of the same key.
    static WatchRecord* next(const WatchRecord& record) {
        WatchRecord* next = record.next;
        return next && next->names(record.slice(), record.hash) ? next : nullptr;
    }
    void insert(WatchRecord& record) {
        if (size_ > mask_) resize(2 * (mask_ + 1));
        WatchRecord** head = &buckets()[slot(record.hash)];
        WatchRecord** at = head;
        while (*at && !(*at)->names(record.slice(), record.hash)) at = &(*at)->next;
        put(record, *at ? at : head);
        ++size_;
    }
    void erase(WatchRecord& record) {
        *record.link = record.next;
        if (record.next) record.next->link = record.link;
        record.next = nullptr;
        record.link = nullptr;
        --size_;
    }
    // Give storage back after a run of erases. Relinks the chains: never call it while walking one.
    void trim() {
        uint64_t count = mask_ + 1;
        while (count > 1 && 4 * size_ < count) count /= 2;
        if (count != mask_ + 1) resize(count);
    }
    // `fn` must not link or unlink.
    template <class Fn>
    void visit(Fn&& fn) const {
        for (uint64_t i = 0; i <= mask_; ++i)
            for (WatchRecord* record = buckets()[i]; record; record = record->next) fn(*record);
    }

private:
    WatchRecord* const* buckets() const { return table_ ? table_ : &only_; }
    WatchRecord** buckets() { return table_ ? table_ : &only_; }
    uint64_t slot(uint64_t hash) const { return (hash >> 32) & mask_; }  // the router reads the low bits
    static void put(WatchRecord& record, WatchRecord** at) {
        record.next = *at;
        record.link = at;
        if (record.next) record.next->link = &record.next;
        *at = &record;
    }
    void resize(uint64_t count) {
        WatchRecord** table = count > 1 ? new (std::nothrow) WatchRecord*[count]() : nullptr;
        if (count > 1 && !table) return;
        WatchRecord** old = table_;
        WatchRecord* only = std::exchange(only_, nullptr);
        const uint64_t before = mask_ + 1;
        table_ = table;
        mask_ = count - 1;
        for (uint64_t i = 0; i < before; ++i)
            for (WatchRecord* record = old ? old[i] : only; record;) {
                WatchRecord* const following = record->next;
                put(*record, &buckets()[slot(record->hash)]);
                record = following;
            }
        delete[] old;
    }

    WatchRecord* only_ = nullptr;     // the one bucket of a small index
    WatchRecord** table_ = nullptr;
    uint64_t mask_ = 0;
    size_t size_ = 0;
};

// A logical key in the connection's own index, which finds repeated keys. IO only.
struct WatchName {
    mutable const char* data;  // the request's bytes, then the list's
    uint32_t size;
    uint8_t db;
    uint64_t hash;
    bool operator==(const WatchName& other) const {
        return hash == other.hash && db == other.db && size == other.size &&
               (!size || !std::memcmp(data, other.data, size));
    }
};
struct WatchNameHash {
    size_t operator()(const WatchName& name) const noexcept { return name.hash; }
};

// What a connection watches: one list per WATCH command that added a key.
struct WatchedKeys {
    std::vector<std::shared_ptr<WatchList>> lists;
    std::unordered_set<WatchName, WatchNameHash> names;
    size_t reserved = 0;  // by the lists
    size_t allocated = 0; // usable storage for ClientBudget, including shared owners

    bool empty() const { return lists.empty(); }
    size_t memory() const {
        if (empty()) return 0;
        return reserved + lists.capacity() * sizeof(lists[0]) +
               names.size() * (sizeof(WatchName) + sizeof(void*)) +
               names.bucket_count() * sizeof(void*);
    }
    void clear() { *this = {}; }
};
}  // namespace tomo
