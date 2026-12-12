// Provided-buffer ring, constants, per-thread counters and the boot probe for the io_uring
// receive of plain TCP connections: one multishot recv per connection. uring-recv-ring 0 switches
// large receives to single-shot; the default -1 resizes the ring (src/core/recv_multishot.inc,
// IoLoop::on_recv_multishot in io_loop.h). The setting is boot-only; the epoll engine, TLS and
// AF_UNIX connections never use it.
//
// One RecvBufferRing per IoLoop ring, touched only by that ring's issuer. A multishot recv with
// IOSQE_BUFFER_SELECT makes the kernel pick the ring's head buffer for every completion; the
// issuer copies the bytes into the connection's ordinary read buffer and then returns the buffer
// at the ring tail. Returns are written immediately (recycle) but made visible to the kernel in
// one store per loop pass (publish). Every completion owns a whole buffer.
//
// PARKING. Bytes that do not fit the read buffer yet are parked as a Slice (buffer, offset,
// length) at the tail of the connection's FIFO (Client::msr_head/msr_tail, 24-bit slice ids).
// A buffer returns to the ring only when the kernel is done with it AND no parked slice still
// references it.
//
// Memory: the descriptor ring (count x 16 bytes) and the pool (count x size bytes) are private
// anonymous mappings owned here, registered with IORING_REGISTER_PBUF_RING. The kernel pins the
// descriptor pages at registration and writes into a pool buffer only while a buffer-select
// receive runs on the issuer, so both mappings may be released once every such receive has been
// cancelled (shutdown_on_issuer) and the ring has been torn down (shutdown_clients_after_join),
// or when no receive was ever submitted. Registration ends with the ring.
#pragma once
#include <liburing.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

// Legacy buffers for uring-recv-ring 0: 512 x 4 KiB (2 MiB). Measured equal to 512 x 16 KiB on
// pipeline-1 and pipeline-32 at a quarter of the memory. Test images override these legacy
// constants (Makefile RECV_TEST_BUF_SIZE / RECV_TEST_BUF_COUNT); auto uses 64..128 x 4 KiB.
#ifndef TOMO_RECV_BUF_SIZE
#define TOMO_RECV_BUF_SIZE 4096
#endif
#ifndef TOMO_RECV_BUF_COUNT
#define TOMO_RECV_BUF_COUNT 512
#endif

namespace tomo {

inline constexpr uint32_t kRecvBufSize = TOMO_RECV_BUF_SIZE;    // bytes per provided buffer
inline constexpr uint32_t kRecvBufCount = TOMO_RECV_BUF_COUNT;  // provided buffers per IO thread
static_assert(kRecvBufSize >= 512 && kRecvBufSize <= (1u << 20) &&
                  (kRecvBufSize & (kRecvBufSize - 1)) == 0,
              "provided-buffer size: a power of two in 512 B..1 MiB");
static_assert(kRecvBufCount >= 1 && kRecvBufCount <= 32768 &&
                  (kRecvBufCount & (kRecvBufCount - 1)) == 0,
              "provided-buffer count: a power of two in 1..32768 (16-bit buffer ids)");

// Adaptive switching (recv_multishot.inc): a multishot completion of at least this many bytes
// moves its connection to the plain single-shot recv; this many small single-shot receives in a
// row move it back. Measured on 1.1.2 + multishot: always-multishot lost 11.7% on loopback SET
// pipeline 32 (about 9.6 kB per receive, each byte copied once more out of a provided buffer);
// with these values that loss is gone and network pipeline 1 keeps its +13..14%.
inline constexpr uint32_t kRecvAdaptiveBytes = 2048;
inline constexpr uint8_t kRecvAdaptiveStreak = 4;

// ENOBUFS bridge (recv_multishot.inc, msr_bridge): a request that ended for lack of a provided
// buffer, or an arm refused because parked bytes pin every buffer, is followed by ONE plain
// single-shot recv into the connection's read buffer; the arm after its completion is multishot
// again. The bridge reuses kMsrSingle with these two streak values (never reached by the adaptive
// count, which stops at kRecvAdaptiveStreak) and leaves the adaptive counters alone.
inline constexpr uint8_t kRecvBridgeArmed = 0xfe;  // the next receive is the bridge's recv
inline constexpr uint8_t kRecvBridgeDone = 0xff;   // the bridge received; the next arm is multishot
static_assert(kRecvAdaptiveStreak < kRecvBridgeArmed, "bridge marks lie outside the adaptive count");

// Contract: the indexed IO issuer is the only writer and updates with relaxed load/store (no
// RMW). INFO samples live values; the shutdown report reads after join. Cache-line alignment
// keeps adjacent issuers apart. Everything stays zero on threads whose ring has no buffers.
struct alignas(64) RecvMultishotCounters {
    std::atomic<uint64_t> enabled{0};      // 1 once this thread registered its buffer ring
    std::atomic<uint64_t> arms{0};         // multishot recv SQEs prepared (first arms + re-arms)
    std::atomic<uint64_t> rearms{0};       // arms after a completion without IORING_CQE_F_MORE
    std::atomic<uint64_t> completions{0};  // completions that carried a provided buffer
    std::atomic<uint64_t> bytes{0};        // bytes copied from provided buffers into read buffers
    std::atomic<uint64_t> ends{0};         // completions without IORING_CQE_F_MORE
    std::atomic<uint64_t> enobufs{0};      // ...of which -ENOBUFS (the ring had no buffer)
    std::atomic<uint64_t> holds{0};        // slices parked because the read buffer was full
    std::atomic<uint64_t> held{0};         // slices parked right now (gauge)
    std::atomic<uint64_t> held_hwm{0};     // most slices parked at once
    std::atomic<uint64_t> cancels{0};      // cancellations submitted (backpressure, close, switch)
    // Adaptive switching between multishot and single-shot receive (recv_multishot.inc)
    std::atomic<uint64_t> adaptive{0};      // 1 when this thread switches connections adaptively
    std::atomic<uint64_t> to_single{0};     // connections moved from multishot to single-shot
    std::atomic<uint64_t> to_multishot{0};  // connections moved back to multishot
    std::atomic<uint64_t> single_recvs{0};  // single-shot receives with bytes, in that state

    static void bump(std::atomic<uint64_t>& counter, uint64_t n = 1) {
        counter.store(counter.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    }
};
inline std::array<RecvMultishotCounters, 128> recv_multishot_counters{};

// Plain copy for reports; read with relaxed loads (live) or after join (shutdown report).
struct RecvMultishotSnapshot {
    uint64_t enabled = 0, arms = 0, rearms = 0, completions = 0, bytes = 0, ends = 0,
             enobufs = 0, holds = 0, held = 0, held_hwm = 0, cancels = 0;
    uint64_t adaptive = 0, to_single = 0, to_multishot = 0, single_recvs = 0;
};
inline RecvMultishotSnapshot recv_multishot_snapshot(uint32_t tid) {
    RecvMultishotSnapshot s;
    if (tid >= recv_multishot_counters.size()) return s;
    const RecvMultishotCounters& c = recv_multishot_counters[tid];
    constexpr auto r = std::memory_order_relaxed;
    s.enabled = c.enabled.load(r);
    s.arms = c.arms.load(r);
    s.rearms = c.rearms.load(r);
    s.completions = c.completions.load(r);
    s.bytes = c.bytes.load(r);
    s.ends = c.ends.load(r);
    s.enobufs = c.enobufs.load(r);
    s.holds = c.holds.load(r);
    s.held = c.held.load(r);
    s.held_hwm = c.held_hwm.load(r);
    s.cancels = c.cancels.load(r);
    s.adaptive = c.adaptive.load(r);
    s.to_single = c.to_single.load(r);
    s.to_multishot = c.to_multishot.load(r);
    s.single_recvs = c.single_recvs.load(r);
    return s;
}

// Issuer-owned provided-buffer ring. Not copyable; inactive until setup() succeeds.
class RecvBufferRing {
public:
    static constexpr uint32_t kNoSlice = 0xffffff;  // 24-bit FIFO link: no slice
    static constexpr uint16_t kDetached = 0xffff;  // slice owns a copy outside the pool
    static constexpr int kGroup = 0;  // buffer group id; each IoLoop ring has its own namespace

    // Parked bytes [off, off + len) of buffer bid, and the next slice of the same connection.
    struct Slice {
        uint32_t off = 0;
        uint32_t len = 0;
        uint32_t next = kNoSlice;
        uint16_t bid = 0;
    };

    RecvBufferRing() = default;
    ~RecvBufferRing() { release(); }
    RecvBufferRing(const RecvBufferRing&) = delete;
    RecvBufferRing& operator=(const RecvBufferRing&) = delete;

    // Issuer only, on an enabled native ring (SINGLE_ISSUER registration). count is a power of
    // two <= 32768 and size a power of two. Returns 0, or a negative errno with nothing
    // registered or mapped.
    int setup(io_uring* ring, uint32_t count, uint32_t size, uint16_t group = kGroup) {
        if (br_ || !count || count > 32768 || (count & (count - 1)) || !size) return -EINVAL;
        const size_t ring_bytes = size_t(count) * sizeof(io_uring_buf);
        const size_t pool_bytes = size_t(count) * size;
        void* descriptors = ::mmap(nullptr, ring_bytes, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (descriptors == MAP_FAILED) return -errno;
        void* pool = ::mmap(nullptr, pool_bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (pool == MAP_FAILED) {
            const int error = -errno;
            ::munmap(descriptors, ring_bytes);
            return error;
        }
        try {
            bufs_.assign(count, Buffer{});
            slices_.clear();
            slices_.reserve(count);
        } catch (const std::bad_alloc&) {
            ::munmap(pool, pool_bytes);
            ::munmap(descriptors, ring_bytes);
            return -ENOMEM;
        }
        auto* br = static_cast<io_uring_buf_ring*>(descriptors);
        io_uring_buf_ring_init(br);
        io_uring_buf_reg reg{};
        reg.ring_addr = reinterpret_cast<uint64_t>(descriptors);
        reg.ring_entries = count;
        reg.bgid = group;
        const int rc = io_uring_register_buf_ring(ring, &reg, 0);
        if (rc < 0) {
            bufs_.clear();
            bufs_.shrink_to_fit();
            ::munmap(pool, pool_bytes);
            ::munmap(descriptors, ring_bytes);
            return rc;
        }
        br_ = br;
        pool_ = static_cast<char*>(pool);
        count_ = count;
        size_ = size;
        mask_ = io_uring_buf_ring_mask(count);
        for (uint32_t bid = 0; bid < count; ++bid)
            io_uring_buf_ring_add(br_, data(static_cast<uint16_t>(bid)), size_,
                                  static_cast<uint16_t>(bid), mask_, static_cast<int>(bid));
        io_uring_buf_ring_advance(br_, static_cast<int>(count));
        return 0;
    }

    // Unmap both regions. Callers guarantee that no buffer-select receive can still run (see the
    // file comment); idempotent.
    void release() {
        if (pool_) ::munmap(pool_, size_t(count_) * size_);
        if (br_) ::munmap(br_, size_t(count_) * sizeof(io_uring_buf));
        pool_ = nullptr;
        br_ = nullptr;
        pending_ = 0;
        pinned_ = 0;
        free_slice_ = kNoSlice;
        std::vector<Buffer>().swap(bufs_);
        std::vector<Slice>().swap(slices_);
    }

    bool active() const { return br_ != nullptr; }
    uint32_t count() const { return count_; }
    uint32_t size() const { return size_; }
    char* data(uint16_t bid) const { return pool_ + size_t(bid) * size_; }
    uint32_t pinned() const { return pinned_; }  // buffers referenced by parked slices

    // One completion in buffer bid: the completion owns the whole buffer, so the kernel is done
    // with it. Returns the offset of its bytes.
    uint32_t take(uint16_t bid) {
        bufs_[bid].done = true;
        return 0;
    }

    // Return bid to the ring once the kernel is done with it and no parked slice references it.
    // Written beyond the published tail, so the kernel cannot see it until publish().
    bool release_if_idle(uint16_t bid) {
        Buffer& b = bufs_[bid];
        if (!b.done || b.refs) return false;
        b.done = false;
        io_uring_buf_ring_add(br_, data(bid), size_, bid, mask_, pending_++);
        return true;
    }
    // One release store makes every recycled buffer visible to the kernel.
    void publish() {
        if (!pending_) return;
        io_uring_buf_ring_advance(br_, pending_);
        pending_ = 0;
    }
    bool unpublished() const { return pending_ != 0; }

    // Parked slices. A slice holds a reference on its buffer until it is freed.
    uint32_t slice_new(uint16_t bid, uint32_t off, uint32_t len) {
        uint32_t index;
        if (free_slice_ != kNoSlice) {
            index = free_slice_;
            free_slice_ = slices_[index].next;
        } else {
            if (slices_.size() >= kNoSlice) std::abort();  // 16M parked slices: impossible
            slices_.emplace_back();  // allocation failure terminates, like other IO containers
            index = static_cast<uint32_t>(slices_.size() - 1);
        }
        Slice& s = slices_[index];
        s.off = off;
        s.len = len;
        s.next = kNoSlice;
        s.bid = bid;
        if (bufs_[bid].refs++ == 0) ++pinned_;
        return index;
    }
    // The caller copied the slice into owned storage. Detach its buffer reference
    // immediately; the FIFO link remains live until those owned bytes are delivered.
    void slice_detach(uint32_t index) {
        Slice& s = slices_[index];
        if (--bufs_[s.bid].refs == 0) --pinned_;
        s.bid = kDetached;
        s.off = 0;
    }
    Slice& slice(uint32_t index) { return slices_[index]; }
    // Drop the slice's buffer reference; the caller then offers the buffer to release_if_idle.
    uint16_t slice_free(uint32_t index) {
        Slice& s = slices_[index];
        const uint16_t bid = s.bid;
        if (bid != kDetached && --bufs_[bid].refs == 0) --pinned_;
        s.next = free_slice_;
        free_slice_ = index;
        return bid;
    }

private:
    struct Buffer {
        uint32_t refs = 0;  // parked slices referencing this buffer
        bool done = false;  // the kernel no longer uses it
    };
    io_uring_buf_ring* br_ = nullptr;
    char* pool_ = nullptr;
    uint32_t count_ = 0;
    uint32_t size_ = 0;
    int mask_ = 0;
    int pending_ = 0;
    uint32_t pinned_ = 0;
    uint32_t free_slice_ = kNoSlice;
    std::vector<Buffer> bufs_;
    std::vector<Slice> slices_;
};

// Boot capability probe on a throwaway ring and AF_UNIX socket pair; the server's rings are not
// touched. Passes when this kernel registers a provided-buffer ring, completes a buffer-select
// multishot recv into it with IORING_CQE_F_BUFFER, and keeps the request armed
// (IORING_CQE_F_MORE). The request is cancelled and reaped before the ring, sockets and buffers
// go. Returns 0 or a negative errno (-EOPNOTSUPP when a completion has the wrong shape).
inline int recv_multishot_probe() {
    io_uring ring{};
    int rc = io_uring_queue_init(8, &ring, 0);
    if (rc < 0) return rc;
    int result = -EOPNOTSUPP;
    int sv[2] = {-1, -1};
    bool armed = false;
    RecvBufferRing buffers;
    do {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
            result = -errno;
            break;
        }
        rc = buffers.setup(&ring, 2, 64);
        if (rc < 0) {
            result = rc;
            break;
        }
        io_uring_sqe* sqe = io_uring_get_sqe(&ring);
        if (!sqe) break;
        io_uring_prep_recv_multishot(sqe, sv[0], nullptr, 0, 0);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = RecvBufferRing::kGroup;
        sqe->user_data = 1;
        rc = io_uring_submit(&ring);
        if (rc != 1) {
            result = rc < 0 ? rc : -EIO;
            break;
        }
        armed = true;
        if (::write(sv[1], "p", 1) != 1) {
            result = -errno;
            break;
        }
        io_uring_cqe* cqe = nullptr;
        __kernel_timespec timeout{};
        timeout.tv_sec = 1;
        rc = io_uring_wait_cqe_timeout(&ring, &cqe, &timeout);
        if (rc < 0) {
            result = rc;
            break;
        }
        const bool more = cqe->flags & IORING_CQE_F_MORE;
        if (cqe->res == 1 && (cqe->flags & IORING_CQE_F_BUFFER) && more)
            result = 0;
        else if (cqe->res < 0)
            result = cqe->res;
        if (!more) armed = false;
        io_uring_cqe_seen(&ring, cqe);
    } while (false);
    // End a still-armed request and wait (bounded) for its final completion.
    if (armed) {
        if (io_uring_sqe* sqe = io_uring_get_sqe(&ring)) {
            io_uring_prep_cancel64(sqe, 1, 0);
            sqe->user_data = 2;
            if (io_uring_submit(&ring) == 1) {
                for (int waits = 0; armed && waits < 4; ++waits) {
                    io_uring_cqe* cqe = nullptr;
                    __kernel_timespec timeout{};
                    timeout.tv_sec = 1;
                    if (io_uring_wait_cqe_timeout(&ring, &cqe, &timeout) < 0) break;
                    if (cqe->user_data == 1 && !(cqe->flags & IORING_CQE_F_MORE)) armed = false;
                    io_uring_cqe_seen(&ring, cqe);
                }
            }
        }
    }
    io_uring_queue_exit(&ring);
    if (sv[0] >= 0) ::close(sv[0]);
    if (sv[1] >= 0) ::close(sv[1]);
    // An unreaped request only ever had EOF left to read: it can write no pool byte.
    buffers.release();
    return result;
}

// The probe runs once per process, on the first IO issuer that asks (C++ static initialization
// serializes the others); one warning names the reason when every IO thread must fall back.
// A test image built with TOMO_RECV_FORCE_SINGLE_SHOT (Makefile RECV_TEST_SINGLE_SHOT=1) takes
// this fallback without probing.
inline int recv_multishot_supported() {
    static const int support = [] {
#ifdef TOMO_RECV_FORCE_SINGLE_SHOT
        const int rc = -EOPNOTSUPP;
        std::fprintf(stderr, "test image: TOMO_RECV_FORCE_SINGLE_SHOT skips the probe\n");
#else
        const int rc = recv_multishot_probe();
#endif
        if (rc < 0)
            std::fprintf(stderr,
                         "WARNING: io_uring multishot receive: this kernel does not complete a "
                         "buffer-select multishot recv (%s); every IO thread keeps single-shot "
                         "recv\n",
                         std::strerror(-rc));
        return rc;
    }();
    return support;
}

}  // namespace tomo
