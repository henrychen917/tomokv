// Storage IO limits are independent of the native frame sizes. A producer
// owns a byte window, the writer owns the only device window for its file.
// A receipt here is a resource return. It never acknowledges a log position.
//
// WHERE A PRODUCER WAITS. Every shard owner produces frames for a writer that can be slower than it:
// for the log (records of any size, groups, flushes, also while a rewrite runs) and for the image
// of a save (the scan, and the old value of a key that a write is about to change). One rule holds
// for all of them:
//   1. Nobody waits inside a command. A finished frame joins its shard's Line and is charged to its
//      stream's Account with what it holds.
//   2. The Channel takes what its credit allows. When it refuses, the producer leaves its word and
//      looks once more. The writer makes room, by taking frames or by raising the credit. Then it
//      finds the word and wakes the producer (Channel::offer, claim_waiter, tell_credit). Until then
//      there is nothing to look for: it may sleep.
//   3. A held owner takes no new command. It is held
//      - for room: its frames are refused and the stream's budget is used up, a share of the memory that
//        is free now (Room::hold);
//      - for time, by the log and its policy (Room::late): its own oldest record is owed for longer than
//        the policy allows (Owed), or it has frames that are not in the file yet and more is staged than
//        the writer writes in the time that it has for them, at the pace of its last writes
//        (LogWindow::pace). A channel takes more than that on a slow device, and what stands behind an
//        undecided group is in no channel, so this needs no refusal.
//      So the clients wait. Neither memory nor the stream runs out, and a promise in seconds holds on
//      a device that is slower than its writers.
//   4. No group waits for a held owner: what others log behind an undecided group has to wait for it too.
//      So a held owner goes on as far as the last part of a group in its inbox. A new group that meets a
//      held owner waits as that owner does, and at most until the log has done what was staged when it
//      came (AofManager::bars_groups).
// docs/design/persistence.md has the proof, tests/persist13_model.py tries every order of the steps.
#pragma once
#include "../core/signal.h"
#include "storage_line.h"
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <sys/uio.h>
#include <vector>

namespace tomo { class Server; }
namespace tomo::storage {

// The old SPSC allocation is the physical ceiling. It stores pointers, not
// payloads. In particular an empty channel does not grant 64 full buffers.
inline constexpr uint32_t slots = 64;
inline constexpr uint32_t vectors_per_frame = 2;
inline constexpr uint32_t streams = 2;  // log and image can both be live

struct Capacity {
    uint64_t headroom;
    uint32_t vectors, bytes;
};
// What the machine can give now. Every call reads the memory again: what was free at boot says
// nothing about a later hour (snapshot.cc).
// `staged` is what the asking stream has in memory already: it was room before.
Capacity capacity(uint64_t staged = 0);
// A test names the memory that was free before anything was staged, whatever machine it runs on.
void pretend_room(uint64_t bytes);
uint64_t deadline(Server* server, uint32_t tid);
void wake_producer(Server* server, uint32_t producer, uint32_t writer, Ring& ring);

// What is there already above a frontier that has no gap: one bit for each place, in a ring that is as long
// as the widest gap has been. A log that is behind can have some hundred thousand of them.
class Ahead {
    std::vector<uint64_t> words_;  // none, or a power of two
    uint64_t& word(uint64_t at) { return words_[at / 64 & (words_.size() - 1)]; }

public:
    // False: it was there. All places in it are above `frontier`. Throws when there is no memory.
    bool insert(uint64_t at, uint64_t frontier) {
        const uint64_t need = (at - frontier) / 64 + 2;
        if (need > words_.size()) {
            std::vector<uint64_t> wider(std::bit_ceil(need));
            for (uint64_t i = 0, first = frontier / 64; i < words_.size(); ++i)
                wider[(first + i) & (wider.size() - 1)] = words_[(first + i) & (words_.size() - 1)];
            words_.swap(wider);
        }
        const uint64_t bit = uint64_t{1} << at % 64;
        if (word(at) & bit) return false;
        word(at) |= bit;
        return true;
    }
    bool erase(uint64_t at) {
        const uint64_t bit = uint64_t{1} << at % 64;
        if (words_.empty() || !(word(at) & bit)) return false;
        word(at) &= ~bit;
        return true;
    }
    void clear() { words_.clear(); }
    void swap(Ahead& other) { words_.swap(other.words_); }
};

// A short write can end anywhere, including in a later header or next
// to a zero-length final frame. Preserve the original buffers until CQ.
inline void consume(iovec* vectors, uint32_t& first, uint32_t& count, size_t bytes) {
    while (count && bytes >= vectors[first].iov_len) {
        bytes -= vectors[first++].iov_len;
        --count;
    }
    if (bytes && count) {
        auto& v = vectors[first];
        v.iov_base = static_cast<uint8_t*>(v.iov_base) + bytes;
        v.iov_len -= bytes;
    }
}

struct Limits {
    uint64_t share, fixed, per_depth, payload_limit;
    uint32_t frames, depth;

    // Partition before either stream can grow, even when they have different
    // writers or the log is enabled during a capture. Leave one equal share
    // for work outside persistence. Price a partial and its handoff for each shard, a
    // control and a cancellation request, and the producer and device windows
    // separately. The writer borrows payloads. The two vector sets allow for
    // both old and growing header/pointer storage, including allocation slack.
    static Limits derive(Capacity cap, uint32_t workers, uint32_t shards,
                         uint64_t frame, uint64_t request, uint64_t metadata) {
        const uint64_t share = cap.headroom / (1 + streams);
        const uint64_t fixed = (uint64_t(shards) * 2 + 1) * frame + 2 * request;
        const uint64_t base = uint64_t(workers) * frame + request;
        // Allow vector growth and a kernel copy of the iovecs. Payloads are
        // borrowed, even when the completion belongs to an aborted epoch.
        const uint64_t aux = 2 * std::bit_ceil(metadata) + vectors_per_frame * sizeof(iovec);
        const uint64_t cost = frame + aux;
        const uint64_t available = share > fixed ? share - fixed : 0;
        const uint64_t count = available > base ? (available - base) / cost : 0;
        const uint64_t frames = std::min<uint64_t>(
            {cap.vectors / vectors_per_frame, cap.bytes / frame, count, uint64_t(workers) * slots});
        // Never less than one frame at a time. It is allocated anyway, and with no payload budget
        // beside it every refused frame holds its owner: slow, but it goes on. To refuse the
        // stream instead would leave a server without its log, or without a save, exactly when
        // memory is short.
        if (!frames) return {share, fixed, base + cost, 0, 1, 1};
        const uint64_t per = base + frames * cost;
        const uint32_t depth = std::min<uint64_t>(available / per, slots);
        const uint64_t overhead = 2 * request + depth * (request + frames * aux);
        return {share, fixed, per, share - overhead, uint32_t(frames), depth};
    }
};

// What a producer learns when frames have stayed behind, or may be late (rules 2 and 3 above).
struct Room {
    bool owed = false;  // refused for want of room; the writer wakes this thread
    bool hold = false;  // and the budget is used up: take no new command until then
    bool late = false;  // a record is owed for too long: the same, and each step of the log wakes it
};

// SQEs are shared with the sockets. Reserve a control and a retry/cancel,
// reducing to serial service when there is room for only one operation.
// Without room for a linked pair the writer syncs the *completed* prefix.
struct RingSpace {
    uint32_t data, reserve;

    static RingSpace measure(Ring& ring) {
        const auto* r = ring.raw();
        const uint32_t n = std::min(r->sq.ring_entries, r->cq.ring_entries);
        const uint32_t spare = n ? std::min(2u, n - 1) : 0;
        return {n - spare, spare};
    }
    uint32_t chains() const {
        // Split complete write+sync and snapshot opportunities on a shared
        // ring. The one mandatory turn is serialized on a smaller ring.
        return std::max(1u, data / (streams + 1));
    }
    bool ready(Ring& ring, unsigned needed) const {
        return data >= needed && io_uring_sq_space_left(ring.raw()) >= needed + reserve;
    }
};

// Single producer, single consumer. Charge the actual allocation, including
// reserved but unused payload capacity. Publish that charge before the slot,
// and return it at pop into the independently funded writer window.
template<class Chunk, uint32_t Payload>
class Channel {
    struct Item { Chunk* chunk; uint64_t time; };
    tomo::Channel<Item, slots> queue_;
    uint64_t posted_ = 0;
    std::atomic<uint64_t> returned_{0};
    // The producer has a frame that found no room here and waits for the consumer to take some.
    std::atomic<bool> waiting_{false};
    static constexpr uint64_t unit = sizeof(Chunk) + Payload;

    // A record larger than a frame is charged whole: it uses the credit up, and the next unit waits
    // for its end.
    static uint64_t cost(const Chunk& first) {
        uint64_t bytes = frame_cost(first);
        if constexpr (requires { first.next; })
            for (const Chunk* c = first.next.get(); c; c = c->next.get()) bytes += frame_cost(*c);
        return bytes;
    }
    static uint64_t frame_cost(const Chunk& c) {
        uint64_t bytes = sizeof(c) + c.bytes.capacity();
        if constexpr (requires { c.receipt_clients; }) {
            bytes += c.receipt_clients.capacity() * sizeof(uint64_t);
            bytes += c.group_ticket_offsets.capacity() * sizeof(uint32_t);
            if constexpr (requires { c.slots; }) bytes += c.slots.capacity() * sizeof(uint64_t);
        }
        return bytes;
    }

public:
    uint64_t last_post = 0;     // consumer only
    uint64_t posted_time = 0;   // producer only: when it posted its last unit
    uint64_t peak = 0;          // producer only
    uint64_t turns = 0;
    std::atomic<bool> backpressured{false};

private:
    template<class Prepare>
    bool try_offer(Chunk* c, LoopSignals& signals, uint32_t depth, Prepare& prepare) {
        ++turns;
        const uint64_t charge = cost(*c);
        const uint64_t used = posted_ - returned_.load(std::memory_order_acquire);
        // One indivisible head may also carry a receipt or order-slot list.
        // Its auxiliary space is included in the full-frame price in Limits.
        if (used && used + charge > depth * unit) {
            ++signals.full_events;
            backpressured.store(true, std::memory_order_relaxed);
            return false;
        }
        const bool ok = queue_.push_prepared({c, 0}, signals, [&](Item& item) {
            posted_ += charge;
            peak = std::max(peak, used + charge);
            prepare();
            item.time = posted_time = now_ns();
        });
        if (!ok) backpressured.store(true, std::memory_order_relaxed);
        return ok;
    }

public:
    // False: no room. Only the consumer makes room, and it wakes the producer that has said it
    // waits. Say it, then look once more, at the credit as well: either this look finds the room, or
    // the consumer finds the word (claim_waiter; both sides have a full fence between their write and
    // their look). A word that still stands is owed its wake: a refusal means that frames are in the
    // channel, so the consumer will come.
    template<class Prepare>
    bool offer(Chunk* c, LoopSignals& signals, const std::atomic<uint32_t>& credit, Prepare prepare) {
        const auto look = [&] {
            return try_offer(c, signals, credit.load(std::memory_order_relaxed), prepare);
        };
        if (look()) return true;
        if (waiting_.load(std::memory_order_relaxed)) return false;
        waiting_.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!look()) return false;
        waiting_.store(false, std::memory_order_relaxed);
        return true;
    }
    // Producer: its last offer was refused, and nobody has answered yet.
    bool waiting() const { return waiting_.load(std::memory_order_relaxed); }
    // Consumer, after it has taken frames or raised the credit, or when none will be taken any more.
    // True: wake the producer.
    bool claim_waiter() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return waiting_.load(std::memory_order_relaxed) &&
               waiting_.exchange(false, std::memory_order_relaxed);
    }
    bool recv(Chunk*& out) {
        Item item;
        if (!queue_.recv(item)) return false;
        last_post = item.time;
        out = item.chunk;
        returned_.store(returned_.load(std::memory_order_relaxed) + cost(*out),
                        std::memory_order_release);
        return true;
    }
    void wake_edge(Ring& source, LoopSignals& signals, Ring* destination) {
        queue_.wake_edge(source, signals, destination);
    }
    // The place behind a unit: all bytes that this channel has carried up to its end. Both sides count
    // alike. The producer asks for its last unit, the consumer for the last one it has taken.
    uint64_t posted_place() const { return posted_; }
    uint64_t taken_place() const { return returned_.load(std::memory_order_relaxed); }
    uint32_t depth() const { return queue_.depth(); }
    void retire() { queue_.retire(); }
    bool quiesced() const { return queue_.quiesced(); }
    uint32_t posted() const { return queue_.posted(); }
    bool finished(uint32_t position) const { return queue_.finished(position); }
    uint32_t producer_free_slots() const {
        // Guaranteed full-size posts at the minimum window, independent of
        // any speculative increase in depth. offer() checks the precise bytes.
        return posted_ == returned_.load(std::memory_order_acquire) ? 1 : 0;
    }
};

// Rule 3 in time: how long the log has owed an owner its oldest record. The owner keeps a few marks,
// oldest first, each a moment and a place in its channel. The writer says which place is in the file and
// which is on the device. A mark stands for the frames of an eighth of the bound and carries the moment of
// the first, so a hold can begin that much early and never late.
// The places are those of one channel. So nothing here waits for another owner, and not for the decision
// of a group either: that can need the very owner that is held.
class Owed {
    struct Mark {
        uint64_t since, place;
    };
    static constexpr uint32_t parts = 8;
    std::array<Mark, parts + 1> marks_{};
    uint32_t first_ = 0, count_ = 0;
    uint64_t noted_ = 0;  // the place behind its last frame
    Mark& at(uint32_t i) { return marks_[(first_ + i) % marks_.size()]; }

public:
    // Its owner has posted a frame that waits since `since`: `place` is the place behind it.
    void note(uint64_t since, uint64_t place, uint64_t bound) {
        noted_ = place;
        // A frame that stood in the line of its shard can be older than what went before it. It is in the
        // file later than that, so whatever is younger need not be known any more.
        while (count_ && at(count_ - 1).since > since) --count_;
        if (count_ && (since - at(count_ - 1).since < bound / parts || count_ == marks_.size())) {
            at(count_ - 1).place = place;
            return;
        }
        at(count_++) = {since, place};
    }
    // Its owner: is the oldest mark older than the bound? It reads nothing that the writer writes.
    bool older(uint64_t now, uint64_t bound) const {
        return count_ && static_cast<int64_t>(now - marks_[first_].since) > static_cast<int64_t>(bound);
    }
    bool any() const { return count_; }
    // The same, after the marks have gone whose place is covered.
    bool late(uint64_t now, uint64_t bound, const std::atomic<uint64_t>& covered) {
        const uint64_t place = covered.load(std::memory_order_acquire);
        for (; count_ && marks_[first_].place <= place; --count_) first_ = (first_ + 1) % marks_.size();
        return older(now, bound);
    }
    void forget() { count_ = 0; }
    // Its owner: it has frames that are not in the file yet.
    bool unwritten() const { return noted_ > written.load(std::memory_order_acquire); }

    // The writer's part, on a line of its own.
    alignas(64) std::atomic<uint64_t> written{0};
    std::atomic<uint64_t> synced{0};
    uint64_t cut = 0;  // `written` when the sync under way began
    // The log can prove more in another way while that sync is under way, so it only rises.
    void prove(uint64_t place) {
        if (place > synced.load(std::memory_order_relaxed)) synced.store(place, std::memory_order_release);
    }
};

struct Ticket {
    uint64_t start = 0, bytes = 0;
    uint64_t charged = 0;  // to the stream's Account. Zero: this request says nothing about the pace
    bool write = false;    // under way (LogWindow)
};

// A trial is one circulation of the current depth. Do not average partial
// retries, cancelled requests or time spent waiting for a first arrival into
// service. At the first loss, fall back and hold until the backlog clears.
struct Window {
    std::atomic<uint32_t> depth{1};
    uint32_t issued = 0, returned = 0, ceiling = 1;
    uint64_t begin = 0, oldest = 0, newest = 0, useful = 0, longest = 0;
    uint64_t arrivals = 0, first_bytes = 0;
    uint64_t last_bytes = 0, last_ns = 0, last_wait = 0;
    uint64_t visits = 0, turns = 0, completed_bytes = 0, rounds = 0;
    bool pressured = false, hold = false, invalid = false;
    bool raised = false;  // the credit of the producers, and those who wait have not heard it (tell_credit)
    // A round of writes that takes longer is the device's, and not the worker's own time: as long as the
    // kernel leaves a thread its CPU at most, a fiftieth of the half second that everysec leaves for a write.
    static constexpr uint64_t noticeable = 10'000'000;
    // The next write of a worker without a ring goes to another thread (persist/syncer.h).
    bool slow() const { return last_ns >= noticeable; }

    void restart() {
        depth.store(1, std::memory_order_relaxed);
        issued = returned = 0;
        begin = oldest = newest = arrivals = first_bytes = useful = longest = 0;
        last_bytes = last_ns = last_wait = 0;
        pressured = hold = invalid = raised = false;
    }
    uint32_t credit() const { return depth.load(std::memory_order_relaxed); }
    bool full() const { return issued >= credit(); }
    void observe(uint64_t post, size_t bytes, bool blocked) {
        if (!oldest || post < oldest) {
            oldest = post;
            first_bytes = bytes;
        }
        newest = std::max(newest, post);
        arrivals += bytes;
        pressured |= blocked;
    }
    Ticket issue(uint64_t bytes, uint64_t now, uint32_t cap) {
        if (!issued++) {
            begin = now;
            ceiling = cap;
        }
        return {now, bytes};
    }
    template<class Adjust>
    void retire(Ticket t, uint64_t now, bool ok, Adjust adjust) {
        if (!t.bytes) return;
        invalid |= !ok;
        if (ok) {
            useful += t.bytes;
            completed_bytes += t.bytes;
        }
        longest = std::max(longest, now - t.start);
        if (++returned < credit()) return;
        const uint64_t elapsed = now - begin;
        const uint64_t wait = now - (oldest ? oldest : begin);
        if (!invalid && useful && elapsed && longest) {
            adjust(credit(), elapsed, wait);
            last_bytes = useful;
            last_ns = elapsed;
            last_wait = wait;
            ++rounds;
        }
        issued = returned = 0;
        oldest = newest = arrivals = first_bytes = useful = longest = 0;
        pressured = invalid = false;
    }
    void complete(Ticket t, uint64_t now, bool ok) {
        retire(t, now, ok, [&](uint32_t current, uint64_t elapsed, uint64_t wait) {
            using Wide = unsigned __int128;
            const bool loss = last_ns && (Wide(useful) * last_ns <= Wide(last_bytes) * elapsed ||
                                          wait > last_wait);
            // Compare observed arrivals * return time with the useful bytes
            // of this circulation. A backlog or a refused producer is also
            // evidence of unsatisfied demand, even on a coarse clock.
            const bool busy = pressured || (newest > oldest &&
                Wide(arrivals - first_bytes) * longest > Wide(useful) * (newest - oldest));
            uint32_t next = current;
            if (!busy || (current > 1 && loss)) {
                next = std::max(1u, current / 2);
                hold = busy;
            } else if (!hold && (!last_ns || !loss)) {
                next = std::min(ceiling, current * 2);
            }
            depth.store(next, std::memory_order_relaxed);
            raised |= next > current;
        });
    }
};

// The writer, in the pass in which its writes have returned: a producer that was refused has room now, although
// no frame has been taken.
template<class Channels, class Wake>
void tell_credit(Window& window, Channels& channels, uint32_t producers, Wake wake) {
    if (__builtin_expect(!window.raised, true)) return;
    window.raised = false;
    for (uint32_t producer = 0; producer < producers; ++producer)
        if (channels[producer].claim_waiter()) wake(producer);
}

// A producer hands off already allocated frames. A slow sync must not
// collapse that queue to the number of outstanding device operations.
// Learn the required capacity independently, still inside Limits and the
// physical slot count. Unused posting credit reserves no payload buffers.
struct LogWindow : Window {
    std::atomic<uint32_t> posting{1};
    // How much of what is staged (Account::used) the writer writes in a second, as far as that matters: what it
    // has written in the time in which it had work. It has work while a write is under way, and between two writes
    // if the first left something behind; then what else the worker does counts as well, unless it is away
    // (looked). (One that takes all that there is with each write may come as seldom as it likes.) A noticeable
    // time is the least that says something, and ten times that says all.
    // So much for a log that is behind: it leaves something, or more is staged than it writes in a noticeable
    // time. Else a write can show that it is better, or, if it takes three times as long, that it is not. (Any
    // device can be long for once, so the next better one refutes that.) When it has not been behind for as
    // long as a record may wait, and no producer has come near its room, there is no pace to go by.
    static constexpr uint64_t hiccup = 3 * noticeable;
    std::atomic<uint64_t> pace{UINT64_MAX};
    // What is under way for a noticeable time says something too. Not more than the best that any write has
    // `shown`; and not more than its `load` in the time since it `began`, from the moment `counts` on: at once
    // if the log was behind then, and else after three times as long.
    std::atomic<uint64_t> shown{UINT64_MAX}, began{0}, counts{0}, load{0};
    // When the worker of the writer last came by. A write that was under way then can have ended since: that time
    // is not the device's. The time that the worker has slept is, since the end of a write wakes it, and so is
    // that of a write that it waits for (UINT64_MAX). One who has not come for a noticeable time is away, in a
    // long command: that says nothing about the log. It does not count, and nobody is held for the pace then
    // (AofManager::staged_for_long).
    std::atomic<uint64_t> looked{0};
    uint64_t slept = 0;
    uint32_t flying = 0;          // writes under way
    uint64_t wrote_ns = 0;        // how long the last one took
    bool more = false;            // the next one takes less than there is (writer_pass)
    bool left = false;            // the last one did
    bool counted = false;         // what is under way counts for a log that is behind
    uint64_t busy = 0, done = 0;  // the time with work that is not in the pace yet, and what was written then
    uint64_t mark = 0;            // up to when `busy` goes
    bool behind = false;          // more is staged than it writes in a noticeable time
    bool guessed = false;         // `pace` is that of one long write
    uint64_t behind_at = 0;       // when it was so last, or the producers used most of their room
    // For how much time the writer may have work before it holds the producers: `most` that the policy leaves,
    // and less while they are held anyway. Then the log is the slower one, and what waits for it only costs:
    // it has left every cache by the time that the writer comes to it, and a crash takes it.
    std::atomic<uint64_t> allowed{UINT64_MAX};
    uint64_t settled_at = 0;
    uint32_t post_ceiling = 1;
    uint64_t service_ns = 0;
    bool denied = false;

    uint32_t post_credit() const { return posting.load(std::memory_order_relaxed); }
    static uint64_t per_second(uint64_t bytes, uint64_t ns) {
        using Wide = unsigned __int128;
        return ns ? uint64_t(std::min<Wide>(Wide(bytes) * 1000000000 / ns, UINT64_MAX)) : UINT64_MAX;
    }
    // What the worker did between, if it was not away.
    static uint64_t between(uint64_t time) { return time <= noticeable ? time : 0; }
    // There is a pace to go by, or a write that may show one.
    bool paced() const {
        return began.load(std::memory_order_acquire) || pace.load(std::memory_order_relaxed) != UINT64_MAX;
    }
    // Any producer. A write that is under way was so until `now`.
    uint64_t pace_now(uint64_t now) const {
        const uint64_t since = began.load(std::memory_order_acquire), known = pace.load(std::memory_order_relaxed);
        if (!since || now < since + noticeable) return known;
        return std::min({known, shown.load(std::memory_order_relaxed),
                         now >= counts.load(std::memory_order_relaxed)
                             ? per_second(load.load(std::memory_order_relaxed), now - since)
                             : UINT64_MAX});
    }
    // The writer, in each pass. `idle`: how long its worker has slept so far.
    void look(uint64_t now, uint64_t idle) {
        slept = idle;
        if (now > looked.load(std::memory_order_relaxed)) looked.store(now, std::memory_order_release);
    }
    // For how long the worker was elsewhere since.
    uint64_t away(uint64_t now, uint64_t idle) const {
        const uint64_t past = now - std::min(now, looked.load(std::memory_order_relaxed));
        return past - std::min(past, idle - slept);
    }
    // How much may be staged.
    uint64_t room(uint64_t now, uint64_t most) const {
        using Wide = unsigned __int128;
        const uint64_t rate = pace_now(now);
        return rate == UINT64_MAX
                   ? rate
                   : uint64_t(Wide(rate) * std::min(most, allowed.load(std::memory_order_relaxed)) / 1000000000);
    }
    // After a write, with what is staged then. While that is more than half of the room, the time shrinks, half as
    // fast as it goes by, so that the producers have half of the pace until the backlog is down. Else it grows as
    // fast, for the next burst. Two writes are the least: the one under way, and one that is ready when it ends.
    // So a device that takes all that is there at once keeps the whole time.
    void settle_room(uint64_t now, uint64_t most, uint64_t staged) {
        const uint64_t step = (now - std::exchange(settled_at, now)) / 2;
        const uint64_t time = std::min(most, allowed.load(std::memory_order_relaxed));
        const uint64_t least = std::min(most, std::max(noticeable, 2 * wrote_ns));
        const bool calm = staged <= room(now, most) / 2;
        allowed.store(calm ? std::min(most, time + std::min(step, most))
                           : std::max(least, time > step ? time - step : 0),
                      std::memory_order_relaxed);
        behind = staged > room(now, noticeable);
        if (!calm || behind)
            behind_at = now;
        else if (now - behind_at > most)
            pace.store(UINT64_MAX, std::memory_order_relaxed);
    }
    Ticket launch(uint64_t bytes, uint64_t charge, uint64_t now, uint32_t cap) {
        Ticket ticket = issue(bytes, now, cap);
        ticket.charged = charge;
        ticket.write = true;
        const bool went_on = std::exchange(left, more);
        if (flying || went_on) busy += flying ? now - mark : between(now - mark);
        mark = now;
        if (!flying) counted = went_on || behind;
        if (!counted) busy = done = 0;
        counted |= left;
        load.store((flying ? load.load(std::memory_order_relaxed) : 0) + charge, std::memory_order_relaxed);
        looked.store(now, std::memory_order_release);
        if (!flying++) {
            counts.store(now + (counted ? noticeable : hiccup), std::memory_order_relaxed);
            began.store(now, std::memory_order_release);
        }
        return ticket;
    }
    // The write has ended. Its ticket can go on with a sync, which is no write.
    void land(Ticket& t, uint64_t now, bool ok, uint64_t elsewhere = 0) {
        if (!std::exchange(t.write, false)) return;
        const auto least = [&](uint64_t since) { return now - since - std::min(elsewhere, now - since); };
        wrote_ns = now - t.start;  // at most
        busy += least(mark) + (left ? between(now - mark - least(mark)) : 0);
        mark = now;
        if (looked.load(std::memory_order_relaxed) == UINT64_MAX) looked.store(now, std::memory_order_release);
        if (ok && t.charged) measure(t.charged, least(t.start), now);
        if (flying && !--flying) began.store(0, std::memory_order_release);
    }
    void measure(uint64_t charge, uint64_t least, uint64_t now) {
        using Wide = unsigned __int128;
        const uint64_t last = pace.load(std::memory_order_relaxed), best = shown.load(std::memory_order_relaxed);
        const uint64_t sure = per_second(charge, wrote_ns), hoped = per_second(charge, least);
        if (best == UINT64_MAX || sure > best) shown.store(sure, std::memory_order_relaxed);
        done += charge;
        if (!counted) {
            if (least >= hiccup) behind_at = now;
            if (least >= hiccup && hoped < last) {
                pace.store(hoped, std::memory_order_relaxed);
                guessed = true;
            } else if (sure > last) {
                pace.store(guessed ? UINT64_MAX : sure, std::memory_order_relaxed);
                guessed = false;
            }
            return;
        }
        behind_at = now;
        if (busy < noticeable) return;
        constexpr uint64_t whole = 10 * noticeable;
        const uint64_t rate = per_second(done, busy);
        pace.store(busy >= whole || last == UINT64_MAX || guessed
                       ? rate
                       : uint64_t((Wide(last) * (whole - busy) + Wide(rate) * busy) / whole),
                   std::memory_order_relaxed);
        guessed = false;
        busy = done = 0;
    }
    void restart() {
        Window::restart();
        posting.store(1, std::memory_order_relaxed);
        pace.store(UINT64_MAX, std::memory_order_relaxed);
        shown.store(UINT64_MAX, std::memory_order_relaxed);
        began.store(0, std::memory_order_release);
        looked.store(0, std::memory_order_release);
        allowed.store(UINT64_MAX, std::memory_order_relaxed);
        busy = done = mark = settled_at = behind_at = wrote_ns = 0;
        service_ns = 0;
        flying = 0;
        denied = behind = guessed = more = left = counted = false;
    }
    void observe(uint64_t post, size_t bytes, bool blocked) {
        Window::observe(post, bytes, false);
        denied |= blocked;
    }
    void complete(Ticket t, uint64_t now, bool ok, uint64_t elsewhere = 0) {
        land(t, now, ok, elsewhere);
        retire(t, now, ok, [&](uint32_t current, uint64_t elapsed, uint64_t wait) {
            if (denied && post_credit() < post_ceiling) {
                posting.store(std::min(post_ceiling, post_credit() * 2), std::memory_order_relaxed);
                raised = true;
            }
            // Never count idle gaps between issues as time available for
            // packing. A parallel circulation amortizes its whole duration.
            service_ns = std::min(longest, elapsed / current);
            using Wide = unsigned __int128;
            const bool loss = last_ns && Wide(useful) * last_ns < Wide(last_bytes) * elapsed &&
                              wait > last_wait;
            uint32_t next = current;
            if (!pressured || (current > 1 && loss)) {
                next = std::max(1u, current / 2);
                hold = pressured;
            } else {
                // Re-probe after a completed circulation at the lower depth.
                // Continuous demand cannot clear a hold that requires idle.
                if (!hold) next = std::min(ceiling, current * 2);
                hold = false;
            }
            depth.store(next, std::memory_order_relaxed);
        });
        if (!issued) denied = false;
    }
};

// Capture each ready producer once. A refill never extends a visit, and
// neither a short budget nor a transition to a large token loses a wake.
class Ready {
    NotifyMask& mask_;
    std::array<uint64_t, NotifyMask::kWords> bits_{};
    uint32_t& cursor_;
    uint32_t count_, left_;
    bool unmasked_;
public:
    Ready(NotifyMask& mask, uint32_t& cursor, uint32_t count, bool drain)
        : mask_(mask), cursor_(cursor), count_(count), left_(count), unmasked_(drain) {
        for (uint32_t i = 0; i < bits_.size(); ++i) bits_[i] = mask_.take(i);
    }
    ~Ready() {
        for (uint32_t i = 0; i < bits_.size(); ++i)
            if (bits_[i]) mask_.restore(i, bits_[i]);
    }
    bool marked(uint32_t producer) const {
        return bits_[producer / 64] & (uint64_t{1} << (producer % 64));
    }
    bool next(uint32_t& producer) {
        while (left_) {
            --left_;
            producer = cursor_;
            if (++cursor_ == count_) cursor_ = 0;
            auto& word = bits_[producer / 64];
            const uint64_t bit = uint64_t{1} << (producer % 64);
            if (!unmasked_ && !(word & bit)) continue;
            word &= ~bit;
            return true;
        }
        return false;
    }
};

}  // namespace tomo::storage
