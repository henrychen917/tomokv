// t_set.cc — single-key Redis-compatible SET-family commands.
//
// Small integer sets keep sorted 2/4/8-byte signed values in Compact. Small mixed sets keep raw
// members in Compact. Both promote to the open-addressed SetMemberTable; a large counted SPOP
// rebuilds its survivors under the current encoding limits. Objects and PRNG state are worker-local;
// no synchronization is
// needed on a shard-owned value.
#include "command.h"
#include "collection_edit.h"
#include "collection_scan.h"
#include <memory>
#include "notify.h"
#include "xshard.h"
#include "../core/round.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "../store/kvobj.h"

#include <algorithm>
#include <array>
#include <functional>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace tomo {

void reply_maxmemory_oom(Op& op);

// ---- SetMemberTable --------------------------------------------------------------------------

struct SetMemberTable::ScanRows {
    // The slot is a shortcut only. After a change the dense row still names
    // the member in the pinned version. An overlay always uses its own names.
    struct Id { uint32_t row, slot; };
    std::shared_ptr<SetMemberTable> table;
    std::shared_ptr<PinnedRows<std::string>::Version> version;
    Table::Scan index;

    explicit ScanRows(SetVal& set) : table(set.pin_table()), version(table->pin()),
        index((table->over_ ? table->over_->base : table)->table_.pin_scan()) {}

    const Table* live_table() const {
        return !table->over_ && !version->has_saved() && index.current(table->table_)
                   ? &table->table_ : nullptr;
    }
    PinnedRow live_row(Id id) const {
        return {Slice(table->table_[id.slot].value()), {}, 0};
    }
    PinnedRow row(Id id) const {
        const auto i = id.row;
        // A pinned overlay cannot join, and its base cannot move. It names slots directly.
        if (table->over_) return {table->value_at(i), {}, 0};
        const auto* saved = version->lookup(i);
        return {saved ? Slice(*saved) : table->value_at(table->slot_for_dense(i)), {}, 0};
    }
    template <class Fn>
    uint64_t scan_rows(uint64_t cursor, Fn visit, uint64_t& homes, uint64_t& probes) const {
        const auto* over = table->over_.get();
        if (over)
            for (uint32_t i = 0; i < over->extra.size(); ++i)
                if (!((cursor ^ mix64(over->extra[i].hash)) & index.mask()))
                    visit(kExtra | i, kExtra | i);
        return index.step(cursor, [&](uintptr_t i, uint32_t name) {
            if (!over) visit(i, name);
            else if (!over->hides(name)) visit(name, name);
        }, homes, probes);
    }
};

void SetMemberTable::swap(SetMemberTable& other) noexcept {
    over_.swap(other.over_);
    std::swap(table_, other.table_);
    std::swap(dense_, other.dense_);
    std::swap(versions_, other.versions_);
    std::swap(string_bytes_, other.string_bytes_);
    std::swap(shared_, other.shared_);
}

bool SetMemberTable::Members::continue_change(KvObj* object) {
    CollectionRef set(object);
    if (!object->is_type(Type::Set) || set.encoding() != CollectionEncoding::Hashtable)
        return false;
    auto& value = *set.external_as<SetVal>();
    auto& table = value.members();
    // An overlay names slots of its base, which therefore stays as it is.
    if (table.over_ || table.shared_) return false;
    table.table_.nudge(table.moved());
    value.note_expanded_allocation(table.allocation_bytes());
    return table.changing();
}

uint32_t SetMemberTable::Overlay::find(Slice value, uint64_t hash) const {
    for (uint32_t i = 0; i < extra.size(); ++i)
        if (extra[i].hash == hash && Slice(extra[i].text) == value) return kExtra | i;
    const uint32_t slot = base->find(value, hash);
    return slot != npos && hides(slot) ? npos : slot;
}
// The name of the member at a position.
uint32_t SetMemberTable::Overlay::at(uint32_t position) const {
    const auto it = std::lower_bound(placed.begin(), placed.end(), position,
                                     [](const auto& row, uint32_t p) { return row.first < p; });
    return it != placed.end() && it->first == position ? it->second : base->dense_[position];
}
// Takes a member at a position into the list if the base has another one there, or none.
void SetMemberTable::Overlay::place(uint32_t position, uint32_t name) {
    if (is_extra(name)) extra[name ^ kExtra].position = position;
    const auto it = std::lower_bound(placed.begin(), placed.end(), position,
                                     [](const auto& row, uint32_t p) { return row.first < p; });
    const bool there = it != placed.end() && it->first == position;
    if (position < base->size() && base->dense_[position] == name) {
        if (there) placed.erase(it);
    } else if (there) {
        it->second = name;
    } else {
        placed.insert(it, {position, name});
    }
}
void SetMemberTable::Overlay::add(Slice value, uint64_t hash) {
    const uint32_t position = size(), slot = base->find(value, hash);
    if (slot != npos) {  // it had left
        hidden.erase(std::lower_bound(hidden.begin(), hidden.end(), slot));
        place(position, slot);
    } else {
        extra.push_back({std::string(value.p, value.n), hash, position});
        place(position, kExtra | static_cast<uint32_t>(extra.size() - 1));
    }
}
// The member at the last position takes the position that falls free, as in a table of its own.
void SetMemberTable::Overlay::remove(uint32_t name) {
    const uint32_t last = size() - 1, moving = at(last);
    uint32_t position =
        is_extra(name) ? extra[name ^ kExtra].position : base->table_[name].dense_pos;
    if (!is_extra(name))
        for (const auto& row : placed)
            if (row.second == name) position = row.first;
    if (!placed.empty() && placed.back().first == last) placed.pop_back();
    if (position != last) place(position, moving);
    if (!is_extra(name)) {
        hidden.insert(std::lower_bound(hidden.begin(), hidden.end(), name), name);
        return;
    }
    const uint32_t number = name ^ kExtra, end = static_cast<uint32_t>(extra.size() - 1);
    if (number != end) {  // the last one takes the number
        extra[number] = std::move(extra[end]);
        extra.pop_back();
        place(extra[number].position, name);
    } else {
        extra.pop_back();
    }
}

uint32_t SetMemberTable::find(Slice value, uint64_t hash) const {
    if (over_) return over_->find(value, hash);
    const uint64_t home = mix64(hash);
    return table_.find(home, [&](const Slot& slot) {
        return slot.value().size() == value.n &&
               (value.n == 0 || std::memcmp(slot.value().data(), value.p, value.n) == 0);
    });
}

bool SetMemberTable::Growth::prepare(const SetMemberTable& table, uint64_t more) {
    before = after = table.allocation_bytes();
    if (!table.table_.prepare(more, slots)) return false;
    // A place for every member that the table takes. Without memory for a larger one it can take more
    // than its limit.
    const uint64_t members =
        slots ? table_rule::limit(slots.table.cap) : uint64_t(table.table_.size()) + more;
    if (!table.dense_.prepare(members, positions)) return false;
    after += slots.table.bytes() - slots.frees + positions.adds;
    return true;
}

void SetMemberTable::install(Growth& growth) {
    dense_.install(growth.positions);
    table_.install(growth.slots, moved());
}

bool SetMemberTable::reserve(uint32_t entries) {
    if (entries <= size()) return true;
    Growth growth;
    if (!growth.prepare(*this, entries - size())) return false;
    install(growth);
    return true;
}

SetMemberTable::InsertResult SetMemberTable::insert(Slice value, uint64_t hash) {
    if (find(value, hash) != npos) return InsertResult::Exists;

    std::string copy;
    try {
        if (value.n) copy.assign(value.p, value.n);
    } catch (const std::bad_alloc&) {
        return InsertResult::Oom;
    }
    if (table_.full()) {
        Growth growth;
        if (!growth.prepare(*this, 1)) return InsertResult::Oom;
        install(growth);
    }
    insert_reserved(std::move(copy), hash);
    return InsertResult::Inserted;
}

// The member is not there and the room for it is. Nothing here can fail.
void SetMemberTable::insert_reserved(std::string&& value, uint64_t hash) {
    const uint64_t home = mix64(hash);
    const uint32_t name = table_.take(home, moved());
    Slot& slot = table_[name];
    string_bytes_ += string_heap_bytes(value);
    new (slot.text) std::string(std::move(value));
    slot.hash = home;
    slot.dense_pos = table_.size() - 1;
    slot.state = Live;
    dense_[slot.dense_pos] = name;
}

bool SetMemberTable::erase_at(uint32_t name, uint32_t& erased_bytes) {
    if (over_ || !table_.live_at(name)) return false;
    Slot& slot = table_[name];
    // The member at the last position takes the position that falls free.
    const uint32_t position = slot.dense_pos, last = table_.size() - 1;
    const uint32_t moving = dense_[last];
    versions_.preserve(position, [&] { return slot.value(); });
    if (position != last) versions_.preserve(last, [&] { return table_[moving].value(); });
    erased_bytes = static_cast<uint32_t>(slot.value().size());
    string_bytes_ -= string_heap_bytes(slot.value());
    dense_[position] = moving;
    if (position != last) table_.renumbering(moving);
    table_[moving].dense_pos = position;
    std::destroy_at(&slot.value());
    const uint32_t tables = table_.generation();
    table_.remove(name, moved());
    // A smaller table takes fewer members, and the dense index needs no more positions.
    if (__builtin_expect(table_.generation() != tables, false)) dense_.fit(table_.room());
    return true;
}

bool SetMemberTable::erase(Slice value, uint64_t hash, uint32_t& erased_bytes) {
    const uint32_t name = find(value, hash);
    return name != npos && erase_at(name, erased_bytes);
}

uint32_t SetMemberTable::random_slot(uint64_t random) const {
    return size() ? slot_for_dense(random % size()) : npos;
}

uint32_t SetMemberTable::slot_for_dense(uint32_t dense_index) const {
    if (dense_index >= size()) return npos;
    return over_ ? over_->at(dense_index) : dense_[dense_index];
}

bool SetMemberTable::live_at(uint32_t name) const {
    if (!over_) return table_.live_at(name);
    if (is_extra(name)) return (name ^ kExtra) < over_->extra.size();
    return over_->base->live_at(name) && !over_->hides(name);
}

Slice SetMemberTable::value_at(uint32_t name) const {
    if (!live_at(name)) return {};
    if (over_)
        return is_extra(name) ? Slice(over_->extra[name ^ kExtra].text)
                              : over_->base->value_at(name);
    return Slice(table_[name].value());
}

uint32_t SetMemberTable::slot_count() const {
    return over_ ? over_->base->slot_count() + static_cast<uint32_t>(over_->extra.size())
                 : table_.places();
}

Slice SetMemberTable::member_at_place(uint32_t place, bool& live) const {
    const Table& table = over_ ? over_->base->table_ : table_;
    const uint32_t name =
        place < table.places() ? table.name_of(place) : kExtra | (place - table.places());
    live = live_at(name);
    return value_at(name);
}

bool SetMemberTable::fork_member(SetVal& old, Slice member, bool add) {
    auto& source = old.members();
    const auto hash = FlatStore::hash_key(member);
    const auto name = source.find(member, hash);
    if ((name == npos) != add) return false;
    auto over =
        source.over_ ? std::make_unique<Overlay>(*source.over_) : std::make_unique<Overlay>();
    if (!over->base) {
        over->base = old.pin_table();
        over->base->shared_ = true;
    }
    if (add)
        over->add(member, hash);
    else
        over->remove(name);
    // A base that has no room for the added members needs its next table before the candidate is
    // admitted. Joining them to it later cannot fail.
    if (!over->extra.empty() && over->base->table_.full(over->extra.size())) {
        over->growth = std::make_unique<Growth>();
        if (!over->growth->prepare(*over->base, over->extra.size())) return false;
    }
    over_ = std::move(over);
    return true;
}

// Joins the differences to the base if this version alone has both: true when no other version
// stands in the way of a write. Nothing here can fail.
bool SetVal::join() {
    auto& src = members();
    const bool shared = pinned && pinned.use_count() > 1;
    if (!src.over_) return !shared || !src.shared_;
    if (shared || src.over_->base.use_count() != 1) return false;
    const auto over = std::move(src.over_);
    auto& base = *over->base;
    // A slot gets another name when the table changes, but a member keeps its position. The added
    // members go behind all others, and then the hidden ones leave from the last to the first, so
    // that none of those still to go is the one that fills a gap.
    auto& leaving = over->hidden;
    for (uint32_t& slot : leaving) slot = base.table_[slot].dense_pos;
    std::sort(leaving.begin(), leaving.end(), std::greater<>());
    if (over->growth) base.install(*over->growth);
    for (auto& member : over->extra) base.insert_reserved(std::move(member.text), member.hash);
    uint32_t bytes;
    for (const uint32_t position : leaving)
        if (!base.erase_at(base.dense_[position], bytes)) std::abort();
    src = std::move(base);
    src.shared_ = false;
    note_expanded_allocation(members().allocation_bytes());
    return true;
}

// A plain write needs a table of its own. On overlap with a parked version
// detach the writer, preserving the old dense order for its reader.
bool SetVal::writable() try {
    if (join()) return true;
    auto& src = members();
    {
        SetMemberTable copy;
        if (!copy.reserve(src.size())) return false;
        for (uint32_t i = 0; i < src.size(); ++i) {
            const auto text = src.value_at(src.slot_for_dense(i));
            copy.insert_reserved(std::string(text.p, text.n), FlatStore::hash_key(text));
        }
        pinned.reset();
        table = std::move(copy);
    }
    note_expanded_allocation(members().allocation_bytes());
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

// Prepare only missing members. Neither a failed allocation nor a quota
// refusal may leave a larger table or a partial insertion.
struct SetBatch {
    static bool add(Shard& shard, Op& op, KvObj* object, uint32_t& added) {
        auto& set = *CollectionRef(object).external_as<SetVal>();
        auto& table = set.members();
        struct Member {
            uint64_t hash;
            std::string value;
        };
        std::vector<Member> pending;
        std::unordered_set<std::string_view> seen;
        uint64_t strings = 0;
        for (uint32_t i = 2; i < op.argc(); ++i) {
            const auto member = op.arg(i);
            const auto hash = FlatStore::hash_key(member);
            if (table.find(member, hash) != SetMemberTable::npos) continue;
            if (op.argc() == 4 && i == 3 && op.arg(2) == member) continue;
            if (op.argc() > 4 && !seen.emplace(member.p, member.n).second) continue;
            pending.push_back({hash, std::string(member.p, member.n)});
            strings += string_heap_bytes(pending.back().value);
        }
        if (pending.empty()) return true;
        SetMemberTable::Growth growth;
        if (!growth.prepare(table, pending.size())) throw std::bad_alloc();
        if (!shard.store().admit_collection_resize(object, growth.before, growth.after + strings)) {
            reply_maxmemory_oom(op);
            return false;
        }

        // The room for every member is there: nothing below can fail.
        table.install(growth);
        for (auto& [hash, value] : pending) {
            const uint32_t length = value.size();
            table.insert_reserved(std::move(value), hash);
            set.note_expanded_insert(length, table.allocation_bytes());
            set.max_member_bytes = std::max(set.max_member_bytes, length);
        }
        added = pending.size();
        return true;
    }
};

namespace {

enum class AddResult : uint8_t { Added, Exists, Oom };

bool parse_i64_strict(Slice s, int64_t& out) {
    if (s.n == 0 || s.n >= 32) return false;
    uint32_t pos = 0;
    bool negative = false;
    if (s.p[0] == '-') {
        negative = true;
        if (++pos == s.n) return false;
    }
    if (s.n - pos == 1 && s.p[pos] == '0') {
        out = 0;
        return !negative;
    }
    if (s.p[pos] < '1' || s.p[pos] > '9') return false;
    uint64_t value = 0;
    const uint64_t limit = negative ? (uint64_t{1} << 63) : static_cast<uint64_t>(INT64_MAX);
    for (; pos < s.n; pos++) {
        const char ch = s.p[pos];
        if (ch < '0' || ch > '9') return false;
        const uint32_t digit = static_cast<uint32_t>(ch - '0');
        if (value > (limit - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = negative ? (value == (uint64_t{1} << 63) ? INT64_MIN : -static_cast<int64_t>(value))
                   : static_cast<int64_t>(value);
    return true;
}

void reply_not_integer(Op& op) {
    reply_err(op.sink(), "ERR value is not an integer or out of range");
}

uint64_t random64() {
    static thread_local uint64_t state = 0;
    if (state == 0) {
        const uint64_t ticks =
            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        state = mix64(ticks ^ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&state)));
        if (state == 0) state = 0x9e3779b97f4a7c15ULL;
    }
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545f4914f6cdd1dULL;
}

uint64_t random_below(uint64_t bound) {
    if (bound <= 1) return 0;
    const uint64_t threshold = (uint64_t{0} - bound) % bound;
    uint64_t value;
    do {
        value = random64();
    } while (value < threshold);
    return value % bound;
}

uint8_t width_for(int64_t value) {
    if (value >= INT16_MIN && value <= INT16_MAX) return 2;
    if (value >= INT32_MIN && value <= INT32_MAX) return 4;
    return 8;
}

void encode_integer(char* dst, uint8_t width, int64_t value) {
    if (width == 2) {
        const int16_t v = static_cast<int16_t>(value);
        std::memcpy(dst, &v, sizeof(v));
    } else if (width == 4) {
        const int32_t v = static_cast<int32_t>(value);
        std::memcpy(dst, &v, sizeof(v));
    } else {
        std::memcpy(dst, &value, sizeof(value));
    }
}

SetSmallEncoding set_small_encoding(const CollectionRef& set) {
    return set.is_embedded() ? static_cast<SetSmallEncoding>((set.aux0() >> 40) & 0xff)
                             : set.external_as<SetVal>()->small_encoding;
}

void set_small_encoding(CollectionRef& set, SetSmallEncoding encoding) {
    if (set.is_embedded())
        set.set_aux0((set.aux0() & ~(uint64_t{0xff} << 40)) |
                     (static_cast<uint64_t>(encoding) << 40));
    else
        set.external_as<SetVal>()->small_encoding = encoding;
}

uint8_t set_int_width(const CollectionRef& set) {
    return set.is_embedded() ? static_cast<uint8_t>((set.aux0() >> 32) & 0xff)
                             : set.external_as<SetVal>()->int_width;
}

void set_int_width(CollectionRef& set, uint8_t width) {
    if (set.is_embedded())
        set.set_aux0((set.aux0() & ~(uint64_t{0xff} << 32)) | (static_cast<uint64_t>(width) << 32));
    else
        set.external_as<SetVal>()->int_width = width;
}

uint32_t set_max_member_bytes(const CollectionRef& set) {
    return set.is_embedded() ? static_cast<uint32_t>(set.aux0())
                             : set.external_as<SetVal>()->max_member_bytes;
}

void set_max_member_bytes(CollectionRef& set, uint32_t bytes) {
    if (set.is_embedded())
        set.set_aux0((set.aux0() & ~uint64_t{UINT32_MAX}) | bytes);
    else
        set.external_as<SetVal>()->max_member_bytes = bytes;
}

bool integer_at(const CollectionRef& set, uint32_t index, int64_t& out) {
    const uint8_t width = set_int_width(set);
    const uint32_t span = static_cast<uint32_t>(width) + 1;  // one-byte ULEB length
    Compact::Entry entry;
    if (!set.compact().at_known_offset(index * span, index, entry) || entry.value.n != width)
        return false;
    if (width == 2) {
        int16_t value;
        std::memcpy(&value, entry.value.p, sizeof(value));
        out = value;
    } else if (width == 4) {
        int32_t value;
        std::memcpy(&value, entry.value.p, sizeof(value));
        out = value;
    } else {
        std::memcpy(&out, entry.value.p, sizeof(out));
    }
    return true;
}

bool integer_search(const CollectionRef& set, int64_t wanted, uint32_t& position) {
    uint32_t lo = 0, hi = set.entries();
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        int64_t value = 0;
        if (!integer_at(set, mid, value)) return false;
        if (value < wanted)
            lo = mid + 1;
        else
            hi = mid;
    }
    position = lo;
    if (lo == set.entries()) return false;
    int64_t value = 0;
    return integer_at(set, lo, value) && value == wanted;
}

uint32_t integer_text_length(int64_t value) {
    char text[24];
    return i64_to_dec(text, value);
}

bool insert_integer_compact(CollectionRef& set, int64_t value, uint32_t position) {
    const uint8_t current_width = set_int_width(set);
    const uint8_t needed_width = std::max(current_width, width_for(value));
    if (needed_width == current_width) {
        char bytes[8];
        encode_integer(bytes, current_width, value);
        return set.insert(position * (static_cast<uint32_t>(current_width) + 1),
                          Slice(bytes, current_width));
    }

    // Width upgrades rebuild once, just like Redis intset's 16->32->64 promotion. The new Compact
    // is complete before it replaces the old one, so OOM leaves the set unchanged.
    Compact replacement;
    const uint32_t old_entries = set.entries();
    for (uint32_t out_index = 0, old_index = 0; out_index <= old_entries; out_index++) {
        int64_t current = value;
        if (out_index != position) {
            if (!integer_at(set, old_index++, current)) return false;
        }
        char bytes[8];
        encode_integer(bytes, needed_width, current);
        if (!replacement.append(Slice(bytes, needed_width))) return false;
    }
    set.replace_compact(std::move(replacement));
    set_int_width(set, needed_width);
    return true;
}

bool generic_find(const CollectionRef& set, Slice member, uint32_t& position,
                  Compact::Entry* found = nullptr) {
    uint32_t i = 0;
    for (const Compact::Entry& entry : set.compact()) {
        if (entry.value == member) {
            position = i;
            if (found) *found = entry;
            return true;
        }
        i++;
    }
    return false;
}

bool convert_integer_to_generic_with(CollectionRef& set, Slice incoming) {
    Compact replacement;
    for (uint32_t i = 0; i < set.entries(); i++) {
        int64_t value = 0;
        if (!integer_at(set, i, value)) return false;
        char text[24];
        const uint32_t len = i64_to_dec(text, value);
        if (!replacement.append(Slice(text, len))) return false;
    }
    if (!replacement.append(incoming)) return false;
    if (!set.replace_compact(std::move(replacement))) return false;
    set_small_encoding(set, SetSmallEncoding::Generic);
    return true;
}

bool promote_to_table(CollectionRef& set, uint32_t reserve_entries) {
    SetMemberTable replacement;
    if (!replacement.reserve(reserve_entries)) return false;
    uint64_t logical_payload = 0;

    if (set_small_encoding(set) == SetSmallEncoding::Integer) {
        for (uint32_t i = 0; i < set.entries(); i++) {
            int64_t value = 0;
            if (!integer_at(set, i, value)) return false;
            char text[24];
            const uint32_t len = i64_to_dec(text, value);
            const Slice member(text, len);
            if (replacement.insert(member, FlatStore::hash_key(member)) !=
                SetMemberTable::InsertResult::Inserted)
                return false;
            logical_payload += len;
        }
    } else {
        for (auto entry : set.compact()) {
            if (replacement.insert(entry.value, FlatStore::hash_key(entry.value)) !=
                SetMemberTable::InsertResult::Inserted)
                return false;
            logical_payload += entry.value.n;
        }
    }
    SetVal* external = set.external_as<SetVal>();
    external->members() = std::move(replacement);
    external->finish_table_promotion(logical_payload);
    return true;
}

AddResult add_to_table(CollectionRef& set, Slice member) {
    SetVal* external = set.external_as<SetVal>();
    const SetMemberTable::InsertResult result =
        external->members().insert(member, FlatStore::hash_key(member));
    if (result == SetMemberTable::InsertResult::Oom) return AddResult::Oom;
    if (result == SetMemberTable::InsertResult::Exists) return AddResult::Exists;
    external->note_expanded_insert(member.n, external->members().allocation_bytes());
    set_max_member_bytes(set, std::max(set_max_member_bytes(set), member.n));
    return AddResult::Added;
}

AddResult add_member(CollectionRef& set, Slice member, const CompactLimit& limit,
                     uint32_t intset_max_entries) {
    if (set.encoding() == CollectionEncoding::Hashtable) return add_to_table(set, member);
    if (set.entries() == std::numeric_limits<uint32_t>::max()) return AddResult::Oom;

    if (set_small_encoding(set) == SetSmallEncoding::Integer) {
        int64_t integer = 0;
        if (parse_i64_strict(member, integer)) {
            uint32_t position = 0;
            if (integer_search(set, integer, position)) return AddResult::Exists;
            const uint32_t resulting = set.entries() + 1;
            if (resulting > intset_max_entries) {
                if (!promote_to_table(set, resulting)) return AddResult::Oom;
                return add_to_table(set, member);
            }
            if (!insert_integer_compact(set, integer, position)) return AddResult::Oom;
            set_max_member_bytes(set,
                                 std::max(set_max_member_bytes(set), integer_text_length(integer)));
            return AddResult::Added;
        }

        const uint32_t resulting = set.entries() + 1;
        // SREM does not shrink the cached maximum. Redis checks the remaining
        // intset extrema when converting to text, so a removed wide integer must
        // not force a hashtable under a subsequently lowered value limit.
        uint32_t incoming_max = member.n;
        if (set.entries()) {
            int64_t first = 0, last = 0;
            if (!integer_at(set, 0, first) || !integer_at(set, set.entries() - 1, last))
                return AddResult::Oom;
            incoming_max = std::max(
                incoming_max, std::max(integer_text_length(first), integer_text_length(last)));
        }
        if (set.compact_fits(limit, resulting, incoming_max)) {
            if (!convert_integer_to_generic_with(set, member)) return AddResult::Oom;
            set_max_member_bytes(set, incoming_max);
            return AddResult::Added;
        }
        if (!promote_to_table(set, resulting)) return AddResult::Oom;
        return add_to_table(set, member);
    }

    uint32_t position = 0;
    if (generic_find(set, member, position)) return AddResult::Exists;
    const uint32_t resulting = set.entries() + 1;
    if (!set.compact_fits(limit, resulting, member.n)) {
        if (!promote_to_table(set, resulting)) return AddResult::Oom;
        return add_to_table(set, member);
    }
    if (!set.append(member)) return AddResult::Oom;
    set_max_member_bytes(set, std::max(set_max_member_bytes(set), member.n));
    return AddResult::Added;
}

bool contains_member(const CollectionRef& set, Slice member) {
    if (set.encoding() == CollectionEncoding::Hashtable)
        return set.external_as<SetVal>()->members().find(member, FlatStore::hash_key(member)) !=
               SetMemberTable::npos;
    if (set_small_encoding(set) == SetSmallEncoding::Generic) {
        uint32_t position = 0;
        return generic_find(set, member, position);
    }
    int64_t integer = 0;
    if (!parse_i64_strict(member, integer)) return false;
    uint32_t position = 0;
    return integer_search(set, integer, position);
}

bool remove_member(CollectionRef& set, Slice member) {
    if (set.encoding() == CollectionEncoding::Hashtable) {
        SetVal* external = set.external_as<SetVal>();
        uint32_t erased_bytes = 0;
        if (!external->members().erase(member, FlatStore::hash_key(member), erased_bytes))
            return false;
        external->note_expanded_delete(erased_bytes, external->members().allocation_bytes());
        return true;
    }

    if (set_small_encoding(set) == SetSmallEncoding::Integer) {
        int64_t integer = 0;
        if (!parse_i64_strict(member, integer)) return false;
        uint32_t position = 0;
        if (!integer_search(set, integer, position)) return false;
        Compact::Entry entry;
        const uint32_t offset = position * (static_cast<uint32_t>(set_int_width(set)) + 1);
        return set.compact().at_offset(offset, entry) && set.erase(entry);
    }

    uint32_t position = 0;
    Compact::Entry entry;
    if (!generic_find(set, member, position, &entry)) return false;
    if (!set.erase(entry)) return false;
    return true;
}

template <typename Fn>
bool with_member_at(const CollectionRef& set, uint32_t index, Fn&& fn) {
    if (set.encoding() == CollectionEncoding::Hashtable) {
        const SetMemberTable& table = set.external_as<SetVal>()->members();
        const uint32_t slot = table.slot_for_dense(index);
        if (slot == SetMemberTable::npos) return false;
        fn(table.value_at(slot));
        return true;
    }
    if (set_small_encoding(set) == SetSmallEncoding::Generic) {
        Compact::Entry entry;
        if (!set.compact().at(index, entry)) return false;
        fn(entry.value);
        return true;
    }
    int64_t integer = 0;
    if (!integer_at(set, index, integer)) return false;
    char text[24];
    const uint32_t len = i64_to_dec(text, integer);
    fn(Slice(text, len));
    return true;
}

template <typename Fn>
void for_each_member(const CollectionRef& set, Fn&& fn) {
    if (set.encoding() == CollectionEncoding::Hashtable) {
        set.external_as<SetVal>()->members().for_each(fn);
        return;
    }
    if (set_small_encoding(set) == SetSmallEncoding::Generic) {
        for (auto entry : set.compact()) fn(entry.value);
        return;
    }
    for (uint32_t i = 0; i < set.entries(); i++) {
        int64_t integer = 0;
        if (!integer_at(set, i, integer)) continue;
        char text[24];
        const uint32_t len = i64_to_dec(text, integer);
        fn(Slice(text, len));
    }
}

void reply_scan(Op& op, uint64_t cursor, const std::vector<uint32_t>& slots,
                const SetMemberTable& table) {
    scan_header(op, cursor, slots.size());
    for (uint32_t slot : slots) reply_bulk(op.sink(), table.value_at(slot));
}

void reply_empty_scan(Op& op) {
    reply_array_header(op.sink(), 2);
    reply_bulk(op.sink(), Slice("0", 1));
    reply_array_header(op.sink(), 0);
}

CollectionRef as_set(KvObj* object) { return CollectionRef(object); }

template <bool kNotify>
bool externalize_set(Shard& shard, Op& op, KvObj*& object) {
    CollectionRef source(object);
    if (!source.is_embedded()) return true;
    auto* value = new (std::nothrow) SetVal;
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
    value->small_encoding = set_small_encoding(source);
    value->int_width = set_int_width(source);
    value->max_member_bytes = set_max_member_bytes(source);
    KvObj* replacement = kvobj_new_set(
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

bool stays_embedded(Shard& shard, Op& op, CollectionRef set, uint64_t& peak) {
    const CompactLimit& limit = shard.type_limits().set;
    const uint32_t intset_max_entries = shard.type_limits().set_intset_max_entries;
    const uint32_t hint = op.argc() - 2;
    uint32_t incoming_max = set_max_member_bytes(set);
    bool generic = set_small_encoding(set) == SetSmallEncoding::Generic;
    uint8_t width = set_int_width(set);
    uint64_t transient_integer_encoded = set.compact().encoded_bytes();
    uint32_t integer_prefix = 0;
    bool conversion_seen = generic;
    for (uint32_t i = 2; i < op.argc(); i++) {
        incoming_max = std::max(incoming_max, op.arg(i).n);
        int64_t integer = 0;
        if (!parse_i64_strict(op.arg(i), integer)) {
            generic = true;
            conversion_seen = true;
        } else {
            width = std::max(width, width_for(integer));
            if (!conversion_seen) {
                integer_prefix++;
                transient_integer_encoded =
                    std::max(transient_integer_encoded,
                             static_cast<uint64_t>(set.entries() + integer_prefix) * (width + 1));
            }
        }
    }

    uint64_t projected_encoded = 0;
    if (!generic) {
        projected_encoded = static_cast<uint64_t>(set.entries() + hint) * (width + 1);
    } else {
        if (set_small_encoding(set) == SetSmallEncoding::Generic) {
            projected_encoded = set.compact().encoded_bytes();
        } else {
            for (uint32_t i = 0; i < set.entries(); i++) {
                int64_t integer = 0;
                if (!integer_at(set, i, integer)) return false;
                projected_encoded += Compact::entry_encoded_size(integer_text_length(integer));
            }
        }
        for (uint32_t i = 2; i < op.argc(); i++)
            projected_encoded += Compact::entry_encoded_size(op.arg(i).n);
    }
    // SADD applies arguments left-to-right.  Before the first non-integer converts an intset-like
    // compact set to text, integer arguments can temporarily need more bytes than the final generic
    // blob.  Account for that peak so the embedded form never reports OOM for an operation that the
    // external form can complete.
    peak = std::max(projected_encoded, transient_integer_encoded);
    if (peak <= kCollectionEmbedMax &&
        static_cast<uint64_t>(set.entries()) + hint <=
            (generic ? limit.max_entries : intset_max_entries) &&
        (!generic || incoming_max <= limit.max_value) &&
        (set_small_encoding(set) != SetSmallEncoding::Integer ||
         static_cast<uint64_t>(set.entries()) + integer_prefix <= intset_max_entries))
        return true;
    return false;
}

bool set_writable(Shard& shard, KvObj* object) {
    CollectionRef set(object);
    if (set.encoding() != CollectionEncoding::Hashtable) return true;
    auto& value = *set.external_as<SetVal>();
    if (!value.pinned && !value.table.has_base()) return true;
    ObjectSizeTracker tracker(shard.store(), object);
    return value.writable();
}

template <bool kNotify>
void cmd_sadd(Shard& shard, Op& op) try {
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (object) {
        auto sink = op.sink();
        if (!obj_type_check(object, Type::Set, sink)) return;
        if (!set_writable(shard, object)) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
    }

    CollectionEdit edit;
    if (object) {
        CollectionRef old(object);
        if (old.encoding() == CollectionEncoding::Hashtable) {
            if (op.argc() > 3 || shard.store().maxmemory_enabled()) {
                ObjectSizeTracker tracker(shard.store(), object);
                uint32_t added = 0;
                if (!SetBatch::add(shard, op, object, added)) return;
                if constexpr (kNotify)
                    if (added) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Sadd, op.key());
                reply_int(op.sink(), added);
                return;
            }
        } else {
            const auto& limits = shard.type_limits();
            const auto max = set_small_encoding(old) == SetSmallEncoding::Integer
                                 ? limits.set_intset_max_entries
                                 : limits.set.max_entries;
            if (op.argc() == 3 && max && contains_member(old, op.arg(2))) {
                reply_int(op.sink(), 0);
                return;
            }
            uint64_t peak;
            if (old.is_embedded() && stays_embedded(shard, op, old, peak)) {
                if (op.argc() > 3 || shard.store().read_local_enabled() ||
                    !old.embedded_bytes_fit(peak))
                    edit.stage_embedded(object, peak);
            } else {
                edit.stage<SetVal>(object, [](CollectionRef source, SetVal& next) {
                    next.small_encoding = set_small_encoding(source);
                    next.int_width = set_int_width(source);
                    next.max_member_bytes = set_max_member_bytes(source);
                });
            }
        }
    }
    SetVal* owned = object ? nullptr : new (std::nothrow) SetVal;
    if (!object && !owned) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    CollectionRef set = object ? as_set(object) : CollectionRef(owned);
    ObjectSizeTracker size_tracker(shard.store(), edit.tracked(object));

    const CompactLimit& limit = shard.type_limits().set;
    const uint32_t intset_max_entries = shard.type_limits().set_intset_max_entries;
    const uint32_t hint = op.argc() - 2;
    if (!object) {
        int64_t first_integer = 0;
        if (hint > intset_max_entries || !parse_i64_strict(op.arg(2), first_integer)) {
            owned->small_encoding = SetSmallEncoding::Generic;
            if (hint > limit.max_entries || op.arg(2).n > limit.max_value) {
                if (!owned->members().reserve(hint)) {
                    delete owned;
                    reply_err(op.sink(), "ERR out of memory");
                    return;
                }
                owned->finish_table_promotion(0);
            }
        }
    } else if (set.encoding() == CollectionEncoding::Compact &&
               hint > (set_small_encoding(set) == SetSmallEncoding::Integer ? intset_max_entries
                                                                            : limit.max_entries)) {
        // Redis/Valkey apply the multi-add size hint before looking for duplicates. Preserve that
        // observable upgrade rule while keeping the decision O(1).
        if (!promote_to_table(set, std::max(set.entries(), hint))) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
    }

    uint32_t added = 0;
    for (uint32_t i = 2; i < op.argc(); i++) {
        const AddResult result = add_member(set, op.arg(i), limit, intset_max_entries);
        if (result == AddResult::Oom) {
            if (!object) delete owned;
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        added += result == AddResult::Added;
    }

    if (!object) {
        object = kvobj_adopt_set(op.key(), owned);
        if (!object) {
            delete owned;
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        const FlatStore::InsertResult inserted_ = shard.store_insert<kNotify>(op.hash, object);
        if (inserted_ != FlatStore::InsertResult::Inserted) {
            kvobj_free(object);
            if (inserted_ == FlatStore::InsertResult::MaxmemoryOom)
                reply_maxmemory_oom(op);
            else
                reply_err(op.sink(), "ERR keyspace insert failed");
            return;
        }
    }
    if (!edit.commit<kNotify>(shard, op)) return;
    if constexpr (kNotify)
        if (added) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Sadd, op.key());
    reply_int(op.sink(), added);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

template <bool kNotify>
void cmd_srem(Shard& shard, Op& op) {
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    if (!set_writable(shard, object)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    CollectionRef set = as_set(object);
    ObjectSizeTracker size_tracker(shard.store(), object);
    uint32_t removed = 0;
    for (uint32_t i = 2; i < op.argc(); i++) removed += remove_member(set, op.arg(i));
    size_tracker.finish();  // account the shrink before any whole-key erase
    if constexpr (kNotify)
        if (removed) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Srem, op.key());
    if (set.entries() == 0) shard.store_erase<kNotify>(op.hash, op.key());
    reply_int(op.sink(), removed);
}

template <bool kNotify>
void cmd_sismember(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    reply_int(op.sink(), contains_member(as_set(object), op.arg(2)) ? 1 : 0);
}

template <bool kNotify>
void cmd_smismember(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (object) {
        auto sink = op.sink();
        if (!obj_type_check(object, Type::Set, sink)) return;
    }
    reply_array_header(op.sink(), op.argc() - 2);
    for (uint32_t i = 2; i < op.argc(); i++)
        reply_int(op.sink(), object && contains_member(as_set(object), op.arg(i)) ? 1 : 0);
}

template <bool kNotify>
void cmd_scard(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    reply_int(op.sink(), as_set(object).entries());
}

int64_t popped_integer(Slice bytes) {
    if (bytes.n == 2) {
        int16_t value;
        std::memcpy(&value, bytes.p, sizeof(value));
        return value;
    }
    if (bytes.n == 4) {
        int32_t value;
        std::memcpy(&value, bytes.p, sizeof(value));
        return value;
    }
    int64_t value;
    std::memcpy(&value, bytes.p, sizeof(value));
    return value;
}

// The cursor of an expanded set (pinned_read.h): its dense rows, which writers preserve for a version.
class SetRows final : public RowCursor<SetRows> {
    std::shared_ptr<SetMemberTable> table_;
    decltype(table_->pin()) version_;
    uint32_t next_ = 0;
    bool texts_ = false;  // members too long to stand in their slot: one more line each

public:
    explicit SetRows(SetVal& set) : table_(set.pin_table()), version_(table_->pin()) {
        kind = slices::Set;
        count = table_->size();
        bytes = set.payload_bytes();
        texts_ = bytes > count * std::string{}.capacity();
    }
    template <class Fn>
    void each(uint32_t n, Fn&& fn) {
        // The dense index names the slots in no order, so every member is a line from memory. They are
        // asked for a gather ahead of the reader, over the end of this slice: the next one goes on there.
        const uint32_t there = static_cast<uint32_t>(std::min<uint64_t>(count, table_->size()));
        const bool saved = version_->has_saved();
        std::array<std::array<uint32_t, rounds::width>, 2> slots;  // of this gather and of the next
        const auto ask = [&](auto& to, uint32_t at) {
            const uint32_t rows = at < there ? std::min(there - at, rounds::width) : 0;
            for (uint32_t i = 0; i < rows; ++i)
                table_->prefetch(to[i] = table_->slot_for_dense(at + i));
            return rows;
        };
        const auto texts = [&](const auto& of, uint32_t rows) {
            if (texts_)
                for (uint32_t i = 0; i < rows; ++i) __builtin_prefetch(table_->value_at(of[i]).p);
        };
        texts(slots[0], ask(slots[0], next_));
        for (unsigned now = 0; n; now ^= 1) {
            const uint32_t rows = std::min(n, rounds::width),
                           more = ask(slots[now ^ 1], next_ + rows);
            const auto& of = slots[now];
            for (uint32_t i = 0; i < rows; ++i) {
                const auto* const old = saved ? version_->lookup(next_ + i) : nullptr;
                fn(PinnedRow{old ? Slice(*old) : table_->value_at(of[i]), {}, 0});
            }
            texts(slots[now ^ 1], more);
            next_ += rows;
            n -= rows;
        }
    }
    PinnedRow row(uint64_t index) const {
        const auto at = static_cast<uint32_t>(index);
        const auto* old = version_->lookup(at);
        return {old ? Slice(*old) : table_->value_at(table_->slot_for_dense(at)), {}, 0};
    }
    // The dense index, the slot, and the text of a member that does not stand in its slot.
    void ask(uint32_t step, uint64_t index) const {
        const auto at = static_cast<uint32_t>(index);
        if (at >= table_->size()) return;
        if (!step)
            table_->prefetch_position(at);
        else if (step == 1)
            table_->prefetch(table_->slot_for_dense(at));
        else if (texts_)
            __builtin_prefetch(table_->value_at(table_->slot_for_dense(at)).p);
    }
};

}  // namespace

PinnedReadPtr pin_set(KvObj* object) try {
    const CollectionRef set(object);
    if (set.encoding() == CollectionEncoding::Hashtable)
        return std::make_shared<SetRows>(*set.external_as<SetVal>());
    const auto text = [](Slice entry, char*) -> PinnedRow { return {entry, {}, 0}; };
    const auto number = [](Slice entry, char* text) -> PinnedRow {
        return {Slice(text, i64_to_dec(text, popped_integer(entry))), {}, 0};
    };
    if (set_small_encoding(set) == SetSmallEncoding::Generic)
        return pin_packed(slices::Set, set.compact(), text, 0, set.entries(), false);
    return pin_packed(slices::Set, set.compact(), number, 0, set.entries(), false);
} catch (const std::bad_alloc&) {
    return nullptr;
}

namespace {

[[gnu::cold]] [[gnu::noinline]] bool smembers_in_slices(Op& op, KvObj* object) {
    return reply_rows_in_slices(op, pin_set(object), RowShape::Name);
}

template <bool kNotify>
void cmd_smembers(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_set_header(op.sink(), 0, op.resp3());
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    CollectionRef set = as_set(object);
    const uint32_t rows = set.entries();
    reply_set_header(op.sink(), rows, op.resp3());
    if (collection_yielding(op, slices::sized(slices::Set, set.payload_bytes(), rows), rows) &&
        smembers_in_slices(op, object))
        return;
    for_each_member(set, [&](Slice member) { reply_bulk(op.sink(), member); });
}

// Compact populations are bounded by the Redis encoding controls. A single pick
// shifts at most one packed tail. A counted pop samples without replacement in
// one forward pass and builds the survivors once, retaining the existing encoding.
// Allocation completes before the reply or the mutation becomes visible.
bool pop_compact(Op& op, CollectionRef& set, uint32_t count, bool with_count) {
    const bool integers = set_small_encoding(set) == SetSmallEncoding::Integer;
    auto reply_member = [&](const Compact::Entry& entry) {
        if (!integers)
            reply_bulk(op.sink(), entry.value);
        else {
            const int64_t value = popped_integer(entry.value);
            char text[24];
            const uint32_t len = i64_to_dec(text, value);
            reply_bulk(op.sink(), Slice(text, len));
        }
    };
    if (count == 1) {
        const uint32_t index = static_cast<uint32_t>(random_below(set.entries()));
        Compact::Entry entry;
        const bool found = integers
                               ? set.compact().at_offset(index * (set_int_width(set) + 1u), entry)
                               : set.compact().at(index, entry);
        if (!found) return false;
        if (with_count) reply_set_header(op.sink(), 1, op.resp3());
        reply_member(entry);
        return set.erase(entry);
    }
    Compact survivors;
    std::vector<uint32_t> selected;
    try {
        selected.reserve(count);
    } catch (const std::bad_alloc&) {
        return false;
    }
    uint32_t remaining = count, index = 0;
    for (const Compact::Entry& entry : set.compact()) {
        if (random_below(set.entries() - index) < remaining) {
            selected.push_back(index);
            --remaining;
        } else if (!survivors.append(entry.value))
            return false;
        ++index;
    }
    if (with_count) reply_set_header(op.sink(), count, op.resp3());
    index = 0;
    uint32_t next = 0;
    for (const Compact::Entry& entry : set.compact()) {
        if (next < selected.size() && index == selected[next]) {
            reply_member(entry);
            ++next;
        }
        ++index;
    }
    return set.replace_compact(std::move(survivors));
}

// Redis rebuilds the survivors when (size-count)*5 <= count. Besides allowing an
// expanded set to become a listpack, this resets intset width and reapplies live
// limits. Sample in one pass and append known-unique survivors without repeated
// compact membership scans. All allocation finishes before emitting the reply.
template <bool kNotify>
bool pop_rebuilt(Shard& shard, Op& op, KvObj*& object, uint32_t count) {
    CollectionRef source(object);
    const uint32_t size = source.entries(), keep = size - count;
    const bool integers = source.encoding() == CollectionEncoding::Compact &&
                          set_small_encoding(source) == SetSmallEncoding::Integer;
    std::vector<uint32_t> selected;
    try {
        selected.reserve(keep);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    // Dense table indexing avoids scanning empty slots after previous removals.
    auto visit = [&](auto&& fn) {
        if (source.encoding() == CollectionEncoding::Hashtable) {
            for (uint32_t i = 0; i < size; ++i) with_member_at(source, i, fn);
        } else {
            // The iterator already carries the entry coordinates. integer_at()
            // would rediscover them by scanning/binary-searching the offset index.
            for (const Compact::Entry& entry : source.compact()) {
                if (!integers)
                    fn(entry.value);
                else {
                    char text[24];
                    const uint32_t len = i64_to_dec(text, popped_integer(entry.value));
                    fn(Slice(text, len));
                }
            }
        }
    };
    Compact members;
    uint32_t index = 0, needed = keep, max_bytes = 0;
    uint8_t width = 2;
    bool ok = true;
    visit([&](Slice member) {
        if (random_below(size - index) < needed) {
            selected.push_back(index);
            --needed;
            ok = members.append(member) && ok;
            max_bytes = std::max(max_bytes, member.n);
            if (integers) {
                int64_t value = 0;
                parse_i64_strict(member, value);
                width = std::max(width, width_for(value));
            }
        }
        ++index;
    });
    SetVal rebuilt;
    rebuilt.small_encoding = integers ? SetSmallEncoding::Integer : SetSmallEncoding::Generic;
    rebuilt.int_width = width;
    rebuilt.max_member_bytes = max_bytes;
    const auto& limits = shard.type_limits();
    const bool compact = integers
                             ? keep <= limits.set_intset_max_entries
                             : keep <= limits.set.max_entries && max_bytes <= limits.set.max_value;
    if (!compact) {
        ok = rebuilt.table.reserve(keep) && ok;
        rebuilt.finish_table_promotion(0);
    }
    CollectionRef destination(&rebuilt);
    for (const Compact::Entry member : members) {
        if (!ok) break;
        if (!compact)
            ok = add_to_table(destination, member.value) == AddResult::Added;
        else if (!integers)
            ok = rebuilt.append(member.value);
        else {
            int64_t value = 0;
            parse_i64_strict(member.value, value);
            char bytes[8];
            encode_integer(bytes, width, value);
            ok = rebuilt.append(Slice(bytes, width));
        }
    }
    if (!ok) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    if (source.is_embedded() && !compact) {
        if (!externalize_set<kNotify>(shard, op, object)) return false;
        source = CollectionRef(object);
    }
    ObjectSizeTracker size_tracker(shard.store(), object);
    reply_set_header(op.sink(), count, op.resp3());
    index = 0;
    uint32_t next = 0;
    visit([&](Slice member) {
        if (next < selected.size() && index == selected[next])
            ++next;
        else
            reply_bulk(op.sink(), member);
        ++index;
    });
    if (source.is_embedded()) {
        // A compact survivor set cannot exceed its original embedded capacity.
        source.replace_compact(std::move(rebuilt.mutable_compact()));
        set_int_width(source, width);
        set_max_member_bytes(source, max_bytes);
    } else
        *source.external_as<SetVal>() = std::move(rebuilt);
    return true;
}

template <bool kNotify>
void cmd_spop(Shard& shard, Op& op) {
    // Redis has no upper bound on the arguments of SPOP; what is too much is a syntax error.
    if (op.argc() > 3) {
        reply_syntax(op.sink());
        return;
    }
    const bool with_count = op.argc() == 3;
    int64_t signed_count = 1;
    if (with_count) {
        // One message for both failures, as redis's getRangeLongFromObject(0, LONG_MAX, msg).
        if (!parse_i64_strict(op.arg(2), signed_count) || signed_count < 0) {
            reply_err(op.sink(), "ERR value is out of range, must be positive");
            return;
        }
    }

    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        if (with_count)
            reply_set_header(op.sink(), 0, op.resp3());
        else
            reply_null(op.sink(), op.resp3());
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    if (!set_writable(shard, object)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    CollectionRef initial = as_set(object);
    const uint32_t size = initial.entries();
    if (!size) {
        if (with_count)
            reply_set_header(op.sink(), 0, op.resp3());
        else
            reply_null(op.sink(), op.resp3());
        return;
    }
    const uint64_t count = static_cast<uint64_t>(signed_count);
    if (count == 0) {
        reply_set_header(op.sink(), 0, op.resp3());
        return;
    }

    if (count >= size) {
        if (with_count) reply_set_header(op.sink(), size, op.resp3());
        for_each_member(initial, [&](Slice member) { reply_bulk(op.sink(), member); });
        if constexpr (kNotify) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Spop, op.key());
        shard.store_erase<kNotify>(op.hash, op.key());
        return;
    }

    if (with_count && (size - count) * 5 <= count) {
        if (pop_rebuilt<kNotify>(shard, op, object, static_cast<uint32_t>(count))) {
            if constexpr (kNotify)
                notify_record(shard, op, NOTIFY_SET, NotifyEventId::Spop, op.key());
        }
        return;
    }
    CollectionRef set = as_set(object);
    ObjectSizeTracker size_tracker(shard.store(), object);
    if (set.encoding() == CollectionEncoding::Compact) {
        if (!pop_compact(op, set, static_cast<uint32_t>(count), with_count)) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        if constexpr (kNotify) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Spop, op.key());
        return;
    }
    SetVal* expanded = set.external_as<SetVal>();
    if (with_count) reply_set_header(op.sink(), count, op.resp3());
    for (uint64_t i = 0; i < count; i++) {
        const uint32_t slot = expanded->members().random_slot(random64());
        const Slice member = expanded->members().value_at(slot);
        reply_bulk(op.sink(), member);
        uint32_t erased_bytes = 0;
        expanded->members().erase_at(slot, erased_bytes);
        expanded->note_expanded_delete(erased_bytes, expanded->members().allocation_bytes());
    }
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_SET, NotifyEventId::Spop, op.key());
}

bool select_unique(uint32_t population, uint32_t count, std::vector<uint32_t>& picks) {
    std::unordered_set<uint32_t> selected;
    try {
        selected.reserve(count);
        picks.reserve(count);
        for (uint64_t j = static_cast<uint64_t>(population) - count; j < population; j++) {
            const uint32_t candidate = static_cast<uint32_t>(random_below(j + 1));
            if (selected.insert(candidate).second) {
                picks.push_back(candidate);
            } else {
                const uint32_t fallback = static_cast<uint32_t>(j);
                selected.insert(fallback);
                picks.push_back(fallback);
            }
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

template <bool kNotify>
void cmd_srandmember(Shard& shard, Op& op) {
    if (op.argc() > 3) {
        reply_syntax(op.sink());
        return;
    }
    const bool with_count = op.argc() == 3;
    int64_t count = 1;
    if (with_count) {
        if (!parse_i64_strict(op.arg(2), count)) {
            reply_not_integer(op);
            return;
        }
        if (count == INT64_MIN) {
            reply_outofrange(op.sink());
            return;
        }
    }

    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        if (with_count)
            reply_array_header(op.sink(), 0);
        else
            reply_null(op.sink(), op.resp3());
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    CollectionRef set = as_set(object);
    const uint32_t size = set.entries();

    if (!size) {
        if (with_count)
            reply_array_header(op.sink(), 0);
        else
            reply_null(op.sink(), op.resp3());
        return;
    }

    if (!with_count) {
        const uint32_t pick = static_cast<uint32_t>(random_below(size));
        with_member_at(set, pick, [&](Slice member) { reply_bulk(op.sink(), member); });
        return;
    }
    if (count == 0) {
        reply_array_header(op.sink(), 0);
        return;
    }
    if (count < 0) {
        const uint64_t picks = static_cast<uint64_t>(-count);
        reply_array_header(op.sink(), picks);
        if (collection_yielding(op, slices::sized(slices::Pick, set.payload_bytes(), size),
                                picks) &&
            reply_picks_in_slices(op, pin_set(object), RowShape::Name, picks, false, random64()))
            return;
        for (uint64_t i = 0; i < picks && !op.reply.failed(); i++) {
            const uint32_t pick = static_cast<uint32_t>(random_below(size));
            with_member_at(set, pick, [&](Slice member) { reply_bulk(op.sink(), member); });
        }
        return;
    }

    const uint32_t picks_count =
        static_cast<uint64_t>(count) >= size ? size : static_cast<uint32_t>(count);
    if (picks_count == size) {
        reply_array_header(op.sink(), size);
        if (collection_yielding(op, slices::sized(slices::Set, set.payload_bytes(), size), size) &&
            reply_rows_in_slices(op, pin_set(object), RowShape::Name))
            return;
        for_each_member(set, [&](Slice member) { reply_bulk(op.sink(), member); });
        return;
    }
    if (collection_yielding(op, slices::sized(slices::Pick, set.payload_bytes(), size),
                            picks_count)) {
        reply_array_header(op.sink(), picks_count);
        if (reply_picks_in_slices(op, pin_set(object), RowShape::Name, picks_count, true,
                                  random64()))
            return;
        op.clear_reply();
    }
    std::vector<uint32_t> picks;
    if (!select_unique(size, picks_count, picks)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    reply_array_header(op.sink(), picks.size());
    for (uint32_t pick : picks)
        with_member_at(set, pick, [&](Slice member) { reply_bulk(op.sink(), member); });
}

struct ScanOptions {
    uint64_t count = 10;
    Slice pattern;
    bool use_pattern = false;
};

bool parse_scan_options(Op& op, ScanOptions& options) {
    for (uint32_t i = 3; i < op.argc();) {
        if (op.arg(i).eq_icase("count") && i + 1 < op.argc()) {
            int64_t count = 0;
            if (!parse_i64_strict(op.arg(i + 1), count)) {
                reply_not_integer(op);
                return false;
            }
            if (count < 1) {
                reply_syntax(op.sink());
                return false;
            }
            options.count = static_cast<uint64_t>(count);
            i += 2;
        } else if (op.arg(i).eq_icase("match") && i + 1 < op.argc()) {
            options.pattern = op.arg(i + 1);
            options.use_pattern = !command_glob_all(options.pattern);
            i += 2;
        } else if (op.arg(i).eq_icase("novalues")) {
            // NOVALUES is a real option that this command does not have; redis says so rather
            // than answering the generic syntax error it gives an unknown word.
            reply_err(op.sink(), "ERR NOVALUES option can only be used in HSCAN");
            return false;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    return true;
}

[[gnu::cold]] [[gnu::noinline]] bool sscan_in_slices(Op& op, KvObj* object, ScanPage page) try {
    auto set = as_set(object);
    if (set.encoding() != CollectionEncoding::Hashtable)
        return scan_compact_in_slices(op, slices::Sscan, page, pin_set(object));
    yield_work(op, slices::Sscan, scan_work(op, slices::Sscan, page,
               SetMemberTable::ScanRows(*set.external_as<SetVal>())));
    return true;
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
    return true;
}

template <bool kNotify>
void cmd_sscan(Shard& shard, Op& op) {
    uint64_t cursor = 0;
    if (!command_parse_scan_cursor(op.arg(2), cursor)) {
        reply_err(op.sink(), "ERR invalid cursor");
        return;
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_empty_scan(op);
        return;
    }
    auto sink = op.sink();
    if (!obj_type_check(object, Type::Set, sink)) return;
    ScanOptions options;
    if (!parse_scan_options(op, options)) return;
    CollectionRef set = as_set(object);

    const bool compact = set.encoding() != CollectionEncoding::Hashtable;
    if (scan_yielding(op, slices::Set, set.payload_bytes(), set.entries(), options.count, compact) &&
        sscan_in_slices(op, object, {cursor, options.count, options.pattern, options.use_pattern,
                                     RowShape::Name, set.payload_bytes(), set.entries()}))
        return;
    if (compact) {
        uint64_t matches = 0;
        for_each_member(set, [&](Slice member) {
            if (!options.use_pattern || command_glob_match(options.pattern, member)) matches++;
        });
        reply_array_header(op.sink(), 2);
        reply_bulk(op.sink(), Slice("0", 1));
        reply_array_header(op.sink(), matches);
        for_each_member(set, [&](Slice member) {
            if (!options.use_pattern || command_glob_match(options.pattern, member))
                reply_bulk(op.sink(), member);
        });
        return;
    }

    const SetMemberTable& table = set.external_as<SetVal>()->members();
    std::vector<uint32_t> matches;
    try {
        cursor = table.scan(cursor, options.count, matches);
        if (options.use_pattern) {
            size_t kept = 0;
            for (uint32_t slot : matches)
                if (command_glob_match(options.pattern, table.value_at(slot)))
                    matches[kept++] = slot;
            matches.erase(matches.begin() + kept, matches.end());
        }
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    reply_scan(op, cursor, matches, table);
}

#define TOMO_HANDLER_PAIR(fn) fn<false>, 1, 1, 1, notify_handler<fn<true>>

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name          min max flags                handler          first last step
    {"SADD", 3, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_sadd)},
    {"SREM", 3, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_srem)},
    {"SISMEMBER", 3, 3, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_sismember)},
    {"SMISMEMBER", 3, -1, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_smismember)},
    {"SCARD", 2, 2, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_scard)},
    {"SMEMBERS", 2, 2, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_smembers)},
    {"SPOP", 2, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_spop)},
    {"SRANDMEMBER", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable,
     TOMO_HANDLER_PAIR(cmd_srandmember)},
    {"SSCAN", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_sscan)},
    {"SMOVE", 4, 4, CmdFlags::Write | CmdFlags::MultiShard, cmd_xshard_only, 1, 2, 1},
    {"SINTER", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
    {"SUNION", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
    {"SDIFF", 2, -1, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
    {"SINTERCARD", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::MultiShard,
     cmd_xshard_only, 2, -1, 1},
    {"SINTERSTORE", 3, -1, CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
    {"SUNIONSTORE", 3, -1, CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
    {"SDIFFSTORE", 3, -1, CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::MultiShard,
     cmd_xshard_only, 1, -1, 1},
};

#undef TOMO_HANDLER_PAIR

}  // namespace

XshardElementResult xshard_set_contains(KvObj* object, Slice member, bool& contains) {
    contains = false;
    if (!object) return XshardElementResult::Missing;
    if (static_cast<Type>(object->type) != Type::Set) return XshardElementResult::WrongType;
    contains = contains_member(as_set(object), member);
    return XshardElementResult::Ok;
}

namespace {

template <bool kNotify>
XshardElementResult xshard_externalize_set(Shard& shard, Slice key, uint64_t hash, KvObj*& object) {
    CollectionRef source(object);
    if (!source.is_embedded()) return XshardElementResult::Ok;
    auto* value = new (std::nothrow) SetVal;
    if (!value) return XshardElementResult::Oom;
    for (const Compact::Entry& entry : source.compact()) {
        if (!value->append(entry.value)) {
            delete value;
            return XshardElementResult::Oom;
        }
    }
    value->small_encoding = set_small_encoding(source);
    value->int_width = set_int_width(source);
    value->max_member_bytes = set_max_member_bytes(source);
    KvObj* replacement =
        kvobj_new_set(key, value, shard.store().deadline(hash, object), object->has_ttl_slot());
    if (!replacement) {
        delete value;
        return XshardElementResult::Oom;
    }
    replacement->set_eviction_meta(shard.store().eviction_score(object));
    const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(hash, replacement);
    if (inserted != FlatStore::InsertResult::Inserted) {
        kvobj_free(replacement);
        return inserted == FlatStore::InsertResult::MaxmemoryOom
                   ? XshardElementResult::Maxmemory
                   : XshardElementResult::InsertFailed;
    }
    object = replacement;
    return XshardElementResult::Ok;
}

template <bool kNotify>
XshardElementResult xshard_remove_set_element_impl(Shard& shard, Slice key, uint64_t hash,
                                                   Slice member) {
    KvObj* object = shard.store_find<kNotify>(hash, key);
    if (!object) return XshardElementResult::Missing;
    if (static_cast<Type>(object->type) != Type::Set) return XshardElementResult::WrongType;
    if (object && !set_writable(shard, object)) return XshardElementResult::Oom;
    CollectionRef set = as_set(object);
    ObjectSizeTracker size_tracker(shard.store(), object);
    if (!remove_member(set, member)) return XshardElementResult::Missing;
    size_tracker.finish();
    if (!set.entries()) shard.store_erase<kNotify>(hash, key);
    return XshardElementResult::Ok;
}

template <bool kNotify>
XshardElementResult xshard_insert_set_element_impl(Shard& shard, Slice key, uint64_t hash,
                                                   Slice member) {
    KvObj* object = shard.store_find<kNotify>(hash, key);
    if (object && static_cast<Type>(object->type) != Type::Set)
        return XshardElementResult::WrongType;
    if (object && !set_writable(shard, object)) return XshardElementResult::Oom;
    if (object && contains_member(as_set(object), member)) return XshardElementResult::Ok;

    // Embedded sets have fixed backing capacity. Externalize before an insertion so add_member()
    // can retain its ordinary strong OOM guarantee without reconstructing the whole set in the
    // scatter engine. The copy is bounded by the compact threshold; large sets are already O(1)
    // hashtables and never enter this arm.
    if (object && as_set(object).is_embedded()) {
        const XshardElementResult converted =
            xshard_externalize_set<kNotify>(shard, key, hash, object);
        if (converted != XshardElementResult::Ok) return converted;
    }

    SetVal* owned = object ? nullptr : new (std::nothrow) SetVal;
    if (!object && !owned) return XshardElementResult::Oom;
    CollectionRef set = object ? as_set(object) : CollectionRef(owned);
    ObjectSizeTracker size_tracker(shard.store(), object);
    const CompactLimit& limit = shard.type_limits().set;
    const uint32_t intset_max_entries = shard.type_limits().set_intset_max_entries;
    if (!object) {
        int64_t integer = 0;
        if (!intset_max_entries || !parse_i64_strict(member, integer)) {
            owned->small_encoding = SetSmallEncoding::Generic;
            if (limit.max_entries == 0 || member.n > limit.max_value) {
                if (!owned->members().reserve(1)) {
                    delete owned;
                    return XshardElementResult::Oom;
                }
                owned->finish_table_promotion(0);
            }
        }
    }

    if (add_member(set, member, limit, intset_max_entries) == AddResult::Oom) {
        if (!object) delete owned;
        return XshardElementResult::Oom;
    }
    if (!object) {
        KvObj* fresh = kvobj_adopt_set(key, owned);
        if (!fresh) {
            delete owned;
            return XshardElementResult::Oom;
        }
        const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(hash, fresh);
        if (inserted != FlatStore::InsertResult::Inserted) {
            kvobj_free(fresh);
            return inserted == FlatStore::InsertResult::MaxmemoryOom
                       ? XshardElementResult::Maxmemory
                       : XshardElementResult::InsertFailed;
        }
    }
    return XshardElementResult::Ok;
}

}  // namespace

// The first owner hop captures one immutable membership change. A
// destination already holding the member is observed but never installed.
// Older versions may still be read. The candidate then has the changes since
// them beside the table that they share, unless those outgrow the set itself.
bool xshard_set_candidate(Shard& shard, KvObj* object, Slice member, bool add, KvObj*& result) try {
    auto& source = *CollectionRef(object).external_as<SetVal>();
    if (source.pinned || source.table.has_base()) {
        ObjectSizeTracker tracker(shard.store(), object);
        if (!source.join() && source.members().differs_most() && !source.writable()) return false;
    }
    auto next = std::make_unique<SetVal>();
    static_cast<CompactValue&>(*next) = source;
    next->max_member_bytes = std::max(source.max_member_bytes, member.n);
    if (!next->table.fork_member(source, member, add)) return false;
    const auto bytes = next->table.allocation_bytes();
    if (add)
        next->note_expanded_insert(member.n, bytes);
    else
        next->note_expanded_delete(member.n, bytes);
    result =
        kvobj_new_set(object->key(), next.get(), object->expire_at_ms(), object->has_ttl_slot());
    if (!result) return false;
    next.release();
    result->set_eviction_meta(object->eviction_meta());
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

XshardElementResult xshard_remove_set_element(Shard& shard, Slice key, uint64_t hash,
                                              Slice member) {
    return shard.notify_carrier() ? xshard_remove_set_element_impl<true>(shard, key, hash, member)
                                  : xshard_remove_set_element_impl<false>(shard, key, hash, member);
}

XshardElementResult xshard_insert_set_element(Shard& shard, Slice key, uint64_t hash,
                                              Slice member) {
    return shard.notify_carrier() ? xshard_insert_set_element_impl<true>(shard, key, hash, member)
                                  : xshard_insert_set_element_impl<false>(shard, key, hash, member);
}

namespace {

// Logical set payload: per member [u32 len][bytes], encoding byte 0.  Load re-adds members through
// add_member, so int-compact/generic-compact/hashtable follow the CURRENT limits.
SnapshotHookStatus set_snapshot_begin(const KvObj& object, SnapshotSaveCursor& cursor,
                                      uint8_t& encoding) {
    if (static_cast<Type>(object.type) != Type::Set) return SnapshotHookStatus::Corrupt;
    cursor = {};
    cursor.object = &object;
    encoding = 0;
    uint64_t total = 0;
    for_each_member(as_set(const_cast<KvObj*>(&object)),
                    [&](Slice member) { total += 4ull + member.n; });
    cursor.total = total;
    return SnapshotHookStatus::Ok;
}

SnapshotHookStatus set_snapshot_read(SnapshotSaveCursor& cursor, uint8_t* destination,
                                     size_t capacity, size_t& written) {
    written = 0;
    if (!cursor.object) return SnapshotHookStatus::Corrupt;
    CollectionRef set = as_set(const_cast<KvObj*>(cursor.object));
    SnapshotElementEmitter e{destination, capacity};
    e.next(cursor.resume);
    const auto* table = set.encoding() == CollectionEncoding::Hashtable
                            ? &set.external_as<SetVal>()->members()
                            : nullptr;
    const auto end = table ? table->slot_count() : set.entries();
    while (cursor.index < end && e.out < capacity) {
        Slice member;
        char text[24];
        uint32_t span = 0;
        if (table) {
            bool live;
            member = table->member_at_place(cursor.index, live);
            if (!live) {
                ++cursor.index;
                continue;
            }
        } else if (set_small_encoding(set) == SetSmallEncoding::Generic) {
            Compact::Entry entry;
            if (!set.compact().at_known_offset(cursor.logical, cursor.index, entry))
                return SnapshotHookStatus::Corrupt;
            member = entry.value;
            span = entry.span;
        } else {
            int64_t integer;
            if (!integer_at(set, cursor.index, integer)) return SnapshotHookStatus::Corrupt;
            member = Slice(text, i64_to_dec(text, integer));
        }
        if (!e.put_u32(member.n) || !e.put(member.p, member.n)) break;
        cursor.logical += span;
        ++cursor.index;
        e.next(0);
    }
    return e.finish(cursor, written);
}

SnapshotHookStatus set_snapshot_load(Slice key, uint8_t encoding, int64_t expire_at_ms,
                                     Slice payload, const TypeLimits& limits, int64_t,
                                     KvObj*& result) {
    result = nullptr;
    if (encoding != 0 || !payload.n) return SnapshotHookStatus::Corrupt;
    auto* set = new (std::nothrow) SetVal;
    if (!set) return SnapshotHookStatus::Oom;
    if (!limits.set_intset_max_entries) set->small_encoding = SetSmallEncoding::Generic;
    CollectionRef set_ref(set);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.p);
    uint64_t left = payload.n;
    while (left) {
        if (left < 4) {
            delete set;
            return SnapshotHookStatus::Corrupt;
        }
        const uint32_t len = snapshot_get_u32(p);
        p += 4;
        left -= 4;
        if (left < len) {
            delete set;
            return SnapshotHookStatus::Corrupt;
        }
        const Slice member(reinterpret_cast<const char*>(p), len);
        p += len;
        left -= len;
        if (add_member(set_ref, member, limits.set, limits.set_intset_max_entries) ==
            AddResult::Oom) {
            delete set;
            return SnapshotHookStatus::Oom;
        }
    }
    result = kvobj_adopt_set(key, set, expire_at_ms);
    if (!result) {
        delete set;
        return SnapshotHookStatus::Oom;
    }
    return SnapshotHookStatus::Ok;
}

}  // namespace

SnapshotTypeHooks set_snapshot_hooks() {
    return {set_snapshot_begin, set_snapshot_read, set_snapshot_load};
}

CommandTable set_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

uint64_t SetMemberTable::scan(uint64_t cursor, uint64_t count, std::vector<uint32_t>& members) const {
    if (!size()) return 0;
    const Table& table = over_ ? over_->base->table_ : table_;
    // The members of an overlay are reported with the homes that they will have in the table.
    const uint64_t mask = table.scan_mask();
    const uint64_t budget = scan_home_limit(count);
    uint64_t homes = 0, probes = 0;
    do {
        if (over_)
            for (uint32_t i = 0; i < over_->extra.size(); ++i)
                if (((cursor ^ mix64(over_->extra[i].hash)) & mask) == 0)
                    members.push_back(kExtra | i);
        cursor = table.scan_step(
            cursor,
            [&](const Slot&, uint32_t name) {
                if (!over_ || !over_->hides(name)) members.push_back(name);
            },
            homes, probes);
    } while (cursor && members.size() < count && homes < budget);
    return cursor;
}

}  // namespace tomo
