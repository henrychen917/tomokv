// format.h — versioned snapshot records and the per-type persistence hook contract.
//
// The physical file is a stream of checksummed frames.  Frames from different shards may be
// interleaved, but (sid, sequence) identifies one ordered logical shard section.  Executors only
// produce SnapshotChunk objects; the designated IO owner is the sole file writer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <cstring>
#include "../base/slice.h"
#include "../persist/storage_line.h"

namespace tomo {

struct KvObj;
struct TypeLimits;
enum class Type : uint8_t;

// v1 uses the legacy shard map; v2 uses balanced ranges at non-divisor geometries.
inline constexpr uint32_t kSnapshotFormatVersion = 2;
inline constexpr uint32_t kSnapshotChunkBytes = 64 * 1024;

enum SnapshotFrameFlags : uint32_t {
    SnapshotFrameBegin = 1u << 0,
    SnapshotFrameEnd = 1u << 1,
};

struct SnapshotChunk {
    storage::Charge charge;  // released last, after the bytes
    int32_t sid = -1;
    uint32_t sequence = 0;
    uint32_t flags = 0;
    std::vector<uint8_t> bytes;
    std::unique_ptr<SnapshotChunk> after;  // storage::Line: the next one of its shard
    SnapshotChunk* last = nullptr;         // and, in the first one, the end of the line
};
// What the frames of the image have in memory, from the owner that completes one to the end of its
// write. The frames are made by stores, which do not know the one snapshot coordinator of the process
// (SnapshotManager::init). Set before any owner runs, and then for the life of the process. A store in
// a test without a server has no budget to keep.
inline std::shared_ptr<storage::Account> image_account;
inline void snapshot_charge(SnapshotChunk& chunk) {
    if (image_account) chunk.charge.set(image_account, sizeof(chunk) + chunk.bytes.capacity());
}

enum class SnapshotHookStatus : uint8_t {
    Ok,
    Unsupported,
    Corrupt,
    Oom,
};

// Fixed-size, lane-owned cursor.  A hook must not allocate a full encoded value merely to return
// it: begin_save announces the exact payload size and read_save emits at most `capacity` bytes.
// `offset` is maintained by the lane.
struct SnapshotSaveCursor {
    const KvObj* object = nullptr;
    uint64_t offset = 0;
    uint64_t total = 0;
    uint32_t index = 0;
    uint32_t logical = 0;  // byte offset in the current compact pack
    uint64_t resume = 0;   // byte offset in the current wire element
    const void* node = nullptr;

    // Nested iterators (stream field dictionary or group maps) outlive a turn.
    // Cancellation, early return and completion all release the same owner.
    struct State {
        virtual ~State() = default;
    };
    std::unique_ptr<State> state;
};

using SnapshotBeginSaveHook = SnapshotHookStatus (*)(const KvObj&, SnapshotSaveCursor&,
                                                     uint8_t& encoding);
using SnapshotReadSaveHook = SnapshotHookStatus (*)(SnapshotSaveCursor&, uint8_t* destination,
                                                    size_t capacity, size_t& written);
// `now_ms`: parts of the value with a deadline are over by this time (fields of a hash). 0: by the machine's clock.
using SnapshotLoadHook = SnapshotHookStatus (*)(Slice key, uint8_t encoding, int64_t expire_at_ms,
                                                Slice payload, const TypeLimits& limits,
                                                int64_t now_ms, KvObj*& result);

struct SnapshotTypeHooks {
    SnapshotBeginSaveHook begin_save;
    SnapshotReadSaveHook read_save;
    SnapshotLoadHook load;
};

// Each type lane exports exactly one hook table.  String is complete.  The collection foundations
// deliberately return Unsupported until their concrete expanded representations land; a snapshot
// containing such a value fails instead of silently producing an unloadable file.
SnapshotTypeHooks string_snapshot_hooks();
SnapshotTypeHooks hash_snapshot_hooks();
SnapshotTypeHooks list_snapshot_hooks();
SnapshotTypeHooks set_snapshot_hooks();
SnapshotTypeHooks zset_snapshot_hooks();
SnapshotTypeHooks stream_snapshot_hooks();
const SnapshotTypeHooks& snapshot_type_hooks(Type type);

inline void snapshot_put_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline void snapshot_put_u64(uint8_t* p, uint64_t v) {
    for (uint32_t i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (i * 8));
}
inline uint32_t snapshot_get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t snapshot_get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8; i++) v |= static_cast<uint64_t>(p[i]) << (i * 8);
    return v;
}

inline uint64_t snapshot_checksum(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// The same over values that are in no buffer yet, lowest byte first.
template <class... Words>
inline uint64_t snapshot_checksum_words(Words... words) {
    uint64_t h = 1469598103934665603ULL;
    const auto add = [&h](uint64_t word) {
        for (int i = 0; i < 8; i++, word >>= 8) {
            h ^= word & 0xff;
            h *= 1099511628211ULL;
        }
    };
    (add(words), ...);
    return h;
}

// Resume within an element. Advance the collection position only after all
// its parts fit, including when the last part exactly fills the destination.
struct SnapshotElementEmitter {
    uint8_t* dst;
    size_t cap;
    size_t out = 0;
    uint64_t pos = 0;
    uint64_t resume = 0;
    bool full = false;
    void next(uint64_t start) {
        pos = 0;
        resume = start;
    }
    SnapshotHookStatus finish(SnapshotSaveCursor& cursor, size_t& written) const {
        cursor.resume = full ? pos : 0;
        cursor.offset += out;
        written = out;
        return SnapshotHookStatus::Ok;
    }
    bool put(const void* p, size_t n) {
        if (full) return false;
        const uint64_t start = pos, end = pos + n;
        const uint64_t from = start < resume ? resume : start;
        if (from >= end) {
            pos = end;
            return true;
        }
        const size_t want = static_cast<size_t>(end - from);
        const size_t can = cap - out;
        const size_t take = want < can ? want : can;
        std::memcpy(dst + out, static_cast<const uint8_t*>(p) + (from - start), take);
        out += take;
        if (take < want) {
            full = true;
            pos = from + take;
            return false;
        }
        pos = end;
        return true;
    }
    bool put_u32(uint32_t v) {
        uint8_t b[4];
        snapshot_put_u32(b, v);
        return put(b, 4);
    }
    bool put_u64(uint64_t v) {
        uint8_t b[8];
        snapshot_put_u64(b, v);
        return put(b, 8);
    }
};

}  // namespace tomo
