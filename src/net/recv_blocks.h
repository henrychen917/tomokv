// IO-private payloads. The current buffer remains directly addressable from
// Client. Only a switch with a live prefix needs a retirement record.
#pragma once
#include "../base/geometry.h"
#include "memory_room.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>
#include <utility>
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif

namespace tomo {

inline const size_t kRbufInitial = ::getpagesize();
inline constexpr size_t kRbufHardCap = UINT32_MAX;  // RESP cursor width

// The receive memory of one worker: what its connections hold, and the blocks that came free.
//
// A connection with commands under way cannot use its block again before the last of them retires,
// so with a full pipeline it changes the block about once per batch. The block that came free lies at
// hand here for the next receive on this worker that needs one: it is warm, and the allocator's way
// for large blocks is long (some thousand instructions for 256 KB, a twentieth of all user
// instructions of a pipeline of 16 KB values). It belongs to the worker and to no connection.
//
// Nobody chose how many there may be. A spare is of use only to a connection whose own block is still
// read, so one that comes free stays only if no more bytes are at hand with it than the worker's
// connections have pinned at that moment. Those that lay here for a whole beat of the client cron go
// back, so none are left once the worker's receives stop turning them over. And when memory is short,
// that is when a block is more than a connection's equal share of what the system can give, it goes
// back at once.
struct alignas(64) ReceiveStats {
    // Allocation accounting can cross the accept and migration handoffs. `spare` is a part of
    // `allocated`, so a block that comes or goes changes neither.
    std::atomic<uint64_t> allocated{}, pinned{}, switched{}, copied{}, trims{}, growth{}, spare{};
    static void add(std::atomic<uint64_t>& counter, uint64_t delta) {
        counter.store(counter.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
    }

    // The worker that owns the connections calls these, and after the join the coordinator.
    // One of this capacity, or the next larger one that is at hand: `capacity` says which. So a load
    // that asks for several sizes in turn needs no set of each.
    char* take(size_t& capacity) {
        if (!std::has_single_bit(capacity) || spare.load(std::memory_order_relaxed) < capacity)
            return nullptr;
        unsigned i = std::countr_zero(capacity);
        while (i < sizes_.size() && !sizes_[i].top) ++i;
        if (i == sizes_.size()) return nullptr;
        auto& size = sizes_[i];
        Spare* block = size.top;
        size.top = block->next;
        size.least = std::min(size.least, --size.count);
        capacity = size_t{1} << i;
        add(spare, -capacity);
        poison(block, capacity, false);
        return reinterpret_cast<char*>(block);
    }
    // False: the caller frees it.
    bool keep(char* data, size_t capacity) {
        if (!std::has_single_bit(capacity) || scarce(capacity) ||
            spare.load(std::memory_order_relaxed) + capacity > pinned.load(std::memory_order_relaxed))
            return false;
        auto& size = sizes_[std::countr_zero(capacity)];
        size.top = new (data) Spare{size.top};
        ++size.count;
        add(spare, capacity);
        poison(size.top, capacity, true);
        return true;
    }
    // The end of a beat. True if blocks went back because memory is short: then the system needs their pages now,
    // and not in the allocator's time (ArenaDecay).
    [[gnu::noinline]] bool beat() {
        bool needed = false;
        for (unsigned i = 0; i < sizes_.size(); ++i) {
            auto& size = sizes_[i];
            const bool scant = scarce(size_t{1} << i);
            // The least that lay here since the last beat is what no receive needed.
            if (const uint32_t surplus = scant ? size.count : size.least) {
                needed |= scant;
                give_back(i, size.count - surplus);
            }
            size.least = size.count;
        }
        return needed;
    }
    void clear() {
        for (unsigned i = 0; i < sizes_.size(); ++i) give_back(i, 0);
    }

private:
    struct Spare { Spare* next; };  // written into the block itself
    struct Size {
        Spare* top = nullptr;
        uint32_t count = 0, least = 0;
    };
    // By power of two, up to the width of a cursor. A line of its own: others read the counters above.
    alignas(64) std::array<Size, 33> sizes_{};

    static bool scarce(size_t capacity) {
        return capacity > memory_room::per_connection.load(std::memory_order_relaxed);
    }
    // The top ones are warm, and stay.
    void give_back(unsigned i, uint32_t stay) {
        auto& size = sizes_[i];
        Spare** rest = &size.top;
        for (uint32_t n = stay; n; --n) rest = &(*rest)->next;
        for (Spare* block = std::exchange(*rest, nullptr); block;) {
            Spare* next = block->next;
            poison(block, size_t{1} << i, false);
            std::free(block);
            add(spare, -(uint64_t{1} << i));
            allocated.fetch_sub(uint64_t{1} << i, std::memory_order_relaxed);
            block = next;
        }
        size.count = stay;
        size.least = std::min(size.least, stay);
    }
    // A command that read its block too late would find a kept one in good order, and nobody would
    // notice. For the sanitizer it is as good as freed.
    static void poison([[maybe_unused]] Spare* block, [[maybe_unused]] size_t capacity, [[maybe_unused]] bool on) {
#if defined(__SANITIZE_ADDRESS__)
        (on ? __asan_poison_memory_region : __asan_unpoison_memory_region)(block + 1, capacity - sizeof(Spare));
#endif
    }
};
inline std::array<ReceiveStats, kMaxThreads> receive_stats;

struct ReceiveCredit {
    uint64_t allowance = kRbufInitial, used = 0, last = 0;
    bool exhausted = false;
    // What has happened to this window besides plain parsing, so that next() finds all of it with
    // one test: it was crossed (`last` is of the batch that is being parsed), a visit ended with
    // input left (`mark` is set), a visit took something and still left input that it had not
    // looked at (the parser, not the peer, is what the connection waits for), a visit left more
    // than the window has room for (what arrives now is asked for no longer).
    static constexpr uint8_t kCrossed = 1, kLeft = 2, kHeld = 4, kOver = 8;
    uint8_t passed = 0;
    // More than one visit took what the last window brought: `Batch::brought`, else `last`.
    bool several = false;
    // `used` when the last visit ended, less what crossings took off. A window has 32 bits, as the
    // cursors have, and so has the difference.
    uint32_t mark = 0;

    // What only the visits that leave input remember. It lies apart from the words that every command
    // touches.
    struct Batch {
        uint64_t peak = 0;     // the most that an earlier visit took of the batch that is being parsed
        uint64_t brought = 0;  // all that the last window brought
    };

    // At least a page, which is what a receive needs to bring anything; at most what the cursors can
    // count and this connection's share of the memory that the system can give. Two visits of 64
    // commands are 4 KB for commands of 20 bytes and 128 MB for commands of 1 MB: what a thousand
    // connections may hold cannot follow from the commands alone.
    static uint64_t bound(uint64_t bytes) {
        return std::clamp<uint64_t>(
            std::min(bytes, memory_room::per_connection.load(std::memory_order_relaxed)),
            kRbufInitial, kRbufHardCap);
    }

    // A crossing frame is indivisible. Do not charge another attempt,
    // nor allow a following complete frame against the old allowance.
    [[gnu::always_inline]] void admit(uint32_t bytes, bool queued, Batch& batch) {
        used += bytes;
        if (used < allowance) return;
        cross(queued, batch);
    }
    // What one visit takes is the measure of the parser, and the window is twice that, whether the
    // parser or the peer is the faster one. The parser finds the next visit's input when it comes
    // back, a steady batch arrives in one read, and a batch that is larger than its window is found
    // by doubling. What comes faster than it is parsed stays in the socket: here it only fills memory
    // (62 MB of a stream of 128 MB, and at the query limit the connection was closed).
    //
    // Never add visits up. A parser that keeps up with a stream has visits without end, for its
    // receives end inside a command more often than not: 24 MB of such a stream once gave one
    // connection a window of 16 MB, to be filled at the first slow command.
    [[gnu::cold, gnu::noinline]] void cross(bool queued, Batch& batch) {
        batch.brought = std::exchange(used, 0);
        mark -= uint32_t(batch.brought);  // the running visit began that far back
        last = std::max<uint64_t>(std::exchange(batch.peak, 0), uint32_t(0 - mark));
        several = batch.brought > last;
        queued |= held();
        exhausted = !queued;
        allowance = bound(queued ? 2 * last : last);
        passed |= kCrossed | kLeft;
    }
    void queued() {
        if (exhausted) {
            allowance = bound(2 * last);
            exhausted = false;
        }
    }
    // A visit has ended and left input. If that is the head of a command that is still arriving, the
    // parser took all it could: it has caught up, and what comes now opens a window of its own. The
    // batch may go on, so this visit counts for the next window too. Otherwise the parser is what
    // stopped, and the window stays. A visit that took nothing says nothing (the connection waits
    // for its turn, or for an earlier command).
    void left(bool looked_at, Batch& batch) {
        const uint32_t took = uint32_t(used) - mark;
        if (!took) return;
        if (looked_at) {
            settle(batch);
            batch.peak = took;
            passed = kLeft;
            return;
        }
        mark = uint32_t(used);
        batch.peak = std::max<uint64_t>(batch.peak, took);
        passed |= kLeft | kHeld;
    }
    // All that came is parsed. The next read opens a window of its own, with room for two of the
    // last: a steady batch arrives in one read, and one that shrinks gives its room back at once.
    void next(Batch& batch) {
        if (passed) [[unlikely]] return settle(batch);
        if (used) last = std::exchange(used, 0);
        exhausted = several = false;
        allowance = 2 * last <= kRbufInitial ? kRbufInitial : bound(2 * last);
    }
    // The same for a batch that took more than one visit, or one that crossed its window. The last
    // visit alone says nothing: by its few commands a batch a little above a page never got its room.
    [[gnu::cold, gnu::noinline]] void settle(Batch& batch) {
        last = std::max<uint64_t>({passed & kCrossed ? last : 0, std::exchange(batch.peak, 0),
                                   uint32_t(uint32_t(used) - mark)});
        batch.brought = std::max(passed & kCrossed ? batch.brought : 0, used);
        several = batch.brought > last;
        used = 0;
        exhausted = false;
        passed = 0;
        mark = 0;
        allowance = bound(2 * last);
    }
    // The worker has nothing left to do: the connection keeps nothing.
    void drain(Batch& batch) {
        next(batch);
        last = 0;
        several = false;
        allowance = kRbufInitial;
    }
    bool held() const { return passed & kHeld; }
    // The visit has left more than the window allows. That alone ends no request: a batch that is
    // here already brings nothing further, and its connection only waits for its turn. Bytes that
    // arrive in this state do (IoLoop::msr_place): the peer is still sending.
    bool over() const { return passed & kOver; }
    void set_over(bool full) { passed = full ? passed | kOver : passed & ~kOver; }
    size_t room(size_t suffix, bool partial) const {
        if (suffix + used < allowance) return allowance - used - suffix;
        if (!partial) return 0;
        // Only the parser can authorize extending an incomplete head.
        // Its declared argc and payload length are never allocation inputs.
        return std::min(kRbufHardCap - suffix, std::max(kRbufInitial, suffix));
    }
};
static_assert(sizeof(ReceiveCredit) == 32, "the credit stays within the words that every command touches");

// Cache lines of its own: most of it changes with every command, and the connections that were
// accepted before and after this one belong to other workers. What every command touches comes first.
struct alignas(64) ReceiveStorage {
    size_t capacity = 0;
    ReceiveCredit credit;
    // A framed refusal owns the next dispatch id even before publication.
    // Older slots in this block retire in order, so the last exclusive id
    // is a sufficient fence. The IO retire callback uses argv before flush.
    struct Pin {
        char* data;
        size_t capacity;
        uint64_t end;
        Pin* next;
    };
    Pin* first = nullptr;
    uint64_t current_end = 0;
    bool pinned = false;
    bool trim = false;
    uint32_t partial = 0;

    struct Frame {
        const char* block = nullptr;
        uint32_t offset = 0, length = 0;
        const char* bytes() const { return block + offset; }
    } head;
    ReceiveStats* owner = nullptr;
    // Client::restart_slots: from which number to which it went last, and how many it left out.
    uint64_t restarted_from = 0, restarted_at = 0, skipped = 0;
    uint64_t held = 0;
    uint64_t counted = 0;  // count_pinned, with every block that is pinned: the line ends here

    Pin* last = nullptr;

    uint64_t bridge_epoch = 0;
    uint64_t arenas = 0;  // Client::arena_bytes
    ReceiveCredit::Batch batch;
    uint32_t offered = 0; // room given to the plain receive that is armed (single-shot state)

    size_t allocated() const { return held + capacity; }
    size_t pinned_bytes() const { return held + (pinned ? capacity : 0); }
    // The part of the worker's pinned bytes that is this connection's. The worker alone writes that
    // figure, and decides by it what to keep. So a connection that moves with a pinned block (a
    // frame that waits for CLIENT PAUSE) takes its part off here, and the next worker counts it at the
    // next change. (It took off there what it had never counted, and the figure wrapped.)
    void count_pinned(uint64_t now) {
        if (!owner || now == counted) return;
        ReceiveStats::add(owner->pinned, now - counted);
        counted = now;
    }
    void account(ReceiveStats* next) {
        if (owner == next) return;
        count_pinned(0);
        if (owner) owner->allocated.fetch_sub(allocated(), std::memory_order_relaxed);
        owner = next;
        if (owner) owner->allocated.fetch_add(allocated(), std::memory_order_relaxed);
    }
    void pin(uint64_t id) {
        current_end = id + 1;
        if (pinned) return;
        pinned = true;
        count_pinned(pinned_bytes());
    }
    // The last command that read this block has retired, and it is off the pinned bytes. While the
    // connection lives, its worker may keep the block; a connection that ends gives everything back.
    void release_first(bool lives) {
        auto* p = first;
        first = p->next;
        if (!first) last = nullptr;
        held -= p->capacity;
        if (!lives || !owner || !owner->keep(p->data, p->capacity)) {
            if (owner) owner->allocated.fetch_sub(p->capacity, std::memory_order_relaxed);
            std::free(p->data);
        }
        delete p;
    }
    // Whether a block is worth keeping depends on what stays pinned. So all that come free now are
    // off that figure before the first of them is judged, and the block in use is before them.
    [[gnu::noinline]] void reclaim_old(uint64_t flush) {
        const Pin* stays = first;
        uint64_t bytes = 0;
        for (; stays && int64_t(flush - stays->end) >= 0; stays = stays->next) bytes += stays->capacity;
        if (!bytes) return;
        count_pinned(pinned_bytes() - bytes);
        while (first != stays) release_first(true);
    }
    [[gnu::always_inline]] void reclaim(uint64_t flush) {
        if (pinned && int64_t(flush - current_end) >= 0) {
            pinned = false;
            count_pinned(pinned_bytes());
        }
        if (first) [[unlikely]] reclaim_old(flush);
    }
    ~ReceiveStorage() {
        while (first) release_first(false);
        account(nullptr);
    }
};

}  // namespace tomo
