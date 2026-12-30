// Per-connection protocol state, read storage, reply buffers and send segments used by IoLoop
// and WbEngine. One IO owner parses and sends at a time; migration changes ownership after the
// relevant protocol/transport drains. Pack receive/send scalars together and keep per-operation
// output/atomic-group counters off the executor-facing completion-routing cache line.
//
// Workers touch the finite output debit, ROB Op state/replies, argv slices into rbuf_, reserved direct-reply bytes in
// buf_[], and the executor-facing tail line: completion routing uses retire_queued_, wb_slot_,
// ifid_thread_ and id_, and WATCH uses its reference/generation/dirty atomics. Every other Client
// scalar is single-writer IO-owner state; executors take connection facts from the Op snapshot,
// never those fields. Op::state's release Done store publishes reply bytes to Rob::drain's acquire.
//
// The live suffix can move. Each earlier block is immutable through the
// last ROB id using it, including the complete but unpublished next frame.
// Raw kernel receives are fenced separately from these application pins.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <limits>
#include <memory>
#include <utility>
#include <vector>
#include <sys/socket.h>
#include <sys/uio.h>
#include "../base/test_point.h"
#include "multi_gate.h"
#include "rob.h"
#include "resp.h"
#include "recv_blocks.h"
#include "../base/slice.h"
#if TOMO_STRICT_BUILD
#include "../core/order_watermark.h"
#endif

namespace tomo {

class Client;
struct NotifyPlace;
// Only the connection's IO changes this window. A unit sure to end still holds its place until the
// home has posted the deliveries. The last such unit also orders the next command of the connection.
struct NotifyAhead {
    std::shared_ptr<NotifyPlace> sure;
    struct Pending {
        std::shared_ptr<NotifyPlace> place;
        size_t events;
    };
    std::vector<Pending> pending;
    size_t events = 0, clear_at = 0;
    void clear_ended();
    // The connection itself, while it takes no write (IoLoop::notify_window_full). Empty once it is gone.
    std::shared_ptr<Client*> held;
    ~NotifyAhead() {
        if (held) *held = nullptr;
    }
};
struct MultiSession;
void multi_session_destroy(MultiSession* session);
// What the last EXECs of a connection left for the next one. True if there was any.
bool multi_release_idle(MultiSession* session);
bool multi_session_active(const Client& client);

// kRobWindow is defined by net/rob.h (included above), beside the ring that is sized from it.
// Each output buffer has 512 inline bytes and grows on demand. clear() keeps the allocation,
// so a connection retains its working capacity rather than carrying 32 KiB of inline staging.
inline constexpr size_t kWbufInline = 512;
// Largest single send the kernel accepts (Linux MAX_RW_COUNT); a CQE res is an int. Caps every
// legacy send request and the segment iovec window alike.
struct SendLimits {
    uint32_t vectors, bytes;
};

inline const SendLimits& send_limits() {
    // Also used by serverless tests and each embedded engine. Discover once
    // outside the submit loop. An unknown limit admits a minimal prefix.
    static const SendLimits limits = [] {
        const long cap = ::sysconf(_SC_IOV_MAX);
        const long page = ::sysconf(_SC_PAGESIZE);
        constexpr uint32_t max = std::numeric_limits<int>::max();
        return SendLimits{
            cap > 0 && cap <= max ? uint32_t(cap) : 1u,
            page > 0 && page <= max && !(page & (page - 1)) ? max & ~uint32_t(page - 1) : 1u};
    }();
    return limits;
}

// The per-issuer spare owns only unused vectors. Each submission moves
// ownership to its Client until the kernel is finished with the msghdr.
// A joined shutdown can return the vectors on a different thread.
struct SendVectorSpare {
    iovec* spare = nullptr;
    ~SendVectorSpare() {
        if (spare) output_limit::free_block(spare);
    }
    static SendVectorSpare& local() {
        static thread_local SendVectorSpare cache;
        return cache;
    }
    [[gnu::noinline]] static iovec* acquire(uint32_t cap) {
        if (auto* p = std::exchange(local().spare, nullptr)) return p;
        if (cap > SIZE_MAX / sizeof(iovec)) return nullptr;
        return static_cast<iovec*>(output_limit::allocate(sizeof(iovec) * cap));
    }
    [[gnu::noinline]] static void recycle(iovec* p) {
        auto& cache = local();
        if (cache.spare)
            output_limit::free_block(p);
        else
            cache.spare = p;
    }
};

// Connection-lived database selection. ConnLocal session commands run on the IO owner, and
// the parser captures the selected database into each Op for handlers. No synchronization lives
// in Session; its caller supplies connection ownership.
struct Session {
    uint32_t db_index = 0;
};

// Independent mechanisms hold bits in the parse barrier; each release clears its own claim.
// Blocking dispatch requires an empty ROB and ends parsing, so no older/younger op surrounds it;
// unconditional barrier-producing dispatches also stop the pass. Separate owner bits preserve
// outstanding claims even if those dispatch guards change or a debug hold overlaps quiescence.
// The mask shares the existing packed IO flag run. Publish is a conditional owner:
// the parser may admit another publication, but holds every other valid command.
// A new owner needs a distinct bit acquired where it parks the connection, not another owner's bit.
enum class BarrierOwner : uint16_t {
    Scatter = 1u << 0,   // two-hop store / all-shards fan-out; io_loop.h nonblocking_dispatch
    Blocking = 1u << 1,  // BLPOP-family, and the move scatter blocking_resume_move converts it into
    Wait = 1u << 2,      // deferred WAIT parked on its own deadline
    Exec = 1u << 3,      // EXEC fan-out; multi.inc
    PubSub = 1u << 4,    // (P|S)(UN)SUBSCRIBE transition awaiting its channel homes
    Climon = 1u << 5,    // CLIENT UNBLOCK (remote owner), CLIENT LIST / CLIENT KILL fan-out
    Sleep = 1u << 6,     // deferred DEBUG SLEEP connection timer
    // Test-only, and deliberately NOT released by the quiescence backstop -- it exists to hold the
    // barrier PAST ROB quiescence, which is the state no production sequence can currently produce
    // and the one the owner-scoped release must survive. Armed only by DEBUG BARRIER-HOLD.
    Debug = 1u << 7,
    Broad = 1u << 8,        // relaxed asynchronous broad command; retirement backstop
    Publish = 1u << 9,      // relaxed publication batch; released by its last home result
    BusyEscape = 1u << 10,  // strict escape completed behind an unfinished prefix
};

enum class SegmentKind : uint8_t { Buf = 0, Borrow = 1, Static = 2, Frame = 3 };

// A descriptor names a dedicated buffer, a slice of a shared framing block,
// a shard loan or static bytes. Only the queue owns the lifetime obligation.
struct ReplySegment {
    // Only a loan names a shard. Tags below -2 encode a byte offset
    // into a shared, IO-owned block of framing bytes.
    const char* ptr = nullptr;
    uint32_t len = 0;
    int32_t shard = -1;

    ReplySegment() = default;
    ReplySegment(SegmentKind kind, const char* p, uint32_t n, int32_t owner)
        : ptr(p),
          len(n),
          shard(kind == SegmentKind::Borrow ? owner
                : kind == SegmentKind::Buf  ? -2
                                            : -1) {}
    SegmentKind kind() const {
        return shard >= 0    ? SegmentKind::Borrow
               : shard == -1 ? SegmentKind::Static
               : shard == -2 ? SegmentKind::Buf
                             : SegmentKind::Frame;
    }
};
static_assert(sizeof(ReplySegment) == 16);

// Metadata stays inline for the common [header, value, CRLF] case. BUF payloads own independent
// blocks because queue growth and continued retirement must never move bytes named by an in-flight
// sendmsg. BORROW and STATIC payloads are non-owning under their respective lifetime protocols.
// The connection owner serializes mutation. consume/release_all/truncate return Borrows through
// the supplied callback. Destruction alone frees owned blocks and metadata.
// Callers must preserve in-flight iovec payloads. A failed append preserves the old prefix and
// does not take ownership of a loan. The caller must handle the false result.
template <uint32_t Inline, size_t MaxSegmentBytes = UINT32_MAX>
class SegmentQueue {
    static_assert(MaxSegmentBytes > 0 && MaxSegmentBytes <= UINT32_MAX);

public:
    SegmentQueue() = default;
    ~SegmentQueue() {
        clear_without_releases();
        if (segs_ != inline_) output_limit::free_block(segs_);
    }
    SegmentQueue(const SegmentQueue&) = delete;
    SegmentQueue& operator=(const SegmentQueue&) = delete;

    bool empty() const { return size_ == 0; }
    size_t retained_metadata_bytes() const {
        return segs_ == inline_ ? 0 : cap_ * sizeof(ReplySegment);
    }
    // borrowed storage still names an executor and must be released first.
    bool has_borrow() const {
        for (uint32_t i = 0; i < size_; ++i)
            if (segs_[head_ + i].kind() == SegmentKind::Borrow) return true;
        return false;
    }
    uint32_t size() const { return size_; }
    uint64_t byte_size() const { return bytes_; }
    // What this queue keeps in memory: its own blocks, and the values that its replies have on
    // loan, which nobody can free before they are sent.
    size_t allocated_bytes() const {
        return owned_ + (segs_ == inline_ ? 0 : output_limit::allocated(segs_));
    }
    // Of that, the values on loan. A walk, for the rounds of a shortage only.
    size_t lent_bytes() const {
        size_t bytes = 0;
        for (uint32_t i = 0; i < size_; ++i)
            if (segs_[head_ + i].kind() == SegmentKind::Borrow) bytes += segs_[head_ + i].len;
        return bytes;
    }
    // Reclaim on the cold idle audit only, independently of the send buffers.
    bool release_empty_metadata() {
        if (size_ || segs_ == inline_) return false;
        output_limit::free_block(segs_);
        segs_ = inline_;
        cap_ = Inline;
        ++reply_retention_releases;
        return true;
    }
    bool adopt(char* p, uint32_t n) { return push(ReplySegment{SegmentKind::Buf, p, n, -1}); }

private:
    struct FrameBlock {
        uint32_t refs, used, capacity;
        char* data() { return reinterpret_cast<char*>(this + 1); }
    };
    static constexpr int32_t frame_tag = -3;
    static constexpr uint32_t max_frame =
        sizeof("$\r\n\r\n") - 1 + std::numeric_limits<uint32_t>::digits10 + 1;
    static constexpr uint32_t max_span = INT32_MAX + frame_tag;
    static FrameBlock* frame_block(const ReplySegment& s) {
        const auto offset = frame_tag - s.shard;
        return reinterpret_cast<FrameBlock*>(const_cast<char*>(s.ptr) - offset) - 1;
    }

    // A standalone header or a delimiter starts a new descriptor. Appending
    // the next header behind that delimiter only extends the descriptor.
    // Published iovecs already contain their own lengths and no byte they
    // name is ever changed. Partial consumption keeps the original base.
    bool frame_piece(FrameBlock& block, const char* a, size_t an, const char* b, size_t bn,
                     ReplySegment* extend) {
        char* dest = block.data() + block.used;
        const uint32_t n = an + bn;
        if (extend) {
            extend->len += n;
            bytes_ += n;
        } else {
            ReplySegment part;
            part.ptr = dest;
            part.len = n;
            part.shard = frame_tag - int32_t(block.used);
            if (!push(part)) return false;
            ++block.refs;
        }
        if (an) std::memcpy(dest, a, an);
        if (bn) std::memcpy(dest + an, b, bn);
        block.used += n;
        return true;
    }

public:
    bool append_loan_header(const char* a, size_t an, const char* b, size_t bn, uint32_t loans,
                            bool join) {
        // Reserve space for the CRLF, including at the very end of a run.
        // A mixed MGET can include ordinary copied bulks before this header.
        size_t n;
        if (__builtin_add_overflow(an, bn, &n) || !n || n > max_span - 2 || n + 2 > MaxSegmentBytes)
            return append_buf(a, an, b, bn);
        if (join && size_) {
            auto& last = segs_[head_ + size_ - 1];
            if (last.kind() == SegmentKind::Frame) {
                auto* block = frame_block(last);
                if (last.ptr + last.len == block->data() + block->used &&
                    block->capacity - block->used >= n + 2 && last.len + n <= MaxSegmentBytes)
                    return frame_piece(*block, a, an, b, bn, &last);
            }
        }
        // The first prefix can include ordinary bytes. Allow one maximum
        // bulk frame per outstanding GET or consecutive MGET loan.
        const auto span = std::min<uint64_t>(max_span, n + 2 + uint64_t(loans) * max_frame);
        // The next block of a connection that has nothing else to send is a buffer it works in.
        void* p = output_limit::allocate(sizeof(FrameBlock) + span, !size_);
        if (!p) return false;
        auto* block = new (p) FrameBlock{0, 0, uint32_t(span)};
        if (!frame_piece(*block, a, an, b, bn, nullptr)) {
            output_limit::free_block(p);
            return false;
        }
        owned_ += output_limit::allocated(block);
        return true;
    }

    bool append_loan_crlf() {
        static constexpr char end[] = {'\r', '\n'};
        if (size_ >= 2) {
            const auto& header = segs_[head_ + size_ - 2];
            if (header.kind() == SegmentKind::Frame &&
                segs_[head_ + size_ - 1].kind() == SegmentKind::Borrow) {
                auto* block = frame_block(header);
                if (block->capacity - block->used >= sizeof(end))
                    return frame_piece(*block, end, sizeof(end), nullptr, 0, nullptr);
            }
        }
        return append_static(end, sizeof(end));
    }

    bool append_buf(const char* ptr, size_t len) { return append_buf(ptr, len, nullptr, 0); }

    bool append_buf(const char* a, size_t an, const char* b, size_t bn) {
        // Keep a two-piece frame together when it fits. On a split, every new segment is
        // owned, so rolling back this append can never release a pre-existing loan.
        size_t length;
        if (__builtin_add_overflow(an, bn, &length) || length > PTRDIFF_MAX ||
            (length && (length - 1) / MaxSegmentBytes >= UINT32_MAX - size_))
            return false;
        const uint32_t keep = size_;
        while (an || bn) {
            const size_t first = std::min(an, MaxSegmentBytes);
            const size_t second = std::min(bn, MaxSegmentBytes - first);
            const size_t total = first + second;
            char* copy = static_cast<char*>(output_limit::allocate(total, !size_));
            if (!copy || !push({SegmentKind::Buf, copy, static_cast<uint32_t>(total), -1})) {
                if (copy) output_limit::free_block(copy);
                truncate(keep, [](int32_t, const char*) { std::abort(); });
                return false;
            }
            if (first) {
                std::memcpy(copy, a, first);
                a += first;
                an -= first;
            }
            if (second) {
                std::memcpy(copy + first, b, second);
                b += second;
                bn -= second;
            }
        }
        return true;
    }

    bool append_borrow(const char* ptr, uint32_t len, int32_t shard) {
        return shard >= 0 && push(ReplySegment{SegmentKind::Borrow, ptr, len, shard});
    }
    bool append_static(const char* ptr, uint32_t len) {
        return push(ReplySegment{SegmentKind::Static, ptr, len, -1});
    }
    uint32_t build_iov(iovec* out, uint32_t cap, uint32_t byte_cap, bool& has_borrow,
                       uint32_t& bytes) const {
        uint32_t n = 0;
        bytes = 0;
        has_borrow = false;
        for (uint32_t i = 0; i < size_ && n < cap && bytes < byte_cap; i++) {
            const ReplySegment& s = segs_[head_ + i];
            const uint32_t off = i == 0 ? offset_ : 0;
            if (off >= s.len) continue;
            const uint32_t len = std::min(s.len - off, byte_cap - bytes);
            out[n].iov_base = const_cast<char*>(s.ptr + off);
            out[n].iov_len = len;
            has_borrow |= s.kind() == SegmentKind::Borrow;
            bytes += len;
            n++;
        }
        return n;
    }
    template <typename ReleaseFn>
    uint64_t consume(uint32_t bytes, ReleaseFn&& release) {
        uint64_t borrowed = 0;
        while (bytes && size_) {
            ReplySegment& s = segs_[head_];
            const uint32_t avail = s.len - offset_;
            const uint32_t take = std::min(bytes, avail);
            if (s.kind() == SegmentKind::Borrow) borrowed += take;
            bytes_ -= take;
            offset_ += take;
            bytes -= take;
            if (offset_ != s.len) break;
            if (s.kind() == SegmentKind::Borrow) release(s.shard, s.ptr);
            pop_front();
        }
        return borrowed;
    }

    template <typename ReleaseFn>
    void release_all(ReleaseFn&& release) {
        for (uint32_t i = 0; i < size_; i++) {
            ReplySegment& s = segs_[head_ + i];
            if (s.kind() == SegmentKind::Borrow) release(s.shard, s.ptr);
            drop_storage(s);
        }
        head_ = size_ = offset_ = 0;
        bytes_ = 0;
    }

    // Drop segments from the TAIL back to `keep` entries; returns the bytes removed. Only ever
    // applied to segments appended since the last pump: the iovec window is built from the head
    // at pump time and pump never runs while a send is in flight, so nothing appended afterwards
    // can be named by the kernel. A partially sent head is by definition older than any such
    // segment -- the abort is the invariant, not a code path.
    template <typename ReleaseFn>
    uint64_t truncate(uint32_t keep, ReleaseFn&& release) {
        uint64_t bytes = 0;
        while (size_ > keep) {
            ReplySegment& s = segs_[head_ + size_ - 1];
            if (size_ == 1 && offset_) std::abort();
            bytes += s.len;
            if (s.kind() == SegmentKind::Borrow) release(s.shard, s.ptr);
            drop_storage(s);
            size_--;
        }
        bytes_ -= bytes;
        if (!size_) head_ = offset_ = 0;
        return bytes;
    }

private:
    bool push(const ReplySegment& s) {
        if (size_ == cap_ - head_ && !make_tail_room()) return false;
        if (s.kind() == SegmentKind::Borrow) owned_ += s.len;
        if (s.kind() == SegmentKind::Buf) owned_ += output_limit::allocated(s.ptr);
        // Each factor is bounded by UINT32_MAX, including at the last push.
        bytes_ += s.len;
        segs_[head_ + size_++] = s;
        return true;
    }

    [[gnu::noinline]] bool make_tail_room() {
        if (head_) {
            std::memmove(segs_, segs_ + head_, size_ * sizeof(ReplySegment));
            head_ = 0;
            return true;
        }
        uint32_t ncap;
        size_t bytes;
        if (__builtin_mul_overflow(cap_, 2, &ncap) ||
            __builtin_mul_overflow(ncap, sizeof(ReplySegment), &bytes))
            return false;
        auto* next = static_cast<ReplySegment*>(output_limit::allocate(bytes));
        if (!next) return false;
        std::memcpy(next, segs_, size_ * sizeof(ReplySegment));
        if (segs_ != inline_) output_limit::free_block(segs_);
        segs_ = next;
        cap_ = ncap;
        return true;
    }

    void drop_storage(const ReplySegment& s) {
        if (s.kind() == SegmentKind::Buf) {
            owned_ -= output_limit::allocated(s.ptr);
            output_limit::free_block(s.ptr);
        } else if (s.kind() == SegmentKind::Frame) {
            auto* block = frame_block(s);
            if (!--block->refs) {
                owned_ -= output_limit::allocated(block);
                output_limit::free_block(block);
            }
        } else if (s.kind() == SegmentKind::Borrow) {
            owned_ -= s.len;
        }
    }

    void pop_front() {
        ReplySegment& s = segs_[head_];
        drop_storage(s);
        head_++;
        size_--;
        offset_ = 0;
        if (!size_) head_ = 0;
    }

    void clear_without_releases() {
        for (uint32_t i = 0; i < size_; i++) {
            ReplySegment& s = segs_[head_ + i];
            drop_storage(s);
        }
        head_ = size_ = offset_ = 0;
    }

private:
    ReplySegment inline_[Inline];
    uint64_t bytes_ = 0;  // exact unconsumed logical bytes, including outstanding sends
    size_t owned_ = 0;    // entire blocks and entire loans, even on a partially consumed head
    ReplySegment* segs_ = inline_;
    uint32_t head_ = 0;  // segment index at the wire frontier
    uint32_t size_ = 0;
    uint32_t cap_ = Inline;
    uint32_t offset_ = 0;  // byte offset within head_; only the head may be partial
};

// Owns receive storage, ROB chunks, output buffers/segments and its MultiSession; fd close and
// TLS-slot destruction belong to IoLoop. The IO owner mutates cursors; joined shutdown may
// drain/reclaim remaining clients after issuer cancellation. Dispatched workers
// hold pinned argv/direct-reply ranges and publish completion through Op::state. set_ifid_thread
// release-publishes an ownership change, paired with ifid_thread's acquire. ROB capacity and
// read_space enforce input back-pressure; safe_to_release also waits for IO, retire posts and WATCH
// references. Admission checks rbuf before attachment. Failed growth preserves pinned storage.
// safe_to_release is only one part of the lifetime fence described below.
class Client {
public:
#if TOMO_STRICT_BUILD
    uint64_t& strict_last_nb() { return strict_last_nb_; }
    std::atomic<uint64_t>& strict_progress() { return strict_progress_; }
    std::atomic<uint64_t>& strict_sleepers(unsigned word) { return strict_sleepers_[word]; }
    static constexpr size_t strict_progress_offset();
    static constexpr size_t strict_tail_offset();
#endif
    explicit Client(int fd) : fd_(fd) {
#if TOMO_STRICT_BUILD
        strict_reset();
#endif
        if (rcap_) {
            rbuf_ = static_cast<char*>(std::malloc(kRbufInitial));
            if (rbuf_) rcap_->capacity = kRbufInitial;
        }
    }
    ~Client() {
        if (has_external_iov()) output_limit::free_block(send_msg_.msg_iov);
        multi_session_destroy(multi_session_);
        std::free(rbuf_);
    }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // The output limits count a loan's unsent wire length, and a direct reply already occupies
    // buf_. A value on loan is stored memory, but it is this client that keeps it: while the
    // reply is unsent the value cannot be freed, whatever happens to its key. So it counts as
    // memory of the client too, like the copy that Redis would make, and `maxmemory-clients`
    // sees a client that leaves large replies unread.
    size_t allocated_bytes() const {
        // The receive block in use, and the older ones that running commands still read.
        const size_t receive =
            client_storage::heap(rbuf_) +
            (rcap_ ? client_storage::allocation(sizeof(ReceiveStorage)) + rcap_->held : 0);
        return client_storage::allocation(sizeof(Client)) + receive +
               client_storage::heap(multibulk_.args) + rob_.allocated_bytes() +
               allocated_staging_bytes();
    }

    // The arenas of its commands in flight that touch several shards (xshard_prepare). They count
    // as its memory from there until the command retires.
    uint64_t arena_bytes() const { return rcap_ ? rcap_->arenas : 0; }
    void charge_arena(uint64_t bytes) {
        if (rcap_) rcap_->arenas += bytes;
    }
    void release_arena(uint64_t bytes) {
        if (rcap_ &&
            !tomokv_accounting::take_off(rcap_->arenas, bytes, "command memory of a client"))
            output_.broken();
    }

    int fd() const { return fd_; }
    int replace_fd(int replacement) {
        const int previous = fd_;
        fd_ = replacement;
        return previous;
    }

    // ---- read side -----------------------------------------------------------------------------
    char* rbuf() { return rbuf_; }
    uint32_t rlen() const { return rlen_; }
    uint32_t rpos() const { return rpos_; }
    size_t rcap() const { return rcap_ ? rcap_->capacity : 0; }
    // The IO cursor has three disjoint states. Inline progress fits below
    // kProtoInlineMaxSize. A partial and a parked complete RESP array never
    // coexist, so the latter can reuse the frontier allocation and lifetime.
    static constexpr uint32_t kParkedHead = kRespMultibulkPending >> 1;
    static constexpr uint32_t kFramed = kParkedHead >> 1;
    static_assert(kFramed > kProtoInlineMaxSize);
    bool has_frame() const { return inline_scanned_ == kFramed || has_parked_head(); }
    bool has_parked_head() const { return inline_scanned_ == kParkedHead; }
    void mark_parked_head() {
        // A scatter caller can supply a complete RESP range directly.
        // Never expose a cached plan without first owning its bytes.
        if (!has_frame()) {
            if (!multibulk_.next || multibulk_.next > rlen_ - rpos_) std::abort();
            frame_at(rpos_ + multibulk_.next);
        }
        inline_scanned_ = kParkedHead;
    }
    [[gnu::noinline]] void discard_parked_head() {
        if (!has_parked_head()) return;
        inline_scanned_ = kFramed;
        multibulk_.finish();
    }
    [[gnu::always_inline]] void advance_parse(uint32_t n) {
        if (__builtin_expect(has_parked_head(), false)) discard_parked_head();
        // Successful framing already advanced the cursor. Empty lines
        // and terminal protocol errors bypass the framing step.
        if (inline_scanned_ == kFramed) {
            n = rcap_->head.length;
            rcap_->head = {};
        } else
            rpos_ += n;
        inline_scanned_ = 0;
        rcap_->partial = 0;
        rcap_->credit.admit(n, rpos_ < rlen_ || msr_held(), rcap_->batch);
    }
    uint32_t& inline_scanned() { return inline_scanned_; }
    bool multibulk_pending() const { return inline_scanned_ & kRespMultibulkPending; }
    RespFrontier& multibulk_frontier() { return multibulk_; }
    void suspend_multibulk() { inline_scanned_ = kRespMultibulkPending; }
    [[gnu::noinline, gnu::cold]] ParseResult resume_multibulk(uint32_t& pos, Op& op,
                                                              const char** err,
                                                              uint64_t max_multibulk,
                                                              uint64_t max_bulk,
                                                              uint32_t limit = UINT32_MAX) {
        const auto result = resp_resume(rbuf_, std::min(rlen_, limit), pos, op, err, max_multibulk,
                                        max_bulk, multibulk_);
        if (result != ParseResult::Incomplete) {
            inline_scanned_ = 0;
            multibulk_.finish();
        }
        return result;
    }
    uint32_t query_buffer_pos() const {
        // Redis trims qb_pos after each input pass, including decoded headers
        // and completed arguments of an incomplete multibulk. Our argv slices
        // pin that prefix; account as if trimmed without moving any bytes.
        return rpos_ + (__builtin_expect(multibulk_pending(), false) ? multibulk_.next : 0);
    }
    bool query_buffer_exceeded(uint64_t limit, uint64_t queued = 0) const {
        // The retained frame is a conservative bound. Consult the saved parser
        // frontier only when that bound would close the connection.
        queued += frame_size();
        return queued > limit || (__builtin_expect(rlen_ - rpos_ > limit - queued, false) &&
                                  rlen_ - query_buffer_pos() > limit - queued);
    }

    bool receive_failed() const { return parse_backpressure_ & kReceiveFailed; }
    void fail_receive() { parse_backpressure_ |= kReceiveFailed; }

    bool has_input(uint32_t limit) const { return rpos_ < limit || has_frame(); }
    bool has_input() const { return has_input(rlen_); }
    const char* frame_data() const { return has_frame() ? rcap_->head.bytes() : rbuf_ + rpos_; }
    uint32_t frame_size() const { return has_frame() ? rcap_->head.length : 0; }
    // No receive, retirement or parser callback can intervene in a plain
    // run. Extend the current block pin through its last id before release.
    void pin_points(uint64_t last) { rcap_->pin(last); }
    // Freeze the range before any admission check which can refuse it.
    // Only its plan is invalidated on a change of epoch. A later admission
    // hands the same bytes to the already reserved dispatch id.
    uint32_t frame_at(uint32_t next) {
        if (has_frame()) return rcap_->head.length;
        const uint32_t bytes = next - rpos_;
        rcap_->partial = 0;
        rcap_->head = {rbuf_, rpos_, bytes};
        rcap_->pin(rob_.dispatch_id());
        rpos_ = next;
        inline_scanned_ = kFramed;
        return bytes;
    }
    [[gnu::noinline]] ParseResult rebuild_frame(Op& op, const char** err, uint64_t argc,
                                                uint64_t bulk) {
        discard_parked_head();
        uint32_t pos = 0;
        const auto& f = rcap_->head;
        auto result = resp_parse_limited(f.bytes(), f.length, pos, op, err, argc, bulk);
        // A different live protocol limit can reject a formerly legal
        // request. There can never be more input for this exact range.
        if (result == ParseResult::Ok && pos == f.length) return result;
        if (result != ParseResult::Error) *err = "ERR invalid buffered command";
        return ParseResult::Error;
    }

    size_t receive_allocated() const { return rcap_ ? rcap_->allocated() : 0; }
    size_t receive_pinned() const { return rcap_ ? rcap_->pinned_bytes() : 0; }
    const ReceiveCredit& receive_credit() const { return rcap_->credit; }
    void note_partial(uint32_t end) { rcap_->partial = end - rpos_; }
    bool receive_partial() const { return rcap_->partial && rcap_->partial == rlen_ - rpos_; }
    size_t receive_room() const {
        return rcap_->credit.room(size_t(rlen_ - rpos_) + frame_size(), receive_partial());
    }
    void receive_drain() {
        if (!has_input() && !msr_held() && !receive_partial()) rcap_->credit.drain(rcap_->batch);
    }
    void receive_next() { rcap_->credit.next(rcap_->batch); }
    void receive_queued() { rcap_->credit.queued(); }
    // A visit ended with input left: all of it the head of one command that is still arriving
    // (the parser has looked at it), or bytes that the parser did not get to.
    void receive_left() { rcap_->credit.left(receive_partial(), rcap_->batch); }
    void receive_over(bool full) { rcap_->credit.set_over(full); }
    // What the last window brought, by one visit or by several.
    uint64_t receive_brought() const {
        const auto& credit = rcap_->credit;
        return credit.several ? rcap_->batch.brought : credit.last;
    }
    void set_receive_offer(uint32_t bytes) { rcap_->offered = bytes; }
    uint32_t receive_offer() const { return rcap_->offered; }
    bool trim_pending() const { return rcap_->trim; }
    uint64_t& bridge_epoch() { return rcap_->bridge_epoch; }
    // Once nothing is outstanding, the next command takes the first slot again. The 64 slots of a
    // connection are 24 KB. A client that waits for every reply would walk through all of them, and
    // among a thousand such clients no slot would still be in a cache when its turn comes (430 of
    // 2,900 cycles per request). Slots that nobody reaches are not even allocated.
    //
    // Numbers only grow, so whoever compares one with the frontiers sees a retired command. But some
    // remember the number of a command that is yet to come: a refused or paused frame, whose bytes
    // are still here, and the queue of MULTI. Those keep it. The caller has served this connection
    // and is not parsing it.
    [[gnu::always_inline]] void restart_slots() {
        if (!rob_.quiesced() || has_input()) return;
        const uint64_t from = rob_.dispatch_id(), to = rob_.first_slot_ahead();
        if (to == from || (multi_session_ && multi_session_active(*this))) return;
        rcap_->restarted_from = from;
        rcap_->restarted_at = to;
        rcap_->skipped += to - from;
        rob_.restart(to);
    }
    // One past the number of the last command, and how many commands there were.
    uint64_t last_command_end() const {
        const auto id = rob_.dispatch_id();
        return rcap_ && rcap_->restarted_at == id ? rcap_->restarted_from : id;
    }
    uint64_t commands_dispatched() const {
        return rob_.dispatch_id() - (rcap_ ? rcap_->skipped : 0);
    }
    [[gnu::always_inline]] void release_receive_blocks() {
        if (rcap_->pinned || rcap_->first) rcap_->reclaim(rob_.flush_id());
    }

    // No raw kernel pointer may name this allocation. The old block
    // remains intact on every failure. Only a prefix visible to a slot or
    // waiting frame needs a switch. A partial head owns relative offsets.
    [[gnu::noinline]] bool resize_input(size_t target) {
        auto& storage = *rcap_;
        const size_t old = storage.capacity;
        const auto rest = rlen_ - rpos_;
        auto* stats = storage.owner;
        if (storage.pinned) {
            auto* p =
                new (std::nothrow) ReceiveStorage::Pin{rbuf_, old, storage.current_end, nullptr};
            if (!p) return false;
            // One that came free on this worker, perhaps a larger one, or a new one.
            char* dst = stats ? stats->take(target) : nullptr;
            const bool fresh = !dst;
            if (fresh) dst = static_cast<char*>(TOMO_TEST_ALLOC(grow, std::malloc(target)));
            if (!dst) {
                delete p;
                return false;
            }
            if (rest) std::memcpy(dst, rbuf_ + rpos_, rest);
            if (storage.last)
                storage.last->next = p;
            else
                storage.first = p;
            storage.last = p;
            storage.held += old;
            storage.pinned = false;
            rbuf_ = dst;
            if (stats) {
                if (fresh) stats->allocated.fetch_add(target, std::memory_order_relaxed);
                ReceiveStats::add(stats->switched, 1);
                ReceiveStats::add(stats->copied, rest);
            }
        } else {
            if (rpos_) reset_rbuf_at_quiescence();
            auto* dst = static_cast<char*>(TOMO_TEST_ALLOC(grow, std::realloc(rbuf_, target)));
            if (!dst) return false;
            rbuf_ = dst;
            if (stats) stats->allocated.fetch_add(target - old, std::memory_order_relaxed);
        }
        rpos_ = 0;
        rlen_ = rest;
        storage.capacity = target;
        if (stats && target != old)
            ReceiveStats::add(target < old ? stats->trims : stats->growth, 1);
        return true;
    }

    // Low-level offer. A caller with an outstanding direct receive must
    // first observe the original terminal CQE. A completion from the
    // provided ring has already arrived and may cross a credit boundary.
    char* read_space(size_t want, size_t& out, bool may_grow,
                     [[maybe_unused]] uint64_t proto_max_bulk_len = 512ull * 1024 * 1024,
                     uint64_t query_limit = 1024ull * 1024 * 1024, uint64_t queued = 0) {
        out = 0;
        if (!rbuf_) [[unlikely]] {
            fail_receive();
            return nullptr;
        }
        queued += frame_size();
        const uint64_t remaining = queued < query_limit ? query_limit - queued : 0;
        const size_t suffix = rlen_ - rpos_;
        const size_t decoded = query_buffer_pos() - rpos_;
        size_t cap = std::min(kRbufHardCap, decoded + std::min(remaining, kRbufHardCap));
        // One byte past the limit is how a command that is too large shows itself. It is offered
        // to such a command only: one that the parser has found incomplete with the limit used
        // up. Anything else that waits here may be complete commands whose turn has not come, or
        // the head of a command with others behind it. They stop at the limit and close nothing
        // (Redis parses before it reads on, so it never holds such a backlog).
        if (suffix == cap && cap < kRbufHardCap && receive_partial()) ++cap;
        if (suffix && rbuf_[rpos_] != '*') cap = std::min<size_t>(cap, kProtoInlineMaxSize + 1);
        if (suffix >= cap) return nullptr;
        want = std::min(want, cap - suffix);
        if (rcap() - rlen_ < want) {
            release_receive_blocks();
            if (!may_grow && !rcap_->pinned && rob_.quiesced()) {
                if (rcap() - rlen_ != cap - suffix) return nullptr;
            } else {
                const size_t target =
                    std::min(cap, std::bit_ceil(std::max(kRbufInitial, suffix + want)));
                if (!rcap_->pinned && rpos_ && rcap() >= suffix + want)
                    reset_rbuf_at_quiescence();
                else if (!resize_input(target)) {
                    fail_receive();
                    return nullptr;
                }
                parse_backpressure_ &= ~kReceiveFailed;
            }
        }
        out = std::min(rcap() - rlen_, cap - suffix);
        return out ? rbuf_ + rlen_ : nullptr;
    }
    // Existing low-level callers pass the query cap directly. Frontier
    // refinement is now unconditional, so both instantiations use it.
    template <bool>
    char* read_space_impl(size_t want, size_t& out, bool may_grow, uint64_t limit,
                          uint64_t queued) {
        return read_space(want, out, may_grow, 0, limit, queued);
    }
    void commit_read(size_t n) {
        if (n) {
            receive_queued();
            rcap_->trim = false;
        }
        rlen_ += static_cast<uint32_t>(n);
    }
    uint32_t last_interaction_s() const { return last_interaction_s_; }
    void set_last_interaction_s(uint32_t value) { last_interaction_s_ = value; }

    // Exactly one recv may be outstanding, and while it is, the kernel holds a RAW POINTER into
    // this buffer. Nothing may move or reallocate it until that recv completes — see
    // reset_rbuf_at_quiescence(). Exception: a multishot recv (msr_armed() below) receives into
    // provided buffers, never into this one; recv_armed() then fences only the Client itself.
    bool recv_armed() const { return recv_armed_; }
    void set_recv_armed(bool v) { recv_armed_ = v; }

    // ---- multishot receive (io_uring plain TCP; src/core/recv_multishot.inc) ---------------
    // IO-owner-only state in former IO padding. kMsrEligible marks a plain TCP connection whose
    // owner receives through one multishot recv into its ring's provided buffers; kMsrArmed means
    // that request still names this Client (set together with recv_armed); kMsrCancel means a
    // cancellation of it was submitted; kMsrEnded means the previous request ended (the next arm
    // is a re-arm); kMsrEof means it ended with EOF while bytes were still parked, so receive_fin
    // is owed once they are delivered; kMsrParked mirrors "the FIFO is not empty". msr_head/
    // msr_tail are 24-bit ids of the oldest/newest parked slice (buffer, offset, length): bytes
    // that arrived but did not fit the read buffer yet, in arrival order (kMsrNone when none).
    // kMsrSingle marks a direct receive after a buffer shortage. msr_streak
    // distinguishes a streaming bridge from one ready to return to multishot.
    // All zero/kMsrNone for every other connection (TLS, AF_UNIX, epoll, single-shot fallback).
    static constexpr uint32_t kMsrNone = 0xffffff;
    static constexpr uint8_t kMsrEligible = 1u << 0;
    static constexpr uint8_t kMsrArmed = 1u << 1;
    static constexpr uint8_t kMsrCancel = 1u << 2;
    static constexpr uint8_t kMsrEnded = 1u << 3;
    static constexpr uint8_t kMsrEof = 1u << 4;
    static constexpr uint8_t kMsrParked = 1u << 5;
    static constexpr uint8_t kMsrSingle = 1u << 6;
    // Buffer-group identity stays with the request and its parked FIFO until both end.
    static constexpr uint8_t kMsrGroup = 1u << 7;
    uint8_t msr_flags() const { return msr_flags_; }
    void msr_set(uint8_t bits) { msr_flags_ |= bits; }
    void msr_clear(uint8_t bits) { msr_flags_ &= static_cast<uint8_t>(~bits); }
    bool msr_eligible() const { return msr_flags_ & kMsrEligible; }
    bool msr_armed() const { return msr_flags_ & kMsrArmed; }
    bool msr_held() const { return msr_flags_ & kMsrParked; }
    bool msr_single() const { return msr_flags_ & kMsrSingle; }
    uint8_t msr_streak() const { return msr_streak_; }
    void set_msr_streak(uint8_t n) { msr_streak_ = n; }
    uint32_t msr_head() const { return msr_link(0); }
    uint32_t msr_tail() const { return msr_link(3); }
    void set_msr_head(uint32_t slice) { set_msr_link(0, slice); }
    void set_msr_tail(uint32_t slice) { set_msr_link(3, slice); }

    // The caller excludes a direct kernel pointer. Even with an empty
    // ROB an unpublished frame can still pin this allocation.
    [[gnu::always_inline]] void reset_rbuf_at_quiescence() {
        release_receive_blocks();
        if (!rpos_ || rcap_->pinned) return;
        const uint32_t rest = rlen_ - rpos_;
        if (rest) [[unlikely]]
            std::memmove(rbuf_, rbuf_ + rpos_, rest);
        rlen_ = rest;
        rpos_ = 0;
    }

    // ---- the ROB -------------------------------------------------------------------------------
    Rob<kRobWindow>& rob() { return rob_; }
    const Rob<kRobWindow>& rob() const { return rob_; }

    // ---- write side: DOUBLE BUFFERED, and that is a correctness requirement ------------------
    //
    // A send in flight hands the kernel a raw pointer into the write buffer. Appending a reply to
    // that same buffer can grow it, and growing means malloc + memcpy + FREE OF THE OLD BLOCK — the
    // block the kernel is still reading from. It presents as occasional corrupted or missing replies
    // under pipelining only, because it needs a reply to land while a send is outstanding. Exactly
    // the same shape as the recv-buffer realloc bug, on the other side of the connection.
    //
    // So: replies always append to the FILL buffer, sends always read the SEND buffer, and the two
    // swap only at a point where no send is outstanding. Neither buffer is ever touched by both
    // sides at once, which makes the bug impossible rather than unlikely.
    SmallBuf<kWbufInline, true>& fill_buf() { return buf_[fill_]; }
    SmallBuf<kWbufInline, true>& send_buf() { return buf_[fill_ ^ 1]; }
    // The IO owner latches failure on the fill side. Pumps must never swap or send a failed
    // frame. The in-flight send buffer and any loaned segments keep their normal lifetime.
    void fail_output() { fill_buf().fail(); }
    bool output_failed() const { return buf_[fill_].failed(); }
    [[gnu::always_inline]] void append_fill(const char* ptr, size_t len) {
        if (stage_allowed(len)) fill_buf().append(ptr, len);
    }
    void commit_fill(size_t len) {
        if (stage_allowed(len)) fill_buf().commit_raw(len);
    }
    // Writable cursor at the fill frontier, published with commit_fill(). The coded-reply path
    // renders into this instead of formatting a temporary and memcpy-ing it in. Safe on exactly
    // the terms append_fill is: only the owner calls it, and a live Op::direct region can only
    // belong to the op at the head of this very drain (see the direct-reply note in io_loop).
    char* reserve_fill(size_t len) { return fill_buf().reserve(len); }

    bool has_pending_fill() const { return buf_[fill_].size() > 0; }
    uint64_t wsent() const { return wsent_; }
    void commit_write(size_t n) {
        wsent_ += n;
        if (obuf_tracking_) output_consumed();
    }
    bool write_drained() const { return wsent_ >= buf_[fill_ ^ 1].size(); }

    // Promote the fill buffer to be the send buffer. Only legal when no send is outstanding, which
    // is the caller's invariant (send_inflight()).
    void swap_buffers() {
        buf_[fill_ ^ 1].clear();  // old send buffer is fully written; recycle it as the next fill
        fill_ ^= 1;
        wsent_ = 0;
    }
    [[gnu::always_inline]] bool nothing_to_write() const {
        return buf_[fill_].size() == 0 && write_drained() && segments_.empty();
    }
    uint64_t buffered_output_bytes() const {
        const size_t send_size = buf_[fill_ ^ 1].size();
        const uint64_t send_remaining = send_size > wsent_ ? send_size - wsent_ : 0;
        return buf_[fill_].size() + send_remaining + segments_.byte_size();
    }
    uint64_t staged_output_bytes() const {
        return buffered_output_bytes() + output_.held + output_.tls;
    }

    // A worker may still be writing a Free/Issued slot. The fixed ROB window
    // bounds this observation independently of the unbounded segment count.
    template <typename Visit>
    void visit_finished(Visit visit) const {
        const uint64_t end = rob_.dispatch_id();
        for (uint64_t i = rob_.flush_id(); i != end; ++i) {
            const Op& op = rob_.at(i);
            const OpState state = op.state.load(std::memory_order_acquire);
            if (state == OpState::Done || state == OpState::AofWait) visit(op);
        }
    }
    // What the arguments of its commands in progress hold: those that are parsed and not retired,
    // and the one that runs before it gets its slot, as CLIENT LIST itself. Only for who asks.
    uint64_t argument_bytes(uint64_t running = UINT64_MAX) const {
        uint64_t bytes = 0;
        const auto add = [&](const Op& op) {
            for (uint32_t i = 0; i < op.argc(); ++i) bytes += op.arg(i).n;
        };
        const uint64_t end = rob_.dispatch_id();
        for (uint64_t i = rob_.flush_id(); i != end; ++i) add(rob_.at(i));
        if (running == end) add(rob_.at(end));
        return bytes;
    }
    uint64_t pending_output_bytes() const {
        uint64_t bytes = staged_output_bytes();
        visit_finished([&](const Op& op) {
            if (op.reply_skip()) return;
            bytes += op.reply.size() + op.direct_len;
            if (op.reply_code_) {
                char code[kReplyCodeMax];
                bytes += format_reply_code(code, op.reply_code_, op.reply_ival_);
            }
            if (op.zc_ptr && op.zc_shard >= 0) bytes += uint64_t(op.zc_len) + 2;
        });
        return bytes;
    }

    size_t allocated_staging_bytes() const {
        size_t bytes = held_storage_ + segments_.allocated_bytes();
        if (has_external_iov()) bytes += output_limit::allocated(send_msg_.msg_iov);
        for (const auto& b : buf_)
            if (b.cap() > kWbufInline) bytes += output_limit::allocated(b.data());
        return bytes;
    }
    size_t lent_bytes() const { return segments_.lent_bytes(); }
    size_t allocated_output_bytes() const {
        size_t bytes = allocated_staging_bytes() + rob_.retained_reply_heap_bytes();
        visit_finished([&](const Op& op) {
            if (op.reply.cap() > kInlineReply) bytes += output_limit::allocated(op.reply.data());
        });
        return bytes;
    }
    size_t retained_reply_heap_bytes() const {
        size_t bytes = rob_.retained_reply_heap_bytes() + segments_.retained_metadata_bytes();
        for (const auto& b : buf_)
            if (b.cap() > kWbufInline) bytes += b.cap();
        return bytes;
    }
    uint32_t output_list_length() const { return segments_.size(); }

    // Seal ordinary staged bytes before the first borrowed reply. Clearing the fill buffer after
    // copying leaves the existing send buffer untouched, so an older send already in flight stays
    // ahead of every new segment.
    void seal_fill_segment() {
        auto& b = fill_buf();
        if (b.empty() || b.failed()) return;
        if (segments_.append_buf(b.data(), b.size()))
            b.clear();
        else
            fail_output();
    }
    void append_buf_segment(const char* ptr, size_t len) {
        append_buf_segment(ptr, len, nullptr, 0);
    }
    void append_buf_segment(const char* a, size_t an, const char* b, size_t bn) {
        size_t n;
        if (__builtin_add_overflow(an, bn, &n) || !stage_allowed(n) ||
            !segments_.append_buf(a, an, b, bn))
            fail_output();
    }
    static bool transferable(const Op& op) {
        return op.reply.cap() > Op::kShrinkKeep && !op.reply.empty() &&
               op.reply.size() <= UINT32_MAX;
    }
    void append_reply_segment(Op& op) {
        if (op.reply.failed() || output_failed()) return fail_output();
        if (transferable(op)) {
            if (op.direct_len) append_buf_segment(op.direct, op.direct_len);
            const auto bytes = static_cast<uint32_t>(op.reply.size());
            if (!stage_allowed(bytes) ||
                !op.hand_over_block([&](char* block) { return segments_.adopt(block, bytes); }))
                return fail_output();
            return;
        }
        append_buf_segment(op.direct, op.direct_len, op.reply.data(), op.reply.size());
    }
    void append_loan_header(Op& op, uint32_t loans = 0) {
        if (transferable(op) || is_tls()) return append_reply_segment(op);
        size_t n;
        // Suppression truncates by descriptor count, so it needs its own
        // boundary even when the preceding delimiter still has room.
        if (op.reply.failed() ||
            __builtin_add_overflow(size_t(op.direct_len), op.reply.size(), &n) ||
            !stage_allowed(n) ||
            !segments_.append_loan_header(op.direct, op.direct_len, op.reply.data(),
                                          op.reply.size(), loans ? loans : rob_.in_flight(),
                                          !op.reply_skip()))
            fail_output();
    }
    void append_loan_crlf() {
        if (!stage_allowed(2) || !segments_.append_loan_crlf()) fail_output();
    }
    [[nodiscard]] bool append_borrow_segment(const char* ptr, uint32_t len, int32_t shard) {
        if (!stage_allowed(len) || !segments_.append_borrow(ptr, len, shard)) {
            fail_output();
            return false;
        }
        return true;
    }
    void append_static_segment(const char* ptr, uint32_t len) {
        if (!stage_allowed(len)) return;
        if (!segments_.append_static(ptr, len)) return fail_output();
    }
    bool has_pending_segments() const { return !segments_.empty(); }

    // ---- OUT-OF-BAND FRAMES ---------------------------------------------------------------
    // Pub/sub deliveries, tracking invalidations and MONITOR feed lines are WHOLE frames produced
    // by something other than this connection's op stream. Two rules govern where they may land:
    //
    // 1. Do not append a frame to a live Op's reply. For a copying reply op.reply is its tail,
    //    but for a borrowed reply it is its head: serve emits [direct+reply][borrow][CRLF], and
    //    a borrowed GET's sink contains just $<len>\r\n. Appending there places the push between
    //    header and payload, desynchronizing plaintext or TLS by the push length. It also races
    //    a worker appending to the same SmallBuf, whose grow frees the block being written.
    //
    // 2. NEVER OVER A LIVE DIRECT-REPLY REGION. `Op::direct` is a raw pointer into fill_buf()'s
    //    SPARE CAPACITY, handed out only when the ROB is idle and the fill buffer is empty. An
    //    append_fill while it is live overwrites the bytes a worker is formatting, can grow (free)
    //    the block underneath it, and leaves retire's commit_fill publishing the wrong offset.
    //
    // Both are satisfied by one test at the point the send engine releases a frame: while younger
    // ops are still in flight, route through the SEGMENT queue, which owns its own block and never
    // touches fill_buf. seal_fill_segment() first, because pump drains the whole segment queue
    // strictly BEFORE it promotes the fill buffer -- so older staged bytes must move into the
    // queue's tail or the frame would jump ahead of them. A quiesced connection with an empty queue
    // (the idle subscriber, which is the hot pub/sub case) uses a plain fill append.
    //
    // The op stream and this channel then interleave only at frame boundaries: retire stages each
    // op's bytes in one uninterrupted run, and a frame appended here sits entirely before the next
    // one. WbEngine::defer_oob parks a newly produced frame until every earlier-issued reply has
    // been staged; a parked blocking command is the deliberate latency-bounded exception.
    // Returns TRUE when this append had to take the segment channel. The callers count only direct
    // production-time appends here; frames parked by WbEngine have their own disjoint counter.
    bool append_oob(const char* a, size_t an, const char* b = nullptr, size_t bn = 0) {
        if (segments_.empty() && rob_.quiesced()) {
            append_fill(a, an);
            if (bn) append_fill(b, bn);
            return false;
        }
        seal_fill_segment();
        append_buf_segment(a, an, b, bn);
        return true;
    }
    uint64_t segment_bytes() const { return segments_.byte_size(); }
    uint32_t build_segment_iov(bool& has_borrow, uint32_t& bytes,
                               uint32_t window = send_limits().bytes) {
        const auto limits = send_limits();
        iovec* out = send_iov_;
        uint32_t cap = std::min(kMaxSendIov, limits.vectors);
        // Credit denial leaves the inline prefix available for progress.
        if (segments_.size() > kMaxSendIov && limits.vectors > kMaxSendIov) {
            auto* large =
                has_external_iov() ? send_msg_.msg_iov : SendVectorSpare::acquire(limits.vectors);
            if (large) {
                out = large;
                cap = limits.vectors;
            }
        } else if (has_external_iov()) {
            release_send_iov();
        }
        const uint32_t n =
            segments_.build_iov(out, cap, std::min(window, limits.bytes), has_borrow, bytes);
        std::memset(&send_msg_, 0, sizeof(send_msg_));
        send_msg_.msg_iov = out;
        send_msg_.msg_iovlen = n;
        return n;
    }
    bool has_external_iov() const { return send_msg_.msg_iov && send_msg_.msg_iov != send_iov_; }
    void release_send_iov() {
        if (has_external_iov()) {
            SendVectorSpare::recycle(std::exchange(send_msg_.msg_iov, nullptr));
            send_msg_.msg_iovlen = 0;
        }
    }
    msghdr* send_msg() { return &send_msg_; }
    template <typename ReleaseFn>
    uint64_t consume_segments(uint32_t bytes, ReleaseFn&& release) {
        const uint64_t borrowed = segments_.consume(bytes, std::forward<ReleaseFn>(release));
        if (obuf_tracking_) output_consumed();

        return borrowed;
    }
    template <typename ReleaseFn>
    void release_all_segments(ReleaseFn&& release) {
        segments_.release_all(std::forward<ReleaseFn>(release));
    }
    // Take back segments a retire hook staged for an op whose reply is being suppressed. See
    // SegmentQueue::truncate for why only just-appended segments may ever be removed.
    template <typename ReleaseFn>
    void truncate_segments(uint32_t keep, ReleaseFn&& release) {
        segments_.truncate(keep, std::forward<ReleaseFn>(release));
    }

    // The queue already maintains the segment subtotal. Avoid maintaining a
    // second copy of fill + unsent + segments on every append.
    uint64_t obuf_bytes() const { return obuf_tracking_ ? buffered_output_bytes() : 0; }
    bool stage_allowed(size_t n) {
        if (output_failed()) return false;
        if (!obuf_tracking_) return true;
        const auto hard = output_.hard.load(std::memory_order_relaxed);
        if (!hard || (n < hard && staged_output_bytes() < hard - n)) return true;
        output_.refused.fetch_or(output_limit::Account::kLimit, std::memory_order_relaxed);
        fail_output();
        return false;
    }
    void start_obuf_tracking() {
        if (obuf_tracking_) return;
        obuf_tracking_ = true;
    }
    void stop_obuf_tracking() {
        if (!obuf_tracking_) return;
        obuf_tracking_ = false;
        configure_output(0, 0);
    }
    void configure_output(uint64_t hard, uint64_t soft) {
        output_.settle(hard ? staged_output_bytes() : 0);
        output_.hard.store(hard, std::memory_order_relaxed);
        output_.soft = soft;
        if (!hard) {
            output_batch_ = 0;
            output_.more_input = false;
        }
        if (!soft) reset_soft_clock();
    }
    output_limit::Account& output_account() { return output_; }
    uint32_t obuf_soft_since_s() const { return obuf_soft_since_s_; }
    void set_obuf_soft_since_s(uint32_t value) {
        obuf_soft_since_s_ = value;
        output_.timing = true;
    }
    void reset_soft_clock() {
        obuf_soft_since_s_ = 0;
        output_.timing = false;
    }
    // A single buffered pipeline can span several fair parser turns.
    // Check its first bounded group before handing any part to the kernel.
    // This only delays a new flight. It never stops retirement or receives,
    // waits for a partial request, or lets a continuous writer extend the
    // group past the structural ROB window.
    bool output_turn(uint64_t admitted, bool more) {
        static_assert(kRobWindow <= UINT8_MAX);
        const bool waiting = output_.more_input;
        if (!output_batch_ && (!admitted || !nothing_to_write() || send_inflight_)) return false;
        output_batch_ = std::min<uint64_t>(kRobWindow, output_batch_ + admitted);
        output_.more_input = more && output_batch_ < kRobWindow;
        // The suffix might turn out to be incomplete or park behind a
        // barrier. Neither promises another completion to restart sending.
        return waiting && !output_.more_input && !nothing_to_write();
    }
    bool defer_output_send() {
        if (!output_batch_) return false;
        if (output_batch_ < kRobWindow && !closing() && !blocked() && !scatter_barrier() &&
            !parse_backpressure() && (output_.more_input || !rob_.quiesced()))
            return true;
        output_batch_ = 0;
        output_.more_input = false;
        return false;
    }
    void output_consumed() {
        if (output_.settled) output_.settle(staged_output_bytes());
        if (output_.timing && pending_output_bytes() < output_.soft) reset_soft_clock();
    }
    // The plaintext of the record that the memory BIO holds counts as output until its ciphertext
    // is sent. The pump writes a record only into an empty BIO, so an earlier hold is over by
    // then, whether its ciphertext was sent or dropped: the new one replaces it. (This once
    // aborted the server when a hold was left behind by a drain that did not end it.)
    void hold_tls(uint32_t bytes) { output_.tls = bytes; }
    void finish_tls() {
        output_.tls = 0;
        if (obuf_tracking_) output_consumed();
    }
    void hold_push(size_t n, size_t growth) {
        held_storage_ += growth;
        output_.held += n;
        if (output_.hard.load(std::memory_order_relaxed)) output_.settle(staged_output_bytes());
    }
    void release_push(size_t n, size_t freed) {
        const bool bytes =
            tomokv_accounting::take_off(output_.held, n, "push bytes in line of a client");
        const bool heap =
            tomokv_accounting::take_off(held_storage_, freed, "push storage of a client");
        if (!bytes || !heap) output_.broken();
        if (output_.settled) output_.settle(staged_output_bytes());
    }

    // Exactly ONE send may be outstanding per connection. Two concurrent sends on one socket can
    // complete out of order and interleave bytes, which corrupts the stream in a way that looks
    // like a protocol bug anywhere but here.
    bool send_inflight() const { return send_inflight_; }
    void set_send_inflight(bool v) {
        send_inflight_ = v;
        if (!v && segmented_send()) release_send_iov();
    }
    bool segmented_send() const { return segmented_send_; }
    void set_segmented_send(bool v) { segmented_send_ = v; }
    uint32_t send_requested() const { return send_requested_; }
    void set_send_requested(uint32_t n) { send_requested_ = n; }

    // ---- io-thread bookkeeping -----------------------------------------------------------------
    uint64_t id() const { return id_; }
    void set_id(uint64_t v) { id_ = v; }
    // This release/acquire store is the connection ownership edge. Registration and queue
    // membership follow it; neither is allowed to stand in for it.
    uint32_t ifid_thread() const { return ifid_thread_.load(std::memory_order_acquire); }
    // The same Client (including the offset frontier) crosses this ownership
    // edge. Resetting a live frontier here would replay its completed arguments.
    // Only the accounting owner changes. The parser retains no IO-local pointer.
    void set_ifid_thread(uint32_t t) {
        if (rcap_) rcap_->account(&receive_stats[t]);
        ifid_thread_.store(t, std::memory_order_release);
    }
    Session& session() { return session_; }
    const Session& session() const { return session_; }

    // Torn down but not yet freed: still legal to READ while outstanding CQEs retire (it sits on
    // the io thread's deferred-free list), but no longer part of any working set.
    bool dead() const { return dead_; }
    void mark_dead() {
        dead_ = true;
        inline_scanned_ = 0;
        multibulk_.finish();
    }
    // Why the connection closes. Neither cause takes more input, and an accepted command runs to
    // its one decision under both. AfterReply (QUIT, CLIENT KILL of itself, a protocol error, FIN
    // behind a blocked command) also owes every byte of output. Lost (transport failure, kill,
    // timeout, limit) discards it, and replaces AfterReply when that output cannot be sent.
    enum class CloseCause : uint8_t { Open, AfterReply, Lost };
    bool closing() const { return closing_ != CloseCause::Open; }
    bool transport_lost() const { return closing_ == CloseCause::Lost; }
    // Forgets a framed head with the rest of the parser state. Whoever framed the command that
    // ends the connection has consumed it (advance_parse) before running it: frame_at moved the
    // cursor already, and an advance after this call would move it again.
    void mark_closing(CloseCause why = CloseCause::AfterReply) {
        closing_ = std::max(closing_, why);
        inline_scanned_ = 0;
        multibulk_.finish();
    }
    // Output a closing connection still has to send. Userspace TLS holds its ciphertext elsewhere.
    bool output_owed() const { return closing_ == CloseCause::AfterReply && !nothing_to_write(); }

    // They go along when the connection moves. Null before its first event that somebody hears.
    std::unique_ptr<NotifyAhead>& events_ahead() { return events_ahead_; }

    // Membership in its io thread's active set, as a FLAG rather than a search; and whether this
    // conn's ready bit fired since io last served it. Plain bools — one thread.
    // IO-owned across the pending-serve FIFO lifetime, including tail rotations.
    bool wb_wait_active() const { return wb_wait_pending_; }
    void wb_wait_set(bool pending) { wb_wait_pending_ = pending; }
    void wb_wait_clear() { wb_wait_pending_ = false; }
    uint16_t& wb_partial_send() { return wb_partial_send_; }
    static constexpr size_t wb_rob_offset();
    bool serve_pending() const { return serve_pending_; }
    void set_serve_pending(bool v) { serve_pending_ = v; }
    bool wb_dormant() const { return serve_pending_ == 2; }
    void set_wb_dormant() { serve_pending_ = 2; }
    // An in-flight all-shards scatter (FLUSHALL/FLUSHDB/CONFIG SET fan-out) is a parse barrier:
    // commands behind it on this conn must observe post-scatter state (ConnLocal readers like
    // DBSIZE/INFO execute at parse time, so without the barrier they snapshot early and a
    // pipelined FLUSHALL;DBSIZE answers the pre-flush count). Set only on successful publish;
    // cleared at ROB quiescence — the scatter is necessarily the newest op, since nothing parses
    // behind it. Same-client read-your-own-writes hazard: a sanctioned stall.
    //
    // Unconditional parse waits exclude the conditional Publish owner; see BarrierOwner.
    bool scatter_barrier() const {
        // Publish only fences non-publish frames after decoding. Keep buffered
        // publish pipelines eligible for the existing parse/receive retry paths.
        return (barrier_owners_ & ~static_cast<uint16_t>(BarrierOwner::Publish)) != 0;
    }
    bool busy_service_barrier() const {
        // A strict escape temporarily breaks the youngest-unfinished invariant.
        // More escape controls may run in the busy hook; ordinary parsing waits.
        return (barrier_owners_ & ~(static_cast<uint16_t>(BarrierOwner::Publish) |
                                    static_cast<uint16_t>(BarrierOwner::BusyEscape))) != 0;
    }
    // Something else than the command in front, a transaction or a command of several steps, keeps
    // the next one out.
    bool barrier_beyond_command() const {
        return scatter_barrier() &&
               (barrier_owners_ & ~(static_cast<uint16_t>(BarrierOwner::Exec) |
                                    static_cast<uint16_t>(BarrierOwner::Scatter) |
                                    static_cast<uint16_t>(BarrierOwner::Publish)));
    }
    bool barrier_held_by(BarrierOwner who) const {
        return (barrier_owners_ & static_cast<uint16_t>(who)) != 0;
    }
    void barrier_acquire(BarrierOwner who) {
        barrier_owners_ = static_cast<uint16_t>(barrier_owners_ | static_cast<uint16_t>(who));
    }
    // Drops one owner's claim. Returns TRUE when this release was the last one — i.e. when the
    // connection is actually released. False means another owner still holds the barrier;
    // callers count that overlap so tests can witness a release that must keep parsing parked.
    bool barrier_release(BarrierOwner who) {
        barrier_owners_ = static_cast<uint16_t>(barrier_owners_ & ~static_cast<uint16_t>(who));
        return barrier_owners_ == 0;
    }
    // The backstop, at ROB quiescence: with nothing in flight every PRODUCTION owner has completed
    // by definition, so quiescence releases them all in one store. Only the injected test owner is
    // exempt, and only because holding past quiescence is the whole point of it.
    void barrier_release_quiesced() {
        barrier_owners_ =
            static_cast<uint16_t>(barrier_owners_ & static_cast<uint16_t>(BarrierOwner::Debug));
    }
    // Parse backpressure is deliberately distinct from the semantic scatter barrier. Each owner
    // parks this connection's unconsumed head frame without publishing a ROB slot, and clears only
    bool parse_backpressure() const {
        return parse_backpressure_ & (kAtomicBackpressure | kBoundaryBackpressure);
    }
    bool atomic_backpressure() const { return parse_backpressure_ & kAtomicBackpressure; }
    void set_atomic_backpressure(bool v) {
        if (v)
            parse_backpressure_ |= kAtomicBackpressure;
        else
            parse_backpressure_ &= static_cast<uint8_t>(~kAtomicBackpressure);
    }
#if TOMO_STRICT_BUILD
    // STRICT4FIX: the frame under atomic backpressure waits for an order condition of its own
    // connection (the key-scoped hold or a strict reader's older-op precondition), not for a
    // shared admission resource; script_window_resume re-admits it without the cut-room gate.
    bool strict_order_parked() const { return parse_backpressure_ & kStrictOrderParked; }
    void set_strict_order_parked(bool v) {
        if (v)
            parse_backpressure_ |= kStrictOrderParked;
        else
            parse_backpressure_ &= static_cast<uint8_t>(~kStrictOrderParked);
    }
#endif
    bool boundary_backpressure() const { return parse_backpressure_ & kBoundaryBackpressure; }
    void set_boundary_backpressure(bool v) {
        if (v)
            parse_backpressure_ |= kBoundaryBackpressure;
        else
            parse_backpressure_ &= static_cast<uint8_t>(~kBoundaryBackpressure);
    }
    // BUGS9: this connection waits in its IO's capacity FIFO (IoLoop::capacity_wait_join): its
    // head frame was refused by a full atomic window or a full owner inbox. IO-private; the IO
    // clears it before a migration or close takes the connection out of its FIFO.
    bool capacity_wait() const { return (parse_backpressure_ & kCapacityWait) != 0; }
    void set_capacity_wait(bool v) {
        if (v)
            parse_backpressure_ |= kCapacityWait;
        else
            parse_backpressure_ &= ~kCapacityWait;
    }
    bool subscriber_mode() const { return (parse_backpressure_ & kSubscriberMode) != 0; }
    void set_subscriber_mode(bool v) {
        parse_backpressure_ =
            v ? parse_backpressure_ | kSubscriberMode : parse_backpressure_ & ~kSubscriberMode;
    }
    // What its worker counts for this connection: the keys and values of the commands that are
    // dispatched and not answered yet, and since which standstill (PassRequests::part). IO-private.
    uint32_t& under_way() { return under_way_; }
    uint32_t& under_way_since() { return under_way_since_; }
    bool blocked() const { return connection_flags_ & kBlocked; }
    void set_blocked(bool value) {
        if (value)
            connection_flags_ |= kBlocked;
        else
            connection_flags_ &= static_cast<uint8_t>(~kBlocked);
    }
    bool blocking_phase_matches(uint64_t id, const Op& op) {
        return blocked() && barrier_owners_ == static_cast<uint16_t>(BarrierOwner::Blocking) &&
               !parse_backpressure() && rob_.flush_id() == id && rob_.dispatch_id() == id + 1 &&
               &rob_.at(id) == &op;
    }
    bool resp3() const { return connection_flags_ & kResp3; }
    void set_resp3(bool value) {
        if (value)
            connection_flags_ |= kResp3;
        else
            connection_flags_ &= static_cast<uint8_t>(~kResp3);
    }
    // CLIENT NO-TOUCH is bit 4 of this byte, deliberately matching Op::kNoTouch. Op::reset copies
    // op_route_flags() wholesale, so every Op captures it without another field or load; ExLoop
    // reads Op::no_touch when maxmemory is enabled. Keep both bit assignments equal.
    bool no_touch() const { return connection_flags_ & kNoTouch; }
    void set_no_touch(bool value) {
        if (value)
            connection_flags_ |= kNoTouch;
        else
            connection_flags_ &= static_cast<uint8_t>(~kNoTouch);
    }
    // Bit 2 deliberately matches Op::route_flags_'s Resp3 assignment. Passing the byte through
    // Op::reset folds protocol capture into the ROB's flags store: RESP2 pays one load,
    // no mask and no branch. Local acquisition masks kBlocked, ordinary acquisition ignores it.
    uint8_t op_route_flags() const { return connection_flags_; }
    static constexpr size_t connection_flags_offset();
    // The IO owner captures the atomic-group status into Op before dispatch. Executor admission
    // uses that snapshot, keeping per-operation Client atomic bookkeeping off its shared tail line.
    bool has_atomic_group_io() const { return atomic_groups_io_ != 0; }
#if TOMO_STRICT_BUILD
    uint32_t atomic_groups_io() const { return atomic_groups_io_; }  // STRICT7STARVE
#endif
    // The highest ticket of a version that a command of this connection, now over, has made or found: commands
    // that write look at the newest state, reads at the watermark or before it. The cut of every pass
    // covers it (parse_and_dispatch). Without what MSET has made: see OpenWrites.
    uint64_t seen() const { return seen_.load(std::memory_order_acquire); }
    void saw(uint64_t ticket) {
        uint64_t before = seen_.load(std::memory_order_relaxed);
        while (before < ticket &&
               !seen_.compare_exchange_weak(before, ticket, std::memory_order_release,
                                            std::memory_order_relaxed)) {
        }
    }
    void atomic_group_started() { ++atomic_groups_io_; }
    void atomic_group_finished() {
        if (!atomic_groups_io_) std::abort();
        --atomic_groups_io_;
    }
    // Where the last pop from several keys of this connection found something. The next one begins there.
    enum class PopFrom : uint8_t { First, Later, Nowhere };
    PopFrom pop_from() const { return static_cast<PopFrom>(pop_from_); }
    void set_pop_from(PopFrom where) { pop_from_ = static_cast<uint8_t>(where); }
    bool in_active() const { return in_active_; }
    void set_in_active(bool v) { in_active_ = v; }
    // Something of it waits for its commands under way: input, a barrier, a refused frame, a receive
    // that is not armed, a close. Then the walk has to look at it when one of them has finished. Of
    // everybody else the list of replies takes care alone (IoLoop::completed).
    bool held_up() const {
        return has_input() || msr_held() || !recv_armed_ || closing() || barrier_owners_ ||
               (parse_backpressure_ & ~kSubscriberMode);
    }
    // It stands in the line of those that wait for their turn to be parsed (core/walk.h).
    bool turn_due() const { return turn_due_; }
    void set_turn_due(bool v) { turn_due_ = v; }
    // Its packets arrived at the core of one of our workers when it was accepted: it has a home, wherever it is served
    // (core/accept_place.h).
    bool homed() const { return homed_; }
    void set_homed(bool v) { homed_ = v; }
    // MULTI/WATCH state is allocated on first use. Its handle and WATCH atomics fit inside the
    // executor-facing tail of the 1984-byte Client; multi_session_destroy owns final cleanup.
    MultiSession* multi_session() const { return multi_session_; }
    // Whether a frame has to consult the session. The gate is the session's first base
    // (multi.inc asserts the layout), and this header does not know the whole type.
    bool multi_open() const {
        return __builtin_expect(multi_session_ != nullptr, false) &&
               reinterpret_cast<const MultiGate*>(multi_session_)->open();
    }
    void set_multi_session(MultiSession* state) { multi_session_ = state; }
    uint64_t watch_generation() const { return watch_generation_.load(std::memory_order_acquire); }
    void release_watch_list();
    uint64_t next_watch_generation() {
        // Internal owner drivers can retire without the public parser.
        if (multi_session_) release_watch_list();
        return watch_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    bool watch_dirty() const { return watch_dirty_.load(std::memory_order_acquire); }
    void set_watch_dirty() { watch_dirty_.store(true, std::memory_order_release); }
    void clear_watch_dirty() { watch_dirty_.store(false, std::memory_order_release); }
    // Zero-key scripts of one connection that are in flight together keep their order by going to
    // one shard's queue. With nothing in flight, the caller may choose again.
    int32_t keyless_shard() const { return rob_.quiesced() ? -1 : keyless_shard_; }
    void set_keyless_shard(int32_t shard) { keyless_shard_ = static_cast<int16_t>(shard); }
    bool authenticated() const { return authenticated_; }
    void set_authenticated(bool value) { authenticated_ = value; }
    uint32_t acl_user_idx() const { return acl_user_idx_; }
    void set_acl_user_idx(uint32_t value) { acl_user_idx_ = value; }
    static constexpr size_t acl_user_idx_offset();
    void watch_ref() { watched_refs_.fetch_add(1, std::memory_order_relaxed); }
    void watch_unref() {
        if (watched_refs_.fetch_sub(1, std::memory_order_acq_rel) == 0) std::abort();
    }
    // ---- cross-thread lifetime fences ---------------------------------------------------------
    // safe_to_release requires ROB quiescence, no outstanding recv/send, no claimed retire-channel
    // post and no WATCH references. It is necessary, not sufficient: notify_sender claims
    // retire_queued_ and posts Client* AFTER the executor stores Done, so IO can see quiescence
    // while a claim is still coming. close_client re-checks safe_to_release around
    // client_executor_quiesced (ClientWorkScope epochs), then retains the corpse for a full loop
    // iteration before freeing it. Migration uses the same executor-epoch fence. retire_queued_
    // is claimed before posting and cleared when the consumer takes the entry; ROB quiescence
    // alone cannot make a queued pointer disappear.
    bool safe_to_release() {
        return rob_.quiesced() && !recv_armed_ &&
               !send_inflight_ &&  // the KERNEL holds no pointer into us
               !retire_queued_.load(std::memory_order_acquire) &&
               watched_refs_.load(std::memory_order_acquire) == 0;
    }
    bool migration_session_idle() const;
    bool migration_admissible() const {
        return !has_frame() && !capacity_wait() && !parse_backpressure() && !blocked() &&
               !is_tls() && !barrier_owners_ && !atomic_groups_io_ &&
               !watched_refs_.load(std::memory_order_acquire) &&
               (!multi_session_ || migration_session_idle());
    }
    bool migration_protocol_idle() const {
        return rob_.quiesced() && !send_inflight_ && !serve_pending_ && !wb_wait_active() &&
               !retire_queued_.load(std::memory_order_acquire) && nothing_to_write() &&
               migration_admissible();
    }

    // Set by a worker before it tells the owning IO thread this client has ops to retire; cleared by
    // that IO thread when it picks the client up. Without it, a pipelined burst of N completions
    // enqueues the same client N times and the retire channel fills with duplicates.
    std::atomic<bool>& retire_queued() { return retire_queued_; }
    // The IO asks the owners to announce a command that has run and waits for the log
    // (IoLoop::wait_executed). Pairs with the AofWait store in AofManager::defer_completion.
    bool wants_executed() const { return wants_executed_.load(std::memory_order_seq_cst); }
    void want_executed() {
        wants_executed_.store(true, std::memory_order_seq_cst);
        // The states that the IO reads next are acquire loads.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    // The commands of this connection that are paused on an owner and own what they still read
    // (a pinned value, the rows of a collection): they are in flight, but past their read point.
    // The owner adds one when such a command pauses and takes it back before it publishes Done.
    // The IO thread compares it with the commands it finds unfinished, after it has looked at them:
    // equal means that the connection's plain read point is of no use to anybody (IoLoop, the
    // hook bound with bind_plain_hold).
    std::atomic<uint32_t>& paused_reads() { return paused_reads_; }

    // The io thread's ready-mask slot for this connection. Written by io (assign at accept,
    // kNoWbSlot at close), read by every worker deciding how to signal completion. A stale read
    // falls back to the channel path, which is always correct -- so relaxed is enough.
    static constexpr uint32_t kNoWbSlot = UINT32_MAX;
    static constexpr uint32_t kWbMigrationInstalling = UINT32_MAX - 1;
    uint32_t wb_slot() const { return wb_slot_.load(std::memory_order_relaxed); }
    void set_wb_slot(uint32_t s) { wb_slot_.store(s, std::memory_order_release); }

    // The IO owner's out-of-line TLS state is named by a four-byte slot at offset 1980
    // (static_assert below). Offset 12 holds last_interaction_s_; no assertion pins that offset.
    static constexpr uint32_t kNoTlsSlot = UINT32_MAX;
    bool is_tls() const { return tls_slot_ != kNoTlsSlot; }
    uint32_t tls_slot() const { return tls_slot_; }
    void set_tls_slot(uint32_t slot) { tls_slot_ = slot; }
    static constexpr size_t tls_slot_offset();
    // Layout probes for the coherence lock below the class (see the static_asserts there).
    static constexpr size_t executor_line_offset();
    static constexpr size_t wb_slot_offset();
    static constexpr size_t ifid_thread_offset();
    static constexpr size_t id_offset();
    static constexpr size_t obuf_bytes_offset();
    static constexpr size_t atomic_groups_io_offset();
    static constexpr size_t inline_scanned_offset();
    static constexpr size_t msr_flags_offset();
    static constexpr size_t multibulk_offset();
    static constexpr size_t msr_streak_offset();

private:
    friend class IdleBuffers;
    // --- io-hot scalars, packed: touched together on every pass ---------------------------------
    int fd_ = -1;
    uint32_t rlen_ = 0;                // bytes received
    uint32_t rpos_ = 0;                // bytes parsed
    uint32_t last_interaction_s_ = 0;  // monotonic whole seconds; occupies the rbuf_ alignment hole
    char* rbuf_ = nullptr;
    // Same IO word as the former scalar capacity. The cold ownership
    // chain and input credit move with this client, including on rollback.
    std::unique_ptr<ReceiveStorage> rcap_{new (std::nothrow) ReceiveStorage};
    // wsent_ accumulates across resubmits of one send buffer. Output limits may allow more than
    // 4 GiB of queued replies, so it is 64-bit: wrapping would make write_drained false and resend
    // an earlier offset. fill_ is a one-byte 0/1 index; offsets 32..47 hold the cursors/flags without
    // widening the IO-hot line. Each send obeys MAX_RW_COUNT.
    uint64_t wsent_ = 0;  // bytes of the SEND buffer already written
    uint8_t fill_ = 0;    // index of the buffer replies append to
    bool recv_armed_ = false;
    bool send_inflight_ = false;
    bool segmented_send_ = false;
    uint32_t send_requested_ = 0;
    uint8_t serve_pending_ = 0;  // 0: unpinned, 1: ready FIFO, 2: policy-2 dormant set
    bool in_active_ : 1 = false;
    bool turn_due_ : 1 = false;
    uint8_t pop_from_ : 2 = 0;  // PopFrom
    bool homed_ : 1 = false;
    CloseCause closing_ = CloseCause::Open;
    bool dead_ = false;
    // 52..53: independent barrier owners. Subscriber mode moves into a free
    // parse_backpressure_ bit so offset 55 and every following field stay fixed.
    uint16_t barrier_owners_ = 0;
    static constexpr uint8_t kAtomicBackpressure = 1u << 0;
    static constexpr uint8_t kBoundaryBackpressure = 1u << 1;
    static constexpr uint8_t kSubscriberMode = 1u << 2;  // never copied into Op route flags
#if TOMO_STRICT_BUILD
    static constexpr uint8_t kStrictOrderParked = 1u << 3;  // with kAtomicBackpressure only
#endif
    static constexpr uint8_t kCapacityWait = 1u << 4;   // BUGS9: member of the IO capacity FIFO
    static constexpr uint8_t kReceiveFailed = 1u << 7;  // IO-only, distinct from a pinned tail
    uint8_t parse_backpressure_ = 0;
    // Blocked, RESP3 and NO-TOUCH share one byte in the full 48..55 flag run. Keeping them
    // together preserves the placement of following fields in the 64-byte-aligned Client.
    static constexpr uint8_t kBlocked = 1u << 7;
    static constexpr uint8_t kResp3 = 1u << 2;
    static constexpr uint8_t kNoTouch = 1u << 4;
    uint8_t connection_flags_ = 0;
    // 56..63, IO-owned capacity of deferred OOB and subscription frames.
    size_t held_storage_ = 0;

    // --- io-owner bookkeeping (line 1: parser/session state and dispatch/retire counters) -------
    // The per-connection atomic-group count moves at dispatch and retire of every atomic
    // multi-key command, io-side only. Same rule as held_storage_: io's per-op writes stay off the
    // line executors read on every completion.
    uint32_t atomic_groups_io_ = 0;  // 64..67
    Session session_;                // 68..71
    bool wb_wait_pending_ = false;   // 72: waiting for group service
    uint8_t msr_streak_ = 0;         // 73: small single-shot receives in a row (padding)
    uint16_t wb_partial_send_ = 0;   // 74..75: partial group end (low byte) and reasons
    uint32_t inline_scanned_ = 0;    // 76..79: cursor relative to rpos_; IO-only padding
    uint32_t under_way_ = 0;         // 80..83: see under_way()
    uint32_t under_way_since_ = 0;   // 84..87
    uint8_t output_batch_ = 0;       // 88: finite first-send admission count
    uint8_t msr_flags_ = 0;          // 89: multishot receive state (see msr_flags())
    // 90..95: 24-bit oldest (90..92) and newest (93..95) parked slice ids, little endian.
    uint8_t msr_fifo_[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint32_t msr_link(unsigned at) const {
        return uint32_t(msr_fifo_[at]) | uint32_t(msr_fifo_[at + 1]) << 8 |
               uint32_t(msr_fifo_[at + 2]) << 16;
    }
    void set_msr_link(unsigned at, uint32_t slice) {
        msr_fifo_[at] = static_cast<uint8_t>(slice);
        msr_fifo_[at + 1] = static_cast<uint8_t>(slice >> 8);
        msr_fifo_[at + 2] = static_cast<uint8_t>(slice >> 16);
    }
    RespFrontier multibulk_;  // 96..127: IO-only alignment hole

    // --- the ROB (manages its own cross-thread layout) ------------------------------------------
    Rob<kRobWindow> rob_;

    // --- write buffers (ex writes the direct-reply DATA region inside; header fields io-only) ---
    SmallBuf<kWbufInline, true> buf_[2];

    // sendmsg reads both the iovec array and msghdr asynchronously, so both live with the Client.
    static constexpr uint32_t kMaxSendIov = 16;
    SegmentQueue<8> segments_;
    output_limit::Account output_;
    static_assert(sizeof(segments_) + sizeof(output_) == 216);
    iovec send_iov_[kMaxSendIov] = {};
    msghdr send_msg_ = {};

    // --- executor-facing completion routing and cold shared state ------------------------------
    // notify_sender reads ifid_thread_ and wb_slot_ to route completions; id_ identifies clients
    // for cross-shard work. Co-locate those fields on one shared line. WATCH/reference atomics and
    // retire_queued_ can also change here; output append and atomic-group counters instead occupy
    // IO-private lines above. The static_asserts pin the separation of those per-op IO writes.
    alignas(64) std::atomic<bool> retire_queued_{false};  // 1920
    std::atomic<uint32_t> wb_slot_{kNoWbSlot};            // 1924
    std::atomic<uint32_t> ifid_thread_{0};                // 1928
    std::atomic<uint32_t> paused_reads_{0};               // 1932: see paused_reads()
    MultiSession* multi_session_ = nullptr;               // 1936
    std::atomic<uint64_t> watch_generation_{0};           // 1944
    std::atomic<uint32_t> watched_refs_{0};               // 1952
    std::atomic<bool> watch_dirty_{false};                // 1956
    std::atomic<bool> wants_executed_{false};             // 1957
    uint64_t id_ = 0;                                     // 1960
    uint32_t obuf_soft_since_s_ = 0;                      // 1968: valid when output_.timing
    bool obuf_tracking_ = false;      // 1972: flips once per arm/disarm, never per append
    bool authenticated_ = false;      // 1973: requirepass state
    int16_t keyless_shard_ = -1;      // 1974: where this connection's zero-key scripts run
    uint32_t acl_user_idx_ = 0;       // 1976: ACL user handle
    uint32_t tls_slot_ = kNoTlsSlot;  // 1980: out-of-line TlsConn handle
#if TOMO_STRICT_BUILD
    // This tail travels with the Client: two lines. Only IO touches last_nb (its own line).
    // STRICT5POLL: the pipeline's progress word and the sleeper mask share the second line, which
    // carries nothing else (owners write it; IO reads it only in the post-drain backstop).
    // progress = (op id of the latest applied NB write + 1) << 1 | 1 while an owner may be asleep
    // on this connection. The owner that applies an NB write publishes it with one exchange that
    // also clears and returns the sleeper flag (a late completer restores the larger value);
    // pollers only load it. sleepers names the owners that registered before sleeping (one bit
    // per owner thread).
    alignas(64) uint64_t strict_last_nb_ = UINT64_MAX;
    [[maybe_unused]] std::atomic<uint64_t> seen_{0};  // the default order's, below
    std::unique_ptr<NotifyAhead> events_ahead_;       // IO only, in the padding after seen_
    alignas(64) std::atomic<uint64_t> strict_progress_{0};
    std::atomic<uint64_t> strict_sleepers_[2]{};
    void strict_reset() {
        strict_last_nb_ = UINT64_MAX;
        strict_progress_.store(0, std::memory_order_relaxed);
        strict_sleepers_[0].store(0, std::memory_order_relaxed);
        strict_sleepers_[1].store(0, std::memory_order_relaxed);
    }
#else
    // A line of its own: see seen(). Only a read of several keys asks for it, and an owner writes it only
    // for a key with versions. The allocator gives 2,048 bytes for 1,985, so it takes no memory.
    alignas(64) std::atomic<uint64_t> seen_{0};  // 1984
    std::unique_ptr<NotifyAhead> events_ahead_;  // IO only, written once at the first heard event
#endif
};

constexpr size_t Client::wb_rob_offset() { return offsetof(Client, rob_); }
static_assert(Client::wb_rob_offset() == 128);
constexpr size_t Client::acl_user_idx_offset() { return offsetof(Client, acl_user_idx_); }
static_assert(Client::acl_user_idx_offset() + sizeof(uint32_t) <= sizeof(Client));
constexpr size_t Client::connection_flags_offset() { return offsetof(Client, connection_flags_); }
static_assert(Client::connection_flags_offset() == 55,
              "connection flags moved: re-run the declaration-order Client mirror probe");
constexpr size_t Client::tls_slot_offset() { return offsetof(Client, tls_slot_); }
static_assert(Client::tls_slot_offset() == 1980,
              "TLS slot moved: re-run the declaration-order Client mirror probe");

// Completion-routing fields ifid_thread_, wb_slot_ and id_ share one 64-byte line. Per-append
// held_storage_ and per-atomic-command atomic_groups_io_ occupy IO-private lines so those writes
// do not invalidate the routing line that executors read. The assertions lock both placements.
// A regression here is invisible in pure GET/SET cells and paid by atomic/cross-shard workloads.
constexpr size_t Client::executor_line_offset() { return offsetof(Client, retire_queued_); }
constexpr size_t Client::wb_slot_offset() { return offsetof(Client, wb_slot_); }
constexpr size_t Client::ifid_thread_offset() { return offsetof(Client, ifid_thread_); }
constexpr size_t Client::id_offset() { return offsetof(Client, id_); }
constexpr size_t Client::obuf_bytes_offset() { return offsetof(Client, held_storage_); }
constexpr size_t Client::atomic_groups_io_offset() { return offsetof(Client, atomic_groups_io_); }
constexpr size_t Client::inline_scanned_offset() { return offsetof(Client, inline_scanned_); }
static_assert(Client::inline_scanned_offset() == 76, "Inline cursor must consume IO-only padding");
constexpr size_t Client::msr_flags_offset() { return offsetof(Client, msr_flags_); }
constexpr size_t Client::multibulk_offset() { return offsetof(Client, multibulk_); }
static_assert(Client::msr_flags_offset() == 89 && Client::multibulk_offset() == 96,
              "multishot receive state must stay inside the former IO padding at 89..95");
constexpr size_t Client::msr_streak_offset() { return offsetof(Client, msr_streak_); }
static_assert(Client::msr_streak_offset() == 73, "receive streak must use the padding at 73");
static_assert(Client::executor_line_offset() % 64 == 0, "executor-facing line must start a line");
static_assert(Client::wb_slot_offset() / 64 == Client::executor_line_offset() / 64,
              "wb_slot_ left the executor-facing line");
static_assert(Client::ifid_thread_offset() / 64 == Client::executor_line_offset() / 64,
              "ifid_thread_ left the executor-facing line");
static_assert(Client::id_offset() / 64 == Client::executor_line_offset() / 64,
              "id_ left the executor-facing line");
static_assert(Client::obuf_bytes_offset() / 64 == 0,
              "deferred output capacity is IO-owned: it belongs on the io-hot line");
static_assert(Client::atomic_groups_io_offset() / 64 == 1,
              "atomic_groups_io_ is written per atomic op: it belongs on io-only line 1");

// Client is resident per connection and its IO-hot head is layout-sensitive. The 2048-byte lock
// includes persistent zero-copy send state (segment queue, iovec window, msghdr) required across
// send CQEs; layout changes require a separate review of cache placement and idle memory.
#if TOMO_STRICT_BUILD
// The strict tail: the IO line (last NB) and the owner line (progress, sleepers), as in the
// measured polling gate; the park-and-wake slot waiters (2 KiB) and parked mask are gone.
static_assert(sizeof(Client) == 2112, "strict Client: the default layout plus two strict lines");
constexpr size_t Client::strict_tail_offset() { return offsetof(Client, strict_last_nb_); }
constexpr size_t Client::strict_progress_offset() { return offsetof(Client, strict_progress_); }
static_assert(Client::strict_tail_offset() == 1984);
static_assert(Client::strict_progress_offset() == 2048);
static_assert(sizeof(std::atomic<uint8_t>) == 1 && std::atomic<uint8_t>::is_always_lock_free);
#else
static_assert(sizeof(Client) == 2048, "Client grew: re-check the io-hot line packing and idle RSS");
#endif

}  // namespace tomo
