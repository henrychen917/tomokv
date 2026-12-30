// How a boot, DEBUG RELOAD and DEBUG LOADAOF read the files that the writers made.
//
// Both kinds of file hold one stream of records per shard, cut into frames that lie between those of the
// other shards. A reader goes through the file twice. The first pass checks every frame and every record
// header and says whether the file can be used; of the contents it keeps only where each shard's frames
// are (FrameIndex). In the second pass every owner fetches the frames of its own shards, in the order of
// the file, and makes its values from them (read_streams). So neither pass holds more of the file than
// one frame, and one record of a stream that spans frames: the largest value there is, and not the
// length of the log, bounds what a boot needs beyond the data.
//
// The bytes are checked once. Between the passes nobody writes to what the index covers: a boot holds
// all its files pinned (BootRecovery), a base file never changes, and an increment only grows.
#pragma once
#include "../snapshot/format.h"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace tomo {

class RecoveryFile {
    int fd_;
public:
    explicit RecoveryFile(int fd) : fd_(fd) {}
    RecoveryFile(const RecoveryFile&) = delete;
    RecoveryFile& operator=(const RecoveryFile&) = delete;
    ~RecoveryFile() { ::close(fd_); }

    bool read(uint64_t at, uint8_t* out, size_t length) const {
        while (length) {
            const ssize_t n = ::pread(fd_, out, length, static_cast<off_t>(at));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += static_cast<uint64_t>(n);
            out += n;
            length -= static_cast<size_t>(n);
        }
        return true;
    }
};

// Goes through a file from front to back with one buffer, a frame of the writers long, or as long as
// what is asked for. A view holds until the next one.
class RecoveryWindow {
    const RecoveryFile& file_;
    const uint64_t size_;
    uint64_t begin_ = 0;
    std::vector<uint8_t> buffer_;
public:
    RecoveryWindow(const RecoveryFile& file, uint64_t size) : file_(file), size_(size) {}
    uint64_t size() const { return size_; }
    // The caller asks for no byte beyond the end. nullptr: the device does not give them.
    const uint8_t* view(uint64_t at, size_t length) {
        if (at < begin_ || at + length > begin_ + buffer_.size()) {
            const uint64_t end = begin_ + buffer_.size();
            const size_t keep = at >= begin_ && at < end ? static_cast<size_t>(end - at) : 0;
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(std::max<size_t>(length, kSnapshotChunkBytes), size_ - at));
            if (keep) std::copy(buffer_.end() - static_cast<ptrdiff_t>(keep), buffer_.end(), buffer_.begin());
            begin_ = at;
            buffer_.resize(want);
            if (!file_.read(at + keep, buffer_.data() + keep, want - keep)) return nullptr;
        }
        return buffer_.data() + (at - begin_);
    }
};

// Where the payloads of one stream lie in the file, in order. A small frame costs some bytes here, a full
// one no more: the distance from the last one's end and the length, seven bits to a byte.
class FrameIndex {
    std::vector<uint8_t> packed_;
    uint64_t end_ = 0, bytes_ = 0;

    void put(uint64_t value) {
        for (; value > 127; value >>= 7) packed_.push_back(static_cast<uint8_t>(value) | 128);
        packed_.push_back(static_cast<uint8_t>(value));
    }
public:
    struct Mark {
        size_t packed;
        uint64_t end, bytes;
    };
    void add(uint64_t at, uint64_t length) {
        put(at - end_);
        put(length);
        end_ = at + length;
        bytes_ += length;
    }
    uint64_t bytes() const { return bytes_; }  // the length of the stream
    Mark mark() const { return {packed_.size(), end_, bytes_}; }
    void cut(const Mark& to) {
        packed_.resize(to.packed);
        end_ = to.end;
        bytes_ = to.bytes;
    }
    class Cursor {
        const FrameIndex* index_;
        size_t next_ = 0;
        uint64_t end_ = 0;
        uint64_t get() {
            uint64_t value = 0;
            for (unsigned shift = 0;; shift += 7) {
                const uint8_t byte = index_->packed_[next_++];
                value |= uint64_t{byte & 127u} << shift;
                if (byte < 128) return value;
            }
        }
    public:
        uint64_t at = 0, length = 0;
        explicit Cursor(const FrameIndex& index) : index_(&index) {}
        bool next() {
            if (next_ == index_->packed_.size()) return false;
            at = end_ + get();
            length = get();
            end_ = at + length;
            return true;
        }
    };
};

// Takes a stream in pieces and hands on its records one by one. `Records` knows the format:
//   bool length(const uint8_t* header, uint64_t& total, uint64_t& wanted)
//   bool record(const uint8_t* bytes, uint64_t total)   after all of the record has gone by
// The first `wanted` bytes come in one piece, the others are passed over. False from either ends the
// reading; whoever says it leaves the reason.
template<uint32_t Header>
class RecordAssembler {
    std::vector<uint8_t> kept_;  // the beginning of a record whose end is in a later piece
    uint64_t seen_ = 0, total_ = 0, wanted_ = 0;  // of that record; total 0: its header is not whole
public:
    bool whole() const { return !seen_; }
    bool in_header() const { return seen_ && !total_; }

    template<class Records>
    bool feed(const uint8_t* bytes, uint64_t length, Records& records) {
        while (length) {
            if (!seen_ && length >= Header) {
                uint64_t total = 0, wanted = 0;
                if (!records.length(bytes, total, wanted)) return false;
                if (length >= total) {
                    if (!records.record(bytes, total)) return false;
                    bytes += total;
                    length -= total;
                    continue;
                }
            }
            const uint64_t end = total_ ? total_ : Header, keep = total_ ? wanted_ : Header;
            const uint64_t taken = std::min(end - seen_, length);
            if (seen_ < keep) kept_.insert(kept_.end(), bytes, bytes + std::min(taken, keep - seen_));
            seen_ += taken;
            bytes += taken;
            length -= taken;
            if (seen_ < end) return true;
            if (!total_) {
                if (!records.length(kept_.data(), total_, wanted_)) return false;
                kept_.reserve(wanted_);
                if (seen_ < total_) continue;
            }
            if (!records.record(kept_.data(), total_)) return false;
            std::vector<uint8_t>().swap(kept_);
            seen_ = total_ = wanted_ = 0;
        }
        return true;
    }
};

// Reads several streams of one file, always the frame that comes next in the file: whatever the number of
// streams, the device sees one pass from front to back. `feed(which, bytes, length)` gets the frames.
// Frames that lie close together come with one read: it goes on while no more than half of it is
// other people's, and up to the size of a full frame.
template<class Feed>
bool read_streams(const RecoveryFile& file, const std::vector<const FrameIndex*>& streams, Feed feed,
                  std::string& error) {
    struct Next {
        FrameIndex::Cursor cursor;
        size_t stream;
    };
    const auto later = [](const Next& a, const Next& b) {
        return a.cursor.at != b.cursor.at ? a.cursor.at > b.cursor.at : a.stream > b.stream;
    };
    std::vector<Next> heap;
    for (size_t i = 0; i < streams.size(); ++i) {
        Next next{FrameIndex::Cursor(*streams[i]), i};
        if (next.cursor.next()) heap.push_back(next);
    }
    std::make_heap(heap.begin(), heap.end(), later);
    struct Piece {
        uint64_t at, length;
        size_t stream;
    };
    std::vector<Piece> pieces;
    std::vector<uint8_t> buffer;
    while (!heap.empty()) {
        const uint64_t begin = heap.front().cursor.at;
        uint64_t end = begin, wanted = 0;
        pieces.clear();
        do {
            Next& next = heap.front();
            const uint64_t to = std::max(end, next.cursor.at + next.cursor.length);
            // An old layout can give one frame to several of the owner's shards.
            const uint64_t more = to - std::max(end, std::min(to, next.cursor.at));
            if (!pieces.empty() &&
                (to - begin > kSnapshotChunkBytes || to - begin > 2 * (wanted + more)))
                break;
            pieces.push_back({next.cursor.at, next.cursor.length, next.stream});
            end = to;
            wanted += more;
            std::pop_heap(heap.begin(), heap.end(), later);
            if (heap.back().cursor.next())
                std::push_heap(heap.begin(), heap.end(), later);
            else
                heap.pop_back();
        } while (!heap.empty());
        buffer.resize(end - begin);
        if (!file.read(begin, buffer.data(), buffer.size())) {
            error = "could not read the recovery file again";
            return false;
        }
        for (const Piece& piece : pieces)
            if (!feed(piece.stream, buffer.data() + (piece.at - begin), piece.length)) return false;
    }
    return true;
}

// The streams of one file, one per shard.
struct RecoveryStreams {
    std::shared_ptr<const RecoveryFile> file;
    std::vector<FrameIndex> frames;
    // Without a file, the bytes themselves: from a test, and from DEBUG RELOAD NOFLUSH once it has given
    // the records other databases.
    std::vector<std::vector<uint8_t>> sections;

    // `feed(i, bytes, length)` gets the stream sources[i], all of them in one pass over the file.
    template<class Feed>
    bool feed(const std::vector<uint32_t>& sources, Feed feed, std::string& error) const {
        if (!file) {
            for (size_t i = 0; i < sources.size(); ++i)
                if (sources[i] < sections.size() &&
                    !feed(i, sections[sources[i]].data(), sections[sources[i]].size()))
                    return false;
            return true;
        }
        std::vector<const FrameIndex*> streams;
        for (uint32_t source : sources) streams.push_back(&frames[source]);
        return read_streams(*file, streams, feed, error);
    }
};

// Tickets of groups. One counter gives them out, so 64 neighbours share a word.
class TicketSet {
    std::unordered_map<uint64_t, uint64_t> words_;
    size_t size_ = 0;
public:
    // False: it was there already.
    bool insert(uint64_t ticket) {
        uint64_t& word = words_[ticket >> 6];
        const uint64_t bit = uint64_t{1} << (ticket & 63);
        const bool fresh = !(word & bit);
        word |= bit;
        size_ += fresh;
        return fresh;
    }
    size_t size() const { return size_; }
    size_t count(uint64_t ticket) const {
        const auto word = words_.find(ticket >> 6);
        return word != words_.end() && word->second >> (ticket & 63) & 1;
    }
    bool empty() const { return !size_; }
};

}  // namespace tomo
