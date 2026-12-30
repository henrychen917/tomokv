#include "routing_compat.h"
#include "aof.h"
#include "syncer.h"
#include "boot_recovery.h"
#include "../cmd/multi.h"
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
static_assert(AppendFsyncPolicy{} == AppendFsyncPolicy::Always,
              "AofManager::reply_rule names it so: the enum is opaque in the header");
constexpr uint32_t kFileHeaderBytes = 80;
constexpr uint32_t kFrameHeaderBytes = 40;
constexpr uint32_t kFrameTag = 0x4d524641;  // "AFRM"
constexpr uint32_t kRecordHeaderBytes = 40;
constexpr uint32_t kRecordTag = 0x43524f41;  // "AORC"
// The existing everysec cadence also paces the first retries of a failed log.
constexpr int64_t kEverysecMs = kAofPeriodNs / 1000000;

}  // namespace

enum AofIoRole : uint8_t { AofIoWrite = 1, AofIoSync = 2 };

struct AofControlWait {
    bool done = false;
    int result = 0;
};

// A writer session ends when its ring can no longer deliver completions. The kernel may still own
// requests of that session: they keep their buffers, and a late CQE does nothing but free them.
static std::atomic<uint64_t> aof_io_session{1};

struct AofIoRequest {
    AofIoRole role = AofIoWrite;
    int fd = -1;
    uint64_t session = aof_io_session.load(std::memory_order_relaxed);
    uint64_t offset = 0;
    uint64_t safe_offset = 0;
    size_t remaining = 0;
    uint64_t charged = 0;  // what its frames are charged to the account
    storage::Ticket ticket;
    iovec vectors[2]{};
    uint32_t vector_count = 0;
    uint32_t vector_index = 0;
    uint8_t header[kFileHeaderBytes]{};
    std::vector<std::array<uint8_t, kFrameHeaderBytes>> frame_headers;
    std::vector<std::unique_ptr<AofChunk>> chunks;
    std::vector<iovec> batch_vectors;
    // A write and the data-sync linked to it name each other until the first of their CQEs.
    AofIoRequest* batch_sync = nullptr;
    AofIoRequest* linked_write = nullptr;
    AofControlWait* waiter = nullptr;
    // A sync proves the written frontier of the moment it could start: at submission, or, when
    // linked, at the completion of its write.
    uint64_t sync_target = 0;
    bool contains_group_commit = false;
    bool everysec = false;
    bool places = false;  // a sync that proves a place in every channel too (cut_sync)
    bool had_short = false;
    bool written = false;  // every byte is in the file; waits in writes_ for the ones before it
    bool settled = false;  // no completion is outstanding
};

namespace {

// A vector can retain capacity above its length. Price the maximum record
// count rounded up to a vector capacity, with transient growth, staging
// references, and a ticket, receipt and strict slot for every record.
// This is the price of the fullest frame there can be. The writer's limits are derived from it
// (provision_storage). A frame itself is charged what it holds (chunk_bytes): at the full price a
// pass that logged one small record on each of its shards took 147,624 bytes of the budget for
// every one of them, and 97,776 small SETs used up a third of 40 GB.
constexpr uint64_t kChunkBase = sizeof(AofChunk) + 2 * sizeof(std::unique_ptr<AofChunk>);
constexpr uint64_t kChunkCost = kChunkBase + kAofChunkBytes +
                                2 * std::bit_ceil(kAofChunkBytes / kRecordHeaderBytes) *
                                    (2 * sizeof(uint64_t) + sizeof(uint32_t));

// What a frame has allocated by now, with the references that staging keeps to it.
uint64_t chunk_bytes(const AofChunk& chunk) {
    uint64_t bytes = kChunkBase + chunk.bytes.capacity() +
                     chunk.receipt_clients.capacity() * sizeof(uint64_t) +
                     chunk.group_ticket_offsets.capacity() * sizeof(uint32_t);
#if TOMO_STRICT_BUILD
    bytes += chunk.slots.capacity() * sizeof(uint64_t);
#endif
    return bytes;
}

void consume_aof_iovecs(AofIoRequest& request, size_t bytes) {
    iovec* vectors = request.batch_vectors.empty() ? request.vectors : request.batch_vectors.data();
    storage::consume(vectors, request.vector_index, request.vector_count, bytes);
}

// The whole batch, at the end of the file. The bytes written, or -errno: then the file is cut back to where
// the batch began, as with a ring.
int write_aof_batch(void* opaque) {
    auto& request = *static_cast<AofIoRequest*>(opaque);
    int written = 0;
    while (request.vector_count) {
        const ssize_t n = ::writev(request.fd, request.batch_vectors.data() + request.vector_index,
                                   request.vector_count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? -errno : -EIO;
        consume_aof_iovecs(request, static_cast<size_t>(n));
        written += static_cast<int>(n);
    }
    return written;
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

bool parse_sequence_starts(const std::string& text, std::vector<uint32_t>& starts) {
    const char* field = text.data();
    const char* end = field + text.size();
    for (;;) {
        uint32_t value;
        const auto parsed = std::from_chars(field, end, value);
        if (parsed.ec != std::errc{} || starts.size() == kMaxShards) return false;
        starts.push_back(value);
        if (parsed.ptr == end) return true;
        if (*parsed.ptr != ',') return false;
        field = parsed.ptr + 1;
    }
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
        if (n == 0) {
            errno = EIO;
            return false;
        }
        bytes += n;
        length -= static_cast<size_t>(n);
        offset += static_cast<uint64_t>(n);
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
                   std::string& error, BootRecovery* boot = nullptr) {
    exists = false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return !boot || boot->pin(path.c_str(), -1, error);
        error = "could not open AOF manifest";
        return false;
    }
    exists = true;
    std::vector<uint8_t> bytes;
    if ((boot && !boot->pin(path.c_str(), fd, error)) || !read_file(fd, bytes, error)) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    if (std::find(bytes.begin(), bytes.end(), 0) != bytes.end()) {
        error = "invalid NUL in AOF manifest";
        return false;
    }
    // Split by hand: a string stream here is inlined in one engine and called in the other, and
    // the image's layout check requires both to import the same functions.
    const std::string text(bytes.begin(), bytes.end());
    std::string line;
    size_t next = 0;
    const auto read_line = [&] {
        if (next >= text.size()) return false;
        const size_t end = std::min(text.find('\n', next), text.size());
        line.assign(text, next, end - next);
        next = end + 1;
        return true;
    };
    if (!read_line() || line != "TOMOAOF-MANIFEST 1") {
        error = "invalid AOF manifest header";
        return false;
    }
    bool saw_base = false;
    bool saw_rewrite_size = false;
    while (read_line()) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        if (!cfg_split_args(line.c_str(), fields)) {
            // Version-1 writers used bare >> tokens. A previously valid name
            // can contain a literal quote before its .N.base/incr suffix. Keep
            // those legacy entries loadable; the strict field/count checks
            // below still reject a whitespace-split or incomplete entry.
            fields.clear();
            constexpr const char* kBlank = " \t\v\f\r";
            for (size_t at = line.find_first_not_of(kBlank); at != std::string::npos;) {
                const size_t end = std::min(line.find_first_of(kBlank, at), line.size());
                fields.push_back(line.substr(at, end - at));
                at = line.find_first_not_of(kBlank, end);
            }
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

// The header of a record: is it one, and how long is the record?
bool record_bounds(const uint8_t* h, uint64_t& total, std::string& error) {
    if (snapshot_get_u32(h) != kRecordTag || h[7] != 1 ||
        (snapshot_get_u32(h + 12) & 0xff00ffffu) != kRecordHeaderBytes) {
        error = "invalid AOF record header";
        return false;
    }
    const uint64_t payload_len = snapshot_get_u64(h + 16);
    if (payload_len > UINT32_MAX) {
        error = "invalid AOF record lengths";
        return false;
    }
    total = kRecordHeaderBytes + uint64_t{snapshot_get_u32(h + 8)} + payload_len;
    return true;
}

}  // namespace

namespace {
// Does this increment hold a record? Its header, and in the strict engine the record that opens its
// order domain, are written when the file is created. A frame with one record takes no less than
// both of its headers. What cannot be read counts as data.
bool increment_has_record(const std::string& path) {
    uint8_t bytes[kFileHeaderBytes + kFrameHeaderBytes + kRecordHeaderBytes + 1];
    constexpr size_t kOrigin = sizeof(bytes) - 1;  // the end of a first frame of one bare record
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    size_t size = 0;
    ssize_t n = 0;
    while (size < sizeof(bytes) &&
           ((n = ::pread(fd, bytes + size, sizeof(bytes) - size, static_cast<off_t>(size))) > 0 ||
            (n < 0 && errno == EINTR)))
        if (n > 0) size += static_cast<size_t>(n);
    ::close(fd);
    if (n < 0) return true;
    // Empty is what a writer leaves before its first record: nothing, or a header as far as it came.
    // Other bytes under this name are somebody's data.
    if (std::memcmp(bytes, kFileMagic, std::min(size, sizeof(kFileMagic))) != 0) return true;
    if (size < kOrigin) return false;
    const uint8_t* frame = bytes + kFileHeaderBytes;
    const uint8_t* record = frame + kFrameHeaderBytes;
    return size > kOrigin || snapshot_get_u32(frame) != kFrameTag ||
           snapshot_get_u32(record) != kRecordTag ||
           record[4] != static_cast<uint8_t>(AofRecordKind::OrderOrigin);
}
}  // namespace

bool aof_read_manifest(const std::string& path, bool& exists, AofManifestData& manifest,
                       std::string& error, BootRecovery* boot) {
    return read_manifest(path, exists, manifest, error, boot);
}

std::vector<uint8_t> aof_increment_header(uint32_t routing, uint32_t shards, uint32_t hash_kind,
                                          uint64_t hash_seed, uint64_t sip_k0, uint64_t sip_k1) {
    std::vector<uint8_t> header(kFileHeaderBytes);
    std::memcpy(header.data(), kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(&header[8], routing);
    snapshot_put_u32(&header[12], kFileHeaderBytes);
    snapshot_put_u32(&header[16], shards);
    snapshot_put_u32(&header[20], hash_kind);
    snapshot_put_u64(&header[24], static_cast<uint64_t>(now_realtime_ms()));
    snapshot_put_u64(&header[32], hash_seed);
    snapshot_put_u64(&header[40], sip_k0);
    snapshot_put_u64(&header[48], sip_k1);
    snapshot_put_u64(&header[64], snapshot_checksum(header.data(), 64));
    return header;
}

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
#else
namespace {
// The open unit of this owner thread (at most one: it spans one command's AOF epilogue on one
// producer). Trivially constructible, so no TLS init hook.
struct AofUnitState {
    const AofProducer* producer;
    uint32_t records;  // the unit's records in build_, contiguous from `start`
    uint32_t start;
    bool grouped;  // the unit left its frame: active_group_ takes the rest
};
thread_local constinit AofUnitState aof_unit{nullptr, 0, 0, false};
}  // namespace
#endif

void AofProducer::init(AofManager* manager, int32_t sid, uint32_t next_sequence) {
    manager_ = manager;
    sid_ = sid;
    // The writer starts a new shard stream at this position. No group in the
    // old stream can advance the new lane, even if the same manager is reused.
    sequence_ = next_sequence;
    newest_ = 0;
    timestamp_second_ = -1;
}

bool AofProducer::enabled() const { return manager_ && manager_->recording(); }

// The log's limits when the machine has `staged` bytes of it in memory already: those were room
// before they were staged, so they count as room here.
storage::Limits AofManager::staging_limits(uint64_t staged) const {
    return storage::Limits::derive(storage::capacity(staged), nthreads_, nshards_, kChunkCost,
                                   2 * sizeof(AofIoRequest) + sizeof(AofIoRequest*),
                                   kFrameHeaderBytes + sizeof(AofChunk*) + 2 * sizeof(iovec));
}

bool AofManager::provision_storage() {
    auto& writer = chunk_in_[writer_tid_];
    writer.limits = staging_limits(writer.account ? writer.account->used.load() : 0);
    writer.control_visits = writer.limits.frames;
    writer.window.post_ceiling =
        writer.limits.depth * kChunkCost / (sizeof(AofChunk) + kAofChunkBytes);
    if (writer.lanes.size() != nshards_ || writer.taken.size() != nthreads_) clear_lanes();
    if (writer.account) {
        writer.account->limit.store(writer.limits.payload_limit, std::memory_order_relaxed);
        return true;
    }
    try {
        writer.account = std::make_shared<storage::Account>(writer.limits.payload_limit);
    } catch (const std::bad_alloc&) {
        fail("out of memory allocating AOF byte account", ENOMEM);
        return false;
    }
    return true;
}

// The account takes note of what a chunk holds. It cannot refuse: the record is that of a write
// that has happened. Room is asked for before the next write is taken (room_wait).
bool AofManager::fund(AofChunk& chunk, uint64_t bytes) {
    // init provisions the account before recording is published. Standalone
    // writer fixtures also construct a single-threaded manager directly.
    const auto& account = chunk_in_[writer_tid_].account;
    if (!account && !provision_storage()) return false;
    const uint64_t staged = chunk.charge.set(account, bytes);
    // A frame of a shard is sealed by the shard's owner. It keeps the sum that it sees (may_be_late).
    if (chunk.sid >= 0 && staged)
        chunk_in_[server_->worker_of_shard(chunk.sid)].staged_seen = staged;
    return true;
}

// The staging budget is used up: the log's share of the memory that the machine has now, and not of
// what it had at boot. Only who is held up by the writer asks.
bool AofManager::staging_full() {
    storage::Account* account = chunk_in_[writer_tid_].account.get();
    return account &&
           account->full([this](uint64_t staged) { return staging_limits(staged).payload_limit; });
}

// How long a record may wait for its write: with the write that is under way it gets what the policy allows, and
// under everysec a period less, because the sync that saves it can begin that much later.
uint64_t AofManager::write_time() const {
    constexpr uint64_t writes = 2;
    return (fsync_policy() == AppendFsyncPolicy::No ? kAofOwedNs : kAofOwedNs - kAofPeriodNs) /
           writes;
}

// More is staged than the writer writes in the time that it has for it, at the pace of its last writes. That
// counts as long as its worker comes by, or waits for the device itself. Nobody rings when it stays away, so
// who is held for this looks again after a noticeable time (IoLoop::idle_deadline_ns).
bool AofManager::staged_for_long(uint64_t now) const {
    const ChunkChan& writer = chunk_in_[writer_tid_];
    if (!writer.account || !writer.window.paced()) return false;
    if (const uint64_t looked = writer.window.looked.load(std::memory_order_acquire);
        looked < now && server_ && !server_->thread(writer_tid_).parked()) {
        if (now - looked > storage::Window::noticeable) return false;
        now = looked;
    }
    return to_write() > writer.window.room(now, write_time());
}

// What is staged and does not wait behind a group at the writer.
uint64_t AofManager::to_write() const {
    const ChunkChan& writer = chunk_in_[writer_tid_];
    const uint64_t used = writer.account->used.load(std::memory_order_relaxed);
    return used - std::min(used, writer.aside.load(std::memory_order_relaxed));
}

static uint64_t unit_charge(const AofChunk& unit) {
    uint64_t bytes = 0;
    for (const AofChunk* frame = &unit; frame; frame = frame->next.get())
        bytes += frame->charge.bytes();
    return bytes;
}

const std::atomic<uint64_t>& AofManager::covered(const storage::Owed& owed) const {
    return fsync_policy() == AppendFsyncPolicy::No ? owed.written : owed.synced;
}

// The age of a frame that waits for a decision is no reason to hold its owner: nothing that the log does
// would end that. Neither is a closed log, which nobody waits for. Under always every reply waits for its
// sync already, and nobody else is owed anything.
storage::Room AofManager::room_wait(uint32_t producer, uint64_t line, bool unposted) {
    storage::Room room;
    ChunkChan& mine = chunk_in_[producer];
    Hold why = Hold::None;
    bool aged = false;
    if (recording()) {
        room.owed = mine.waiting();
        if (fsync_policy() == AppendFsyncPolicy::Always) {
            mine.owed.forget();
        } else {
            const auto late = [&] {
                const uint64_t now = now_ns();
                aged = mine.owed.late(now, kAofOwedNs, covered(mine.owed)) ||
                       (line && now - line > kAofOwedNs);
                return aged || ((unposted || mine.owed.unwritten()) && staged_for_long(now));
            };
            if (late()) {
                // No refusal, so no word in the channel. The writer tells each step of the log to
                // those who wait at its gate. Say it, then look once more.
                gate_waiters_.publish(producer);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                room.late = late();
            }
        }
        room.hold = room.owed && line && staging_full();
        why = room.late ? Hold::Late : room.hold ? Hold::Memory : Hold::None;
    }
    if (why != mine.held && why != Hold::None) {
        std::atomic<uint64_t>& count = why == Hold::Late ? mine.held_late : mine.held_memory;
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    mine.held = why;
    if (aged != mine.aged) {
        mine.aged = aged;
        chunk_in_[writer_tid_].aged_owners.fetch_add(aged ? 1 : -1, std::memory_order_seq_cst);
    }
    return room;
}

// The IO's own thread. Every check but the one that lets a group in may come from its way to sleep: it takes
// nothing, so that the permission is still there for the group. (What is thrown away, as the parts of an
// aborted group, is never settled. New records make up for it, or nothing is staged and nobody is held.)
bool AofManager::group_waits(uint32_t io, uint64_t pass, bool enter) const {
    ChunkChan& mine = chunk_in_[io];
    if (mine.group_pass == pass) return false;
    const ChunkChan& writer = chunk_in_[writer_tid_];
    const bool aged = writer.aged_owners.load(std::memory_order_seq_cst);
    if (!aged && writer.account && !staged_for_long(now_ns()) &&
        writer.account->used.load(std::memory_order_relaxed) <
            writer.account->limit.load(std::memory_order_relaxed)) {
        mine.group_target = 0;
        return false;
    }
    const uint64_t settled =
        (aged ? writer.settled : writer.written_charge).load(std::memory_order_seq_cst);
    if (!mine.group_target)
        // (Not what waits behind a group. The log cannot write that yet.)
        mine.group_target =
            std::max<uint64_t>(1, writer.written_charge.load(std::memory_order_relaxed) +
                                      (writer.account ? to_write() : 0));
    if (settled < mine.group_target) return true;
    if (enter) {
        mine.group_pass = pass;
        mine.group_target = 0;
    }
    return false;
}

void AofManager::settle_to(uint64_t charge) {
    std::atomic<uint64_t>& settled = chunk_in_[writer_tid_].settled;
    if (charge > settled.load(std::memory_order_relaxed))
        settled.store(charge, std::memory_order_seq_cst);
}

uint64_t AofManager::holds(bool late) const {
    uint64_t sum = 0;
    for (uint32_t tid = 0; configured_ && tid < nthreads_; ++tid)
        sum += (late ? chunk_in_[tid].held_late : chunk_in_[tid].held_memory)
                   .load(std::memory_order_relaxed);
    return sum;
}

bool AofManager::holds_command() {
    if (!configured_ || !recording()) return false;
    if (staging_full()) return true;
    if (fsync_policy() == AppendFsyncPolicy::Always) return false;
    ChunkChan& writer = chunk_in_[writer_tid_];
    const uint64_t now = now_ns();
    std::lock_guard<std::mutex> lock(writer.function_journal_mu);
    return staged_for_long(now) ||
           (writer.journal.any() && writer.journal.late(now, kAofOwedNs, covered(writer.journal)));
}

std::unique_ptr<AofChunk> AofProducer::make_chunk(uint32_t flags, uint64_t ticket, uint64_t size) {
    try {
        auto chunk = std::make_unique<AofChunk>();
        chunk->sid = sid_;
        chunk->flags = flags;
        // Before post_chunk assigns a transport sequence, this owner-private word holds the
        // plain record's commit ticket. It is staging metadata, never a new on-disk field.
        chunk->post_sequence = ticket;
        chunk->bytes.reserve(std::min<uint64_t>(size, kAofChunkBytes));
        // No charge yet: the account learns what the frame holds when it is sealed, once. An open
        // frame is at most one per shard and group.
        note_wait(*chunk);
        manager_->note_buffered(sid_);
        return chunk;
    } catch (const std::bad_alloc&) {
        if (manager_)
            manager_->/* TOMO_TOOL_BIND fail */ fail("out of memory allocating AOF chunk");
        return nullptr;
    }
}

// Channel credit pays for actual capacity. Reserve the known first record,
// then grow geometrically only when a second record really shares its frame.
// Continuations and unit_detach still get the entire prepaid buffer.
bool AofProducer::reserve_record(AofChunk& chunk, uint64_t bytes) {
    const auto needed = std::min<uint64_t>(kAofChunkBytes, chunk.bytes.size() + bytes);
    if (needed <= chunk.bytes.capacity()) return true;
    try {
        chunk.bytes.reserve(std::bit_ceil(needed));
        return true;
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory extending AOF chunk");
        return false;
    }
}

bool AofProducer::group_seal(PendingGroup& group, uint32_t flags) {
    if (!group.build) return true;
    group.build->flags |= flags;
    if (!manager_->fund(*group.build, chunk_bytes(*group.build))) return false;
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
            group.build = make_chunk(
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
    group.quiet = false;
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
    // The whole record fits or starts a fresh frame, so the header (including
    // the ticket patched after publication) never crosses a frame boundary.
    if (!group.build) {
        group.build = make_chunk(large ? static_cast<uint32_t>(AofFrameLargeBegin) : 0, 0, total);
        if (!group.build) return false;
    } else if (!reserve_record(*group.build, total)) {
        return false;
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
                group.build = make_chunk();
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
    AtomicEntry* last = nullptr;
    uint32_t versions = 0;
    const KvObj* before = nullptr;
    if (store.atomic_pending_) {
        for (AtomicEntry* entry = store.atomic_pending_->head; entry; entry = entry->next)
            for (uint32_t i = 0; i < entry->count; ++i)
                if (store.atomic_entry_hash(*entry, i) == hash &&
                    store.atomic_entry_key(*entry, i).key_eq(key)) {
                    last = entry;
                    before = entry->parked()[i];
                    ++versions;
                }
    }
    // An empty result for a key that is not there: the only version that anybody can see is the one of this
    // group, and nothing stood in its place.
    const bool quiet =
        active_group_->quiet && physical && versions == 1 && last->group_epoch && !before;
    // EXEC supplies an origin to resolve its private overlay, including aborted children.
    // A pop or local script instead brackets an already-visible plain mutation: its later
    // GCMT ticket is an identity, not its MVCC rank. Preserve the actual mutation's rank/image.
    const bool plain_group =
        (physical || !store.atomic_read_origin_conn_id()) && (!last || !last->group_epoch);
    const uint64_t plain_ticket = plain_group ? staging_ticket(AofRecordKind::Put, 0, key) : 0;
    if (plain_group && last) physical = true;
    KvObj* object = physical ? store.aof_physical(hash, key) : store.find(hash, key);
    if (!record_group_object(key, object)) return false;
    active_group_->quiet = quiet && !object;
    if (plain_group) {
        // Zero selects the real group decision; ticket + 1 encodes a plain mutation rank.
        auto& group = *active_group_;
        AofChunk& first = group.chunks.empty() ? *group.build : *group.chunks.front();
        if (!first.post_sequence || first.post_sequence > plain_ticket + 1)
            first.post_sequence = plain_ticket + 1;
    }
    return true;
}

bool AofProducer::record_group_candidate(Slice key, const KvObj* value) {
    if (!active_group_ || !record_group_object(key, value)) return false;
    // As in unit_admit, use the newest plain rank for the entire unit. The later GCMT
    // identifies its fragments, even when a plain version already has a lower ticket.
    auto& group = *active_group_;
    AofChunk& first = group.chunks.empty() ? *group.build : *group.chunks.front();
    const auto rank = staging_ticket(AofRecordKind::Put, 0, key);
    first.post_sequence = std::max(first.post_sequence, rank + 1);
    return true;
}

bool AofProducer::record_group_object(Slice key, const KvObj* object) {
    auto record = [&](AofRecordKind kind, const KvObj* object, uint8_t encoding,
                      const SnapshotTypeHooks* hooks, SnapshotSaveCursor* cursor) {
        const bool ok = record_group_bytes(*active_group_, kind, object ? object->type : 0,
                                           encoding, object ? object->key() : key,
                                           object ? object->expire_at_ms() : -1, hooks, cursor);
        if (ok) manager_->debug_arm_ack_window(manager_->server_->worker_of_shard(sid_), key);
        return ok;
    };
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

// The owner has finished staging its detached batch. All remaining store work is
// infallible. Keep the ordinary one-frame representation when it covers the whole
// command, including its receipt. A larger unit or a strict slot uses the reserved GCMT.
bool AofProducer::commit_local_group(const std::shared_ptr<AofGroupDecision>& group,
                                     AofOwnerContext& context) {
    if (!enabled() || staged_.empty() || staged_.back().group.decision != group || active_group_ ||
        group->aborted.load(std::memory_order_acquire))
        return false;
#if TOMO_STRICT_BUILD
    order::ExecutionScope identity(order::current_owner, nullptr);
    if (!aof_prepare_commit(*manager_, group, context)) return false;
#else
    auto& item = staged_.back();
    if (item.group.chunks.size() == 1) {
        auto& chunk = *item.group.chunks.front();
        if (!manager_->attach_receipt(chunk, context.client_id)) return false;
        // record_group_bytes keeps each header contiguous and initializes its
        // ticket to zero. Only Put and Del are possible for a LocalBatch.
        for (uint32_t offset : chunk.group_ticket_offsets) {
            auto& kind = chunk.bytes[offset - 32 + 4];
            kind = static_cast<uint8_t>(kind == static_cast<uint8_t>(AofRecordKind::GroupPut)
                                            ? AofRecordKind::Put
                                            : AofRecordKind::Del);
        }
        chunk.group_ticket_offsets.clear();
        chunk.group_fragment_last = false;
        --chunk.post_sequence;
        item.plain = std::move(item.group.chunks.front());
        if (first_open_ == group.get()) first_open_ = nullptr;
        item.group = {};
        return true;
    }
#endif
    return aof_commit_group(*manager_, group, manager_->server_->atomic_commit(), context);
}

// The log owes a frame from now on that comes to stand behind a refused one. The clock is not read for
// the others: they are offered in this pass.
void AofProducer::note_wait(AofChunk& frame) const {
    if (waiting_since() && !frame.since) frame.since = now_ns();
}

bool AofProducer::make_ready(std::unique_ptr<AofChunk> chunk) {
    if (!chunk) return true;
    chunk->sid = sid_;
    chunk->sequence = sequence_++;
    chunk->post_sequence =
        0;  // Drop staging rank before post_chunk allocates its transport ordinal.
    // A frame of a record larger than a frame joins the record's first frame: the record goes to
    // the writer as one unit (post_ready), so that neither side ever waits for the other inside
    // it. The frames of one record become ready one after the other, with nothing between.
    AofChunk* const frame = chunk.get();
    if (AofChunk* first = ready_.back(); first && first->tail) {
        first->tail->next = std::move(chunk);
        first->tail = (frame->flags & AofFrameLargeEnd) ? nullptr : frame;
        return true;
    }
    if (frame->flags & AofFrameLargeBegin) frame->tail = frame;
    note_wait(*frame);
    ready_.push(std::move(chunk));
    return true;
}

// The group has changed nothing on its only shard, so there is nothing to log. Unless this shard has logged something
// since: that can have committed below the group, and then the group has undone it.
bool AofProducer::drop_quiet_group(const AofGroupDecision* group) {
    if (build_ || staged_.empty() || staged_.back().group.decision.get() != group ||
        !staged_.back().group.quiet)
        return false;
    if (first_open_ == group) first_open_ = nullptr;
    staged_.pop_back();
    return true;
}

// Only after the execution rendezvous. During a pass a zero log ticket can
// still mean a visible decision whose owner has yet to publish to the log.
// At stop, no such publisher remains. An unfinished APPLY can leave private
// fragments on some owners, holding even unrelated plain records behind it.
// Never discard a ticketed group or a reserved commit already at the writer.
void AofProducer::abort_undecided_at_stop() {
    for (auto& item : staged_) {
        if (item.plain) continue;
        const auto& group = item.group.decision;
        if (group && !group->ticket.load(std::memory_order_acquire) &&
            !group->commit_enqueued.load(std::memory_order_acquire))
            aof_abort_group(group);
    }
}

// The window holds what this shard has logged behind an undecided group. It goes to the writer in commit order, and
// install order is not that: a foreign plain writer can commit below an undecided group, and two groups can install
// in opposite orders on their participants. An undecided AOF decision can even have an already-published live
// ticket. But whatever had committed when a group was made comes before it, and leaves without it. So a record
// waits for the groups that were under way when it committed, and for none that came later: there may always be
// one that is undecided.
bool AofProducer::resolve_groups(uint64_t pass) {
    if (active_group_) return false;
    if (staged_.empty()) return true;
    // A terminal allocation/publish error may leave already-moved entries in this window.
    // Shutdown still calls flush; never traverse those entries again after fail().
    if (!manager_->recording()) return false;
    const auto undecided = [](const AofGroupDecision& group) {
        return !group.aborted.load(std::memory_order_acquire) &&
               !group.ticket.load(std::memory_order_acquire);
    };
    if (first_open_ && undecided(*first_open_)) return true;
    first_open_ = nullptr;
    struct Place {
        uint64_t rank;
        bool behind;  // whatever has the same rank
        bool open;
        StagedItem* item;
    };
    std::vector<Place> order;
    try {
        order.reserve(staged_.size());
        for (StagedItem& item : staged_) {
            if (item.plain) {
                order.push_back({item.plain->post_sequence, false, false, &item});
                continue;
            }
            const AofGroupDecision& group = *item.group.decision;
            const bool open = undecided(group);
            if (!open && group.aborted.load(std::memory_order_acquire)) {
                item.group = {};
                continue;
            }
            const auto& chunks = item.group.chunks;
            // One that brackets a plain mutation has the rank of that, whatever its ticket will be.
            const uint64_t own = chunks.empty() ? 0 : chunks.front()->post_sequence;
            const uint64_t rank = own    ? own - 1
                                  : open ? group.floor
                                         : group.ticket.load(std::memory_order_acquire);
            order.push_back({rank, open && !own, open, &item});
        }
        std::stable_sort(order.begin(), order.end(), [](const Place& a, const Place& b) {
            return a.rank != b.rank ? a.rank < b.rank : a.behind < b.behind;
        });
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory ordering AOF staging window");
        return false;
    }
    for (const Place& next : order) {
        StagedItem& item = *next.item;
        if (next.open) {
            first_open_ = item.group.decision.get();
            break;
        }
        if (item.plain) {
            // A plain record between two groups becomes eligible with them. Otherwise
            // line_up could stop at a stamped group and leave a later head with no age.
            if (!item.plain->since) item.plain->since = pass;
            if (!make_ready(std::move(item.plain))) return false;
            continue;
        }
        PendingGroup group = std::move(item.group);
        const uint64_t ticket = group.decision->ticket.load(std::memory_order_acquire);
        // A group over several shards stands in all of them by its ticket: so no two can wait for each other at the
        // writer. Where such a one has a rank of its own, it has found a key as it leaves it.
        const bool nothing = group.decision->participants.size() > 1 && !group.chunks.empty() &&
                             group.chunks.front()->post_sequence;
        for (auto& chunk : group.chunks) {
            chunk->group = group.decision;
            chunk->changes_nothing = nothing;
            chunk->since = pass;  // newly ready groups in this pass have the same age
            for (uint32_t offset : chunk->group_ticket_offsets) {
                if (offset + sizeof(uint64_t) > chunk->bytes.size()) {
                    manager_->fail("invalid AOF group ticket offset");
                    return false;
                }
                snapshot_put_u64(chunk->bytes.data() + offset, ticket);
            }
            if (!make_ready(std::move(chunk))) return false;
        }
        newest_ = kAnyGroup | sequence_;
    }
    if (!first_open_) {
        staged_.clear();
        return true;
    }
    // The rest keeps the order in which it was staged: that decides between equal ranks.
    std::erase_if(staged_,
                  [](const StagedItem& item) { return !item.plain && !item.group.decision; });
    return true;
}

#if !TOMO_STRICT_BUILD
// In the window are the groups behind an undecided one. Nobody has seen a group whose decision is not near.
void AofProducer::groups_here(std::vector<std::shared_ptr<AofGroupDecision>>& into) const {
    for (const StagedItem& item : staged_) {
        const auto& group = item.group.decision;
        if (group && !group->aborted.load(std::memory_order_acquire) &&
            (group->ticket.load(std::memory_order_acquire) ||
             group->deciding.load(std::memory_order_relaxed)))
            into.push_back(group);
    }
}

void AofReads::note(AofManager& manager, AofProducer& shard) {
    if (!shard.enabled() || shard.sid() < 0) return;
    try {
        std::vector<std::shared_ptr<AofGroupDecision>> groups;
        shard.groups_here(groups);
        if (groups.empty() && !shard.groups_until()) return;
        Note* mine = new Note{std::move(groups), static_cast<uint32_t>(shard.sid()),
                              shard.groups_until(), notes_.load(std::memory_order_relaxed)};
        while (!notes_.compare_exchange_weak(mine->next, mine, std::memory_order_release,
                                             std::memory_order_relaxed)) {
        }
    } catch (const std::bad_alloc&) {
        manager.fail("out of memory noting what an AOF group has read");
    }
}
#endif

void AofReads::give(AofGroupDecision* group) {
    Note* next = notes_.exchange(nullptr, std::memory_order_acquire);
    while (next) {
        const std::unique_ptr<Note> note(next);
        next = note->next;
        if (!group) continue;
        for (auto& seen : note->groups) group->after.push_back(std::move(seen));
        if (note->until)
            group->after_places.emplace_back(note->shard, static_cast<uint32_t>(note->until));
    }
}

bool AofProducer::post_ready(AofOwnerContext& context) {
    if (!manager_ || !context.ring || !context.signals) return false;
    while (!ready_.empty())
        if (!post_front(context)) return false;
    return true;
}

bool AofProducer::post_front(AofOwnerContext& context) {
    if (!manager_->chunk_in_ || context.producer >= manager_->nthreads_) return false;
    if (ready_.empty() && (!next_frame() || !seal(0, nullptr))) return false;
    return ready_.pass([&](std::unique_ptr<AofChunk>& chunk) {
        // A long record that is still being serialized, or that a failure left unfinished, is
        // not offered: the writer could not finish it either.
        return !chunk->tail &&
               manager_->post_chunk(context.producer, chunk, *context.ring, *context.signals);
    });
}

void AofProducer::line_up(uint64_t pass) {
    if (!manager_) return;
    if (!staged_.empty()) {
        if (build_ && !seal(0, nullptr)) return;
        (void)resolve_groups(pass);
    }
    // A fresh pass may find an open frame behind sealed ones. It is separate
    // from the ready line until post_front seals it, but must get its turn too.
    if (build_ && !build_->since) build_->since = pass;
    // Each has its time from now on, also those that came with the first one: a frame without one would
    // begin to wait only when it is the first of its line.
    AofChunk* frame = ready_.front();
    if (!frame) frame = build_.get();
    if (!frame) return;
    if (!frame->since) frame->since = pass ? pass : now_ns();
    const uint64_t since = frame->since;
    while ((frame = frame->after.get()) && !frame->since) frame->since = since;
}

// The open frame is complete. With a context it is offered to the writer at once. Nobody waits
// here: a frame, or a long record as a whole, stays in the ready list when the channel has no
// room, and the pass's flush offers it again.
bool AofProducer::seal(uint32_t flags, AofOwnerContext* context) {
    if (!build_) return true;
    build_->flags |= flags;
    // It grows no more: the account learns what it holds.
    if (!manager_->fund(*build_, chunk_bytes(*build_))) return false;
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
    // A refusal is no failure here: the frame keeps its place, the writer will say when there is
    // room (AofManager::post_chunk), and a closed log is found by the next record.
    if (context) (void)post_ready(*context);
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
            if (!seal(0, large ? nullptr : context)) return false;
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
            if (!seal(0, nullptr)) return false;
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

#if !TOMO_STRICT_BUILD
// The unit's records so far, alone in a chunk. Older records that share theirs are sealed first.
std::unique_ptr<AofChunk> AofProducer::unit_detach(AofOwnerContext* context) {
    if (!aof_unit.start) return std::move(build_);
    std::unique_ptr<AofChunk> own = make_chunk(0, build_->post_sequence);
    if (!own) return nullptr;
    // make_chunk reserved a whole frame, and the unit is part of one.
    own->bytes.assign(build_->bytes.begin() + aof_unit.start, build_->bytes.end());
    own->records = aof_unit.records;
    build_->bytes.resize(aof_unit.start);
    build_->records -= aof_unit.records;
    aof_unit.start = 0;
    if (!seal(0, context)) return nullptr;
    return own;
}

// Make room for the unit's next record in the frame that holds the others, moving the unit to a
// frame of its own when only older records are in the way.
bool AofProducer::unit_admit(uint64_t total, uint64_t& ticket, AofOwnerContext* context) {
    if (!aof_unit.records) {
        // One rank covers the unit, so it may only join a chunk of the same rank.
        if (build_ &&
            (build_->post_sequence != ticket || build_->bytes.size() + total > kAofChunkBytes) &&
            !seal(0, context))
            return false;
        aof_unit.start = build_ ? static_cast<uint32_t>(build_->bytes.size()) : 0;
        return total <= kAofChunkBytes || unit_to_group(context);
    }
    const uint64_t used = build_->bytes.size() - aof_unit.start;
    if (used + total > kAofChunkBytes) return unit_to_group(context);
    if ((build_->bytes.size() + total > kAofChunkBytes ||
         (build_->post_sequence != ticket && aof_unit.start)) &&
        !(build_ = unit_detach(context)))
        return false;
    // Every group this command wrote over ranks below its newest ticket, and every group that
    // writes over it later ranks above.
    ticket = build_->post_sequence = std::max(build_->post_sequence, ticket);
    return true;
}

// The unit is larger than a frame. Reopen it as a group of this shard: its records so far become
// the first fragment, record_bytes adds the rest and end_unit commits it.
bool AofProducer::unit_to_group(AofOwnerContext* context) {
    std::unique_ptr<AofChunk> head;
    if (aof_unit.records) {
        head = unit_detach(context);
        if (!head) return false;
    } else if (build_ && !seal(0, context)) {
        return false;
    }
    try {
        const auto decision = aof_create_group(*manager_, {static_cast<uint32_t>(sid_)},
                                               context ? context->client_id : 0);
        if (!decision || !begin_group(decision) || !active_group_) return false;
        if (head) {
            for (size_t at = 0; at < head->bytes.size();) {
                uint8_t* record = head->bytes.data() + at;
                record[4] =
                    static_cast<uint8_t>(record[4] == static_cast<uint8_t>(AofRecordKind::Put)
                                             ? AofRecordKind::GroupPut
                                             : AofRecordKind::GroupDel);
                head->group_ticket_offsets.push_back(static_cast<uint32_t>(at + 32));
                at += kRecordHeaderBytes + snapshot_get_u32(record + 8) +
                      snapshot_get_u64(record + 16);
            }
            head->post_sequence++;  // a group's staging rank is its plain rank + 1
            active_group_->build = std::move(head);
        }
    } catch (const std::bad_alloc&) {
        manager_->fail("out of memory reopening an AOF unit as a group");
        return false;
    }
    aof_unit.grouped = true;
    return true;
}
#endif

bool AofProducer::record_bytes(AofRecordKind kind, uint8_t type, uint8_t encoding, Slice key,
                               int64_t expire_at_ms, uint64_t group, const uint8_t* payload,
                               uint64_t payload_len, const SnapshotTypeHooks* hooks,
                               SnapshotSaveCursor* cursor, AofOwnerContext* context) {
    if (!enabled()) return false;
#if TOMO_STRICT_BUILD
    constexpr bool inside_unit = false;
#else
    // Nothing may come between the records of a unit.
    const bool inside_unit = aof_unit.producer == this && (aof_unit.records || aof_unit.grouped);
#endif
    if (kind != AofRecordKind::Timestamp && manager_->timestamp_enabled() && !inside_unit &&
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
    uint64_t ticket = staging_ticket(kind, type, key);
    const bool in_unit =
        aof_unit.producer == this && (kind == AofRecordKind::Put || kind == AofRecordKind::Del);
    if (in_unit) {
        if (!aof_unit.grouped && !unit_admit(total, ticket, context)) return false;
        if (aof_unit.grouped) {
            PendingGroup& unit = *active_group_;
            if (!record_group_bytes(
                    unit,
                    kind == AofRecordKind::Put ? AofRecordKind::GroupPut : AofRecordKind::GroupDel,
                    type, encoding, key, expire_at_ms, hooks, cursor))
                return false;
            AofChunk& first = unit.chunks.empty() ? *unit.build : *unit.chunks.front();
            first.post_sequence = std::max(first.post_sequence, ticket + 1);
            return true;
        }
    }
#endif
    if (build_ && build_->post_sequence != ticket && !seal(0, context)) return false;
    if (large) {
        if (!seal(0, context)) return false;
    } else if (build_ && build_->bytes.size() + total > kAofChunkBytes) {
        if (!seal(0, context)) return false;
    }
    if (!build_) {
        build_ = make_chunk(large ? static_cast<uint32_t>(AofFrameLargeBegin) : 0, ticket, total);
        if (!build_) return false;
    } else if (!reserve_record(*build_, total)) {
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
                if (!seal(0, large ? nullptr : context)) return false;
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
#else
    if (in_unit) aof_unit.records++;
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
    if (!record_bytes(AofRecordKind::DatabaseMap, 0, 0, Slice(), -1, 0, mapping,
                      DatabaseMap::kPayloadBytes, nullptr, nullptr, nullptr) ||
        !receipt(client_id))
        return false;
    if (build_) build_->shown_everywhere = true;
    return true;
}

bool AofProducer::record_group_database_map(const uint8_t* mapping) {
    if (!enabled()) return true;
    if (!active_group_ ||
        !record_group_bytes(*active_group_, AofRecordKind::GroupDatabaseMap, 0, 0, Slice(), -1,
                            nullptr, nullptr, mapping, DatabaseMap::kPayloadBytes))
        return false;
    if (active_group_->build) active_group_->build->shown_everywhere = true;
    return true;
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
#else
void AofProducer::begin_unit() { aof_unit = AofUnitState{this, 0, 0, false}; }

bool AofProducer::end_unit(AofOwnerContext* context) {
    if (aof_unit.producer != this) return true;
    const bool grouped = aof_unit.grouped;
    aof_unit = AofUnitState{nullptr, 0, 0, false};
    if (!grouped) return true;
    const std::shared_ptr<AofGroupDecision> decision = active_group_->decision;
    if (finish_group() && context) {
        decision->client_id = context->client_id;
        if (aof_commit_group(*manager_, decision, manager_->server_->atomic_commit(), *context))
            return true;
    }
    aof_abort_group(decision);
    return false;
}
#endif

// The end of an owner pass: what the pass logged on this shard goes to the writer.
bool AofProducer::flush(AofOwnerContext& context) {
    if (!manager_) return true;
    // Behind an undecided group the open frame has a place in the staging order, and seal gives
    // it that place now (resolve_groups).
    if (!staged_.empty()) {
        if (build_ && !seal(0, nullptr)) return false;
        if (!resolve_groups()) return false;
        return post_ready(context);
    }
    // Frames the writer has not taken come first. While they wait the open frame stays open, and
    // the passes that follow fill it: one frame of the size of what was logged, and not a frame of
    // one small record for every pass until the writer returns.
    if (!post_ready(context)) return false;
    if (build_ && !seal(0, nullptr)) return false;
    return post_ready(context);
}

BootRecovery::~BootRecovery() {
    for (const auto& file : files)
        if (file.fd >= 0) ::close(file.fd);
}

bool BootRecovery::File::matches(const struct stat& now) const {
    return before.st_dev == now.st_dev && before.st_ino == now.st_ino &&
           before.st_size == now.st_size && before.st_mtim.tv_sec == now.st_mtim.tv_sec &&
           before.st_mtim.tv_nsec == now.st_mtim.tv_nsec &&
           before.st_ctim.tv_sec == now.st_ctim.tv_sec &&
           before.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
}

bool BootRecovery::pin(const char* path, int fd, std::string& error) {
    files.push_back({path});
    auto& file = files.back();
    if (fd < 0) {
        // A dangling link or a candidate created since open is not absence.
        if (::lstat(path, &file.before) < 0 && errno == ENOENT) return true;
    } else if (::fstat(fd, &file.before) == 0 && S_ISREG(file.before.st_mode)) {
        file.fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (file.fd >= 0) return true;
    }
    error = "could not pin recovery file " + file.path;
    return false;
}

bool BootRecovery::valid_map(const uint8_t* map) const {
    if (!DatabaseMap::loadable(map)) return false;
    for (uint32_t i = 0; i < databases; ++i)
        if (map[i] >= databases) return false;
    return true;
}

bool BootRecovery::discover(Config& cfg, std::string& error) {
    databases = cfg.databases;
    if (cfg.appendonly &&
        !aof_read_recovery(cfg, cfg.shards, snapshot, increments, warning, error, this)) {
        error = "AOF load plan failed: " + error;
        return false;
    }
    if (!snapshot && increments.empty()) {
        const std::string path = std::string(cfg.dir) + "/" + cfg.dbfilename;
        struct stat st {};
        if (::stat(path.c_str(), &st) < 0) {
            if (errno == ENOENT) return pin(path.c_str(), -1, error);
            error = "snapshot stat failed for " + path + ": " + std::strerror(errno);
            return false;
        }
        snapshot = snapshot_read_plan(path.c_str(), cfg.shards, error, this);
        if (!snapshot) {
            error = "snapshot load plan failed: " + error;
            return false;
        }
    }
    // The validated count and key material define routing. Placement only
    // supplies new owners. A fresh dataset alone retains the auto sentinel.
    const auto restore = [&](const auto& plan) {
        cfg.shards = plan.shard_count;
        g_hash_kind = static_cast<HashKind>(plan.hash_kind);
        g_hash_seed = plan.hash_seed;
        g_sip_k0 = plan.sip_k0;
        g_sip_k1 = plan.sip_k1;
    };
    if (snapshot)
        restore(*snapshot);
    else
        restore(*increments.front());
    return true;
}

bool BootRecovery::finish(AofManager& writer, const Config& cfg, std::string& error) {
    // All owners have stopped reading the plans. Refuse a new directory
    // entry, replacement or in-place change before committing any repair.
    for (const auto& file : files) {
        struct stat now {};
        if (file.fd < 0) {
            if (::lstat(file.path.c_str(), &now) < 0 && errno == ENOENT) continue;
        } else if (::stat(file.path.c_str(), &now) == 0 && file.matches(now)) {
            continue;
        }
        error = "recovery input changed: " + file.path;
        return false;
    }
    remove_unfinished_files(cfg.dir && *cfg.dir ? cfg.dir : ".",
                            plain_name(cfg.dbfilename) ? cfg.dbfilename : "dump.tomo", false);
    if (!cfg.appendonly) return true;
    remove_unfinished_files(writer.directory_path_, writer.appendfilename_, true);
    // No increment and a repair: the first increment ended inside its header. Without a dump to
    // import, the writer takes that file over, emptied, and writes the header it never got.
    const bool anew = increments.empty() && repair == 0 && !snapshot;
    if (increments.empty() && !anew)
        return !snapshot || writer.seed_snapshot(cfg, files.back().fd, *snapshot, error);

    const File* pinned = &files.back();
    if (anew)
        for (const auto& file : files)
            if (file.fd >= 0 && file.path == writer.file_path_) pinned = &file;
    const auto& last = *pinned;
    const int append = writer.engine_ == PersistIoEngine::Normal ? O_APPEND : 0;
    const int fd = ::open(writer.file_path_.c_str(), O_RDWR | O_CLOEXEC | append);
    struct stat now {};
    if (fd < 0 || ::fstat(fd, &now) || !last.matches(now)) {
        if (fd >= 0) ::close(fd);
        error = "AOF active increment unavailable or changed: " + writer.file_path_;
        return false;
    }
    if (repair >= 0 && ::ftruncate(fd, repair) != 0) {
        ::close(fd);
        error = "could not truncate torn AOF tail";
        return false;
    }
    if (writer.routing_upgrade_)
        ::close(fd);  // bind_writer anchors this file and creates a v2 increment
    else
        writer.fd_ = fd;
    if (!warning.empty()) std::fprintf(stderr, "AOF warning: %s\n", warning.c_str());
    return true;
}

AofManager::~AofManager() {
    if (fd_ >= 0) ::close(fd_);
    close_left();
    discard_chunks();
}

bool AofManager::seed_snapshot(const Config& config, int source, const SnapshotLoadPlan& snapshot,
                               std::string& error) {
    // Publish the loaded dump as a durable base + empty increment. Never
    // create a legacy .1.incr fallback during this two-file import.
    const std::string base_name = aof_base_name(appendfilename_, 1);
    const std::string incr_name = aof_segment_name(appendfilename_, 2);
    const std::string base_path = directory_path_ + "/" + base_name;
    const std::string incr_path = directory_path_ + "/" + incr_name;
    if (::mkdir(directory_path_.c_str(), 0755) != 0 && errno != EEXIST) {
        error = "could not create AOF snapshot import directory";
        return false;
    }
    const int base = ::open(base_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (base < 0) {
        error = "could not create AOF snapshot import base (existing files preserved)";
        return false;
    }
    uint64_t base_size = 0;
    bool ok = true;
    std::array<uint8_t, kAofChunkBytes> bytes;
    while (ok) {
        const ssize_t count = ::pread(source, bytes.data(), bytes.size(), base_size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ok = count == 0;
            break;
        }
        ok = write_counted(base, bytes.data(), static_cast<size_t>(count), base_size);
    }
    if (::fsync(base) != 0) ok = false;
    if (::close(base) != 0) ok = false;
    if (!ok) {
        error = "could not persist AOF snapshot import base";
        return false;
    }

    const int append = engine_ == PersistIoEngine::Normal ? O_APPEND : 0;
    fd_ = ::open(incr_path.c_str(), O_CREAT | O_EXCL | O_RDWR | append | O_CLOEXEC, 0600);
    if (fd_ < 0) {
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
    if (!write_counted(fd_, header, sizeof(header), file_offset_) || ::fsync(fd_) != 0) {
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
    AofManifestData imported{base_name,        1,
                             snapshot.epoch,   0,
                             base_size,        base_size + sizeof(header),
                             {{2, incr_name}}, {std::vector<uint32_t>(snapshot.shard_count, 0)}};
    adopt_manifest(imported);
    return persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_, base_size,
                            rewrite_base_size(), increments_, increment_starts_,
                            error) == ManifestWrite::Durable;
}

void AofManager::adopt_manifest(const AofManifestData& manifest) {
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
}

void AofManager::init(Server& server, const Config& config, uint32_t nthreads, uint32_t nshards,
                      uint32_t writer_tid, const AofReplayPlan* replay, bool runtime,
                      const AofManifestData* discovered) {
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
    bool manifest_exists = discovered && !discovered->increments.empty();
    std::string manifest_error;
    const bool manifest_ok =
        discovered || read_manifest(manifest_path_, manifest_exists, manifest, manifest_error);
    if (!manifest_ok) {
        fail(manifest_error.c_str());
        return;
    }
    if (manifest_exists) {
        adopt_manifest(discovered ? *discovered : manifest);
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
        active_incr_sequence_ = sequence;
        increments_ = {{sequence, aof_segment_name(appendfilename_, sequence)}};
        file_path_ = directory_path_ + "/" + increments_.back().second;
        increment_starts_ = {std::vector<uint32_t>(nshards_, 0)};
    }
    chunk_in_ = std::make_unique<ChunkChan[]>(nthreads_);
    if (!provision_storage()) return;
    if (config.enable_debug_command != DebugCommandMode::No) {
        const char* window = std::getenv("TOMO_AOF_ACK_WINDOW");
        for (uint32_t tid = 0; tid < nthreads_; ++tid) chunk_in_[tid].debug_window = window;
    }
    next_sequence_.assign(nshards_, 0);
    if (replay && replay->next_sequence.size() == nshards_) next_sequence_ = replay->next_sequence;
    clear_lanes();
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

// Only used as input to service_ring, which fences the writer on failure.
[[gnu::noinline]] static int submit_writer_ring(Ring& ring) {
    return ring.submit_and_reap(Ring::EnterFailure::WriterFence);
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
    (void)service_ring(writer, ring, submit_writer_ring(ring));
    chunk_in_[producer].sealing_on_writer = false;
}

std::shared_ptr<AofGroupDecision> aof_create_group(AofManager& manager,
                                                   const std::vector<uint32_t>& participants,
                                                   uint64_t client_id) {
    if (!manager.recording() || participants.empty()) return nullptr;
    try {
        auto group = std::make_shared<AofGroupDecision>();
        group->commit = std::make_unique<AofChunk>();
        // Reserve the control, decision vectors and the eventual encoded
        // dependency list together, before any fragment can be published.
        const uint64_t per_member =
            sizeof(uint32_t) + sizeof(AofGroupDependency) + sizeof(uint8_t) + 2 * sizeof(uint32_t);
        if (!manager.fund(*group->commit, kChunkBase + sizeof(AofGroupDecision) +
                                              kRecordHeaderBytes + sizeof(uint32_t) +
                                              2 * sizeof(uint64_t) +
                                              participants.size() * per_member))
            return nullptr;
        group->client_id = client_id;
        if (manager.server_) group->floor = manager.server_->atomic_commit_drawn();
        group->participants = participants;
        std::sort(group->participants.begin(), group->participants.end());
        group->participants.erase(
            std::unique(group->participants.begin(), group->participants.end()),
            group->participants.end());
        group->dependencies.resize(group->participants.size());
        group->dependency_seen.assign(group->participants.size(), 0);
        group->missing = static_cast<uint32_t>(group->participants.size());
        for (size_t i = 0; i < group->participants.size(); i++)
            group->dependencies[i].sid = group->participants[i];
        group->commit_node.emplace_back();
        group->commit->sid = -1;
        group->commit->group_commit = true;
        group->commit->receipt_clients.reserve(1);
#if TOMO_STRICT_BUILD
        group->commit->slots.reserve(1);
#endif
        return group;
    } catch (const std::bad_alloc&) {
        manager.fail("out of memory allocating AOF group decision");
        return nullptr;
    }
}

void aof_abort_group(const std::shared_ptr<AofGroupDecision>& group) {
    if (group) group->aborted.store(true, std::memory_order_release);
}

void aof_abort_decided(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                       Ring& ring) {
    if (!group) return;
    // The other half is in drain_pending_commits: say it, then look. One of the two sees the other.
    group->aborted.store(true, std::memory_order_seq_cst);
    if (!group->awaited.load(std::memory_order_seq_cst)) return;
    manager.chunk_in_[manager.writer_tid_].lost.store(true, std::memory_order_release);
    manager.nudge_writer(ring);
}

// Its owner commits a group of one shard, so nobody else looks at that shard's window meanwhile.
bool AofManager::drop_quiet_group(const std::shared_ptr<AofGroupDecision>& group, uint32_t tid) {
    if (group->participants.size() != 1 || !server_ ||
        group->commit_enqueued.load(std::memory_order_acquire))
        return false;
    const auto sid = static_cast<int32_t>(group->participants.front());
    if (group->participants.front() >= server_->nshards() || server_->worker_of_shard(sid) != tid ||
        !server_->shard(sid).store().aof().drop_quiet_group(group.get()))
        return false;
    aof_abort_group(group);
    return true;
}

// Post the group's reserved GCMT frame, once. The slot is the group's place in the strict commit
// order; storage for it and for the receipt was reserved with the frame.
static bool aof_post_commit(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                            AofOwnerContext& context) {
    bool expected = false;
    if (!group->commit_enqueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return true;
    std::unique_ptr<AofChunk> chunk = std::move(group->commit);
    chunk->group = group;
#if TOMO_STRICT_BUILD
    group->slot = manager.reserve_order_slot();
    chunk->slots.push_back(group->slot);
#endif
    return manager.attach_receipt(*chunk, group->client_id) &&
           manager.post_marker(*group, std::move(chunk), context);
}

// An owner never waits here for room in its channel. The writer makes that room, and the writer can
// be waiting for this owner: in the CONFIG rendezvous neither moved until its limit of 5 s. A
// marker is a control frame, no shard sequence orders it, so it can go the way of a FUNCTION record.
bool AofManager::post_marker(AofGroupDecision& group, std::unique_ptr<AofChunk> chunk,
                             AofOwnerContext& context) {
    if (post_chunk(context.producer, chunk, *context.ring, *context.signals)) return true;
    if (!recording()) return false;
    ChunkChan& writer = chunk_in_[writer_tid_];
    group.commit_node.front() = std::move(chunk);
    {
        std::lock_guard<std::mutex> lock(writer.function_journal_mu);
        writer.function_journal.splice(writer.function_journal.end(), group.commit_node);
        pending_chunks_.fetch_add(1, std::memory_order_release);
    }
    nudge_writer(*context.ring);
    return true;
}

// For what no channel announces: a marker on the writer's own list, or a reserved one whose group
// aborted and will post no fragment.
void AofManager::nudge_writer(Ring& producer_ring) {
    chunk_notify_.publish(writer_tid_);
    Ring* target = writer_ring_.load(std::memory_order_acquire);
    // The writer's own thread runs its pass before it parks again.
    const ThreadCtx* self = blocking_bound_executor();
    LoopSignals uncounted;  // of a thread that is no worker
    send_wake(producer_ring, self ? server_->thread(self->id()).sig() : uncounted, target);
}

bool aof_commit_group(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                      uint64_t ticket, AofOwnerContext& context) {
    if (!group) return true;
    if (!ticket || group->aborted.load(std::memory_order_acquire)) return false;
    if (manager.drop_quiet_group(group, context.producer)) return true;
    // The marker gets its sequence first (strict: unless aof_prepare_commit has posted it already).
    // A participant posts its fragment once it sees the ticket. Who then finds that it has posted
    // everything, and waits for the posted frontier, waits for the marker too. The writer keeps a
    // marker until its fragments are written.
    const bool posted = aof_post_commit(manager, group, context);
    group->ticket.store(ticket, std::memory_order_release);
    return posted;
}

#if TOMO_STRICT_BUILD
bool aof_prepare_commit(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                        AofOwnerContext& context) {
    if (!group || group->aborted.load(std::memory_order_acquire) ||
        group->ticket.load(std::memory_order_acquire) ||
        manager.drop_quiet_group(group, context.producer))
        return true;
    // The slot is drawn before the ticket, so every write that can see the group (or follow it on
    // its connection) draws a larger one.
    return aof_post_commit(manager, group, context);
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

void AofManager::reply_unsaved(Op& op) const {
    char message[512];
    const int error = last_write_errno_.load(std::memory_order_relaxed);
    std::snprintf(message, sizeof(message),
                  "UNCERTAIN The command ran, but the AOF failed before its writes were saved: %s",
                  std::strerror(error ? error : EIO));
    reply_err(op.sink(), message);
}

// Replace the formed reply of a completion this thread still owns.
void AofManager::withdraw_reply(Op& op) const {
    if (op.has_multi_state()) {
        multi_mark_unsaved(op);  // EXEC assembles its reply at retirement
        return;
    }
    // A blocked command that ran nothing (timeout, unblock) gets its reply at retirement.
    if (op.has_blocking_state() && !op.replied()) return;
    const bool scatter = op.has_scatter_state();
    op.clear_reply();
    reply_unsaved(op);
    if (scatter) op.zc_shard = Op::kScatterReplyMarker;  // assembled, retirement keeps it
}

bool AofManager::deny_command(Op& op) const {
    if (!command_metadata_write(op) && !op.cmd_name().eq_icase("ping")) return false;
    reply_write_error(op);
    return true;
}

// The first error closes both admission and recording. At a new, frozen cut we can begin
// recording into a private increment (expiry, eviction and work admitted before the error
// can still mutate during capture). Only the durable manifest opens admission and WAITAOF.
// A second error closes recording again. Never retry a frame of the damaged generation.

void AofProducer::discard_failed() {
    active_group_ = nullptr;
    staged_.clear();
    first_open_ = nullptr;
    ready_.clear();
    build_.reset();
    init(manager_, sid_, 0);
}

// Owner only, after the atomic drain and before acknowledging Freeze. The live image replaces
// even partial units and unpublished buffers. Old completions have already taken the failure
// path. Publish the retired buffer numbers without recycling any receipt identity.
void AofManager::freeze_failed_owner(ThreadCtx& owner) {
    for (Shard* shard : owner.shards()) shard->store().aof().discard_failed();
    ChunkChan& channel = chunk_in_[owner.id()];
    channel.owed.forget();
    // The shutdown report must keep seeing every refusal through a failed attempt.
    // Hand the count to the cut while this owner still has exclusive channel access.
    if (channel.refused) {
        std::lock_guard transition(recovery_.mutex);
        recovery_.refused += std::exchange(channel.refused, 0);
    }
    channel.published.store(channel.buffered.load(std::memory_order_relaxed),
                            std::memory_order_release);
}

// Never start a capture recursively (the writer helping a producer or CONFIG), on an abandoned
// ring, during teardown, or while an old kernel request can still change the prefix.
void AofManager::recover(ThreadCtx& writer, Ring& ring) {
    if (rewrite_requested_.load(std::memory_order_acquire) != RewriteRequest::Manual &&
        monotonic_ms() < next_rewrite_retry_ms_.load(std::memory_order_relaxed))
        return;
    if (!writer_ready_.load(std::memory_order_acquire) || ring_lost_ || io_inflight_ ||
        rewrite_in_progress() || turning() || chunk_in_[writer_tid_].sealing_on_writer ||
        chunk_in_[writer_tid_].execution_stopped.load(std::memory_order_acquire) ||
        server_->shutting_down() || server_->signal_shutdown_pending() ||
        cfgfix_control_busy(*server_))
        return;
    RewriteRequest none = RewriteRequest::None;
    if (rewrite_requested_.compare_exchange_strong(none, RewriteRequest::Automatic,
                                                   std::memory_order_acq_rel))
        rewrite_requests_.fetch_add(1, std::memory_order_relaxed);
    maybe_start_rewrite(writer, ring, true);
}

// At Mark the old producers are frozen. The new increment was synced with zero shard starts
// and (strict) an origin above every old slot. No old callback can reach it. Keep the physical
// and logical frontiers at the good prefix until the new base actually covers the gap.
void AofManager::begin_replacement() {
    unpublished_increment_ = true;
    discard_chunks();
    revisit_markers();
    pending_commits_.clear();
    for (uint32_t word = 0; word < NotifyMask::kWords; ++word) (void)chunk_notify_.take(word);
    if (const auto* large = stream_owner_.large_token()) stream_owner_.finish_large(*large);
    std::fill(next_sequence_.begin(), next_sequence_.end(), 0);
    clear_lanes();
    written_out_of_order_.clear();
    short_sync_needed_ = false;
    auto& writer = chunk_in_[writer_tid_];
    // The StorageIO writer may have spent credit on discarded frames. All kernel IO
    // and old channel ownership have ended. Start the replacement with fresh credit.
    []<class Writer>(Writer& w) {
        if constexpr (requires { w.window.restart(); }) {
            w.window.restart();
            w.large_sid = -1;
            w.data_first = false;
            w.proving = false;
        }
    }(writer);
    std::lock_guard journal(writer.function_journal_mu);
    writer.function_journal.clear();
    writer.journal.forget();
    for (uint32_t tid = 0; tid < nthreads_; ++tid) {
        std::lock_guard receipts(chunk_in_[tid].receipt_mu);
        chunk_in_[tid].client_sequences.clear();
        chunk_in_[tid].receipt_floor = 0;
    }
    pending_chunks_.store(0, std::memory_order_release);
    recovery_.cut = posted_sequence();
    std::lock_guard transition(recovery_.mutex);
    recording_.store(true, std::memory_order_release);
}

// Join the two parts once the base and its increment are reachable after a restart. A producer
// can fail during publication. Serialize only this cold transition with fail(), never a post.
bool AofManager::finish_replacement() {
    std::lock_guard transition(recovery_.mutex);
    if (!recording()) return false;
    uint64_t written = std::max(recovery_.cut, written_sequence_.load(std::memory_order_relaxed));
    while (written_out_of_order_.erase(written + 1)) ++written;
    written_sequence_.store(written, std::memory_order_release);
    durable_sequence_.store(
        std::max(recovery_.cut, durable_sequence_.load(std::memory_order_relaxed)),
        std::memory_order_release);
    recovery_.refused = 0;
    last_write_errno_.store(0, std::memory_order_relaxed);
    failed_generation_.store(0, std::memory_order_relaxed);
    failed_offset_.store(UINT64_MAX, std::memory_order_relaxed);
    secondary_failures_.store(0, std::memory_order_relaxed);
    failed_.store(false, std::memory_order_release);
    return true;
}

// From the worker on which this runs. (A thread that is no worker fails the log only while the server starts.)
void AofManager::ring_writer() {
    if (const ThreadCtx* self = server_ ? blocking_bound_executor() : nullptr)
        server_->thread(writer_tid_).raise<Door::Owner>(server_->thread(self->id()));
}

void AofManager::fail(const char* message, int error) {
    std::lock_guard transition(recovery_.mutex);
    int unset = 0;
    last_write_errno_.compare_exchange_strong(unset, error > 0 ? error : EIO,
                                              std::memory_order_relaxed);
    // One transition, one report. Whatever fails on the closed log afterwards is only counted.
    const bool already_failed = failed_.exchange(true, std::memory_order_acq_rel);
    recording_.store(false, std::memory_order_release);
    if (already_failed) {
        secondary_failures_.fetch_add(1, std::memory_order_relaxed);
    } else {
        next_rewrite_retry_ms_.store(monotonic_ms() + kEverysecMs, std::memory_order_relaxed);
        // The writer repairs the log at that time. He may be at rest, with no time to wake at.
        ring_writer();
        std::fprintf(stderr, "AOF error: %s\n", message ? message : "AOF failure");
        const uint64_t offset = failed_offset_.load(std::memory_order_acquire);
        if (offset != UINT64_MAX)
            std::fprintf(
                stderr, "AOF position: generation=%llu offset=%llu errno=%d\n",
                static_cast<unsigned long long>(failed_generation_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(offset),
                last_write_errno_.load(std::memory_order_relaxed));
    }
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
}

// A failure of the writer itself also names the increment and the end of its good prefix. Only the
// writer knows either; a producer's allocation failure has no physical position.
void AofManager::fail_io(const char* message, int error, uint64_t safe_offset) {
    if (!failed()) {
        failed_generation_.store(active_incr_sequence_, std::memory_order_relaxed);
        failed_offset_.store(safe_offset, std::memory_order_release);
    }
    fail(message, error);
}

// Cut the file back to the earliest unsafe offset once no request can still write past it, and
// keep that offset until the cut is verified: a file whose tail could not be removed is not a log
// to append to, rotate or call repaired. An unfinished large record is unsafe from its first frame.
void AofManager::repair_if_idle() {
    if (failed_write_offset_ == UINT64_MAX || io_inflight_ || ring_lost_ || fd_ < 0) return;
    const uint64_t cut = failed_write_offset_;
    struct stat st {};
    int rc = ::fstat(fd_, &st);
    if (rc == 0 && static_cast<uint64_t>(st.st_size) > cut) {
        do {
            rc = ::ftruncate(fd_, static_cast<off_t>(cut));
        } while (rc != 0 && errno == EINTR);
        if (rc == 0) rc = ::fstat(fd_, &st);
    }
    if (rc != 0 || static_cast<uint64_t>(st.st_size) > cut) {
        const int error = rc != 0 ? errno : EIO;
        std::fprintf(stderr,
                     "AOF repair failed: generation=%llu offset=%llu errno=%d (write errno=%d)\n",
                     static_cast<unsigned long long>(active_incr_sequence_),
                     static_cast<unsigned long long>(cut), error,
                     last_write_errno_.load(std::memory_order_relaxed));
        return;
    }
    file_offset_ = last_good_offset_ = static_cast<uint64_t>(st.st_size);
    current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
    failed_write_offset_ = UINT64_MAX;
}

void AofManager::frame_failed(const char* message, int error, uint64_t safe_offset) {
    failed_write_offset_ = std::min(failed_write_offset_, safe_offset);
    fail_io(message, error, safe_offset);
    repair_if_idle();
}

// On a closed log the writes behind the failed one never join the prefix. Free them with the last
// completion, then remove their bytes.
void AofManager::retire_failed_writes() {
    if (recording() || io_inflight_) return;
    for (AofIoRequest* write : writes_) {
        pending_chunks_.fetch_sub(write->chunks.size(), std::memory_order_release);
        delete write;
    }
    writes_.clear();
    repair_if_idle();
}

// One kernel entry on behalf of a loop that only a completion can end. Interruption, the wait
// timeout and resource pressure pass. After any other error no completion of this ring will arrive:
// fence every request off before the caller unwinds, close the log and return false.
bool AofManager::service_ring(ThreadCtx& writer, Ring& ring, int entered) {
    pump_io_completions(writer, ring);
    if (entered >= 0) return true;
    switch (-entered) {
        case EINTR:
        case ETIME:
        case EAGAIN:
        case EBUSY:
        case ENOMEM:
            return true;
        default:
            break;
    }
    // A service pass can also submit socket work. With no writer request
    // left to fence, a terminal enter failure belongs to the worker.
    if (!io_inflight_) transport_failure("io_uring_enter", -entered);
    // Queued entries become no-ops. What the kernel took keeps its memory, with the session as the
    // fence between a late completion and this manager, its waiters and its next increment.
    ring.withdraw_unsubmitted(UrKind::AofIo);
    aof_io_session.fetch_add(1, std::memory_order_relaxed);
    for (AofIoRequest* write : writes_)
        if (write->settled) delete write;
    writes_.clear();
    io_inflight_ = fsync_inflight_ = 0;
    everysec_fsync_inflight_ = false;
    close_left();
    ring_lost_ = true;
    fail_io("AOF ring entry failed", -entered, last_good_offset_);
    errno = -entered;
    return false;
}

static std::array<uint8_t, kFileHeaderBytes> file_header(uint32_t shards) {
    std::array<uint8_t, kFileHeaderBytes> bytes{};
    uint8_t* const header = bytes.data();
    std::memcpy(header, kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(header + 8, persistence_routing_version(shards));
    snapshot_put_u32(header + 12, kFileHeaderBytes);
    snapshot_put_u32(header + 16, shards);
    snapshot_put_u32(header + 20, static_cast<uint32_t>(g_hash_kind));
    snapshot_put_u64(header + 24, static_cast<uint64_t>(now_realtime_ms()));
    snapshot_put_u64(header + 32, g_hash_seed);
    snapshot_put_u64(header + 40, g_sip_k0);
    snapshot_put_u64(header + 48, g_sip_k1);
    snapshot_put_u64(header + 64, snapshot_checksum(header, 64));
    return bytes;
}

bool AofManager::write_header_normal() {
    const auto header = file_header(nshards_);
    return write_counted(fd_, header.data(), header.size(), file_offset_);
}

// A settled later write is still a resident batch until every earlier
// write is whole. Charge it even if its SQ and CQ slots have been reused.
bool AofManager::writer_full() const {
    const ChunkChan& writer = chunk_in_[writer_tid_];
    if (writes_.size() >= writer.window.credit()) return true;
    // A sync has a place too, that of the write before it. At the cut it has none: the owners are stopped.
    return !writer.cutting && (writer.window.full() || fsync_inflight_ >= writer.window.credit());
}

// Match the writer's admission checks. A partial large record excludes
// other producers until its end, even when their masks are set.
bool AofManager::writer_runnable() {
    if (turning()) return turn_runnable();
    if (!configured_ || fd_ < 0 || !recording()) return false;
    if (engine_ == PersistIoEngine::Uring) {
        if (writer_full()) return false;
        if (!fsync_inflight_) {
            const auto durable = durable_sequence_.load(std::memory_order_relaxed);
            if ((fsync_policy() == AppendFsyncPolicy::Always ||
                 owed_sync_.load(std::memory_order_acquire) > durable) &&
                written_sequence_.load(std::memory_order_acquire) > durable)
                return true;
        }
        if (fsync_policy() == AppendFsyncPolicy::Everysec && io_inflight_ &&
            monotonic_ms() >= sync_due())
            return false;
    } else if (write_aside()) {
        return false;
    } else if (!fsync_inflight_ && written_sequence_.load(std::memory_order_acquire) >
                                       durable_sequence_.load(std::memory_order_relaxed)) {
        // Written while a sync was under way.
        if (fsync_policy() == AppendFsyncPolicy::Always ||
            owed_sync_.load(std::memory_order_acquire) >
                durable_sequence_.load(std::memory_order_relaxed))
            return true;
    }
    // The rest of a long record is in the writer's own hands.
    if (stream_owner_.large_token()) return chunk_in_[writer_tid_].train != nullptr;
    return chunk_notify_.any() || !pending_commits_.empty() ||
           chunk_in_[writer_tid_].free_first >= 0;
}

// Only the elected writer samples its private sync state. In-flight
// requests resume through the completion path.
uint64_t AofManager::writer_deadline_ms(uint64_t now) const {
    if (!configured_ || fd_ < 0) return UINT64_MAX;
    // Nobody rings when a filing ends, or whatever keeps a rewrite that was asked for from beginning.
    if (filing_under_way() || rewrite_waits(now)) return now + 1;
    const auto retry = next_rewrite_retry_ms_.load(std::memory_order_relaxed);
    // It counts until a pass has begun after it, also when it has gone by since the last one.
    uint64_t next = retry > looked_ms_ ? retry : UINT64_MAX;
    if (!recording()) {
        if (!failed() || ring_lost_ || io_inflight_ || rewrite_in_progress()) return UINT64_MAX;
        if (rewrite_requested_.load(std::memory_order_acquire) == RewriteRequest::Manual)
            return now;
        return static_cast<uint64_t>(retry);
    }
    if (!io_inflight_ && !everysec_fsync_inflight_ &&
        fsync_policy() == AppendFsyncPolicy::Everysec &&
        (chunk_in_[writer_tid_].unsynced || written_sequence_.load(std::memory_order_acquire) >
                                                durable_sequence_.load(std::memory_order_acquire)))
        next = std::min(next, static_cast<uint64_t>(sync_due()));
    return next;
}

// Outstanding control buffers remain owned by service_ring through
// timeout or signal. Its completion handling decides when they can retire.
// The completion ends the wait. The beat is for what it says about a device that takes long.
static uint64_t pump_wait_ns(Server* server) {
    const uint64_t period = 1000000000 / (server ? server->configured_hz() : ClientHz::kDefault);
    return period - now_ns() % period;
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
        const int entered =
            ring.submit_and_wait_ns(1, pump_wait_ns(server_), -1, Ring::EnterFailure::WriterFence);
        if (!service_ring(writer, ring, entered)) return false;  // `wait` is fenced off
    }
    if (wait.result < 0) {
        errno = -wait.result;
        return false;
    }
    offset += length;
    return true;
}

bool AofManager::write_header_uring(ThreadCtx& writer, Ring& ring, int fd, uint64_t& offset) {
    const auto header = file_header(nshards_);
    return wait_control_write(writer, ring, fd, header.data(), header.size(), offset);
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
        const int entered =
            ring.submit_and_wait_ns(1, pump_wait_ns(server_), -1, Ring::EnterFailure::WriterFence);
        if (!service_ring(writer, ring, entered)) return false;  // `wait` is fenced off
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
        if (persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_, base_size(),
                             rewrite_base_size(), increments_, increment_starts_,
                             error) != ManifestWrite::Durable) {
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
    // Existing generations pass the checked writable descriptor through
    // the Loaded barrier. Any remaining open must create a new generation.
    while (fd_ < 0) {
        fd_ = ::open(file_path_.c_str(), O_CREAT | O_EXCL | O_RDWR | append_flag | O_CLOEXEC, 0600);
        // A live enable can choose any unused generation after the old log. A cancelled
        // rewrite may still be creating one, so only the exclusive open claims a name.
        if (fd_ >= 0 || errno != EEXIST || !runtime_enabling_ ||
            active_incr_sequence_ == UINT64_MAX)
            break;
        ++active_incr_sequence_;
        increments_.back() = {active_incr_sequence_,
                              aof_segment_name(appendfilename_, active_incr_sequence_)};
        file_path_ = directory_path_ + "/" + increments_.back().second;
    }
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
    const bool begun = file_offset_ == 0;
    const bool header_ok = !begun || (engine_ == PersistIoEngine::Normal
                                          ? write_header_normal()
                                          : write_header_uring(writer, ring, fd_, file_offset_));
    if (!header_ok) {
        error = "could not write AOF header";
        fail(error.c_str());
        return false;
    }
    // An increment that a restart reads without a manifest must not come back from a power loss
    // as a name without a header: the header and the name are synced before the first record.
    // An increment of a live enable is no recovery source until its rewrite names it, and the
    // routing upgrade below syncs by itself.
    if (begun && !runtime_enabling_ && !routing_upgrade_) {
        bool synced = engine_ == PersistIoEngine::Normal ? ::fsync(fd_) == 0
                                                         : wait_control_sync(writer, ring, fd_);
        const int directory =
            synced ? ::open(directory_path_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
        synced = directory >= 0 && ::fsync(directory) == 0;
        if (directory >= 0) (void)::close(directory);
        if (!synced) {
            error = "could not sync new AOF increment";
            fail(error.c_str());
            return false;
        }
    }
    if (routing_upgrade_) {
        const bool synced = engine_ == PersistIoEngine::Normal
                                ? ::fsync(fd_) == 0
                                : wait_control_sync(writer, ring, fd_);
        if (!synced || persist_manifest(base_name_, base_sequence_, base_epoch_, base_commit_,
                                        base_size(), rewrite_base_size(), increments_,
                                        increment_starts_, error) != ManifestWrite::Durable) {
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

// The files of the directory that the loaded manifest does not name. A generation below its base has been
// replaced by that base, which has just been read whole: the process died before it could delete it. An
// increment without a record says nothing. Any other may be the newer half of a log whose manifest was
// put back from an older copy. No later file may take its name, so it goes to a directory of its own,
// and stays: only the operator can know whether it is worth anything.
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
    std::vector<std::string> before;  // quarantine directories of earlier boots
    bool ok = true;
    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(directory);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const std::string name(entry->d_name);
        const std::string path = directory_path_ + "/" + name;
        if (name.rfind("quarantine.", 0) == 0) {
            before.push_back(path);
            continue;
        }
        if (keep.count(name) || name.rfind(appendfilename_ + ".", 0) != 0) continue;
        const char* const end = name.data() + name.size();
        uint64_t sequence = 0;
        const auto parsed =
            std::from_chars(name.data() + appendfilename_.size() + 1, end, sequence);
        const std::string_view kind(parsed.ptr, static_cast<size_t>(end - parsed.ptr));
        const bool increment = kind == ".incr.tomo";
        if (parsed.ec != std::errc{} || (!increment && kind != ".base.tomo")) continue;
        if ((!base_name_.empty() && sequence < base_sequence_) ||
            (increment && !increment_has_record(path))) {
            (void)::unlink(path.c_str());
            continue;
        }
        if (quarantine.empty()) {
            quarantine = directory_path_ + "/quarantine.XXXXXX";
            if (!::mkdtemp(quarantine.data())) {
                ok = false;
                break;
            }
        }
        if (::rename(path.c_str(), (quarantine + "/" + name).c_str()) != 0) {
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
        before.push_back(quarantine);
    }
    // Nobody else tells the operator that they are there, and each can be as large as the data.
    uint64_t files = 0, bytes = 0;
    for (const std::string& path : before)
        if (DIR* const dir = ::opendir(path.c_str())) {
            while (const dirent* entry = ::readdir(dir)) {
                struct stat st {};
                if (::fstatat(::dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
                    !S_ISREG(st.st_mode))
                    continue;
                ++files;
                bytes += static_cast<uint64_t>(st.st_size);
            }
            (void)::closedir(dir);
        }
    if (files)
        std::fprintf(
            stderr,
            "AOF quarantine: %llu file(s), %llu bytes in %s/quarantine.*; the server never "
            "reads them, delete them when you do not need them\n",
            static_cast<unsigned long long>(files), static_cast<unsigned long long>(bytes),
            directory_path_.c_str());
    if (!ok) error = "could not quarantine unreferenced AOF segments";
    return ok;
}

AofManager::ManifestWrite AofManager::persist_manifest(
    const std::string& base_name, uint64_t base_sequence, uint64_t base_epoch, uint64_t base_commit,
    uint64_t persisted_base_size, uint64_t persisted_rewrite_base_size,
    const std::vector<std::pair<uint64_t, std::string>>& increments,
    const std::vector<std::vector<uint32_t>>& increment_starts, std::string& error) {
    if (increments.size() != increment_starts.size()) {
        error = "AOF manifest increment metadata is incomplete";
        return ManifestWrite::Unpublished;
    }
    return write_manifest(
        directory_path_, manifest_path_, manifest_temp(),
        manifest_text(base_name, base_sequence, base_epoch, base_commit, persisted_base_size,
                      persisted_rewrite_base_size, increments, increment_starts),
        error);
}

std::string AofManager::manifest_temp() const {
    return manifest_path_ + ".tmp." + std::to_string(::getpid()) + "." +
           std::to_string(rewrite_target_sequence_);
}

std::string AofManager::manifest_text(
    const std::string& base_name, uint64_t base_sequence, uint64_t base_epoch, uint64_t base_commit,
    uint64_t persisted_base_size, uint64_t persisted_rewrite_base_size,
    const std::vector<std::pair<uint64_t, std::string>>& increments,
    const std::vector<std::vector<uint32_t>>& increment_starts) const {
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
    return contents;
}

// Any thread: it uses nothing of the manager.
AofManager::ManifestWrite AofManager::write_manifest(const std::string& directory,
                                                     const std::string& path,
                                                     const std::string& temp,
                                                     const std::string& contents,
                                                     std::string& error) {
    // Opened before the rename: whatever fails up to there has changed nothing.
    const int directory_fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) {
        error = "could not open AOF directory for its manifest";
        return ManifestWrite::Unpublished;
    }
    const int manifest_fd = ::open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (manifest_fd < 0) {
        ::close(directory_fd);
        error = "could not create AOF manifest temporary file";
        return ManifestWrite::Unpublished;
    }
    lock_unfinished_file(manifest_fd);
    uint64_t offset = 0;
    bool ok = write_counted(manifest_fd, reinterpret_cast<const uint8_t*>(contents.data()),
                            contents.size(), offset) &&
              ::fsync(manifest_fd) == 0;
    if (::close(manifest_fd) != 0) ok = false;
    if (!ok || ::rename(temp.c_str(), path.c_str()) != 0) {
        (void)::unlink(temp.c_str());
        ::close(directory_fd);
        error = "could not persist AOF manifest";
        return ManifestWrite::Unpublished;
    }
    // This sync alone decides. A later sync could succeed without the entry: the kernel reports a
    // lost page once. Closing a directory cannot take back what was synced.
    const bool synced = ::fsync(directory_fd) == 0;
    const int code = errno;
    ::close(directory_fd);
    if (synced) return ManifestWrite::Durable;
    error = std::string("AOF manifest is in place but not durable (") + std::strerror(code) +
            "), keeping the files of the old and the new one";
    errno = code;
    return ManifestWrite::Uncertain;
}

bool AofManager::retired(const std::string& name) const {
    return std::find(rewrite_history_.begin(), rewrite_history_.end(), name) !=
           rewrite_history_.end();
}

void AofManager::retire(const std::string& name) {
    if (!name.empty() && !retired(name)) rewrite_history_.push_back(name);
}

// A SYNC STOPS NOBODY. All that a rewrite syncs goes through a filing: the sync thread does it
// (Syncer::call), in the epoll engine and in the other, while every worker goes on, the writer's too. It
// syncs files, then writes a manifest beside the old one, syncs it, gives it its name and syncs the
// directory, or removes files that no manifest names. It has a copy of everything it needs. The writer looks
// for `done` in its passes, and nobody else touches it.
struct AofManager::Filing {
    std::vector<int> files;  // its own descriptors
    std::string directory, path, temp, contents;
    std::vector<std::string> obsolete;
    std::atomic<bool> synced{false};  // `files` are on the device: said before the rest is done
    ManifestWrite written = ManifestWrite::Unpublished;
    std::string error;
    int code = 0;
    // Until the writer takes the descriptor this job alone owns the new name. It may outlive
    // the request (shutdown, CONFIG SET appendonly no), including while it is still in open().
    struct Increment {
        const std::string path;
        const int append;
        const std::array<uint8_t, kFileHeaderBytes> header;
        std::string previous;
        int fd = -1;
        uint64_t offset = 0;
        Increment(const std::string& name, int flags, uint32_t shards)
            : path(name), append(flags), header(file_header(shards)) {}
        Increment(const Increment&) = delete;
        ~Increment() {
            if (fd < 0) return;  // never created (in particular EEXIST), or handed over
            (void)::unlink(path.c_str());
            (void)::close(fd);
        }
        void make(std::string& error) {
            fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | append | O_CLOEXEC, 0600);
            if (fd < 0) {
                error = "could not create new AOF increment";
            } else if (!write_counted(fd, header.data(), header.size(), offset)) {
                error = "could not initialize new AOF increment";
            }
        }
        void prepare(std::string& error) {
            make(error);
            if (!error.empty()) return;
            if (::fdatasync(fd) != 0) {
                error = "could not sync new AOF increment";
                return;
            }
            // Leave little to sync after the cut. Open the old log separately: the kernel reports
            // a lost page once per open file description, and the writer must hear that itself.
            if (const int log = ::open(previous.c_str(), O_RDONLY | O_CLOEXEC); log >= 0) {
                (void)::fdatasync(log);
                (void)::close(log);
            }
        }
    };
    std::unique_ptr<Increment> increment;
    uint64_t removed = 0;
    std::atomic<bool> done{false};

    ~Filing() {
        for (int fd : files) (void)::close(fd);
    }
    bool add(int fd) {
        const int own = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (own >= 0) files.push_back(own);
        return own >= 0;
    }
    bool ended() const { return done.load(std::memory_order_acquire); }
    void work() {
        bool whole = true;
        for (size_t i = 0; i < files.size() && whole; ++i) whole = ::fdatasync(files[i]) == 0;
        if (!whole) code = errno;
        synced.store(whole, std::memory_order_release);
        if (whole && !contents.empty()) {
            written = write_manifest(directory, path, temp, contents, error);
            code = errno;
        }
        for (const std::string& name : obsolete)
            if (::unlink(name.c_str()) == 0 || errno == ENOENT) ++removed;
        const int directory_fd =
            obsolete.empty() ? -1 : ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd >= 0) {
            (void)::fsync(directory_fd);
            (void)::close(directory_fd);
        }
    }
    static int run(void* argument) {
        const std::unique_ptr<std::shared_ptr<Filing>> self(
            static_cast<std::shared_ptr<Filing>*>(argument));
        Filing& job = **self;
        if (job.increment)
            job.increment->prepare(job.error);
        else
            job.work();
        job.done.store(true, std::memory_order_release);
        return 0;
    }
    static void start(const std::shared_ptr<Filing>& filing, storage::Syncer::Lane lane) {
        auto* const argument = new std::shared_ptr<Filing>(filing);
        // Without a thread for it this worker waits for the device itself, and no other.
        if (!storage::Syncer::call(lane, &Filing::run, argument)) (void)run(argument);
    }
};

// The next increment, from the request of a rewrite until the log has turned to it.
//   1. prepare_next: the file and its header, synced. Everybody works.
//   2. rewrite_mark, all owners stopped: the old increment is written whole. The writer takes no more.
//   3. turn_pass, everybody works again: sync the old increment, the manifest that names both, its name.
//   4. enter_next: the writer goes on, in the new increment.
// A record goes into it only behind a durable manifest that names it. The owners' records wait in their
// channels from 2 to 4, under the rules of storage_io.h.
struct AofManager::NextFile {
    int fd = -1;
    uint64_t sequence = 0, offset = 0;  // offset: behind what is in it already
    std::string name, path;
    std::vector<std::pair<uint64_t, std::string>> increments;
    std::vector<std::vector<uint32_t>> starts;
    bool cut = false, naming = false,
         proven = false;  // behind 2; since the first pass of 3; its first sync
    int64_t began = 0;
    std::shared_ptr<Filing> filing;
    ~NextFile() {
        if (fd >= 0) (void)::close(fd);
    }
};

// The end of a rewrite: the manifest with the new base, then the files that it has replaced.
struct AofManager::Ending {
    uint64_t size = 0, baseline = 0;
    std::vector<std::pair<uint64_t, std::string>> active;
    std::vector<std::vector<uint32_t>> starts;
    bool named = false, fenced = false;  // fenced: a second failure of the log came before the end
    std::shared_ptr<Filing> filing;
};

std::unique_ptr<AofManager::NextFile> AofManager::next_;
std::unique_ptr<AofManager::Ending> AofManager::ending_;

// `synced`: a manifest will name the file at the cut, so its header has to be on the device by then.
AofManager::RewriteEnd AofManager::prepare_next(bool synced, std::string& error) {
    if (next_ && next_->sequence != rewrite_target_sequence_) drop_next();
    if (!next_) {
        auto next = std::make_unique<NextFile>();
        next->sequence = rewrite_target_sequence_;
        next->name = aof_segment_name(appendfilename_, next->sequence);
        next->path = directory_path_ + "/" + next->name;
        const int append = configured_ && engine_ == PersistIoEngine::Uring ? 0 : O_APPEND;
        auto filing = std::make_shared<Filing>();
        filing->increment = std::make_unique<Filing::Increment>(next->path, append, nshards_);
        next->filing = filing;
        next_ = std::move(next);
        if (synced) {
            filing->increment->previous = file_path_;
            Filing::start(filing, storage::Syncer::Lane::Create);
        } else {
            // A private increment gets its first sync with the base. The offline caller
            // also needs an immediate answer: it has no log writer to poll a filing.
            filing->increment->make(filing->error);
            filing->done.store(true, std::memory_order_release);
        }
    }
    if (next_->fd >= 0) return RewriteEnd::Done;  // the snapshot was busy
    // Even a replacement must pick up an ordinary request already in flight if the log failed.
    Filing& filing = *next_->filing;
    if (!filing.ended()) return RewriteEnd::Waiting;
    if (!filing.error.empty()) {
        error = filing.error;
        drop_next();
        return RewriteEnd::Failed;
    }
    next_->fd = std::exchange(filing.increment->fd, -1);
    next_->offset = filing.increment->offset;
    next_->filing.reset();
    return RewriteEnd::Done;
}

// No manifest names it. Before handover the filing removes its own file.
void AofManager::drop_next() {
    if (next_ && next_->fd >= 0) (void)::unlink(next_->path.c_str());
    next_.reset();
}

// The strict engine opens its order domain in the new file: `origin` is the first slot that the files
// before it do not have.
bool AofManager::open_next([[maybe_unused]] ThreadCtx& writer, [[maybe_unused]] Ring& ring,
                           [[maybe_unused]] uint64_t origin) {
#if TOMO_STRICT_BUILD
    return write_order_origin(writer, ring, next_->fd, origin, next_->offset);
#else
    return true;
#endif
}

bool AofManager::turning() const { return next_ && next_->cut; }
bool AofManager::turn_runnable() const {
    return !next_->naming ||
           (!fsync_inflight_ &&
            (next_->filing->ended() ||
             (!next_->proven && next_->filing->synced.load(std::memory_order_acquire))));
}
bool AofManager::writer_asks() const { return next_ && next_->filing; }
bool AofManager::filing_under_way() const {
    return next_ && next_->filing && !next_->filing->ended();
}

void AofManager::close_left() {
    if (left_fd_ >= 0) (void)::close(std::exchange(left_fd_, -1));
    left_syncs_ = 0;
}

// The log goes on in the next increment.
void AofManager::enter_next(bool replacing) {
    const std::unique_ptr<NextFile> next = std::move(next_);
    if (!unpublished_increment_ && !runtime_enabling_) {
        // Also preserve the old generation across a failed or uncertain replacement.
        retire(base_name_);
        for (const auto& increment : increments_) retire(increment.second);
    } else {
        // A live enable or a failed private rebuild keeps only one unpublished increment.
        // An uncertain manifest may also name it, in which case it is already retired. It can be as large
        // as all that was written since the enable, and the owners are stopped: the sync thread removes it.
        auto removal = std::make_shared<Filing>();
        removal->directory = directory_path_;
        for (const auto& increment : increments_)
            if (!retired(increment.second))
                removal->obsolete.push_back(directory_path_ + "/" + increment.second);
        if (!removal->obsolete.empty()) Filing::start(removal, storage::Syncer::Lane::Save);
    }
    increments_ = std::move(next->increments);
    increment_starts_ = std::move(next->starts);
    const int left = std::exchange(fd_, std::exchange(next->fd, -1));
    if (fsync_inflight_) {  // only behind the cut of a live enable: see left_fd_
        left_fd_ = left;
        left_syncs_ = fsync_inflight_;
    } else {
        (void)::close(left);
    }
    file_path_ = next->path;
    active_incr_sequence_ = next->sequence;
    file_offset_ = last_good_offset_ = next->offset;
    current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
    if (replacing) {
        begin_replacement();
        return;
    }
    // The increment before it is on the device, or in the base that a live enable is still making and
    // that it waits for (initial_rewrite_pending).
    prove_all();
}

// All that is written is on the device.
void AofManager::prove_all() {
    durable_sequence_.store(written_sequence_.load(std::memory_order_acquire),
                            std::memory_order_release);
    ChunkChan& writer = chunk_in_[writer_tid_];
    writer.unsynced = false;
    settle_to(writer.written_charge.load(std::memory_order_relaxed));
    writer.journal.prove(writer.journal.written.load(std::memory_order_relaxed));
    for (uint32_t tid = 0; tid < nthreads_; ++tid)
        chunk_in_[tid].owed.prove(chunk_in_[tid].owed.written.load(std::memory_order_relaxed));
}

// Step 3 and 4. Until the new manifest has its name nothing has changed: whatever fails, the log goes on in
// the old increment, and only the rewrite is over.
uint32_t AofManager::turn_pass(ThreadCtx& writer, Ring& ring) {
    NextFile& next = *next_;
    const auto give_up = [&](const char* error) {
        std::fprintf(stderr, "AOF rewrite error: %s\n", error);
        server_->snapshot().fail(chunk_in_[writer_tid_].rewrite_epoch, error);
    };
    if (!next.naming) {
        auto filing = std::make_shared<Filing>();
        if (!recording() || !filing->add(fd_) ||
            !open_next(writer, ring, written_sequence_.load(std::memory_order_acquire) + 1)) {
            drop_next();
            give_up("could not initialize new AOF increment");
            return 1;
        }
        next.increments = increments_;
        next.increments.emplace_back(next.sequence, next.name);
        next.starts = increment_starts_;
        next.starts.push_back(next_sequence_);
        filing->directory = directory_path_;
        filing->path = manifest_path_;
        filing->temp = manifest_path_ + ".tmp." + std::to_string(::getpid()) + "." +
                       std::to_string(next.sequence);
        filing->contents =
            manifest_text(base_name_, base_sequence_, base_epoch_, base_commit_, base_size(),
                          rewrite_base_size(), next.increments, next.starts);
        next.naming = true;
        next.began = monotonic_ms();
        next.filing = filing;
        // The log writes nothing until this has ended, and a sync that is under way need not end before.
        Filing::start(filing, storage::Syncer::Lane::LogWrite);
        return 1;
    }
    // A sync that was under way at the cut may be the one that hears of a lost page.
    if (fsync_inflight_) return 0;
    // Who waits for a record of the old increment need not wait for the manifest too.
    if (!next.proven && recording() && next.filing->synced.load(std::memory_order_acquire)) {
        next.proven = true;
        prove_all();
        wake_gate_waiters(writer, ring);
    }
    if (!next.filing->ended()) return 0;
    const std::shared_ptr<Filing> filing = next.filing;
    if (filing->written == ManifestWrite::Durable) {
        last_fsync_ms_ = next.began;
        ChunkChan& state = chunk_in_[writer_tid_];
        state.backlog = state.written_charge.load(std::memory_order_relaxed) +
                        (state.account ? state.account->used.load(std::memory_order_relaxed) : 0);
        state.backlog_end = monotonic_ms() + kEverysecMs;
        enter_next(false);
        wake_gate_waiters(writer, ring);
        return 1;
    }
    if (filing->written == ManifestWrite::Uncertain) {
        // A restart may follow either manifest. One more record in the old increment would
        // overlap the new one's start, one in the new increment could be missing.
        retire(next.name);
        next_.reset();
        fail_io(filing->error.c_str(), filing->code, last_good_offset_);
        give_up(filing->error.c_str());
    } else {
        drop_next();
        // The kernel reports a lost page once. No later sync can prove these bytes again.
        if (!filing->synced) fail_io("AOF data-sync failed", filing->code, last_good_offset_);
        give_up(filing->synced ? filing->error.c_str() : "could not sync old AOF increment");
    }
    wake_gate_waiters(writer, ring);
    return 1;
}

// For a stop and for CONFIG SET appendonly no: the writer has nothing else to do.
void AofManager::finish_turn(ThreadCtx& writer, Ring& ring) {
    while (turning()) {
        if (turn_pass(writer, ring)) continue;
        (void)service_ring(writer, ring, submit_writer_ring(ring));
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    drop_next();
}

// Somebody has asked for a rewrite, and it has not begun: a save, a client move, a shard on its way or a boundary has
// to end first, or the answer of the filing has just come.
bool AofManager::rewrite_waits(uint64_t now) const {
    const auto request = rewrite_requested_.load(std::memory_order_acquire);
    return request != RewriteRequest::None && recording() && !turning() && !rewrite_in_progress() &&
           (request == RewriteRequest::Manual ||
            next_rewrite_retry_ms_.load(std::memory_order_relaxed) <= static_cast<int64_t>(now));
}

bool AofManager::request_rewrite() {
    if (rewrite_in_progress()) return false;
    if (configured_ && !recording() &&
        !(failed() && writer_ready_.load(std::memory_order_acquire) && !ring_lost_))
        return false;
    if (server_ && server_->snapshot().in_progress()) {
        consecutive_rewrite_failures_.store(0, std::memory_order_relaxed);
        next_rewrite_retry_ms_.store(0, std::memory_order_relaxed);
    }
    // Repeated requests during BGSAVE coalesce and retain the scheduled reply.
    if (rewrite_requested_.exchange(RewriteRequest::Manual, std::memory_order_acq_rel) ==
        RewriteRequest::None)
        rewrite_requests_.fetch_add(1, std::memory_order_relaxed);
    if (configured_) ring_writer();
    return true;
}

// The elected worker looks at such a request once a second until the save under way is over.
void Server::schedule_bgsave() {
    live_save_armed_.fetch_or(kScheduledBgsave, std::memory_order_seq_cst);
    interrupt_parked(save_cron_tid_.load(std::memory_order_relaxed));
}

void Server::schedule_offline_rewrite() {
    live_save_armed_.fetch_or(kOfflineRewrite, std::memory_order_seq_cst);
    interrupt_parked(save_cron_tid_.load(std::memory_order_relaxed));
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
    if (configured_ || !server_) {
        error = "the log was switched on at the same time";
        return false;
    }
    bool expected = false;
    if (!rewrite_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        error = "another rewrite began at the same time";
        return false;
    }
    rewrite_requested_.store(RewriteRequest::None, std::memory_order_release);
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
    // An earlier attempt with an uncertain manifest left the files of its predecessor listed.
    rewrite_target_sequence_ = exists ? manifest.base_sequence + 1 : 1;
    if (exists) {
        retire(manifest.base_name);
        for (const auto& entry : manifest.increments) {
            retire(entry.second);
            rewrite_target_sequence_ = std::max(rewrite_target_sequence_, entry.first + 1);
        }
    }
    // Preserve unrelated files left by an unclean stop; only manifest-named
    // history is removed after the new recovery plan is durable.
    drop_next();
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
    if (prepare_next(false, error) != RewriteEnd::Done) return refuse();
    rewrite_completions_.fetch_add(1, std::memory_order_relaxed);
    const auto result =
        server_->snapshot().start(*server_, writer, ring, false, error, this,
                                  directory_path_.c_str(), rewrite_base_name_.c_str());
    if (result == SnapshotManager::StartResult::Busy) {
        drop_next();
        rewrite_in_progress_.store(false, std::memory_order_release);
        rewrite_completions_.fetch_sub(1, std::memory_order_relaxed);
        rewrite_requested_.store(RewriteRequest::Manual, std::memory_order_release);
        server_->schedule_offline_rewrite();
        return true;
    }
    if (result == SnapshotManager::StartResult::Failed) {
        rewrite_abort();
        return false;
    }
    return true;
}

void AofManager::maybe_schedule_auto_rewrite() {
    const uint64_t version = auto_rewrite_version_.load(std::memory_order_acquire);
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
    // Both limits must come from one CONFIG SET. Otherwise the next pass decides.
    std::atomic_thread_fence(std::memory_order_acquire);
    if ((version & 1) || auto_rewrite_version_.load(std::memory_order_relaxed) != version) return;
    RewriteRequest expected = RewriteRequest::None;
    if (!recording() || !rewrite_requested_.compare_exchange_strong(
                            expected, RewriteRequest::Automatic, std::memory_order_acq_rel))
        return;
    rewrite_requests_.fetch_add(1, std::memory_order_relaxed);
    auto_rewrite_triggers_.fetch_add(1, std::memory_order_relaxed);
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

void AofManager::maybe_start_rewrite(ThreadCtx& writer, Ring& ring, bool replacing) {
    const RewriteRequest request = rewrite_requested_.load(std::memory_order_acquire);
    // A client move past withdrawal, a claimed shard and a database boundary end by themselves.
    // The request waits.
    if (request == RewriteRequest::None || rewrite_in_progress() || turning() || !server_ ||
        server_->snapshot().in_progress() || server_->lb_stage() == LbStage::ClientMoving ||
        server_->handoff_claimed() || server_->boundary_dispatch_paused())
        return;
    if (request == RewriteRequest::Automatic &&
        monotonic_ms() < next_rewrite_retry_ms_.load(std::memory_order_relaxed))
        return;
    // The cut drains open groups itself, as for BGSAVE. Waiting here for
    // reply retirement can starve the first base and every WAITAOF behind it.
    rewrite_target_sequence_ = active_incr_sequence_ + 1;
    // A rotation whose directory sync failed may have published one more increment.
    // Either manifest may survive. Neither name is available for reuse.
    if (replacing) {
        while (retired(aof_segment_name(appendfilename_, rewrite_target_sequence_)))
            ++rewrite_target_sequence_;
    }
    // Ask the device before anybody is stopped. The request stands until it has answered.
    std::string error;
    const RewriteEnd prepared = prepare_next(!replacing && !runtime_enabling_, error);
    if (prepared == RewriteEnd::Waiting) return;
    bool expected = false;
    if (!rewrite_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    rewrite_requested_.store(RewriteRequest::None, std::memory_order_release);
    replacing_ = replacing;
    // Redis counts started rewrites, including attempts that later fail.
    rewrite_completions_.fetch_add(1, std::memory_order_relaxed);
    if (prepared == RewriteEnd::Failed) {
        rewrite_abort();
        std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
        return;
    }
    rewrite_base_name_ = aof_base_name(appendfilename_, rewrite_target_sequence_);
    maybe_pause_rewrite(AofRewriteDebugStage::BeforeMark);
    const SnapshotManager::StartResult result =
        server_->snapshot().start(*server_, writer, ring, false, error, this,
                                  directory_path_.c_str(), rewrite_base_name_.c_str());
    if (result == SnapshotManager::StartResult::Busy) {
        // A save or a placement change was faster. This was no attempt: keep the request.
        rewrite_completions_.fetch_sub(1, std::memory_order_relaxed);
        RewriteRequest none = RewriteRequest::None;
        replacing_ = false;
        rewrite_requested_.compare_exchange_strong(none, request, std::memory_order_acq_rel);
        rewrite_in_progress_.store(false, std::memory_order_release);
    } else if (result == SnapshotManager::StartResult::Failed) {
        rewrite_abort();
        if (!error.empty()) std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
    }
}

bool AofManager::rewrite_mark(ThreadCtx& writer, Ring& ring, uint64_t snapshot_epoch, int64_t,
                              std::string& error) {
    if (!rewrite_in_progress() || writer.id() != writer_tid_ || !server_ || !next_ || next_->cut ||
        (configured_ && fd_ < 0)) {
        error = "invalid AOF rewrite mark owner";
        return false;
    }
    if (!configured_) return true;  // without a log there is nothing to turn
    const bool replacing = replacing_;
    ChunkChan& state = chunk_in_[writer_tid_];
    if (replacing) {
        // Only a cut started on the closed log can replace it. Never upgrade an ordinary
        // rewrite that encountered a failure in flight: its owners did not reset their suffixes.
        if (!failed() || recording() || ring_lost_ || io_inflight_) {
            error = "AOF replacement is waiting for the failed writer";
            return false;
        }
        if (const auto* large = stream_owner_.large_token())
            failed_write_offset_ = std::min(failed_write_offset_, large->begin_offset());
        repair_if_idle();
        if (failed_write_offset_ != UINT64_MAX) {
            error = "could not remove unsafe AOF tail";
            return false;
        }
    } else {
        // The owners are frozen with everything posted. The increment may only be left behind whole:
        // a closed log or a missing record keeps it current and fails this rewrite.
        state.cutting = true;
        const bool whole = drain_prefix(writer, ring, true);
        state.cutting = false;
        if (!whole) {
            error = failed() ? "AOF is closed after a write error"
                             : "the AOF prefix did not complete at the rewrite mark";
            return false;
        }
    }
    state.rewrite_epoch = snapshot_epoch;
    state.rewrite_commit = server_->atomic_snapshot();
    if (!replacing && !runtime_enabling_) {
        next_->cut = true;  // the rest is behind the stop: turn_pass
        return true;
    }
    if (left_fd_ >= 0) {  // an earlier attempt of this enable, and its device still syncs
        error = "a sync of the increment before is under way";
        return false;
    }
    // No manifest names it before the base has its name. So it may take records at once.
    if (!open_next(
            writer, ring,
            (replacing ? posted_sequence() : written_sequence_.load(std::memory_order_acquire)) +
                1)) {
        error = "could not initialize new AOF increment";
        return false;
    }
    next_->increments = {{next_->sequence, next_->name}};
    next_->starts = {replacing ? std::vector<uint32_t>(nshards_, 0) : next_sequence_};
    last_fsync_ms_ = monotonic_ms();
    enter_next(replacing);
    wake_gate_waiters(writer, ring);
    return true;
}

AofManager::RewriteEnd AofManager::rewrite_complete(const std::string& base_path,
                                                    uint64_t snapshot_epoch) {
    const bool offline = !configured_;
    if (!rewrite_in_progress() ||
        (offline ? (!next_ && !ending_) || snapshot_epoch != server_->snapshot().epoch()
                 : snapshot_epoch != chunk_in_[writer_tid_].rewrite_epoch))
        return RewriteEnd::Failed;
    if (!ending_) {
        if (turning()) return RewriteEnd::Waiting;
        if (!offline && active_incr_sequence_ != rewrite_target_sequence_)
            return RewriteEnd::Failed;  // no turn
        struct stat base_stat {};
        if (::stat(base_path.c_str(), &base_stat) != 0 || base_stat.st_size < 0) {
            std::fprintf(stderr, "AOF rewrite error: could not stat new base\n");
            return RewriteEnd::Failed;
        }
        auto ending = std::make_unique<Ending>();
        ending->size = static_cast<uint64_t>(base_stat.st_size);
        ending->baseline = ending->size + (offline ? next_->offset : file_offset_);
        ending->active = {
            {rewrite_target_sequence_, offline ? next_->name : increments_.back().second}};
        ending->starts = {offline ? std::vector<uint32_t>(nshards_, 0) : increment_starts_.back()};
        maybe_pause_rewrite(AofRewriteDebugStage::BeforeManifest);
        if (replacing_ && !recording()) return RewriteEnd::Failed;
        ending->filing = std::make_shared<Filing>();
        Filing& filing = *ending->filing;
        // An increment that no manifest names yet is not on the device before this one does.
        if ((offline || unpublished_increment_ || runtime_enabling_) &&
            !filing.add(offline ? next_->fd : fd_))
            return RewriteEnd::Failed;
        filing.directory = directory_path_;
        filing.path = manifest_path_;
        filing.temp = manifest_temp();
        filing.contents = manifest_text(
            rewrite_base_name_, rewrite_target_sequence_, snapshot_epoch,
            offline ? server_->snapshot().cut_ticket() : chunk_in_[writer_tid_].rewrite_commit,
            ending->size, ending->baseline, ending->active, ending->starts);
        ending_ = std::move(ending);
        // Beside the log's own syncs, not before them.
        Filing::start(ending_->filing, storage::Syncer::Lane::Save);
        return RewriteEnd::Waiting;
    }
    if (!ending_->filing->ended()) return RewriteEnd::Waiting;
    if (!ending_->named) {
        const Filing& filing = *ending_->filing;
        if (filing.written != ManifestWrite::Durable) {
            std::fprintf(stderr, "AOF rewrite error: %s\n",
                         filing.synced ? filing.error.c_str() : "could not sync new AOF increment");
            if (filing.written == ManifestWrite::Uncertain) {
                // Either manifest could survive. A replacement remains fenced, an ordinary
                // rewrite can keep using the increment shared by both manifests.
                unpublished_increment_ = false;
                retire(rewrite_base_name_);
                retire(ending_->active.front().second);
                rewrite_base_name_.clear();  // nothing left for rewrite_abort to remove
                if (offline) next_.reset();
            }
            ending_.reset();
            return RewriteEnd::Failed;
        }
        // From here on the new generation is the log. Only its files count, and nobody waits for the old
        // ones to go: that takes the device as long as they are large.
        unpublished_increment_ = false;
        ending_->named = true;
        maybe_pause_rewrite(AofRewriteDebugStage::AfterManifest);
        auto removal = std::make_shared<Filing>();
        removal->directory = directory_path_;
        for (const std::string& name : rewrite_history_)
            if (name != rewrite_base_name_ && name != ending_->active.front().second)
                removal->obsolete.push_back(directory_path_ + "/" + name);
        rewrite_history_.clear();
        base_size_.store(ending_->size, std::memory_order_relaxed);
        rewrite_base_size_.store(ending_->baseline, std::memory_order_relaxed);
        consecutive_rewrite_failures_.store(0, std::memory_order_relaxed);
        next_rewrite_retry_ms_.store(0, std::memory_order_relaxed);
        backoff_reported_ = false;
        std::string base =
            std::exchange(rewrite_base_name_, {});  // no longer rewrite_abort's to remove
        if (offline) {
            next_.reset();
            current_size_.store(ending_->baseline, std::memory_order_relaxed);
        } else {
            base_name_ = std::move(base);
            base_sequence_ = rewrite_target_sequence_;
            base_epoch_ = snapshot_epoch;
            base_commit_ = chunk_in_[writer_tid_].rewrite_commit;
            increments_ = std::move(ending_->active);
            increment_starts_ = std::move(ending_->starts);
            // The durable cut owns these files even if a new producer failure won publication.
            ending_->fenced = replacing_ && !finish_replacement();
            if (!ending_->fenced) {
                replacing_ = false;
                runtime_enabling_.store(false);
            }
            // Replies and WAITAOF that waited for the initial rewrite. At a stop the writer has gone already.
            if (Ring* const ring = writer_ring_.load(std::memory_order_relaxed))
                wake_gate_waiters(server_->thread(writer_tid_), *ring);
        }
        ending_->filing = removal;
        Filing::start(removal, storage::Syncer::Lane::Save);
        return RewriteEnd::Waiting;
    }

    const std::unique_ptr<Ending> ending = std::move(ending_);
    history_unlinks_.fetch_add(ending->filing->removed, std::memory_order_relaxed);
    if (ending->fenced) return RewriteEnd::Failed;
    last_rewrite_ok_.store(true, std::memory_order_relaxed);
    if (!offline) {
        struct stat increment_stat {};
        const uint64_t increment_size =
            ::fstat(fd_, &increment_stat) == 0 && increment_stat.st_size >= 0
                ? static_cast<uint64_t>(increment_stat.st_size)
                : file_offset_;
        current_size_.store(ending->size + increment_size, std::memory_order_relaxed);
    }
    rewrite_in_progress_.store(false, std::memory_order_release);
    return RewriteEnd::Done;
}

void AofManager::rewrite_abort() {
    if (!rewrite_in_progress_.exchange(false, std::memory_order_acq_rel)) return;
    // The save asks until the ending is over (SnapshotManager::worker_shutdown too). Should it not, the
    // manifest under way may name the base: wait for it, and leave the files that it names.
    if (ending_) {
        while (!ending_->filing->ended())
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        if (!ending_->named && ending_->filing->written != ManifestWrite::Unpublished) {
            retire(std::exchange(rewrite_base_name_, {}));
            retire(ending_->active.front().second);
            if (!configured_) next_.reset();
        }
        ending_.reset();
    }
    // Behind the cut the log turns all the same: both files are its own then.
    if (!turning()) drop_next();
    // A finished base that no manifest names. One that a surviving manifest may name is retired.
    if (!rewrite_base_name_.empty())
        (void)::unlink((directory_path_ + "/" + rewrite_base_name_).c_str());
    rewrite_base_name_.clear();
    if (configured_) {
        chunk_in_[writer_tid_].rewrite_epoch = 0;
        chunk_in_[writer_tid_].rewrite_commit = 0;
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
        std::fprintf(stderr,
                     "AOF rewrite failed %u times in a row (%s). The next automatic attempt is due "
                     "in %u min, BGREWRITEAOF does not wait.\n",
                     failures, server_->snapshot().failure_reason().c_str(), minutes);
    } else if (replacing_) {
        next_rewrite_retry_ms_.store(monotonic_ms() + kEverysecMs, std::memory_order_relaxed);
    }
    if (replacing_) {
        replacing_ = false;
        recording_.store(false, std::memory_order_release);
    }
    // A failed log requests its replacement at the retry deadline. The failed rewrite
    // itself is over, even when the old and new manifests must both be retained.
    if (runtime_enabling_) {
        RewriteRequest none = RewriteRequest::None;
        rewrite_requested_.compare_exchange_strong(none, RewriteRequest::Automatic,
                                                   std::memory_order_acq_rel);
    }
}

// Back to the state of a server without AOF. Every worker is parked in the CONFIG rendezvous, but
// the monitor can still sample the initial rewrite hold. Empty the manager in place so its
// atomics stay alive. Settings, rewrite history counters and the
// sequence frontiers outlive a disable; everything one enabled period owned goes.
void AofManager::runtime_reset() {
    if (io_inflight_) std::abort();  // disable waits for its requests, a lost ring fences them off
    next_.reset();
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    close_left();
    configured_ = routing_upgrade_ = runtime_enabling_ = false;
    recording_.store(false);
    writer_ready_.store(false);
    writer_ring_.store(nullptr);
    writer_tid_ = UINT32_MAX;
    discard_chunks();
    chunk_in_.reset();
    for (uint32_t word = 0; word < NotifyMask::kWords; ++word) {
        (void)chunk_notify_.take(word);
        (void)gate_waiters_.take(word);
    }
    nthreads_ = nshards_ = writer_cursor_ = 0;

    replacing_ = false;
    recovery_.cut = 0;
    recovery_.refused = 0;
    unpublished_increment_ = false;
    failed_.store(false);
    last_write_errno_.store(0);
    failed_generation_.store(0);
    failed_offset_.store(UINT64_MAX);
    secondary_failures_.store(0);
    failed_write_offset_ = UINT64_MAX;
    ring_lost_ = false;

    for (std::atomic<uint64_t>* counter :
         {&pending_chunks_, &records_written_, &replayed_records_, &groups_committed_,
          &groups_skipped_, &current_size_, &fsyncs_, &send_gate_waits_, &control_defers_,
          &base_size_, &rewrite_base_size_, &rewrite_requests_, &history_unlinks_,
          &auto_rewrite_triggers_, &auto_rewrite_backoff_skips_, &debug_stop_after_fragments_})
        counter->store(0);
    rewrite_requested_.store(RewriteRequest::None);
    rewrite_in_progress_.store(false);
    next_rewrite_retry_ms_.store(0);
    debug_rewrite_pause_.store(AofRewriteDebugStage::None);

    file_offset_ = last_good_offset_ = 0;
    if (const LargeStreamToken* large = stream_owner_.large_token())
        stream_owner_.finish_large(*large);
    fsync_inflight_ = 0;
    everysec_fsync_inflight_ = short_sync_needed_ = backoff_reported_ = false;
    last_fsync_ms_ = 0;
    base_sequence_ = base_epoch_ = base_commit_ = rewrite_target_sequence_ = 0;
    active_incr_sequence_ = 1;
    const auto release = [](auto& owned) { std::decay_t<decltype(owned)>().swap(owned); };
    release(directory_path_);
    release(appendfilename_);
    release(manifest_path_);
    release(file_path_);
    release(last_error_);
    release(next_sequence_);
    release(written_out_of_order_);
    release(writes_);
    revisit_markers();
    release(pending_commits_);
    release(base_name_);
    release(rewrite_base_name_);
    release(increments_);
    release(increment_starts_);
    release(rewrite_history_);
    // Replies may still carry targets of the closed period. A disable has written and synced every
    // posted sequence, a failed enable has posted none: nothing may wait for them again.
    const uint64_t posted = posted_sequence();
    written_sequence_.store(posted);
    durable_sequence_.store(posted);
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
    (void)service_ring(writer, ring, submit_writer_ring(ring));
    chunk_in_[writer.id()].sealing_on_writer = false;
}

bool AofManager::runtime_disable(ThreadCtx& writer, Ring& ring, std::string& error) {
    if (writer_is(writer.id())) finish_turn(writer, ring);
    if (!writer_is(writer.id()) || pending_chunks() || stream_owner_.large_token()) {
        error = "AOF producers have not drained";
        return false;
    }
    while (io_inflight_) {
        const int entered =
            ring.submit_and_wait_ns(1, pump_wait_ns(server_), -1, Ring::EnterFailure::WriterFence);
        if (!service_ring(writer, ring, entered)) {
            error = "AOF ring entry failed";
            return false;
        }
    }
    // The last everysec completion can arrive after the rendezvous checked failed().
    // A later successful control sync cannot prove bytes the kernel already reported lost.
    if (failed()) {
        error = "AOF producers could not drain";
        return false;
    }
    const bool synced = engine_ == PersistIoEngine::Normal ? ::fsync(fd_) == 0
                                                           : wait_control_sync(writer, ring, fd_);
    if (!synced) {
        // The kernel reports a lost page once: this increment can never be proved durable again.
        fail_io("AOF fsync failed", errno, last_good_offset_);
        error = "AOF fsync failed";
        return false;
    }
    durable_sequence_.store(written_sequence_.load(std::memory_order_acquire),
                            std::memory_order_release);
    ::close(fd_);
    fd_ = -1;
    // Turned off again before the initial rewrite: no manifest names the staged increment.
    if (runtime_enabling_ && !retired(increments_.back().second))
        (void)::unlink(file_path_.c_str());
    recording_.store(false, std::memory_order_release);
    configured_ = false;
    return true;
}

void AofManager::append_function_journal(Slice payload) {
    if (!recording()) return;
    auto chunk = std::make_unique<AofChunk>();
    if (!fund(*chunk, kChunkBase + kRecordHeaderBytes + payload.n + sizeof(uint64_t))) return;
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
        if (!recording()) return;  // crossed a failure while waiting for the journal
        ChunkChan& writer = chunk_in_[writer_tid_];
        chunk->producer = kJournal;
        chunk->place = ++writer.journal_place;
        if (fsync_policy() != AppendFsyncPolicy::Always)
            writer.journal.note(now_ns(), chunk->place, kAofOwedNs);
        writer.function_journal.push_back(std::move(chunk));
        writer.function_journal.back()->post_sequence = sequence =
            posted_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
#if TOMO_STRICT_BUILD
        // strict13aof: the FUNCTION record's slot, also in its expire field (1.1.7 ignores it).
        AofChunk& journal = *writer.function_journal.back();
        journal.slots.push_back(sequence);
        snapshot_put_u64(journal.bytes.data() + 24, sequence);
#endif
        pending_chunks_.fetch_add(1, std::memory_order_release);
    }
    share_cover(sequence);  // a call on any worker can show the library
    if (Client* client = command_local_client())
        note_client_sequence(nullptr, client->id(), sequence);
    ThreadCtx* producer = command_local_thread();
    Ring* target = writer_ring_.load(std::memory_order_acquire);
    if (producer && producer->ring()) send_wake(*producer->ring(), producer->sig(), target);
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
    // A long record is posted as one unit, its first frame with the others behind it (`next`).
    // Every frame has a place of its own in the posted order.
    if (!chunk->post_sequence) {
        uint64_t cover = 0;
        bool everywhere = false;
        for (AofChunk* frame = chunk.get(); frame; frame = frame->next.get()) {
            everywhere |= frame->shown_everywhere;
#if TOMO_STRICT_BUILD
            // strict13aof: the chunk's slots were reserved when its records were staged (or its
            // GCMT was reserved); posting draws nothing. post_sequence only marks the receipts as
            // noted.
            uint64_t last = 0;
            for (uint64_t slot : frame->slots) last = std::max(last, slot);
            frame->post_sequence = last ? last : UINT64_MAX;
            for (uint64_t id : frame->receipt_clients) note_client_sequence(frame, id, last);
            cover = std::max({cover, last, frame->group ? frame->group->slot : 0});
#else
            frame->post_sequence = posted_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
            for (uint64_t id : frame->receipt_clients)
                note_client_sequence(frame, id, frame->post_sequence);
            // A fragment is posted after its group's marker had its place (aof_commit_group), and
            // the frontier has no gaps: whoever waits for the fragment waits for the marker too.
            cover = frame->post_sequence;
#endif
        }
        // A marker alone shows nothing. The participants' fragments stand for the group.
        std::atomic<uint64_t>& mine = chunk_in_[producer].cover;
        if (!chunk->group_commit && cover > mine.load(std::memory_order_relaxed))
            mine.store(cover, std::memory_order_relaxed);
        if (everywhere) share_cover(cover);
    }
    AofChunk* raw = chunk.get();
    const uint64_t since = chunk->since;
    const bool marker = chunk->group_commit;
    ChunkChan& channel = chunk_in_[producer];
    // A mask-independent drain may observe the tail immediately. Transfer
    // ownership and charge pending before the release that publishes it.
    // Refused: the owner has left its word, and the writer wakes it (drain_producer).
    if (!channel.offer(raw, signals, chunk_in_[writer_tid_].window.posting, [&] {
            // The bytes are immutable here. Pay the linear checksum once, on
            // the producer, after the offer succeeds and before publication.
            uint64_t frames = 0;
            for (AofChunk* frame = raw; frame; frame = frame->next.get(), ++frames)
                if (!frame->group_commit)
                    frame->payload_checksum =
                        snapshot_checksum(frame->bytes.data(), frame->bytes.size());
            chunk.release();
            pending_chunks_.fetch_add(frames, std::memory_order_release);
        })) {
        if (!since) chunk->since = now_ns();
        return false;
    }
    // Under always a reply waits for its sync, and no owner for the age of a record.
    if (!marker && fsync_policy() != AppendFsyncPolicy::Always)
        channel.owed.note(since ? since : channel.posted_time, channel.posted_place(), kAofOwedNs);
    if (chunk_notify_.publish(producer)) {
        Ring* target = writer_ring_.load(std::memory_order_acquire);
        chunk_in_[producer].wake_edge(producer_ring, signals, target);
    }
    return true;
}

bool AofManager::attach_receipt(AofChunk& chunk, uint64_t client_id) {
    if (!client_id || (!chunk.receipt_clients.empty() && chunk.receipt_clients.back() == client_id))
        return true;
    ChunkChan& home = receipts_of(&chunk, client_id);
    std::lock_guard<std::mutex> lock(home.receipt_mu);
    auto& table = home.client_sequences;
    try {
        // About to grow: first let go of what says nothing any more.
        if (table.size() >= table.max_load_factor() * table.bucket_count()) {
            const uint64_t durable = durable_sequence_.load(std::memory_order_acquire);
            const bool none = fsync_policy() == AppendFsyncPolicy::No;
            std::erase_if(table, [&](const auto& entry) {
                if (entry.second.buffered || (!none && entry.second.sequence > durable))
                    return false;
                home.receipt_floor = std::max(home.receipt_floor, entry.second.sequence);
                return true;
            });
        }
        auto& receipt = table[client_id];
        chunk.receipt_clients.push_back(client_id);
        ++receipt.buffered;
        return true;
    } catch (const std::bad_alloc&) {
        fail("out of memory retaining AOF connection receipt");
        return false;
    }
}

// A frame with a record of this connection has its place in the log, or a FUNCTION record has (no frame).
void AofManager::note_client_sequence(const AofChunk* chunk, uint64_t client_id,
                                      uint64_t sequence) {
    if (!client_id) return;
    ChunkChan& home = receipts_of(chunk, client_id);
    std::lock_guard<std::mutex> lock(home.receipt_mu);
    try {
        auto& receipt = home.client_sequences[client_id];
        receipt.sequence = std::max(receipt.sequence, sequence);
        if (chunk) {
            if (!receipt.buffered) std::abort();
            --receipt.buffered;
        }
    } catch (const std::bad_alloc&) {
        fail("out of memory retaining AOF connection sequence");
    }
}

bool AofManager::local_ack(uint64_t client_id) const {
    // A client that wrote nothing since a live enable has no receipt, and its older writes are
    // only in the base that is still being written.
    if (!configured_ || !chunk_in_ || failed() || initial_rewrite_pending()) return false;
    const uint64_t durable = durable_sequence_.load(std::memory_order_acquire);
    for (uint32_t tid = 0; tid < nthreads_; ++tid) {
        ChunkChan& home = chunk_in_[tid];
        std::lock_guard<std::mutex> lock(home.receipt_mu);
        const auto found = home.client_sequences.find(client_id);
        if (found == home.client_sequences.end()
                ? durable < home.receipt_floor
                : found->second.buffered || durable < found->second.sequence)
            return false;
    }
    return true;
}

bool AofManager::await_local_ack(uint64_t client_id, uint32_t io) {
    // Nothing will be synced any more on a closed log: answer now, with a count of zero.
    if (!configured_ || local_ack(client_id) || failed()) return true;
    // It began to wait under another policy. No sync would come any more.
    if (fsync_policy() == AppendFsyncPolicy::No) owe_sync(posted_sequence());
    register_send_gate_wait(io);
    // The frontier may have passed before the writer could see the registration.
    return local_ack(client_id);
}

bool AofManager::holding_replies() const {
    return initial_rewrite_pending() && fsync_policy() == AppendFsyncPolicy::Always;
}

// A receipt is covered by its own frontier only. A closed log covers nothing more, and a policy
// that was relaxed since does not relax what was promised.
bool AofManager::reached(const Frontier& target) const {
    const std::atomic<uint64_t>& frontier = target.durable ? durable_sequence_ : written_sequence_;
    return frontier.load(std::memory_order_acquire) >= target.sequence;
}

void AofManager::owe_sync(uint64_t sequence) {
    uint64_t owed = owed_sync_.load(std::memory_order_relaxed);
    while (owed < sequence)
        if (owed_sync_.compare_exchange_weak(owed, sequence, std::memory_order_seq_cst,
                                             std::memory_order_relaxed)) {
            // The writer looks at it before it sleeps (writer_runnable), and nothing else may bring it back.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (server_ && writer_tid_ < nthreads_) server_->interrupt_parked(writer_tid_);
            return;
        }
}

void AofManager::set_fsync_policy(AppendFsyncPolicy policy) {
    const AppendFsyncPolicy before = fsync_policy_.exchange(policy, std::memory_order_acq_rel);
    if (before == AppendFsyncPolicy::Always && policy != before) owe_sync(posted_sequence());
}

const char* AofManager::fsync_policy_conflict(AppendFsyncPolicy policy) const {
    const bool always = policy == AppendFsyncPolicy::Always;
    if (!configured_ || always == (fsync_policy() == AppendFsyncPolicy::Always)) return nullptr;
    // Under always a closed log ends the process, see fail(). Not for an error of long ago.
    if (failed()) return always ? "the AOF is closed after a write error" : nullptr;
    // Replies are held until the rewrite is complete, or start to be: see holding_replies.
    if (initial_rewrite_pending()) return "the initial AOF rewrite is not complete";
    return nullptr;
}

void AofManager::register_send_gate_wait(uint32_t tid) {
    if (tid >= nthreads_) return;
    if (gate_waiters_.publish(tid)) send_gate_waits_.fetch_add(1, std::memory_order_relaxed);
    // Pairs with wake_gate_waiters: the caller rechecks the frontier after this returns.
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

bool AofManager::mark_post_written(uint64_t sequence) {
    if (!sequence) return false;
    uint64_t frontier = written_sequence_.load(std::memory_order_relaxed);
    if (sequence <= frontier) return false;
    if (sequence != frontier + 1) {
        try {
            return written_out_of_order_.insert(sequence, frontier);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    frontier = sequence;
    while (written_out_of_order_.erase(frontier + 1)) frontier++;
    written_sequence_.store(frontier, std::memory_order_release);
    return true;
}
#if TOMO_STRICT_BUILD
bool AofManager::mark_slots_written(const AofChunk& chunk) {
    for (uint64_t slot : chunk.slots)
        if (!mark_post_written(slot)) return false;
    return true;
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

void AofManager::wake_gate_waiters(ThreadCtx& writer, Ring& ring) {
    if (!server_) return;
    // The frontier store before the waiter read: either this sees the registration, or the
    // waiter's recheck sees the frontier.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (uint32_t word = 0; word < NotifyMask::kWords; word++) {
        uint64_t bits = gate_waiters_.take(word);
        while (bits) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
            bits &= bits - 1;
            const uint32_t tid = word * 64 + bit;
            // The owner's bell, and not a bare message: this thread can wait for the log too, and
            // the replies that it holds are then looked at once more before it sleeps.
            if (tid < nthreads_) (void)server_->thread(tid).raise<Door::Owner>(writer);
        }
    }
    // And the IOs whose groups wait for the log (bars_groups).
    server_->atomic_credit_doorbell(writer.id(), &ring);
    // On a closed log no room will come. Who waits for it must hear that too.
    if (!recording())
        for (uint32_t producer = 0; producer < nthreads_; ++producer)
            if (chunk_in_[producer].claim_waiter())
                storage::wake_producer(server_, producer, writer_tid_, ring);
}

// Give back frames staged for a write the kernel never saw. The physical position goes back with
// them, to the start of the record they continue.
void AofManager::drop_staged_write(const char* message, int error) {
    std::unique_ptr<AofIoRequest> staged(std::exchange(current_uring_write_, nullptr));
    pending_chunks_.fetch_sub(staged->chunks.size(), std::memory_order_release);
    file_offset_ = staged->offset;
    last_good_offset_ = staged->safe_offset;
    frame_failed(message, error, staged->safe_offset);
}

// A short syscall can cross a number of complete frames. Keep exactly
// the prefix the old frame-at-a-time writer could have acknowledged, and
// cut a partial large record back to its begin, even across batches.
bool AofManager::write_batch_normal(AofIoRequest& request) {
    const int fd = request.fd;
    size_t completed = 0;
    while (request.vector_count) {
        auto* vec = request.batch_vectors.data() + request.vector_index;
        const ssize_t n = ::writev(fd, vec, request.vector_count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            const int error = n ? errno : EIO;
            uint64_t at = request.offset, safe = request.safe_offset;
            bool large = at != safe;
            size_t whole = 0;
            for (const auto& chunk : request.chunks) {
                const size_t bytes = kFrameHeaderBytes + chunk->bytes.size();
                if (completed < bytes) break;
                completed -= bytes;
                at += bytes;
                if (chunk->flags & AofFrameLargeBegin) large = true;
                if (chunk->flags & AofFrameLargeEnd) large = false;
                if (!large) safe = at;
                ++whole;
            }
            const bool control = request.chunks[whole]->group_commit;
            pending_chunks_.fetch_sub(request.chunks.size() - whole, std::memory_order_release);
            request.chunks.resize(whole);
            request.written = request.settled = true;
            credit_written_prefix();
            frame_failed(control ? "AOF GCMT write failed" : "AOF frame ordering or write failed",
                         error, safe);
            return false;
        }
        completed += n;
        consume_aof_iovecs(request, n);
    }
    request.written = request.settled = true;
    credit_written_prefix();
    return true;
}

// When everysec wants its next sync. Behind a turn of the log to its next increment, what was staged
// meanwhile is written first: a sync in the middle of that would leave the rest for another second. It gets
// a second at most, since a frame can wait for the decision of somebody else.
int64_t AofManager::sync_due() const {
    const ChunkChan& writer = chunk_in_[writer_tid_];
    const int64_t due = last_fsync_ms_ + kEverysecMs;
    return writer.written_charge.load(std::memory_order_relaxed) < writer.backlog
               ? std::max(due, writer.backlog_end)
               : due;
}

uint32_t AofManager::maybe_sync(ThreadCtx& writer, Ring& ring, io_uring_sqe* last_write) {
    const AppendFsyncPolicy policy = fsync_policy();
    AofIoRequest* write = current_uring_write_;
    // An allocation failure on the very first frame can leave only the
    // request shell. No ordinal, SQE or credit belongs to that shell.
    if (write && write->chunks.empty()) {
        delete std::exchange(current_uring_write_, nullptr);
        return 0;
    }
    auto& state = chunk_in_[writer_tid_];
    struct Return {
        storage::LogWindow& window;
        storage::Ticket ticket{};
        ~Return() {
            if (ticket.bytes) window.complete(ticket, now_ns(), true);
        }
    } normal{state.window};
    bool serial = false;
    if (write) {
        try {
            write->batch_vectors.reserve(write->chunks.size() * 2);
            for (size_t index = 0; index < write->chunks.size(); index++) {
                write->batch_vectors.push_back(
                    {write->frame_headers[index].data(), kFrameHeaderBytes});
                AofChunk& chunk = *write->chunks[index];
                write->batch_vectors.push_back({chunk.bytes.data(), chunk.bytes.size()});
            }
            writes_.push_back(write);
        } catch (const std::bad_alloc&) {
            drop_staged_write("out of memory submitting AOF write batch", ENOMEM);
            return 0;
        }
        write->vector_count = static_cast<uint32_t>(write->batch_vectors.size());
        if (engine_ == PersistIoEngine::Normal) {
            current_uring_write_ = nullptr;
            write->ticket = state.window.launch(write->remaining, write->charged, now_ns(), 1);
            // Behind a slow device another thread writes, and this worker goes on: one write at a time,
            // so that they reach the file in order (writer_pass). Its completion is one of a ring.
            if (state.window.slow() && write->remaining <= INT_MAX &&
                storage::Syncer::submit(storage::Syncer::Lane::LogWrite, ring,
                                        ur_tag(UrKind::AofIo, write), &write_aof_batch, write)) {
                io_inflight_++;
            } else {
                normal.ticket = std::exchange(write->ticket, {});
                state.window.looked.store(UINT64_MAX, std::memory_order_release);
                if (!write_batch_normal(*write)) {
                    state.window.complete(std::exchange(normal.ticket, {}), now_ns(), false);
                    return 0;
                }
            }
            write = nullptr;
        } else {
            const auto space = storage::RingSpace::measure(ring);
            serial = !space.ready(ring, 2);
            last_write = queue_aof_write(ring, *write);
            if (!last_write) {
                writes_.pop_back();
                drop_staged_write("AOF frame ordering or write failed", EIO);
                return 0;
            }
            write->ticket =
                state.window.launch(write->remaining, write->charged, now_ns(),
                                    std::min(std::max(1u, state.limits.depth), space.chains()));
            io_inflight_++;
            current_uring_write_ = nullptr;
        }
    }
    if (serial || state.cutting) return 0;  // sync the completed prefix on the next turn
    const bool always_batch = policy == AppendFsyncPolicy::Always && write;
    const uint64_t target = written_sequence_.load(std::memory_order_acquire);
    const uint64_t durable = durable_sequence_.load(std::memory_order_acquire);
    // A receipt given under always is owed its sync also after the policy was relaxed.
    const bool owed = policy != AppendFsyncPolicy::Always && !fsync_inflight_ &&
                      owed_sync_.load(std::memory_order_acquire) > durable;
    if ((policy == AppendFsyncPolicy::No && !owed) || fd_ < 0) return 0;
    // A frame can be in the file behind a gap in the posted order, which a group leaves until its marker
    // is written. Its second has begun all the same.
    if (target <= durable && !write && (policy == AppendFsyncPolicy::Always || !state.unsynced))
        return 0;
    const int64_t now = monotonic_ms();
    if (policy == AppendFsyncPolicy::Everysec && !owed && now < sync_due()) return 0;

    if (engine_ == PersistIoEngine::Normal) {
        // One at a time: what is written meanwhile goes with the next.
        if (fsync_inflight_) return 0;
        if (auto request = std::unique_ptr<AofIoRequest>(new (std::nothrow) AofIoRequest())) {
            request->role = AofIoSync;
            request->fd = fd_;
            cut_sync(*request);
            request->everysec = policy == AppendFsyncPolicy::Everysec;
            if (storage::Syncer::submit(storage::Syncer::Lane::Log, ring,
                                        ur_tag(UrKind::AofIo, request.get()), fd_, true)) {
                if (request->everysec) everysec_fsync_inflight_ = true;
                (void)request.release();
                io_inflight_++;
                fsync_inflight_++;
                last_fsync_ms_ = now;
                return 1;
            }
            if (request->places) state.proving = false;  // it never began
        }
        // Without a thread for it the worker waits for the device itself.
        AofIoRequest own;
        cut_sync(own);
        const SnapshotManager::DeviceCall call(server_->snapshot());
        if (::fdatasync(fd_) != 0) {
            const int error = errno;
            if (normal.ticket.bytes)
                state.window.complete(std::exchange(normal.ticket, {}), now_ns(), false);
            fail_io("AOF data-sync failed", error, last_good_offset_);
            wake_gate_waiters(writer, ring);
            return 1;
        }
        prove_sync(own);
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
    if (write)
        request->sync_target =
            target;  // for now: it begins when its write has ended (on_io_complete)
    else
        cut_sync(*request);
    request->everysec = policy == AppendFsyncPolicy::Everysec;
    if (last_write) last_write->flags |= IOSQE_IO_LINK;
    io_uring_sqe* sqe = queue_aof_sync(ring, *request, true);
    if (!sqe) {
        if (last_write) last_write->flags &= ~IOSQE_IO_LINK;
        delete request;
        fail("AOF data-sync submission failed");
        return 0;
    }
    if (write) {
        write->batch_sync = request;
        request->linked_write = write;
    } else {
        short_sync_needed_ = false;
    }
    io_inflight_++;
    fsync_inflight_++;
    if (request->everysec) everysec_fsync_inflight_ = true;
    last_fsync_ms_ = now;
    return 1;
}

// What a sync proves is what was in the file when it began: a position of the whole log, and for the age
// of their records a place in the channel of each owner. Under always nobody asks for an age. The next
// sync of another policy proves those places, `unsynced` stands until then. One at a time does it, also
// when the policy changes with several under way.
void AofManager::cut_sync(AofIoRequest& sync) {
    sync.sync_target = written_sequence_.load(std::memory_order_acquire);
    ChunkChan& writer = chunk_in_[writer_tid_];
    if (fsync_policy() == AppendFsyncPolicy::Always || writer.proving) return;
    writer.proving = sync.places = true;
    writer.unsynced = false;
    writer.charge_cut = writer.written_charge.load(std::memory_order_relaxed);
    writer.journal.cut = writer.journal.written.load(std::memory_order_relaxed);
    for (uint32_t tid = 0; tid < nthreads_; ++tid)
        chunk_in_[tid].owed.cut = chunk_in_[tid].owed.written.load(std::memory_order_relaxed);
}

void AofManager::prove_sync(const AofIoRequest& sync) {
    fsyncs_.fetch_add(1, std::memory_order_relaxed);
    if (sync.sync_target > durable_sequence_.load(std::memory_order_relaxed))
        durable_sequence_.store(sync.sync_target, std::memory_order_release);
    if (!sync.places) return;
    ChunkChan& writer = chunk_in_[writer_tid_];
    writer.proving = false;
    settle_to(writer.charge_cut);
    writer.journal.prove(writer.journal.cut);
    for (uint32_t tid = 0; tid < nthreads_; ++tid)
        chunk_in_[tid].owed.prove(chunk_in_[tid].owed.cut);
}

// A write has come back through the ring, now or while the worker was elsewhere.
void AofManager::landed(storage::Ticket& ticket, bool ok, bool complete) {
    storage::LogWindow& window = chunk_in_[writer_tid_].window;
    const uint64_t now = now_ns();
    const uint64_t elsewhere = window.away(now, chunk_in_[writer_tid_].idle_ns);
    if (complete)
        window.complete(ticket, now, ok, elsewhere);
    else
        window.land(ticket, now, ok, elsewhere);
}

// The log is the contiguous prefix of its file. A finished write belongs to it only once every
// write before it has finished; behind a failed or unfinished one its bytes will be cut away.
void AofManager::credit_written_prefix() {
    size_t covered = 0;
    uint64_t charge = 0;
    while (covered < writes_.size() && writes_[covered]->written) {
        AofIoRequest& request = *writes_[covered];
        charge += request.charged;
        for (const auto& chunk : request.chunks) {
#if TOMO_STRICT_BUILD
            if (!mark_slots_written(*chunk)) {
#else
            if (!mark_post_written(chunk->post_sequence)) {
#endif
                fail("AOF post frontier did not advance");
                break;
            }
            note_written(*chunk);
            records_written_.fetch_add(chunk->group_commit ? 1 : chunk->records,
                                       std::memory_order_relaxed);
            if (chunk->group_commit && chunk->group
#if TOMO_STRICT_BUILD
                && !chunk->group->aborted.load(std::memory_order_acquire)
#endif
            )
                groups_committed_.fetch_add(1, std::memory_order_relaxed);
        }
        if (request.had_short) short_sync_needed_ = true;
        if (request.ticket.bytes) landed(request.ticket, !request.had_short && recording());
        ++covered;
    }
    for (size_t index = 0; index < covered; index++) {
        pending_chunks_.fetch_sub(writes_[index]->chunks.size(), std::memory_order_release);
        delete writes_[index];
    }
    writes_.erase(writes_.begin(), writes_.begin() + covered);
    if (covered) {
        chunk_in_[writer_tid_].unsynced = true;
        ++chunk_in_[writer_tid_].credits;
        charge += chunk_in_[writer_tid_].written_charge.load(std::memory_order_relaxed);
        chunk_in_[writer_tid_].written_charge.store(charge, std::memory_order_relaxed);
        if (chunk_in_[writer_tid_].account)
            chunk_in_[writer_tid_].window.settle_room(now_ns(), write_time(), to_write());
        if (fsync_policy() != AppendFsyncPolicy::Everysec) settle_to(charge);
        current_size_.store(base_size() + file_offset_, std::memory_order_relaxed);
    }
}

void AofManager::on_io_complete(ThreadCtx& writer, Ring& ring, void* opaque, int result) {
    std::unique_ptr<AofIoRequest> request(static_cast<AofIoRequest*>(opaque));
    if (!request) return;
    // A completion of an ended session: the kernel is done with the buffers, nobody waits for it.
    if (request->session != aof_io_session.load(std::memory_order_relaxed)) return;
    chunk_in_[writer_tid_].idle_ns = writer.sig().idle_ns;
    if (request->role == AofIoWrite) {
        AofIoRequest* batch_sync = request->batch_sync;
        const auto failed_write = [&](int error) {
            if (io_inflight_) io_inflight_--;
            if (request->waiter) {
                request->waiter->result = -error;
                request->waiter->done = true;
                retire_failed_writes();
                return;
            }
            request->settled = true;
            failed_write_offset_ = std::min(failed_write_offset_, request->safe_offset);
            fail_io(request->contains_group_commit ? "AOF GCMT write failed"
                                                   : "AOF frame ordering or write failed",
                    error, request->safe_offset);
            request.release();  // stays listed: nothing behind it may be credited
            retire_failed_writes();
            wake_gate_waiters(writer, ring);
        };
        if (result <= 0 || static_cast<size_t>(result) > request->remaining) {
            if (batch_sync) {
                batch_sync->had_short = true;
                batch_sync->linked_write = nullptr;
                request->batch_sync = nullptr;
            }
            failed_write(result < 0 ? -result : EIO);
            return;
        }

        request->remaining -= static_cast<size_t>(result);
        request->offset += static_cast<uint64_t>(result);
        consume_aof_iovecs(*request, static_cast<size_t>(result));
        if (request->remaining) {
            // The kernel severs the link after a short write: its sync will not run.
            if (batch_sync) {
                batch_sync->had_short = true;
                batch_sync->linked_write = nullptr;
                request->batch_sync = nullptr;
            }
            request->had_short = true;
            if (!queue_aof_write(ring, *request)) {
                failed_write(EIO);
                return;
            }
            request.release();
            return;
        }

        if (io_inflight_) io_inflight_--;
        if (request->waiter) {
            request->waiter->result = 0;
            request->waiter->done = true;
            retire_failed_writes();
            return;
        }
        request->written = request->settled = true;
        // The linked sync returns the device opportunity, even if the
        // payload is released earlier by contiguous-prefix processing.
        // What it took then is not the pace of a write.
        if (batch_sync) {
            landed(request->ticket, true, false);
            batch_sync->ticket = std::exchange(request->ticket, {});
        }
        request->batch_sync = nullptr;
        request.release();
        credit_written_prefix();
        if (batch_sync) {
            batch_sync->linked_write = nullptr;
            cut_sync(*batch_sync);
        }
        retire_failed_writes();
        wake_gate_waiters(writer, ring);
        return;
    }

    if (io_inflight_) io_inflight_--;
    if (fsync_inflight_) fsync_inflight_--;
    if (request->fd == left_fd_ && left_syncs_ && !--left_syncs_) close_left();
    if (request->ticket.bytes)
        chunk_in_[writer_tid_].window.complete(request->ticket, now_ns(),
                                               result == 0 && recording());
    if (request->everysec) everysec_fsync_inflight_ = false;
    if (request->linked_write) {
        // Its write has not completed as far as we know, so neither has anything it would prove.
        request->linked_write->batch_sync = nullptr;
        request->linked_write->had_short = true;
        request->had_short = true;
    }
    if (request->waiter) {
        request->waiter->result = result < 0 ? result : 0;
        request->waiter->done = true;
        retire_failed_writes();
        return;
    }
    if (result == -ECANCELED && request->had_short) {
        // Severed by its own write. A short write resumes and is synced once whole; a failed one
        // has already closed the log.
        if (!recording())
            secondary_failures_.fetch_add(1, std::memory_order_relaxed);
        else
            last_fsync_ms_ = 0;
        retire_failed_writes();
        return;
    }
    if (result < 0) {
        fail_io("AOF data-sync failed", -result, last_good_offset_);
        retire_failed_writes();
        wake_gate_waiters(writer, ring);
        return;
    }
    prove_sync(*request);
    retire_failed_writes();
    wake_gate_waiters(writer, ring);
}

uint32_t AofManager::pump_io_completions(ThreadCtx& writer, Ring& ring) {
    return ring.for_each_cqe_filtered([&](io_uring_cqe* cqe) {
        if (ur_kind(cqe->user_data) != UrKind::AofIo) return false;
        on_io_complete(writer, ring, ur_ptr<void>(cqe->user_data), cqe->res);
        return true;
    });
}

// The last frame of a group's part has its place. With the last part the marker can have one: behind them, in the same
// write. What the reader finds of a file is what comes before its first gap, so a marker is never without its parts.
bool AofManager::note_group_fragment(AofGroupDecision& group, uint32_t sid, uint32_t sequence) {
    for (size_t index = 0; index < group.participants.size(); index++) {
        if (group.participants[index] != sid) continue;
        group.dependencies[index].sequence = sequence;
        if (!std::exchange(group.dependency_seen[index], 1)) --group.missing;
        if (!group.missing) bring_back(group);
        return true;
    }
    fail("AOF group fragment names a non-participant shard");
    return false;
}

// Something that its marker waits for has happened: look at it again (drain_pending_commits).
void AofManager::bring_back(AofGroupDecision& group) {
    if (!std::exchange(group.marker_waits, false)) return;
    pending_commits_.splice(pending_commits_.end(), waiting_commits_, group.marker);
}

// These bytes are in the file. The places of a channel count without a gap: a frame that waits behind a group holds
// them up for all that its owner has posted since.
void AofManager::note_written(const AofChunk& chunk) {
    ChunkChan& state = chunk_in_[writer_tid_];
    if (uint64_t remaining = 0;
        chunk.group && chunk.group_fragment_last &&
        (remaining = debug_stop_after_fragments_.load(std::memory_order_acquire))) {
        ++chunk.group->fragments_written;
        while (remaining && !debug_stop_after_fragments_.compare_exchange_weak(
                                remaining, remaining - 1, std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
        }
        if (remaining == 1) {
            ::raise(SIGKILL);
            ::_exit(86);
        }
        bring_back(
            *chunk.group);  // while that is armed a marker comes after the write of its parts
    }
    if (!chunk.place) return;
    storage::Owed& owed = ledger(chunk.producer);
    uint64_t written = chunk.place;
    if (chunk.producer != kJournal && chunk.producer < state.taken.size()) {
        ChunkChan::Taken& taken = state.taken[chunk.producer];
        taken.high = std::max(taken.high, chunk.place);
        if (chunk.aside) taken.units[chunk.aside - 1 - taken.before].written = true;
        while (!taken.units.empty() && taken.units.front().written) {
            taken.units.pop_front();
            ++taken.before;
        }
        written =
            taken.units.empty() ? taken.high : std::min(taken.high, taken.units.front().begin);
    }
    if (written > owed.written.load(std::memory_order_relaxed))
        owed.written.store(written, std::memory_order_release);
}

void AofManager::revisit_markers() {
    for (const auto& marker : waiting_commits_) marker->group->marker_waits = false;
    pending_commits_.splice(pending_commits_.end(), waiting_commits_);
}

bool AofManager::group_dependencies_ready(const AofGroupDecision& group) const {
    if (group.missing) return false;
    if (debug_stop_after_fragments_.load(std::memory_order_relaxed) &&
        group.fragments_written < group.participants.size())
        return false;
    for (const auto& other : group.after)
        if (!comes_first(*other, group)) return false;
    for (const auto& [sid, until] : group.after_places)
        if (!stream_settled(sid, until)) return false;
    return true;
}

// It has all its parts, and waits for one group at least that it stands on. The first of these will bring it back.
bool AofManager::follow(const std::shared_ptr<AofGroupDecision>& group) try {
    for (const auto& other : group->after) {
        if (comes_first(*other, *group)) continue;
        other->followers.push_back(group);
        other->awaited.store(true, std::memory_order_seq_cst);
        // It can have aborted before it knew that somebody waits. So look once more.
        if (comes_first(*other, *group)) bring_back(*group);
        return true;
    }
    for (const auto& [sid, until] : group->after_places) {
        if (stream_settled(sid, until)) continue;
        chunk_in_[writer_tid_].lanes[sid].followers.push_back(group);
        return true;
    }
    return true;
} catch (const std::bad_alloc&) {
    fail("out of memory ordering AOF groups");
    return false;
}

// Every group in the shard's stream as far as there has its marker in the file: they are a chain, since each waits
// for the one before it. (The strict engine asks nobody.)
bool AofManager::stream_settled(uint32_t sid, uint32_t until) const {
    const ChunkChan& state = chunk_in_[writer_tid_];
    return sid >= state.lanes.size() || static_cast<int32_t>(state.lanes[sid].settled - until) >= 0;
}

// `other` was seen, or can have been, where `group` has read. Is its marker in the file, or need it not be? A group
// that was visible when `group` was decided has a smaller ticket, and it was about to be decided before that. So it is
// one of these: its marker has its place; it has aborted; its ticket is larger; it was not near its decision, now or then.
// All else waits: it has a ticket, or it hears of one within a few instructions.
bool AofManager::comes_first(const AofGroupDecision& other, const AofGroupDecision& group) const {
    if (other.settled.load(std::memory_order_acquire) ||
        other.aborted.load(std::memory_order_seq_cst))
        return true;
    const uint64_t ticket = other.ticket.load(std::memory_order_acquire);
    return ticket ? ticket > group.ticket.load(std::memory_order_acquire)
                  : !other.deciding.load(std::memory_order_relaxed);
}

// Something is known now that these wait for. They wait on, one by one, for whatever else there is.
void AofManager::ask_followers(std::vector<std::shared_ptr<AofGroupDecision>>& followers) {
    for (auto& follower : std::exchange(followers, {})) bring_back(*follower);
}

// It goes next, and other cores have written it, or this one a while ago.
static void fetch_ahead(const std::unique_ptr<AofChunk>& frame) {
    const char* const at = reinterpret_cast<const char*>(frame.get());
    for (size_t line = 0; line < 3; ++line)
        __builtin_prefetch(at + 64 * line);  // all that place_frame reads
}

// The group's marker has its place in the file. What stands on the group can have one behind it.
void AofManager::settle_group(AofGroupDecision& group) {
    ChunkChan& state = chunk_in_[writer_tid_];
    group.settled.store(true, std::memory_order_release);
    group.after.clear();
    for (size_t index = 0; index < group.participants.size(); ++index) {
        const uint32_t sid = group.participants[index];
        if (sid >= state.lanes.size() || !group.dependency_seen[index]) continue;
        ChunkChan::Lane& lane = state.lanes[sid];
        // (Behind a part that has changed nothing the next group does not wait, and can be here first.)
        const uint32_t until = group.dependencies[index].sequence + 1;
        if (static_cast<int32_t>(until - lane.settled) > 0) lane.settled = until;
        if (__builtin_expect(!lane.followers.empty(), false)) ask_followers(lane.followers);
        if (lane.open != &group) continue;
        lane.open = nullptr;
        if (lane.empty() || lane.listed) continue;
        fetch_ahead(lane.line[lane.next].unit);
        lane.listed = true;
        lane.next_free = -1;
        if (state.free_first < 0)
            state.free_first = static_cast<int32_t>(sid);
        else
            state.lanes[state.free_last].next_free = static_cast<int32_t>(sid);
        state.free_last = static_cast<int32_t>(sid);
    }
    if (__builtin_expect(!group.followers.empty(), false)) ask_followers(group.followers);
}

// A frame that has its turn in its shard goes into the write that is being gathered.
bool AofManager::place_frame(std::unique_ptr<AofChunk> frame) {
    errno = EIO;  // a frame out of order fails without a system call
    // The write keeps the frame, and the frame its group.
    AofGroupDecision* const group = frame->group.get();
    const uint32_t sid = static_cast<uint32_t>(frame->sid), sequence = frame->sequence;
    const bool last = frame->group_fragment_last, changes_nothing = frame->changes_nothing;
    if (sid >= nshards_ || sequence != next_sequence_[sid]++ || !stage_frame(std::move(frame)))
        return false;
    if (!group) return true;
    if (!changes_nothing) chunk_in_[writer_tid_].lanes[sid].open = group;
    return !last || note_group_fragment(*group, sid, sequence);
}

// The stream is open. The first frame of a long record brings the whole record with it, and the rest follows at once
// (drain_train).
bool AofManager::place_unit(std::unique_ptr<AofChunk> unit) {
    ChunkChan& state = chunk_in_[writer_tid_];
    if (unit->flags & AofFrameLargeBegin) {
        state.large_sid = unit->sid;
        stream_owner_.begin_large(*stream_owner_.open_token(), unit->producer, file_offset_);
        state.train = std::move(unit->next);
        state.train_place = std::exchange(unit->place, 0);
        state.train_aside = std::exchange(unit->aside, 0);
    }
    return place_frame(std::move(unit));
}

// It stands behind a group whose marker is not in the file yet. The channel has its room back, and the memory stays
// charged to the owner, as it is for everything that is not written.
bool AofManager::set_aside(ChunkChan::Lane& lane, std::unique_ptr<AofChunk> unit,
                           uint64_t begin) try {
    ChunkChan& state = chunk_in_[writer_tid_];
    ChunkChan::Taken& taken = state.taken[unit->producer];
    taken.units.push_back({begin, false});
    unit->aside = taken.before + taken.units.size();
    const AofGroupDecision* const group = unit->group.get();
    const uint64_t charge = unit_charge(*unit);
    lane.push({std::move(unit), group, charge});
    state.kept_back += charge;
    return true;
} catch (const std::bad_alloc&) {
    fail("out of memory keeping AOF frames behind a group");
    return false;
}

// Frames that have waited, shard by shard, until each comes to the next group without a marker.
bool AofManager::drain_lanes(uint32_t& budget, uint32_t& consumed) {
    ChunkChan& state = chunk_in_[writer_tid_];
    while (budget && state.free_first >= 0 && recording()) {
        ChunkChan::Lane& lane = state.lanes[state.free_first];
        const auto free = [&] {
            return !lane.empty() && (!lane.open || lane.line[lane.next].group == lane.open);
        };
        while (budget && free()) {
            ChunkChan::Lane::Waiting waiting = lane.pop();
            state.kept_back -= waiting.charge;
            if (!lane.empty()) fetch_ahead(lane.line[lane.next].unit);
            const bool placed = place_unit(std::move(waiting.unit));
            const int error = errno;
            --budget;
            ++consumed;
            if (!placed) {
                pending_chunks_.fetch_sub(1, std::memory_order_release);
                if (recording())
                    fail_io("AOF frame ordering or write failed", error, last_good_offset_);
                return false;
            }
            if (state.train && !drain_train(budget, consumed)) return false;
            if (time_is_up()) budget = 0;
            if (stream_owner_.large_token())
                return true;  // the next pass goes on with the record, then here
        }
        if (free()) return true;
        state.free_first = lane.next_free;
        if (state.free_first < 0) state.free_last = -1;
        lane.listed = false;
    }
    return true;
}

void AofManager::clear_lanes() {
    if (!chunk_in_ || writer_tid_ >= nthreads_) return;
    ChunkChan& state = chunk_in_[writer_tid_];
    state.lanes = std::vector<ChunkChan::Lane>(nshards_);
    // A log that goes on in its file goes on in its streams: what is there has been read, whole or not at all.
    for (uint32_t sid = 0; sid < next_sequence_.size() && sid < nshards_; ++sid)
        state.lanes[sid].settled = next_sequence_[sid];
    state.taken = std::vector<ChunkChan::Taken>(nthreads_);
    state.free_first = state.free_last = -1;
    state.kept_back = 0;
    state.aside.store(0, std::memory_order_relaxed);
    for (auto* markers :
         {static_cast<std::list<std::unique_ptr<AofChunk>>*>(&pending_commits_), &waiting_commits_})
        for (const auto& marker : *markers)
            if (marker->group) {
                marker->group->after.clear();
                marker->group->after_places.clear();
                marker->group->followers.clear();
            }
}

bool AofManager::prepare_group_commit(const OpenStreamToken&, AofChunk& chunk) {
#if TOMO_STRICT_BUILD
    // strict13aof: a GCMT reserved before its decision (aof_prepare_commit) whose group aborted
    // becomes a GroupAbort record in the same slot: no fragment of an aborted group is ever posted
    // (resolve_groups drops them), so the record names only the ticket (0 when none was drawn).
    if (chunk.group && chunk.group->aborted.load(std::memory_order_acquire)) {
        try {
            chunk.bytes.assign(kRecordHeaderBytes, 0);
        } catch (const std::bad_alloc&) {
            errno = ENOMEM;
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
            errno = ENOMEM;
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

    // (Its header has the default stream, that of control frames, and no sequence.)
    chunk.payload_checksum = snapshot_checksum(chunk.bytes.data(), chunk.bytes.size());
    return true;
}

// Straight to its place, and the checksum from the values. A core cannot hand on what it has just stored in other
// pieces: to read that back waits until every store before it has left, and that is long behind one that misses.
static void put_frame_header(uint8_t* header, const AofChunk& chunk) {
    static_assert(std::endian::native == std::endian::little);
    const auto pair = [](uint32_t first, uint32_t second) {
        return first | uint64_t(second) << 32;
    };
    const auto put = [&header](uint64_t word) {
        std::memcpy(header, &word, sizeof(word));
        header += sizeof(word);
    };
    const uint64_t stream = pair(kFrameTag, static_cast<uint32_t>(chunk.sid));
    const uint64_t order = pair(chunk.sequence, chunk.flags);
    const uint64_t sizes = pair(static_cast<uint32_t>(chunk.bytes.size()), kFrameHeaderBytes);
    put(stream);
    put(order);
    put(sizes);
    put(chunk.payload_checksum);
    put(snapshot_checksum_words(stream, order, sizes, chunk.payload_checksum));
}

// Both backends take exactly the same sealed frames and borrow their
// payloads until the entire vectored write has completed.
bool AofManager::stage_frame(std::unique_ptr<AofChunk>&& chunk) {
    AofIoRequest* request = current_uring_write_;
    if (!request) {
        request = new (std::nothrow) AofIoRequest();
        if (!request) {
            errno = ENOMEM;
            return false;
        }
        request->fd = fd_;
        request->offset = file_offset_;
        request->safe_offset = last_good_offset_;
        current_uring_write_ = request;
    }
    const uint32_t flags = chunk->flags;
    const bool group_commit = chunk->group_commit;
    const size_t frame_bytes = kFrameHeaderBytes + chunk->bytes.size();
    request->charged += chunk->charge.bytes();
    try {
        put_frame_header(request->frame_headers.emplace_back().data(), *chunk);
        request->chunks.push_back(std::move(chunk));
    } catch (const std::bad_alloc&) {
        if (request->frame_headers.size() > request->chunks.size())
            request->frame_headers.pop_back();
        errno = ENOMEM;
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
    return true;
}

bool AofManager::stage_commit(const OpenStreamToken& stream, std::unique_ptr<AofChunk>&& chunk) {
    return prepare_group_commit(stream, *chunk) && stage_frame(std::move(chunk));
}

void AofManager::note_control_deferral(const LargeStreamToken&) {
    auto& state = chunk_in_[writer_tid_];
    for (const auto& held : pending_commits_) {
        if (!state.control_visits) break;
        --state.control_visits;
        ++state.window.visits;
        if (held->group && group_dependencies_ready(*held->group)) {
            control_defers_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Not before the first look: a pass that has written a part of a long record is late as a rule.
        if (now_ns() >= state.deadline) break;
    }
}

uint32_t AofManager::drain_pending_commits(const OpenStreamToken& stream, uint32_t& budget, Ring&,
                                           io_uring_sqe*&) {
    // Only OpenStreamToken can append a GCMT. Bound even unsuccessful
    // visits, leaving a separate opportunity for the missing fragments.
    auto& state = chunk_in_[writer_tid_];
    uint32_t written = 0;
    auto visits = std::min<size_t>(state.control_visits, pending_commits_.size());
    while (budget && visits--) {
        --state.control_visits;
        auto& chunk = *pending_commits_.front();
        ++state.window.visits;
#if TOMO_STRICT_BUILD
        // A reserved GCMT waits for its decision; an aborted one is written at once.
        if (chunk.group && !chunk.group->aborted.load(std::memory_order_acquire) &&
            (!chunk.group->ticket.load(std::memory_order_acquire) ||
             !group_dependencies_ready(*chunk.group))) {
#else
        if (chunk.group && !group_dependencies_ready(*chunk.group)) {
#endif
            // Its last fragment brings it back, or the marker of a group that it stands on. That group can also be
            // decided the other way round or abort: its own marker, or who aborts it, brings this one back then.
            AofGroupDecision& group = *chunk.group;
            waiting_commits_.splice(waiting_commits_.end(), pending_commits_,
                                    pending_commits_.begin());
            group.marker = std::prev(waiting_commits_.end());
            group.marker_waits = true;
            if (!group.missing && !follow(chunk.group)) return written;
            if (!group.followers.empty()) ask_followers(group.followers);
            if (time_is_up()) break;
            continue;
        }
        // FUNCTION payloads are indivisible control records. A large one
        // gets a write of its own, never the unused tail of a data batch.
        const bool large = chunk.bytes.size() > kAofChunkBytes;
        if (large && current_uring_write_) break;
        errno = EIO;
        AofGroupDecision* const group =
            chunk.group.get();  // the write keeps the marker, and that its group
        if (!stage_commit(stream, std::move(pending_commits_.front()))) {
            // A write error has closed the log already. A refusal to build or stage the frame has
            // not, and leaves it here, still counted and still owned.
            if (recording()) fail_io("AOF GCMT write failed", errno, last_good_offset_);
            return written;
        }
        pending_commits_.pop_front();
        if (group) settle_group(*group);
        --budget;
        ++written;
        if (large || time_is_up()) {
            budget = 0;
            break;
        }
    }
    return written;
}

// All that can go now: a marker lets the frames behind its group go, and those bring the next markers.
bool AofManager::place_ready(uint32_t& budget, uint32_t& consumed, Ring& ring,
                             io_uring_sqe*& last_write) {
    ChunkChan& state = chunk_in_[writer_tid_];
    for (uint32_t before = ~consumed; budget && before != consumed && recording();) {
        before = consumed;
        if (const auto* open = stream_owner_.open_token(); open && !pending_commits_.empty())
            consumed += drain_pending_commits(*open, budget, ring, last_write);
        if (budget && state.free_first >= 0 && stream_owner_.open_token() &&
            !drain_lanes(budget, consumed))
            return false;
    }
    return recording();
}

bool AofManager::drain_producer(uint32_t producer, uint32_t& budget, uint32_t& consumed, Ring& ring,
                                io_uring_sqe*& last_write) {
    const uint32_t before = consumed;
    auto& state = chunk_in_[writer_tid_];
    auto& channel = chunk_in_[producer];
    ++state.window.visits;
    uint32_t visit = channel.depth();
    uint64_t begin = channel.taken_place();
    AofChunk* chunk = nullptr;
    // A failure within the drain (a fragment that names no participant, a frontier that cannot
    // advance) closes the log between two chunks. The later ones stay in their queue, and the caller
    // checks the same latch after each producer. During a fenced rebuild recording is open on the
    // private increment while failed() still denies client writes.
    while (visit && budget && state.may_wait && this->recording() && channel.recv(chunk)) {
        --visit;
        std::unique_ptr<AofChunk> owned(chunk);
        state.window.observe(channel.last_post, kFrameHeaderBytes + chunk->bytes.size(),
                             channel.backpressured.load(std::memory_order_relaxed) &&
                                 channel.backpressured.exchange(false, std::memory_order_relaxed));
        const uint32_t flags = chunk->flags;
        bool valid = true, aside = false;
        int write_error = EIO;
        if (chunk->group_commit) {
            try {
                pending_commits_.push_back(std::move(owned));
            } catch (const std::bad_alloc&) {
                fail("out of memory retaining AOF GCMT");
                valid = false;
            }
        } else {
            // The stream is open here: while a long record holds it, no channel is drained. A
            // first frame of such a record brings the whole record with it, and nothing else
            // carries one of its flags.
            valid = stream_owner_.open_token() && !(flags & AofFrameLargeEnd) &&
                    bool(flags & AofFrameLargeBegin) == bool(chunk->next) && chunk->sid >= 0 &&
                    static_cast<size_t>(chunk->sid) < state.lanes.size();
            if (valid) {
                owned->producer = producer;
                owned->place = channel.taken_place();
                ChunkChan::Lane& lane = state.lanes[chunk->sid];
                aside = !lane.empty() || (lane.open && chunk->group.get() != lane.open);
                valid =
                    aside ? set_aside(lane, std::move(owned), begin) : place_unit(std::move(owned));
                if (!valid) write_error = errno;
            }
        }
        begin = channel.taken_place();
        channel.retire();
        // The budget is that of the write. (A frame that has to wait takes its part when it goes.)
        --(aside ? state.may_wait : budget);
        ++consumed;
        if (!valid) {
            pending_chunks_.fetch_sub(1, std::memory_order_release);
            // A write error has closed the log already and named its position.
            if (recording())
                fail_io("AOF frame ordering or write failed", write_error, last_good_offset_);
            return false;
        }
        // The rest of a long record follows its first frame at once, as far as this pass's write
        // goes. What is left keeps the stream, and the next passes go on with it (writer_pass).
        if (state.train && !drain_train(budget, consumed)) return false;
        // This part can have been the last one of its group. Then the marker goes at once, and what has waited for
        // it. So less of what comes now has to wait.
        if ((!pending_commits_.empty() || state.free_first >= 0) &&
            !place_ready(budget, consumed, ring, last_write))
            return false;
        if (!budget) break;
        if (!aside && time_is_up()) {
            budget = 0;
            break;
        }
    }
    // A fresh post owns its wake after an empty recv. Only restore a bit for
    // a captured suffix the writer itself chose to defer.
    if ((!budget || !state.may_wait) && channel.depth()) chunk_notify_.set(producer);
    // The frontier may stand still here: a GCMT that waits for its group is taken, not written.
    if (consumed != before) {
        if (server_) server_->handoff_log_taken(producer);
        if (channel.claim_waiter()) storage::wake_producer(server_, producer, writer_tid_, ring);
    }
    return true;
}
// The frames of a long record behind its first one, in the file directly after it and with
// nothing between. The owner handed the record over whole, so the writer waits for nobody here:
// only its own budget and device window pace it. The last frame gives the stream back.
bool AofManager::drain_train(uint32_t& budget, uint32_t& consumed) {
    auto& state = chunk_in_[writer_tid_];
    while (budget && state.train && recording()) {
        std::unique_ptr<AofChunk> frame = std::move(state.train);
        state.train = std::move(frame->next);
        const uint32_t flags = frame->flags;
        errno = EIO;
        // Of its shard, no second beginning, and the end flag on the last frame and no other.
        bool valid = frame->sid == state.large_sid && !frame->group_commit &&
                     !(flags & AofFrameLargeBegin) &&
                     bool(flags & AofFrameLargeEnd) == !state.train;
        if (flags & AofFrameLargeEnd) {
            frame->producer = stream_owner_.large_token()->producer();
            frame->place = std::exchange(state.train_place, 0);
            frame->aside = std::exchange(state.train_aside, 0);
        }
        if (valid) valid = place_frame(std::move(frame));
        const int write_error = errno;
        --budget;
        ++consumed;
        if (!valid) {
            pending_chunks_.fetch_sub(1, std::memory_order_release);
            if (recording())
                fail_io("AOF frame ordering or write failed", write_error, last_good_offset_);
            return false;
        }
        if (flags & AofFrameLargeEnd) {
            stream_owner_.finish_large(*stream_owner_.large_token());
            state.large_sid = -1;
        }
        if (now_ns() >= state.deadline) {
            budget = 0;
            break;
        }
    }
    return true;
}

uint32_t AofManager::writer_pass(ThreadCtx& writer, Ring& ring, bool drain_all) {
    // A producer can close the log too. Its peers that wait for a frontier hear it from here.
    // While a replacement is prepared the log is failed() but recording() again: the writer works
    // on, and only new promises stay fenced.
    if (!writer_is(writer.id()) || fd_ < 0) return 0;
    // Completions were taken when this pass of the worker began. (Before its first pass there is only now.)
    const uint64_t cached = writer.sig().cached_now_us * 1000;
    const uint64_t pass = cached ? cached : now_ns();
    chunk_in_[writer_tid_].window.look(pass, writer.sig().idle_ns);
    looked_ms_ = pass / 1000000;
    if (turning()) return turn_pass(writer, ring);
    if (!recording()) {
        wake_gate_waiters(writer, ring);
        if (failed()) recover(writer, ring);
        return 0;
    }
    auto& state = chunk_in_[writer_tid_];
    auto& window = state.window;
    storage::tell_credit(window, chunk_in_, nthreads_, [&](uint32_t producer) {
        storage::wake_producer(server_, producer, writer_tid_, ring);
    });
    const bool async = engine_ == PersistIoEngine::Uring;
    if (!async && write_aside()) return 0;
    if (async && writer_full()) {
        // All issues spent with some returns already in is an incomplete
        // circulation, not evidence that more parallel IO would help.
        if (!window.returned) window.pressured |= chunk_notify_.any();
        return 0;
    }
    if (async && fsync_policy() == AppendFsyncPolicy::Everysec && io_inflight_ && !state.cutting &&
        monotonic_ms() >= sync_due())
        return 0;
    {
        std::lock_guard<std::mutex> lock(state.function_journal_mu);
        if (!state.function_journal.empty()) {
            pending_commits_.splice(pending_commits_.end(), state.function_journal);
        }
    }
    if (!failed() && !state.sealing_on_writer) {
        maybe_schedule_auto_rewrite();
        maybe_start_rewrite(writer, ring);
    }
    if (turning()) return turn_pass(writer, ring);
    if (!recording()) {
        wake_gate_waiters(writer, ring);
        return 0;
    }
    if (async) {
        const auto space = storage::RingSpace::measure(ring);
        if (!space.ready(ring, 1) || writer_full()) return 0;
        if (!drain_all && space.data < storage::streams + 1 && server_ &&
            server_->snapshot().image_turn(writer.id(), ring))
            return 0;
        // A one-entry data window cannot hold a linked pair. Finish the
        // previous durable promise before admitting more data. Only
        // maybe_sync knows whether an old promise survives a policy change.
        if (!space.ready(ring, 2) && written_sequence_.load() > durable_sequence_.load()) {
            if (const auto n = maybe_sync(writer, ring, nullptr)) return n;
        }
    }
    if (!drain_all && !state.train && !chunk_notify_.any() && pending_commits_.empty() &&
        state.free_first < 0)
        return maybe_sync(writer, ring, nullptr);

    if (!state.limits.frames && !provision_storage()) return 0;
    ++window.turns;
    // Amortize a measured device return over the ready set. Never wait
    // for more arrivals or exceed the funded frame and IOV allowances.
    state.deadline =
        std::max(storage::deadline(server_, writer.id()), rounds::add(now_ns(), window.service_ns));
    const uint64_t credits = state.credits;
    state.control_visits = state.limits.frames;
    uint32_t budget = state.limits.frames;
    state.may_wait = state.limits.frames;
    state.steps = 0;
    uint32_t consumed = 0;
    io_uring_sqe* last_write = nullptr;
    // The first failure ends the pass: nothing may follow it in the file. Frames staged before it
    // are whole and in order; they are the good prefix and still go out.
    const auto finish = [&] {
        if (current_uring_write_ && !window.returned && window.issued + 1 == window.credit())
            window.pressured |= chunk_notify_.any();
        window.more = window.denied || ((!budget || !state.may_wait) &&
                                        (state.train || chunk_notify_.any() ||
                                         !pending_commits_.empty() || state.free_first >= 0));
        if (state.aside.load(std::memory_order_relaxed) != state.kept_back)
            state.aside.store(state.kept_back, std::memory_order_relaxed);
        consumed += maybe_sync(writer, ring, last_write);
        if (!recording() || state.credits != credits) wake_gate_waiters(writer, ring);
        if (const auto* large = stream_owner_.large_token()) note_control_deferral(*large);
        return consumed;
    };
    if (stream_owner_.large_token()) {
        // A long record holds the stream. The writer has the rest of it in hand.
        drain_train(budget, consumed);
        return finish();
    }

    // When there is only one frame of slack, alternate between decisions and
    // data. A blocked decision cannot withhold its own data opportunity.
    const bool controls = !pending_commits_.empty();
    if (controls && (!state.data_first || !chunk_notify_.any())) {
        consumed += drain_pending_commits(*stream_owner_.open_token(), budget, ring, last_write);
        if (!recording()) return finish();
    }
    // What has waited here longest goes before anything new.
    if (state.free_first >= 0 && (!drain_lanes(budget, consumed) || !recording())) return finish();
    state.data_first = controls && !state.data_first;
    if (budget) {
        storage::Ready ready(chunk_notify_, writer_cursor_, nthreads_, drain_all);
#if TOMO_STRICT_BUILD
        // A prepared group can abort while its marker waits. Its only
        // notification is the writer bit. Look at all of them again at the acquire
        // that actually took that bit, even if there is no data to consume.
        if (ready.marked(writer_tid_)) revisit_markers();
#else
        // The writer's own frames set that bit too, and then nothing has changed for a marker.
        if (state.lost.load(std::memory_order_relaxed) &&
            state.lost.exchange(false, std::memory_order_acquire))
            revisit_markers();
#endif
        uint32_t producer;
        while (budget && state.may_wait && stream_owner_.open_token() && ready.next(producer)) {
            if (!drain_producer(producer, budget, consumed, ring, last_write)) break;
        }
    }
    // What this pass has not come to: markers that were here before, when no part has come.
    (void)place_ready(budget, consumed, ring, last_write);
    return finish();
}
bool AofManager::wait_until_drained(ThreadCtx& self, uint32_t timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (pending_chunks() && recording() && std::chrono::steady_clock::now() < deadline) {
        (void)cfgfix_executor_control(*server_, self.id(), 2);  // post what this owner has staged
        if (Ring* ring = self.ring()) drain_for_producer(self.id(), *ring);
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

bool AofManager::/* TOMO_TOOL_BIND defer_completion */ defer_completion(
    uint32_t producer, Op& op, Client* client, const Owners* participants) {
    if (!configured_ ||
        (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && !op.has_multi_state()))
        return false;  // EXEC's public spec is ConnLocal|Transaction
    const ReplyWait rule = reply_rule();
    if (rule == ReplyWait::Nothing) return false;
    const bool durable = rule == ReplyWait::Synced;
    if (!durable && !recording() && !failed()) return false;  // the log is being turned off
    if (durable && failed()) fail("cannot acknowledge writes after an AOF failure");
    // Storage first: once AofWait is visible, nobody but this queue completes the slot.
    ChunkChan& channel = chunk_in_[producer];
    bool retained = !failed();
    if (retained && channel.pending.size() == channel.pending.capacity()) {
        try {
            channel.pending.reserve(std::max<size_t>(16, 2 * channel.pending.capacity()));
        } catch (const std::bad_alloc&) {
            fail("out of memory retaining AOF completion");
            retained = false;
        }
    }
    // Blocking completion can be offered by the last task and by a registry wake.
    // Only that path needs a claim. Ordinary completions retain their single-owner
    // release store: no added RMW on SET. Both states pin the ROB slot and Client.
    if (op.has_blocking_state()) {
        OpState expected = OpState::Free;
        if (!op.state.compare_exchange_strong(expected, OpState::AofWait,
                                              std::memory_order_acq_rel))
            return expected == OpState::AofWait || expected == OpState::Done;
    } else if (retained) {
        // Ordered before the caller's look at Client::wants_executed().
        op.state.store(OpState::AofWait, std::memory_order_seq_cst);
    }
    if (!retained) {
        withdraw_reply(op);
        return false;  // the caller publishes Done, as for a completion nobody holds
    }
    const bool several = op.has_scatter_state() || op.has_multi_state() || op.has_blocking_state();
    channel.pending.push_back({client, &op, 0,
                               participants ? *participants
                               : several    ? Owners::all()
                                            : Owners{},
                               durable});
    return true;
}

// Raise only. Rare: a shard has moved, or somebody changed the database map or the libraries.
void AofManager::share_cover(uint64_t sequence) {
    std::atomic<uint64_t>& shared = chunk_in_[writer_tid_].shared_cover;
    uint64_t now = shared.load(std::memory_order_relaxed);
    while (now < sequence && !shared.compare_exchange_weak(now, sequence, std::memory_order_acq_rel,
                                                           std::memory_order_relaxed)) {
    }
}

bool AofManager::covers(const Owners& owners, uint64_t sequence) const {
    static_assert(Owners::kBits == kMaxThreads);
    if (failed()) return true;  // a closed log covers nothing more, and a read promised nothing
    for (uint32_t tid = 0; tid < nthreads_; ++tid) {
        if (!owners.has(tid)) continue;
        const ChunkChan& channel = chunk_in_[tid];
        const uint64_t buffered = channel.buffered.load(std::memory_order_acquire);
        if (channel.published.load(std::memory_order_acquire) < buffered) return false;
        sequence = std::max(sequence, channel.cover.load(std::memory_order_relaxed));
    }
    sequence =
        std::max(sequence, chunk_in_[writer_tid_].shared_cover.load(std::memory_order_acquire));
    return reached({sequence, reply_rule() == ReplyWait::Synced});
}

// One look at the owners. `fresh` joins the queue. Whoever waits for no owner any more knows how
// far the log must reach for it: as far as the last thing that each of its owners has posted, and
// `least` for the fresh ones. The marker of a group has its place before any participant can post
// its fragment (aof_commit_group), so that covers whole groups. What the log covers already is
// ready, the rest goes on as one group. All allocations come first: when one throws, nobody has
// moved.
void AofManager::settle(WaitQueue& queue, Waiters& fresh, uint64_t least) {
    Owners wanted;
    for (const Waiter& waiter : queue.unposted) wanted.add(waiter.owners);
    for (const Waiter& waiter : fresh) wanted.add(waiter.owners);
    Owners known, open, same;       // who has something open now, and since our last look
    uint64_t cover[Owners::kBits];  // of the known ones
    for (uint32_t tid = 0; tid < nthreads_; ++tid) {
        if (!wanted.has(tid)) continue;
        // Whatever this thread has seen was made visible after its owner opened the receipt that
        // this load finds. Publishing closes everything that was open.
        const uint64_t buffered = chunk_in_[tid].buffered.load(std::memory_order_acquire);
        const uint64_t published = chunk_in_[tid].published.load(std::memory_order_acquire);
        cover[tid] = chunk_in_[tid].cover.load(std::memory_order_relaxed);
        known.add(tid);
        if (published < queue.opened[tid]) same.add(tid);
        if (published < buffered) open.add(tid);
        queue.opened[tid] = published < buffered ? buffered : 0;
    }
    const uint64_t shared = chunk_in_[writer_tid_].shared_cover.load(std::memory_order_acquire);
    // The owners that are not in `still` let go, and leave how far the log must reach for them.
    const auto posted = [&](Waiter& waiter, const Owners& still) {
        waiter.owners.keep(known);
        for (uint32_t word = 0; word < std::size(still.words); ++word)
            for (uint64_t bits = waiter.owners.words[word] & ~still.words[word]; bits;
                 bits &= bits - 1)
                waiter.sequence =
                    std::max(waiter.sequence, cover[word * 64 + __builtin_ctzll(bits)]);
        waiter.owners.keep(still);
        if (waiter.owners.any()) return false;
        waiter.sequence = std::max(waiter.sequence, shared);
        return true;
    };
    const auto ready = [&](const Waiter& waiter) {
        return reached({waiter.sequence, waiter.durable});
    };
    size_t waiting = 0, covered = 0;  // of the fresh ones, for the log alone
    for (Waiter& waiter : fresh) {
        waiter.sequence = std::max(waiter.sequence, least);
        if (!posted(waiter, open)) continue;
        ++waiting;
        covered += ready(waiter);
    }
    const bool alike = queue.unposted.empty() && waiting == fresh.size();
    if (alike && covered == waiting && queue.ready.empty()) return queue.ready.swap(fresh);
    queue.posted.emplace_back();
    Waiters& later = queue.posted.back().waiters;
    if (alike && !covered) {
        later.swap(fresh);
    } else {
        const size_t all = queue.unposted.size() + fresh.size();
        later.reserve(all);
        queue.ready.reserve(queue.ready.size() + all);
        queue.unposted.reserve(all);
        const auto sort = [&](Waiters& waiters, const Owners& still) {
            size_t kept = 0;
            for (Waiter& waiter : waiters) {
                if (!posted(waiter, still))
                    waiters[kept++] = waiter;
                else
                    (ready(waiter) ? queue.ready : later).push_back(waiter);
            }
            waiters.resize(kept);
        };
        sort(queue.unposted, same);
        sort(fresh, open);
        queue.unposted.insert(queue.unposted.end(), fresh.begin(), fresh.end());
        fresh.clear();
    }
    if (later.empty()) return queue.posted.pop_back();
    Frontier& target = queue.posted.back().target;  // ONE frontier for the group
    for (const Waiter& waiter : later) {
        target.sequence = std::max(target.sequence, waiter.sequence);
        target.durable |= waiter.durable;
    }
    // Before the groups that need more of the log. A client has one waiter at a time, and an owner's
    // completions are put in order by their connections, so nobody is overtaken.
    const auto group = std::prev(queue.posted.end());
    auto at = group;
    while (at != queue.posted.begin() && std::prev(at)->target.sequence > target.sequence) --at;
    std::rotate(at, group, queue.posted.end());
}

// The log covers the oldest group. False: there is none, or the writer will wake this thread.
bool AofManager::covered(uint32_t producer, const WaitQueue& queue) {
    if (queue.posted.empty()) return false;
    const auto& front = queue.posted.front();
    for (bool registered = false;; registered = true) {
        if (!reached(front.target)) {
            // Look again after registering: a writer racing the registration either wakes us or
            // has already published the frontier we then observe.
            if (registered) return false;
            if (front.target.durable && fsync_policy() != AppendFsyncPolicy::Always)
                owe_sync(front.target.sequence);
            register_send_gate_wait(producer);
            continue;
        }
        return true;
    }
}

bool AofManager::gates_replies() const {
    if (reply_rule() == ReplyWait::Nothing) return false;
    // Until the first rewrite of a live enable is durable, a restart finds none of it anyway.
    return configured_ && recording() && !failed() && !initial_rewrite_pending();
}

void AofManager::hold_replies(uint32_t io, Waiters& replies) {
    WaitQueue& queue = chunk_in_[io].replies;
    if (replies.empty() && queue.unposted.empty()) return;
    const bool durable = reply_rule() == ReplyWait::Synced;
    for (Waiter& waiter : replies) waiter.durable = durable;
    try {
        settle(queue, replies, 0);
    } catch (const std::bad_alloc&) {
        fail("out of memory holding replies for the AOF");
    }
}

bool AofManager::take_covered_replies(uint32_t io, Waiters& replies, bool all) {
    WaitQueue& queue = chunk_in_[io].replies;
    all |= failed();
    replies.clear();
    if (!queue.ready.empty()) {
        replies.swap(queue.ready);
    } else if (all ? !queue.posted.empty() : covered(io, queue)) {
        replies.swap(queue.posted.front().waiters);
        queue.posted.pop_front();
    } else if (all) {
        replies.swap(queue.unposted);
    }
    return !replies.empty();
}

bool AofManager::completions_pending(uint32_t producer) const {
    return chunk_in_ &&
           (!chunk_in_[producer].pending.empty() || !chunk_in_[producer].completions.empty());
}

uint32_t AofManager::finish_completions(uint32_t producer, bool all_posted, void* context,
                                        void (*notify)(void*, Client*)) {
    if (!chunk_in_) return 0;
    ChunkChan& channel = chunk_in_[producer];
    WaitQueue& queue = channel.completions;
    if (all_posted)
        channel.published.store(channel.buffered.load(std::memory_order_relaxed),
                                std::memory_order_release);
    if (failed()) {
        if (fsync_policy() == AppendFsyncPolicy::Always)
            fail("cannot complete writes after an AOF failure");
        if (channel.pending.empty() && queue.empty()) return 0;
        // The frontiers stand still now. What they cover is in the log. For the rest nobody can
        // tell, and the reply says so. Later writes are refused with MISCONF.
        uint32_t released = 0;
        Server::ClientWorkScope client_work(*server_, producer);
        const auto release = [&](Waiters& waiters, bool covered) {
            Waiters ready;
            ready.swap(waiters);  // detach before callbacks, as below
            for (const Waiter& completion : ready) {
                if (!covered) withdraw_reply(*completion.op);
                completion.op->state.store(OpState::Done, std::memory_order_release);
                notify(context, completion.client);
                ++released;
            }
        };
        release(queue.ready, true);
        while (!queue.posted.empty()) {
            WaitQueue::Posted ready = std::move(queue.posted.front());
            queue.posted.pop_front();
            release(ready.waiters, reached(ready.target));
        }
        release(queue.unposted, false);
        release(channel.pending, false);
        return released;
    }
    // What has finished here waits for the log only and holds no shard back any more. Its IO would
    // hear of it when the log is durable; a seal that waits for it should not wait that long.
    if (!channel.pending.empty() && __builtin_expect(server_->handoff_word().open(), false))
        for (const Waiter& waiter : channel.pending)
            server_->handoff_wake(waiter.client->ifid_thread());
    if ((all_posted && !channel.pending.empty()) || !queue.unposted.empty()) {
        Waiters none;
        try {
            settle(queue, all_posted ? channel.pending : none,
                   channel.cover.load(std::memory_order_relaxed));
        } catch (const std::bad_alloc&) {
            fail("out of memory retaining AOF completion batch");
            return 0;
        }
        if (channel.pending.capacity() == 0) channel.pending.swap(channel.reusable);
    }
    if (queue.empty()) return 0;
    // Synced, but in an increment no manifest names yet: rewrite_complete wakes us. Registered
    // before the second look, as below.
    if (holding_replies()) {
        register_send_gate_wait(producer);
        if (holding_replies()) return 0;
    }
    uint32_t work = !queue.unposted.empty();  // look again soon, no wake follows a publication
    // sweep() and snapshot-control callers need the same Client lifetime bracket
    // as execute(): Done can let the IO owner start its deferred-close grace.
    Server::ClientWorkScope client_work(*server_, producer);
    while (!queue.ready.empty() || covered(producer, queue)) {
        // Detach before callbacks: a fused notification can retire the Op and
        // re-enter owner work. Never touch a completion after publishing its Done.
        Waiters ready;
        if (!queue.ready.empty()) {
            ready.swap(queue.ready);
        } else {
            ready.swap(queue.posted.front().waiters);
            queue.posted.pop_front();
        }
        for (const Waiter& completion : ready) {
            completion.op->state.store(OpState::Done, std::memory_order_release);
            notify(context, completion.client);
            ++work;
        }
        ready.clear();
        if (ready.capacity() > channel.reusable.capacity()) ready.swap(channel.reusable);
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
    server_->snapshot().note_worker_left(tid);  // for main, which may not look into this manager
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
            (void)service_ring(self, *ring, submit_writer_ring(*ring));
        }
        std::this_thread::yield();
    }
    // boot exits. A role-loop epilogue alone cannot establish this lifetime edge.
    for (Shard* shard : self.shards()) {
        AofProducer& producer = shard->store().aof();
        if (!producer.has_pending()) continue;
        producer.abort_undecided_at_stop();
        if (ring) {
            AofOwnerContext context{tid, ring, &self.sig()};
            while (!producer.flush(context)) {
                if (!recording()) break;  // refusal is counted and logged by post_chunk
                if (writer_is(tid)) {
                    writer_pass(self, *ring, true);
                    (void)service_ring(self, *ring, submit_writer_ring(*ring));
                } else {
                    ring->submit_and_reap();
                }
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
    report.refused = recovery_.refused;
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
            report.completions_pending += channel.pending.size() +
                                          channel.completions.unposted.size() +
                                          channel.completions.ready.size();
            for (const auto& group : channel.completions.posted)
                report.completions_pending += group.waiters.size();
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

// Bring the file to a closed cut: every posted chunk written, no record left open, no request in
// flight and every sequence accounted for. Work and completions are the only evidence. With
// `owners_live` (the rewrite mark) frozen owners may still hold a staged record, and FUNCTION
// commands may still append: keep serving both, and give the cut up, not the log, when nothing has
// moved for the supervision window. A sync that is under way then goes on, nobody waits for it. Without
// it no producer is left, and an idle writer with something missing has lost it.
bool AofManager::drain_prefix(ThreadCtx& writer, Ring& ring, bool owners_live) {
    const auto whole = [&] {
        if (pending_chunks() || stream_owner_.large_token()) return false;
#if !TOMO_STRICT_BUILD
        // A chunk its owner has not posted yet may open the next increment: replay of the default
        // log orders each shard by its own frame sequence only.
        if (owners_live) return true;
#endif
        return written_sequence_.load(std::memory_order_acquire) == posted_sequence();
    };
    const auto inflight = [&] { return io_inflight_ - (owners_live ? fsync_inflight_ : 0); };
    uint64_t moved = UINT64_MAX, since = 0;
    for (;;) {
        const bool settled = !inflight();
        const uint32_t work = failed() ? 0 : writer_pass(writer, ring, true);
        if (inflight() && work) {
            if (!service_ring(writer, ring, submit_writer_ring(ring))) return false;
        } else if (inflight()) {
            const int entered = ring.submit_and_wait_ns(1, pump_wait_ns(server_), -1,
                                                        Ring::EnterFailure::WriterFence);
            if (!service_ring(writer, ring, entered)) return false;
        }
        if (failed()) {
            if (owners_live || !io_inflight_) return false;
            continue;  // the last completion still owes the file its repair
        }
        if (!inflight() && whole()) return true;
        if (work || !settled) continue;
        if (engine_ == PersistIoEngine::Uring &&
            !storage::RingSpace::measure(ring).ready(ring, 1) && ring.sq_ready()) {
            if (!service_ring(writer, ring, submit_writer_ring(ring))) return false;
            continue;
        }
        if (!stream_owner_.large_token() &&
            (!pending_commits_.empty() || chunk_in_[writer_tid_].free_first >= 0))
            continue;
        if (!owners_live) return false;
        if (server_->shutting_down().load(std::memory_order_relaxed)) return false;
        const uint64_t frontier = written_sequence_.load(std::memory_order_acquire);
        const uint64_t now = now_ns();
        if (frontier != moved) {
            moved = frontier;
            since = now;
        } else if (now - since >= Server::kShutdownSaveWaitNs) {
            return false;
        }
        writer.progress_fused_executor();
        ring.submit_and_reap();
        std::this_thread::yield();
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
        // With the syscall engine only what another thread does for it comes back through the ring.
        if (engine_ == PersistIoEngine::Uring || io_inflight_)
            (void)service_ring(writer, ring, submit_writer_ring(ring));
        std::this_thread::yield();
    }
    finish_turn(writer, ring);
    // Neither a pass count nor an empty queue certifies this stop. Whatever is missing from the
    // file makes the exit unsuccessful (main), after the prefix that did reach it is made safe.
    if (!drain_prefix(writer, ring, false)) {
        chunk_in_[writer.id()].drain_gave_up = true;
        if (!failed()) fail("shutdown AOF drain incomplete");
    }
    for (uint32_t tid = 0; tid < nthreads_; ++tid)
        if (chunk_in_[tid].pending_at_stop && !failed()) fail("shutdown left AOF records unposted");
    if (const LargeStreamToken* large = stream_owner_.large_token())
        if (file_offset_ > large->begin_offset())
            frame_failed("shutdown cut an unfinished AOF record", EIO, large->begin_offset());
    repair_if_idle();  // storage that refused the cut earlier may accept it now
    const bool synced = engine_ == PersistIoEngine::Normal || ring_lost_
                            ? ::fdatasync(fd_) == 0
                            : wait_control_sync(writer, ring, fd_);
    if (!synced)
        fail_io("shutdown AOF data-sync failed", errno, last_good_offset_);
    else if (!failed())
        durable_sequence_.store(written_sequence_.load(std::memory_order_acquire),
                                std::memory_order_release);
    if (::close(fd_) != 0) fail_io("shutdown AOF close failed", errno, last_good_offset_);
    fd_ = -1;
    recording_.store(false, std::memory_order_release);
    writer_ring_.store(nullptr, std::memory_order_release);
    aof_debug_marker(chunk_in_[writer.id()].debug_window, ".closed");
}

void AofManager::discard_chunks() {
    delete std::exchange(current_uring_write_, nullptr);
    if (!chunk_in_) return;
    if (writer_tid_ < nthreads_) chunk_in_[writer_tid_].train.reset();
    clear_lanes();
    for (uint32_t producer = 0; producer < nthreads_; producer++) {
        AofChunk* chunk = nullptr;
        while (chunk_in_[producer].recv(chunk)) {
            delete chunk;
            chunk_in_[producer].retire();
        }
    }
}

namespace {

// The first pass over a log file: every frame and every record header, in the order of the file, with
// no more of the file in memory than a frame. What a record does to the plan happens when its frame is
// complete, or for a record larger than a frame when its last frame is.
class AofScan {
public:
    AofScan(AofReplayPlan& plan, const BootRecovery* boot, std::string& error)
        : plan_(plan),
          boot_(boot),
          error_(error),
          shards_(plan.shard_count),
          needed_(plan.shard_count, 0) {
        plan_.order_torn.resize(plan.shard_count);
    }

    // An OrderOrigin control frame opens an order domain at the current end of every stream.
    bool control(const uint8_t* bytes, uint32_t length) {
        origin_first_ = length >= kRecordHeaderBytes && control_.whole() &&
                        snapshot_get_u32(bytes) == kRecordTag &&
                        bytes[4] == static_cast<uint8_t>(AofRecordKind::OrderOrigin);
        if (origin_first_) {
            AofOrderDomain domain;
            domain.origin = snapshot_get_u64(bytes + 32);
            if (!domain.origin) return refuse("invalid AOF order origin");
            domain.frontier = domain.origin - 1;
            domain.section_start.reserve(plan_.shard_count);
            for (const FrameIndex& frames : plan_.frames)
                domain.section_start.push_back(frames.bytes());
            plan_.order_domains.push_back(std::move(domain));
        }
        ControlRecords records{*this};
        return control_.feed(bytes, length, records);
    }
    bool shard(uint32_t sid, const uint8_t* bytes, uint32_t length) {
        ShardRecords records{*this, shards_[sid], sid};
        const bool whole = shards_[sid].assembler.whole();
        const bool fed = shards_[sid].assembler.feed(bytes, length, records);
        partial_ += whole;
        partial_ -= shards_[sid].assembler.whole();
        return fed;
    }
    // Would finish() accept a file that ended here? For --check-aof, after a whole frame.
    bool settled() {
        std::erase_if(behind_,
                      [&](uint32_t sid) { return needed_[sid] <= plan_.next_sequence[sid]; });
        return !partial_ && control_.whole() && behind_.empty();
    }
    // The records of the frames since the last call count.
    bool complete(uint32_t sid) {
        for (const Record& record : fresh_)
            if (!apply(shards_[sid], sid, record)) return false;
        fresh_.clear();
        return true;
    }
    // A record larger than a frame: until its last frame is there, it can still turn out to be torn.
    void hold(uint32_t sid) { held_ = shards_[sid]; }
    void drop(uint32_t sid) {
        partial_ += shards_[sid].assembler.whole();
        shards_[sid] = held_;
        partial_ -= shards_[sid].assembler.whole();
        fresh_.clear();
    }
    // Whole frames of a shard are missing somewhere behind its last one. What other shards wrote since
    // then may be younger than what is gone. For --check-aof: the first such place, if there is one.
    uint64_t missing_from(uint32_t sid) const {
        return std::max<uint64_t>(plan_.frames[sid].mark().end, kFileHeaderBytes);
    }
    uint64_t missing_from() const {
        uint64_t from = UINT64_MAX;
        for (uint32_t sid = 0; sid < plan_.shard_count; ++sid)
            if (needed_[sid] > plan_.next_sequence[sid]) from = std::min(from, missing_from(sid));
        return from;
    }
    bool finish() {
        if (!ended(control_)) return false;
        for (uint32_t sid = 0; sid < plan_.shard_count; ++sid)
            if (needed_[sid] > plan_.next_sequence[sid])
                return refuse("AOF GCMT names a missing shard fragment");
        for (uint32_t sid = 0; sid < plan_.shard_count; ++sid) {
            if (!ended(shards_[sid].assembler)) return false;
            tear(shards_[sid], sid, UINT64_MAX);
        }
        for (AofOrderDomain& domain : plan_.order_domains) {
            for (const auto& [slot, open] : domain.open)
                plan_.order_cut_records += open.records + open.controls;
            domain.open.clear();
        }
        for (Function& function : functions_) {
            if (function.domain == SIZE_MAX ||
                kept(plan_.order_domains[function.domain], function.slot))
                plan_.function_journal.push_back(std::move(function.payload));
        }
        for (const auto& [ticket, records] : undecided_) plan_.groups_skipped += records;
        if (plan_.ticket_floor == UINT64_MAX) return refuse("AOF group ticket space is exhausted");
        return true;
    }

private:
    // A unit (records of one command on one shard) is joined records followed by its end marker,
    // adjacent in its shard stream; one left open at a stream's end, or where the next process has gone on, is torn:
    // replay none.
    static constexpr uint64_t kJoined = uint64_t{1} << 63;
    struct Record {
        uint64_t at, group;
        AofRecordKind kind;
        uint8_t type;
    };
    struct Stream {
        RecordAssembler<kRecordHeaderBytes> assembler;
        uint64_t at = 0;  // where the next record begins
        size_t domain = SIZE_MAX;
        uint64_t open_unit = 0, open_start = 0, open_records = 0;
        size_t open_domain = 0;
    };
    struct Function {
        size_t domain;
        uint64_t slot;
        std::string payload;
    };
    struct ShardRecords {
        AofScan& scan;
        Stream& stream;
        uint32_t sid;
        bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
            if (!scan.bounds(h, total)) return false;
            const auto kind = static_cast<AofRecordKind>(h[4]);
            const bool map =
                kind == AofRecordKind::DatabaseMap || kind == AofRecordKind::GroupDatabaseMap;
            wanted =
                map ? std::min<uint64_t>(total, kRecordHeaderBytes + DatabaseMap::kPayloadBytes)
                    : kRecordHeaderBytes;
            return true;
        }
        bool record(const uint8_t* h, uint64_t total) { return scan.look(stream, sid, h, total); }
    };
    struct ControlRecords {
        AofScan& scan;
        bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
            if (!scan.bounds(h, total)) return false;
            wanted = total;
            return true;
        }
        bool record(const uint8_t* h, uint64_t total) { return scan.decide(h, total); }
    };

    bool refuse(const char* why) {
        error_ = why;
        return false;
    }
    bool bounds(const uint8_t* h, uint64_t& total) { return record_bounds(h, total, error_); }
    template <class Assembler>
    bool ended(const Assembler& assembler) {
        return assembler.whole() || refuse(assembler.in_header() ? "truncated AOF record"
                                                                 : "invalid AOF record lengths");
    }
    static bool kept(const AofOrderDomain& domain, uint64_t slot) {
#ifdef TOMO_AOF13_NC_NO_CUT
        // Negative-control image only: replay every record, as before strict13aof.
        (void)domain;
        (void)slot;
        return true;
#else
        return slot < domain.origin || slot <= domain.frontier;
#endif
    }
    static bool plain_kind(AofRecordKind kind) {
        return kind == AofRecordKind::Put || kind == AofRecordKind::Del ||
               kind == AofRecordKind::Flush || kind == AofRecordKind::DatabaseMap;
    }
    static bool group_kind(AofRecordKind kind) {
        return kind == AofRecordKind::GroupPut || kind == AofRecordKind::GroupDel ||
               kind == AofRecordKind::GroupDatabaseMap || kind == AofRecordKind::GroupFlush;
    }
    void commit(uint64_t ticket) {
        plan_.committed_groups.insert(ticket);
        undecided_.erase(ticket);
    }
    // A slot of the commit order has its record, or all of its unit. The frontier is the end of the run
    // without a gap that begins at the origin. What waits behind a gap waits here, and nothing else.
    void fill(AofOrderDomain& domain, uint64_t slot, uint64_t ticket, uint32_t controls) {
        if (kept(domain, slot)) {
            if (ticket) commit(ticket);
            return;
        }
        AofOrderDomain::Open& open = domain.open[slot];
        open.complete = true;
        open.controls += controls;
        if (ticket) open.tickets.push_back(ticket);
        for (auto next = domain.open.begin(); next != domain.open.end() && next->second.complete &&
                                              next->first == domain.frontier + 1;
             next = domain.open.erase(next)) {
            ++domain.frontier;
            for (uint64_t committed : next->second.tickets) commit(committed);
        }
    }

    // A record of a shard has gone by.
    bool look(Stream& stream, uint32_t sid, const uint8_t* h, uint64_t total) {
        const auto kind = static_cast<AofRecordKind>(h[4]);
        if (boot_ && h[14] >= boot_->databases) return refuse("AOF database is out of range");
        if (boot_ &&
            (kind == AofRecordKind::DatabaseMap || kind == AofRecordKind::GroupDatabaseMap) &&
            (sid != 0 || snapshot_get_u32(h + 8) ||
             snapshot_get_u64(h + 16) != DatabaseMap::kPayloadBytes ||
             !boot_->valid_map(h + kRecordHeaderBytes)))
            return refuse("invalid AOF database mapping");
        if (kind < AofRecordKind::Put || kind > AofRecordKind::GroupFlush)
            return refuse("unknown AOF record kind");
        const uint64_t group = snapshot_get_u64(h + 32);
        if (group_kind(kind) && !group) return refuse("AOF group fragment has no ticket");
        fresh_.push_back({stream.at, group, kind, h[5]});
        stream.at += total;
        return true;
    }

    // The unit that is open there has no end. Its records count as cut. Those behind the frontier are counted there.
    void tear(Stream& stream, uint32_t sid, uint64_t end) {
        const uint64_t slot = std::exchange(stream.open_unit, 0);
        if (!slot) return;
        plan_.order_torn[sid].emplace_back(stream.open_start, end);
        if (kept(plan_.order_domains[stream.open_domain], slot))
            plan_.order_cut_records += stream.open_records;
    }

    // Records after an OrderOrigin belong to its order domain. A slotted record (a strict plain
    // record's group field, a strict GCMT/abort/FUNCTION record's expire field) is replayed only inside
    // its domain's contiguous slot run [origin, frontier], or below the origin. Unslotted records and
    // every record of a file without OrderOrigin keep the rules of the default engine and of 1.1.7.
    bool apply(Stream& stream, uint32_t sid, const Record& record) {
        auto& domains = plan_.order_domains;
        while (stream.domain + 1 < domains.size() &&
               domains[stream.domain + 1].section_start[sid] <= record.at) {
            stream.domain++;
            // The first domain of a file begins with the file, every other one with a process.
            tear(stream, sid, domains[stream.domain].section_start[sid]);
        }
        const bool unit_end =
            record.kind == AofRecordKind::Timestamp && record.type == kAofUnitEndType;
        plan_.replayed_records++;
        if (stream.domain == SIZE_MAX || !record.group || !(plain_kind(record.kind) || unit_end)) {
            plan_.ticket_floor = std::max(plan_.ticket_floor, record.group);
            if (group_kind(record.kind) && !plan_.committed_groups.count(record.group))
                undecided_[record.group]++;
            return true;
        }
        AofOrderDomain& domain = domains[stream.domain];
        const uint64_t slot = record.group & ~kJoined;
        if (plain_kind(record.kind) && !kept(domain, slot)) domain.open[slot].records++;
        if (plain_kind(record.kind) && (record.group & kJoined)) {
            if (stream.open_unit != slot) {
                if (stream.open_unit) return refuse("interleaved AOF commit-order units");
                stream.open_unit = slot;
                stream.open_start = record.at;
                stream.open_domain = stream.domain;
                stream.open_records = 0;
            }
            stream.open_records++;
            return true;
        }
        if (unit_end) {
            if (stream.open_unit != slot)
                return refuse("AOF commit-order unit end without its records");
            stream.open_unit = 0;
        } else if (stream.open_unit) {
            return refuse("interleaved AOF commit-order units");
        }
        fill(domain, slot, 0, 0);  // a slot, not a ticket
        return true;
    }

    // A record of the writer's own stream. It has no part in a record larger than a frame.
    bool decide(const uint8_t* h, uint64_t) {
        const auto kind = static_cast<AofRecordKind>(h[4]);
        const uint32_t key_len = snapshot_get_u32(h + 8);
        const uint64_t payload_len = snapshot_get_u64(h + 16);
        const uint64_t slot = snapshot_get_u64(h + 24);
        const uint64_t group = snapshot_get_u64(h + 32);
        const uint8_t* payload = h + kRecordHeaderBytes + key_len;
        const size_t last = plan_.order_domains.size() - 1;  // SIZE_MAX without one
        const size_t domain = last != SIZE_MAX && slot && slot != UINT64_MAX ? last : SIZE_MAX;
        const bool first = std::exchange(origin_first_, false);
        if (kind == AofRecordKind::OrderOrigin)
            return (!key_len && !payload_len && group && first) ||
                   refuse("invalid AOF order origin");
        plan_.replayed_records++;
        if (kind == AofRecordKind::GroupAbort) {
            if (key_len || payload_len || domain == SIZE_MAX)
                return refuse("invalid AOF group abort record");
            fill(plan_.order_domains[domain], slot, 0, 0);
            if (group != UINT64_MAX) plan_.ticket_floor = std::max(plan_.ticket_floor, group);
            return true;
        }
        if (kind == AofRecordKind::FunctionRestore) {
            if (key_len || group) return refuse("invalid AOF FUNCTION record");
            if (domain != SIZE_MAX) fill(plan_.order_domains[domain], slot, 0, 1);
            functions_.push_back(
                {domain, slot, std::string(reinterpret_cast<const char*>(payload), payload_len)});
            return true;
        }
        if (kind != AofRecordKind::GroupCommit || key_len != 0 || !group || payload_len < 4)
            return refuse("invalid AOF GCMT record");
        const uint32_t count = snapshot_get_u32(payload);
        if (!count || payload_len != 4 + static_cast<uint64_t>(count) * 8)
            return refuse("invalid AOF GCMT participant vector");
        for (uint32_t index = 0; index < count; index++) {
            const uint32_t sid = snapshot_get_u32(payload + 4 + index * 8);
            const uint32_t sequence = snapshot_get_u32(payload + 8 + index * 8);
            if (sid >= plan_.shard_count) return refuse("AOF GCMT names a missing shard fragment");
            needed_[sid] = std::max<uint64_t>(needed_[sid], uint64_t{sequence} + 1);
            // Never so in a file as the writer makes it: the fragments of a group come first.
            if (needed_[sid] > plan_.next_sequence[sid]) behind_.push_back(sid);
        }
        if (!seen_tickets_.insert(group)) return refuse("duplicate AOF GCMT ticket");
        plan_.ticket_floor = std::max(plan_.ticket_floor, group);
        if (domain == SIZE_MAX)
            commit(group);
        else
            fill(plan_.order_domains[domain], slot, group, 1);
        return true;
    }

    AofReplayPlan& plan_;
    const BootRecovery* const boot_;
    std::string& error_;
    std::vector<Stream> shards_;
    std::vector<uint64_t>
        needed_;  // per shard: the sequence that a decided group must have reached
    std::vector<uint32_t> behind_;  // shards that were not there yet when such a decision came
    uint64_t partial_ = 0;          // shards in the middle of a record
    RecordAssembler<kRecordHeaderBytes> control_;
    bool origin_first_ = false;
    std::vector<Record> fresh_;
    Stream held_;
    TicketSet seen_tickets_;
    std::unordered_map<uint64_t, uint64_t>
        undecided_;  // group records whose decision has not come yet
    std::vector<Function> functions_;
};

}  // namespace

std::unique_ptr<AofReplayPlan> aof_read_plan(const char* path, uint32_t expected_shards,
                                             bool truncate_tail, bool& exists, std::string& warning,
                                             std::string& error,
                                             const std::vector<uint32_t>* initial_sequences,
                                             BootRecovery* boot) {
    exists = false;
    warning.clear();
    error.clear();
    const auto refuse = [&](const char* why) {
        if (error.empty()) error = why;
        return nullptr;
    };
    AofReadReport* const report = boot ? boot->report : nullptr;
    const auto unread = [&] {
        if (report) report->content = false;
        return refuse("short AOF read");
    };
    const int fd = ::open(path, (truncate_tail && !boot ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            if (boot) boot->pin(path, -1, error);
            return nullptr;
        }
        return refuse("could not open AOF");
    }
    exists = true;
    try {
        auto plan = std::make_unique<AofReplayPlan>();
        plan->file = std::make_shared<const RecoveryFile>(fd);
        struct stat st {};
        if (boot && !boot->pin(path, fd, error)) return nullptr;
        if (::fstat(fd, &st) != 0 || st.st_size < 0) return refuse("could not stat AOF");
        const uint64_t size =
            std::min(static_cast<uint64_t>(st.st_size), report ? report->limit : UINT64_MAX);
        RecoveryWindow file(*plan->file, size);
        const uint8_t* header = file.view(0, std::min<uint64_t>(size, kFileHeaderBytes));
        if (!header && size) return unread();
        // The file ends inside its own header: it was created and never begun. A kill between the two
        // system calls leaves that, and so does a power loss before the header reached the disk. No
        // frame can be in it. Where a torn tail may be cut, this is the shortest one: the increment
        // is empty, and the writer begins it anew in place (BootRecovery::finish). The plan says so
        // with a shard count of zero; whoever asked fills in what a header would have said.
        if (boot && truncate_tail && size < kFileHeaderBytes &&
            (!size ||
             std::memcmp(header, kFileMagic, std::min<uint64_t>(size, sizeof(kFileMagic))) == 0)) {
            boot->repair = 0;
            warning = "AOF increment ends inside its header after " + std::to_string(size) +
                      " bytes and is begun anew";
            return std::make_unique<AofReplayPlan>();
        }
        if (report) report->content = true;
        if (size < kFileHeaderBytes || std::memcmp(header, kFileMagic, sizeof(kFileMagic)) != 0 ||
            (snapshot_get_u32(header + 8) != 1 && snapshot_get_u32(header + 8) != 2) ||
            snapshot_get_u32(header + 12) != kFileHeaderBytes ||
            snapshot_get_u64(header + 64) != snapshot_checksum(header, 64))
            return refuse("invalid AOF header");
        if (report) report->content = false;
        plan->routing_version = snapshot_get_u32(header + 8);
        plan->shard_count = snapshot_get_u32(header + 16);
        if (!plan->shard_count || plan->shard_count > kMaxShards)
            return refuse("AOF shard count outside supported range");
        if (expected_shards != Config::kShardsAuto && plan->shard_count != expected_shards)
            return refuse("AOF shard count does not match --shards");
        plan->hash_kind = snapshot_get_u32(header + 20);
        if (plan->hash_kind > static_cast<uint32_t>(HashKind::SipHash12))
            return refuse("AOF uses an unknown hash kind");
        plan->hash_seed = snapshot_get_u64(header + 32);
        plan->sip_k0 = snapshot_get_u64(header + 40);
        plan->sip_k1 = snapshot_get_u64(header + 48);
        plan->frames.resize(plan->shard_count);
        if (initial_sequences && initial_sequences->size() != plan->shard_count)
            return refuse("AOF manifest increment start vector has the wrong shard count");
        if (initial_sequences)
            plan->next_sequence = *initial_sequences;
        else
            plan->next_sequence.assign(plan->shard_count, 0);

        AofScan scan(*plan, boot, error);
        uint64_t pos = kFileHeaderBytes, valid = kFileHeaderBytes;
        if (report) *report = {report->limit, pos, pos, true};
        // A record larger than a frame: its shard, and what goes back when its end is missing.
        struct {
            bool active = false;
            uint32_t sid = 0, sequence = 0;
            uint64_t file = 0;
            FrameIndex::Mark frames{};
        } large;
        bool torn = false;
        while (pos < size) {
            if (report) report->at = pos;
            if (size - pos < kFrameHeaderBytes) {
                torn = true;
                break;
            }
            const uint8_t* h = file.view(pos, kFrameHeaderBytes);
            if (!h) return unread();
            if (snapshot_get_u32(h) != kFrameTag || snapshot_get_u32(h + 20) != kFrameHeaderBytes ||
                snapshot_get_u64(h + 32) != snapshot_checksum(h, 32))
                return refuse("invalid AOF frame header");
            const uint32_t sid = snapshot_get_u32(h + 4);
            const bool control = sid == UINT32_MAX;
            const uint32_t sequence = snapshot_get_u32(h + 8);
            const uint32_t flags = snapshot_get_u32(h + 12);
            const uint32_t length = snapshot_get_u32(h + 16);
            const uint64_t checksum = snapshot_get_u64(h + 24);
            const uint64_t payload = pos + kFrameHeaderBytes;
            if ((!control && (sid >= plan->shard_count || sequence != plan->next_sequence[sid])) ||
                (control && (sequence != 0 || flags != 0))) {
                if (report && !control && sid < plan->shard_count &&
                    sequence > plan->next_sequence[sid])
                    report->good = std::min(report->good, scan.missing_from(sid));
                return refuse("invalid AOF shard frame sequence");
            }
            if (size - payload < length) {
                torn = true;
                break;
            }
            const uint8_t* bytes = file.view(payload, length);
            if (!bytes) return unread();
            if (checksum != snapshot_checksum(bytes, length))
                return refuse("invalid AOF frame checksum");
            if (control && large.active)
                return refuse("AOF control record interleaves a large record");
            if (!large.active) {
                if (flags & AofFrameLargeEnd)
                    return refuse("AOF large record ends without a begin");
                if (flags & AofFrameLargeBegin) {
                    large = {true, sid, sequence, pos, plan->frames[sid].mark()};
                    scan.hold(sid);
                }
            } else if (sid != large.sid || (flags & AofFrameLargeBegin)) {
                return refuse("interleaved AOF large record");
            }
            if (control) {
                if (!scan.control(bytes, length)) return nullptr;
            } else {
                if (!scan.shard(sid, bytes, length)) return nullptr;
                plan->next_sequence[sid]++;
                plan->frames[sid].add(payload, length);
            }
            pos = payload + length;
            if (flags & AofFrameLargeEnd) large.active = false;
            if (large.active) continue;
            valid = pos;
            if (!control && !scan.complete(sid)) return nullptr;
            if (report && scan.settled()) report->good = pos;
        }
        if (report && pos == size) report->at = large.active ? size : report->good;
        if (large.active) {
            plan->frames[large.sid].cut(large.frames);
            plan->next_sequence[large.sid] = large.sequence;
            scan.drop(large.sid);
            valid = large.file;
            torn = true;
        }
        if (torn) {
            if (!truncate_tail) return refuse("truncated AOF tail");
            if (boot)
                boot->repair = static_cast<off_t>(valid);
            else if (::ftruncate(fd, static_cast<off_t>(valid)) != 0)
                return refuse("could not truncate torn AOF tail");
            warning = "truncated AOF tail from " + std::to_string(size) + " to " +
                      std::to_string(valid) + " bytes";
        }
        if (!scan.finish()) {
            if (report) report->good = std::min(report->good, scan.missing_from());
            return nullptr;
        }
        return plan;
    } catch (const std::bad_alloc&) {
        if (report) report->content = false;
        error = "out of memory reading AOF";
        return nullptr;
    }
}

namespace {

// Counts what is still readable in a damaged file, for --check-aof. It decides nothing about the log.
struct SurveyRecords {
    AofLoss& loss;
    std::string ignored;
    bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
        wanted = kRecordHeaderBytes;
        return record_bounds(h, total, ignored);
    }
    bool record(const uint8_t* h, uint64_t) {
        const auto kind = static_cast<AofRecordKind>(h[4]);
        if (kind == AofRecordKind::GroupCommit)
            loss.groups.push_back(snapshot_get_u64(h + 32));
        else if (kind != AofRecordKind::Timestamp && kind != AofRecordKind::OrderOrigin &&
                 kind != AofRecordKind::GroupAbort)
            ++loss.records;
        return true;
    }
};

}  // namespace

// A frame is whole when both of its checksums hold. Between two whole frames the next one is looked for
// at every byte: what a damaged length says is not believed.
bool aof_survey(const char* path, uint64_t from, uint64_t behind, AofLoss& loss,
                std::string& error) try {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    struct stat st {};
    if (fd < 0 || ::fstat(fd, &st) != 0) {
        error = std::string("could not read ") + path + ": " + std::strerror(errno);
        if (fd >= 0) ::close(fd);
        return false;
    }
    const RecoveryFile opened(fd);
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    RecoveryWindow file(opened, size);
    struct Stream {
        RecordAssembler<kRecordHeaderBytes> assembler;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Stream> streams;
    SurveyRecords records{loss, {}};
    uint8_t tag[4];
    snapshot_put_u32(tag, kFrameTag);
    const auto unread = [&] {
        error = std::string("could not read ") + path;
        return false;
    };
    uint64_t pos = std::min(from, size);
    while (size - pos >= kFrameHeaderBytes) {
        // The header is looked at in a stretch that is in memory anyway.
        const size_t span =
            static_cast<size_t>(std::min<uint64_t>(kSnapshotChunkBytes, size - pos));
        const uint8_t* const bytes = file.view(pos, span);
        if (!bytes) return unread();
        const uint8_t* const h = std::search(bytes, bytes + span, tag, tag + sizeof(tag));
        const size_t skip =
            h == bytes + span ? span - (sizeof(tag) - 1) : static_cast<size_t>(h - bytes);
        if (skip) {
            loss.unreadable += skip;
            pos += skip;
            continue;
        }
        const uint32_t sid = snapshot_get_u32(h + 4), sequence = snapshot_get_u32(h + 8);
        const uint32_t length = snapshot_get_u32(h + 16);
        const uint64_t checksum = snapshot_get_u64(h + 24);
        const uint8_t* payload = nullptr;
        if (snapshot_get_u32(h + 20) == kFrameHeaderBytes &&
            snapshot_get_u64(h + 32) == snapshot_checksum(h, 32) &&
            length <= size - pos - kFrameHeaderBytes) {
            payload = file.view(pos + kFrameHeaderBytes, length);
            if (!payload) return unread();
            if (checksum != snapshot_checksum(payload, length)) payload = nullptr;
        }
        if (!payload) {
            ++loss.unreadable;
            ++pos;
            continue;
        }
        if (pos >= behind) loss.first_frame = std::min(loss.first_frame, pos);
        Stream& stream = streams[sid];
        // After a gap in its stream a record that was begun has lost its middle.
        if (sid != UINT32_MAX && sequence != stream.next) stream.assembler = {};
        stream.next = sequence + 1;
        if (!stream.assembler.feed(payload, length, records)) stream.assembler = {};
        pos += kFrameHeaderBytes + length;
    }
    loss.unreadable += size - pos;
    return true;
} catch (const std::bad_alloc&) {
    error = "out of memory reading the damaged part";
    return false;
}

namespace {

// Without a manifest nobody can say which files make up the log. One log needs none: the first boot
// creates <name>.1.incr.tomo, and until the first rewrite that file stands alone. Any other data
// file, a base or an increment with a record in it, belongs to a log whose manifest is gone, or to
// one that was being enabled or repaired when the process died. To start as if it were not there
// would answer a lost file with an empty dataset, or with the older one of a dump. Refuse, and name
// the files. (Redis starts empty here. The difference is documented.) An increment without a
// record is no evidence: the first rewrite creates its increment just before its manifest, and no
// record goes into it before that manifest is durable.
bool check_unlisted_files(const std::string& directory, const std::string& basename,
                          std::string& error) {
    DIR* dir = ::opendir(directory.c_str());
    if (!dir) {
        if (errno == ENOENT) return true;
        error = "could not inspect the append-only directory " + directory + ": " +
                std::strerror(errno);
        return false;
    }
    std::vector<std::string> found;
    bool refuse = false;
    int failed = 0;
    for (;;) {
        errno = 0;
        const dirent* entry = ::readdir(dir);
        if (!entry) {
            failed = errno;
            break;
        }
        const std::string name(entry->d_name);
        if (name.size() <= basename.size() || name.compare(0, basename.size(), basename) != 0 ||
            name[basename.size()] != '.')
            continue;
        const char* end = name.data() + name.size();
        uint64_t sequence = 0;
        const auto parsed = std::from_chars(name.data() + basename.size() + 1, end, sequence);
        if (parsed.ec != std::errc{}) continue;
        const std::string kind(parsed.ptr, end);
        const bool base = kind == ".base.tomo";
        if (!base && (kind != ".incr.tomo" || !increment_has_record(directory + "/" + name)))
            continue;
        refuse |= base || sequence != 1;
        found.push_back(name);
    }
    (void)::closedir(dir);
    if (failed) {
        error = "could not inspect the append-only directory " + directory + ": " +
                std::strerror(failed);
        return false;
    }
    if (!refuse) return true;
    std::sort(found.begin(), found.end());
    error = "the append-only directory " + directory + " holds data files, but the manifest " +
            basename + ".manifest that says how they belong together is missing:";
    for (const std::string& name : found) error += " " + name;
    error += ". Put the manifest back, or move these files away to start without them";
    return false;
}

}  // namespace

bool aof_read_recovery(const Config& config, uint32_t expected_shards,
                       std::unique_ptr<SnapshotLoadPlan>& base,
                       std::vector<std::unique_ptr<AofReplayPlan>>& increments,
                       std::string& warning, std::string& error, BootRecovery* boot) {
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
    AofManifestData local;
    auto& manifest = boot ? boot->manifest : local;
    bool manifest_exists = false;
    if (!read_manifest(manifest_path, manifest_exists, manifest, error, boot)) return false;
    if (!manifest_exists) {
        if (!check_unlisted_files(directory, basename, error)) return false;
        // The first increment describes itself. An increment beside it that a crash left without
        // a record is deleted by the writer before its name is used again.
        bool exists = false;
        std::string local_warning;
        auto plan = aof_read_plan(aof_file_path(config).c_str(), expected_shards, load_truncated,
                                  exists, local_warning, error, nullptr, boot);
        if (!error.empty()) return false;
        // A first increment without its header names no shard count and no hash keys: the
        // dataset is as fresh as with no file at all.
        if (plan && !plan->shard_count) plan.reset();
        if (boot && !exists) {
            // Snapshot import reserves generation one for its base and
            // never creates the legacy increment. That base was not there
            // a moment ago, and it must not appear before the import.
            const auto imported = directory + "/" + aof_base_name(basename, 1);
            if (!boot->pin(imported.c_str(), -1, error)) {
                error = "AOF manifest missing or inaccessible for snapshot import " + imported;
                return false;
            }
        }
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
        if (manifest.base_name != aof_base_name(basename, manifest.base_sequence)) {
            error = "AOF base generation does not match manifest";
            return false;
        }
        const std::string base_path = directory + "/" + manifest.base_name;
        base = snapshot_read_plan(base_path.c_str(), expected_shards, error, boot);
        if (!base) {
            if (error.empty()) error = "could not read AOF base snapshot";
            return false;
        }
        expected_shards = base->shard_count;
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
        if (entry.second != aof_segment_name(basename, entry.first) ||
            entry.first < manifest.base_sequence || entry.first == UINT64_MAX) {
            error = "AOF increment generation does not match manifest";
            return false;
        }
        if (index >= manifest.increment_starts.size() ||
            (expected_shards != Config::kShardsAuto &&
             manifest.increment_starts[index].size() != expected_shards)) {
            error = "AOF manifest increment start vector has the wrong shard count";
            return false;
        }
        bool exists = false;
        std::string local_warning;
        const bool last = index + 1 == manifest.increments.size();
        const std::vector<uint32_t>* initial = &manifest.increment_starts[index];
        if (index && *initial != increments.back()->next_sequence) {
            error = "AOF increment does not continue previous sequences";
            return false;
        }
        auto plan =
            aof_read_plan((directory + "/" + entry.second).c_str(), expected_shards,
                          last && load_truncated, exists, local_warning, error, initial, boot);
        if (!plan || !exists) {
            if (error.empty()) error = "AOF manifest increment file is missing";
            return false;
        }
        if (!plan->shard_count) {
            // The last increment ends inside its header (aof_read_plan). It continues the files
            // before it, and says about routing what they say; with none before it, what this
            // process will write into the new header.
            plan->shard_count = static_cast<uint32_t>(initial->size());
            plan->next_sequence = *initial;
            if (!increments.empty()) {
                const AofReplayPlan& before = *increments.back();
                plan->routing_version = before.routing_version;
                plan->hash_kind = before.hash_kind;
                plan->hash_seed = before.hash_seed;
                plan->sip_k0 = before.sip_k0;
                plan->sip_k1 = before.sip_k1;
            } else {
                plan->routing_version =
                    base ? base->routing_version : persistence_routing_version(plan->shard_count);
                plan->hash_kind = base ? base->hash_kind : static_cast<uint32_t>(g_hash_kind);
                plan->hash_seed = base ? base->hash_seed : g_hash_seed;
                plan->sip_k0 = base ? base->sip_k0 : g_sip_k0;
                plan->sip_k1 = base ? base->sip_k1 : g_sip_k1;
            }
        }
        expected_shards = plan->shard_count;
        // A legacy non-divisor stream can be followed by a v2 segment
        // after an upgrade. A writer never switches back to the old map.
        if (legacy_routing(plan->routing_version, expected_shards) &&
            ((base && !legacy_routing(base->routing_version, expected_shards)) ||
             (index && !legacy_routing(increments.back()->routing_version, expected_shards)))) {
            error = "inconsistent AOF routing generation";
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
            warning += entry.second +
                       ": commit-order cut: " + std::to_string(plan->order_cut_records) +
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

namespace {

// The second pass over one stream of a log, for one shard: its records become changes of the store.
class AofReplay {
public:
    AofReplay(const AofReplayPlan& plan, Server& server, Shard& shard, uint32_t source,
              const AofReload* reload, int64_t now, std::string& error)
        : plan_(plan),
          server_(server),
          shard_(shard),
          reload_(reload),
          error_(error),
          now_(now),
          source_(source),
          sid_(static_cast<uint32_t>(shard.id())),
          legacy_(legacy_routing(plan.routing_version, plan.shard_count)),
          live_(!reload || &reload->owner == &shard) {}

    bool feed(const uint8_t* bytes, uint64_t length) {
        return assembler_.feed(bytes, length, *this);
    }
    bool ended() const {
        if (assembler_.whole()) return true;
        error_ = assembler_.in_header() ? "truncated AOF record" : "invalid AOF record lengths";
        return false;
    }
    bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
        if (!record_bounds(h, total, error_)) return false;
        wanted = total;
        return true;
    }
    bool record(const uint8_t* h, uint64_t total) {
        const uint64_t pos = at_;
        at_ += total;
        const AofRecordKind kind = static_cast<AofRecordKind>(h[4]);
        const uint8_t type = h[5], encoding = h[6];
        const uint32_t key_len = snapshot_get_u32(h + 8);
        const uint64_t payload_len = snapshot_get_u64(h + 16);
        const int64_t expire = static_cast<int64_t>(snapshot_get_u64(h + 24));
        const uint64_t group = snapshot_get_u64(h + 32);
        // strict13aof: a plain record slotted in an order domain past the domain's
        // frontier is not replayed (aof_read_plan); everything else as before.
        const auto& domains = plan_.order_domains;
        while (domain_ + 1 < domains.size() && domains[domain_ + 1].section_start[source_] <= pos)
            domain_++;
        if (domain_ != SIZE_MAX) {
            const uint64_t slot = group & ~(uint64_t{1} << 63);
#ifdef TOMO_AOF13_NC_NO_CUT
            const bool cut = false;  // negative-control image only
#else
            const bool cut = true;
#endif
            // Past the frontier, or in a unit without its end marker.
            if (cut && slot &&
                (kind == AofRecordKind::Put || kind == AofRecordKind::Del ||
                 kind == AofRecordKind::Flush || kind == AofRecordKind::DatabaseMap) &&
                ((slot >= domains[domain_].origin && slot > domains[domain_].frontier) ||
                 (source_ < plan_.order_torn.size() &&
                  std::any_of(
                      plan_.order_torn[source_].begin(), plan_.order_torn[source_].end(),
                      [pos](const auto& torn) { return pos >= torn.first && pos < torn.second; }))))
                return true;
        }
        const uint8_t* data = h + kRecordHeaderBytes;
        const Slice key(reinterpret_cast<const char*>(data), key_len, h[14]);
        if (h[14] >= server_.cfg().databases) return refuse("AOF database is out of range");
        const Slice payload(reinterpret_cast<const char*>(data + key_len),
                            static_cast<uint32_t>(payload_len));
        if (kind == AofRecordKind::Timestamp || kind == AofRecordKind::GroupCommit) return true;
        if ((kind == AofRecordKind::GroupDatabaseMap || kind == AofRecordKind::GroupFlush ||
             kind == AofRecordKind::GroupPut || kind == AofRecordKind::GroupDel) &&
            !plan_.committed_groups.count(group))
            return true;
        if (kind == AofRecordKind::DatabaseMap || kind == AofRecordKind::GroupDatabaseMap) {
            const auto* map = reinterpret_cast<const uint8_t*>(payload.p);
            if (source_ != 0 || key_len || payload_len != DatabaseMap::kPayloadBytes ||
                (reload_ ? !DatabaseMap::loadable(map)
                         : sid_ == 0 && !server_.databases().restore(map)))
                return refuse("invalid AOF database mapping");
            if (reload_ && sid_ == 0) std::memcpy(reload_->map, map, DatabaseMap::kPayloadBytes);
            return true;
        }
        if (kind == AofRecordKind::Flush || kind == AofRecordKind::GroupFlush) {
            if (legacy_)
                legacy_recovery_flush(shard_, source_, plan_.shard_count, type == 1 ? key.ns : -1);
            else if (type == 1)
                multidb_flush(shard_, key.ns);
            else
                shard_.store().clear();
            return true;
        }
        const uint64_t hash = FlatStore::hash_key(key);
        const uint32_t destination = server_.router().shard_of(hash);
        if ((legacy_ ? legacy_shard(hash, plan_.shard_count) : destination) != source_)
            return refuse("AOF key is in the wrong shard stream");
        if (destination != sid_) return true;
        if (live_) cfgfix_delay_loaded_key();
        if (kind == AofRecordKind::Del || kind == AofRecordKind::GroupDel ||
            (expire >= 0 && expire < now_)) {
            shard_.store().erase(hash, key);
            return true;
        }
        if ((kind != AofRecordKind::Put && kind != AofRecordKind::GroupPut) ||
            type > static_cast<uint8_t>(Type::Stream))
            return refuse("invalid AOF value record");
        KvObj* object = nullptr;
        SnapshotHookStatus status;
#ifndef TOMO_FIXPACK_AOF_CONTROL
        if (shard_.store().can_load_fit_string(static_cast<Type>(type), encoding)) {
            object = shard_.store().make_set_string(key, payload, expire);
            status = object ? SnapshotHookStatus::Ok : SnapshotHookStatus::Oom;
        } else
#endif
        {
            status = snapshot_type_hooks(static_cast<Type>(type))
                         .load(key, encoding, expire, payload, shard_.type_limits(), 0, object);
        }
        if (status != SnapshotHookStatus::Ok || !object) return refuse(hook_error(status));
        // A loader does not ask for room. Per record: the streams of one shard take turns.
        const MemoryLimitLift saved_data(shard_.store());
        if (shard_.store().insert(hash, object) != FlatStore::InsertResult::Inserted) {
            kvobj_free(object);
            return refuse("could not insert AOF value");
        }
        shard_.store().note_loaded_object(hash, object);
        return true;
    }

private:
    bool refuse(const char* why) {
        error_ = why;
        return false;
    }
    const AofReplayPlan& plan_;
    Server& server_;
    Shard& shard_;
    const AofReload* const reload_;
    std::string& error_;
    RecordAssembler<kRecordHeaderBytes> assembler_;
    const int64_t now_;
    uint64_t at_ = 0;  // where the next record begins in the stream
    size_t domain_ = SIZE_MAX;
    const uint32_t source_, sid_;
    const bool legacy_, live_;
};

bool load_streams(const AofReplayPlan& plan, Server& server, const std::vector<Shard*>& shards,
                  std::string& error, const AofReload* reload) try {
    const int64_t now = now_realtime_ms();
    std::deque<AofReplay> replays;
    std::vector<uint32_t> sources;
    for (Shard* shard : shards) {
        const uint32_t sid = static_cast<uint32_t>(shard->id());
        if (sid >= plan.shard_count) {
            error = "AOF shard section is missing";
            return false;
        }
        if (sid == 0 && !reload)
            for (const auto& payload : plan.function_journal)
                if (!function_restore_journal(Slice(payload), error)) return false;
        shard->set_cached_now_ms(now);
        const RecoverySections range(plan.routing_version, plan.shard_count,
                                     reload ? reload->owner : *shard);
        for (uint32_t source = range.first; source < range.end; ++source) {
            replays.emplace_back(plan, server, *shard, source, reload, now, error);
            sources.push_back(source);
        }
    }
    if (!plan.feed(
            sources,
            [&](size_t i, const uint8_t* bytes, uint64_t length) {
                return replays[i].feed(bytes, length);
            },
            error))
        return false;
    for (const AofReplay& replay : replays)
        if (!replay.ended()) return false;
    for (Shard* shard : shards)
        if (!reload || &reload->owner == shard) shard->publish_size();
    return true;
} catch (const std::bad_alloc&) {
    error = "out of memory loading the AOF";
    return false;
}

}  // namespace

bool aof_load_shard(const AofReplayPlan& plan, Server& server, Shard& shard, std::string& error,
                    const AofReload* reload) {
    return load_streams(plan, server, {&shard}, error, reload);
}

// All shards of an owner at once, so that it goes through the file once.
bool aof_load_owned(const AofReplayPlan& plan, Server& server, ThreadCtx& owner,
                    std::string& error) {
    return load_streams(plan, server, {owner.shards().begin(), owner.shards().end()}, error,
                        nullptr);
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
    // A command's records on this shard replay whole or not at all.
    const bool unit = last - first >= step;
    if (unit) shard.store().aof().begin_unit();
    for (uint32_t arg = first; arg <= last; arg += step) {
        const Slice key = op.arg(arg);
        const uint64_t hash =
            arg == first && !op.local_xshard() ? op.hash : FlatStore::hash_key(key);
        ok &= shard.store().aof().record_post_image(shard.store(), hash, key, context);
        if (last - arg < step) break;
    }
    if (unit) ok &= shard.store().aof().end_unit(&context);
    return ok;
}

}  // namespace tomo
