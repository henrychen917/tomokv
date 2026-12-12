#include "routing_compat.h"
#include "aof.h"
#include "../cmd/scripting.h"
#include "../cmd/xshard.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <new>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

#include "../cmd/command.h"
#include "../cmd/cmdmeta.h"
#include "../core/config.h"
#include "../core/server.h"
#include "../core/shard.h"
#include "../core/thread.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../net/uring.h"
#include "../snapshot/snapshot.h"
#include "../store/flatstore.h"

namespace tomo {
namespace {

constexpr uint8_t kFileMagic[8] = {'T', 'O', 'M', 'O', 'A', 'O', 'F', '\0'};
// File versions 1/2 distinguish legacy and evenly distributed shard maps.
static_assert(DatabaseMap::kPayloadBytes == 256,
              "AOF version 1 stores mapping bytes only, excluding Map::epoch");
constexpr uint32_t kFileHeaderBytes = 80;
constexpr uint32_t kFrameHeaderBytes = 40;
constexpr uint32_t kFrameTag = 0x4d524641;  // "AFRM"
constexpr uint32_t kRecordHeaderBytes = 40;
constexpr uint32_t kRecordTag = 0x43524f41;  // "AORC"
constexpr uint32_t kWriterFramesPerPass = 16;
constexpr uint32_t kAofAlwaysMaxChains = 8;

enum AofIoRole : uint8_t { AofIoWrite = 1, AofIoSync = 2 };

struct AofControlWait {
    bool done = false;
    int result = 0;
};

struct AofIoRequest {
    AofIoRole role = AofIoWrite;
    int fd = -1;
    uint64_t offset = 0;
    uint64_t safe_offset = 0;
    size_t remaining = 0;
    iovec vectors[2]{};
    uint32_t vector_count = 0;
    uint32_t vector_index = 0;
    uint8_t header[kFileHeaderBytes]{};
    std::vector<std::array<uint8_t, kFrameHeaderBytes>> frame_headers;
    std::vector<std::unique_ptr<AofChunk>> chunks;
    std::vector<iovec> batch_vectors;
    AofIoRequest* batch_sync = nullptr;
    AofControlWait* waiter = nullptr;
    uint64_t sync_target = 0;
    std::vector<uint64_t> sync_sequences;
    bool contains_group_commit = false;
    bool everysec = false;
    bool had_short = false;
};

void consume_aof_iovecs(AofIoRequest& request, size_t bytes) {
    iovec* vectors = request.batch_vectors.empty() ? request.vectors : request.batch_vectors.data();
    while (request.vector_count && bytes >= vectors[request.vector_index].iov_len) {
        bytes -= vectors[request.vector_index].iov_len;
        request.vector_index++;
        request.vector_count--;
    }
    if (bytes && request.vector_count) {
        iovec& vector = vectors[request.vector_index];
        vector.iov_base = static_cast<uint8_t*>(vector.iov_base) + bytes;
        vector.iov_len -= bytes;
    }
}

io_uring_sqe* queue_aof_write(Ring& ring, AofIoRequest& request) {
    if (!request.vector_count) return nullptr;
    io_uring_sqe* sqe = ring.sqe();
    if (!sqe) return nullptr;
    iovec* vectors = request.batch_vectors.empty() ? request.vectors : request.batch_vectors.data();
    io_uring_prep_writev(sqe, request.fd, vectors + request.vector_index,
                         static_cast<unsigned>(request.vector_count), request.offset);
    sqe->user_data = ur_tag(UrKind::AofIo, &request);
    ring.note_owned_completion();
    return sqe;
}

io_uring_sqe* queue_aof_sync(Ring& ring, AofIoRequest& request, bool drain) {
    io_uring_sqe* sqe = ring.sqe();
    if (!sqe) return nullptr;
    io_uring_prep_fsync(sqe, request.fd, IORING_FSYNC_DATASYNC);
    // Never use IOSQE_IO_DRAIN on this shared ring: multishot accepts are deliberately permanent
    // earlier requests, so a drain can never issue. Ordering comes from the linked data write; a
    // tail sync without a current write targets only the already-completed written frontier.
    (void)drain;
    sqe->user_data = ur_tag(UrKind::AofIo, &request);
    ring.note_owned_completion();
    return sqe;
}

struct AofManifestData {
    std::string base_name;
    uint64_t base_sequence = 0;
    uint64_t base_epoch = 0;
    uint64_t base_commit = 0;
    uint64_t base_size = 0;
    uint64_t rewrite_base_size = 0;
    std::vector<std::pair<uint64_t, std::string>> increments;
    std::vector<std::vector<uint32_t>> increment_starts;
};

bool parse_sequence_starts(const std::string& text, std::vector<uint32_t>& starts) {
    size_t begin = 0;
    while (begin < text.size()) {
        const size_t end = text.find(',', begin);
        const std::string field =
            text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (field.empty()) return false;
        char* tail = nullptr;
        errno = 0;
        const unsigned long value = std::strtoul(field.c_str(), &tail, 10);
        if (errno || !tail || *tail || value > UINT32_MAX) return false;
        starts.push_back(static_cast<uint32_t>(value));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return !starts.empty();
}

std::string aof_segment_name(const std::string& basename, uint64_t sequence) {
    return basename + "." + std::to_string(sequence) + ".incr.tomo";
}

std::string aof_base_name(const std::string& basename, uint64_t sequence) {
    return basename + "." + std::to_string(sequence) + ".base.tomo";
}

// Wall-clock milliseconds come from core/signal.h's now_realtime_ms(): one definition tree-wide,
// because anything compared against a key deadline must share its clock.
int64_t monotonic_ms() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool plain_name(const char* value) { return value && *value && !std::strchr(value, '/'); }

bool write_counted(int fd, const uint8_t* bytes, size_t length, uint64_t& offset) {
    while (length) {
        const ssize_t n = ::write(fd, bytes, length);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        bytes += n;
        length -= static_cast<size_t>(n);
        offset += static_cast<uint64_t>(n);
    }
    return true;
}

bool write_frame_counted(int fd, const uint8_t* header, size_t header_length,
                         const uint8_t* payload, size_t payload_length, uint64_t& offset) {
    iovec vectors[2] = {
        {const_cast<uint8_t*>(header), header_length},
        {const_cast<uint8_t*>(payload), payload_length},
    };
    size_t first = 0;
    while (first != 2) {
        const ssize_t n = ::writev(fd, vectors + first, static_cast<int>(2 - first));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<uint64_t>(n);
        size_t consumed = static_cast<size_t>(n);
        while (first != 2 && consumed >= vectors[first].iov_len) {
            consumed -= vectors[first].iov_len;
            first++;
        }
        if (first != 2 && consumed) {
            vectors[first].iov_base = static_cast<uint8_t*>(vectors[first].iov_base) + consumed;
            vectors[first].iov_len -= consumed;
        }
    }
    return true;
}

bool read_file(int fd, std::vector<uint8_t>& out, std::string& error) {
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) {
        error = "could not stat AOF";
        return false;
    }
    try {
        out.resize(static_cast<size_t>(st.st_size));
    } catch (const std::bad_alloc&) {
        error = "out of memory reading AOF";
        return false;
    }
    size_t offset = 0;
    while (offset < out.size()) {
        const ssize_t n =
            ::pread(fd, out.data() + offset, out.size() - offset, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            error = "short AOF read";
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

// Redis sdscatrepr spelling, paired with the existing sdssplitargs-compatible
// CONFIG lexer. Leave ordinary legacy names bare so existing manifests/readers
// keep their spelling; whitespace, quotes and binary bytes round-trip exactly.
std::string manifest_name(const std::string& name) {
    bool quote = false;
    for (unsigned char c : name)
        quote |= c <= ' ' || c >= 127 || c == '"' || c == '\'' || c == '\\';
    if (!quote) return name;
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : name) {
        switch (c) {
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\a':
                out += "\\a";
                break;
            case '\b':
                out += "\\b";
                break;
            default:
                if (c >= 32 && c < 127)
                    out.push_back(static_cast<char>(c));
                else {
                    out += "\\x";
                    out.push_back(hex[c >> 4]);
                    out.push_back(hex[c & 15]);
                }
        }
    }
    out.push_back('"');
    return out;
}

bool read_manifest(const std::string& path, bool& exists, AofManifestData& manifest,
                   std::string& error) {
    exists = false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return true;
        error = "could not open AOF manifest";
        return false;
    }
    exists = true;
    std::vector<uint8_t> bytes;
    if (!read_file(fd, bytes, error)) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    std::string text(bytes.begin(), bytes.end());
    std::istringstream input(text);
    std::string line;
    if (!std::getline(input, line) || line != "TOMOAOF-MANIFEST 1") {
        error = "invalid AOF manifest header";
        return false;
    }
    bool saw_base = false;
    bool saw_rewrite_size = false;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        if (!cfg_split_args(line.c_str(), fields)) {
            // Version-1 writers used bare >> tokens. A previously valid name
            // can contain a literal quote before its .N.base/incr suffix. Keep
            // those legacy entries loadable; the strict field/count checks
            // below still reject a whitespace-split or incomplete entry.
            fields.clear();
            std::istringstream legacy(line);
            std::string field;
            while (legacy >> field) fields.push_back(std::move(field));
            if (fields.empty() || fields[0] != "file") {
                error = "invalid AOF manifest quoting";
                return false;
            }
        }
        if (fields.empty()) continue;
        const auto number = [&](size_t index, uint64_t& value) {
            if (index >= fields.size() || fields[index].empty()) return false;
            const std::string& text = fields[index];
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
        };
        if (fields[0] == "file") {
            uint64_t sequence = 0;
            if (fields.size() < 6 || fields[2] != "seq" || fields[4] != "type" ||
                !number(3, sequence) || !sequence || !plain_name(fields[1].c_str()) ||
                fields[1].find('\0') != std::string::npos) {
                error = "invalid AOF manifest file entry";
                return false;
            }
            const std::string& name = fields[1];
            if (fields[5] == "b") {
                uint64_t epoch = 0, commit = 0, size = 0;
                if (saw_base || fields.size() != 12 || fields[6] != "epoch" ||
                    fields[8] != "commit" || fields[10] != "size" || !number(7, epoch) ||
                    !number(9, commit) || !number(11, size)) {
                    error = "invalid AOF manifest base entry";
                    return false;
                }
                saw_base = true;
                manifest.base_name = name;
                manifest.base_sequence = sequence;
                manifest.base_epoch = epoch;
                manifest.base_commit = commit;
                manifest.base_size = size;
            } else if (fields[5] == "i") {
                std::vector<uint32_t> starts;
                if (fields.size() != 8 || fields[6] != "start" ||
                    !parse_sequence_starts(fields[7], starts)) {
                    error = "invalid AOF manifest increment entry";
                    return false;
                }
                manifest.increments.emplace_back(sequence, name);
                manifest.increment_starts.push_back(std::move(starts));
            } else {
                error = "invalid AOF manifest file type";
                return false;
            }
        } else if (fields[0] == "rewrite-base-size") {
            uint64_t size = 0;
            if (saw_rewrite_size || fields.size() != 2 || !number(1, size)) {
                error = "invalid AOF manifest rewrite size";
                return false;
            }
            saw_rewrite_size = true;
            manifest.rewrite_base_size = size;
        } else {
            error = "unknown AOF manifest entry";
            return false;
        }
    }
    if (!saw_rewrite_size) {
        error = "AOF manifest has no rewrite base size";
        return false;
    }
    if (manifest.increments.empty()) {
        error = "AOF manifest has no increment file";
        return false;
    }
    std::unordered_set<std::string> names;
    if (!manifest.base_name.empty()) names.insert(manifest.base_name);
    for (const auto& increment : manifest.increments) {
        if (!names.insert(increment.second).second) {
            error = "AOF manifest repeats a file name";
            return false;
        }
    }
    for (size_t i = 1; i < manifest.increments.size(); i++) {
        if (manifest.increments[i].first != manifest.increments[i - 1].first + 1) {
            error = "AOF manifest increment sequences are not contiguous";
            return false;
        }
    }
    return true;
}

const char* hook_error(SnapshotHookStatus status) {
    switch (status) {
        case SnapshotHookStatus::Unsupported:
            return "AOF contains an unsupported value type";
        case SnapshotHookStatus::Corrupt:
            return "corrupt AOF type payload";
        case SnapshotHookStatus::Oom:
            return "out of memory loading AOF";
        case SnapshotHookStatus::Ok:
            break;
    }
    return "AOF type hook failed";
}

bool parse_record_bounds(const std::vector<uint8_t>& section, size_t pos, AofRecordKind& kind,
                         uint8_t& type, uint8_t& encoding, uint32_t& key_len, uint64_t& payload_len,
                         int64_t& expire, uint64_t& group, size_t& next, std::string& error) {
    if (section.size() - pos < kRecordHeaderBytes) {
        error = "truncated AOF record";
        return false;
    }
    const uint8_t* h = section.data() + pos;
    if (snapshot_get_u32(h) != kRecordTag || h[7] != 1 ||
        (snapshot_get_u32(h + 12) & 0xff00ffffu) != kRecordHeaderBytes) {
        error = "invalid AOF record header";
        return false;
    }
    kind = static_cast<AofRecordKind>(h[4]);
    type = h[5];
    encoding = h[6];
    key_len = snapshot_get_u32(h + 8);
    payload_len = snapshot_get_u64(h + 16);
    expire = static_cast<int64_t>(snapshot_get_u64(h + 24));
    group = snapshot_get_u64(h + 32);
    const uint64_t remaining = static_cast<uint64_t>(section.size() - pos - kRecordHeaderBytes);
    if (payload_len > UINT32_MAX || remaining < static_cast<uint64_t>(key_len) + payload_len) {
        error = "invalid AOF record lengths";
        return false;
    }
    next = pos + kRecordHeaderBytes + key_len + static_cast<size_t>(payload_len);
    return true;
}

// A record larger than one frame keeps its owner inside one command for many frames, while
// post_chunk only PREPARES the writer's 0->1 edge wake on the owner's ring. Submit that wake
// with the frame that raised it, not when a full channel next makes the owner spin (F4).
void submit_large_frame_wake(AofOwnerContext* context) {
    if (context && context->ring && context->ring->sq_ready()) context->ring->submit_and_reap();
}

}  // namespace

std::string aof_directory_path(const Config& config) {
    const char* dir = config.dir && *config.dir ? config.dir : ".";
    const char* appenddir =
        plain_name(config.appenddirname) ? config.appenddirname : "appendonlydir";
    return std::string(dir) + "/" + appenddir;
}

std::string aof_file_path(const Config& config) {
    const char* filename =
        plain_name(config.appendfilename) ? config.appendfilename : "appendonly.aof";
    return aof_directory_path(config) + "/" + aof_segment_name(filename, 1);
}

#if TOMO_STRICT_BUILD
namespace {
// strict13aof: the open commit-order unit of this owner thread (at most one: a unit spans one
// command's AOF epilogue on one producer). Trivially constructible, so no TLS init hook.
struct AofUnitState {
    const AofProducer* producer;
    uint32_t records;
    uint32_t staged;  // the unit's chunks sealed into staged_ (the last items there)
    uint64_t slot;
};
thread_local constinit AofUnitState aof_unit{nullptr, 0, 0, 0};
}  // namespace
#endif

void AofProducer::init(AofManager* manager, int32_t sid, uint32_t next_sequence) {
    manager_ = manager;
    sid_ = sid;
    sequence_ = next_sequence;
}

bool AofProducer::enabled() const { return manager_ && manager_->recording(); }

std::unique_ptr<AofChunk> AofProducer::make_chunk(uint32_t flags, uint64_t ticket) {
    try {
        auto chunk = std::make_unique<AofChunk>();
        chunk->sid = sid_;
        chunk->flags = flags;
        // Before post_chunk assigns a transport sequence, this owner-private word holds the
        // plain record's commit ticket. It is staging metadata, never a new on-disk field.
        chunk->post_sequence = ticket;
        chunk->bytes.reserve(kAofChunkBytes);
        manager_->note_buffered(sid_);
        return chunk;
    } catch (const std::bad_alloc&) {
        if (manager_)
            manager_->/* TOMO_TOOL_BIND fail */ fail("out of memory allocating AOF chunk");
        return nullptr;
    }
}

std::unique_ptr<AofChunk> AofProducer::make_group_chunk(uint32_t flags) {
    try {
        auto chunk = std::make_unique<AofChunk>();
        chunk->sid = sid_;
        chunk->flags = flags;
        chunk->bytes.reserve(kAofChunkBytes);
        manager_->note_buffered(sid_);
        return chunk;
    } catch (const std::bad_alloc&) {
        if (manager_) manager_->fail("out of memory allocating AOF group chunk");
        return nullptr;
    }
}

bool AofProducer::group_seal(PendingGroup& group, uint32_t flags) {
    if (!group.build) return true;
    group.build->flags |= flags;
    try {
        group.chunks.push_back(std::move(group.build));
    } catch (const std::bad_alloc&) {
        if (manager_) manager_->fail("out of memory retaining AOF group chunk");
        return false;
    }
    return true;
}

bool AofProducer::group_emit(PendingGroup& group, const uint8_t* bytes, uint64_t length,
                             bool large) {
    while (length) {
        if (!group.build) {
            group.build = make_group_chunk(
                large && group.chunks.empty() ? static_cast<uint32_t>(AofFrameLargeBegin) : 0);
            if (!group.build) return false;
        }
        const size_t room = kAofChunkBytes - group.build->bytes.size();
        if (!room) {
            if (!group_seal(group, 0)) return false;
            continue;
        }
        const size_t take = static_cast<size_t>(std::min<uint64_t>(length, room));
        try {
            group.build->bytes.insert(group.build->bytes.end(), bytes, bytes + take);
        } catch (const std::bad_alloc&) {
            if (manager_) manager_->fail("out of memory staging AOF group bytes");
            return false;
        }
        bytes += take;
        length -= take;
        if (large && group.build->bytes.size() == kAofChunkBytes && length)
            if (!group_seal(group, 0)) return false;
    }
    return true;
}

bool AofProducer::record_group_bytes(PendingGroup& group, AofRecordKind kind, uint8_t type,
                                     uint8_t encoding, Slice key, int64_t expire_at_ms,
                                     const SnapshotTypeHooks* hooks, SnapshotSaveCursor* cursor,
                                     const uint8_t* raw, uint64_t raw_size) {
    const uint64_t payload_len = cursor ? cursor->total : raw_size;
    if (payload_len > UINT32_MAX || payload_len > UINT64_MAX - kRecordHeaderBytes - key.n) {
        if (manager_) manager_->fail("AOF group record is too large");
        return false;
    }
    const uint64_t total = kRecordHeaderBytes + static_cast<uint64_t>(key.n) + payload_len;
    const bool large = total > kAofChunkBytes;
    if (large) {
        if (!group_seal(group, 0)) return false;
    } else if (group.build && group.build->bytes.size() + total > kAofChunkBytes) {
        if (!group_seal(group, 0)) return false;
    }
    if (!group.build) {
        group.build = make_group_chunk(large ? static_cast<uint32_t>(AofFrameLargeBegin) : 0);
        if (!group.build) return false;
    }
    // The fixed header always begins in one frame, so the owner can patch the final live ticket
    // after the visibility publish without touching another owner's staging memory.
    if (kAofChunkBytes - group.build->bytes.size() < kRecordHeaderBytes) {
        if (!group_seal(group, 0)) return false;
        group.build = make_group_chunk(large ? static_cast<uint32_t>(AofFrameLargeBegin) : 0);
        if (!group.build) return false;
    }
    const uint32_t ticket_offset = static_cast<uint32_t>(group.build->bytes.size() + 32);
    try {
        group.build->group_ticket_offsets.push_back(ticket_offset);
    } catch (const std::bad_alloc&) {
        if (manager_) manager_->fail("out of memory staging AOF group ticket");
        return false;
    }

    uint8_t header[kRecordHeaderBytes] = {};
    snapshot_put_u32(header, kRecordTag);
    header[4] = static_cast<uint8_t>(kind);
    header[5] = type;
    header[6] = encoding;
    header[7] = 1;
    snapshot_put_u32(header + 8, key.n);
    snapshot_put_u32(header + 12, kRecordHeaderBytes | (key.ns << 16));
    snapshot_put_u64(header + 16, payload_len);
    snapshot_put_u64(header + 24, static_cast<uint64_t>(expire_at_ms));
    if (!group_emit(group, header, sizeof(header), large) ||
        !group_emit(group, reinterpret_cast<const uint8_t*>(key.p), key.n, large))
        return false;
    if (raw && !group_emit(group, raw, raw_size, large)) return false;

    if (hooks && cursor) {
        while (cursor->offset < cursor->total) {
            if (!group.build) {
                group.build = make_group_chunk();
                if (!group.build) return false;
            }
            size_t room = kAofChunkBytes - group.build->bytes.size();
            if (!room) {
                if (!group_seal(group, 0)) return false;
                continue;
            }
            const size_t capacity =
                static_cast<size_t>(std::min<uint64_t>(room, cursor->total - cursor->offset));
            const size_t old_size = group.build->bytes.size();
            try {
                group.build->bytes.resize(old_size + capacity);
            } catch (const std::bad_alloc&) {
                if (manager_) manager_->fail("out of memory staging AOF group value");
                return false;
            }
            size_t written = 0;
            const SnapshotHookStatus status =
                hooks->read_save(*cursor, group.build->bytes.data() + old_size, capacity, written);
            if (status != SnapshotHookStatus::Ok || written > capacity ||
                (written == 0 && cursor->offset < cursor->total)) {
                group.build->bytes.resize(old_size);
                if (manager_) manager_->fail("AOF group serialization failed");
                return false;
            }
            group.build->bytes.resize(old_size + written);
        }
    }
    if (large) {
        if (!group.build) return false;
        group.build->records = 1;
        return group_seal(group, AofFrameLargeEnd);
    }
    group.build->records++;
    return true;
}

bool AofProducer::begin_group(const std::shared_ptr<AofGroupDecision>& decision) {
    if (!enabled() || !decision) return !manager_ || !manager_->failed();
    if (active_group_) {
        manager_->fail("nested AOF group staging");
        return false;
    }
    if (build_ && !seal(0, nullptr)) return false;
    try {
        staged_.emplace_back();
        active_group_ = &staged_.back().group;
        active_group_->decision = decision;
        return true;
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory starting AOF group");
        return false;
    }
}

bool AofProducer::record_group_post_image_impl(FlatStore& store, uint64_t hash, Slice key,
                                               bool physical) {
    if (!active_group_) return false;
    PendingGroup& group = *active_group_;
    AtomicEntry* last = nullptr;
    if (store.atomic_pending_) {
        for (AtomicEntry* entry = store.atomic_pending_->head; entry; entry = entry->next)
            for (uint32_t i = 0; i < entry->count; ++i)
                if (store.atomic_entry_hash(*entry, i) == hash &&
                    store.atomic_entry_key(*entry, i).key_eq(key))
                    last = entry;
    }
    // EXEC supplies an origin to resolve its private overlay, including aborted children.
    // A pop or local script instead brackets an already-visible plain mutation: its later
    // GCMT ticket is an identity, not its MVCC rank. Preserve the actual mutation's rank/image.
    const bool plain_group =
        (physical || !store.atomic_read_origin_conn_id()) && (!last || !last->group_epoch);
    const uint64_t plain_ticket = plain_group ? staging_ticket(AofRecordKind::Put, 0, key) : 0;
    if (plain_group && last) physical = true;
    auto record = [&](AofRecordKind kind, KvObj* object, uint8_t encoding,
                      const SnapshotTypeHooks* hooks, SnapshotSaveCursor* cursor) {
        const bool ok = record_group_bytes(group, kind, object ? object->type : 0, encoding,
                                           object ? object->key() : key,
                                           object ? object->expire_at_ms() : -1, hooks, cursor);
        if (ok && plain_group) {
            // Zero selects the real group decision; ticket + 1 encodes a plain mutation rank.
            AofChunk& first = group.chunks.empty() ? *group.build : *group.chunks.front();
            if (!first.post_sequence || first.post_sequence > plain_ticket + 1)
                first.post_sequence = plain_ticket + 1;
        }
#if TOMO_STRICT_BUILD
        // strict13aof test seam (TOMO_AOF_ACK_WINDOW + DEBUG only): a fragment of a
        // persistfix:window: key holds this owner before its pass posts, like a plain record.
        if (ok) manager_->debug_arm_ack_window(manager_->server_->worker_of_shard(sid_), key);
#endif
        return ok;
    };
    KvObj* object = physical ? store.aof_physical(hash, key) : store.find(hash, key);
    if (!object) return record(AofRecordKind::GroupDel, nullptr, 0, nullptr, nullptr);
    const SnapshotTypeHooks& hooks = snapshot_type_hooks(static_cast<Type>(object->type));
    SnapshotSaveCursor cursor;
    uint8_t encoding = 0;
    if (!hooks.begin_save || !hooks.read_save ||
        hooks.begin_save(*object, cursor, encoding) != SnapshotHookStatus::Ok) {
        manager_->fail("AOF group type serialization failed");
        return false;
    }
    return record(AofRecordKind::GroupPut, object, encoding, &hooks, &cursor);
}

bool AofProducer::record_group_post_image(FlatStore& store, uint64_t hash, Slice key) {
    return record_group_post_image_impl(store, hash, key, true);
}

bool AofProducer::record_group_visible_post_image(FlatStore& store, uint64_t hash, Slice key) {
    return record_group_post_image_impl(store, hash, key, false);
}

bool AofProducer::finish_group() {
    if (!active_group_) return false;
    PendingGroup& group = *active_group_;
    bool ok = group_seal(group, 0);
    if (group.chunks.empty()) {
        if (manager_) manager_->fail("AOF group has no fragments");
        ok = false;
    } else {
        group.chunks.back()->group_fragment_last = true;
    }
    active_group_ = nullptr;
    return ok;
}

bool AofProducer::make_ready(std::unique_ptr<AofChunk> chunk) {
    if (!chunk) return true;
    chunk->sid = sid_;
    chunk->sequence = sequence_++;
    chunk->post_sequence =
        0;  // Drop staging rank before post_chunk allocates its transport ordinal.
    try {
        ready_.push_back(std::move(chunk));
        return true;
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory publishing AOF chunk");
        return false;
    }
}

bool AofProducer::resolve_groups() {
    if (active_group_) return false;
    if (staged_.empty()) return true;
    // A terminal allocation/publish error may leave already-moved entries in this window.
    // Shutdown still calls flush; never traverse those entries again after fail().
    if (manager_->failed()) return false;
    // Install order is not commit order: a foreign plain writer can commit below an undecided
    // group, and two groups can install in opposite orders on their participants. An undecided
    // AOF decision can even have an already-published live ticket, so do not treat zero as a
    // promise of a future, larger ticket. Retain the staging window until its decisions exist.
    // The existing owner completion fence already waits for every producer to have no pending
    // bytes (ExLoopT::aof_flush_pass); command execution and that reply rule are unchanged.
    for (auto& item : staged_) {
        if (!item.plain && !item.group.decision->aborted.load(std::memory_order_acquire) &&
            !item.group.decision->ticket.load(std::memory_order_acquire))
            return true;
    }
    std::vector<StagedItem*> ordered;
    try {
        ordered.reserve(staged_.size());
        for (auto& item : staged_) ordered.push_back(&item);
        const auto rank = [](const StagedItem* item) {
            if (item->plain) return item->plain->post_sequence;
            const auto& group = item->group;
            if (!group.chunks.empty() && group.chunks.front()->post_sequence)
                return group.chunks.front()->post_sequence - 1;
            return group.decision->ticket.load(std::memory_order_relaxed);
        };
        std::stable_sort(ordered.begin(), ordered.end(),
                         [&](const auto* a, const auto* b) { return rank(a) < rank(b); });
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory ordering AOF staging window");
        return false;
    }
    for (StagedItem* next : ordered) {
        StagedItem& item = *next;
        if (item.plain) {
            if (!make_ready(std::move(item.plain))) return false;
            continue;
        }
        PendingGroup& group = item.group;
        if (group.decision->aborted.load(std::memory_order_acquire)) {
            continue;
        }
        const uint64_t ticket = group.decision->ticket.load(std::memory_order_acquire);
        for (auto& chunk : group.chunks) {
            chunk->group = group.decision;
            for (uint32_t offset : chunk->group_ticket_offsets) {
                if (offset + sizeof(uint64_t) > chunk->bytes.size()) {
                    manager_->fail("invalid AOF group ticket offset");
                    return false;
                }
                snapshot_put_u64(chunk->bytes.data() + offset, ticket);
            }
            if (!make_ready(std::move(chunk))) return false;
        }
    }
    staged_.clear();
    return true;
}

bool AofProducer::post_ready(AofOwnerContext& context) {
    if (!manager_ || !context.ring || !context.signals) return false;
    while (!ready_.empty()) {
        std::unique_ptr<AofChunk>& chunk = ready_.front();
        if (!manager_->post_chunk(context.producer, chunk, *context.ring, *context.signals))
            return false;
        ready_.erase(ready_.begin());
    }
    return true;
}

bool AofProducer::seal(uint32_t flags, AofOwnerContext* context) {
    if (!build_) return true;
    build_->flags |= flags;
    try {
        if (staged_.empty()) {
            if (!make_ready(std::move(build_))) return false;
        } else {
            staged_.emplace_back();
            staged_.back().plain = std::move(build_);
#if TOMO_STRICT_BUILD
            if (aof_unit.producer == this && aof_unit.records) aof_unit.staged++;
#endif
        }
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory retaining ordered AOF chunk");
        return false;
    }
    if (!context) return true;
    while (!post_ready(*context)) {
        if (!manager_ || manager_->failed()) return false;
        manager_->drain_for_producer(context->producer, *context->ring);
        context->ring->submit_and_reap();
        std::this_thread::yield();
    }
    return true;
}

bool AofProducer::emit(const uint8_t* bytes, uint64_t length, bool large, AofOwnerContext* context,
                       uint64_t ticket) {
    while (length) {
        if (!build_) {
            // record_bytes marked the first frame; emit only allocates continuations.
            build_ = make_chunk(0, ticket);
            if (!build_) return false;
        }
        const size_t room = kAofChunkBytes - build_->bytes.size();
        if (!room) {
            if (!seal(0, context)) return false;
            if (large) submit_large_frame_wake(context);
            build_ = make_chunk(0, ticket);
            if (!build_) return false;
            continue;
        }
        const size_t take = static_cast<size_t>(std::min<uint64_t>(length, room));
        try {
            build_->bytes.insert(build_->bytes.end(), bytes, bytes + take);
        } catch (const std::bad_alloc&) {
            if (manager_) manager_->fail("out of memory staging AOF bytes");
            return false;
        }
        bytes += take;
        length -= take;
        if (large && build_->bytes.size() == kAofChunkBytes && length) {
            if (!seal(0, context)) return false;
            submit_large_frame_wake(context);
        }
    }
    return true;
}

bool AofProducer::maybe_timestamp(int64_t now_ms, AofOwnerContext* context) {
    if (!manager_ || !manager_->timestamp_enabled()) return true;
    const int64_t second = now_ms / 1000;
    if (second == timestamp_second_) return true;
    timestamp_second_ = second;
    return record_bytes(AofRecordKind::Timestamp, 0, 0, Slice(), -1, static_cast<uint64_t>(second),
                        nullptr, 0, nullptr, nullptr, context);
}

uint64_t AofProducer::staging_ticket(AofRecordKind kind, uint8_t type, Slice key) const {
    if (staged_.empty()) return 0;
    Server& server = *manager_->server_;
    FlatStore& store = server.shard(sid_).store();
    // Unversioned keys cannot overlap an installed candidate. The drawn frontier places their
    // post-images before any group subsequently installed on this owner. Versioned writes use
    // their actual ticket: a remote group may have drawn a newer one while this command ran.
    uint64_t ticket = server.atomic_commit_drawn();
    if (!store.atomic_pending_) return ticket;
    const bool flush = kind == AofRecordKind::Flush;
    const uint64_t hash = FlatStore::hash_key(key);
    for (AtomicEntry* entry = store.atomic_pending_->head; entry; entry = entry->next) {
        for (uint32_t i = 0; i < entry->count; ++i) {
            const Slice candidate = store.atomic_entry_key(*entry, i);
            const bool matches =
                flush ? (!type || candidate.ns == key.ns)
                      : (store.atomic_entry_hash(*entry, i) == hash && candidate.key_eq(key));
            if (!matches) continue;
            const uint64_t epoch = atomic_epoch(*entry);
            if (epoch && epoch != kAtomicCancelledEpoch) ticket = epoch;
        }
    }
    return ticket;
}

bool AofProducer::record_bytes(AofRecordKind kind, uint8_t type, uint8_t encoding, Slice key,
                               int64_t expire_at_ms, uint64_t group, const uint8_t* payload,
                               uint64_t payload_len, const SnapshotTypeHooks* hooks,
                               SnapshotSaveCursor* cursor, AofOwnerContext* context) {
    if (!manager_ || manager_->failed()) return false;
    if (kind != AofRecordKind::Timestamp && manager_->timestamp_enabled() &&
        !maybe_timestamp(now_realtime_ms(), context))
        return false;
    if (payload_len > UINT32_MAX || payload_len > UINT64_MAX - kRecordHeaderBytes - key.n) {
        manager_->fail("AOF record is too large");
        return false;
    }
    const uint64_t total = kRecordHeaderBytes + static_cast<uint64_t>(key.n) + payload_len;
    const bool large = total > kAofChunkBytes;
#if TOMO_STRICT_BUILD
    uint64_t ticket = staging_ticket(kind, type, key);
    // strict13aof: a plain record (Put/Del/Flush/DatabaseMap) takes its commit-order slot here,
    // while its command still holds this owner: before the write is performed for its connection
    // (wake_successor follows the epilogue) and before any later task of this owner can read it.
    // The slot travels in the record's group field, which plain records never used (0). Inside a
    // unit every record takes the unit's slot, marked joined; the unit's end marker carries it.
    uint64_t slot = 0;
    const bool unit_end = kind == AofRecordKind::Timestamp && type == kAofUnitEndType;
    if (aof_unit.producer == this && (unit_end || (!group && kind != AofRecordKind::Timestamp))) {
        if (!aof_unit.records && !unit_end) {
            // A unit starts in a chunk of its own, so one rank can cover all of its chunks.
            if (build_ && !seal(0, context)) return false;
            aof_unit.slot = manager_->reserve_order_slot();
        }
        if (unit_end) {
            slot = group;
        } else {
            aof_unit.records++;
            group = aof_unit.slot | kAofUnitJoined;
        }
        // Inside a unit a rank change raises the unit chunk's rank instead of sealing it.
        if (build_ && build_->post_sequence != ticket) {
            ticket = std::max(build_->post_sequence, ticket);
            build_->post_sequence = ticket;
        }
    } else if (!group && kind != AofRecordKind::Timestamp) {
        slot = manager_->reserve_order_slot();
        group = slot;
    }
#else
    const uint64_t ticket = staging_ticket(kind, type, key);
#endif
    if (build_ && build_->post_sequence != ticket && !seal(0, context)) return false;
    if (large) {
        if (!seal(0, context)) return false;
    } else if (build_ && build_->bytes.size() + total > kAofChunkBytes) {
        if (!seal(0, context)) return false;
    }
    if (!build_) {
        build_ = make_chunk(large ? static_cast<uint32_t>(AofFrameLargeBegin) : 0, ticket);
        if (!build_) return false;
    }

    uint8_t header[kRecordHeaderBytes] = {};
    snapshot_put_u32(header, kRecordTag);
    header[4] = static_cast<uint8_t>(kind);
    header[5] = type;
    header[6] = encoding;
    header[7] = 1;
    snapshot_put_u32(header + 8, key.n);
    snapshot_put_u32(header + 12, kRecordHeaderBytes | (key.ns << 16));
    snapshot_put_u64(header + 16, payload_len);
    snapshot_put_u64(header + 24, static_cast<uint64_t>(expire_at_ms));
    snapshot_put_u64(header + 32, group);
    if (!emit(header, sizeof(header), large, context, ticket) ||
        !emit(reinterpret_cast<const uint8_t*>(key.p), key.n, large, context, ticket))
        return false;

    if (hooks && cursor) {
        while (cursor->offset < cursor->total) {
            if (!build_) {
                build_ = make_chunk(0, ticket);
                if (!build_) return false;
            }
            size_t room = kAofChunkBytes - build_->bytes.size();
            if (!room) {
                if (!seal(0, context)) return false;
                if (large) submit_large_frame_wake(context);
                build_ = make_chunk(0, ticket);
                if (!build_) return false;
                room = kAofChunkBytes;
            }
            const size_t capacity =
                static_cast<size_t>(std::min<uint64_t>(room, cursor->total - cursor->offset));
            const size_t old_size = build_->bytes.size();
            try {
                build_->bytes.resize(old_size + capacity);
            } catch (const std::bad_alloc&) {
                manager_->fail("out of memory staging AOF value");
                return false;
            }
            size_t written = 0;
            const SnapshotHookStatus status =
                hooks->read_save(*cursor, build_->bytes.data() + old_size, capacity, written);
            if (status != SnapshotHookStatus::Ok || written > capacity ||
                (written == 0 && cursor->offset < cursor->total)) {
                build_->bytes.resize(old_size);
                manager_->fail("AOF type serialization failed");
                return false;
            }
            build_->bytes.resize(old_size + written);
        }
    } else if (payload_len && !emit(payload, payload_len, large, context, ticket)) {
        return false;
    }

    if (context && kind != AofRecordKind::Timestamp && !receipt(context->client_id)) return false;
#if TOMO_STRICT_BUILD
    if (slot) {
        if (!build_) return false;
        try {
            build_->slots.push_back(slot);  // the chunk holding the record's last byte
        } catch (const std::bad_alloc&) {
            manager_->fail("out of memory retaining an AOF order slot");
            return false;
        }
    }
#endif
    if (large) {
        if (!build_) return false;
        build_->records = 1;
        return seal(AofFrameLargeEnd, context);
    }
    build_->records++;
    return true;
}

bool AofProducer::receipt(uint64_t client_id) {
    return !client_id || (build_ && manager_->attach_receipt(*build_, client_id));
}

bool AofProducer::record_post_image_impl(FlatStore& store, uint64_t hash, Slice key,
                                         AofOwnerContext* context, uint64_t group) {
    if (!enabled()) return true;
    AtomicEntry* physical = nullptr;
    if (!group && store.atomic_pending_) {
        for (AtomicEntry* entry = store.atomic_pending_->head; entry; entry = entry->next)
            for (uint32_t i = 0; i < entry->count; ++i)
                if (store.atomic_entry_hash(*entry, i) == hash &&
                    store.atomic_entry_key(*entry, i).key_eq(key))
                    physical = entry;
    }
    // Pair a plain ticket with that plain write's image. A remote group can commit between
    // the handler and this callback; logical find() would then copy the group's winner into
    // an ungrouped record, leaking one key if recovery subsequently lacks that group's GCMT.
    // If the physical owner is still a group, the command made no plain install (for example
    // the outer OOM gate refused it). Its already-staged group image needs no duplicate Put.
    if (physical && physical->group_epoch) return true;
    KvObj* object = physical ? store.aof_physical(hash, key) : store.find(hash, key);
    if (!object) {
        const AofRecordKind kind = group ? AofRecordKind::GroupDel : AofRecordKind::Del;
        return record_bytes(kind, 0, 0, key, -1, group, nullptr, 0, nullptr, nullptr, context);
    }
    const SnapshotTypeHooks& hooks = snapshot_type_hooks(static_cast<Type>(object->type));
    SnapshotSaveCursor cursor;
    uint8_t encoding = 0;
    if (!hooks.begin_save || !hooks.read_save ||
        hooks.begin_save(*object, cursor, encoding) != SnapshotHookStatus::Ok) {
        manager_->fail("AOF type serialization failed");
        return false;
    }
    const AofRecordKind kind = group ? AofRecordKind::GroupPut : AofRecordKind::Put;
    return record_bytes(kind, object->type, encoding, object->key(), object->expire_at_ms(), group,
                        nullptr, cursor.total, &hooks, &cursor, context);
}

bool AofProducer::record_post_image(FlatStore& store, uint64_t hash, Slice key,
                                    AofOwnerContext& context, uint64_t group) {
    const bool ok = record_post_image_impl(store, hash, key, &context, group);
    if (manager_ && ok) manager_->debug_arm_ack_window(context.producer, key);
    return ok;
}

bool AofProducer::record_post_image_buffered(FlatStore& store, uint64_t hash, Slice key,
                                             uint64_t group) {
    return record_post_image_impl(store, hash, key, nullptr, group);
}

bool AofProducer::record_delete(Slice key, uint64_t group) {
    if (!enabled()) return true;
    const AofRecordKind kind = group ? AofRecordKind::GroupDel : AofRecordKind::Del;
    return record_bytes(kind, 0, 0, key, -1, group, nullptr, 0, nullptr, nullptr, nullptr);
}

bool AofProducer::record_flush(int physical_db, uint64_t client_id) {
    if (!enabled()) return true;
    return record_bytes(AofRecordKind::Flush, physical_db >= 0 ? 1 : 0, 0,
                        Slice(nullptr, 0, physical_db >= 0 ? physical_db : 0), -1, 0, nullptr, 0,
                        nullptr, nullptr, nullptr) &&
           receipt(client_id);
}

bool AofProducer::record_group_flush(int physical_db) {
    if (!enabled()) return true;
    return active_group_ &&
           record_group_bytes(*active_group_, AofRecordKind::GroupFlush, physical_db >= 0 ? 1 : 0,
                              0, Slice(nullptr, 0, physical_db >= 0 ? physical_db : 0), -1, nullptr,
                              nullptr, nullptr, 0);
}

bool AofProducer::record_database_map(const uint8_t* mapping, uint64_t client_id) {
    if (!enabled()) return true;
    return record_bytes(AofRecordKind::DatabaseMap, 0, 0, Slice(), -1, 0, mapping,
                        DatabaseMap::kPayloadBytes, nullptr, nullptr, nullptr) &&
           receipt(client_id);
}

bool AofProducer::record_group_database_map(const uint8_t* mapping) {
    if (!enabled()) return true;
    return active_group_ &&
           record_group_bytes(*active_group_, AofRecordKind::GroupDatabaseMap, 0, 0, Slice(), -1,
                              nullptr, nullptr, mapping, DatabaseMap::kPayloadBytes);
}

#if TOMO_STRICT_BUILD
void AofProducer::begin_unit() { aof_unit = AofUnitState{this, 0, 0, 0}; }

bool AofProducer::end_unit(AofOwnerContext* context) {
    if (aof_unit.producer != this) return true;
    bool ok = true;
    if (aof_unit.records && enabled()) {
        // The end marker completes the unit and carries its slot (the chunk holding it is the
        // last chunk of the unit, so the slot is written only once every record is).
        ok = record_bytes(AofRecordKind::Timestamp, kAofUnitEndType, 0, Slice(), -1, aof_unit.slot,
                          nullptr, 0, nullptr, nullptr, context);
        if (ok && context) ok = receipt(context->client_id);
        if (ok && aof_unit.staged && aof_unit.staged <= staged_.size()) {
            // Equal ranks keep the unit's chunks adjacent through resolve_groups' stable sort.
            uint64_t rank = build_ ? build_->post_sequence : 0;
            const size_t first = staged_.size() - aof_unit.staged;
            for (size_t index = first; index < staged_.size(); index++)
                if (staged_[index].plain)
                    rank = std::max(rank, staged_[index].plain->post_sequence);
            for (size_t index = first; index < staged_.size(); index++)
                if (staged_[index].plain) staged_[index].plain->post_sequence = rank;
            if (build_) build_->post_sequence = rank;
        }
    }
    aof_unit = AofUnitState{nullptr, 0, 0, 0};
    return ok;
}
#endif

bool AofProducer::flush(AofOwnerContext& context) {
    if (!manager_) return true;
    if (build_ && !seal(0, nullptr)) return false;
    if (!resolve_groups()) return false;
    return post_ready(context);
}

AofManager::~AofManager() {
    if (fd_ >= 0) ::close(fd_);
    discard_chunks();
}

bool AofManager::seed_snapshot(const Config& config, const std::string& path,
                               const SnapshotLoadPlan& snapshot, std::string& error) {
    // Called before Server::init and before any client can observe the loaded
    // snapshot. Publish a durable base + empty increment in one manifest switch.
    // In particular, never create the legacy .1.incr fallback: a crash before
    // the manifest rename must refuse recovery, not boot an empty legacy AOF.
    AofManager seed;
    seed.directory_path_ = aof_directory_path(config);
    seed.appendfilename_ = config.appendfilename;
    seed.manifest_path_ = seed.directory_path_ + "/" + seed.appendfilename_ + ".manifest";
    const std::string base_name = aof_base_name(seed.appendfilename_, 1);
    const std::string incr_name = aof_segment_name(seed.appendfilename_, 2);
    const std::string base_path = seed.directory_path_ + "/" + base_name;
    const std::string incr_path = seed.directory_path_ + "/" + incr_name;
    if (::mkdir(seed.directory_path_.c_str(), 0755) != 0 && errno != EEXIST) {
        error = "could not create AOF snapshot import directory";
        return false;
    }
    const int source = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (source < 0) {
        error = "could not open AOF snapshot import source";
        return false;
    }
    const int base = ::open(base_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (base < 0) {
        ::close(source);
        error = "could not create AOF snapshot import base (existing files preserved)";
        return false;
    }
    uint64_t base_size = 0;
    bool ok = true;
    std::array<uint8_t, kAofChunkBytes> bytes;
    while (ok) {
        const ssize_t count = ::read(source, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ok = count == 0;
            break;
        }
        ok = write_counted(base, bytes.data(), static_cast<size_t>(count), base_size);
    }
    if (::close(source) != 0) ok = false;
    if (::fsync(base) != 0) ok = false;
    if (::close(base) != 0) ok = false;
    if (!ok) {
        error = "could not persist AOF snapshot import base";
        return false;
    }

    seed.fd_ = ::open(incr_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (seed.fd_ < 0) {
        error = "could not create AOF snapshot import increment";
        return false;
    }
    uint8_t header[kFileHeaderBytes] = {};
    std::memcpy(header, kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(header + 8, persistence_routing_version(snapshot.shard_count));
    snapshot_put_u32(header + 12, kFileHeaderBytes);
    snapshot_put_u32(header + 16, snapshot.shard_count);
    snapshot_put_u32(header + 20, snapshot.hash_kind);
    snapshot_put_u64(header + 24, static_cast<uint64_t>(now_realtime_ms()));
    snapshot_put_u64(header + 32, snapshot.hash_seed);
    snapshot_put_u64(header + 40, snapshot.sip_k0);
    snapshot_put_u64(header + 48, snapshot.sip_k1);
    snapshot_put_u64(header + 64, snapshot_checksum(header, 64));
    if (!write_counted(seed.fd_, header, sizeof(header), seed.file_offset_) ||
        ::fsync(seed.fd_) != 0) {
        error = "could not persist AOF snapshot import increment";
        return false;
    }
    // Make the appenddirname entry durable too. persist_manifest syncs the
    // directory containing its children after publishing the manifest itself.
    const int parent = ::open(config.dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) {
        error = "could not open snapshot import parent directory";
        return false;
    }
    ok = ::fsync(parent) == 0;
    if (::close(parent) != 0) ok = false;
    if (!ok) {
        error = "could not sync snapshot import parent directory";
        return false;
    }
    return seed.persist_manifest(base_name, 1, snapshot.epoch, 0, base_size,
                                 base_size + sizeof(header), {{2, incr_name}},
                                 {std::vector<uint32_t>(snapshot.shard_count, 0)}, error);
}

void AofManager::init(Server& server, const Config& config, uint32_t nthreads, uint32_t nshards,
                      uint32_t writer_tid, const AofReplayPlan* replay, bool runtime) {
    server_ = &server;
    runtime_enabling_ = runtime;
    configured_ = config.appendonly;
    engine_ = persistence_engine(config);
    fsync_policy_.store(config.appendfsync, std::memory_order_relaxed);
    auto_rewrite_percentage_.store(config.auto_aof_rewrite_percentage, std::memory_order_relaxed);
    auto_rewrite_min_size_.store(config.auto_aof_rewrite_min_size, std::memory_order_relaxed);
    timestamp_enabled_.store(config.aof_timestamp_enabled, std::memory_order_relaxed);
    if (!configured_) return;
    nthreads_ = nthreads;
    nshards_ = nshards;
    writer_tid_ = writer_tid;
    directory_path_ = aof_directory_path(config);
    appendfilename_ = plain_name(config.appendfilename) ? config.appendfilename : "appendonly.aof";
    manifest_path_ = directory_path_ + "/" + appendfilename_ + ".manifest";
    AofManifestData manifest;
    bool manifest_exists = false;
    std::string manifest_error;
    if (!read_manifest(manifest_path_, manifest_exists, manifest, manifest_error)) {
        fail(manifest_error.c_str());
        return;
    }
    if (manifest_exists) {
        base_name_ = manifest.base_name;
        base_sequence_ = manifest.base_sequence;
        base_epoch_ = manifest.base_epoch;
        base_commit_ = manifest.base_commit;
        base_size_.store(manifest.base_size, std::memory_order_relaxed);
        rewrite_base_size_.store(manifest.rewrite_base_size, std::memory_order_relaxed);
        increments_ = manifest.increments;
        increment_starts_ = manifest.increment_starts;
        active_incr_sequence_ = increments_.back().first;
        file_path_ = directory_path_ + "/" + increments_.back().second;
    } else {
        active_incr_sequence_ = 1;
        increments_.emplace_back(active_incr_sequence_,
                                 aof_segment_name(appendfilename_, active_incr_sequence_));
        increment_starts_.push_back(std::vector<uint32_t>(nshards_, 0));
        file_path_ = directory_path_ + "/" + increments_.back().second;
    }
    if (runtime) {
        // Until the new base is durable the previous manifest remains the
        // recovery authority. Never append to its increments after an OFF gap.
        if (!base_name_.empty()) rewrite_history_.push_back(base_name_);
        uint64_t sequence = std::max<uint64_t>(2, base_sequence_ + 1);
        for (const auto& old : increments_) {
            if (manifest_exists) rewrite_history_.push_back(old.second);
            sequence = std::max(sequence, old.first + 1);
        }
        for (;;) {
            file_path_ = directory_path_ + "/" + aof_segment_name(appendfilename_, sequence);
            if (::access(file_path_.c_str(), F_OK) != 0) break;
            ++sequence;
        }
        active_incr_sequence_ = sequence;
        increments_ = {{sequence, aof_segment_name(appendfilename_, sequence)}};
        increment_starts_ = {std::vector<uint32_t>(nshards_, 0)};
    }
    chunk_in_ = std::make_unique<ChunkChan[]>(nthreads_);
    if (config.enable_debug_command != DebugCommandMode::No) {
        const char* window = std::getenv("TOMO_AOF_ACK_WINDOW");
        for (uint32_t tid = 0; tid < nthreads_; ++tid) chunk_in_[tid].debug_window = window;
    }
    next_sequence_.assign(nshards_, 0);
    if (replay && replay->next_sequence.size() == nshards_) next_sequence_ = replay->next_sequence;
    if (replay) {
        routing_upgrade_ = legacy_routing(replay->routing_version, nshards_);
        replayed_records_.store(replay->replayed_records, std::memory_order_relaxed);
        groups_skipped_.store(replay->groups_skipped, std::memory_order_relaxed);
        groups_committed_.store(replay->committed_groups.size(), std::memory_order_relaxed);
    }
    if (!runtime)
        server.restore_aof_ticket_floor(std::max(base_commit_, replay ? replay->ticket_floor : 0));
}

void Server::restore_aof_ticket_floor(uint64_t floor) {
    // Recovery has no live committers. Both the allocator and the visible cut
    // must start above every retained fragment, including groups without GCMT.
    commit_seq_.store(floor, std::memory_order_relaxed);
    atomic_commit_safe_.store(floor, std::memory_order_relaxed);
}

void AofManager::drain_for_producer(uint32_t producer, Ring&) {
    // AOF serialization runs after this owner's read-local captures have been
    // copied. A full channel must not pin its old QSBR epoch while the writer
    // waits for that same grace to reclaim an immutable replacement.
    if (server_ && server_->read_local_enabled() && producer < server_->nthreads())
        server_->thread(producer).refresh_read_local_quiescence(server_->read_local_epoch());
    if (!writer_is(producer)) return;
    ThreadCtx& writer = server_->thread(producer);
    Ring& ring = *writer_ring_.load(std::memory_order_acquire);
    // A fused writer cannot wait for its own full channel. Reap only persistence
    // CQEs here, and never start a snapshot in the middle of serializing a record.
    // Fused execution has a separate EX ring: outstanding writes/fsyncs belong
    // to the bound IO writer ring, even though both rings run on this thread.
    chunk_in_[producer].sealing_on_writer = true;
    writer_pass(writer, ring, true);
    ring.submit_and_reap();
    pump_io_completions(writer, ring);
    chunk_in_[producer].sealing_on_writer = false;
}

std::shared_ptr<AofGroupDecision> aof_create_group(AofManager& manager,
                                                   const std::vector<uint32_t>& participants,
                                                   uint64_t client_id) {
    if (!manager.recording() || participants.empty()) return nullptr;
    try {
        auto group = std::make_shared<AofGroupDecision>();
        group->client_id = client_id;
        group->participants = participants;
        std::sort(group->participants.begin(), group->participants.end());
        group->participants.erase(
            std::unique(group->participants.begin(), group->participants.end()),
            group->participants.end());
        group->dependencies.resize(group->participants.size());
        group->dependency_seen.assign(group->participants.size(), 0);
        for (size_t i = 0; i < group->participants.size(); i++)
            group->dependencies[i].sid = group->participants[i];
        return group;
    } catch (const std::bad_alloc&) {
        manager.fail("out of memory allocating AOF group decision");
        return nullptr;
    }
}

void aof_abort_group(const std::shared_ptr<AofGroupDecision>& group) {
    if (group) group->aborted.store(true, std::memory_order_release);
}

bool aof_commit_group(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                      uint64_t ticket, AofOwnerContext& context) {
    if (!group) return true;
    if (!ticket || group->aborted.load(std::memory_order_acquire)) return false;
    group->ticket.store(ticket, std::memory_order_release);
    bool expected = false;
    if (!group->commit_enqueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return true;
    std::unique_ptr<AofChunk> chunk;
    try {
        chunk = std::make_unique<AofChunk>();
        chunk->sid = -1;
        chunk->group = group;
        chunk->group_commit = true;
#if TOMO_STRICT_BUILD
        // Not reserved before the decision (a path without aof_prepare_commit): its slot is
        // drawn now, after the ticket, as the GCMT's post sequence was before strict13aof.
        chunk->slots.push_back(manager.reserve_order_slot());
#endif
        if (!manager.attach_receipt(*chunk, group->client_id)) return false;
    } catch (const std::bad_alloc&) {
        manager.fail("out of memory allocating AOF GCMT");
        return false;
    }
    while (!manager.post_chunk(context.producer, chunk, *context.ring, *context.signals)) {
        if (manager.failed()) return false;
        manager.drain_for_producer(context.producer, *context.ring);
        context.ring->submit_and_reap();
        std::this_thread::yield();
    }
    return true;
}

#if TOMO_STRICT_BUILD
bool aof_prepare_commit(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                        AofOwnerContext& context) {
    if (!group || group->aborted.load(std::memory_order_acquire) ||
        group->ticket.load(std::memory_order_acquire))
        return true;
    bool expected = false;
    if (!group->commit_enqueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return true;
    std::unique_ptr<AofChunk> chunk;
    try {
        chunk = std::make_unique<AofChunk>();
        chunk->sid = -1;
        chunk->group = group;
        chunk->group_commit = true;
        // The group's commit-order slot: drawn before its ticket, so every write that can see
        // the group (or follow it on its connection) draws a larger slot.
        chunk->slots.push_back(manager.reserve_order_slot());
        if (!manager.attach_receipt(*chunk, group->client_id)) return false;
    } catch (const std::bad_alloc&) {
        manager.fail("out of memory allocating AOF GCMT");
        return false;
    }
    while (!manager.post_chunk(context.producer, chunk, *context.ring, *context.signals)) {
        if (manager.failed()) return false;
        manager.drain_for_producer(context.producer, *context.ring);
        context.ring->submit_and_reap();
        std::this_thread::yield();
    }
    return true;
}

void aof_abort_prepared(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                        Ring& ring) {
    if (!group) return;
    aof_abort_group(group);
    if (group->commit_enqueued.load(std::memory_order_acquire) && manager.recording())
        manager.nudge_writer(ring);
}
#endif

void AofManager::reply_write_error(Op& op, bool transaction) const {
    char message[512];
    const int error = last_write_errno_.load(std::memory_order_relaxed);
    std::snprintf(message, sizeof(message), "%sMISCONF Errors writing to the AOF file: %s",
                  transaction ? "EXECABORT Transaction discarded because of: " : "",
                  std::strerror(error ? error : EIO));
    reply_err(op.sink(), message);
}

bool AofManager::deny_command(Op& op) const {
    if (!command_metadata_write(op) && !op.cmd_name().eq_icase("ping")) return false;
    reply_write_error(op);
    return true;
}

void AofManager::fail(const char* message, int error) {
    int unset = 0;
    last_write_errno_.compare_exchange_strong(unset, error > 0 ? error : EIO,
                                              std::memory_order_relaxed);
    failed_.store(true, std::memory_order_release);
    std::fprintf(stderr, "AOF error: %s\n", message ? message : "AOF failure");
    if (fsync_policy() == AppendFsyncPolicy::Always &&
        (!runtime_enabling_ || writer_ready_.load(std::memory_order_acquire))) {
        std::fprintf(stderr,
                     "Can't recover from AOF write error when the AOF fsync policy "
                     "is 'always'. Exiting...\n");
        std::fflush(stderr);
        // A failed durability receipt can never become a successful reply. Do
        // not run graceful-save/destruction paths over concurrently live owners.
        ::_exit(1);
    }
    recording_.store(false, std::memory_order_release);
}

bool AofManager::write_header_normal() {
    uint8_t header[kFileHeaderBytes] = {};
    std::memcpy(header, kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(header + 8, persistence_routing_version(nshards_));
    snapshot_put_u32(header + 12, kFileHeaderBytes);
    snapshot_put_u32(header + 16, nshards_);
    snapshot_put_u32(header + 20, static_cast<uint32_t>(g_hash_kind));
    snapshot_put_u64(header + 24, static_cast<uint64_t>(now_realtime_ms()));
    snapshot_put_u64(header + 32, g_hash_seed);
    snapshot_put_u64(header + 40, g_sip_k0);
    snapshot_put_u64(header + 48, g_sip_k1);
    snapshot_put_u64(header + 64, snapshot_checksum(header, 64));
    return write_counted(fd_, header, sizeof(header), file_offset_);
}

bool AofManager::wait_control_write(ThreadCtx& writer, Ring& ring, int fd, const uint8_t* bytes,
                                    size_t length, uint64_t& offset) {
    if (length > kFileHeaderBytes) return false;
    auto* request = new (std::nothrow) AofIoRequest();
    if (!request) return false;
    AofControlWait wait;
    request->fd = fd;
    request->offset = offset;
    request->remaining = length;
    request->waiter = &wait;
    std::memcpy(request->header, bytes, length);
    request->vectors[0] = {request->header, length};
    request->vector_count = 1;
    if (!queue_aof_write(ring, *request)) {
        delete request;
        return false;
    }
    io_inflight_++;
    while (!wait.done) {
        ring.submit_and_wait(1);
        pump_io_completions(writer, ring);
    }
    if (wait.result < 0) {
        errno = -wait.result;
        return false;
    }
    offset += length;
    return true;
}

bool AofManager::write_header_uring(ThreadCtx& writer, Ring& ring, int fd, uint64_t& offset) {
    uint8_t header[kFileHeaderBytes] = {};
    std::memcpy(header, kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(header + 8, persistence_routing_version(nshards_));
    snapshot_put_u32(header + 12, kFileHeaderBytes);
    snapshot_put_u32(header + 16, nshards_);
    snapshot_put_u32(header + 20, static_cast<uint32_t>(g_hash_kind));
    snapshot_put_u64(header + 24, static_cast<uint64_t>(now_realtime_ms()));
    snapshot_put_u64(header + 32, g_hash_seed);
    snapshot_put_u64(header + 40, g_sip_k0);
    snapshot_put_u64(header + 48, g_sip_k1);
    snapshot_put_u64(header + 64, snapshot_checksum(header, 64));
    return wait_control_write(writer, ring, fd, header, sizeof(header), offset);
}

bool AofManager::wait_control_sync(ThreadCtx& writer, Ring& ring, int fd) {
    auto* request = new (std::nothrow) AofIoRequest();
    if (!request) return false;
    AofControlWait wait;
    request->role = AofIoSync;
    request->fd = fd;
    request->waiter = &wait;
    if (!queue_aof_sync(ring, *request, true)) {
        delete request;
        return false;
    }
    io_inflight_++;
    fsync_inflight_++;
    while (!wait.done) {
        ring.submit_and_wait(1);
        pump_io_completions(writer, ring);
    }
    if (wait.result < 0) errno = -wait.result;
    return wait.result >= 0;
}

bool AofManager::bind_writer(ThreadCtx& writer, Ring& ring, std::string& error) {
    if (!configured_) return true;
    if (writer.id() != writer_tid_) {
        while (!writer_ready_.load(std::memory_order_acquire) &&
               !failed_.load(std::memory_order_acquire)) {
            // The elected writer can fail listener activation before reaching
            // bind_writer. Boot then stops every worker; do not trap their join
            // waiting for a writer that will never publish ready or AOF failure.
            if (writer.stop_flag().load(std::memory_order_relaxed)) {
                error = "AOF writer initialization cancelled";
                return false;
            }
            std::this_thread::yield();
        }
        if (failed()) error = last_error_;
        return !failed();
    }
    if (::mkdir(directory_path_.c_str(), 0755) != 0 && errno != EEXIST) {
        error = "could not create appenddirname";
        fail(error.c_str());
        return false;
    }
    struct stat directory {};
    if (::stat(directory_path_.c_str(), &directory) != 0 || !S_ISDIR(directory.st_mode)) {
        error = "appenddirname is not a directory";
        fail(error.c_str());
        return false;
    }
    if (!runtime_enabling_ && !quarantine_unreferenced_files(error)) {
        fail(error.c_str());
        return false;
    }
    if (routing_upgrade_) {
        // Anchor even a manifest-less v1 file before creating a new segment.
        // A crash at any subsequent step leaves an intact, recoverable v1 set.
        if (!persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_, base_size(),
                              rewrite_base_size(), increments_, increment_starts_, error)) {
            fail(error.c_str());
            return false;
        }
        ++active_incr_sequence_;
        increments_.emplace_back(active_incr_sequence_,
                                 aof_segment_name(appendfilename_, active_incr_sequence_));
        increment_starts_.push_back(next_sequence_);
        file_path_ = directory_path_ + "/" + increments_.back().second;
    }
    const int append_flag = engine_ == PersistIoEngine::Normal ? O_APPEND : 0;
    fd_ = ::open(file_path_.c_str(),
                 O_CREAT | O_RDWR | append_flag | O_CLOEXEC |
                     (routing_upgrade_ || runtime_enabling_ ? O_EXCL : 0),
                 0600);
    if (fd_ < 0) {
        error = "could not open AOF file";
        fail(error.c_str());
        return false;
    }
    struct stat st {};
    if (::fstat(fd_, &st) != 0 || st.st_size < 0) {
        error = "could not stat AOF file";
        fail(error.c_str());
        return false;
    }
    file_offset_ = static_cast<uint64_t>(st.st_size);
    const bool header_ok =
        file_offset_ != 0 ||
        (engine_ == PersistIoEngine::Normal ? write_header_normal()
                                            : write_header_uring(writer, ring, fd_, file_offset_));
    if (!header_ok) {
        error = "could not write AOF header";
        fail(error.c_str());
        return false;
    }
    if (routing_upgrade_) {
        const bool synced = engine_ == PersistIoEngine::Normal
                                ? ::fsync(fd_) == 0
                                : wait_control_sync(writer, ring, fd_);
        if (!synced ||
            !persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_, base_size(),
                              rewrite_base_size(), increments_, increment_starts_, error)) {
            if (error.empty()) error = "could not persist AOF routing upgrade";
            fail(error.c_str());
            return false;
        }
        routing_upgrade_ = false;
    }
#if TOMO_STRICT_BUILD
    // strict13aof: open this session's order domain before any frame of it. No slot is drawn
    // before recording_ is published below, so every slot of the session is >= this origin.
    if (!write_order_origin(writer, ring, fd_, posted_sequence_.load(std::memory_order_acquire) + 1,
                            file_offset_)) {
        error = "could not write AOF order origin";
        fail(error.c_str());
        return false;
    }
#endif
    last_good_offset_ = file_offset_;
    const uint64_t current = base_size() + file_offset_;
    current_size_.store(current, std::memory_order_relaxed);
    if (rewrite_base_size() == 0) rewrite_base_size_.store(current, std::memory_order_relaxed);
    writer_ring_.store(&ring, std::memory_order_release);
    recording_.store(true, std::memory_order_release);
    writer_ready_.store(true, std::memory_order_release);
    return true;
}

bool AofManager::quarantine_unreferenced_files(std::string& error) {
    DIR* directory = ::opendir(directory_path_.c_str());
    if (!directory) {
        error = "could not inspect AOF directory";
        return false;
    }
    std::unordered_set<std::string> keep;
    if (!base_name_.empty()) keep.insert(base_name_);
    for (const auto& increment : increments_) keep.insert(increment.second);
    std::string quarantine;
    bool ok = true;
    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(directory);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const std::string name(entry->d_name);
        if (keep.count(name) || name.rfind(appendfilename_ + ".", 0) != 0) continue;
        if (name.find(".base.tomo") == std::string::npos &&
            name.find(".incr.tomo") == std::string::npos)
            continue;
        // Absence from the recovery plan is not proof of obsolete history.
        // A private directory also prevents a later rewrite reusing the name
        // from overwriting evidence left by an absent/incomplete manifest.
        if (quarantine.empty()) {
            quarantine = directory_path_ + "/quarantine.XXXXXX";
            if (!::mkdtemp(quarantine.data())) {
                ok = false;
                break;
            }
        }
        if (::rename((directory_path_ + "/" + name).c_str(), (quarantine + "/" + name).c_str()) !=
            0) {
            ok = false;
            break;
        }
    }
    (void)::closedir(directory);
    if (!quarantine.empty()) {
        for (const auto& path : {quarantine, directory_path_}) {
            const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd < 0) {
                ok = false;
                continue;
            }
            if (::fsync(fd) != 0) ok = false;
            if (::close(fd) != 0) ok = false;
        }
        std::fprintf(stderr, "AOF unreferenced segments preserved in %s\n", quarantine.c_str());
    }
    if (!ok) error = "could not quarantine unreferenced AOF segments";
    return ok;
}

bool AofManager::persist_manifest(const std::string& base_name, uint64_t base_sequence,
                                  uint64_t base_epoch, uint64_t base_commit,
                                  uint64_t persisted_base_size,
                                  uint64_t persisted_rewrite_base_size,
                                  const std::vector<std::pair<uint64_t, std::string>>& increments,
                                  const std::vector<std::vector<uint32_t>>& increment_starts,
                                  std::string& error) {
    if (increments.size() != increment_starts.size()) {
        error = "AOF manifest increment metadata is incomplete";
        return false;
    }
    std::string contents = "TOMOAOF-MANIFEST 1\n";
    if (!base_name.empty()) {
        contents += "file " + manifest_name(base_name) + " seq " + std::to_string(base_sequence) +
                    " type b epoch " + std::to_string(base_epoch) + " commit " +
                    std::to_string(base_commit) + " size " + std::to_string(persisted_base_size) +
                    "\n";
    }
    for (size_t index = 0; index < increments.size(); index++) {
        const auto& increment = increments[index];
        contents += "file " + manifest_name(increment.second) + " seq " +
                    std::to_string(increment.first) + " type i start ";
        for (size_t sid = 0; sid < increment_starts[index].size(); sid++) {
            if (sid) contents.push_back(',');
            contents += std::to_string(increment_starts[index][sid]);
        }
        contents.push_back('\n');
    }
    contents += "rewrite-base-size " + std::to_string(persisted_rewrite_base_size) + "\n";

    const std::string temp = manifest_path_ + ".tmp." + std::to_string(::getpid()) + "." +
                             std::to_string(rewrite_target_sequence_);
    const int manifest_fd = ::open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (manifest_fd < 0) {
        error = "could not create AOF manifest temporary file";
        return false;
    }
    uint64_t offset = 0;
    bool ok = write_counted(manifest_fd, reinterpret_cast<const uint8_t*>(contents.data()),
                            contents.size(), offset) &&
              ::fsync(manifest_fd) == 0;
    if (::close(manifest_fd) != 0) ok = false;
    if (ok) ok = ::rename(temp.c_str(), manifest_path_.c_str()) == 0;
    if (ok) {
        const int directory_fd =
            ::open(directory_path_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd < 0)
            ok = false;
        else {
            ok = ::fsync(directory_fd) == 0;
            if (::close(directory_fd) != 0) ok = false;
        }
    }
    if (!ok) {
        (void)::unlink(temp.c_str());
        error = "could not persist AOF manifest";
    }
    return ok;
}

bool AofManager::schedule_rewrite(bool automatic) {
    if (!recording() || failed() || rewrite_in_progress()) return false;
    bool expected = false;
    if (!rewrite_requested_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    rewrite_requests_.fetch_add(1, std::memory_order_relaxed);
    if (automatic) auto_rewrite_triggers_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool AofManager::request_rewrite() {
    if (rewrite_in_progress() || failed()) return false;
    if (configured_ && !recording()) return false;
    if (server_ && server_->snapshot().in_progress()) {
        consecutive_rewrite_failures_.store(0, std::memory_order_relaxed);
        next_rewrite_retry_ms_.store(0, std::memory_order_relaxed);
    }
    // Repeated requests during BGSAVE coalesce and retain the scheduled reply.
    if (!rewrite_requested_.exchange(true, std::memory_order_acq_rel))
        rewrite_requests_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Server::schedule_bgsave() {
    live_save_armed_.fetch_or(kScheduledBgsave, std::memory_order_release);
}

void Server::schedule_offline_rewrite() {
    live_save_armed_.fetch_or(kOfflineRewrite, std::memory_order_release);
}

uint32_t Server::persistence_command_cron(ThreadCtx& writer, Ring& ring) {
    if (snapshot_.in_progress()) return 0;
    const uint8_t pending = live_save_armed_.load(std::memory_order_acquire);
    std::string error;
    if (pending & kOfflineRewrite) {
        live_save_armed_.fetch_and(uint8_t(~kOfflineRewrite), std::memory_order_relaxed);
        if (aof_.rewrite_scheduled() && !aof_.start_offline_rewrite(writer, ring, error))
            std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
    } else if (pending & kScheduledBgsave) {
        live_save_armed_.fetch_and(uint8_t(~kScheduledBgsave), std::memory_order_relaxed);
        const auto result = snapshot_.start(*this, writer, ring, false, error);
        if (result == SnapshotManager::StartResult::Busy)
            schedule_bgsave();
        else if (result == SnapshotManager::StartResult::Failed)
            std::fprintf(stderr, "Background save error: %s\n", error.c_str());
    }
    return 1;
}

bool AofManager::start_offline_rewrite(ThreadCtx& writer, Ring& ring, std::string& error) {
    if (configured_ || !server_) return false;
    bool expected = false;
    if (!rewrite_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    rewrite_requested_.store(false, std::memory_order_release);
    // Explicit BGREWRITEAOF is the only allocation/file-creation entry with AOF
    // disabled. No producers, channels, recording latch or writer lane is armed.
    const Config& config = server_->cfg();
    directory_path_ = aof_directory_path(config);
    appendfilename_ = config.appendfilename;
    manifest_path_ = directory_path_ + "/" + appendfilename_ + ".manifest";
    file_path_.clear();
    auto refuse = [&] {
        last_rewrite_ok_.store(false, std::memory_order_relaxed);
        rewrite_in_progress_.store(false, std::memory_order_release);
        return false;
    };
    struct stat directory {};
    if ((::mkdir(directory_path_.c_str(), 0700) != 0 && errno != EEXIST) ||
        ::stat(directory_path_.c_str(), &directory) != 0 || !S_ISDIR(directory.st_mode)) {
        error = "could not create AOF rewrite directory";
        return refuse();
    }
    AofManifestData manifest;
    bool exists = false;
    if (!read_manifest(manifest_path_, exists, manifest, error)) return refuse();
    rewrite_history_.clear();
    rewrite_target_sequence_ = exists ? manifest.base_sequence + 1 : 1;
    if (exists) {
        if (!manifest.base_name.empty()) rewrite_history_.push_back(manifest.base_name);
        for (const auto& entry : manifest.increments) {
            rewrite_history_.push_back(entry.second);
            rewrite_target_sequence_ = std::max(rewrite_target_sequence_, entry.first + 1);
        }
    }
    // Preserve unrelated files left by an unclean stop; only manifest-named
    // history is removed after the new recovery plan is durable.
    for (;;) {
        rewrite_base_name_ = aof_base_name(appendfilename_, rewrite_target_sequence_);
        const auto increment = aof_segment_name(appendfilename_, rewrite_target_sequence_);
        if (::access((directory_path_ + "/" + rewrite_base_name_).c_str(), F_OK) != 0 &&
            ::access((directory_path_ + "/" + increment).c_str(), F_OK) != 0)
            break;
        ++rewrite_target_sequence_;
    }
    nshards_ = server_->nshards();
    writer_tid_ = writer.id();
    rewrite_completions_.fetch_add(1, std::memory_order_relaxed);
    const auto result =
        server_->snapshot().start(*server_, writer, ring, false, error, this,
                                  directory_path_.c_str(), rewrite_base_name_.c_str());
    if (result == SnapshotManager::StartResult::Busy) {
        rewrite_in_progress_.store(false, std::memory_order_release);
        rewrite_completions_.fetch_sub(1, std::memory_order_relaxed);
        rewrite_requested_.store(true, std::memory_order_release);
        server_->schedule_offline_rewrite();
        return true;
    }
    if (result == SnapshotManager::StartResult::Failed) {
        rewrite_abort();
        return false;
    }
    return true;
}

bool AofManager::complete_offline_rewrite(const std::string& base_path, uint64_t epoch) {
    struct stat base {};
    if (::stat(base_path.c_str(), &base) != 0 || base.st_size < 0 || file_path_.empty())
        return false;
    const uint64_t size = static_cast<uint64_t>(base.st_size);
    const std::string increment = aof_segment_name(appendfilename_, rewrite_target_sequence_);
    std::string error;
    if (!persist_manifest(rewrite_base_name_, rewrite_target_sequence_, epoch,
                          server_->snapshot().cut_ticket(), size, size + file_offset_,
                          {{rewrite_target_sequence_, increment}},
                          {std::vector<uint32_t>(nshards_, 0)}, error)) {
        std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
        return false;
    }
    for (const auto& name : rewrite_history_)
        if (::unlink((directory_path_ + "/" + name).c_str()) == 0)
            history_unlinks_.fetch_add(1, std::memory_order_relaxed);
    rewrite_history_.clear();
    base_size_.store(size, std::memory_order_relaxed);
    current_size_.store(size + file_offset_, std::memory_order_relaxed);
    rewrite_base_size_.store(size + file_offset_, std::memory_order_relaxed);
    last_rewrite_ok_.store(true, std::memory_order_relaxed);
    consecutive_rewrite_failures_.store(0, std::memory_order_relaxed);
    rewrite_in_progress_.store(false, std::memory_order_release);
    return true;
}

void AofManager::maybe_schedule_auto_rewrite() {
    const uint32_t percentage = auto_rewrite_percentage();
    // This branch is deliberately before every size load/arithmetic operation: zero is the exact
    // no-auto-work setting promised by the Redis-compatible knob.
    if (percentage == 0) return;
    if (failed() || rewrite_in_progress() || rewrite_scheduled()) return;
    const int64_t now = monotonic_ms();
    if (consecutive_rewrite_failures() >= 3 &&
        now < next_rewrite_retry_ms_.load(std::memory_order_relaxed)) {
        if (!backoff_reported_) {
            auto_rewrite_backoff_skips_.fetch_add(1, std::memory_order_relaxed);
            backoff_reported_ = true;
        }
        return;
    }
    backoff_reported_ = false;
    const uint64_t current = current_size();
    if (current <= auto_rewrite_min_size()) return;
    const uint64_t baseline = rewrite_base_size();
    if (current <= baseline) return;
    const unsigned __int128 growth = static_cast<unsigned __int128>(current - baseline) * 100;
    const unsigned __int128 required = static_cast<unsigned __int128>(baseline) * percentage;
    if (growth < required) return;
    (void)schedule_rewrite(true);
}

void AofManager::maybe_pause_rewrite(AofRewriteDebugStage stage) {
    bool aof_debug_frame_state(const std::string&, uint32_t, uint64_t, uint64_t) noexcept;
    void aof_debug_frame_cleanup(const std::string&) noexcept;
    if (debug_rewrite_pause_.load(std::memory_order_acquire) != stage) return;
    const std::string marker = directory_path_ + "/debug-aof-rewrite-stage";
    const int marker_fd = ::open(marker.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (marker_fd >= 0) {
        const char* text = stage == AofRewriteDebugStage::BeforeMark       ? "before-mark\n"
                           : stage == AofRewriteDebugStage::BeforeManifest ? "before-manifest\n"
                                                                           : "after-manifest\n";
        uint64_t offset = 0;
        (void)write_counted(marker_fd, reinterpret_cast<const uint8_t*>(text), std::strlen(text),
                            offset);
        (void)::fsync(marker_fd);
        (void)::close(marker_fd);
    }
    while (debug_rewrite_pause_.load(std::memory_order_acquire) == stage && server_ &&
           !server_->shutting_down().load(std::memory_order_relaxed)) {
        // Only the explicitly armed DEBUG pause executes this observer. Publish atomically so
        // a framing test can prove that a complete group and LargeBegin are queued, then release
        // the writer. No new state, branch, or call on any ordinary writer/producer pass.
        (void)aof_debug_frame_state(directory_path_, writer_tid_, pending_chunks(),
                                    posted_sequence());
        if (::access(marker.c_str(), F_OK) != 0) {
            debug_rewrite_pause_.store(AofRewriteDebugStage::None, std::memory_order_release);
            break;
        }
        std::this_thread::yield();
    }
    (void)::unlink(marker.c_str());
    aof_debug_frame_cleanup(directory_path_);
}

void AofManager::maybe_start_rewrite(ThreadCtx& writer, Ring& ring) {
    if (!rewrite_requested_.load(std::memory_order_acquire) || rewrite_in_progress() || !server_ ||
        server_->snapshot().in_progress() || server_->atomic_inflight() != 0)
        return;
    bool expected = false;
    if (!rewrite_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    rewrite_requested_.store(false, std::memory_order_release);
    rewrite_target_sequence_ = active_incr_sequence_ + 1;
    rewrite_base_name_ = aof_base_name(appendfilename_, rewrite_target_sequence_);
    // Redis counts started rewrites, including attempts that later fail.
    rewrite_completions_.fetch_add(1, std::memory_order_relaxed);
    maybe_pause_rewrite(AofRewriteDebugStage::BeforeMark);
    std::string error;
    const SnapshotManager::StartResult result =
        server_->snapshot().start(*server_, writer, ring, false, error, this,
                                  directory_path_.c_str(), rewrite_base_name_.c_str());
    if (result != SnapshotManager::StartResult::Started) {
        rewrite_abort();
        if (!error.empty()) std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
    }
}

bool AofManager::rewrite_mark(ThreadCtx& writer, Ring& ring, uint64_t snapshot_epoch, int64_t,
                              std::string& error) {
    if (!configured_ && rewrite_in_progress() && writer.id() == writer_tid_) {
        const std::string path =
            directory_path_ + "/" + aof_segment_name(appendfilename_, rewrite_target_sequence_);
        fd_ = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            error = "could not create offline AOF increment";
            return false;
        }
        file_path_ = path;
        file_offset_ = 0;
        bool ok = write_header_normal() && ::fsync(fd_) == 0;
        if (::close(fd_) != 0) ok = false;
        fd_ = -1;
        if (!ok) error = "could not persist offline AOF increment";
        return ok;
    }
    if (!rewrite_in_progress() || writer.id() != writer_tid_ || fd_ < 0 || !server_) {
        error = "invalid AOF rewrite mark owner";
        return false;
    }
#if TOMO_STRICT_BUILD
    // strict13aof: the new increment opens an order domain at the written frontier + 1, so the
    // old increment must hold every slot drawn before the switch and none after it: wait until the
    // written frontier is the drawn frontier (owners are frozen and posted everything at Freeze).
    const auto unordered = [&] {
        return written_sequence_.load(std::memory_order_acquire) !=
               posted_sequence_.load(std::memory_order_acquire);
    };
#endif
    for (uint32_t pass = 0; (pending_chunks() || stream_owner_.large_token()
#if TOMO_STRICT_BUILD
                             || unordered()
#endif
                                 ) && pass < 100000;
         pass++) {
        const uint32_t work = writer_pass(writer, ring, true);
        if (engine_ == PersistIoEngine::Uring) {
            ring.submit_and_reap();
            pump_io_completions(writer, ring);
        }
        if (!work) std::this_thread::yield();
    }
    if (pending_chunks()) {
        error = "timed out draining AOF at rewrite mark";
        return false;
    }
#if TOMO_STRICT_BUILD
    if (unordered()) {
        error = "timed out ordering AOF at rewrite mark";
        return false;
    }
#endif
    if (stream_owner_.large_token()) {
        error = "timed out closing AOF large record at rewrite mark";
        return false;
    }
    const bool old_synced = engine_ == PersistIoEngine::Normal
                                ? ::fdatasync(fd_) == 0
                                : wait_control_sync(writer, ring, fd_);
    if (!old_synced) {
        error = "could not sync old AOF increment";
        return false;
    }

    const uint64_t new_sequence = rewrite_target_sequence_;
    const std::string new_name = aof_segment_name(appendfilename_, new_sequence);
    const std::string new_path = directory_path_ + "/" + new_name;
    const int append_flag = engine_ == PersistIoEngine::Normal ? O_APPEND : 0;
    const int new_fd =
        ::open(new_path.c_str(), O_CREAT | O_EXCL | O_RDWR | append_flag | O_CLOEXEC, 0600);
    if (new_fd < 0) {
        error = "could not create new AOF increment";
        return false;
    }

    const int old_fd = fd_;
    const uint64_t old_offset = file_offset_;
    const uint64_t old_last_good = last_good_offset_;
    fd_ = new_fd;
    file_offset_ = 0;
    last_good_offset_ = 0;
#if TOMO_STRICT_BUILD
    const bool header_ok = (engine_ == PersistIoEngine::Normal
                                ? write_header_normal()
                                : write_header_uring(writer, ring, new_fd, file_offset_)) &&
                           write_order_origin(writer, ring, new_fd,
                                              written_sequence_.load(std::memory_order_acquire) + 1,
                                              file_offset_);
#else
    const bool header_ok = engine_ == PersistIoEngine::Normal
                               ? write_header_normal()
                               : write_header_uring(writer, ring, new_fd, file_offset_);
#endif
    const bool new_ok =
        header_ok && (engine_ == PersistIoEngine::Normal ? ::fdatasync(new_fd) == 0
                                                         : wait_control_sync(writer, ring, new_fd));
    const uint64_t new_offset = file_offset_;
    fd_ = old_fd;
    file_offset_ = old_offset;
    last_good_offset_ = old_last_good;
    if (!new_ok) {
        (void)::close(new_fd);
        (void)::unlink(new_path.c_str());
        error = "could not initialize new AOF increment";
        return false;
    }

    std::vector<std::pair<uint64_t, std::string>> staged = increments_;
    std::vector<std::vector<uint32_t>> staged_starts = increment_starts_;
    staged.emplace_back(new_sequence, new_name);
    staged_starts.push_back(next_sequence_);
    if (!runtime_enabling_ &&
        !persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_, base_size(),
                          rewrite_base_size(), staged, staged_starts, error)) {
        (void)::close(new_fd);
        (void)::unlink(new_path.c_str());
        return false;
    }

    if (!runtime_enabling_) {
        rewrite_history_.clear();
        if (!base_name_.empty()) rewrite_history_.push_back(base_name_);
    }
    for (const auto& increment : increments_) rewrite_history_.push_back(increment.second);
    increments_ = std::move(staged);
    increment_starts_ = std::move(staged_starts);
    (void)::close(old_fd);
    fd_ = new_fd;
    file_path_ = new_path;
    active_incr_sequence_ = new_sequence;
    file_offset_ = new_offset;
    last_good_offset_ = new_offset;
    durable_sequence_.store(written_sequence_.load(std::memory_order_acquire),
                            std::memory_order_release);
    current_size_.store(base_size() + new_offset, std::memory_order_relaxed);
    last_fsync_ms_ = monotonic_ms();
    chunk_in_[writer_tid_].rewrite_epoch = snapshot_epoch;
    chunk_in_[writer_tid_].rewrite_commit = server_->atomic_snapshot();
    return true;
}

bool AofManager::rewrite_complete(const std::string& base_path, uint64_t snapshot_epoch) {
    if (!configured_)
        return rewrite_in_progress() && snapshot_epoch == server_->snapshot().epoch() &&
               complete_offline_rewrite(base_path, snapshot_epoch);
    if (!rewrite_in_progress() || snapshot_epoch != chunk_in_[writer_tid_].rewrite_epoch)
        return false;
    struct stat base_stat {};
    if (::stat(base_path.c_str(), &base_stat) != 0 || base_stat.st_size < 0) {
        std::fprintf(stderr, "AOF rewrite error: could not stat new base\n");
        return false;
    }
    const uint64_t size = static_cast<uint64_t>(base_stat.st_size);
    const uint64_t rewrite_baseline = size + file_offset_;
    std::vector<std::pair<uint64_t, std::string>> active{
        {active_incr_sequence_, increments_.back().second}};
    std::vector<std::vector<uint32_t>> active_starts{increment_starts_.back()};
    std::string error;
    maybe_pause_rewrite(AofRewriteDebugStage::BeforeManifest);
    if (!persist_manifest(rewrite_base_name_, rewrite_target_sequence_, snapshot_epoch,
                          chunk_in_[writer_tid_].rewrite_commit, size, rewrite_baseline, active,
                          active_starts, error)) {
        std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
        return false;
    }
    maybe_pause_rewrite(AofRewriteDebugStage::AfterManifest);

    uint64_t removed = 0;
    for (const std::string& name : rewrite_history_) {
        if (name == rewrite_base_name_ || name == active.front().second) continue;
        const std::string path = directory_path_ + "/" + name;
        if (::unlink(path.c_str()) == 0 || errno == ENOENT) removed++;
    }
    const int directory_fd = ::open(directory_path_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd >= 0) {
        (void)::fsync(directory_fd);
        (void)::close(directory_fd);
    }
    base_name_ = rewrite_base_name_;
    base_sequence_ = rewrite_target_sequence_;
    base_epoch_ = snapshot_epoch;
    base_commit_ = chunk_in_[writer_tid_].rewrite_commit;
    base_size_.store(size, std::memory_order_relaxed);
    rewrite_base_size_.store(rewrite_baseline, std::memory_order_relaxed);
    increments_ = std::move(active);
    increment_starts_ = std::move(active_starts);
    rewrite_history_.clear();
    history_unlinks_.fetch_add(removed, std::memory_order_relaxed);
    consecutive_rewrite_failures_.store(0, std::memory_order_relaxed);
    next_rewrite_retry_ms_.store(0, std::memory_order_relaxed);
    backoff_reported_ = false;
    last_rewrite_ok_.store(true, std::memory_order_relaxed);
    runtime_enabling_ = false;
    rewrite_in_progress_.store(false, std::memory_order_release);
    struct stat increment_stat {};
    const uint64_t increment_size =
        ::fstat(fd_, &increment_stat) == 0 && increment_stat.st_size >= 0
            ? static_cast<uint64_t>(increment_stat.st_size)
            : file_offset_;
    current_size_.store(size + increment_size, std::memory_order_relaxed);
    return true;
}

void AofManager::rewrite_abort() {
    if (!rewrite_in_progress_.exchange(false, std::memory_order_acq_rel)) return;
    if (configured_) {
        chunk_in_[writer_tid_].rewrite_epoch = 0;
        chunk_in_[writer_tid_].rewrite_commit = 0;
    } else if (!file_path_.empty()) {
        (void)::unlink(file_path_.c_str());
        file_path_.clear();
    }
    last_rewrite_ok_.store(false, std::memory_order_relaxed);
    rewrite_failures_.fetch_add(1, std::memory_order_relaxed);
    const uint32_t failures =
        consecutive_rewrite_failures_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (failures >= 3) {
        const uint32_t shift = std::min<uint32_t>(failures - 3, 6);
        const uint32_t minutes = std::min<uint32_t>(1u << shift, 60u);
        next_rewrite_retry_ms_.store(monotonic_ms() + static_cast<int64_t>(minutes) * 60000,
                                     std::memory_order_relaxed);
        backoff_reported_ = false;
    }
    if (runtime_enabling_)
        rewrite_requested_.store(true, std::memory_order_release);
    else
        rewrite_history_.clear();
}

void AofManager::runtime_reset() {
    Server* server = server_;
    Config config = server->cfg();
    config.appendonly = false;
    config.appendfsync = fsync_policy();
    config.auto_aof_rewrite_percentage = auto_rewrite_percentage();
    config.auto_aof_rewrite_min_size = auto_rewrite_min_size();
    config.aof_timestamp_enabled = timestamp_enabled();
    const auto rewrites = rewrite_completions();
    const auto failures = rewrite_failures();
    const auto consecutive = consecutive_rewrite_failures();
    const bool last_ok = last_rewrite_ok();
    const uint64_t post_floor = posted_sequence_.load(std::memory_order_relaxed);
    this->~AofManager();
    new (this) AofManager;
    init(*server, config, server->nthreads(), server->nshards(), UINT32_MAX, nullptr);
    rewrite_completions_.store(rewrites);
    rewrite_failures_.store(failures);
    consecutive_rewrite_failures_.store(consecutive);
    last_rewrite_ok_.store(last_ok);
    // Existing replies may still carry these sequence targets across OFF/ON.
    posted_sequence_.store(post_floor);
    submitted_sequence_.store(post_floor);
    written_sequence_.store(post_floor);
    durable_sequence_.store(post_floor);
}

bool AofManager::runtime_enable(ThreadCtx& writer, Ring& ring, std::string& error) {
    if (configured_) return true;
    Server* server = server_;
    Config config = server->cfg();
    config.appendonly = true;
    config.appendfsync = fsync_policy();
    config.auto_aof_rewrite_percentage = auto_rewrite_percentage();
    config.auto_aof_rewrite_min_size = auto_rewrite_min_size();
    config.aof_timestamp_enabled = timestamp_enabled();
    runtime_reset();
    init(*server, config, server->nthreads(), server->nshards(), writer.id(), nullptr, true);
    if (failed() || !bind_writer(writer, ring, error)) {
        if (error.empty()) error = last_error_;
        if (error.empty()) error = "could not initialize runtime AOF";
        runtime_reset();
        return false;
    }
    return true;
}

void AofManager::runtime_pump(ThreadCtx& writer, Ring& ring) {
    if (!writer_is(writer.id())) return;
    chunk_in_[writer.id()].sealing_on_writer = true;
    writer_pass(writer, ring, true);
    ring.submit_and_reap();
    pump_io_completions(writer, ring);
    chunk_in_[writer.id()].sealing_on_writer = false;
}

bool AofManager::runtime_disable(ThreadCtx& writer, Ring& ring, std::string& error) {
    if (!writer_is(writer.id()) || pending_chunks() || stream_owner_.large_token()) {
        error = "AOF producers have not drained";
        return false;
    }
    while (engine_ == PersistIoEngine::Uring && io_inflight_) {
        ring.submit_and_wait(1);
        pump_io_completions(writer, ring);
    }
    const bool synced = engine_ == PersistIoEngine::Normal ? ::fsync(fd_) == 0
                                                           : wait_control_sync(writer, ring, fd_);
    if (!synced) {
        error = "AOF fsync failed";
        return false;
    }
    ::close(fd_);
    fd_ = -1;
    recording_.store(false, std::memory_order_release);
    configured_ = false;
    return true;
}

void AofManager::append_function_journal(Slice payload) {
    if (!recording()) return;
    auto chunk = std::make_unique<AofChunk>();
    chunk->group_commit = true;  // ordered control frame, no shard sequence
    chunk->bytes.resize(kRecordHeaderBytes + payload.n);
    uint8_t* record = chunk->bytes.data();
    snapshot_put_u32(record, kRecordTag);
    record[4] = static_cast<uint8_t>(AofRecordKind::FunctionRestore);
    record[7] = 1;
    snapshot_put_u32(record + 12, kRecordHeaderBytes);
    snapshot_put_u64(record + 16, payload.n);
    snapshot_put_u64(record + 24, static_cast<uint64_t>(-1));
    std::memcpy(record + kRecordHeaderBytes, payload.p, payload.n);
    uint64_t sequence = 0;
    {
        std::lock_guard<std::mutex> lock(chunk_in_[writer_tid_].function_journal_mu);
        chunk_in_[writer_tid_].function_journal.push_back(std::move(chunk));
        chunk_in_[writer_tid_].function_journal.back()->post_sequence = sequence =
            posted_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
#if TOMO_STRICT_BUILD
        // strict13aof: the FUNCTION record's slot, also in its expire field (1.1.7 ignores it).
        AofChunk& journal = *chunk_in_[writer_tid_].function_journal.back();
        journal.slots.push_back(sequence);
        snapshot_put_u64(journal.bytes.data() + 24, sequence);
#endif
        pending_chunks_.fetch_add(1, std::memory_order_release);
    }
    if (Client* client = command_local_client()) note_client_sequence(client->id(), sequence);
    ThreadCtx* producer = command_local_thread();
    Ring* target = writer_ring_.load(std::memory_order_acquire);
    if (producer && producer->ring() && target && producer->ring() != target) {
        while (!producer->ring()->msg_to(*target, ur_tag(UrKind::Wake, nullptr)))
            producer->ring()->submit_and_reap();
        producer->sig().wakes_sent++;
    }
}

bool AofManager::post_chunk(uint32_t producer, std::unique_ptr<AofChunk>& chunk,
                            Ring& producer_ring, LoopSignals& signals) {
    if (!chunk || producer >= nthreads_ || !chunk_in_) return false;
    if (!recording()) {
        const uint64_t refused = ++chunk_in_[producer].refused;
        if (refused == 1)
            std::fprintf(stderr, "AOF refused post: producer=%u recording=0 refused=%llu\n",
                         producer, static_cast<unsigned long long>(refused));
        return false;
    }
    if (!chunk->post_sequence) {
#if TOMO_STRICT_BUILD
        // strict13aof: the chunk's slots were reserved when its records were staged (or its GCMT
        // was reserved); posting draws nothing. post_sequence only marks the receipts as noted.
        uint64_t last = 0;
        for (uint64_t slot : chunk->slots) last = std::max(last, slot);
        chunk->post_sequence = last ? last : UINT64_MAX;
        for (uint64_t id : chunk->receipt_clients) note_client_sequence(id, last, true);
#else
        chunk->post_sequence = posted_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
        for (uint64_t id : chunk->receipt_clients)
            note_client_sequence(id, chunk->post_sequence, true);
#endif
    }
    AofChunk* raw = chunk.get();
    if (!chunk_in_[producer].push(raw, signals)) return false;
    chunk.release();
    pending_chunks_.fetch_add(1, std::memory_order_release);
    if (chunk_notify_.set(producer)) {
        Ring* target = writer_ring_.load(std::memory_order_acquire);
        chunk_in_[producer].wake_edge(producer_ring, signals, target);
    }
    return true;
}

bool AofManager::attach_receipt(AofChunk& chunk, uint64_t client_id) {
    if (!client_id || (!chunk.receipt_clients.empty() && chunk.receipt_clients.back() == client_id))
        return true;
    auto& receipts = chunk_in_[writer_tid_];
    std::lock_guard<std::mutex> lock(receipts.receipt_mu);
    try {
        auto& receipt = receipts.client_sequences[client_id];
        chunk.receipt_clients.push_back(client_id);
        ++receipt.buffered;
        return true;
    } catch (const std::bad_alloc&) {
        fail("out of memory retaining AOF connection receipt");
        return false;
    }
}

void AofManager::note_client_sequence(uint64_t client_id, uint64_t sequence, bool was_buffered) {
    if (!client_id) return;
    auto& receipts = chunk_in_[writer_tid_];
    std::lock_guard<std::mutex> lock(receipts.receipt_mu);
    try {
        auto& receipt = receipts.client_sequences[client_id];
        receipt.sequence = std::max(receipt.sequence, sequence);
        if (was_buffered) {
            if (!receipt.buffered) std::abort();
            --receipt.buffered;
            if (!receipt.buffered && receipt.closed) receipts.client_sequences.erase(client_id);
        }
    } catch (const std::bad_alloc&) {
        fail("out of memory retaining AOF connection sequence");
    }
}

bool AofManager::local_ack(uint64_t client_id) const {
    if (!configured_ || !chunk_in_ || failed()) return false;
    auto& receipts = chunk_in_[writer_tid_];
    std::lock_guard<std::mutex> lock(receipts.receipt_mu);
    const auto found = receipts.client_sequences.find(client_id);
    if (found == receipts.client_sequences.end()) return true;
    const auto& receipt = found->second;
    return !receipt.buffered &&
           durable_sequence_.load(std::memory_order_acquire) >= receipt.sequence;
}

void AofManager::forget_client(uint64_t client_id) {
    if (!chunk_in_) return;
    auto& receipts = chunk_in_[writer_tid_];
    std::lock_guard<std::mutex> lock(receipts.receipt_mu);
    const auto found = receipts.client_sequences.find(client_id);
    if (found == receipts.client_sequences.end()) return;
    // No/everysec may retire the Client before its owner's pass posts the last
    // chunk. Retain only that pending receipt until the ordinary post assigns it.
    if (found->second.buffered)
        found->second.closed = true;
    else
        receipts.client_sequences.erase(found);
}

bool AofManager::reply_gate_ready(uint64_t target) const {
    if (!recording() || target == 0 || fsync_policy() == AppendFsyncPolicy::No) return true;
    const uint64_t frontier = fsync_policy() == AppendFsyncPolicy::Always
                                  ? durable_sequence_.load(std::memory_order_acquire)
                                  : written_sequence_.load(std::memory_order_acquire);
    return frontier >= target;
}

void AofManager::register_send_gate_wait(uint32_t tid) {
    if (tid >= nthreads_) return;
    if (gate_waiters_.set(tid)) send_gate_waits_.fetch_add(1, std::memory_order_relaxed);
}

bool AofManager::mark_post_written(uint64_t sequence) {
    if (!sequence) return false;
    uint64_t frontier = written_sequence_.load(std::memory_order_relaxed);
    if (sequence <= frontier) return false;
    if (sequence != frontier + 1) {
        try {
            return written_out_of_order_.insert(sequence).second;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    frontier = sequence;
    while (written_out_of_order_.erase(frontier + 1)) frontier++;
    written_sequence_.store(frontier, std::memory_order_release);
    return true;
}

bool AofManager::mark_post_submitted(uint64_t sequence) {
    if (!sequence) return false;
    uint64_t frontier = submitted_sequence_.load(std::memory_order_relaxed);
    if (sequence <= frontier) return false;
    if (sequence != frontier + 1) {
        try {
            return submitted_out_of_order_.insert(sequence).second;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    frontier = sequence;
    while (submitted_out_of_order_.erase(frontier + 1)) frontier++;
    submitted_sequence_.store(frontier, std::memory_order_release);
    return true;
}

#if TOMO_STRICT_BUILD
bool AofManager::mark_slots_written(const AofChunk& chunk) {
    for (uint64_t slot : chunk.slots)
        if (!mark_post_written(slot)) return false;
    return true;
}

bool AofManager::mark_slots_submitted(const AofChunk& chunk) {
    for (uint64_t slot : chunk.slots)
        if (!mark_post_submitted(slot)) return false;
    return true;
}

void AofManager::nudge_writer(Ring& producer_ring) {
    Ring* target = writer_ring_.load(std::memory_order_acquire);
    // The writer's own thread runs its pass before it parks again.
    if (!target || target == &producer_ring) return;
    while (!producer_ring.msg_to(*target, ur_tag(UrKind::Wake, nullptr)))
        producer_ring.submit_and_reap();
}

bool AofManager::write_order_origin(ThreadCtx& writer, Ring& ring, int fd, uint64_t origin,
                                    uint64_t& offset) {
    uint8_t frame[kFrameHeaderBytes + kRecordHeaderBytes] = {};
    uint8_t* record = frame + kFrameHeaderBytes;
    snapshot_put_u32(record, kRecordTag);
    record[4] = static_cast<uint8_t>(AofRecordKind::OrderOrigin);
    record[7] = 1;
    snapshot_put_u32(record + 12, kRecordHeaderBytes);
    snapshot_put_u64(record + 24, static_cast<uint64_t>(now_realtime_ms()));  // diagnostic
    snapshot_put_u64(record + 32, origin);
    snapshot_put_u32(frame, kFrameTag);
    snapshot_put_u32(frame + 4, UINT32_MAX);  // physical control stream
    snapshot_put_u32(frame + 16, kRecordHeaderBytes);
    snapshot_put_u32(frame + 20, kFrameHeaderBytes);
    snapshot_put_u64(frame + 24, snapshot_checksum(record, kRecordHeaderBytes));
    snapshot_put_u64(frame + 32, snapshot_checksum(frame, 32));
    static_assert(sizeof(frame) <= kFileHeaderBytes, "wait_control_write bound");
    if (engine_ == PersistIoEngine::Normal) return write_counted(fd, frame, sizeof(frame), offset);
    return wait_control_write(writer, ring, fd, frame, sizeof(frame), offset);
}
#endif

bool AofManager::mark_post_durable(uint64_t sequence) {
    if (!sequence) return false;
    uint64_t frontier = durable_sequence_.load(std::memory_order_relaxed);
    if (sequence <= frontier) return true;
    if (sequence != frontier + 1) {
        try {
            return durable_out_of_order_.insert(sequence).second;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    frontier = sequence;
    while (durable_out_of_order_.erase(frontier + 1)) frontier++;
    durable_sequence_.store(frontier, std::memory_order_release);
    return true;
}

void AofManager::wake_gate_waiters(ThreadCtx& writer, Ring& ring) {
    if (!server_) return;
    for (uint32_t word = 0; word < NotifyMask::kWords; word++) {
        uint64_t bits = gate_waiters_.take(word);
        while (bits) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            const uint32_t tid = word * 64 + bit;
            // Split owners may also wait for a durable completion batch. They keep
            // executing independent work; this wake lets an otherwise idle owner park.
            if (tid >= nthreads_) continue;
            Ring* target = server_->thread(tid).ring();
            if (!target || !ring.msg_to(*target, ur_tag(UrKind::Wake, nullptr))) {
                gate_waiters_.set(tid);
                continue;
            }
            writer.sig().wakes_sent++;
        }
    }
}

uint32_t AofManager::maybe_sync(ThreadCtx& writer, Ring& ring, io_uring_sqe* last_write) {
    const AppendFsyncPolicy policy = fsync_policy();
    AofIoRequest* write = static_cast<AofIoRequest*>(current_uring_write_);
    if (write) {
        try {
            write->batch_vectors.reserve(write->chunks.size() * 2);
            for (size_t index = 0; index < write->chunks.size(); index++) {
                write->batch_vectors.push_back(
                    {write->frame_headers[index].data(), kFrameHeaderBytes});
                AofChunk& chunk = *write->chunks[index];
                write->batch_vectors.push_back({chunk.bytes.data(), chunk.bytes.size()});
            }
        } catch (const std::bad_alloc&) {
            for (size_t index = 0; index < write->chunks.size(); index++)
                pending_chunks_.fetch_sub(1, std::memory_order_release);
            delete write;
            current_uring_write_ = nullptr;
            fail("out of memory submitting AOF write batch");
            return 0;
        }
        write->vector_count = static_cast<uint32_t>(write->batch_vectors.size());
        ring.ensure_sq_space(2);
        last_write = queue_aof_write(ring, *write);
        if (!last_write) {
            failed_write_offset_ = std::min(failed_write_offset_, write->safe_offset);
            for (size_t index = 0; index < write->chunks.size(); index++)
                pending_chunks_.fetch_sub(1, std::memory_order_release);
            delete write;
            current_uring_write_ = nullptr;
            if (io_inflight_ == 0) {
                const int truncate_result =
                    ::ftruncate(fd_, static_cast<off_t>(failed_write_offset_));
                (void)truncate_result;
                file_offset_ = failed_write_offset_;
                failed_write_offset_ = UINT64_MAX;
            }
            fail("AOF frame ordering or write failed");
            return 0;
        }
        io_inflight_++;
        current_uring_write_ = nullptr;
    }
    const bool always_batch = policy == AppendFsyncPolicy::Always && write;
    if ((policy == AppendFsyncPolicy::No && !always_batch) || fd_ < 0) return 0;
    const uint64_t target =
        engine_ == PersistIoEngine::Normal || (policy == AppendFsyncPolicy::Everysec && !last_write)
            ? written_sequence_.load(std::memory_order_acquire)
            : submitted_sequence_.load(std::memory_order_acquire);
    const uint64_t durable = durable_sequence_.load(std::memory_order_acquire);
    if (target <= durable && !always_batch) return 0;
    const int64_t now = monotonic_ms();
    if (policy == AppendFsyncPolicy::Everysec && now - last_fsync_ms_ < 1000) return 0;

    if (engine_ == PersistIoEngine::Normal) {
        if (::fdatasync(fd_) != 0) {
            fail("AOF data-sync failed", errno);
            wake_gate_waiters(writer, ring);
            return 1;
        }
        durable_sequence_.store(target, std::memory_order_release);
        fsyncs_.fetch_add(1, std::memory_order_relaxed);
        last_fsync_ms_ = now;
        wake_gate_waiters(writer, ring);
        return 1;
    }

    if (policy == AppendFsyncPolicy::Everysec && everysec_fsync_inflight_) {
        return 0;
    }
    if (policy == AppendFsyncPolicy::Always && !always_batch && fsync_inflight_ &&
        !short_sync_needed_)
        return 0;
    auto* request = new (std::nothrow) AofIoRequest();
    if (!request) {
        fail("out of memory submitting AOF data-sync");
        return 0;
    }
    request->role = AofIoSync;
    request->fd = fd_;
    if (always_batch) {
        try {
            request->sync_sequences.reserve(write->chunks.size());
            for (const auto& chunk : write->chunks)
#if TOMO_STRICT_BUILD
                for (uint64_t slot : chunk->slots) request->sync_sequences.push_back(slot);
#else
                request->sync_sequences.push_back(chunk->post_sequence);
#endif
        } catch (const std::bad_alloc&) {
            delete request;
            fail("out of memory retaining AOF sync batch");
            return 0;
        }
    } else {
        request->sync_target = target;
        if (policy == AppendFsyncPolicy::Always) short_sync_needed_ = false;
    }
    request->everysec = policy == AppendFsyncPolicy::Everysec;
    if (last_write) last_write->flags |= IOSQE_IO_LINK;
    io_uring_sqe* sqe = queue_aof_sync(ring, *request, true);
    if (!sqe) {
        if (last_write) last_write->flags &= ~IOSQE_IO_LINK;
        delete request;
        fail("AOF data-sync submission failed");
        return 0;
    }
    if (always_batch) write->batch_sync = request;
    io_inflight_++;
    fsync_inflight_++;
    if (request->everysec) everysec_fsync_inflight_ = true;
    last_fsync_ms_ = now;
    return 1;
}

void AofManager::on_io_complete(ThreadCtx& writer, Ring& ring, void* opaque, int result) {
    std::unique_ptr<AofIoRequest> request(static_cast<AofIoRequest*>(opaque));
    if (!request) return;
    auto truncate_failed_write_if_idle = [&]() {
        if (failed_write_offset_ == UINT64_MAX || io_inflight_ != 0) return;
        const int truncate_result = ::ftruncate(fd_, static_cast<off_t>(failed_write_offset_));
        (void)truncate_result;
        file_offset_ = failed_write_offset_;
        failed_write_offset_ = UINT64_MAX;
    };
    if (request->role == AofIoWrite) {
        AofIoRequest* batch_sync = request->batch_sync;
        request->batch_sync = nullptr;
        if (result <= 0 || static_cast<size_t>(result) > request->remaining) {
            if (io_inflight_) io_inflight_--;
            if (request->waiter) {
                request->waiter->result = result < 0 ? result : -EIO;
                request->waiter->done = true;
            } else if (!request->chunks.empty()) {
                failed_write_offset_ = std::min(failed_write_offset_, request->safe_offset);
                pending_chunks_.fetch_sub(request->chunks.size(), std::memory_order_release);
                fail(request->contains_group_commit ? "AOF GCMT write failed"
                                                    : "AOF frame ordering or write failed",
                     result < 0 ? -result : EIO);
                wake_gate_waiters(writer, ring);
            }
            truncate_failed_write_if_idle();
            return;
        }

        request->remaining -= static_cast<size_t>(result);
        request->offset += static_cast<uint64_t>(result);
        consume_aof_iovecs(*request, static_cast<size_t>(result));
        if (request->remaining) {
            if (batch_sync) batch_sync->had_short = true;
            AofIoRequest* retry = request.release();
            retry->had_short = true;
            io_uring_sqe* write_sqe = queue_aof_write(ring, *retry);
            if (!write_sqe) {
                request.reset(retry);
                if (io_inflight_) io_inflight_--;
                if (retry->waiter) {
                    retry->waiter->result = -EIO;
                    retry->waiter->done = true;
                } else {
                    failed_write_offset_ = std::min(failed_write_offset_, retry->safe_offset);
                    pending_chunks_.fetch_sub(retry->chunks.size(), std::memory_order_release);
                    fail("AOF frame ordering or write failed");
                }
                truncate_failed_write_if_idle();
                return;
            }
            return;
        }

        if (io_inflight_) io_inflight_--;
        truncate_failed_write_if_idle();
        if (request->waiter) {
            request->waiter->result = 0;
            request->waiter->done = true;
            return;
        }
        if (request->chunks.empty()) return;
        for (const auto& chunk : request->chunks) {
            if (!chunk->group_commit) note_group_fragment(*chunk);
#if TOMO_STRICT_BUILD
            if (!mark_slots_written(*chunk)) {
#else
            if (!mark_post_written(chunk->post_sequence)) {
#endif
                fail("AOF post frontier did not advance");
                break;
            }
            records_written_.fetch_add(chunk->group_commit ? 1 : chunk->records,
                                       std::memory_order_relaxed);
            if (chunk->group_commit && chunk->group
#if TOMO_STRICT_BUILD
                && !chunk->group->aborted.load(std::memory_order_acquire)
#endif
            )
                groups_committed_.fetch_add(1, std::memory_order_relaxed);
        }
        current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
        pending_chunks_.fetch_sub(request->chunks.size(), std::memory_order_release);
        if (request->had_short) short_sync_needed_ = true;
        wake_gate_waiters(writer, ring);
        return;
    }

    if (io_inflight_) io_inflight_--;
    if (fsync_inflight_) fsync_inflight_--;
    if (request->everysec) everysec_fsync_inflight_ = false;
    truncate_failed_write_if_idle();
    if (request->waiter) {
        request->waiter->result = result < 0 ? result : 0;
        request->waiter->done = true;
        return;
    }
    if (result < 0) {
        fail("AOF data-sync failed", -result);
        wake_gate_waiters(writer, ring);
        return;
    }
    fsyncs_.fetch_add(1, std::memory_order_relaxed);
    if (!request->sync_sequences.empty()) {
        if (request->had_short) {
            short_sync_needed_ = true;
        } else {
            for (uint64_t sequence : request->sync_sequences) {
                if (!mark_post_durable(sequence)) {
                    fail("AOF durable frontier did not advance");
                    break;
                }
            }
        }
    }
    if (request->sync_target) {
        const uint64_t written = written_sequence_.load(std::memory_order_acquire);
        if (written >= request->sync_target) {
            uint64_t durable = durable_sequence_.load(std::memory_order_relaxed);
            if (request->sync_target > durable) durable = request->sync_target;
            for (auto it = durable_out_of_order_.begin(); it != durable_out_of_order_.end();) {
                if (*it <= durable)
                    it = durable_out_of_order_.erase(it);
                else
                    ++it;
            }
            while (durable_out_of_order_.erase(durable + 1)) durable++;
            durable_sequence_.store(durable, std::memory_order_release);
        } else {
            // A positive short write lets the linked sync run after only the prefix. The remainder
            // is already resubmitted; force an immediate conservative sync after its CQE.
            last_fsync_ms_ = 0;
        }
    }
    wake_gate_waiters(writer, ring);
}

uint32_t AofManager::pump_io_completions(ThreadCtx& writer, Ring& ring) {
    return ring.for_each_cqe_filtered([&](io_uring_cqe* cqe) {
        if (ur_kind(cqe->user_data) != UrKind::AofIo) return false;
        on_io_complete(writer, ring, ur_ptr<void>(cqe->user_data), cqe->res);
        return true;
    });
}

bool AofManager::write_frame_normal(const AofChunk& chunk) {
    if (chunk.sid < 0 || static_cast<uint32_t>(chunk.sid) >= nshards_) return false;
    const uint32_t sid = static_cast<uint32_t>(chunk.sid);
    if (chunk.sequence != next_sequence_[sid]++) return false;
    uint8_t header[kFrameHeaderBytes] = {};
    snapshot_put_u32(header, kFrameTag);
    snapshot_put_u32(header + 4, sid);
    snapshot_put_u32(header + 8, chunk.sequence);
    snapshot_put_u32(header + 12, chunk.flags);
    snapshot_put_u32(header + 16, static_cast<uint32_t>(chunk.bytes.size()));
    snapshot_put_u32(header + 20, kFrameHeaderBytes);
    snapshot_put_u64(header + 24, snapshot_checksum(chunk.bytes.data(), chunk.bytes.size()));
    snapshot_put_u64(header + 32, snapshot_checksum(header, 32));
    if (!write_frame_counted(fd_, header, sizeof(header), chunk.bytes.data(), chunk.bytes.size(),
                             file_offset_)) {
        const int truncate_result = ::ftruncate(fd_, static_cast<off_t>(last_good_offset_));
        (void)truncate_result;
        file_offset_ = last_good_offset_;
        return false;
    }
    if (chunk.flags & AofFrameLargeEnd)
        last_good_offset_ = file_offset_;
    else if (stream_owner_.open_token())
        last_good_offset_ = file_offset_;
    records_written_.fetch_add(chunk.records, std::memory_order_relaxed);
    current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
    return true;
}

void AofManager::note_group_fragment(const AofChunk& chunk) {
    if (!chunk.group || !chunk.group_fragment_last || chunk.sid < 0) return;
    AofGroupDecision& group = *chunk.group;
    for (size_t index = 0; index < group.participants.size(); index++) {
        if (group.participants[index] != static_cast<uint32_t>(chunk.sid)) continue;
        group.dependencies[index].sequence = chunk.sequence;
        group.dependency_seen[index] = 1;
        uint64_t remaining = debug_stop_after_fragments_.load(std::memory_order_acquire);
        while (remaining && !debug_stop_after_fragments_.compare_exchange_weak(
                                remaining, remaining - 1, std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
        }
        if (remaining == 1) {
            ::raise(SIGKILL);
            ::_exit(86);
        }
        return;
    }
    fail("AOF group fragment names a non-participant shard");
}

bool AofManager::group_dependencies_ready(const AofGroupDecision& group) const {
    if (group.dependencies.size() != group.participants.size() ||
        group.dependency_seen.size() != group.participants.size())
        return false;
    for (uint8_t seen : group.dependency_seen)
        if (!seen) return false;
    return true;
}

bool AofManager::prepare_group_commit(const OpenStreamToken&, AofChunk& chunk, uint8_t* header) {
#if TOMO_STRICT_BUILD
    // strict13aof: a GCMT reserved before its decision (aof_prepare_commit) whose group aborted
    // becomes a GroupAbort record in the same slot: no fragment of an aborted group is ever posted
    // (resolve_groups drops them), so the record names only the ticket (0 when none was drawn).
    if (chunk.group && chunk.group->aborted.load(std::memory_order_acquire)) {
        try {
            chunk.bytes.assign(kRecordHeaderBytes, 0);
        } catch (const std::bad_alloc&) {
            return false;
        }
        uint8_t* record = chunk.bytes.data();
        snapshot_put_u32(record, kRecordTag);
        record[4] = static_cast<uint8_t>(AofRecordKind::GroupAbort);
        record[7] = 1;
        snapshot_put_u32(record + 12, kRecordHeaderBytes);
        snapshot_put_u64(record + 24, chunk.slots.empty() ? UINT64_MAX : chunk.slots.front());
        snapshot_put_u64(record + 32, chunk.group->ticket.load(std::memory_order_acquire));
    } else
#endif
    if (chunk.group) {
        if (!chunk.group || !group_dependencies_ready(*chunk.group)) return false;
        const uint64_t ticket = chunk.group->ticket.load(std::memory_order_acquire);
        if (!ticket || chunk.group->aborted.load(std::memory_order_acquire)) return false;
        const uint64_t payload_len = 4 + chunk.group->dependencies.size() * 8;
        try {
            chunk.bytes.assign(kRecordHeaderBytes + payload_len, 0);
        } catch (const std::bad_alloc&) {
            return false;
        }
        uint8_t* record = chunk.bytes.data();
        snapshot_put_u32(record, kRecordTag);
        record[4] = static_cast<uint8_t>(AofRecordKind::GroupCommit);
        record[7] = 1;
        snapshot_put_u32(record + 12, kRecordHeaderBytes);
        snapshot_put_u64(record + 16, payload_len);
#if TOMO_STRICT_BUILD
        // strict13aof: the GCMT's commit-order slot in the expire field (1.1.7 ignores it here).
        snapshot_put_u64(record + 24, chunk.slots.empty() ? UINT64_MAX : chunk.slots.front());
#else
        snapshot_put_u64(record + 24, static_cast<uint64_t>(-1));
#endif
        snapshot_put_u64(record + 32, ticket);
        snapshot_put_u32(record + kRecordHeaderBytes,
                         static_cast<uint32_t>(chunk.group->dependencies.size()));
        size_t pos = kRecordHeaderBytes + 4;
        for (const AofGroupDependency& dependency : chunk.group->dependencies) {
            snapshot_put_u32(record + pos, dependency.sid);
            snapshot_put_u32(record + pos + 4, dependency.sequence);
            pos += 8;
        }
    }

    snapshot_put_u32(header, kFrameTag);
    snapshot_put_u32(header + 4, UINT32_MAX);  // physical control stream
    snapshot_put_u32(header + 8, 0);           // control frames need no logical shard sequence
    snapshot_put_u32(header + 16, static_cast<uint32_t>(chunk.bytes.size()));
    snapshot_put_u32(header + 20, kFrameHeaderBytes);
    snapshot_put_u64(header + 24, snapshot_checksum(chunk.bytes.data(), chunk.bytes.size()));
    snapshot_put_u64(header + 32, snapshot_checksum(header, 32));
    return true;
}

bool AofManager::write_group_commit_normal(const OpenStreamToken& stream, AofChunk& chunk) {
    uint8_t header[kFrameHeaderBytes] = {};
    if (!prepare_group_commit(stream, chunk, header)) return false;
    if (!write_frame_counted(fd_, header, sizeof(header), chunk.bytes.data(), chunk.bytes.size(),
                             file_offset_)) {
        const int truncate_result = ::ftruncate(fd_, static_cast<off_t>(last_good_offset_));
        (void)truncate_result;
        file_offset_ = last_good_offset_;
        return false;
    }
    last_good_offset_ = file_offset_;
    current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
    records_written_.fetch_add(1, std::memory_order_relaxed);
#if TOMO_STRICT_BUILD
    if (chunk.group && !chunk.group->aborted.load(std::memory_order_acquire))
#else
    if (chunk.group)
#endif
        groups_committed_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool AofManager::submit_prepared_frame_uring(std::unique_ptr<AofChunk> chunk,
                                             const uint8_t* prepared_header, Ring& ring,
                                             io_uring_sqe*& last_write) {
    (void)ring;
    (void)last_write;
    auto* request = static_cast<AofIoRequest*>(current_uring_write_);
    if (!request) {
        request = new (std::nothrow) AofIoRequest();
        if (!request) return false;
        request->fd = fd_;
        request->offset = file_offset_;
        request->safe_offset = last_good_offset_;
        try {
            request->frame_headers.reserve(256);
            request->chunks.reserve(256);
        } catch (const std::bad_alloc&) {
            delete request;
            return false;
        }
        current_uring_write_ = request;
    }
    std::array<uint8_t, kFrameHeaderBytes> header{};
    std::memcpy(header.data(), prepared_header, header.size());

    const uint32_t flags = chunk->flags;
#if TOMO_STRICT_BUILD
    const bool slots_submitted = mark_slots_submitted(*chunk);
#else
    const uint64_t post_sequence = chunk->post_sequence;
#endif
    const bool group_commit = chunk->group_commit;
    const size_t frame_bytes = kFrameHeaderBytes + chunk->bytes.size();
    try {
        request->frame_headers.push_back(header);
        request->chunks.push_back(std::move(chunk));
    } catch (const std::bad_alloc&) {
        if (request->frame_headers.size() > request->chunks.size())
            request->frame_headers.pop_back();
        return false;
    }
    request->remaining += frame_bytes;
    request->contains_group_commit |= group_commit;

    file_offset_ += frame_bytes;
    if (flags & AofFrameLargeEnd)
        last_good_offset_ = file_offset_;
    else if (stream_owner_.open_token())
        last_good_offset_ = file_offset_;
    if (group_commit) last_good_offset_ = file_offset_;
#if TOMO_STRICT_BUILD
    if (!slots_submitted) {
#else
    if (!mark_post_submitted(post_sequence)) {
#endif
        fail("AOF submitted frontier did not advance");
        return true;
    }
    return true;
}

bool AofManager::submit_data_frame_uring(std::unique_ptr<AofChunk> chunk, Ring& ring,
                                         io_uring_sqe*& last_write) {
    if (chunk->sid < 0 || static_cast<uint32_t>(chunk->sid) >= nshards_) return false;
    const uint32_t sid = static_cast<uint32_t>(chunk->sid);
    if (chunk->sequence != next_sequence_[sid]++) return false;
    std::array<uint8_t, kFrameHeaderBytes> header{};
    snapshot_put_u32(header.data(), kFrameTag);
    snapshot_put_u32(header.data() + 4, sid);
    snapshot_put_u32(header.data() + 8, chunk->sequence);
    snapshot_put_u32(header.data() + 12, chunk->flags);
    snapshot_put_u32(header.data() + 16, static_cast<uint32_t>(chunk->bytes.size()));
    snapshot_put_u32(header.data() + 20, kFrameHeaderBytes);
    snapshot_put_u64(header.data() + 24,
                     snapshot_checksum(chunk->bytes.data(), chunk->bytes.size()));
    snapshot_put_u64(header.data() + 32, snapshot_checksum(header.data(), 32));
    return submit_prepared_frame_uring(std::move(chunk), header.data(), ring, last_write);
}

bool AofManager::submit_group_commit_uring(const OpenStreamToken& stream,
                                           std::unique_ptr<AofChunk> chunk, Ring& ring,
                                           io_uring_sqe*& last_write) {
    std::array<uint8_t, kFrameHeaderBytes> header{};
    if (!prepare_group_commit(stream, *chunk, header.data())) return false;
    return submit_prepared_frame_uring(std::move(chunk), header.data(), ring, last_write);
}

void AofManager::note_control_deferral(const LargeStreamToken&) {
    for (const std::unique_ptr<AofChunk>& held : pending_commits_) {
        if (held->group && group_dependencies_ready(*held->group)) {
            control_defers_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

uint32_t AofManager::drain_pending_commits(const OpenStreamToken& stream, uint32_t& budget,
                                           Ring& ring, io_uring_sqe*& last_write) {
    // Only OpenStreamToken can reach either control-frame writer. A large record exchanges that
    // capability for LargeStreamToken, so no scheduling path in the held state can append a GCMT.
    uint32_t written = 0;
    for (size_t index = 0; index < pending_commits_.size() && budget;) {
        AofChunk& chunk = *pending_commits_[index];
#if TOMO_STRICT_BUILD
        // A reserved GCMT waits for its decision; an aborted one is written at once.
        if (chunk.group && !chunk.group->aborted.load(std::memory_order_acquire) &&
            (!chunk.group->ticket.load(std::memory_order_acquire) ||
             !group_dependencies_ready(*chunk.group))) {
#else
        if (chunk.group && !group_dependencies_ready(*chunk.group)) {
#endif
            index++;
            continue;
        }
        const bool ok = engine_ == PersistIoEngine::Normal
                            ? write_group_commit_normal(stream, chunk)
                            : submit_group_commit_uring(stream, std::move(pending_commits_[index]),
                                                        ring, last_write);
        if (!ok) {
            fail("AOF GCMT write failed", errno);
            return written;
        }
        if (engine_ == PersistIoEngine::Normal) {
#if TOMO_STRICT_BUILD
            if (!mark_slots_written(chunk)) {
#else
            if (!mark_post_written(chunk.post_sequence)) {
#endif
                fail("AOF post frontier did not advance");
                return written;
            }
            pending_chunks_.fetch_sub(1, std::memory_order_release);
        }
        pending_commits_.erase(pending_commits_.begin() + index);
        budget--;
        written++;
    }
    return written;
}

bool AofManager::drain_producer(uint32_t producer, uint32_t& budget, uint32_t& consumed, Ring& ring,
                                io_uring_sqe*& last_write) {
    AofChunk* chunk = nullptr;
    while (budget && chunk_in_[producer].recv(chunk)) {
        if (chunk->group_commit) {
            try {
                pending_commits_.emplace_back(chunk);
            } catch (const std::bad_alloc&) {
                delete chunk;
                chunk_in_[producer].retire();
                pending_chunks_.fetch_sub(1, std::memory_order_release);
                fail("out of memory retaining AOF GCMT");
                return false;
            }
            chunk_in_[producer].retire();
            budget--;
            consumed++;
            continue;
        }
        const uint32_t flags = chunk->flags;
        bool valid = true;
        if (const OpenStreamToken* open = stream_owner_.open_token()) {
            if (flags & AofFrameLargeEnd) valid = false;
            if (flags & AofFrameLargeBegin)
                stream_owner_.begin_large(*open, producer, file_offset_);
        } else {
            const LargeStreamToken* large = stream_owner_.large_token();
            if (!large || large->producer() != producer || (flags & AofFrameLargeBegin))
                valid = false;
        }
        int write_error = EIO;
        if (valid && engine_ == PersistIoEngine::Normal) {
            valid = write_frame_normal(*chunk);
            if (!valid) write_error = errno;
        }
        if (valid && engine_ == PersistIoEngine::Normal) note_group_fragment(*chunk);
        if (valid && engine_ == PersistIoEngine::Normal)
#if TOMO_STRICT_BUILD
            valid = mark_slots_written(*chunk);
#else
            valid = mark_post_written(chunk->post_sequence);
#endif
        if (valid && engine_ == PersistIoEngine::Uring) {
            std::unique_ptr<AofChunk> owned(chunk);
            valid = submit_data_frame_uring(std::move(owned), ring, last_write);
            chunk = nullptr;
        }
        if (valid && (flags & AofFrameLargeEnd)) {
            const LargeStreamToken* large = stream_owner_.large_token();
            if (!large || large->producer() != producer)
                valid = false;
            else
                stream_owner_.finish_large(*large);
        }
        if (engine_ == PersistIoEngine::Normal) delete chunk;
        chunk_in_[producer].retire();
        if (engine_ == PersistIoEngine::Normal || !valid)
            pending_chunks_.fetch_sub(1, std::memory_order_release);
        budget--;
        consumed++;
        if (!valid) {
            fail("AOF frame ordering or write failed", write_error);
            return false;
        }
    }
    // Only a spent budget leaves frames for this writer's own next pass. A drain that found the
    // channel empty must leave the taken bit clear: a frame pushed after that empty recv belongs
    // to its producer's 0->1 edge, and setting the bit here would swallow that edge's wake.
    if (!budget && chunk_in_[producer].depth()) chunk_notify_.set(producer);
    return true;
}

uint32_t AofManager::writer_pass(ThreadCtx& writer, Ring& ring, bool drain_all) {
    if (!configured_ || writer.id() != writer_tid_ || fd_ < 0 || failed()) return 0;
    if (engine_ == PersistIoEngine::Uring && fsync_policy() == AppendFsyncPolicy::Always &&
        fsync_inflight_ >= kAofAlwaysMaxChains)
        return 0;
    if (engine_ == PersistIoEngine::Uring && fsync_policy() == AppendFsyncPolicy::Everysec &&
        io_inflight_ && monotonic_ms() - last_fsync_ms_ >= 1000)
        return 0;
    {
        std::lock_guard<std::mutex> lock(chunk_in_[writer_tid_].function_journal_mu);
        while (!chunk_in_[writer_tid_].function_journal.empty()) {
            try {
                pending_commits_.push_back(
                    std::move(chunk_in_[writer_tid_].function_journal.front()));
            } catch (const std::bad_alloc&) {
                fail("out of memory staging FUNCTION journal");
                return 0;
            }
            chunk_in_[writer_tid_].function_journal.erase(
                chunk_in_[writer_tid_].function_journal.begin());
        }
    }
    if (!chunk_in_[writer_tid_].sealing_on_writer) {
        maybe_schedule_auto_rewrite();
        maybe_start_rewrite(writer, ring);
    }
    const uint64_t written_before = written_sequence_.load(std::memory_order_relaxed);
    uint32_t budget = drain_all || engine_ == PersistIoEngine::Uring ? 256 : kWriterFramesPerPass;
    uint32_t consumed = 0;
    io_uring_sqe* last_write = nullptr;
    if (const LargeStreamToken* large = stream_owner_.large_token()) {
        const uint32_t producer = large->producer();
        note_control_deferral(*large);
        // Take the owner's notify bit before draining it, exactly as the open-stream branch does,
        // and put back every other producer's bit for the record's end. A bit left set across a
        // large record suppressed the owner's 0->1 wake edge for every later frame, so this writer
        // slept out its park timeout on each dry spell while every gated reply waited (F4).
        const uint32_t word = (producer >> 6) & (NotifyMask::kWords - 1);
        const uint64_t others = chunk_notify_.take(word) & ~(uint64_t{1} << (producer & 63));
        if (others) chunk_notify_.restore(word, others);
        drain_producer(producer, budget, consumed, ring, last_write);
        if (written_sequence_.load(std::memory_order_relaxed) != written_before)
            wake_gate_waiters(writer, ring);
        return consumed + maybe_sync(writer, ring, last_write);
    }
    const OpenStreamToken* open = stream_owner_.open_token();
    consumed += drain_pending_commits(*open, budget, ring, last_write);
    for (uint32_t word = 0; word < NotifyMask::kWords && budget; word++) {
        uint64_t bits = chunk_notify_.take(word);
        while (bits && budget && stream_owner_.open_token()) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            const uint32_t producer = word * 64 + bit;
            if (producer < nthreads_) drain_producer(producer, budget, consumed, ring, last_write);
        }
        while (bits) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            chunk_notify_.set(word * 64 + bit);
        }
    }
    if (drain_all && consumed == 0 && stream_owner_.open_token()) {
        for (uint32_t visited = 0; visited < nthreads_ && budget; visited++) {
            const uint32_t producer = writer_cursor_++ % nthreads_;
            drain_producer(producer, budget, consumed, ring, last_write);
            if (!stream_owner_.open_token()) break;
        }
    }
    if (budget) {
        if (const OpenStreamToken* tail_open = stream_owner_.open_token())
            consumed += drain_pending_commits(*tail_open, budget, ring, last_write);
        else
            note_control_deferral(*stream_owner_.large_token());
    }
    if (written_sequence_.load(std::memory_order_relaxed) != written_before)
        wake_gate_waiters(writer, ring);
    return consumed + maybe_sync(writer, ring, last_write);
}

bool AofManager::wait_until_drained(uint32_t timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (pending_chunks() && std::chrono::steady_clock::now() < deadline) {
        if (Ring* ring = writer_ring_.load(std::memory_order_acquire)) {
            (void)ring;
        }
        std::this_thread::yield();
    }
    return pending_chunks() == 0;
}

void AofManager::note_buffered(int32_t sid) {
    // Chunk creation, not an operation stamp. A sealed chunk is never extended.
    // Shard migration already requires the source to post before relinquishing it.
    auto& counter = chunk_in_[server_->worker_of_shard(sid)].buffered;
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

bool AofManager::/* TOMO_TOOL_BIND defer_completion */ defer_completion(uint32_t producer, Op& op,
                                                                        Client* client) {
#if TOMO_STRICT_BUILD
    if (!configured_ ||
        (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && !op.has_multi_state()))
        return false;  // EXEC's public spec is ConnLocal|Transaction
    // BUGS15 (strict engine only since rel21, owner decision 3): every policy holds a write's
    // completion until its records are handed to the kernel (always: the durable frontier, as
    // before; everysec and no: the written frontier, write(2) completed, completion_gate_ready).
    // The IO send gate alone took its target once and served completions that joined its batch
    // later: acknowledged writes were lost at a process crash. Everysec/no without recording (off,
    // or after an AOF failure) holds nothing.
    if (fsync_policy() != AppendFsyncPolicy::Always) {
        if (!recording()) return false;
    } else if (failed()) {
        // Also covers changing appendfsync to always after an earlier no/everysec
        // error: no new completion may enter a permanently failed receipt queue.
        fail("cannot acknowledge writes after an AOF failure");
    }
#else
    // rel21 (owner decision 3): the default engine holds a write's completion under appendfsync
    // always only (the durable frontier), as before bugs15. Under everysec and no its reply can
    // leave before the record's write(2) (the IO send gate takes its target once, and a completion
    // can be published before its owner posts the chunk holding the record), so a process crash
    // can lose an acknowledged write (README "Differences from Redis"). The strict engine holds.
    if (!configured_ || fsync_policy() != AppendFsyncPolicy::Always ||
        (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && !op.has_multi_state()))
        return false;  // EXEC's public spec is ConnLocal|Transaction
    // Also covers changing appendfsync to always after an earlier no/everysec
    // error: no new completion may enter a permanently failed receipt queue.
    if (failed()) fail("cannot acknowledge writes after an AOF failure");
#endif
    // Blocking completion can be offered by the last task and by a registry wake.
    // Only that path needs a claim. Ordinary completions retain their single-owner
    // release store: no added RMW on SET. Both states pin the ROB slot and Client.
    if (op.has_blocking_state()) {
        OpState expected = OpState::Free;
        if (!op.state.compare_exchange_strong(expected, OpState::AofWait,
                                              std::memory_order_acq_rel))
            return expected == OpState::AofWait || expected == OpState::Done;
    } else {
        op.state.store(OpState::AofWait, std::memory_order_release);
    }
    try {
        ChunkChan& channel = chunk_in_[producer];
        channel.pending.push_back({&op, client});
        channel.pending_remote |=
            op.has_scatter_state() || op.has_multi_state() || op.has_blocking_state();
    } catch (const std::bad_alloc&) {
        // Never manufacture a successful acknowledgement after losing its receipt.
        fail("out of memory retaining AOF completion");
    }
    return true;
}

bool AofManager::completions_pending(uint32_t producer) const {
    return chunk_in_ &&
           (!chunk_in_[producer].pending.empty() || !chunk_in_[producer].completions.empty());
}

uint32_t AofManager::finish_completions(uint32_t producer, bool all_posted, void* context,
                                        void (*notify)(void*, Client*)) {
    if (!chunk_in_) return 0;
    ChunkChan& channel = chunk_in_[producer];
    if (all_posted)
        channel.published.store(channel.buffered.load(std::memory_order_relaxed),
                                std::memory_order_release);
    if (failed()) {
#if TOMO_STRICT_BUILD
        if (fsync_policy() == AppendFsyncPolicy::Always) {
            fail("cannot complete writes after an AOF failure");
            return 0;
        }
        // BUGS15 (strict engine): everysec/no after an AOF failure release what they held (replies
        // were not gated once recording stopped before; later writes are refused with MISCONF).
        if (channel.pending.empty() && channel.completions.empty()) return 0;
        uint32_t released = 0;
        Server::ClientWorkScope client_work(*server_, producer);
        const auto release = [&](std::vector<Completion>& entries) {
            std::vector<Completion> ready;
            ready.swap(entries);  // detach before callbacks, as below
            for (const Completion& completion : ready) {
                completion.op->state.store(OpState::Done, std::memory_order_release);
                notify(context, completion.client);
                ++released;
            }
        };
        release(channel.pending);
        channel.pending_remote = false;
        while (!channel.completions.empty()) {
            CompletionBatch ready = std::move(channel.completions.front());
            channel.completions.pop_front();
            release(ready.entries);
        }
        return released;
#else
        // rel21 (owner decision 3): the default engine holds always-policy completions only.
        if (fsync_policy() == AppendFsyncPolicy::Always)
            fail("cannot complete writes after an AOF failure");
        return 0;
#endif
    }
    if (all_posted && !channel.pending.empty()) {
        try {
            CompletionBatch batch;
            // A non-atomic scatter or blocking pop can finish on a different
            // owner from its last mutation. Snapshot generations once per batch,
            // after final-fragment acquires, never foreign staging memory.
            if (channel.pending_remote) {
                batch.dependencies = std::make_unique<uint64_t[]>(nthreads_);
                for (uint32_t tid = 0; tid < nthreads_; ++tid)
                    batch.dependencies[tid] =
                        chunk_in_[tid].buffered.load(std::memory_order_acquire);
            }
            channel.completions.push_back(std::move(batch));
            channel.completions.back().entries.swap(channel.pending);
            channel.pending.swap(channel.reusable);
            channel.pending_remote = false;
        } catch (const std::bad_alloc&) {
            fail("out of memory retaining AOF completion batch");
            return 0;
        }
    }
    if (channel.completions.empty()) return 0;
#if TOMO_STRICT_BUILD
    // BUGS15 (strict engine): the owner completion gate. Always waits for the durable frontier (as
    // before); everysec and no wait for the written frontier: every record posted up to the target
    // was handed to the kernel (write(2) completed), so a process crash cannot lose the
    // acknowledged write. (reply_gate_ready, the IO send gate, keeps its rules: no holds nothing.)
    const auto completion_gate_ready = [this](uint64_t target) {
        if (!recording() || target == 0) return true;
        const uint64_t frontier = fsync_policy() == AppendFsyncPolicy::Always
                                      ? durable_sequence_.load(std::memory_order_acquire)
                                      : written_sequence_.load(std::memory_order_acquire);
        return frontier >= target;
    };
#endif
    uint32_t work = 0;
    // sweep() and snapshot-control callers need the same Client lifetime bracket
    // as execute(): Done can let the IO owner start its deferred-close grace.
    Server::ClientWorkScope client_work(*server_, producer);
    while (!channel.completions.empty()) {
        CompletionBatch& front = channel.completions.front();
        if (front.target == UINT64_MAX) {
            bool posted = true;
            if (front.dependencies) {
                for (uint32_t tid = 0; tid < nthreads_; ++tid)
                    posted &= chunk_in_[tid].published.load(std::memory_order_acquire) >=
                              front.dependencies[tid];
            }
            if (!posted) return work + 1;      // remote owners still need publication service
            front.target = posted_sequence();  // ONE frontier per pass, no per-op sequence stamp
            front.dependencies.reset();
        }
#if TOMO_STRICT_BUILD
        if (!completion_gate_ready(front.target)) {
            register_send_gate_wait(producer);
            // Register before the second acquire: a writer racing this registration
            // either wakes us or has already published the frontier we now observe.
            if (!completion_gate_ready(front.target)) break;
        }
#else
        // rel21 (owner decision 3): the default engine's deferred (always) completions wait on the
        // IO send gate's rule, reply_gate_ready, as before bugs15.
        if (!reply_gate_ready(front.target)) {
            register_send_gate_wait(producer);
            // Register before the second acquire: a writer racing this registration
            // either wakes us or has already published the frontier we now observe.
            if (!reply_gate_ready(front.target)) break;
        }
#endif
        CompletionBatch ready = std::move(front);
        channel.completions.pop_front();
        // Detach before callbacks: a fused notification can retire the Op and
        // re-enter owner work. Never touch a completion after publishing its Done.
        for (const Completion& completion : ready.entries) {
            completion.op->state.store(OpState::Done, std::memory_order_release);
            notify(context, completion.client);
            ++work;
        }
        ready.entries.clear();
        if (ready.entries.capacity() > channel.reusable.capacity())
            ready.entries.swap(channel.reusable);
    }
    return work;
}

bool AofManager::/* TOMO_TOOL_BIND producers_stopped */ producers_stopped() const {
    if (!chunk_in_) return true;
    for (uint32_t tid = 0; tid < nthreads_; ++tid)
        if (!chunk_in_[tid].stopped.load(std::memory_order_acquire)) return false;
    return true;
}

static void aof_debug_marker(const char* path, const char* suffix) {
    if (!path) return;
    FILE* file = std::fopen((std::string(path) + suffix).c_str(), "w");
    if (!file) std::abort();
    std::fclose(file);
}

void AofManager::/* TOMO_TOOL_BIND worker_shutdown */ worker_shutdown(uint32_t tid) {
    if (!configured_ || !chunk_in_) return;
    ThreadCtx& self = server_->thread(tid);
    Ring* ring = self.ring();
    ChunkChan& channel = chunk_in_[tid];
    if (writer_is(tid)) aof_debug_marker(channel.debug_window, ".stopping");
    channel.execution_stopped.store(true, std::memory_order_release);
    // Recovery can fail before main has even created the IO workers. No AOF
    // producer was enabled then, so there is no writer/producer rendezvous to do.
    if (!writer_ready_.load(std::memory_order_acquire)) {
        channel.stopped.store(true, std::memory_order_release);
        return;
    }
    for (;;) {
        bool stopped = true;
        for (uint32_t other = 0; other < nthreads_; ++other)
            stopped &= chunk_in_[other].execution_stopped.load(std::memory_order_acquire);
        if (stopped) break;
        if (ring && writer_is(tid)) {
            writer_pass(self, *ring, true);
            ring->submit_and_reap();
            pump_io_completions(self, *ring);
        }
        std::this_thread::yield();
    }
    // This is the end of the physical worker, including FLIP role gaps and early
    // boot exits. A role-loop epilogue alone cannot establish this lifetime edge.
    for (Shard* shard : self.shards()) {
        AofProducer& producer = shard->store().aof();
        if (!producer.has_pending()) continue;
        if (ring) {
            AofOwnerContext context{tid, ring, &self.sig()};
            while (!producer.flush(context)) {
                if (!recording()) break;  // refusal is counted and logged by post_chunk
                if (writer_is(tid)) {
                    writer_pass(self, *ring, true);
                    pump_io_completions(self, *ring);
                }
                ring->submit_and_reap();
                std::this_thread::yield();
            }
        }
        channel.pending_at_stop |= producer.has_pending();
    }
    if (ring) ring->submit_and_reap();
    channel.stopped.store(true, std::memory_order_release);
    if (writer_is(tid) && ring) writer_shutdown(self, *ring);
}

AofManager::PersistenceReport AofManager::persistence_report() const {
    PersistenceReport report;
    report.enabled = configured_;
    report.recording = recording();
    report.failed = failed();
    report.posted = posted_sequence();
    report.flushed = written_sequence_.load(std::memory_order_acquire);
    report.durable = durable_sequence_.load(std::memory_order_acquire);
    report.pending_chunks = pending_chunks();
    report.records_written = records_written();
    report.producers_expected = chunk_in_ ? nthreads_ : 0;
    if (chunk_in_)
        for (uint32_t tid = 0; tid < nthreads_; ++tid) {
            const ChunkChan& channel = chunk_in_[tid];
            report.refused += channel.refused;
            report.producers_with_pending += channel.pending_at_stop;
            report.producers_stopped += channel.stopped.load(std::memory_order_acquire);
            report.completions_pending += channel.pending.size();
            for (const auto& batch : channel.completions)
                report.completions_pending += batch.entries.size();
            report.drain_gave_up |= channel.drain_gave_up;
        }
    return report;
}

// Deliberately explicit test handshake, enabled only with --enable-debug-command.
// The marker key is held AFTER execution but BEFORE its pass can post. The driver
// either witnesses an old-code ACK and requests SIGKILL here, or releases posting
// and kills immediately after the new-code ACK. No sleeps on normal AOF paths.
void AofManager::debug_arm_ack_window(uint32_t producer, Slice key) {
    if (chunk_in_ && chunk_in_[producer].debug_window && key.n >= 18 &&
        std::memcmp(key.p, "persistfix:window:", 18) == 0)
        chunk_in_[producer].debug_armed = true;
}

void AofManager::debug_ack_window(uint32_t producer, Ring& ring) {
    if (!chunk_in_ || !chunk_in_[producer].debug_armed) return;
    ChunkChan& channel = chunk_in_[producer];
    channel.debug_armed = false;
    const std::string path(channel.debug_window);
    ring.submit_and_reap();  // publish the OLD code's notify before holding its executor
    FILE* marker = std::fopen((path + ".entered").c_str(), "w");
    if (!marker) std::abort();
    std::fprintf(marker, "%u %u\n", producer, writer_tid_);
    std::fclose(marker);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (::access((path + ".release").c_str(), F_OK) != 0) {
        if (::access((path + ".kill").c_str(), F_OK) == 0) {
            std::fprintf(stderr, "AOF ack-window: SIGKILL before post producer=%u\n", producer);
            ::kill(::getpid(), SIGKILL);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "AOF ack-window: driver did not release the window\n");
            std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void AofManager::writer_shutdown(ThreadCtx& writer, Ring& ring) {
    if (!configured_ || writer.id() != writer_tid_ || fd_ < 0) return;
    // Joining IO first/last cannot impose this order: every thread is already
    // running its epilogue. Keep consuming while the owners finish their posts.
    while (!producers_stopped()) {
#ifdef TOMO_PERSISTFIX_TEST
        if (PersistFixHooks::shutdown_wait) PersistFixHooks::shutdown_wait();
#endif
        writer_pass(writer, ring, true);
        if (engine_ == PersistIoEngine::Uring) {
            ring.submit_and_reap();
            pump_io_completions(writer, ring);
        }
        std::this_thread::yield();
    }
    for (uint32_t pass = 0; pending_chunks() && !failed() && pass < 100000; pass++) {
        const uint32_t n = writer_pass(writer, ring, true);
        if (engine_ == PersistIoEngine::Uring) {
            ring.submit_and_reap();
            pump_io_completions(writer, ring);
        }
        if (!n) std::this_thread::yield();
    }
    while (engine_ == PersistIoEngine::Uring && io_inflight_) {
        ring.submit_and_wait(1);
        pump_io_completions(writer, ring);
    }
    if (pending_chunks()) {
        chunk_in_[writer.id()].drain_gave_up = true;
        fail("shutdown AOF drain incomplete");
    }
    if (const LargeStreamToken* large = stream_owner_.large_token()) {
        const uint64_t begin_offset = large->begin_offset();
        const int truncate_result = ::ftruncate(fd_, static_cast<off_t>(begin_offset));
        (void)truncate_result;
        file_offset_ = begin_offset;
    }
    const bool synced = engine_ == PersistIoEngine::Normal ? ::fdatasync(fd_) == 0
                                                           : wait_control_sync(writer, ring, fd_);
    if (!synced)
        fail("shutdown AOF data-sync failed");
    else if (!failed())
        durable_sequence_.store(written_sequence_.load(std::memory_order_acquire),
                                std::memory_order_release);
    (void)::close(fd_);
    fd_ = -1;
    recording_.store(false, std::memory_order_release);
    writer_ring_.store(nullptr, std::memory_order_release);
    aof_debug_marker(chunk_in_[writer.id()].debug_window, ".closed");
}

void AofManager::discard_chunks() {
    delete static_cast<AofIoRequest*>(current_uring_write_);
    current_uring_write_ = nullptr;
    if (!chunk_in_) return;
    for (uint32_t producer = 0; producer < nthreads_; producer++) {
        AofChunk* chunk = nullptr;
        while (chunk_in_[producer].recv(chunk)) {
            delete chunk;
            chunk_in_[producer].retire();
        }
    }
}

std::unique_ptr<AofReplayPlan> aof_read_plan(const char* path, uint32_t expected_shards,
                                             bool truncate_tail, bool& exists, std::string& warning,
                                             std::string& error,
                                             const std::vector<uint32_t>* initial_sequences) {
    exists = false;
    warning.clear();
    error.clear();
    const int fd = ::open(path, truncate_tail ? O_RDWR | O_CLOEXEC : O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return nullptr;
        error = "could not open AOF";
        return nullptr;
    }
    exists = true;
    std::vector<uint8_t> file;
    if (!read_file(fd, file, error)) {
        ::close(fd);
        return nullptr;
    }
    if (file.size() < kFileHeaderBytes ||
        std::memcmp(file.data(), kFileMagic, sizeof(kFileMagic)) != 0 ||
        (snapshot_get_u32(file.data() + 8) != 1 && snapshot_get_u32(file.data() + 8) != 2) ||
        snapshot_get_u32(file.data() + 12) != kFileHeaderBytes ||
        snapshot_get_u64(file.data() + 64) != snapshot_checksum(file.data(), 64)) {
        error = "invalid AOF header";
        ::close(fd);
        return nullptr;
    }
    auto plan = std::make_unique<AofReplayPlan>();
    plan->routing_version = snapshot_get_u32(file.data() + 8);
    plan->shard_count = snapshot_get_u32(file.data() + 16);
    if (plan->shard_count != expected_shards) {
        error = "AOF shard count does not match --shards";
        ::close(fd);
        return nullptr;
    }
    plan->hash_kind = snapshot_get_u32(file.data() + 20);
    if (plan->hash_kind > static_cast<uint32_t>(HashKind::SipHash12)) {
        error = "AOF uses an unknown hash kind";
        ::close(fd);
        return nullptr;
    }
    plan->hash_seed = snapshot_get_u64(file.data() + 32);
    plan->sip_k0 = snapshot_get_u64(file.data() + 40);
    plan->sip_k1 = snapshot_get_u64(file.data() + 48);
    plan->sections.resize(plan->shard_count);
    if (initial_sequences && initial_sequences->size() == plan->shard_count)
        plan->next_sequence = *initial_sequences;
    else
        plan->next_sequence.assign(plan->shard_count, 0);

    size_t pos = kFileHeaderBytes;
    size_t valid = kFileHeaderBytes;
    bool active_large = false;
    uint32_t large_sid = UINT32_MAX;
    size_t large_file_pos = 0;
    size_t large_section_size = 0;
    uint32_t large_sequence = 0;
    bool torn = false;
    while (pos < file.size()) {
        if (file.size() - pos < kFrameHeaderBytes) {
            torn = true;
            break;
        }
        const uint8_t* h = file.data() + pos;
        if (snapshot_get_u32(h) != kFrameTag || snapshot_get_u32(h + 20) != kFrameHeaderBytes ||
            snapshot_get_u64(h + 32) != snapshot_checksum(h, 32)) {
            error = "invalid AOF frame header";
            ::close(fd);
            return nullptr;
        }
        const uint32_t sid = snapshot_get_u32(h + 4);
        const bool control = sid == UINT32_MAX;
        const uint32_t sequence = snapshot_get_u32(h + 8);
        const uint32_t flags = snapshot_get_u32(h + 12);
        const uint32_t length = snapshot_get_u32(h + 16);
        const uint64_t checksum = snapshot_get_u64(h + 24);
        const size_t frame_pos = pos;
        pos += kFrameHeaderBytes;
        if ((!control && (sid >= plan->shard_count || sequence != plan->next_sequence[sid]++)) ||
            (control && (sequence != 0 || flags != 0))) {
            error = "invalid AOF shard frame sequence";
            ::close(fd);
            return nullptr;
        }
        if (file.size() - pos < length) {
            if (!control) plan->next_sequence[sid]--;
            torn = true;
            pos = frame_pos;
            break;
        }
        if (checksum != snapshot_checksum(file.data() + pos, length)) {
            error = "invalid AOF frame checksum";
            ::close(fd);
            return nullptr;
        }
        if (control && active_large) {
            error = "AOF control record interleaves a large record";
            ::close(fd);
            return nullptr;
        }
        if (!active_large) {
            if (flags & AofFrameLargeEnd) {
                error = "AOF large record ends without a begin";
                ::close(fd);
                return nullptr;
            }
            if (flags & AofFrameLargeBegin) {
                if (control) {
                    error = "AOF control record cannot be large";
                    ::close(fd);
                    return nullptr;
                }
                active_large = true;
                large_sid = sid;
                large_file_pos = frame_pos;
                large_section_size = plan->sections[sid].size();
                large_sequence = sequence;
            }
        } else if (sid != large_sid || (flags & AofFrameLargeBegin)) {
            error = "interleaved AOF large record";
            ::close(fd);
            return nullptr;
        }
        try {
            // strict13aof: an OrderOrigin control frame opens an order domain at the current end
            // of every stream (control records are never inside a large record).
            if (control && length >= kRecordHeaderBytes &&
                snapshot_get_u32(file.data() + pos) == kRecordTag &&
                file[pos + 4] == static_cast<uint8_t>(AofRecordKind::OrderOrigin)) {
                AofOrderDomain domain;
                domain.origin = snapshot_get_u64(file.data() + pos + 32);
                domain.control_start = plan->control_section.size();
                domain.section_start.reserve(plan->shard_count);
                for (const auto& section : plan->sections)
                    domain.section_start.push_back(section.size());
                plan->order_domains.push_back(std::move(domain));
            }
            std::vector<uint8_t>& section = control ? plan->control_section : plan->sections[sid];
            section.insert(section.end(), file.data() + pos, file.data() + pos + length);
        } catch (const std::bad_alloc&) {
            error = "out of memory assembling AOF shard streams";
            ::close(fd);
            return nullptr;
        }
        pos += length;
        if (active_large && (flags & AofFrameLargeEnd)) {
            active_large = false;
            large_sid = UINT32_MAX;
        }
        if (!active_large) valid = pos;
    }
    if (active_large) {
        plan->sections[large_sid].resize(large_section_size);
        plan->next_sequence[large_sid] = large_sequence;
        valid = large_file_pos;
        torn = true;
    }
    if (torn) {
        if (!truncate_tail) {
            error = "truncated AOF tail";
            ::close(fd);
            return nullptr;
        }
        if (::ftruncate(fd, static_cast<off_t>(valid)) != 0) {
            error = "could not truncate torn AOF tail";
            ::close(fd);
            return nullptr;
        }
        warning = "truncated AOF tail from " + std::to_string(file.size()) + " to " +
                  std::to_string(valid) + " bytes";
    }
    ::close(fd);

    // strict13aof: records after an OrderOrigin belong to its order domain. A slotted record
    // (a strict plain record's group field, a strict GCMT/abort/FUNCTION record's expire field)
    // is replayed only inside its domain's contiguous slot run [origin, frontier], or below the
    // origin. Unslotted records and every record of a file without OrderOrigin keep the rules
    // below unchanged, so files of the default engine and of 1.1.7 load exactly as before.
    struct ControlEntry {
        uint64_t ticket = 0;  // GCMT ticket (0: a FUNCTION journal entry)
        size_t domain = SIZE_MAX;
        uint64_t slot = 0;
        size_t payload = 0;
        uint64_t length = 0;
    };
    std::vector<ControlEntry> entries;
    std::unordered_set<uint64_t> gcmt_tickets;
    auto& domains = plan->order_domains;
    for (auto& domain : domains) {
        if (!domain.origin) {
            error = "invalid AOF order origin";
            return nullptr;
        }
    }
    const auto in_domain = [&](size_t domain, uint64_t slot) {
        return domain != SIZE_MAX && slot && slot != UINT64_MAX;
    };
    size_t control_domain = SIZE_MAX;
    size_t control_pos = 0;
    while (control_pos < plan->control_section.size()) {
        while (control_domain + 1 < domains.size() &&
               domains[control_domain + 1].control_start <= control_pos)
            control_domain++;
        AofRecordKind kind;
        uint8_t type = 0, encoding = 0;
        uint32_t key_len = 0;
        uint64_t payload_len = 0, group = 0;
        int64_t expire = -1;
        size_t next = 0;
        if (!parse_record_bounds(plan->control_section, control_pos, kind, type, encoding, key_len,
                                 payload_len, expire, group, next, error))
            return nullptr;
        const size_t payload_pos = control_pos + kRecordHeaderBytes + key_len;
        const uint64_t slot = static_cast<uint64_t>(expire);
        if (kind == AofRecordKind::OrderOrigin) {
            if (key_len || payload_len || !group || control_domain == SIZE_MAX ||
                domains[control_domain].control_start != control_pos) {
                error = "invalid AOF order origin";
                return nullptr;
            }
            control_pos = next;
            continue;
        }
        if (kind == AofRecordKind::GroupAbort) {
            if (key_len || payload_len || control_domain == SIZE_MAX ||
                !in_domain(control_domain, slot)) {
                error = "invalid AOF group abort record";
                return nullptr;
            }
            domains[control_domain].slots.push_back(slot);
            if (group != UINT64_MAX) plan->ticket_floor = std::max(plan->ticket_floor, group);
            plan->replayed_records++;
            control_pos = next;
            continue;
        }
        if (kind == AofRecordKind::FunctionRestore) {
            if (key_len || group || payload_len > UINT32_MAX) {
                error = "invalid AOF FUNCTION record";
                return nullptr;
            }
            const size_t domain = in_domain(control_domain, slot) ? control_domain : SIZE_MAX;
            if (domain != SIZE_MAX) domains[domain].slots.push_back(slot);
            try {
                entries.push_back({0, domain, slot, payload_pos, payload_len});
            } catch (const std::bad_alloc&) {
                error = "out of memory reading AOF control records";
                return nullptr;
            }
            plan->replayed_records++;
            control_pos = next;
            continue;
        }
        if (kind != AofRecordKind::GroupCommit || key_len != 0 || !group || payload_len < 4) {
            error = "invalid AOF GCMT record";
            return nullptr;
        }
        const uint32_t count = snapshot_get_u32(plan->control_section.data() + payload_pos);
        if (!count || payload_len != 4 + static_cast<uint64_t>(count) * 8) {
            error = "invalid AOF GCMT participant vector";
            return nullptr;
        }
        for (uint32_t index = 0; index < count; index++) {
            const uint8_t* dependency = plan->control_section.data() + payload_pos + 4 + index * 8;
            const uint32_t sid = snapshot_get_u32(dependency);
            const uint32_t sequence = snapshot_get_u32(dependency + 4);
            if (sid >= plan->shard_count || sequence >= plan->next_sequence[sid]) {
                error = "AOF GCMT names a missing shard fragment";
                return nullptr;
            }
        }
        if (!gcmt_tickets.insert(group).second) {
            error = "duplicate AOF GCMT ticket";
            return nullptr;
        }
        const size_t domain = in_domain(control_domain, slot) ? control_domain : SIZE_MAX;
        if (domain != SIZE_MAX) domains[domain].slots.push_back(slot);
        try {
            entries.push_back({group, domain, slot, 0, 0});
        } catch (const std::bad_alloc&) {
            error = "out of memory reading AOF control records";
            return nullptr;
        }
        plan->ticket_floor = std::max(plan->ticket_floor, group);
        plan->replayed_records++;
        control_pos = next;
    }

    const auto plain_kind = [](AofRecordKind kind) {
        return kind == AofRecordKind::Put || kind == AofRecordKind::Del ||
               kind == AofRecordKind::Flush || kind == AofRecordKind::DatabaseMap;
    };
    // A unit (records of one command on one shard) is joined records followed by its end
    // marker, adjacent in its shard stream; one left open at a stream's end is torn: replay none.
    constexpr uint64_t kJoined = uint64_t{1} << 63;
    if (!domains.empty()) plan->order_torn_start.assign(plan->shard_count, SIZE_MAX);
    for (uint32_t sid = 0; sid < plan->shard_count; sid++) {
        const auto& section = plan->sections[sid];
        size_t record_pos = 0;
        size_t domain = SIZE_MAX;
        uint64_t open_unit = 0;
        size_t open_start = 0;
        while (record_pos < section.size()) {
            while (domain + 1 < domains.size() && domains[domain + 1].section_start[sid] <= record_pos)
                domain++;
            AofRecordKind kind;
            uint8_t type = 0, encoding = 0;
            uint32_t key_len = 0;
            uint64_t payload_len = 0, group = 0;
            int64_t expire = -1;
            size_t next = 0;
            if (!parse_record_bounds(section, record_pos, kind, type, encoding, key_len,
                                     payload_len, expire, group, next, error))
                return nullptr;
            (void)type;
            (void)encoding;
            (void)key_len;
            (void)payload_len;
            (void)expire;
            if (kind < AofRecordKind::Put || kind > AofRecordKind::GroupFlush) {
                error = "unknown AOF record kind";
                return nullptr;
            }
            if ((kind == AofRecordKind::GroupPut || kind == AofRecordKind::GroupDel ||
                 kind == AofRecordKind::GroupDatabaseMap || kind == AofRecordKind::GroupFlush) &&
                !group) {
                error = "AOF group fragment has no ticket";
                return nullptr;
            }
            const bool unit_end = kind == AofRecordKind::Timestamp && type == kAofUnitEndType;
            if (domain != SIZE_MAX && group && (plain_kind(kind) || unit_end)) {
                const uint64_t slot = group & ~kJoined;
                if (plain_kind(kind) && (group & kJoined)) {
                    if (open_unit != slot) {
                        if (open_unit) {
                            error = "interleaved AOF commit-order units";
                            return nullptr;
                        }
                        open_unit = slot;
                        open_start = record_pos;
                    }
                } else {
                    if (unit_end) {
                        if (open_unit != slot) {
                            error = "AOF commit-order unit end without its records";
                            return nullptr;
                        }
                        open_unit = 0;
                    } else if (open_unit) {
                        error = "interleaved AOF commit-order units";
                        return nullptr;
                    }
                    try {
                        domains[domain].slots.push_back(slot);  // a slot, not a ticket
                    } catch (const std::bad_alloc&) {
                        error = "out of memory reading AOF order slots";
                        return nullptr;
                    }
                }
            } else {
                plan->ticket_floor = std::max(plan->ticket_floor, group);
            }
            plan->replayed_records++;
            record_pos = next;
        }
        if (open_unit) plan->order_torn_start[sid] = open_start;
    }

    // Each domain's frontier: the end of the contiguous slot run that starts at its origin.
    for (auto& domain : domains) {
        std::sort(domain.slots.begin(), domain.slots.end());
        domain.frontier = domain.origin - 1;
        for (uint64_t slot : domain.slots) {
            if (slot <= domain.frontier) continue;
            if (slot != domain.frontier + 1) break;
            domain.frontier = slot;
        }
        std::vector<uint64_t>().swap(domain.slots);
    }
    const auto kept = [&](size_t domain, uint64_t slot) {
#ifdef TOMO_AOF13_NC_NO_CUT
        // Negative-control image only: replay every record, as before strict13aof.
        (void)domain;
        (void)slot;
        return true;
#else
        return domain == SIZE_MAX || slot < domains[domain].origin ||
               slot <= domains[domain].frontier;
#endif
    };
    try {
        for (const ControlEntry& entry : entries) {
            if (!kept(entry.domain, entry.slot)) {
                plan->order_cut_records++;
                continue;
            }
            if (entry.ticket)
                plan->committed_groups.insert(entry.ticket);
            else
                plan->function_journal.emplace_back(
                    reinterpret_cast<const char*>(plan->control_section.data() + entry.payload),
                    entry.length);
        }
    } catch (const std::bad_alloc&) {
        error = "out of memory reading AOF control records";
        return nullptr;
    }
    for (uint32_t sid = 0; sid < plan->shard_count; sid++) {
        const auto& section = plan->sections[sid];
        size_t record_pos = 0;
        size_t domain = SIZE_MAX;
        while (record_pos < section.size()) {
            while (domain + 1 < domains.size() && domains[domain + 1].section_start[sid] <= record_pos)
                domain++;
            const uint8_t* h = section.data() + record_pos;
            const AofRecordKind kind = static_cast<AofRecordKind>(h[4]);
            const uint64_t group = snapshot_get_u64(h + 32);
            if ((kind == AofRecordKind::GroupPut || kind == AofRecordKind::GroupDel ||
                 kind == AofRecordKind::GroupDatabaseMap || kind == AofRecordKind::GroupFlush) &&
                !plan->committed_groups.count(group))
                plan->groups_skipped++;
            if (domain != SIZE_MAX && group && plain_kind(kind) &&
                (!kept(domain, group & ~kJoined) || record_pos >= plan->order_torn_start[sid]))
                plan->order_cut_records++;
            record_pos += kRecordHeaderBytes + snapshot_get_u32(h + 8) + snapshot_get_u64(h + 16);
        }
    }
    if (plan->ticket_floor == UINT64_MAX) {
        error = "AOF group ticket space is exhausted";
        return nullptr;
    }
    return plan;
}

bool aof_read_recovery(const Config& config, uint32_t expected_shards,
                       std::unique_ptr<SnapshotLoadPlan>& base,
                       std::vector<std::unique_ptr<AofReplayPlan>>& increments,
                       std::string& warning, std::string& error) {
    base.reset();
    increments.clear();
    warning.clear();
    error.clear();
    // CONFIG SET changes recovery policy without touching the active writer.
    // At boot the CONFIG table is empty, so the parsed startup value wins.
    const bool load_truncated = command_aof_load_truncated(config.aof_load_truncated);
    const std::string directory = aof_directory_path(config);
    const std::string basename =
        plain_name(config.appendfilename) ? config.appendfilename : "appendonly.aof";
    const std::string manifest_path = directory + "/" + basename + ".manifest";
    AofManifestData manifest;
    bool manifest_exists = false;
    if (!read_manifest(manifest_path, manifest_exists, manifest, error)) return false;
    if (!manifest_exists) {
        // The legacy increment remains self-describing. Other segments are
        // preserved by the writer's quarantine before any names are reused.
        bool exists = false;
        std::string local_warning;
        auto plan = aof_read_plan(aof_file_path(config).c_str(), expected_shards, load_truncated,
                                  exists, local_warning, error);
        if (!error.empty()) return false;
        if (!local_warning.empty()) warning = local_warning;
        if (plan && plan->order_cut_records) {
            if (!warning.empty()) warning += "; ";
            warning += "commit-order cut: " + std::to_string(plan->order_cut_records) +
                       " records past the order frontier were not replayed";
        }
        if (plan) increments.push_back(std::move(plan));
        return true;
    }

    if (!manifest.base_name.empty()) {
        const std::string base_path = directory + "/" + manifest.base_name;
        base = snapshot_read_plan(base_path.c_str(), expected_shards, error);
        if (!base) {
            if (error.empty()) error = "could not read AOF base snapshot";
            return false;
        }
        struct stat base_stat {};
        if (base->epoch != manifest.base_epoch || ::stat(base_path.c_str(), &base_stat) != 0 ||
            base_stat.st_size < 0 ||
            static_cast<uint64_t>(base_stat.st_size) != manifest.base_size) {
            error = "AOF base metadata does not match the manifest";
            return false;
        }
    }

    uint64_t replayed = 0;
    uint64_t skipped = 0;
    uint64_t ticket_floor = manifest.base_commit;
    for (size_t index = 0; index < manifest.increments.size(); index++) {
        const auto& entry = manifest.increments[index];
        if (index >= manifest.increment_starts.size() ||
            manifest.increment_starts[index].size() != expected_shards) {
            error = "AOF manifest increment start vector has the wrong shard count";
            return false;
        }
        bool exists = false;
        std::string local_warning;
        const bool last = index + 1 == manifest.increments.size();
        const std::vector<uint32_t>* initial = &manifest.increment_starts[index];
        auto plan = aof_read_plan((directory + "/" + entry.second).c_str(), expected_shards,
                                  last && load_truncated, exists, local_warning, error, initial);
        if (!plan || !exists) {
            if (error.empty()) error = "AOF manifest increment file is missing";
            return false;
        }
        if (base && (plan->hash_kind != base->hash_kind || plan->hash_seed != base->hash_seed ||
                     plan->sip_k0 != base->sip_k0 || plan->sip_k1 != base->sip_k1)) {
            error = "AOF base and increment hash metadata differ";
            return false;
        }
        if (!increments.empty()) {
            const AofReplayPlan& first = *increments.front();
            if (plan->hash_kind != first.hash_kind || plan->hash_seed != first.hash_seed ||
                plan->sip_k0 != first.sip_k0 || plan->sip_k1 != first.sip_k1) {
                error = "AOF increment hash metadata differ";
                return false;
            }
        }
        replayed += plan->replayed_records;
        skipped += plan->groups_skipped;
        ticket_floor = std::max(ticket_floor, plan->ticket_floor);
        if (!local_warning.empty()) {
            if (!warning.empty()) warning += "; ";
            warning += entry.second + ": " + local_warning;
        }
        if (plan->order_cut_records) {
            // strict13aof: records written past a gap in the strict commit order.
            if (!warning.empty()) warning += "; ";
            warning += entry.second + ": commit-order cut: " +
                       std::to_string(plan->order_cut_records) +
                       " records past the order frontier were not replayed";
        }
        increments.push_back(std::move(plan));
    }
    increments.back()->replayed_records = replayed;
    increments.back()->groups_skipped = skipped;
    if (ticket_floor == UINT64_MAX) {
        error = "AOF group ticket space is exhausted";
        return false;
    }
    increments.back()->ticket_floor = ticket_floor;
    return true;
}

bool aof_load_shard(const AofReplayPlan& plan, Server& server, Shard& shard, std::string& error) {
    const uint32_t sid = static_cast<uint32_t>(shard.id());
    if (sid >= plan.sections.size()) {
        error = "AOF shard section is missing";
        return false;
    }
    if (sid == 0)
        for (const auto& payload : plan.function_journal)
            if (!function_restore_journal(Slice(payload), error)) return false;
    const int64_t now = now_realtime_ms();
    shard.set_cached_now_ms(now);
    const RecoverySections sources(plan.routing_version, plan.shard_count, shard);
    const auto& domains = plan.order_domains;
    for (uint32_t source = sources.first; source < sources.end; ++source) {
        const std::vector<uint8_t>& section = plan.sections[source];
        size_t pos = 0;
        size_t domain = SIZE_MAX;
        while (pos < section.size()) {
            // strict13aof: a plain record slotted in an order domain past the domain's
            // frontier is not replayed (aof_read_plan); everything else as before.
            while (domain + 1 < domains.size() && domains[domain + 1].section_start[source] <= pos)
                domain++;
            if (domain != SIZE_MAX && section.size() - pos >= kRecordHeaderBytes) {
                const uint8_t* h = section.data() + pos;
                const AofRecordKind plain = static_cast<AofRecordKind>(h[4]);
                const uint64_t slot = snapshot_get_u64(h + 32) & ~(uint64_t{1} << 63);
#ifdef TOMO_AOF13_NC_NO_CUT
                const bool cut = false;  // negative-control image only
#else
                const bool cut = true;
#endif
                // Past the frontier, or a unit torn at the stream's end (no end marker).
                if (cut && slot &&
                    (plain == AofRecordKind::Put || plain == AofRecordKind::Del ||
                     plain == AofRecordKind::Flush || plain == AofRecordKind::DatabaseMap) &&
                    ((slot >= domains[domain].origin && slot > domains[domain].frontier) ||
                     (source < plan.order_torn_start.size() &&
                      pos >= plan.order_torn_start[source]))) {
                    pos += kRecordHeaderBytes + snapshot_get_u32(h + 8) + snapshot_get_u64(h + 16);
                    continue;
                }
            }
            AofRecordKind kind;
            uint8_t type = 0, encoding = 0;
            uint32_t key_len = 0;
            uint64_t payload_len = 0, group = 0;
            int64_t expire = -1;
            size_t next = 0;
            if (!parse_record_bounds(section, pos, kind, type, encoding, key_len, payload_len,
                                     expire, group, next, error))
                return false;
            const size_t data = pos + kRecordHeaderBytes;
            const Slice key(reinterpret_cast<const char*>(section.data() + data), key_len,
                            section[pos + 14]);
            if (section[pos + 14] >= server.cfg().databases) {
                error = "AOF database is out of range";
                return false;
            }
            const Slice payload(reinterpret_cast<const char*>(section.data() + data + key_len),
                                static_cast<uint32_t>(payload_len));
            pos = next;
            if (kind == AofRecordKind::Timestamp || kind == AofRecordKind::GroupCommit) continue;
            if (kind == AofRecordKind::GroupDatabaseMap && !plan.committed_groups.count(group))
                continue;
            if (kind == AofRecordKind::DatabaseMap || kind == AofRecordKind::GroupDatabaseMap) {
                if (source != 0 || key_len || payload_len != DatabaseMap::kPayloadBytes ||
                    (sid == 0 &&
                     !server.databases().restore(reinterpret_cast<const uint8_t*>(payload.p)))) {
                    error = "invalid AOF database mapping";
                    return false;
                }
                continue;
            }
            if (kind == AofRecordKind::GroupFlush && !plan.committed_groups.count(group)) continue;
            if (kind == AofRecordKind::Flush || kind == AofRecordKind::GroupFlush) {
                if (sources.legacy)
                    legacy_recovery_flush(shard, source, plan.shard_count, type == 1 ? key.ns : -1);
                else if (type == 1)
                    multidb_flush(shard, key.ns);
                else
                    shard.store().clear();
                continue;
            }
            if ((kind == AofRecordKind::GroupPut || kind == AofRecordKind::GroupDel) &&
                !plan.committed_groups.count(group))
                continue;
            const uint64_t hash = FlatStore::hash_key(key);
            const uint32_t destination = server.router().shard_of(hash);
            if ((sources.legacy ? legacy_shard(hash, plan.shard_count) : destination) != source) {
                error = "AOF key is in the wrong shard stream";
                return false;
            }
            if (destination != sid) continue;
            cfgfix_delay_loaded_key();
            if (kind == AofRecordKind::Del || kind == AofRecordKind::GroupDel ||
                (expire >= 0 && expire < now)) {
                shard.store().erase(hash, key);
                continue;
            }
            if ((kind != AofRecordKind::Put && kind != AofRecordKind::GroupPut) ||
                type > static_cast<uint8_t>(Type::Stream)) {
                error = "invalid AOF value record";
                return false;
            }
            KvObj* object = nullptr;
            SnapshotHookStatus status;
#ifndef TOMO_FIXPACK_AOF_CONTROL
            if (shard.store().can_load_fit_string(static_cast<Type>(type), encoding)) {
                object = shard.store().make_set_string(key, payload, expire);
                status = object ? SnapshotHookStatus::Ok : SnapshotHookStatus::Oom;
            } else
#endif
            {
                status = snapshot_type_hooks(static_cast<Type>(type))
                             .load(key, encoding, expire, payload, shard.type_limits(), object);
            }
            if (status != SnapshotHookStatus::Ok || !object) {
                error = hook_error(status);
                return false;
            }
            if (shard.store().insert(hash, object) != FlatStore::InsertResult::Inserted) {
                kvobj_free(object);
                error = "could not insert AOF value";
                return false;
            }
            shard.store().note_loaded_object(hash, object);
        }
    }
    shard.publish_size();
    return true;
}

bool aof_load_owned(const AofReplayPlan& plan, Server& server, ThreadCtx& owner,
                    std::string& error) {
    for (Shard* shard : owner.shards())
        if (!aof_load_shard(plan, server, *shard, error)) return false;
    return true;
}

bool aof_record_local_op(Shard& shard, Op& op, AofOwnerContext& context) {
    if (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) return true;
    if (op.spec->first_key <= 0) return true;
    uint32_t first = static_cast<uint32_t>(op.spec->first_key);
    uint32_t last =
        op.spec->last_key < 0 ? op.argc() - 1 : static_cast<uint32_t>(op.spec->last_key);
    uint32_t step = static_cast<uint32_t>(op.spec->key_step);
    if (op.spec->flags & CmdFlags::ScriptRoute) {
        // Script metadata also covers callers without a local routing marker.
        // Preserve the same grouped journal contract at this entry point.
        xshard_aof_emit_local(shard, op, context);
        return !shard.server() || !shard.server()->aof().failed();
    }
    if (!step || first >= op.argc()) return true;
    last = std::min(last, op.argc() - 1);
    bool ok = true;
#if TOMO_STRICT_BUILD
    // strict13aof: a command's records on this shard replay whole or not at all.
    const bool unit = last - first >= step;
    if (unit) shard.store().aof().begin_unit();
#endif
    for (uint32_t arg = first; arg <= last; arg += step) {
        const Slice key = op.arg(arg);
        const uint64_t hash =
            arg == first && !op.local_xshard() ? op.hash : FlatStore::hash_key(key);
        ok &= shard.store().aof().record_post_image(shard.store(), hash, key, context);
        if (last - arg < step) break;
    }
#if TOMO_STRICT_BUILD
    if (unit) ok &= shard.store().aof().end_unit(&context);
#endif
    return ok;
}

}  // namespace tomo
