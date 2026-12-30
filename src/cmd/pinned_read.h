// The rows of one container as they are now, for work that goes on in slices (long_work.h).
//
// One cursor per type of container, and every read that can be long goes through it: a command says
// which rows it wants and what to do with them, never how to keep them still. The cursor owns a version
// of its own (store/pinned_rows.h, store/list_pins.h): writers preserve what it still needs, and it
// holds nothing of the server's, no snapshot and no read floor. A container in one packed block is
// copied instead. Owner thread only, from the pin to the last row.
//
// The pin functions answer null when there is no memory: the caller then reads the container in one step.
// There is no other reason: no state of the store, of the shard or of the container forbids a version.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>
#include "../base/slice.h"
#include "../core/slice_target.h"
#include "../store/pinned_rows.h"

namespace tomo {
struct KvObj;
class Shard;
class FlatStore;
class Op;

// How a row looks in a reply.
enum class RowShape : uint8_t {
    Name,    // an element, a member, a field
    Value,   // the value of a field
    Flat,    // a field and its value, one after the other
    Nested,  // a field and its value as an array of two
    Score,   // a member and its score: an array of two in RESP3
};

// An element or a member; a field and its value; a member and its score.
struct PinnedRow {
    Slice name;
    Slice value;
    double score = 0;
};

// What to do with a row: a reference to something callable that outlives the call.
class RowSink {
    void* callee_;
    void (*call_)(void*, const PinnedRow&);

public:
    template <class Fn>
        requires(!std::is_same_v<std::remove_cvref_t<Fn>, RowSink>)
    RowSink(Fn&& fn)
        : callee_(const_cast<void*>(static_cast<const void*>(std::addressof(fn)))),
          call_([](void* f, const PinnedRow& row) { (*static_cast<std::remove_reference_t<Fn>*>(f))(row); }) {}
    void operator()(const PinnedRow& row) const { call_(callee_, row); }
};

struct PinnedRead {
    slices::Kind kind = slices::List;  // what a reply of these rows learns its slices from
    uint64_t count = 0;                // rows of this cursor: of a range only those
    uint64_t bytes = 0;                // of all of them, as good as is known without a walk
    Shard* views = nullptr;            // of a hash that readers of other workers answer from a view (t_hash_readlocal.h)
    virtual ~PinnedRead() = default;
    // The next n rows, at most what is left; as rows, or written into the reply. A cursor is one loop for
    // both (RowCursor in long_reply.h).
    virtual void next(uint32_t n, RowSink row) = 0;
    virtual void reply(Op& op, uint32_t n, RowShape shape) = 0;
    // Rows by their index into the reply, for random picks: at most a gather of them, so that the lines they lie
    // on are asked for together. A list has none: nothing picks from it.
    virtual void reply_picked(Op& op, const uint64_t* index, uint32_t n, RowShape shape) = 0;
    // True: a row is found by its index only through a search. To note the places of the rows first, all of
    // them and in order, costs one step for each and then no search.
    virtual bool searches() const { return false; }
    virtual void note(uint32_t /*n*/) {}
    slices::Kind reply_kind() const { return slices::sized(kind, bytes, count); }
};
using PinnedReadPtr = std::shared_ptr<PinnedRead>;

// A quiet worker gives up its copy. Outstanding readers keep their own references.
void release_packed_rows();

// `first` counts from the end that the reader starts at: 0 is the first element, reversed the last.
PinnedReadPtr pin_list(KvObj* object, uint32_t first, uint32_t count, bool reverse);
PinnedReadPtr pin_set(KvObj* object);
// `hidden`, ascending: rows that this reader leaves out. A field whose time has come stays stored while a
// capture or an undecided unit needs it, and no reply shows it.
PinnedReadPtr pin_hash(KvObj* object, std::vector<uint32_t> hidden = {});
// `rank` is 1-based and ascending; a reversed cursor goes down from there.
PinnedReadPtr pin_zset(KvObj* object, uint64_t rank, uint64_t count, bool reverse);
// All rows of a list, set, hash or sorted set, in the order of the container.
PinnedReadPtr pin_all(KvObj* object);

// The bytes of a string as they are now, or of a text that the work has built itself (`owner`). A writer of
// the string changes it in place and keeps the pieces that it changes for this version.
struct PinnedBytes {
    const char* data = nullptr;
    uint64_t size = 0;
    FlatStore* store = nullptr;
    std::shared_ptr<TextVersions::Version> version;
    std::shared_ptr<const void> owner;
    ~PinnedBytes();
    // From `at` on: as many of the next n bytes as lie together.
    TextRun run(uint64_t at, uint64_t n) const { return text_run(version.get(), data, at, n); }
};
using PinnedBytesPtr = std::shared_ptr<PinnedBytes>;
PinnedBytesPtr pin_bytes(Shard& shard, Slice value);

}  // namespace tomo
