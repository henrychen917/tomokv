#include "t_hash_readlocal.h"
// t_hash.cc — Redis-compatible single-key hash commands.
//
// Compact hashes keep one length-delimited field/value pair per Compact entry. Expanded hashes
// use a shard-owned open-addressed field index (store/stepped_table.h: it grows, shrinks and is
// rebuilt in bounded steps) and dense blocks of entries. No store-path lock, atomic, or whole-hash
// walk is introduced here.
#include "command.h"
#include "collection_edit.h"
#include "collection_scan.h"
#include "notify.h"
#include "t_hash_ttl.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "../store/kvobj.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace tomo {

void reply_maxmemory_oom(Op& op);

class HashFieldTable {
    friend class HashFieldMap;

public:
    struct Node {
        uint64_t hash = 0;
        std::string field;
        std::string value;

        Node() = default;
        Node(uint64_t h, Slice f, Slice v)
            : hash(h), field(f.p ? f.p : "", f.n), value(v.p ? v.p : "", v.n) {}
    };

    enum class SetKind : uint8_t { Inserted, Updated, Oom };
    struct SetResult {
        SetKind kind = SetKind::Oom;
        uint32_t old_field_len = 0;
        uint32_t old_value_len = 0;
    };
    struct EraseResult {
        bool erased = false;
        uint32_t field_len = 0;
        uint32_t value_len = 0;
    };

    explicit HashFieldTable(uint64_t seed) : seed_(seed ? seed : 0x6a09e667f3bcc909ULL) {}
    HashFieldTable(const HashFieldTable&) = delete;
    HashFieldTable& operator=(const HashFieldTable&) = delete;

    // Room for this many fields, unless there is a table already.
    bool initialize(uint32_t expected) { return table_.places() || make_room(expected); }

    bool build_insert(Slice field, Slice value) {
        return append_row(field_hash(field), field, value);
    }

    const Node* find(Slice field) const {
        Node* node = nullptr;
        seek(field_hash(field), field, node);
        return node;
    }

    SetResult set(Slice field, Slice value) {
        const uint64_t hash = field_hash(field);
        Node* found = nullptr;
        if (const Bucket* bucket = seek(hash, field, found)) {
            const uint32_t row = bucket->row1 - 1;
            table_.nudge(kNoneMoved);
            Node& node = *found;
            std::string replacement;
            try {
                replacement.assign(value.p ? value.p : "", value.n);
            } catch (const std::bad_alloc&) {
                return {SetKind::Oom, 0, 0};
            } catch (const std::length_error&) {
                return {SetKind::Oom, 0, 0};
            }
            const uint32_t old_value_len = static_cast<uint32_t>(node.value.size());
            const uint64_t old_storage = string_storage(node.value);
            versions_.preserve(row, [&] { return node; });
            node.value.swap(replacement);
            node_bytes_ = node_bytes_ - old_storage + string_storage(node.value);
            return {SetKind::Updated, static_cast<uint32_t>(node.field.size()), old_value_len};
        }
        return {append_row(hash, field, value) ? SetKind::Inserted : SetKind::Oom, 0, 0};
    }

    // One step of a change of table, for the owner's maintenance.
    bool continue_change() {
        table_.nudge(kNoneMoved);
        return table_.changing();
    }

    EraseResult erase(Slice field) {
        const uint32_t name = table_.find(field_hash(field), [&](const Bucket& bucket) {
            return same_name(nodes()[bucket.row1 - 1].field, field);
        });
        if (name == Table::npos) return {};
        const uint32_t index = table_[name].row1 - 1;
        Node& removed = nodes()[index];
        const EraseResult result{true, static_cast<uint32_t>(removed.field.size()),
                                 static_cast<uint32_t>(removed.value.size())};
        const uint64_t removed_memory = node_memory(removed);
        table_.remove(name, kNoneMoved);

        // The last row takes the place of the one that went.
        const uint32_t last = static_cast<uint32_t>(nodes().size() - 1);
        versions_.preserve(index, [&] { return removed; });
        if (index != last) {
            versions_.preserve(last, [&] { return nodes()[last]; });
            const auto moving = table_.find(nodes()[last].hash, [&](const Bucket& bucket) {
                return bucket.row1 == last + 1;
            });
            table_.renumbering(moving);
            table_[moving].row1 = index + 1;
            std::swap(nodes()[index], nodes()[last]);
        }
        nodes().pop_back();
        node_bytes_ -= removed_memory;
        return result;
    }

    uint32_t size() const { return static_cast<uint32_t>(nodes().size()); }
    const Node& at(uint32_t index) const { return nodes()[index]; }
    // Pinning transfers the block directory and its rows to shared storage.
    uint64_t allocation_bytes() const {
        return table_.bytes() + node_bytes_ + local_.allocation_bytes() +
               (rows_ ? rows_->allocation_bytes() : 0);
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (uint32_t i = 0; i < size(); ++i) fn(nodes()[i]);
    }

    // One cursor step: the fields of one home bucket, or, while the table changes, of the homes
    // that it splits into (SteppedTable::scan_step).
    template <typename Fn>
    uint64_t scan(uint64_t cursor, uint64_t& homes, Fn&& fn) const {
        if (nodes().empty()) return 0;
        uint64_t buckets = 0;
        return table_.scan_step(
            cursor, [&](const Bucket& bucket, uint32_t) { fn(nodes()[bucket.row1 - 1]); }, homes,
            buckets);
    }

private:
    // The index over the rows: eight bytes per bucket, so a line holds eight and a change of table
    // reads no row. The tag is the low half of the field's hash; its low bits are the home.
    struct Bucket {
        uint32_t tag;
        uint32_t row1;  // the row plus one; zero is a free bucket
    };
    struct Buckets {
        using Slot = Bucket;
        static constexpr uint32_t kTomb = UINT32_MAX;
        static bool free(const Slot& slot) { return !slot.row1; }
        static bool live(const Slot& slot) { return slot.row1 + 1 > 1; }
        static uint64_t home(const Slot& slot) { return slot.tag; }
        static uint32_t row(const Slot& slot) { return slot.row1 - 1; }
        static bool maybe(const Slot& slot, uint64_t home) {
            return slot.tag == static_cast<uint32_t>(home) && live(slot);
        }
        static void bury(Slot& slot) { slot.row1 = kTomb; }
        static void clear(Slot& slot) { slot.row1 = 0; }
        static void move(Slot& to, Slot& from) { to = from; }
        static bool continue_change(KvObj* object);
    };
    using Table = SteppedTable<Buckets>;
    // Rows do not know their bucket, so nobody has to hear of a move.
    static constexpr auto kNoneMoved = [](Bucket&, uint32_t) {};

    static Slice as_slice(const std::string& s) {
        return Slice(s.data(), static_cast<uint32_t>(s.size()));
    }
    static uint64_t string_storage(const std::string& s) { return string_heap_bytes(s); }
    static uint64_t node_memory(const Node& node) {
        return string_storage(node.field) + string_storage(node.value);
    }
    static uint64_t mix(uint64_t value) {
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33;
        value *= 0xc4ceb9fe1a85ec53ULL;
        value ^= value >> 33;
        return value;
    }

    uint64_t field_hash(Slice field) const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(field.p);
        uint32_t n = field.n;
        uint64_t hash = seed_ ^ (static_cast<uint64_t>(n) * 0x9e3779b97f4a7c15ULL);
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

    static bool same_name(const std::string& name, Slice field) {
        return name.size() == field.n && bytes_equal(name.data(), field.p, field.n);
    }
    // The bucket of a field, and its row in `node`; null when it is not there.
    const Bucket* seek(uint64_t hash, Slice field, Node*& node) const {
        const Rows& rows = nodes();
        return table_.seek(hash, [&](const Bucket& bucket) {
            node = &rows[bucket.row1 - 1];
            return same_name(node->field, field) || (node = nullptr);
        });
    }
    // The row of a field, or size().
    uint32_t index_of(uint64_t hash, Slice field) const {
        Node* node = nullptr;
        const Bucket* bucket = seek(hash, field, node);
        return bucket ? bucket->row1 - 1 : size();
    }
    uint64_t seed() const { return seed_; }
    bool scans_hash(uint64_t cursor, uint64_t hash) const {
        return ((cursor ^ hash) & table_.scan_mask()) == 0;
    }

    bool make_room(uint64_t more) {
        Table::Growth growth;
        if (!table_.prepare(more, growth)) return false;
        table_.install(growth, kNoneMoved);
        return true;
    }
    // There is room in the table for the row, which stands in the last place.
    void index_last_row(uint64_t hash) {
        table_[table_.take(hash, kNoneMoved)] = {static_cast<uint32_t>(hash), size()};
    }
    // The field is not there.
    bool append_row(uint64_t hash, Slice field, Slice value) {
        if (!make_room(1)) return false;
        try {
            nodes().emplace_back(hash, field, value);
        } catch (const std::bad_alloc&) {
            return false;
        } catch (const std::length_error&) {
            return false;
        }
        index_last_row(hash);
        node_bytes_ += node_memory(nodes().back());
        return true;
    }

    uint64_t seed_ = 0;
    Table table_;
    uint64_t node_bytes_ = 0;
    // A deque can retain a larger block map after pop_back on a failed
    // append. Keep the rows in stable blocks and prepare directory growth
    // separately so refusal leaves both storage and dense indices intact.
    class Rows {
        using Block = std::array<Node, 8>;
        using Blocks = std::vector<std::unique_ptr<Block>>;
        Blocks blocks_;
        uint32_t count_ = 0;

    public:
        uint32_t size() const { return count_; }
        bool empty() const { return !count_; }
        Node& operator[](uint32_t i) const { return (*blocks_[i / 8])[i % 8]; }
        // For a reader that knows its next rows: the block, the row, and texts that do not stand in it.
        void ask(uint32_t step, uint32_t i) const {
            if (!step) return __builtin_prefetch(&blocks_[i / 8]);
            const Node& row = (*blocks_[i / 8])[i % 8];
            if (step == 1) {
                __builtin_prefetch(&row);
                __builtin_prefetch(reinterpret_cast<const char*>(&row + 1) - 1);
            } else {
                __builtin_prefetch(row.field.data());
                __builtin_prefetch(row.value.data());
            }
        }
        // fn(row) for n rows from row i on, all of them there.
        template <class Fn>
        void each(uint32_t i, uint32_t n, Fn&& fn) const {
            while (n) {
                const auto& block = *blocks_[i / 8];
                const uint32_t from = i % 8, some = std::min(n, 8 - from);
                for (uint32_t k = from; k < from + some; ++k) fn(block[k]);
                i += some;
                n -= some;
            }
        }
        Node& back() { return (*this)[count_ - 1]; }
        void swap(Rows& other) {
            blocks_.swap(other.blocks_);
            std::swap(count_, other.count_);
        }
        uint64_t allocation_bytes() const {
            return good_size(blocks_.capacity() * sizeof(Blocks::value_type)) +
                   blocks_.size() * good_size(sizeof(Block));
        }
        // The directory is the one part of a hash that still doubles by a copy: a pointer per
        // eight rows. Taking it apart too would put a trip to memory into every HGET. It goes down
        // as it came: a quarter used is cut to half, so it can lose or gain as much again first.
        void pop_back() {
            if (--count_ % 8) {
                (*this)[count_] = Node{};
                return;
            }
            blocks_.pop_back();
            if (blocks_.empty() || blocks_.size() * 4 > blocks_.capacity()) return;
            try {
                Blocks fewer;
                fewer.reserve(blocks_.size() * 2);
                for (auto& block : blocks_) fewer.push_back(std::move(block));
                blocks_.swap(fewer);
            } catch (const std::bad_alloc&) {
                // It keeps its room; nothing depends on the cut.
            }
        }
        void emplace_back(uint64_t hash, Slice field, Slice value) {
            Node row(hash, field, value);
            if (count_ % 8 == 0) blocks_.push_back(std::make_unique<Block>());
            append(std::move(row));
        }
        void append(Node&& row) { (*this)[count_++] = std::move(row); }
        // The directory, then the first rows, then their values. More rows than this would push
        // each other and the rest of the batch out of the nearest cache again.
        bool prefetch(uint32_t step) const {
            constexpr uint32_t kBlocks = 4;
            if (!step) __builtin_prefetch(blocks_.data(), 0, 3);
            const auto blocks =
                std::min<uint32_t>(static_cast<uint32_t>(blocks_.size()), step ? kBlocks : 0);
            for (uint32_t b = 0; b < blocks; ++b) {
                const auto* const rows = reinterpret_cast<const char*>(blocks_[b].get());
                if (step == 1)
                    for (uint32_t at = 0; at < sizeof(Block); at += 64)
                        __builtin_prefetch(rows + at, 0, 2);
                else
                    for (uint32_t i = b * 8; i < std::min(count_, b * 8 + 8); ++i) {
                        const auto& value = (*this)[i].value;
                        for (size_t at = 0; at < std::min<size_t>(value.size(), 256); at += 64)
                            __builtin_prefetch(value.data() + at, 0, 2);
                    }
            }
            return step < 2;
        }

        struct Growth {
            Blocks directory, extra;
            size_t prepare(const Rows& rows, uint64_t count) {
                const auto& old = rows.blocks_;
                const size_t needed = (count + 7) / 8;
                size_t bytes = (needed - old.size()) * good_size(sizeof(Block));
                if (needed > old.capacity()) {
                    directory.reserve(std::max(needed, old.capacity() * 2));
                    bytes += good_size(directory.capacity() * sizeof(Blocks::value_type)) -
                             good_size(old.capacity() * sizeof(Blocks::value_type));
                }
                extra.reserve(needed - old.size());
                for (size_t i = old.size(); i < needed; ++i)
                    extra.push_back(std::make_unique<Block>());
                return bytes;
            }
            void install(Rows& rows) {
                if (directory.capacity()) {
                    for (auto& block : rows.blocks_) directory.push_back(std::move(block));
                    rows.blocks_.swap(directory);
                }
                for (auto& block : extra) rows.blocks_.push_back(std::move(block));
            }
        };
    };
    Rows local_;
    std::shared_ptr<Rows> rows_;
    PinnedRows<Node> versions_;
    Rows& nodes() { return rows_ ? *rows_ : local_; }
    const Rows& nodes() const { return rows_ ? *rows_ : local_; }

public:
    // Last value wins, first occurrence sets dense order. No resident
    // bucket, deadline or value changes until every allocation succeeds.
    struct Change {
        uint32_t index;
        Node row;
    };

    uint32_t prepare_changes(const Op& op, Slice single, std::vector<Change>& changes, bool share) {
        std::unordered_map<std::string_view, uint32_t> seen;
        changes.reserve((op.argc() - 2) / 2);
        uint64_t count = size();
        for (uint32_t i = 2; i < op.argc(); i += 2) {
            const auto field = op.arg(i);
            const auto value = op.argc() == 4 ? single : op.arg(i + 1);
            if (op.argc() > 4) {
                auto [it, fresh] = seen.emplace(std::string_view(field.p, field.n), changes.size());
                if (!fresh) {
                    changes[it->second].row.value = std::string(value.p, value.n);
                    continue;
                }
            }
            const auto hash = field_hash(field);
            const auto index = index_of(hash, field);
            const bool adding = index == size();
            if (adding && count == UINT32_MAX) throw std::bad_alloc();
            changes.push_back({adding ? uint32_t(count++) : index,
                               Node(hash, adding || share ? field : Slice{}, value)});
        }
        return count;
    }

    uint32_t publish(FlatStore* store, KvObj* object, std::vector<Change>& changes, uint64_t count,
                     bool& refused) {
        const auto old_size = size();
        const uint32_t added = count - old_size;
        Rows::Growth blocks;
        size_t before = 0, after = blocks.prepare(nodes(), count);
        for (const auto& change : changes) {
            if (change.index < old_size) before += string_storage(at(change.index).value);
            after += node_memory(change.row);
        }
        Table::Growth buckets;
        if (!table_.prepare(added, buckets)) throw std::bad_alloc();
        before += buckets.frees;
        after += buckets.table.bytes();
        if (store && !store->admit_collection_resize(object, before, after)) {
            refused = true;
            return 0;
        }

        blocks.install(nodes());
        table_.install(buckets, kNoneMoved);
        auto* value = object ? CollectionRef(object).external_as<HashVal>() : nullptr;
        for (auto& [index, row] : changes) {
            if (index >= old_size) {
                const auto hash = row.hash;
                node_bytes_ += node_memory(row);
                const uint32_t payload = row.field.size() + row.value.size();
                nodes().append(std::move(row));
                index_last_row(hash);  // reserved above
                if (value) value->note_expanded_insert(payload, 0);
            } else {
                table_.nudge(kNoneMoved);
                Node& old = nodes()[index];
                versions_.preserve(index, [&] { return old; });
                node_bytes_ = node_bytes_ - string_storage(old.value) + string_storage(row.value);
                if (value) value->note_expanded_replace(old.value.size(), row.value.size(), 0);
                old.value.swap(row.value);
            }
        }
        return added;
    }

    // This header, then the rows. Once a view was pinned they are a step further away, left alone.
    bool prefetch(uint32_t step, bool rows) const {
        if (step) return !rows_ && local_.prefetch(step - 1);
        const char* const at = reinterpret_cast<const char*>(this);
        __builtin_prefetch(at, 0, 3);
        __builtin_prefetch(at + 64, 0, 3);
        return rows;
    }
    ReclaimResult reclaim_one() {
        if (rows_ && rows_.use_count() != 1) return ReclaimResult::Pinned;
        if (versions_.release_one()) return ReclaimResult::Progress;
        if (nodes().empty()) return ReclaimResult::Empty;
        nodes().pop_back();
        return ReclaimResult::Progress;
    }
    // The rows as they are now: any one, or n of them from one on (`fn(row)`; nobody writes meanwhile).
    struct View {
        std::shared_ptr<Rows> rows;
        std::shared_ptr<PinnedRows<Node>::Version> version;
        const Node& operator()(uint32_t index) const {
            if (auto* saved = version->lookup(index)) return *saved;
            return (*rows)[index];
        }
        template <class Fn>
        void each(uint32_t index, uint32_t n, Fn&& fn) const {
            // Only a row that was saved may be missing in the live ones.
            if (!version->has_saved()) return rows->each(index, n, fn);
            while (n--) fn((*this)(index++));
        }
        void ask(uint32_t step, uint32_t index) const {
            if (index < rows->size()) rows->ask(step, index);
        }
    };
    View pin() {
        if (!rows_) {
            rows_ = std::make_shared<Rows>();
            rows_->swap(local_);
        }
        return View{rows_, versions_.pin(size())};
    }
};

// A transaction owns its header and the immutable changed rows. The index and all
// other rows stay shared with the parked predecessor. A lost decision can
// therefore use ordinary MVCC cleanup. Never chain views of other views.
class HashFieldMap {
public:
    using Node = HashFieldTable::Node;
    using SetResult = HashFieldTable::SetResult;
    using SetKind = HashFieldTable::SetKind;
    using EraseResult = HashFieldTable::EraseResult;

    explicit HashFieldMap(uint64_t seed) : table_(std::make_shared<HashFieldTable>(seed)) {}
    HashFieldMap(const HashFieldMap&) = default;
    bool initialize(uint32_t expected) { return table_->initialize(expected); }
    bool build_insert(Slice field, Slice value) { return table_->build_insert(field, value); }
    // A single-field transaction keeps the original inline index. A
    // batch sorts its changed rows by dense index, with a second ordering
    // for lookups by field. Neither borrows the queued argument storage.
    struct Batch {
        using Change = HashFieldTable::Change;
        std::vector<Change> rows;
        std::vector<uint32_t> names;
        uint32_t count = 0;
        size_t bytes = 0;

        const Node* at(uint32_t index) const {
            const auto it = std::lower_bound(rows.begin(), rows.end(), index,
                                             [](const auto& c, uint32_t i) { return c.index < i; });
            return it != rows.end() && it->index == index ? &it->row : nullptr;
        }
        const Change* find_change(Slice field) const {
            const std::string_view name(field.p, field.n);
            const auto it = std::lower_bound(
                names.begin(), names.end(), name,
                [&](uint32_t i, std::string_view key) { return rows[i].row.field < key; });
            return it != names.end() && rows[*it].row.field == name ? &rows[*it] : nullptr;
        }
        const Node* find(Slice field) const {
            const Change* change = find_change(field);
            return change ? &change->row : nullptr;
        }
    };
    // The dense index of the row that holds `field`, the one at() and a pinned view take;
    // size() when the hash does not hold the field.
    uint32_t index_of(Slice field) const {
        if (batch_)
            if (const auto* change = batch_->find_change(field)) return change->index;
        if (change_ && Slice(change_->field) == field) return index_;
        const uint32_t row = table_->index_of(table_->field_hash(field), field);
        return row < table_->size() ? row : size();
    }
    uint32_t size() const {
        return batch_ ? batch_->count : table_->size() + (change_ && index_ == table_->size());
    }
    bool prefetch(uint32_t step, bool rows) const { return table_->prefetch(step, rows); }
    bool changed() const { return change_ || batch_; }
    bool private_table() const { return table_.use_count() == 1; }

    const Node* find(Slice field) const {
        if (batch_)
            if (const auto* row = batch_->find(field)) return row;
        if (change_ && Slice(change_->field) == field) return change_.get();
        return table_->find(field);
    }
    const Node& at(uint32_t index) const {
        if (batch_)
            if (const auto* row = batch_->at(index)) return *row;
        if (change_ && index == index_) return *change_;
        return table_->at(index);
    }
    template <class Fn>
    void for_each(Fn&& fn) const {
        if (batch_) {
            size_t j = 0;
            for (uint32_t i = 0; i < size(); ++i)
                fn(j < batch_->rows.size() && batch_->rows[j].index == i ? batch_->rows[j++].row
                                                                         : table_->at(i));
            return;
        }
        if (!change_) return table_->for_each(fn);
        const Node* prior = index_ == table_->size() ? nullptr : &table_->at(index_);
        table_->for_each([&](const Node& node) { fn(&node == prior ? *change_ : node); });
        if (!prior) fn(*change_);
    }
    template <class Fn>
    uint64_t scan(uint64_t cursor, uint64_t& homes, Fn&& fn) const {
        if (batch_) {
            for (const auto& change : batch_->rows)
                if (change.index >= table_->size() && table_->scans_hash(cursor, change.row.hash))
                    fn(change.row);
            return table_->scan(cursor, homes, [&](const Node& node) {
                const auto* row = batch_->find(Slice(node.field));
                fn(row ? *row : node);
            });
        }
        if (!change_) return table_->scan(cursor, homes, fn);
        const Node* prior = index_ == table_->size() ? nullptr : &table_->at(index_);
        // Use the same home as the eventual fold, including during rehash.
        if (!prior && table_->scans_hash(cursor, change_->hash)) fn(*change_);
        return table_->scan(cursor, homes,
                            [&](const Node& node) { fn(&node == prior ? *change_ : node); });
    }
    struct View {
        HashFieldTable::View base;
        std::shared_ptr<const Node> row;
        uint32_t index;
        std::shared_ptr<Batch> batch;
        const Node& operator()(uint32_t i) const {
            if (batch)
                if (const auto* changed = batch->at(i)) return *changed;
            return row && i == index ? *row : base(i);
        }
        template <class Fn>
        void each(uint32_t i, uint32_t n, Fn&& fn) const {
            if (!batch && !row) return base.each(i, n, fn);
            while (n--) fn((*this)(i++));
        }
        void ask(uint32_t step, uint32_t i) const { base.ask(step, i); }
    };
    View pin() { return {table_->pin(), change_, index_, batch_}; }
    // A strong reference between slices would make private_table() false and
    // change how writers fold their rows. The pinned arrays survive withdrawal.
    struct Index : HashFieldTable::Table::Scan {
        std::weak_ptr<const HashFieldTable::Table> table;
    };
    Index pin_index() {
        return {table_->table_.pin_scan(),
                std::shared_ptr<const HashFieldTable::Table>(table_, &table_->table_)};
    }
    uint64_t seed() const { return table_->seed(); }
    // One bounded step in taking a withdrawn version apart. A table that a sibling version still
    // holds stays whole: dropping this handle is all there is to do.
    ReclaimResult reclaim_one() {
        if (batch_ && batch_.use_count() == 1 && !batch_->rows.empty()) {
            batch_->rows.pop_back();
            return ReclaimResult::Progress;
        }
        batch_.reset();
        change_.reset();
        return private_table() ? table_->reclaim_one() : ReclaimResult::Empty;
    }
    uint64_t allocation_bytes() const {
        // Keep a full backing charge on each version until the parked
        // version goes away. No transfer at retirement or dangling credit.
        return shared_bytes<HashFieldTable>() + table_->allocation_bytes() +
               (batch_ ? batch_->bytes : 0) +
               (change_ ? shared_bytes<Node>() + string_heap_bytes(change_->field) +
                              string_heap_bytes(change_->value)
                        : 0);
    }

    // Fold into an exclusively owned table at the next write. If another
    // cut still owns the base, detach before any destructive operation.
    bool make_private() try {
        if (private_table() && batch_) {
            bool refused = false;
            // publish reserves every block before consuming a row. A
            // pinned HGETALL may still own this batch, so leave it intact.
            if (batch_.use_count() == 1)
                table_->publish(nullptr, nullptr, batch_->rows, batch_->count, refused);
            else {
                auto rows = batch_->rows;
                table_->publish(nullptr, nullptr, rows, batch_->count, refused);
            }
        } else if (private_table()) {
            if (!change_) return true;
            if (table_->set(Slice(change_->field), Slice(change_->value)).kind == SetKind::Oom)
                return false;
        } else {
            auto next = std::make_shared<HashFieldTable>(table_->seed());
            if (!next->initialize(size())) return false;
            for_each([&](const Node& node) {
                if (!next->build_insert(Slice(node.field), Slice(node.value)))
                    throw std::bad_alloc();
            });
            table_.swap(next);
        }
        batch_.reset();
        change_.reset();
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }

    uint32_t write_batch(FlatStore& store, KvObj* object, const Op& op, Slice single,
                         bool& refused) {
        if (private_table()) {
            std::vector<HashFieldTable::Change> changes;
            const auto count = table_->prepare_changes(op, single, changes, false);
            return table_->publish(&store, object, changes, count, refused);
        }
        auto next = std::make_shared<Batch>();
        auto& rows = next->rows;
        next->count = table_->prepare_changes(op, single, rows, true);
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.index < b.index; });
        next->names.reserve(rows.size());
        for (uint32_t i = 0; i < rows.size(); ++i) next->names.push_back(i);
        std::sort(next->names.begin(), next->names.end(),
                  [&](uint32_t i, uint32_t j) { return rows[i].row.field < rows[j].row.field; });
        next->bytes = shared_bytes<Batch>() + good_size(rows.capacity() * sizeof(Batch::Change)) +
                      good_size(next->names.capacity() * sizeof(uint32_t));
        auto& hash = *CollectionRef(object).external_as<HashVal>();
        for (const auto& [index, row] : rows) {
            next->bytes += string_heap_bytes(row.field) + string_heap_bytes(row.value);
            if (index < table_->size())
                hash.note_expanded_replace(table_->at(index).value.size(), row.value.size(), 0);
            else
                hash.note_expanded_insert(row.field.size() + row.value.size(), 0);
        }
        batch_ = std::move(next);
        return batch_->count - table_->size();
    }

    SetResult set(Slice field, Slice value) try {
        if (!changed() && !private_table()) {
            const uint64_t hash = table_->field_hash(field);
            const uint32_t index = table_->index_of(hash, field);
            if (index == UINT32_MAX) return {};
            auto next = std::make_shared<Node>(hash, field, value);
            index_ = index;
            change_ = std::move(next);
            if (index == table_->size()) return {SetKind::Inserted};
            const Node& prior = table_->at(index);
            return {SetKind::Updated, field.n, static_cast<uint32_t>(prior.value.size())};
        }
        if (changed() && !make_private()) return {};
        return table_->set(field, value);
    } catch (const std::bad_alloc&) {
        return {};
    }
    EraseResult erase(Slice field) {
        // HDEL and the first field deadline both detach before their loops.
        return table_->erase(field);
    }
    // Not while another version shares the table.
    bool continue_change() { return private_table() && table_->continue_change(); }

private:
    // libstdc++ make_shared allocates the control block and its object
    // together. Round that single request, just as for a PEL map node.
    template <class T>
    static size_t shared_bytes() {
        using Block =
            std::_Sp_counted_ptr_inplace<T, std::allocator<void>, __gnu_cxx::__default_lock_policy>;
        return good_size(sizeof(Block));
    }

    std::shared_ptr<HashFieldTable> table_;
    std::shared_ptr<const Node> change_;
    std::shared_ptr<Batch> batch_;
    uint32_t index_ = 0;
};

static uint64_t initial_hash_state(uint64_t seed) {
    const uint64_t state = seed ^ 0xd1b54a32d192ed03ULL;
    return state ? state : 0x9e3779b97f4a7c15ULL;
}

HashVal::HashVal(uint64_t seed) : random_state(initial_hash_state(seed)) {}

ReclaimResult HashVal::reclaim_one() {
    if (ttls && ttls->release_slot()) return ReclaimResult::Progress;
    return fields ? fields->reclaim_one() : ReclaimResult::Empty;
}

HashVal::~HashVal() {
    delete fields;
    delete ttls;
}

uint64_t HashVal::random_bounded(uint64_t bound) {
    if (!bound) return 0;
    uint64_t value = random_state;
    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    random_state = value;
    value *= 0x2545f4914f6cdd1dULL;
    return static_cast<uint64_t>((static_cast<unsigned __int128>(value) * bound) >> 64);
}

namespace {

struct PairView {
    Compact::Entry entry;
    Slice field;
    Slice value;
};

uint32_t uleb_size(uint32_t value) {
    uint32_t size = 1;
    while (value >= 0x80) {
        value >>= 7;
        size++;
    }
    return size;
}

void encode_uleb(char* dst, uint32_t value) {
    while (value >= 0x80) {
        *dst++ = static_cast<char>((value & 0x7f) | 0x80);
        value >>= 7;
    }
    *dst = static_cast<char>(value);
}

bool encode_pair(Slice field, Slice value, std::string& out) {
    const uint32_t header = uleb_size(field.n);
    const uint64_t total = static_cast<uint64_t>(header) + field.n + value.n;
    if (total > std::numeric_limits<uint32_t>::max()) return false;
    try {
        out.resize(static_cast<size_t>(total));
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
    encode_uleb(out.data(), field.n);
    if (field.n) std::memcpy(out.data() + header, field.p, field.n);
    if (value.n) std::memcpy(out.data() + header + field.n, value.p, value.n);
    return true;
}

// One ULEB128 length at bytes[at, end): the number of bytes it takes, or 0 when the bytes do not
// hold one. The rule is Compact's own: at most five bytes, a value of 32 bits.
inline uint32_t read_uleb(const uint8_t* bytes, uint32_t at, uint32_t end, uint32_t& value) {
    uint32_t result = 0, shift = 0;
    for (uint32_t n = 0; n < 5 && at + n < end; n++) {
        const uint8_t byte = bytes[at + n];
        if (shift == 28 && (byte & 0xf0)) return 0;
        result |= static_cast<uint32_t>(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            value = result;
            return n + 1;
        }
        shift += 7;
    }
    return 0;
}

bool decode_pair(const Compact::Entry& entry, PairView& out) {
    uint32_t field_len = 0;
    const uint32_t header =
        read_uleb(reinterpret_cast<const uint8_t*>(entry.value.p), 0, entry.value.n, field_len);
    if (!header || field_len > entry.value.n - header) return false;
    out.entry = entry;
    out.field = Slice(entry.value.p + header, field_len);
    out.value = Slice(entry.value.p + header + field_len, entry.value.n - header - field_len);
    return true;
}

// A field is found by comparing it with every pair before it, so one step of this walk is the cost
// of every lookup in a hash of up to hash-max-listpack-entries fields, and of every write, which
// starts with one. The walk therefore reads the packed bytes themselves: the two lengths of a
// pair and, where the length matches, the name, compared in place. Nothing is copied or built
// for a pair that is passed over; the one that matches is then decoded through the view like
// any other entry.
bool compact_find(const CollectionRef& hash, Slice wanted, PairView& out) {
    const CompactView pairs = hash.compact();
    const uint8_t* const bytes = pairs.data();
    const uint32_t count = pairs.size(), end = static_cast<uint32_t>(pairs.encoded_bytes());
    uint32_t at = 0;
    for (uint32_t index = 0; index < count; index++) {
        uint32_t body = 0, name = 0;
        const uint32_t head = read_uleb(bytes, at, end, body);
        if (!head || body > end - at - head) return false;
        const uint32_t pair = at + head;
        const uint32_t prefix = read_uleb(bytes, pair, pair + body, name);
        if (prefix && name <= body - prefix && name == wanted.n &&
            bytes_equal(reinterpret_cast<const char*>(bytes) + pair + prefix, wanted.p, name)) {
            Compact::Entry entry;
            return pairs.at_known_offset(at, index, entry) && decode_pair(entry, out);
        }
        at = pair + body;
    }
    return false;
}

// Visits every pair, decoded once; the view and its bounds are read once.
template <typename Fn>
void compact_for_each(const CollectionRef& hash, Fn&& fn) {
    const CompactView pairs = hash.compact();
    const uint32_t count = pairs.size();
    uint32_t logical = 0;
    for (uint32_t index = 0; index < count; index++) {
        Compact::Entry entry;
        if (!pairs.at_known_offset(logical, index, entry)) return;
        logical += entry.span;
        PairView pair;
        if (decode_pair(entry, pair)) fn(pair);
    }
}

// Where one field stands in a compact hash, as a handler's own walk found it. A write hands it on,
// so one command walks the hash once and not once per layer it passes through. `index` and
// `logical` name the same pair in a staged copy as well: a copy keeps the order of the pairs and
// their encoded bytes. `known` is false for an expanded hash, whose table needs no such help.
struct FieldSpot {
    bool known = false;
    bool exists = false;
    uint32_t index = 0;
    uint32_t logical = 0;
    uint32_t span = 0;
};

FieldSpot compact_spot(const CollectionRef& hash, Slice field, PairView& pair) {
    FieldSpot spot;
    spot.known = true;
    spot.exists = compact_find(hash, field, pair);
    if (spot.exists) {
        spot.index = pair.entry.index;
        spot.logical = hash.compact().logical(pair.entry);
        spot.span = pair.entry.span;
    }
    return spot;
}

// The pair a spot names, read where it stands. False when the hash no longer holds `field` there:
// the caller then walks, as it would have without the spot.
bool compact_at_spot(const CollectionRef& hash, const FieldSpot& spot, Slice field, PairView& out) {
    Compact::Entry entry;
    return hash.compact().at_known_offset(spot.logical, spot.index, entry) &&
           decode_pair(entry, out) && out.field == field;
}

uint64_t hash_compact_payload(const CollectionRef& hash) {
    return hash.is_embedded() ? hash.aux0() : hash.external_as<HashVal>()->compact_payload_bytes;
}

void set_hash_compact_payload(CollectionRef& hash, uint64_t bytes) {
    if (hash.is_embedded())
        hash.set_aux0(bytes);
    else
        hash.external_as<HashVal>()->compact_payload_bytes = bytes;
}

uint64_t hash_random_state(const CollectionRef& hash) {
    return hash.is_embedded() ? hash.aux1() : hash.external_as<HashVal>()->random_state;
}

void set_hash_random_state(CollectionRef& hash, uint64_t state) {
    if (hash.is_embedded())
        hash.set_aux1(state);
    else
        hash.external_as<HashVal>()->random_state = state;
}

HashFieldMap* hash_fields(const CollectionRef& hash) { return hash.external_as<HashVal>()->fields; }

uint64_t expanded_allocation(const CollectionRef& hash);

uint64_t hash_random_bounded(CollectionRef& hash, uint64_t bound) {
    if (!bound) return 0;
    uint64_t state = hash_random_state(hash);
    uint64_t value = state;
    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    state = value;
    set_hash_random_state(hash, state);
    value *= 0x2545f4914f6cdd1dULL;
    return static_cast<uint64_t>((static_cast<unsigned __int128>(value) * bound) >> 64);
}

uint64_t expanded_allocation(const CollectionRef& hash) {
    HashFieldMap* fields = hash_fields(hash);
    return fields ? good_size(sizeof(HashFieldMap)) + fields->allocation_bytes() : 0;
}

bool promote_hash(CollectionRef& hash) {
    HashVal* external = hash.external_as<HashVal>();
    std::unique_ptr<HashFieldMap> map;
    try {
        // A cursor names hash prefixes. A draw before promotion must not change those
        // prefixes relative to a rebuild from the same key. A fresh hash has had no draws.
        const auto seed = hash.object() ? initial_hash_state(FlatStore::hash_key(hash.object()->key()))
                                        : hash_random_state(hash);
        map = std::make_unique<HashFieldMap>(seed);
    } catch (const std::bad_alloc&) {
        // A deque allocates its first block in the constructor.
        return false;
    }
    if (!map->initialize(hash.entries())) return false;
    bool ok = true;
    compact_for_each(hash, [&](const PairView& pair) {
        if (ok && !map->build_insert(pair.field, pair.value)) ok = false;
    });
    if (!ok || map->size() != hash.entries()) return false;

    const uint32_t logical_entries = hash.entries();
    const uint64_t logical_payload = hash_compact_payload(hash);
    external->fields = map.release();
    external->promote(CollectionEncoding::Hashtable, expanded_allocation(hash), logical_entries,
                      logical_payload);
    external->compact_payload_bytes = 0;
    return true;
}

enum class HashSetKind : uint8_t { Inserted, Updated, Oom };

HashSetKind hash_set(CollectionRef& hash, const CompactLimit& limit, Slice field, Slice value,
                     const FieldSpot& spot = {}) {
    if (hash.encoding() == CollectionEncoding::Compact) {
        PairView old;
        const bool exists = !spot.known ? compact_find(hash, field, old)
                                        : spot.exists && (compact_at_spot(hash, spot, field, old) ||
                                                          compact_find(hash, field, old));
        if (!exists && hash.entries() == std::numeric_limits<uint32_t>::max())
            return HashSetKind::Oom;
        const uint32_t resulting_entries = hash.entries() + (exists ? 0u : 1u);
        const uint32_t incoming_max = std::max(field.n, value.n);
        // This is the conversion decision: two maintained/scalar reads and the current write's
        // lengths. It never scans existing fields or bytes to decide whether promotion is needed.
        if (!hash.compact_fits(limit, resulting_entries, incoming_max) && !promote_hash(hash))
            return HashSetKind::Oom;

        if (hash.encoding() == CollectionEncoding::Compact) {
            std::string encoded;
            if (!encode_pair(field, value, encoded)) return HashSetKind::Oom;
            if (exists) {
                if (!hash.replace(old.entry,
                                  Slice(encoded.data(), static_cast<uint32_t>(encoded.size()))))
                    return HashSetKind::Oom;
                set_hash_compact_payload(hash, hash_compact_payload(hash) - old.value.n + value.n);
                return HashSetKind::Updated;
            }
            if (!hash.append(Slice(encoded.data(), static_cast<uint32_t>(encoded.size()))))
                return HashSetKind::Oom;
            set_hash_compact_payload(
                hash, hash_compact_payload(hash) + static_cast<uint64_t>(field.n) + value.n);
            return HashSetKind::Inserted;
        }
    }

    HashVal* external = hash.external_as<HashVal>();
    HashFieldMap::SetResult result = external->fields->set(field, value);
    const uint64_t allocation = expanded_allocation(hash);
    if (result.kind == HashFieldMap::SetKind::Inserted) {
        external->note_expanded_insert(field.n + value.n, allocation);
        return HashSetKind::Inserted;
    }
    if (result.kind == HashFieldMap::SetKind::Updated) {
        external->note_expanded_replace(result.old_field_len + result.old_value_len,
                                        field.n + value.n, allocation);
        return HashSetKind::Updated;
    }
    // A bounded rehash step may have completed before a later allocation failed. Refresh the
    // maintained allocation total even though the logical field/value set did not change.
    external->note_expanded_replace(0, 0, allocation);
    return HashSetKind::Oom;
}

// Where the fields of one compact hash stand, for a builder that puts many pairs in one go: an
// image being loaded, or one HSET with several fields. It answers "is this field there already, and
// at which index" in one probe, where the hash itself would be walked for every pair it is given
// (the square that made loading a 500-field hash take 2.4 ms).
//
// It holds no name and no pointer into the hash, only the index of each pair and 32 bits of its
// name's hash; a candidate is confirmed by reading the pair at that index. So the hash may move,
// grow and shift its bytes between two questions, as long as the pairs keep their order: appending
// and replacing do.
//
// A hash of up to Compact::kIndexCutover pairs is walked instead, with no allocation: the compact
// form itself keeps no index up to that count, for the same reason. Above it the pairs are indexed
// once, in an open-addressed table of twice the next power of two: never more than half full, so
// a probe ends after one or two slots. Allocation failure throws.
class FieldPlaces {
public:
    static constexpr uint32_t npos = std::numeric_limits<uint32_t>::max();

    // `expected`: how many pairs the hash will hold at most when the builder is done (a hint).
    explicit FieldPlaces(uint64_t expected) : expected_(expected) {}

    // The index of the pair of `hash` that holds `field`, or npos. A field that is not there is
    // remembered at the index the caller's append gives it next, hash.entries(). Every change of
    // the hash between the first call and the last must be such an append or a replacement.
    uint32_t find_or_note(const CollectionRef& hash, Slice field) {
        const uint32_t entries = hash.entries();
        if (slots_.empty()) {
            if (entries <= Compact::kIndexCutover) {
                PairView pair;
                return compact_find(hash, field, pair) ? pair.entry.index : npos;
            }
            resize(std::max<uint64_t>(expected_, uint64_t(entries) + 1));
            compact_for_each(hash, [&](const PairView& pair) {
                const uint32_t name = tag(pair.field);
                slots_[free_slot(name)] = {name, pair.entry.index + 1};
                count_++;
            });
        } else if ((uint64_t(count_) + 1) * 2 > slots_.size()) {
            resize(uint64_t(count_) + 1);
        }
        const uint32_t name = tag(field);
        const size_t mask = slots_.size() - 1;
        const CompactView pairs = hash.compact();
        for (size_t at = name & mask;; at = (at + 1) & mask) {
            const Slot slot = slots_[at];
            if (!slot.place) {
                slots_[at] = {name, entries + 1};
                count_++;
                return npos;
            }
            if (slot.tag != name) continue;
            Compact::Entry entry;
            PairView pair;
            if (pairs.at(slot.place - 1, entry) && decode_pair(entry, pair) && pair.field == field)
                return slot.place - 1;
        }
    }

private:
    struct Slot {
        uint32_t tag = 0;    // of the name; its low bits are the slot's home
        uint32_t place = 0;  // index of the pair plus one; zero marks a free slot
    };

    // Fields carry no database: hash the bytes alone, as the comparison reads them.
    static uint32_t tag(Slice name) {
        return static_cast<uint32_t>(FlatStore::hash_key(Slice(name.p, name.n)) >> 32);
    }

    size_t free_slot(uint32_t name) const {
        const size_t mask = slots_.size() - 1;
        size_t at = name & mask;
        while (slots_[at].place) at = (at + 1) & mask;
        return at;
    }

    // A table for `pairs` pairs; what the old table held moves over by its tags.
    void resize(uint64_t pairs) {
        if (pairs > (uint64_t{1} << 30)) throw std::bad_alloc();
        std::vector<Slot> next(std::bit_ceil(static_cast<size_t>(pairs)) * 2);
        next.swap(slots_);
        for (const Slot& slot : next)
            if (slot.place) slots_[free_slot(slot.tag)] = slot;
    }

    uint64_t expected_ = 0;
    std::vector<Slot> slots_;
    uint32_t count_ = 0;
};

// hash_set for a builder: the same decisions and the same result, with the field found through
// `places` instead of a walk. A pair that no longer fits the compact form goes to hash_set, which
// converts the hash; from then on the caller uses hash_set, and `places` is of no further use.
// `text` is scratch kept across calls.
HashSetKind hash_put(CollectionRef& hash, const CompactLimit& limit, FieldPlaces& places,
                     std::string& text, Slice field, Slice value) {
    if (hash.entries() == std::numeric_limits<uint32_t>::max())
        return hash_set(hash, limit, field, value);
    const uint32_t before = places.find_or_note(hash, field);
    const bool exists = before != FieldPlaces::npos;
    if (!hash.compact_fits(limit, hash.entries() + (exists ? 0u : 1u), std::max(field.n, value.n)))
        return hash_set(hash, limit, field, value);
    if (!encode_pair(field, value, text)) return HashSetKind::Oom;
    const Slice encoded(text.data(), static_cast<uint32_t>(text.size()));
    if (!exists) {
        if (!hash.append(encoded)) return HashSetKind::Oom;
        set_hash_compact_payload(
            hash, hash_compact_payload(hash) + static_cast<uint64_t>(field.n) + value.n);
        return HashSetKind::Inserted;
    }
    Compact::Entry entry;
    PairView old;
    if (!hash.compact().at(before, entry) || !decode_pair(entry, old)) return HashSetKind::Oom;
    const uint32_t old_value = old.value.n;
    if (!hash.replace(entry, encoded)) return HashSetKind::Oom;
    set_hash_compact_payload(hash, hash_compact_payload(hash) - old_value + value.n);
    return HashSetKind::Updated;
}

bool hash_get(const CollectionRef& hash, Slice field, Slice& value, FieldSpot* spot = nullptr) {
    if (hash.encoding() == CollectionEncoding::Compact) {
        PairView pair;
        if (spot) {
            *spot = compact_spot(hash, field, pair);
            if (!spot->exists) return false;
        } else if (!compact_find(hash, field, pair)) {
            return false;
        }
        value = pair.value;
        return true;
    }
    const HashFieldMap::Node* node = hash_fields(hash)->find(field);
    if (!node) return false;
    value = Slice(node->value.data(), static_cast<uint32_t>(node->value.size()));
    return true;
}

bool hash_erase(CollectionRef& hash, Slice field) {
    if (hash.encoding() == CollectionEncoding::Compact) {
        PairView pair;
        if (!compact_find(hash, field, pair)) return false;
        const uint64_t payload = static_cast<uint64_t>(pair.field.n) + pair.value.n;
        if (!hash.erase(pair.entry)) return false;
        set_hash_compact_payload(hash, hash_compact_payload(hash) - payload);
        return true;
    }
    HashVal* external = hash.external_as<HashVal>();
    const HashFieldMap::EraseResult result = external->fields->erase(field);
    if (!result.erased) {
        external->note_expanded_replace(0, 0, expanded_allocation(hash));
        return false;
    }
    external->note_expanded_delete(result.field_len + result.value_len, expanded_allocation(hash));
    return true;
}

CollectionRef as_hash(KvObj* object) { return CollectionRef(object); }

template <bool kNotify>
bool attach_new_hash(Shard& shard, Op& op, HashVal* hash) {
    KvObj* object = kvobj_adopt_hash(op.key(), hash);
    if (!object) {
        delete hash;
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    const FlatStore::InsertResult inserted_ = shard.store_insert<kNotify>(op.hash, object);
    if (inserted_ != FlatStore::InsertResult::Inserted) {
        kvobj_free(object);
        if (inserted_ == FlatStore::InsertResult::MaxmemoryOom)
            reply_maxmemory_oom(op);
        else
            reply_err(op.sink(), "ERR keyspace insert failed");
        return false;
    }
    return true;
}

template <bool kNotify>
bool externalize_hash(Shard& shard, Op& op, KvObj*& object) {
    CollectionRef source(object);
    if (!source.is_embedded()) return true;
    auto* value = new (std::nothrow) HashVal;
    if (!value) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    for (const Compact::Entry& entry : source.compact()) {
        if (!value->append(entry.value)) {
            delete value;
            reply_err(op.sink(), "ERR out of memory");
            return false;
        }
    }
    value->compact_payload_bytes = hash_compact_payload(source);
    value->random_state = hash_random_state(source);
    KvObj* replacement = kvobj_new_hash(
        object->key(), value, shard.store().deadline(op.hash, object), object->has_ttl_slot());
    if (!replacement) {
        delete value;
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    replacement->set_eviction_meta(shard.store().eviction_score(object));
    const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(op.hash, replacement);
    if (inserted != FlatStore::InsertResult::Inserted) {
        kvobj_free(replacement);
        if (inserted == FlatStore::InsertResult::MaxmemoryOom)
            reply_maxmemory_oom(op);
        else
            reply_err(op.sink(), "ERR keyspace insert failed");
        return false;
    }
    object = replacement;
    return true;
}

void reply_wrong_arity(Op& op) {
    // Redis names the command in EVERY arity error, including the odd-field-pair one that only
    // the handler can detect. Spelled here the same way the dispatcher spells it (lower case).
    char message[96];
    char command[32];
    const size_t name_len = std::min(std::strlen(op.spec->name), sizeof(command) - 1);
    for (size_t i = 0; i < name_len; i++) {
        const char ch = op.spec->name[i];
        command[i] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
    }
    command[name_len] = '\0';
    std::snprintf(message, sizeof(message), "ERR wrong number of arguments for '%s' command",
                  command);
    reply_err(op.sink(), message);
}

const HashFieldTtl* hash_ttls_of(const KvObj* object) {
    // An embedded hash lives in the KvObj tail and has no HashVal to hang a table off; the first
    // HEXPIRE on one externalizes it (see hash_ttl_externalize), so "embedded" implies "no TTLs".
    if (static_cast<Enc>(object->enc) == Enc::Compact) return nullptr;
    return static_cast<const HashVal*>(object->external_ptr())->ttls;
}

// An unfinished cross-owner unit may hold a lapsed field beyond the
// lazy reap bound. A write to that field replaces it as a new value.
// Other fields keep their appointments, including those held by the cut.
inline bool hash_write_lapsed(Shard& shard, const KvObj* object, Slice field) {
    if (!object || !shard.store().field_expire_count()) return false;
    const auto* ttls = hash_ttls_of(object);
    if (!ttls || ttls->min_expire_ms() > shard.now_ms()) return false;
    const auto at = ttls->get(field);
    return at >= 0 && at <= shard.now_ms();
}

// Every hash command's single entry point: find, type-check, and — only when this shard actually
// holds a hash with field deadlines — reap anything already past before the handler reads it.
//
// THE ZERO-COST CLAIM LIVES ON THIS LINE. field_expire_count() is a plain uint32_t in the store; a
// shard that has never seen HEXPIRE pays one load and one predicted-false test per hash command and
// reaches no field-TTL code at all. Reaping (rather than filtering at each read site) is also what
// keeps the ordinary handlers below on live fields. A parked read branches to hexpread.cc
// before this lookup; its borrowed version must never reach this eager reaper. A read during a
// snapshot capture must not reap either: the reaper answers it from hexpread's view and returns
// false, exactly as for an error reply.
template <bool kNotify>
inline bool hash_lookup(Shard& shard, Op& op, KvObj*& object) {
    object = (op.spec->flags & CmdFlags::Readonly)
                 ? shard.store_find_read<kNotify>(op.hash, op.key())
                 : shard.store_find<kNotify>(op.hash, op.key());
    if (!obj_type_check(object, Type::Hash, op.sink())) return false;
    if (__builtin_expect(shard.store().field_expire_count() != 0, false) && object)
        return hash_ttl_on_access(shard, op, object, kNotify);
    return true;
}

bool preconvert_hset(CollectionRef& hash, const CompactLimit& limit, const Op& op) {
    if (hash.encoding() != CollectionEncoding::Compact) return true;
    const uint32_t incoming_fields = (op.argc() - 2) / 2;
    bool promote = incoming_fields > limit.max_entries;
    for (uint32_t i = 2; !promote && i < op.argc(); i++) promote = op.arg(i).n > limit.max_value;
    return !promote || promote_hash(hash);
}

bool parse_i64(Slice text, int64_t& value) {
    if (text.n == 0 || text.n >= 21) return false;
    if (text.n == 1 && text.p[0] == '0') {
        value = 0;
        return true;
    }
    uint32_t pos = 0;
    bool negative = false;
    if (text.p[0] == '-') {
        negative = true;
        if (++pos == text.n) return false;
    }
    if (text.p[pos] < '1' || text.p[pos] > '9') return false;
    uint64_t magnitude = static_cast<uint64_t>(text.p[pos++] - '0');
    for (; pos < text.n; pos++) {
        const char ch = text.p[pos];
        if (ch < '0' || ch > '9') return false;
        const uint32_t digit = static_cast<uint32_t>(ch - '0');
        if (magnitude > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    const uint64_t limit = negative ? (uint64_t{1} << 63) : static_cast<uint64_t>(INT64_MAX);
    if (magnitude > limit) return false;
    if (negative)
        value = magnitude == (uint64_t{1} << 63) ? INT64_MIN : -static_cast<int64_t>(magnitude);
    else
        value = static_cast<int64_t>(magnitude);
    return true;
}

// HINCRBYFLOAT shares INCRBYFLOAT's string2ld grammar; see src/base/numeric.h.
bool parse_long_double(Slice text, long double& value) {
    return parse_long_double_strict(text, value);
}

uint32_t format_long_double(char* buffer, size_t capacity, long double value) {
    int length = std::snprintf(buffer, capacity, "%.17Lf", value);
    if (length <= 0 || static_cast<size_t>(length) >= capacity) return 0;
    char* dot = static_cast<char*>(std::memchr(buffer, '.', static_cast<size_t>(length)));
    if (dot) {
        while (length > 0 && buffer[length - 1] == '0') length--;
        if (length > 0 && buffer[length - 1] == '.') length--;
    }
    if (length == 2 && buffer[0] == '-' && buffer[1] == '0') {
        buffer[0] = '0';
        length = 1;
    }
    return static_cast<uint32_t>(length);
}

template <bool kNotify>
void hset_complete(Shard& shard, Op& op, uint32_t created) {
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hset, op.key());
    if (op.cmd_name().eq_icase("hmset"))
        reply_ok(op.sink());
    else
        reply_int(op.sink(), created);
}

void stage_hash(CollectionEdit& edit, KvObj*& object) {
    edit.stage<HashVal>(object, [](CollectionRef source, HashVal& next) {
        next.random_state = hash_random_state(source);
        next.compact_payload_bytes = hash_compact_payload(source);
        if (source.is_embedded()) return;
        auto* old = source.external_as<HashVal>();
        if (old->fields) {
            next.fields = new HashFieldMap(old->fields->seed());
            if (!next.fields->initialize(old->entries())) throw std::bad_alloc();
            old->fields->for_each([&](const auto& node) {
                if (!next.fields->build_insert(Slice(node.field), Slice(node.value)))
                    throw std::bad_alloc();
            });
            next.note_expanded_allocation(expanded_allocation(CollectionRef(&next)));
        }
        if (old->ttls) {
            next.ttls = new HashFieldTtl;
            old->ttls->for_each([&](Slice field, int64_t at) {
                if (!next.ttls->set(field, at)) throw std::bad_alloc();
            });
            next.ttl_bytes = next.ttls->allocation_bytes();
        }
        if (old->deadlines_seen()) next.note_deadlines();
    });
}

// HSETNX and the increments have a single, already computed value.
// Preserve live field deadlines on increments and clear a lapsed one
// only once the replacement is certain to succeed.
template <bool kNotify>
bool write_one(Shard& shard, Op& op, KvObj* object, Slice value, bool lapsed, FieldSpot spot) try {
    const auto field = op.arg(2);
    const auto& limit = shard.type_limits().hash;
    CollectionEdit edit;
    if (object) {
        CollectionRef old(object);
        if (old.encoding() == CollectionEncoding::Compact) {
            // The handler looked the field up for its own answer; only a write over a lapsed field
            // comes here without having looked.
            if (!spot.known) {
                PairView pair;
                spot = compact_spot(old, field, pair);
            }
            const bool exists = spot.exists;
            const auto bytes = old.compact().encoded_bytes() - (exists ? spot.span : 0) +
                               Compact::entry_encoded_size(uleb_size(field.n) + field.n + value.n);
            const bool fits = uint64_t(old.entries()) + !exists <= limit.max_entries &&
                              std::max(field.n, value.n) <= limit.max_value;
            if (old.is_embedded() && fits && bytes <= kCollectionEmbedMax) {
                if (shard.store().read_local_enabled() || !old.embedded_bytes_fit(bytes))
                    edit.stage_embedded(object, bytes);
            } else if (old.is_embedded() || !fits || shard.store().maxmemory_enabled()) {
                stage_hash(edit, object);
            }
        } else if (shard.store().maxmemory_enabled()) {
            auto* fields = hash_fields(old);
            if (fields->private_table() && !fields->changed()) {
                ObjectSizeTracker tracker(shard.store(), object);
                bool refused = false;
                fields->write_batch(shard.store(), object, op, value, refused);
                if (refused) {
                    reply_maxmemory_oom(op);
                    return false;
                }
                old.external_as<HashVal>()->note_expanded_allocation(expanded_allocation(old));
                if (lapsed) hash_ttl_clear_field(shard, object, field);
                return true;
            }
            stage_hash(edit, object);
        }
    }
    std::unique_ptr<HashVal> fresh(object ? nullptr : new HashVal(op.hash));
    CollectionRef hash = object ? as_hash(object) : CollectionRef(fresh.get());
    ObjectSizeTracker tracker(shard.store(), edit.tracked(object));
    if (hash_set(hash, limit, field, value, spot) == HashSetKind::Oom) throw std::bad_alloc();
    if (lapsed) hash_ttl_clear_field(shard, object, field);
    if (!object) return attach_new_hash<kNotify>(shard, op, fresh.release());
    return edit.commit<kNotify>(shard, op);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
    return false;
}

template <bool kNotify>
void cmd_hset(Shard& shard, Op& op) try {
    if (op.argc() & 1u) {
        reply_wrong_arity(op);
        return;
    }
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;

    CollectionEdit edit;
    FieldSpot spot;  // where the one field of a single-field HSET stands in a compact hash
    if (object) {
        CollectionRef old(object);
        const auto& limit = shard.type_limits().hash;
        bool stage = false;
        if (old.encoding() != CollectionEncoding::Compact) {
            if (op.argc() > 4 || shard.store().maxmemory_enabled()) {
                auto* fields = hash_fields(old);
                if (fields->changed() && fields->private_table() &&
                    !shard.store().maxmemory_enabled()) {
                    ObjectSizeTracker tracker(shard.store(), object);
                    if (!hash_prepare_erase(object, op)) return;
                }
                if (!fields->changed() &&
                    (fields->private_table() ||
                     (!shard.store().maxmemory_enabled() && !hash_ttls_of(object)))) {
                    ObjectSizeTracker tracker(shard.store(), object);
                    bool refused = false;
                    uint32_t created =
                        fields->write_batch(shard.store(), object, op, op.arg(3), refused);
                    if (refused) {
                        reply_maxmemory_oom(op);
                        return;
                    }
                    old.external_as<HashVal>()->note_expanded_allocation(expanded_allocation(old));
                    if (hash_ttls_of(object)) {
                        for (uint32_t i = 2; i < op.argc(); i += 2) {
                            created += hash_write_lapsed(shard, object, op.arg(i));
                            hash_ttl_clear_field(shard, object, op.arg(i));
                        }
                    }
                    hset_complete<kNotify>(shard, op, created);
                    return;
                }
                stage = true;  // another transaction still owns the backing rows
            }
        } else {
            const bool single = op.argc() == 4;
            PairView pair;
            if (single) spot = compact_spot(old, op.arg(2), pair);
            const bool replacing = spot.exists;
            if (replacing && old.is_embedded() && pair.value.n == op.arg(3).n &&
                old.compact_fits(limit, old.entries(), std::max(pair.field.n, pair.value.n))) {
                // Equal lengths preserve all offsets and counters. Embedded
                // hashes cannot have a field deadline to clear.
                const auto offset = pair.value.p - object->val_ptr();
                if (shard.store().read_local_enabled())
                    edit.stage_embedded(object, old.compact().encoded_bytes());
                if (pair.value.n)
                    std::memcpy(object->val_ptr() + offset, op.arg(3).p, pair.value.n);
                if (edit.commit<kNotify>(shard, op)) hset_complete<kNotify>(shard, op, 0);
                return;
            }
            uint64_t bytes = old.compact().encoded_bytes();
            if (replacing) bytes -= pair.entry.span;
            uint32_t incoming_max = 0;
            for (uint32_t i = 2; i < op.argc(); i += 2) {
                bytes += Compact::entry_encoded_size(uleb_size(op.arg(i).n) + op.arg(i).n +
                                                     op.arg(i + 1).n);
                incoming_max = std::max({incoming_max, op.arg(i).n, op.arg(i + 1).n});
            }
            const auto count = uint64_t(old.entries()) + (op.argc() - 2) / 2 - replacing;
            const bool fits = count <= limit.max_entries && incoming_max <= limit.max_value;
            if (old.is_embedded() && fits && bytes <= kCollectionEmbedMax) {
                if (!single || shard.store().read_local_enabled() || !old.embedded_bytes_fit(bytes))
                    edit.stage_embedded(object, bytes);
            } else {
                stage = !single || !fits || old.is_embedded() || shard.store().maxmemory_enabled();
            }
        }
        if (stage) {
            stage_hash(edit, object);
        }
    }
    std::unique_ptr<HashVal> owned(object ? nullptr : new (std::nothrow) HashVal(op.hash));
    if (!object && !owned) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    CollectionRef hash = object ? as_hash(object) : CollectionRef(owned.get());
    ObjectSizeTracker size_tracker(shard.store(),
                                   edit.tracked(object));  // existing object: track growth
    // Wide fresh HSET/HMSET must not repeatedly scan an ever-growing Compact. As Redis, Valkey,
    // and the optimized fork do, use only the incoming pair count/lengths to pre-promote when the
    // command itself cannot fit; duplicates may conservatively over-promote, never under-promote.
    if (!preconvert_hset(hash, shard.type_limits().hash, op)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    // Several fields into a compact hash: every field is found through FieldPlaces, and the room
    // the new pairs need is taken in one step. The command then costs what the hash holds plus
    // what it brings; walking the hash for each field cost one times the other (6.9 ms for 512
    // new fields).
    std::optional<FieldPlaces> places;
    std::string text;
    if (op.argc() > 4 && hash.encoding() == CollectionEncoding::Compact) {
        places.emplace(uint64_t(hash.entries()) + (op.argc() - 2) / 2);
        if (!hash.is_embedded()) {
            uint64_t bytes = 0;
            for (uint32_t i = 2; i < op.argc(); i += 2)
                bytes += Compact::entry_encoded_size(uleb_size(op.arg(i).n) + op.arg(i).n +
                                                     op.arg(i + 1).n);
            if (!hash.external_as<HashVal>()->reserve_append((op.argc() - 2) / 2, bytes))
                throw std::bad_alloc();
        }
    }
    uint32_t created = 0;
    const bool deadlines = object && shard.store().field_expire_count();
    for (uint32_t i = 2; i < op.argc(); i += 2) {
        const HashSetKind result =
            places && hash.encoding() == CollectionEncoding::Compact
                ? hash_put(hash, shard.type_limits().hash, *places, text, op.arg(i), op.arg(i + 1))
                : hash_set(hash, shard.type_limits().hash, op.arg(i), op.arg(i + 1), spot);
        if (result == HashSetKind::Oom) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        created += result == HashSetKind::Inserted;
        if (__builtin_expect(deadlines, false)) {
            // Clear on the first write so a repeated field counts only once.
            if (result != HashSetKind::Inserted && hash_write_lapsed(shard, object, op.arg(i)))
                ++created;
            hash_ttl_clear_field(shard, object, op.arg(i));
        }
    }
    if (!object && !attach_new_hash<kNotify>(shard, op, owned.release())) return;
    if (!edit.commit<kNotify>(shard, op)) return;
    hset_complete<kNotify>(shard, op, created);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

template <bool kNotify>
void cmd_hsetnx(Shard& shard, Op& op) {
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    const bool lapsed = hash_write_lapsed(shard, object, op.arg(2));
    FieldSpot spot;
    if (object && !lapsed) {
        Slice ignored;
        if (hash_get(as_hash(object), op.arg(2), ignored, &spot)) {
            reply_int(op.sink(), 0);
            return;
        }
    }

    if (!write_one<kNotify>(shard, op, object, op.arg(3), lapsed, spot)) return;
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hset, op.key());
    reply_int(op.sink(), 1);
}

// ---- the readers -------------------------------------------------------------------------------
// Every hash reader is written once, as a reply over a hash and a view of it. The ordinary lookup
// has removed the lapsed fields before the reader runs, so its view, EveryField, shows all and
// compiles to nothing. A read that must leave the hash as it stands (hexpread.cc: an undecided
// unit, a capture, a write pause, a held field) brings a HashReplyView, which hides the lapsed
// fields instead. Both pause between slices and stop at the same bounds, because they are the
// same code; a second copy of the readers once had neither.
struct EveryField {
    static constexpr bool kFiltered = false;
    bool visible(Slice) const { return true; }
};

// The rows of a hash that a view leaves out, by ascending index. Nothing for EveryField.
struct NoHiddenRows {
    static constexpr uint32_t size() { return 0; }
    static constexpr bool hides(uint64_t) { return false; }
    static constexpr uint32_t shown(uint32_t ordinal) { return ordinal; }
};
struct HiddenRows {
    std::vector<uint32_t> rows;
    uint32_t size() const { return static_cast<uint32_t>(rows.size()); }
    bool hides(uint64_t row) const {
        return !rows.empty() && std::binary_search(rows.begin(), rows.end(), row);
    }
    // The index of the row that is number `ordinal` among those shown. A hidden row at rows[m]
    // has rows[m] - m shown rows before it, a number that does not fall as m grows: the hidden
    // rows before the wanted one are a prefix, found by bisection.
    uint32_t shown(uint32_t ordinal) const {
        size_t low = 0, high = rows.size();
        while (low < high) {
            const size_t mid = low + (high - low) / 2;
            if (rows[mid] - mid <= ordinal)
                low = mid + 1;
            else
                high = mid;
        }
        return ordinal + static_cast<uint32_t>(low);
    }
};

inline NoHiddenRows hidden_rows(const CollectionRef&, const EveryField&) { return {}; }

// The fields a HashReplyView hides are those whose deadline has passed and which are still
// stored. While no deadline is due, the usual case, that is none and costs one comparison. A
// hash table finds them from the deadline heap, at the cost of the due deadlines and not of all
// the hash has; a compact hash, bounded by the encoding limits, is passed over once.
HiddenRows hidden_rows(const CollectionRef& hash, const HashReplyView& view) {
    HiddenRows hidden;
    if (view.shows_all()) return hidden;
    if (hash.encoding() == CollectionEncoding::Compact) {
        compact_for_each(hash, [&](const PairView& pair) {
            if (!view.visible(pair.field)) hidden.rows.push_back(pair.entry.index);
        });
        return hidden;
    }
    const HashFieldMap* fields = hash_fields(hash);
    view.ttls->for_each_due(view.now_ms, [&](Slice field) {
        const uint32_t row = fields->index_of(field);
        if (row < fields->size()) hidden.rows.push_back(row);
    });
    std::sort(hidden.rows.begin(), hidden.rows.end());
    return hidden;
}

// How many rows a view hides, for a reader that needs no more than the number.
inline uint32_t hidden_count(const CollectionRef&, const EveryField&) { return 0; }
uint32_t hidden_count(const CollectionRef& hash, const HashReplyView& view) {
    uint32_t count = 0;
    if (view.shows_all()) return count;
    if (hash.encoding() == CollectionEncoding::Compact) {
        compact_for_each(hash, [&](const PairView& pair) { count += !view.visible(pair.field); });
        return count;
    }
    const HashFieldMap* fields = hash_fields(hash);
    view.ttls->for_each_due(
        view.now_ms, [&](Slice field) { count += fields->index_of(field) < fields->size(); });
    return count;
}

template <class View>
void hget_reply(Op& op, KvObj* object, const View& view) {
    Slice value;
    if (!object || !view.visible(op.arg(2)) || !hash_get(as_hash(object), op.arg(2), value))
        reply_null(op.sink(), op.resp3());
    else
        reply_bulk(op.sink(), value);
}

template <bool kNotify>
void cmd_hget(Shard& shard, Op& op) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hget_reply(op, object, EveryField{});
}

template <class View>
void hmget_reply(Op& op, KvObj* object, const View& view) {
    reply_array_header(op.sink(), op.argc() - 2);
    for (uint32_t i = 2; i < op.argc(); i++) {
        Slice value;
        if (!object || !view.visible(op.arg(i)) || !hash_get(as_hash(object), op.arg(i), value))
            reply_null(op.sink(), op.resp3());
        else
            reply_bulk(op.sink(), value);
    }
}

template <bool kNotify>
void cmd_hmget(Shard& shard, Op& op) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hmget_reply(op, object, EveryField{});
}

template <bool kNotify>
void cmd_hdel(Shard& shard, Op& op) {
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    CollectionRef hash = as_hash(object);
    ObjectSizeTracker size_tracker(shard.store(), object);
    if (!hash_prepare_erase(object, op)) return;
    uint32_t deleted = 0;
    bool notified = false;
    for (uint32_t i = 2; i < op.argc(); i++) {
        if (hash_write_lapsed(shard, object, op.arg(i)) || !hash_erase(hash, op.arg(i))) continue;
        if (__builtin_expect(shard.store().field_expire_count() != 0, false))
            hash_ttl_clear_field(shard, object, op.arg(i));
        deleted++;
        if (hash.entries() == 0) {
            if constexpr (kNotify) {
                notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hdel, op.key());
                notified = true;
            }
            size_tracker.finish();  // account the shrink; erase subtracts the rest
            shard.store_erase<kNotify>(op.hash, op.key());
            break;
        }
    }
    if constexpr (kNotify)
        if (deleted && !notified)
            notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hdel, op.key());
    reply_int(op.sink(), deleted);
}

template <class View>
void hlen_reply(Op& op, KvObj* object, const View& view) {
    if (!object) return reply_int(op.sink(), 0);
    const CollectionRef hash = as_hash(object);
    reply_int(op.sink(), hash.entries() - hidden_count(hash, view));
}

template <bool kNotify>
void cmd_hlen(Shard& shard, Op& op) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hlen_reply(op, object, EveryField{});
}

template <class View>
void hexists_reply(Op& op, KvObj* object, const View& view) {
    Slice value;
    reply_int(
        op.sink(),
        object && view.visible(op.arg(2)) && hash_get(as_hash(object), op.arg(2), value) ? 1 : 0);
}

template <bool kNotify>
void cmd_hexists(Shard& shard, Op& op) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hexists_reply(op, object, EveryField{});
}

template <class View>
void hstrlen_reply(Op& op, KvObj* object, const View& view) {
    Slice value;
    reply_int(op.sink(),
              object && view.visible(op.arg(2)) && hash_get(as_hash(object), op.arg(2), value)
                  ? value.n
                  : 0);
}

template <bool kNotify>
void cmd_hstrlen(Shard& shard, Op& op) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hstrlen_reply(op, object, EveryField{});
}

template <bool kNotify>
void cmd_hincrby(Shard& shard, Op& op) {
    int64_t increment = 0;
    if (!parse_i64(op.arg(3), increment)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return;
    }
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;

    int64_t old_value = 0;
    Slice old_text;
    FieldSpot spot;
    const bool lapsed = hash_write_lapsed(shard, object, op.arg(2));
    if (object && !lapsed && hash_get(as_hash(object), op.arg(2), old_text, &spot) &&
        !parse_i64(old_text, old_value)) {
        reply_err(op.sink(), "ERR hash value is not an integer");
        return;
    }
    if ((increment > 0 && old_value > INT64_MAX - increment) ||
        (increment < 0 && old_value < INT64_MIN - increment)) {
        reply_err(op.sink(), "ERR increment or decrement would overflow");
        return;
    }
    const int64_t value = old_value + increment;
    char text[24];
    const uint32_t length = i64_to_dec(text, value);

    if (!write_one<kNotify>(shard, op, object, Slice(text, length), lapsed, spot)) return;
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hincrby, op.key());
    reply_int(op.sink(), value);
}

template <bool kNotify>
void cmd_hincrbyfloat(Shard& shard, Op& op) {
    long double increment = 0;
    if (!parse_long_double(op.arg(3), increment)) {
        reply_err(op.sink(), "ERR value is not a valid float");
        return;
    }
    if (std::isinf(increment)) {
        reply_err(op.sink(), "ERR value is NaN or Infinity");
        return;
    }
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;

    long double old_value = 0;
    Slice old_text;
    FieldSpot spot;
    const bool lapsed = hash_write_lapsed(shard, object, op.arg(2));
    if (object && !lapsed && hash_get(as_hash(object), op.arg(2), old_text, &spot) &&
        !parse_long_double(old_text, old_value)) {
        reply_err(op.sink(), "ERR hash value is not a float");
        return;
    }
    const long double value = old_value + increment;
    if (std::isnan(value) || std::isinf(value)) {
        reply_err(op.sink(), "ERR increment would produce NaN or Infinity");
        return;
    }
    char text[5 * 1024];
    const uint32_t length = format_long_double(text, sizeof(text), value);
    if (!length) {
        reply_err(op.sink(), "ERR increment would produce NaN or Infinity");
        return;
    }

    if (!write_one<kNotify>(shard, op, object, Slice(text, length), lapsed, spot)) return;
    if constexpr (kNotify)
        notify_record(shard, op, NOTIFY_HASH, NotifyEventId::Hincrbyfloat, op.key());
    reply_bulk(op.sink(), Slice(text, length));
}

// The cursor of an expanded hash (pinned_read.h): its dense rows, which writers preserve for a version.
template <class View>
class HashRows final : public RowCursor<HashRows<View>> {
    View view_;
    std::vector<uint32_t> hidden_;
    size_t passed_ = 0;  // of them
    uint32_t next_ = 0;

public:
    HashRows(View view, std::vector<uint32_t> hidden, uint64_t rows, uint64_t payload)
        : view_(std::move(view)), hidden_(std::move(hidden)) {
        this->kind = slices::Hash;
        this->count = rows - hidden_.size();
        this->bytes = payload;
    }
    template <class Fn>
    void each(uint32_t n, Fn&& fn) {
        while (n) {
            // Up to the next hidden row, and over it.
            const uint32_t stop = passed_ < hidden_.size() ? hidden_[passed_] : UINT32_MAX;
            const uint32_t some = std::min(n, stop - next_);
            view_.each(next_, some, [&](const auto& node) {
                fn(PinnedRow{Slice(node.field), Slice(node.value), 0});
            });
            n -= some;
            next_ += some;
            if (next_ == stop) ++next_, ++passed_;
        }
    }
    // Before the hidden row number m lie hidden_[m] - m that are shown: a number that never falls.
    PinnedRow row(uint64_t index) const {
        size_t low = 0;
        for (size_t high = hidden_.size(); low < high;) {
            const size_t mid = low + (high - low) / 2;
            if (hidden_[mid] - mid <= index)
                low = mid + 1;
            else
                high = mid;
        }
        const auto& node = view_(static_cast<uint32_t>(index + low));
        return {Slice(node.field), Slice(node.value), 0};
    }
    void ask(uint32_t step, uint64_t index) const {
        if (hidden_.empty()) view_.ask(step, static_cast<uint32_t>(index));
    }
};

}  // namespace

PinnedReadPtr pin_hash(KvObj* object, std::vector<uint32_t> hidden) try {
    const CollectionRef hash(object);
    if (hash.encoding() != CollectionEncoding::Compact) {
        auto view = hash_fields(hash)->pin();
        return std::make_shared<HashRows<decltype(view)>>(std::move(view), std::move(hidden),
                                                          hash.entries(), hash.payload_bytes());
    }
    const auto decode = [](Slice entry, char*) -> PinnedRow {
        PairView pair;
        decode_pair({entry}, pair);
        return {pair.field, pair.value, 0};
    };
    return pin_packed(slices::Hash, hash.compact(), decode, 0, hash.entries(), false, std::move(hidden));
} catch (const std::bad_alloc&) {
    return nullptr;
}

namespace {

enum class GetAllMode : uint8_t { Fields, Values, Both };

// The rows that a view hides, for a reply that goes on in slices.
std::vector<uint32_t> left_out(const NoHiddenRows&) { return {}; }
std::vector<uint32_t> left_out(const HiddenRows& hidden) { return hidden.rows; }

[[gnu::cold]] [[gnu::noinline]] bool getall_in_slices(Op& op, KvObj* object, GetAllMode mode,
                                                      std::vector<uint32_t> hidden) {
    return reply_rows_in_slices(op, pin_hash(object, std::move(hidden)),
                                mode == GetAllMode::Both     ? RowShape::Flat
                                : mode == GetAllMode::Fields ? RowShape::Name
                                                             : RowShape::Value);
}

template <class View>
void getall_reply(Op& op, KvObj* object, GetAllMode mode, const View& view) {
    if (!object) {
        if (mode == GetAllMode::Both)
            reply_map_header(op.sink(), 0, op.resp3());
        else
            reply_array_header(op.sink(), 0);
        return;
    }
    CollectionRef hash = as_hash(object);
    auto hidden = hidden_rows(hash, view);
    const uint64_t shown = hash.entries() - hidden.size();
    if (mode == GetAllMode::Both)
        reply_map_header(op.sink(), shown, op.resp3());
    else
        reply_array_header(op.sink(), shown);
    if (collection_yielding(op, slices::sized(slices::Hash, hash.payload_bytes(), shown), shown) &&
        getall_in_slices(op, object, mode, left_out(hidden)))
        return;
    auto each = [&](auto emit) {
        if (hash.encoding() == CollectionEncoding::Compact) {
            compact_for_each(hash, [&](const PairView& pair) {
                if (!hidden.hides(pair.entry.index)) emit(pair.field, pair.value);
            });
        } else {
            uint32_t row = 0;
            hash_fields(hash)->for_each([&](const HashFieldMap::Node& node) {
                if (!hidden.hides(row++)) emit(Slice(node.field), Slice(node.value));
            });
        }
    };
    if (BulkWriter::fits_gather(op, mode == GetAllMode::Both ? 2 * shown : shown)) {
        BulkWriter out(op);
        each([&](Slice field, Slice value) {
            if (mode != GetAllMode::Values) out.bulk(field);
            if (mode != GetAllMode::Fields) out.bulk(value);
        });
    } else {
        each([&](Slice field, Slice value) {
            if (mode != GetAllMode::Values) reply_bulk(op.sink(), field);
            if (mode != GetAllMode::Fields) reply_bulk(op.sink(), value);
        });
    }
}

template <bool kNotify>
void generic_getall(Shard& shard, Op& op, GetAllMode mode) {
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    getall_reply(op, object, mode, EveryField{});
}

template <bool kNotify>
void cmd_hgetall(Shard& shard, Op& op) {
    generic_getall<kNotify>(shard, op, GetAllMode::Both);
}
template <bool kNotify>
void cmd_hkeys(Shard& shard, Op& op) {
    generic_getall<kNotify>(shard, op, GetAllMode::Fields);
}
template <bool kNotify>
void cmd_hvals(Shard& shard, Op& op) {
    generic_getall<kNotify>(shard, op, GetAllMode::Values);
}

struct ScanOptions {
    Slice pattern;
    uint64_t count = 10;
    bool use_pattern = false;
    bool no_values = false;
};

bool parse_scan_options(Op& op, ScanOptions& options) {
    for (uint32_t i = 3; i < op.argc();) {
        const Slice option = op.arg(i);
        if (option.eq_icase("match") && i + 1 < op.argc()) {
            options.pattern = op.arg(i + 1);
            options.use_pattern = !command_glob_all(options.pattern);
            i += 2;
        } else if (option.eq_icase("count") && i + 1 < op.argc()) {
            int64_t count = 0;
            if (!parse_i64(op.arg(i + 1), count)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return false;
            }
            if (count < 1) {
                reply_syntax(op.sink());
                return false;
            }
            options.count = static_cast<uint64_t>(count);
            i += 2;
        } else if (option.eq_icase("novalues")) {
            options.no_values = true;
            i++;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    return true;
}

struct ScanItem {
    Slice field;
    Slice value;
};

void reply_scan(Op& op, uint64_t cursor, const std::vector<ScanItem>& items, bool no_values) {
    scan_header(op, cursor, items.size() * (no_values ? 1 : 2));
    for (const ScanItem& item : items) {
        reply_bulk(op.sink(), item.field);
        if (!no_values) reply_bulk(op.sink(), item.value);
    }
}

struct HashScanRows {
    using Id = uint32_t;
    HashFieldMap::View fields;
    HashFieldMap::Index index;
    HiddenRows omitted;

    auto live_table() const {
        auto table = index.table.lock();
        if (table && (fields.row || fields.batch || fields.base.version->has_saved() ||
                      !index.current(*table))) table.reset();
        return table;
    }
    PinnedRow live_row(Id i) const {
        const auto& node = (*fields.base.rows)[i];
        return {Slice(node.field), Slice(node.value), 0};
    }
    bool hidden(uint32_t i) const { return omitted.hides(i); }
    PinnedRow row(uint32_t i) const {
        const auto& node = fields(i);
        return {Slice(node.field), Slice(node.value), 0};
    }
    template <class Fn>
    uint64_t scan_rows(uint64_t cursor, Fn visit, uint64_t& homes, uint64_t& probes) const {
        // An undecided version can have rows beyond the base index. Give them their
        // eventual homes, as the direct reader does. Replacements keep the old index.
        const auto base = fields.base.version->count;
        if (fields.batch) {
            for (const auto& change : fields.batch->rows)
                if (change.index >= base && !((cursor ^ change.row.hash) & index.mask()))
                    visit(change.index, 0);
        } else if (fields.row && fields.index == base && !((cursor ^ fields.row->hash) & index.mask())) {
            visit(fields.index, 0);
        }
        return index.step(cursor, visit, homes, probes);
    }
};

[[gnu::cold]] [[gnu::noinline]] bool hscan_in_slices(Op& op, KvObj* object, ScanPage page,
                                                      std::vector<uint32_t> hidden) {
    const auto hash = as_hash(object);
    if (hash.encoding() == CollectionEncoding::Compact)
        return scan_compact_in_slices(op, slices::Hscan, page, pin_hash(object, std::move(hidden)));
    auto* fields = hash_fields(hash);
    HashScanRows rows{fields->pin(), fields->pin_index(), {std::move(hidden)}};
    yield_work(op, slices::Hscan, scan_work(op, slices::Hscan, page, std::move(rows)));
    return true;
}

template <class View>
void hscan_reply(Op& op, KvObj* object, uint64_t cursor, const View& view) {
    // A hash whose every field is hidden reads as a missing key, also here, where a missing key
    // is answered before the options are looked at.
    if (View::kFiltered && object) {
        const CollectionRef all = as_hash(object);
        if (hidden_count(all, view) == all.entries()) object = nullptr;
    }
    if (!object) {
        // Redis returns the empty scan reply before parsing trailing options for a missing key.
        reply_scan(op, 0, {}, false);
        return;
    }
    ScanOptions options;
    if (!parse_scan_options(op, options)) return;

    CollectionRef hash = as_hash(object);
    std::vector<ScanItem> items;
    const bool compact = hash.encoding() == CollectionEncoding::Compact;
    try {
        if (scan_yielding(op, slices::Hash, hash.payload_bytes(), hash.entries(), options.count, compact) &&
            hscan_in_slices(op, object, {cursor, options.count, options.pattern, options.use_pattern,
                                        options.no_values ? RowShape::Name : RowShape::Flat,
                                        hash.payload_bytes(), hash.entries()},
                            left_out(hidden_rows(hash, view))))
            return;
        if (!options.use_pattern)
            items.reserve(compact ? hash.entries() : std::min<uint64_t>(options.count, hash.entries()));
        if (compact) {
            // A compact position cannot survive deletion or promotion to the
            // hash table's cursor space. Like Redis, finish this representation
            // in one call; COUNT remains a hint and MATCH still filters replies.
            compact_for_each(hash, [&](const PairView& pair) {
                if (view.visible(pair.field) &&
                    (!options.use_pattern || command_glob_match(options.pattern, pair.field)))
                    items.push_back({pair.field, pair.value});
            });
            cursor = 0;
        } else {
            uint64_t sampled = 0, homes = 0;
            const uint64_t limit = scan_home_limit(options.count);
            do {
                cursor = hash_fields(hash)->scan(cursor, homes, [&](const HashFieldMap::Node& node) {
                    sampled++;
                    const Slice field(node.field.data(), static_cast<uint32_t>(node.field.size()));
                    if (view.visible(field) &&
                        (!options.use_pattern || command_glob_match(options.pattern, field)))
                        items.push_back({field, Slice(node.value.data(),
                                                      static_cast<uint32_t>(node.value.size()))});
                });
            } while (cursor && sampled < options.count && homes < limit);
        }
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    } catch (const std::length_error&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    reply_scan(op, cursor, items, options.no_values);
}

template <bool kNotify>
void cmd_hscan(Shard& shard, Op& op) {
    uint64_t cursor = 0;
    if (!command_parse_scan_cursor(op.arg(2), cursor)) {
        reply_err(op.sink(), "ERR invalid cursor");
        return;
    }
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    hscan_reply(op, object, cursor, EveryField{});
}

// `count` different numbers below `population`, drawn with `random(bound)`.
template <class Random>
bool select_unique(Random&& random, uint32_t population, uint32_t count,
                   std::vector<uint32_t>& selected) {
    try {
        selected.reserve(count);
        if (static_cast<uint64_t>(count) * 3 > population) {
            std::vector<uint32_t> all(population);
            for (uint32_t i = 0; i < population; i++) all[i] = i;
            for (uint32_t i = 0; i < count; i++) {
                const uint32_t chosen =
                    i + static_cast<uint32_t>(random(static_cast<uint64_t>(population - i)));
                std::swap(all[i], all[chosen]);
                selected.push_back(all[i]);
            }
            return true;
        }
        std::unordered_set<uint32_t> seen;
        seen.reserve(static_cast<size_t>(count) * 2);
        while (selected.size() < count) {
            const uint32_t candidate = static_cast<uint32_t>(random(population));
            if (seen.insert(candidate).second) selected.push_back(candidate);
        }
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

// The arguments of HRANDFIELD, checked before any key is looked at. False: an error was replied.
bool parse_hrandfield(Op& op, int64_t& signed_count, bool& with_values) {
    signed_count = 0;
    with_values = false;
    if (op.argc() < 3) return true;
    if (!parse_i64(op.arg(2), signed_count)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return false;
    }
    if (signed_count == INT64_MIN) {
        reply_outofrange(op.sink());
        return false;
    }
    if (op.argc() > 4) {
        reply_syntax(op.sink());
        return false;
    }
    if (op.argc() == 4) {
        if (!op.arg(3).eq_icase("withvalues")) {
            reply_syntax(op.sink());
            return false;
        }
        with_values = true;
        if (signed_count < -INT64_MAX / 2 || signed_count > INT64_MAX / 2) {
            reply_err(op.sink(), "ERR value is out of range");
            return false;
        }
    }
    return true;
}

template <class View>
void hrandfield_reply(Op& op, KvObj* object, int64_t signed_count, bool with_values, View& view) {
    auto none = [&] {
        if (op.argc() == 2)
            reply_null(op.sink(), op.resp3());
        else
            reply_array_header(op.sink(), 0);
    };
    if (!object) return none();
    CollectionRef hash = as_hash(object);
    auto hidden = hidden_rows(hash, view);
    const uint32_t population = hash.entries() - hidden.size();
    if (!population) return none();
    // The ordinary reader draws from the hash's own generator. A view that must leave the hash
    // as it stands draws from its own.
    auto random = [&](uint64_t bound) -> uint64_t {
        if constexpr (View::kFiltered)
            return view.random(op.hash, bound);
        else
            return hash_random_bounded(hash, bound);
    };

    // One rule for every form with a count: more rows than a slice go on in slices. The generator gives one
    // seed: the continuation never asks an object that may be another by then.
    if (op.argc() > 2 && signed_count) {
        const bool all = signed_count >= population;
        const uint64_t picks = all                ? population
                               : signed_count > 0 ? uint64_t(signed_count)
                                                  : -uint64_t(signed_count);
        const bool pairs = with_values && op.resp3();
        const RowShape shape = pairs         ? RowShape::Nested
                               : with_values ? RowShape::Flat
                                             : RowShape::Name;
        if (collection_yielding(
                op,
                slices::sized(all ? slices::Hash : slices::Pick, hash.payload_bytes(), population),
                picks)) {
            reply_array_header(op.sink(), picks * (with_values && !pairs ? 2 : 1));
            random(population);
            uint64_t seed;
            if constexpr (View::kFiltered)
                seed = view.random_state;
            else
                seed = hash_random_state(hash);
            auto rows = pin_hash(object, left_out(hidden));
            if (all ? reply_rows_in_slices(op, std::move(rows), shape)
                    : reply_picks_in_slices(op, std::move(rows), shape, picks, signed_count > 0,
                                            seed))
                return;
            op.clear_reply();
        }
    }

    // The pairs a compact hash shows, in order; the number of a pick is its place here. An
    // expanded hash is read by row, the picks stepping over the hidden rows.
    std::vector<PairView> compact;
    if (hash.encoding() == CollectionEncoding::Compact) {
        try {
            compact.reserve(population);
            compact_for_each(hash, [&](const PairView& pair) {
                if (!hidden.hides(pair.entry.index)) compact.push_back(pair);
            });
        } catch (const std::bad_alloc&) {
            compact.clear();
        } catch (const std::length_error&) {
            compact.clear();
        }
        if (compact.size() != population) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
    }
    auto pair_at = [&](uint32_t index) -> std::pair<Slice, Slice> {
        if (hash.encoding() == CollectionEncoding::Compact)
            return {compact[index].field, compact[index].value};
        const HashFieldMap::Node& node = hash_fields(hash)->at(hidden.shown(index));
        return {Slice(node.field.data(), static_cast<uint32_t>(node.field.size())),
                Slice(node.value.data(), static_cast<uint32_t>(node.value.size()))};
    };

    if (op.argc() == 2) {
        const auto pair = pair_at(static_cast<uint32_t>(random(population)));
        reply_bulk(op.sink(), pair.first);
        return;
    }
    if (signed_count == 0) {
        reply_array_header(op.sink(), 0);
        return;
    }

    const bool unique = signed_count > 0;
    const uint64_t requested =
        unique ? static_cast<uint64_t>(signed_count) : static_cast<uint64_t>(-signed_count);
    if (!unique) {
        const bool pairs = with_values && op.resp3();
        reply_array_header(op.sink(), requested * (with_values && !pairs ? 2 : 1));
        for (uint64_t i = 0; i < requested && !op.reply.failed(); i++) {
            const auto pair = pair_at(static_cast<uint32_t>(random(population)));
            if (pairs) reply_array_header(op.sink(), 2);
            reply_bulk(op.sink(), pair.first);
            if (with_values) reply_bulk(op.sink(), pair.second);
        }
        return;
    }

    const uint32_t count = requested >= population ? population : static_cast<uint32_t>(requested);
    if (count == population) {
        const bool pairs = with_values && op.resp3();
        reply_array_header(op.sink(),
                           static_cast<uint64_t>(count) * (with_values && !pairs ? 2 : 1));
        for (uint32_t i = 0; i < count; i++) {
            const auto pair = pair_at(i);
            if (pairs) reply_array_header(op.sink(), 2);
            reply_bulk(op.sink(), pair.first);
            if (with_values) reply_bulk(op.sink(), pair.second);
        }
        return;
    }

    std::vector<uint32_t> selected;
    if (!select_unique(random, population, count, selected)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    const bool pairs = with_values && op.resp3();
    reply_array_header(op.sink(),
                       static_cast<uint64_t>(selected.size()) * (with_values && !pairs ? 2 : 1));
    for (uint32_t index : selected) {
        const auto pair = pair_at(index);
        if (pairs) reply_array_header(op.sink(), 2);
        reply_bulk(op.sink(), pair.first);
        if (with_values) reply_bulk(op.sink(), pair.second);
    }
}

template <bool kNotify>
void cmd_hrandfield(Shard& shard, Op& op) {
    int64_t signed_count = 0;
    bool with_values = false;
    if (!parse_hrandfield(op, signed_count, with_values)) return;
    if (__builtin_expect(shard.store().atomic_has_records(), false) && hash_parked_reply(shard, op))
        return;
    KvObj* object = nullptr;
    if (!hash_lookup<kNotify>(shard, op, object)) return;
    EveryField every;
    hrandfield_reply(op, object, signed_count, with_values, every);
}

#define TOMO_HANDLER_PAIR(fn) fn<false>, 1, 1, 1, notify_handler<fn<true>>

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name          min max flags                handler             first last step
    {"HSET", 4, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_hset)},
    {"HMSET", 4, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_hset)},
    {"HSETNX", 4, 4, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_hsetnx)},
    {"HGET", 3, 3, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_hget)},
    {"HMGET", 3, -1, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_hmget)},
    {"HDEL", 3, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_hdel)},
    {"HLEN", 2, 2, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_hlen)},
    {"HEXISTS", 3, 3, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_hexists)},
    {"HSTRLEN", 3, 3, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_hstrlen)},
    {"HINCRBY", 4, 4, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_hincrby)},
    {"HINCRBYFLOAT", 4, 4, CmdFlags::Write | CmdFlags::DenyOom,
     TOMO_HANDLER_PAIR(cmd_hincrbyfloat)},
    {"HGETALL", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_hgetall)},
    {"HKEYS", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_hkeys)},
    {"HVALS", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_hvals)},
    {"HRANDFIELD", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable,
     TOMO_HANDLER_PAIR(cmd_hrandfield)},
    {"HSCAN", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_hscan)},
};

#define TOMO_RLH_READ_PAIR(fn) \
    rl_hash_read_row<fn<false>>, 1, 1, 1, rl_hash_read_row<notify_handler<fn<true>>>
#define TOMO_RLH_WRITE_PAIR(fn) \
    rl_hash_write_row<fn<false>>, 1, 1, 1, rl_hash_write_row<notify_handler<fn<true>>>

static const CommandSpec kReadLocalTable[] = {
    // name          min max flags                handler             first last step
    {"HSET", 4, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_RLH_WRITE_PAIR(cmd_hset)},
    {"HMSET", 4, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_RLH_WRITE_PAIR(cmd_hset)},
    {"HSETNX", 4, 4, CmdFlags::Write | CmdFlags::DenyOom, TOMO_RLH_WRITE_PAIR(cmd_hsetnx)},
    {"HGET", 3, 3, CmdFlags::Readonly | CmdFlags::ReadLocalHash, TOMO_RLH_READ_PAIR(cmd_hget)},
    {"HMGET", 3, -1, CmdFlags::Readonly | CmdFlags::ReadLocalHash, TOMO_RLH_READ_PAIR(cmd_hmget)},
    {"HDEL", 3, -1, CmdFlags::Write, TOMO_RLH_WRITE_PAIR(cmd_hdel)},
    {"HLEN", 2, 2, CmdFlags::Readonly | CmdFlags::ReadLocalHash, TOMO_RLH_READ_PAIR(cmd_hlen)},
    {"HEXISTS", 3, 3, CmdFlags::Readonly | CmdFlags::ReadLocalHash,
     TOMO_RLH_READ_PAIR(cmd_hexists)},
    {"HSTRLEN", 3, 3, CmdFlags::Readonly | CmdFlags::ReadLocalHash,
     TOMO_RLH_READ_PAIR(cmd_hstrlen)},
    {"HINCRBY", 4, 4, CmdFlags::Write | CmdFlags::DenyOom, TOMO_RLH_WRITE_PAIR(cmd_hincrby)},
    {"HINCRBYFLOAT", 4, 4, CmdFlags::Write | CmdFlags::DenyOom,
     TOMO_RLH_WRITE_PAIR(cmd_hincrbyfloat)},
    {"HGETALL", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::ReadLocalHash,
     TOMO_RLH_READ_PAIR(cmd_hgetall)},
    {"HKEYS", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::ReadLocalHash,
     TOMO_RLH_READ_PAIR(cmd_hkeys)},
    {"HVALS", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::ReadLocalHash,
     TOMO_RLH_READ_PAIR(cmd_hvals)},
    {"HRANDFIELD", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable,
     TOMO_HANDLER_PAIR(cmd_hrandfield)},
    {"HSCAN", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_hscan)},
};

#undef TOMO_RLH_READ_PAIR
#undef TOMO_RLH_WRITE_PAIR

#undef TOMO_HANDLER_PAIR

}  // namespace

bool hash_prefetch(const HashVal& hash, uint32_t step, bool rows) {
    if (hash.encoding() == CollectionEncoding::Compact || !hash.fields) return false;
    if (step) return hash.fields->prefetch(step - 1, rows);
    __builtin_prefetch(hash.fields, 0, 3);
    return true;
}

namespace {

int64_t snapshot_now_ms() {
    // Only reached for records that actually carry field deadlines (encoding 1); TTL-free hashes
    // never call it, so a bulk load of ordinary hashes reads no clock at all.
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Logical hash payload: per pair [u32 flen][field][u32 vlen][value], encoding byte 0.  Encoding 1
// appends [i64 expire_ms] (-1 = none) to each pair.  The walk is representation-agnostic; load
// rebuilds the hash, so its form follows the CURRENT limits (see hash_snapshot_load).
template <typename Fn>
void hash_walk(const CollectionRef& hash, Fn&& fn) {
    if (hash.encoding() == CollectionEncoding::Compact) {
        compact_for_each(hash, [&](const PairView& pair) { fn(pair.field, pair.value); });
    } else {
        hash_fields(hash)->for_each([&](const HashFieldMap::Node& node) {
            fn(Slice(node.field.data(), static_cast<uint32_t>(node.field.size())),
               Slice(node.value.data(), static_cast<uint32_t>(node.value.size())));
        });
    }
}

// Field deadlines ride the ordinary value payload, selected by the record's existing per-type
// `encoding` byte: 0 is the untouched TTL-free form, 1 appends an absolute i64 deadline (-1 = none)
// to every pair. That single decision buys snapshot, AOF base, AOF increments and DUMP/RESTORE at
// once, because all four already funnel through these three hooks — no command-rewrite path exists
// in this tree and none had to be invented. Deadlines are absolute, so replay is deterministic and
// anything already past is dropped on load rather than resurrected.
SnapshotHookStatus hash_snapshot_begin(const KvObj& object, SnapshotSaveCursor& cursor,
                                       uint8_t& encoding) {
    if (static_cast<Type>(object.type) != Type::Hash) return SnapshotHookStatus::Corrupt;
    cursor = {};
    cursor.object = &object;
    const bool with_ttl = hash_ttls_of(&object) != nullptr;
    encoding = with_ttl ? 1 : 0;
    cursor.node = hash_ttls_of(&object);
    const uint64_t per_pair = with_ttl ? 16ull : 8ull;
    uint64_t total = 0;
    hash_walk(as_hash(const_cast<KvObj*>(&object)),
              [&](Slice f, Slice v) { total += per_pair + f.n + v.n; });
    cursor.total = total;
    return SnapshotHookStatus::Ok;
}

SnapshotHookStatus hash_snapshot_read(SnapshotSaveCursor& cursor, uint8_t* destination,
                                      size_t capacity, size_t& written) {
    written = 0;
    if (!cursor.object) return SnapshotHookStatus::Corrupt;
    CollectionRef hash = as_hash(const_cast<KvObj*>(cursor.object));
    const auto* ttls = static_cast<const HashFieldTtl*>(cursor.node);
    SnapshotElementEmitter e{destination, capacity};
    e.next(cursor.resume);
    const bool packed = hash.encoding() == CollectionEncoding::Compact;
    while (cursor.index < hash.entries() && e.out < capacity) {
        PairView pair;
        Compact::Entry entry;
        if (packed) {
            if (!hash.compact().at_known_offset(cursor.logical, cursor.index, entry) ||
                !decode_pair(entry, pair))
                return SnapshotHookStatus::Corrupt;
        } else {
            // Same dense row order as for_each, including a pending overlay.
            const auto& row = hash_fields(hash)->at(cursor.index);
            pair.field = Slice(row.field);
            pair.value = Slice(row.value);
        }
        const auto f = pair.field, v = pair.value;
        if (!e.put_u32(f.n) || !e.put(f.p, f.n) || !e.put_u32(v.n) || !e.put(v.p, v.n) ||
            (ttls && !e.put_u64(static_cast<uint64_t>(ttls->get(f)))))
            break;
        if (packed) cursor.logical += entry.span;
        ++cursor.index;
        e.next(0);
    }
    return e.finish(cursor, written);
}

// One pair of a hash image.
struct ImagePair {
    Slice field;
    Slice value;
    int64_t expire = HashFieldTtl::kNone;
};

// Reads the pair at `p` and steps over it. False: the image ends inside the pair.
bool image_next(const uint8_t*& p, uint64_t& left, bool with_ttl, ImagePair& pair) {
    if (left < 4) return false;
    const uint32_t flen = snapshot_get_u32(p);
    p += 4;
    left -= 4;
    if (left < static_cast<uint64_t>(flen) + 4) return false;
    pair.field = Slice(reinterpret_cast<const char*>(p), flen);
    p += flen;
    left -= flen;
    const uint32_t vlen = snapshot_get_u32(p);
    p += 4;
    left -= 4;
    if (left < vlen) return false;
    pair.value = Slice(reinterpret_cast<const char*>(p), vlen);
    p += vlen;
    left -= vlen;
    pair.expire = HashFieldTtl::kNone;
    if (with_ttl) {
        if (left < 8) return false;
        pair.expire = static_cast<int64_t>(snapshot_get_u64(p));
        p += 8;
        left -= 8;
    }
    return true;
}

// Absolute deadlines make this the whole of "recovery honours field TTLs": a field that already
// lapsed is simply not loaded, exactly as a lapsed key is not.
bool image_lapsed(const ImagePair& pair, int64_t now_ms) {
    return pair.expire >= 0 && pair.expire <= now_ms;
}

// The loader serves snapshot and append-only-file recovery, DEBUG RELOAD, RESTORE, COPY and the
// copy an EXEC makes of a hash, so its cost is paid per object and, with the append-only file on,
// per logged write. It reads the image twice. The first pass checks it and measures it: how many
// pairs will be loaded and how long the longest field or value is. That settles the form, as
// list_snapshot_load settles it for a list: more pairs than hash-max-listpack-entries, or anything
// longer than hash-max-listpack-value, is a field table from the first pair on, sized once. All
// else is a compact hash, its room taken in one step, each pair appended with its field looked up
// in FieldPlaces. No pair is searched for in the hash that is being built, which is what made a
// hash of 500 fields cost 250,000 steps.
//
// The result is what loading pair by pair through hash_set gives, also for an image that names a
// field twice (a RESTORE payload can): the first occurrence keeps its place, the last value wins,
// and the form follows the number of different fields.
SnapshotHookStatus hash_snapshot_load(Slice key, uint8_t encoding, int64_t expire_at_ms,
                                      Slice payload, const TypeLimits& limits, int64_t now_ms,
                                      KvObj*& result) try {
    result = nullptr;
    if (encoding > 1 || !payload.n) return SnapshotHookStatus::Corrupt;
    const bool with_ttl = encoding == 1;
    // Only an image that carries field deadlines reads the clock.
    if (with_ttl && !now_ms) now_ms = snapshot_now_ms();
    const CompactLimit& limit = limits.hash;

    const uint8_t* const begin = reinterpret_cast<const uint8_t*>(payload.p);
    const uint8_t* p = begin;
    uint64_t left = payload.n;
    ImagePair pair;
    uint64_t pairs = 0, encoded = 0;
    uint32_t longest = 0, skipped = 0;
    while (left) {
        if (!image_next(p, left, with_ttl, pair)) return SnapshotHookStatus::Corrupt;
        if (image_lapsed(pair, now_ms)) {
            skipped++;
            continue;
        }
        pairs++;
        longest = std::max({longest, pair.field.n, pair.value.n});
        const uint64_t body =
            static_cast<uint64_t>(uleb_size(pair.field.n)) + pair.field.n + pair.value.n;
        encoded += uleb_size(static_cast<uint32_t>(std::min<uint64_t>(body, UINT32_MAX))) + body;
    }

    uint64_t seed = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < key.n; i++)
        seed = (seed ^ static_cast<uint8_t>(key.p[i])) * 0x100000001b3ull;
    std::unique_ptr<HashVal> hash(new (std::nothrow) HashVal(seed));
    if (!hash) return SnapshotHookStatus::Oom;
    CollectionRef hash_ref(hash.get());

    auto keep_deadline = [&](const ImagePair& loaded) {
        if (loaded.expire < 0) return true;
        if (!hash->ttls) {
            hash->ttls = new (std::nothrow) HashFieldTtl;
            if (!hash->ttls) return false;
        }
        return hash->ttls->set(loaded.field, loaded.expire);
    };
    p = begin;
    left = payload.n;
    const bool wide = longest > limit.max_value;
    if (!wide && pairs <= limit.max_entries) {
        FieldPlaces places(pairs);
        std::string text;
        if (!hash->reserve_append(static_cast<uint32_t>(pairs), encoded))
            return SnapshotHookStatus::Oom;
        while (left) {
            image_next(p, left, with_ttl, pair);  // checked by the first pass
            if (image_lapsed(pair, now_ms)) continue;
            const HashSetKind put = hash_put(hash_ref, limit, places, text, pair.field, pair.value);
            if (put == HashSetKind::Oom || !keep_deadline(pair)) return SnapshotHookStatus::Oom;
        }
    } else {
        auto fields = std::make_unique<HashFieldMap>(initial_hash_state(FlatStore::hash_key(key)));
        if (!fields->initialize(static_cast<uint32_t>(pairs))) return SnapshotHookStatus::Oom;
        uint64_t logical = 0;
        while (left) {
            image_next(p, left, with_ttl, pair);  // checked by the first pass
            if (image_lapsed(pair, now_ms)) continue;
            const HashFieldMap::SetResult set = fields->set(pair.field, pair.value);
            if (set.kind == HashFieldMap::SetKind::Oom || !keep_deadline(pair))
                return SnapshotHookStatus::Oom;
            logical += set.kind == HashFieldMap::SetKind::Inserted
                           ? static_cast<uint64_t>(pair.field.n) + pair.value.n
                           : static_cast<uint64_t>(pair.value.n) - set.old_value_len;
        }
        if (!wide && fields->size() <= limit.max_entries) {
            // Only an image that repeats fields comes here: it brought more pairs than a compact
            // hash may hold, but no more different fields than that. Loaded pair by pair it never
            // left the compact form, so it does not leave it here.
            std::string text;
            bool ok = true;
            fields->for_each([&](const HashFieldMap::Node& node) {
                ok = ok && encode_pair(Slice(node.field), Slice(node.value), text) &&
                     hash->append(Slice(text.data(), static_cast<uint32_t>(text.size())));
            });
            if (!ok) return SnapshotHookStatus::Oom;
            hash->compact_payload_bytes = logical;
        } else {
            const uint32_t entries = fields->size();
            hash->fields = fields.release();
            hash->promote(CollectionEncoding::Hashtable, expanded_allocation(hash_ref), entries,
                          logical);
        }
    }
    if (hash->ttls) hash->ttl_bytes = hash->ttls->allocation_bytes();
    if (hash->ttls) hash->note_deadlines();
    int64_t key_expire = expire_at_ms;
    if (skipped && !hash->entries()) {
        // Every field lapsed. A zero-field hash is not a value Redis can represent and the loaders
        // require a non-null object, so hand back one whose KEY deadline is already past: find()
        // hides it and the ordinary expire cycle collects it, with no new code path anywhere.
        key_expire = 1;
    }
    // kvobj_adopt_hash prefers the one-allocation embedded form for a small hash -- and that form
    // DELETES the HashVal, taking the field-TTL table with it (a silent TTL loss through COPY,
    // RENAME and RESTORE until it was caught). A hash carrying deadlines is external by definition.
    HashVal* value = hash.get();
    result = hash->ttls ? kvobj_new_hash(key, value, key_expire)
                        : kvobj_adopt_hash(key, value, key_expire);
    if (!result) return SnapshotHookStatus::Oom;
    hash.release();
    return SnapshotHookStatus::Ok;
} catch (const std::bad_alloc&) {
    result = nullptr;
    return SnapshotHookStatus::Oom;
} catch (const std::length_error&) {
    result = nullptr;
    return SnapshotHookStatus::Oom;
}

}  // namespace

bool HashFieldTable::Buckets::continue_change(KvObj* object) {
    CollectionRef hash(object);
    if (!object->is_type(Type::Hash) || hash.encoding() == CollectionEncoding::Compact)
        return false;
    const bool more = hash_fields(hash)->continue_change();
    hash.external_as<HashVal>()->note_expanded_allocation(expanded_allocation(hash));
    return more;
}

// A field deadline enables allocation-free active expiry. Detach before
// installing the first deadline, and before starting a multi-field delete.
bool hash_prepare_erase(KvObj* object, Op& op) {
    CollectionRef hash(object);
    if (hash.encoding() == CollectionEncoding::Compact) return true;
    auto* fields = hash_fields(hash);
    if (!fields->changed() && fields->private_table()) return true;
    const bool ok = fields->make_private();
    hash.external_as<HashVal>()->note_expanded_allocation(expanded_allocation(hash));
    if (!ok) reply_err(op.sink(), "ERR out of memory");
    return ok;
}

// Only an expanded, TTL-table-free value is shareable. A null result
// requests the original image path, including its representation policy.
bool hash_exec_clone(Shard& shard, KvObj* visible, KvObj*& clone) try {
    CollectionRef hash(visible);
    if (hash.encoding() == CollectionEncoding::Compact) return true;
    auto* source = hash.external_as<HashVal>();
    if (source->ttls) return true;
    auto* fields = source->fields;
    if (fields->changed()) {
        if (!fields->private_table() || shard.store().snapshot_active() ||
            shard.store().read_local_enabled() ||
            shard.store().find_resident(FlatStore::hash_key(visible->key()), visible->key()) !=
                visible)
            return true;
        ObjectSizeTracker tracker(shard.store(), visible);
        const bool ok = fields->make_private();
        source->note_expanded_allocation(expanded_allocation(hash));
        if (!ok) return false;
    }
    auto next = std::make_unique<HashVal>();
    static_cast<CompactValue&>(*next) = *source;
    next->random_state = source->random_state;
    next->fields = new HashFieldMap(*fields);
    clone = kvobj_new_hash(visible->key(), next.get(), visible->expire_at_ms(),
                           visible->has_ttl_slot());
    if (!clone) return false;
    next.release();
    clone->set_eviction_meta(visible->eviction_meta());
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

// ---- the field-TTL seam (see t_hash_ttl.h) ----------------------------------------------------
// The field-TTL lane needs exactly these five things from the hash lane, and nothing else; keeping
// the surface this small is what lets the two representations stay private to this file.

HashFieldTtl** hash_ttl_slot(KvObj* object) {
    if (static_cast<Enc>(object->enc) == Enc::Compact) return nullptr;  // embedded: no HashVal
    return &static_cast<HashVal*>(object->external_ptr())->ttls;
}

void hash_ttl_note_bytes(KvObj* object) {
    if (static_cast<Enc>(object->enc) == Enc::Compact) return;
    HashVal* value = static_cast<HashVal*>(object->external_ptr());
    value->ttl_bytes = value->ttls ? value->ttls->allocation_bytes() : 0;
    if (value->ttls) value->note_deadlines();
}

bool hash_ttl_field_exists(const KvObj* object, Slice field) {
    Slice ignored;
    return hash_get(as_hash(const_cast<KvObj*>(object)), field, ignored);
}

bool hash_ttl_field_erase(KvObj* object, Slice field) {
    CollectionRef hash = as_hash(object);
    return hash_erase(hash, field);
}

uint32_t hash_ttl_field_count(const KvObj* object) {
    return as_hash(const_cast<KvObj*>(object)).entries();
}

bool hash_ttl_externalize(Shard& shard, Op& op, KvObj*& object, bool notify) {
    return notify ? externalize_hash<true>(shard, op, object)
                  : externalize_hash<false>(shard, op, object);
}

SnapshotTypeHooks hash_snapshot_hooks() {
    return {hash_snapshot_begin, hash_snapshot_read, hash_snapshot_load};
}

CommandTable hash_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }
CommandTable hash_command_table_read_local() {
    return {kReadLocalTable, sizeof(kReadLocalTable) / sizeof(kReadLocalTable[0])};
}

// SORT's `BY h_*->f` / `GET h_*->f` read a field on a key the command was NOT routed on, so it may
// not go through hash_lookup(): that path reaps lapsed fields and, when the last one goes, erases
// and records the deletion under op.key() -- which here names the sorted key, not the hash. This
// is the same field read HGET performs with every write-side effect removed; the caller filters
// lapsed fields with hash_ttl_field_lapsed() instead of reaping them.
bool hash_field_value_ro(const KvObj* object, Slice field, Slice& value) {
    if (!object || !object->is_type(Type::Hash)) return false;
    return hash_get(CollectionRef(const_cast<KvObj*>(object)), field, value);
}

// Borrow fields without touching the hash, including its random state and TTL min cache.
// count==0 visits every field; otherwise this is HSCAN's existing physical cursor walk.
__attribute__((cold, noinline)) uint64_t hash_read_visit(const KvObj* object, uint64_t cursor,
                                                         uint64_t count, void* context,
                                                         void (*visit)(void*, Slice, Slice)) {
    CollectionRef hash = as_hash(const_cast<KvObj*>(object));
    if (hash.encoding() == CollectionEncoding::Compact) {
        // Like Redis's listpack scan, a compact immutable predecessor is one
        // page. A positional cursor cannot survive promotion to a hash table.
        compact_for_each(hash,
                         [&](const PairView& pair) { visit(context, pair.field, pair.value); });
        return 0;
    }
    if (!count) {
        hash_fields(hash)->for_each([&](const HashFieldMap::Node& node) {
            visit(context, Slice(node.field.data(), static_cast<uint32_t>(node.field.size())),
                  Slice(node.value.data(), static_cast<uint32_t>(node.value.size())));
        });
        return 0;
    }
    uint64_t sampled = 0, homes = 0;
    const uint64_t limit = scan_home_limit(count);
    do {
        cursor = hash_fields(hash)->scan(cursor, homes, [&](const HashFieldMap::Node& node) {
            ++sampled;
            visit(context, Slice(node.field.data(), static_cast<uint32_t>(node.field.size())),
                  Slice(node.value.data(), static_cast<uint32_t>(node.value.size())));
        });
    } while (cursor && sampled < count && homes < limit);
    return cursor;
}

// The readers above for a hash that must be read as it stands (see HashReplyView). The arguments
// were checked by the reader that came here; they are read again, and cannot fail a second time.
bool hash_view_reply(Op& op, KvObj* object, HashReplyView& view) try {
    const char* name = op.spec->name;
    if (std::strcmp(name, "HGET") == 0) {
        hget_reply(op, object, view);
    } else if (std::strcmp(name, "HMGET") == 0) {
        hmget_reply(op, object, view);
    } else if (std::strcmp(name, "HLEN") == 0) {
        hlen_reply(op, object, view);
    } else if (std::strcmp(name, "HEXISTS") == 0) {
        hexists_reply(op, object, view);
    } else if (std::strcmp(name, "HSTRLEN") == 0) {
        hstrlen_reply(op, object, view);
    } else if (std::strcmp(name, "HSCAN") == 0) {
        uint64_t cursor = 0;
        if (!command_parse_scan_cursor(op.arg(2), cursor))
            reply_err(op.sink(), "ERR invalid cursor");
        else
            hscan_reply(op, object, cursor, view);
    } else if (std::strcmp(name, "HRANDFIELD") == 0) {
        int64_t signed_count = 0;
        bool with_values = false;
        if (parse_hrandfield(op, signed_count, with_values))
            hrandfield_reply(op, object, signed_count, with_values, view);
    } else if (std::strcmp(name, "HGETALL") == 0) {
        getall_reply(op, object, GetAllMode::Both, view);
    } else if (std::strcmp(name, "HKEYS") == 0) {
        getall_reply(op, object, GetAllMode::Fields, view);
    } else if (std::strcmp(name, "HVALS") == 0) {
        getall_reply(op, object, GetAllMode::Values, view);
    } else {
        return false;
    }
    return true;
} catch (const std::bad_alloc&) {
    // The list of hidden rows could not be had; nothing of the reply stands.
    op.clear_reply();
    reply_err(op.sink(), "ERR out of memory");
    return true;
}

}  // namespace tomo
