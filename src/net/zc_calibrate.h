// Cold loan calibration, at boot only. Only main and the socket unit instantiate the trials.
//
// From which size on is it cheaper to lend a value to its reply than to copy it? The copy costs more
// with every byte, the loan costs the same for all: a registry entry, two more pieces in the send
// and a message back to the owner. The kernel's own copy into the socket is common to both. So the
// crossing depends on how fast a core copies, and most of all on whether the value lies in its
// caches, against how fast it follows pointers. It does not depend on the network: what the card
// does with the bytes is the same for both. The probe prices whole replies through the production
// queue, over a pair of local sockets.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace tomo {
#ifdef TOMO_B5_MERIT
inline int64_t zc_boot_request = -1;  // historic socket fixture
#endif

namespace zc {
enum class Arm { Copy, Loan, Packed };

// One way in which the server meets a reply: alone or as deep in a pipeline as one trial holds, the
// loan returned on its owner or through the channel, the value in the caches of the core or not.
struct Situation {
    uint32_t depth;
    bool remote, cold;
};

struct Price {
    double gain = 0, error = 0;  // copy less loan in ns per reply, summed over the situations
    bool clear() const { return std::abs(gain) > error; }
    bool pays() const { return gain > error; }
};

// The price of one size in all of these situations. Which of them a workload is made of nobody knows
// at boot, so they count the same. A loan saves most for values that come from memory and costs a
// little for those that a core has at hand. (Once every single situation had to win, by more than the
// largest disturbance seen in any, and no size ever did.)
//
// `run` makes one run and says what it took, 0 if it failed. Each round runs both ways twice in every
// situation, in turned order. What disturbs a run only makes it longer, so the least one is what the
// work costs, and each further round corrects what an earlier one got wrong. The error is what two
// series of the same work differ by. Every series has a `place` of its own for its data: how fast a
// core copies a block depends on where source and target lie, some places take three times as long,
// and a probe that kept one address took a single such place for the machine. The rounds end when two
// in a row are clear and agree, or when there is no time for `more`: then both cost about the same.
template<class Run, class More>
Price price(const std::array<Situation, 8>& all, uint64_t resolution, Run&& run, More&& more) {
    std::array<std::array<uint64_t, 4>, 8> cost;  // copy, copy again, loan, loan again
    for (auto& c : cost) c.fill(UINT64_MAX);
    Price now, before;
    unsigned round = 0;
    do {
        for (unsigned s = 0; s < all.size(); ++s)
            for (unsigned k = 0; k < 4; ++k) {
                const unsigned which = std::array{0, 2, 3, 1}[round % 2 ? 3 - k : k];
                const uint64_t took = run(all[s], which >= 2, 2 * round + which % 2);
                if (!took) return {};
                cost[s][which] = std::min(cost[s][which], took);
            }
        before = std::exchange(now, {});
        for (unsigned s = 0; s < all.size(); ++s) {
            const auto& c = cost[s];
            const auto apart = [](uint64_t a, uint64_t b) { return a > b ? a - b : b - a; };
            const double off = double(std::max({apart(c[0], c[1]), apart(c[2], c[3]), resolution})) / all[s].depth;
            now.gain += (double(std::min(c[0], c[1])) - double(std::min(c[2], c[3]))) / all[s].depth;
            now.error += off * off;
        }
        now.error = std::sqrt(now.error);
        ++round;
    } while (!(now.clear() && before.clear() && now.pays() == before.pays()) && more());
    return now;
}

// The least size from which on lending pays, not below `least`: from the largest value down by halves
// for as long as it does, then by quarters of the half in which it stopped. Sizes in between count
// with their neighbours, for what a loan saves only grows with the size. The answer is then known to a
// quarter; near the crossing both ways cost the same, so a finer one would not be a better one. 0: not
// even the largest pays. At most `crossover_sizes` are tried.
constexpr unsigned crossover_sizes(uint32_t least, uint32_t end) { return std::bit_width(end / least) + 3; }
template<class Pays>
uint32_t crossover(uint32_t least, uint32_t end, Pays&& pays) {
    uint32_t best = 0, n = end;
    while (n >= least && pays(n)) {
        best = n;
        n /= 2;
    }
    if (!best) return 0;
    const uint32_t from = best, quarter = (best - n) / 4;
    for (uint32_t k = 1; k < 4 && from - k * quarter >= least && pays(from - k * quarter); ++k)
        best = from - k * quarter;
    return best;
}

struct Receipt {
    int64_t request = 0;
    uint32_t effective = 0;
    uint32_t tested = 0, upper = 0;
    uint64_t elapsed = 0, scratch = 0, peak = 0, null_error = 0, trials = 0;
    const char* failure = nullptr;

    const char* status() const {
        if (failure) return failure;
        if (request != -1) return request ? "fixed" : "off";
        if (!upper) return "unavailable";
        if (!tested) return "uncovered-tail";
        return effective ? "supported" : "no-win";
    }

    void charge(uint64_t bytes) {
        scratch = std::max(scratch, bytes);
        peak = std::max(peak, scratch);
    }
};

inline Receipt boot;
inline uint64_t boot_generation;
// A fixed value, from the boot configuration or a running server. The crossing is measured at boot
// alone (startup): that takes longer than a running server may leave its clients without an answer.
inline Receipt requested(int64_t request) {
    Receipt r{request};
    if (request > 0) r.effective = static_cast<uint32_t>(request);
    return r;
}

// Price in private storage, before the control writer closes admission.
// No hardware discovery, scratch or clock read for disabled/fixed settings.
template<class Probe, class Clock>
Receipt prepare(int64_t request, Probe&& probe, Clock&& clock) {
    Receipt r{request};
    if (request < -1 || request > UINT32_MAX) {
        r.failure = "range";
    } else if (request >= 0) {
        r.effective = static_cast<uint32_t>(request);
    } else {
        const auto start = clock();
        try {
            probe(r);
        } catch (const std::bad_alloc&) {
            r.failure = "allocation";
        }
        const auto finish = clock();
        if (start && finish > start) r.elapsed = finish-start;
        else r.failure = "clock";
        if (r.failure) r.effective = 0;
    }
    return r;
}

// Single control writer, under the closed gate. outstanding includes pending
// returns, even for clients being adopted. The caller must keep the gate
// closed while draining, then retry the same off change before ACK.
struct Generation {
    Receipt active{};
    uint64_t number = 0;
    bool draining = false;

    bool apply(const Receipt& r, bool outstanding) {
        if (r.failure || number == UINT64_MAX || (draining && r.effective)) return false;
        draining = !r.effective && outstanding;
        if (draining) return false;
        active = r;
        ++number;
        return true;
    }
    bool lend(uint32_t bytes, bool tls = false, bool read_local = false) const {
        return !draining && !tls && !read_local && active.effective && bytes >= active.effective;
    }
};
}  // namespace zc
}  // namespace tomo

#ifdef TOMO_B5_SOCKET
#include "../core/hw_facts.h"
#include "../core/config.h"
#include "../core/thread.h"
#include "conn.h"
#include <cerrno>
#include <cpuid.h>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>

namespace tomo::zc {
// The copy arm formats the owner reply and appends it to IO storage. The
// loan arms pass actual store pointers through the production segment cursor.
// Use prepaid metadata and checked allocations here: c1's general-purpose
// SmallBuf and SegmentQueue growth assume malloc always succeeds.
class SocketTrial {
    static constexpr uint32_t kSegments = 3 * kRobWindow;
    static constexpr char crlf[] = "\r\n";
    struct Buffer {
        char* p;
        size_t left, written = 0;
        char* reserve(size_t n) {
            if (n > left) throw std::bad_alloc();
            return p + written;
        }
        void advance(size_t n) { written += n; left -= n; }
    };
    Receipt& receipt_;
    int fd_[2] = {-1, -1};
    uint32_t max_value_, max_depth_, byte_cap_, iov_cap_;
    uint64_t batch_;  // the most bytes of framed values that one trial has under way
    std::vector<char> values_, owner_, staged_, received_;
    size_t bytes_ = 0, allocated_ = sizeof(SocketTrial);
    uint32_t prepared_ = 0;
    size_t stride_ = 0;
    const size_t page_ = ::getpagesize();
    size_t source_at_ = 0, stage_at_ = 0;  // where in a page the values and the staged replies begin
    FlatStore store_;
    ReleaseChan returns_;
    LoopSignals signals_{};

    void allocate(std::vector<char>& buf, size_t size) {
        buf.resize(size);
        allocated_ += buf.capacity();
        receipt_.charge(allocated_);
    }

public:
    uint32_t released = 0, segments = 0, sends = 0;

    static uint64_t scratch(uint32_t n, uint64_t batch) {
        // Source, IO staging and receiver, one owner copy, and a header for each reply. The widest
        // header and trailing CRLF both fit in the inline reply. A page each to place the first two.
        return sizeof(SocketTrial) + 3 * batch + n + (kRobWindow + 1ull) * kInlineReply +
               2ull * ::getpagesize();
    }

    // `batch` bounds the bytes under way. Without it every size gets the full depth.
    SocketTrial(Receipt& r, uint32_t n, uint32_t depth, uint32_t byte_cap,
                uint32_t iov_cap = TOMO_B5_C1_IOV, uint64_t batch = 0)
        : receipt_(r), max_value_(n), max_depth_(depth), byte_cap_(byte_cap),
          iov_cap_(std::min<uint32_t>(iov_cap, TOMO_B5_C1_IOV)),
          batch_(batch ? batch : uint64_t(depth) * (uint64_t(n) + kInlineReply)) {
        const auto one = size_t(n) + kInlineReply;
        if (!n || !depth || depth > kRobWindow || !iov_cap_ || !byte_cap || batch_ < one ||
            batch_ > PTRDIFF_MAX / 4) throw std::bad_alloc();
        r.charge(allocated_);
        allocate(values_, batch_ + page_);
        allocate(owner_, one);
        allocate(staged_, batch_ + page_);
        allocate(received_, batch_);
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fd_) < 0)
            r.failure = "socketpair";
    }
    // How many values of n bytes one trial can have under way.
    uint32_t deepest(uint32_t n) const {
        return static_cast<uint32_t>(
            std::clamp<uint64_t>(batch_ / (uint64_t(n) + kInlineReply), 1, max_depth_));
    }
    ~SocketTrial() {
        close_peer();
        if (fd_[0] >= 0) ::close(fd_[0]);
    }
    void close_peer() {
        if (fd_[1] >= 0) ::close(fd_[1]);
        fd_[1] = -1;
    }
    // The golden section spreads any number of places evenly over the page.
    void place(uint32_t k) {
        const auto at = [&](uint32_t i) { return size_t(uint64_t{i * 2654435769u} * page_ >> 32); };
        source_at_ = at(2 * k);
        stage_at_ = at(2 * k + 1);
        prepared_ = 0;
    }
    char* source() { return values_.data() + source_at_; }
    char* stage() { return staged_.data() + stage_at_; }
    // Study-only adapter contract. A final loan must be able to lend
    // its CRLF as well. Build such values explicitly, outside the priced
    // arm. A normal c1 value has no such tail and cannot use this adapter.
    void populate(uint32_t n) {
        if (!n || n > max_value_ || n > UINT32_MAX-(sizeof(crlf)-1)) {
            receipt_.failure = "value";
            return;
        }
        if (prepared_ == n) return;
        prepared_ = n;
        stride_ = size_t(n) + sizeof(crlf)-1;
        for (uint32_t i = 0; i < deepest(n); ++i) {
            char* p = source() + size_t(i)*stride_;
            std::memset(p, i, n);
            std::memcpy(p+n, crlf, sizeof(crlf)-1);
        }
    }
    void condition(uint32_t n, uint32_t depth, uint32_t line, bool cold) {
        if (!line || !depth || depth > deepest(n)) { receipt_.failure = "geometry"; return; }
        populate(n);
        if (receipt_.failure) return;
        const size_t one = size_t(n) + kInlineReply;
        auto touch = [=](const char* p, size_t bytes) {
            auto access = [=](const char* q) {
                if (cold) __builtin_ia32_clflush(q);
                else (void)*static_cast<const volatile char*>(q);
            };
            for (size_t i = 0; i < bytes; i += line) access(p+i);
            access(p+bytes-1);
        };
        touch(source(), depth*stride_);
        touch(owner_.data(), one);
        touch(stage(), depth*one);
        touch(received_.data(), depth*one);
        __builtin_ia32_mfence();
    }

    template<class Clock>
    uint64_t run(uint32_t n, uint32_t depth, Arm arm, bool remote, Clock& clock) {
        if (receipt_.failure || !n || !depth || n > max_value_ || depth > deepest(n)) return 0;
        populate(n);
        if (receipt_.failure) return 0;
        bytes_ = released = sends = 0;
        SegmentQueue<kSegments> queue;
        std::array<std::unique_ptr<char[]>, kRobWindow> headers;
        uint32_t pins = 0;
        auto value = [&](uint32_t i) { return source() + size_t(i)*stride_; };
        auto release = [&](int32_t shard, const char* p) {
            if (shard || released >= pins || p != value(released)) receipt_.failure = "release";
            ++released;
            if (!remote) store_.unborrow(p);
            else if (!returns_.push(BorrowRelease{shard, p}, signals_))
                receipt_.failure = "return-channel";
        };
        const auto start = clock();
        try {
            size_t used = 0;
            if (arm == Arm::Packed) {
                Buffer out{owner_.data(), owner_.size()};
                reply_bulk_header(out, n);
                size_t bytes = depth*out.written + (depth-1)*(sizeof(crlf)-1);
                headers[0] = std::make_unique_for_overwrite<char[]>(bytes);
                receipt_.charge(allocated_ + bytes);
            }
            for (uint32_t i = 0; i < depth; ++i) {
                Buffer out{owner_.data(), owner_.size()};
                if (arm == Arm::Copy) {
                    reply_bulk(out, Slice(value(i), n));
                    std::memcpy(stage()+used, out.p, out.written);
                    used += out.written;
                    continue;
                }
                reply_bulk_header(out, n);
                if (arm == Arm::Loan) {
#ifdef TOMO_B5_MERIT
                    // Retain the historical c1 control in its socket fixture.
                    headers[i] = std::make_unique_for_overwrite<char[]>(out.written);
                    receipt_.charge(allocated_ + (i+1)*out.written);
                    std::memcpy(headers[i].get(), out.p, out.written);
                    if (!queue.append_static(headers[i].get(), out.written)) throw std::bad_alloc();
#else
                    if (!queue.append_loan_header(out.p, out.written, nullptr, 0, depth, true))
                        throw std::bad_alloc();
                    // The queue also reports what it has on loan, which values_ holds already.
                    receipt_.charge(allocated_ + queue.allocated_bytes() - size_t(pins)*n);
#endif
                } else {
                    // One framing block, each prior CRLF immediately
                    // before the next header. The final value owns its tail.
                    char* block = headers[0].get();
                    const size_t begin = used;
                    if (i) {
                        std::memcpy(block+used, crlf, sizeof(crlf)-1);
                        used += sizeof(crlf)-1;
                    }
                    std::memcpy(block+used, out.p, out.written);
                    used += out.written;
                    if (!queue.append_static(block+begin, used-begin)) throw std::bad_alloc();
                }
                store_.borrow(value(i));
                ++pins;
                const bool tail = arm == Arm::Packed && i+1 == depth;
                if (!queue.append_borrow(value(i), tail ? stride_ : n, 0)) {
                    store_.unborrow(value(i));
                    --pins;
                    throw std::bad_alloc();
                }
#ifdef TOMO_B5_MERIT
                if (arm == Arm::Loan && !queue.append_static(crlf, sizeof(crlf)-1))
#else
                if (arm == Arm::Loan && !queue.append_loan_crlf())
#endif
                    throw std::bad_alloc();
            }
            if (arm == Arm::Copy) {
                // A group can span multiple kernel transfers, but this
                // preflight never constructs a truncated 32-bit segment.
                if (used > UINT32_MAX) throw std::bad_alloc();
                if (!queue.append_static(stage(), used)) throw std::bad_alloc();
            }
            segments = queue.size();
            while (!queue.empty()) {
                iovec iov[kSegments];
                bool borrowed;
                uint32_t bytes;
                msghdr msg{};
                msg.msg_iov = iov;
                msg.msg_iovlen = queue.build_iov(iov, std::min(kSegments, iov_cap_),
                                                 byte_cap_, borrowed, bytes);
                const ssize_t sent = ::sendmsg(fd_[0], &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent <= 0 || size_t(sent) > received_.size()-bytes_) {
                    receipt_.failure = "send";
                    break;
                }
                ++sends;
                queue.consume(sent, release);
                size_t remaining = sent;
                while (remaining) {
                    const auto got = ::recv(fd_[1], received_.data()+bytes_, remaining, MSG_DONTWAIT);
                    if (got <= 0) { receipt_.failure = "recv"; break; }
                    remaining -= got;
                    bytes_ += got;
                }
                if (receipt_.failure) break;
            }
        } catch (const std::bad_alloc&) {
            receipt_.failure = "allocation";
        }
        queue.release_all(release);
        // One-thread socket-pair probe (B §4.3). Cross the same SPSC
        // release lane and retire every item, including after a short send.
        if (remote) {
            BorrowRelease r;
            while (returns_.recv(r)) {
                store_.unborrow(r.ptr);
                returns_.retire();
            }
        }
        for (auto& h : headers) h.reset();
        const auto finish = clock();
        if (!start || finish <= start) receipt_.failure = "clock";
        if (pins != released || store_.outstanding_borrows() || !returns_.quiesced())
            receipt_.failure = "lifetime";
        return receipt_.failure ? 0 : finish-start;
    }

    bool verify(uint32_t n, uint32_t depth) const {
        // Independent formatting and byte comparison outside the priced arm.
        char header[kInlineReply];
        const size_t len = std::snprintf(header, sizeof(header), "$%u\r\n", n);
        const size_t frame = len + n + sizeof(crlf)-1;
        if (!n || n != prepared_ || !depth || depth > deepest(n) || bytes_ != depth*frame) return false;
        for (uint32_t i = 0; i < depth; ++i) {
            const char* p = received_.data() + i*frame;
            if (std::memcmp(p, header, len) || std::memcmp(p+len+n, crlf, sizeof(crlf)-1))
                return false;
            for (size_t j = 0; j < n; ++j)
                if (p[len+j] != static_cast<char>(i)) return false;
        }
        return true;
    }
};
}  // namespace tomo::zc
#endif

#ifdef TOMO_B5_SOCKET
// The scratch FlatStore must not make main.o the first provider of the
// retiring stream hook. Use the existing command engine instantiation in
// each namespace, preserving the strict link's GOT and RELRO alignment.
namespace tomo {
extern template size_t kvobj_external_bytes<true>(const KvObj*, const void*, const KvObj*);
}
namespace tomo::zc {
namespace study {
struct GatherSlot {
    static constexpr uint32_t kInline = sizeof(const char*);
};

inline uint64_t now() {
    timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return uint64_t(ts.tv_sec)*1000000000 + ts.tv_nsec;
}

// The bytes that one clflush acts on, which the processor itself says. A virtual machine may name no
// caches and a small board has no third level. 0: not known.
inline uint32_t flush_line() {
    unsigned a = 0, b = 0, c = 0, d = 0;
    return __get_cpuid(1, &a, &b, &c, &d) ? (b >> 8 & 0xff) * 8 : 0;
}

inline unsigned socket_window() {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    int window = 0;
    socklen_t len = sizeof(window);
    int rc = ::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &window, &len);
    ::close(fd);
    return rc || len != sizeof(window) || window <= 0 ? 0 : window;
}

// The most memory that the probe took, a figure for INFO. The allocator's own high water is
// approximate, and not every allocator or version keeps one: without it the scratch that the trial
// counts itself stands alone. (Once a missing counter ended the probe, and -1 meant "no loans".)
struct Peak {
    Receipt& r;
    bool counting = false;
    explicit Peak(Receipt& receipt) : r(receipt) {
#ifdef TOMO_JEMALLOC
        counting = !mallctl("thread.peak.reset", nullptr, nullptr, nullptr, 0);
#endif
    }
    ~Peak() {
#ifdef TOMO_JEMALLOC
        uint64_t bytes = 0;
        size_t size = sizeof(bytes);
        if (counting && !mallctl("thread.peak.read", &bytes, &size, nullptr, 0))
            r.peak = std::max(r.peak, bytes);
#endif
    }
};

template<class Clock, class More>
Price price(SocketTrial& wire, Receipt& r, uint32_t line, uint64_t resolution, uint32_t n, Arm loan,
            Clock& clock, More&& more) {
    std::array<Situation, 8> all;
    for (unsigned i = 0; i < all.size(); ++i) all[i] = {i & 1 ? wire.deepest(n) : 1, bool(i & 2), bool(i & 4)};
    const auto p = zc::price(all, resolution, [&](const Situation& s, bool lend, unsigned place) -> uint64_t {
        if (r.failure) return 0;
        const Arm arm = lend ? loan : Arm::Copy;
        wire.place(place);
        wire.condition(n, s.depth, line, s.cold);
        ++r.trials;
        const auto cost = wire.run(n, s.depth, arm, s.remote, clock);
#ifdef TOMO_B5_MERIT
        const auto actual_segments = 3*s.depth;
#else
        const auto actual_segments = 2*s.depth + 1;
#endif
        const auto count = arm == Arm::Copy ? 1 : arm == Arm::Loan ? actual_segments : 2*s.depth;
        if (!r.failure && (!cost || !wire.verify(n, s.depth) || wire.segments != count ||
            wire.released != (arm == Arm::Copy ? 0 : s.depth))) r.failure = "framing";
        return r.failure ? 0 : cost;
    }, more);
    r.null_error = std::max(r.null_error, static_cast<uint64_t>(p.error / all.size()));
    return p;
}

inline void probe(Receipt& r, const tomokv_hw::Facts& f) {
    Peak peak(r);
    // A live request limit can shrink below an existing (or recovered)
    // value. The reader's range must cover every representable string.
    r.upper = kProtoMaxBulkLenRepresentable;
    const uint32_t line = flush_line();
    if (!line || !f.valid_alignment() || !f.monotonic_ns || !f.max_rw_bytes || !f.iov_max) {
        r.failure = "facts";
        return;
    }
    const auto cap = std::min<uint64_t>(f.max_rw_bytes, send_limits().bytes);
    const auto vectors = std::min<uint64_t>(f.iov_max, TOMO_B5_C1_IOV);
    const auto window = socket_window();
    if (!window) { r.failure = "socket-window"; return; }
    // What is under way fits one window of the socket and one send, for both ways alike. Small values
    // do so 64 at a time, large ones alone: the end is the value that fills the window by itself. (It
    // was the one of which 64 fill it, 3 KB, where a loan hardly pays yet.)
    const uint64_t batch = std::min<uint64_t>(window, cap);
    if (batch <= kInlineReply) return;
    const uint32_t end = std::min<uint64_t>(r.upper, batch - kInlineReply);
    if (SocketTrial::scratch(end, batch) > memory_room::system.now()) {
        r.failure = "memory";
        return;
    }
    SocketTrial wire(r, end, kRobWindow, cap, vectors, batch);
    if (r.failure) return;
    // A second in all, for somebody waits for the server: a slow machine makes fewer rounds, not a
    // longer boot. Every size may take an equal share of what is left. Most need far less.
    const uint64_t until = now() + 1'000'000'000;
    unsigned sizes = crossover_sizes(line, end);
    r.effective = crossover(line, end, [&](uint32_t n) {
        const uint64_t start = now(), share = (until > start ? until - start : 0) / sizes--;
        return price(wire, r, line, f.monotonic_ns, n, Arm::Loan, now,
                     [&] { return now() - start < share; }).pays();
    });
    r.tested = end;
}
}  // namespace study

// Once, before any worker serves.
inline void startup(Config& cfg, const tomokv_hw::Facts& f) {
#ifdef TOMO_B5_MERIT
    cfg.zc_min = zc_boot_request;
#endif
    boot = prepare(cfg.zc_min, [&](Receipt& r) { study::probe(r, f); }, study::now);
    boot_generation = 1;
}
}  // namespace tomo::zc
#endif
