// Owns transport records posted by IO and executor threads to IO consumers; included by thread.h and io_loop.h's
// pub/sub implementation through server/thread declarations; t_server.cc also includes it.
// Subscriber indexes and connection state stay private to IoLoop; executors and shards
// only post heap events and never reach that state. Events identify clients by process-unique ID and IO
// owner; only notification reply slots carry a borrowed Op*, used on coordinator IO.
// Mailbox locking transfers event ownership; immutable blobs use reference counts.
#pragma once

#include "climon_mask.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tomo {

class Client;
class Op;

enum class PubSubEventKind : uint8_t {
    ModifyRequest,
    ModifyResult,
    PublishRequest,
    NotificationEnqueue,
    NotificationRequest,
    NotificationContinue,
    DeliveryBatch,
    ChannelsRequest,
    ChannelsResult,
    NumsubRequest,
    NumsubResult,
    NumpatRequest,
    NumpatResult,
    ResetRequest,
    ResetResult,
    CleanupRequest,
    CleanupResult,
    AclPermissionsChanged,
    AclUserDeleted,
    ClientListRequest,
    ClientListResult,
    ClientKillRequest,
    ClientKillResult,
    // CLIENT PAUSE and an ACL change ask every IO for the end of the commands it had accepted.
    // One result per request (climon_fence_owe).
    ClientFenceRequest,
    ClientFenceResult,
    // These four kinds (MonitorFeed, TrackingInvalidate, TrackingFlush, TrackingDeliver)
    // are produced only while the CLIENT/MONITOR armed word is nonzero.
    MonitorFeed,         // one pre-formatted feed line, encoded once and shared by every owner
    TrackingInvalidate,  // keys whose value changed; each owner filters against its own table
    TrackingFlush,       // FLUSHALL/FLUSHDB: deliver the null invalidation to every tracker
    TrackingDeliver,     // redirect hop: owner of the redirect target emits the frame
    ClientUnblockRequest,
    ClientUnblockResult,
    // A connection that moves, see ClientForwardRoute.
    SubscriberHold,     // keep its deliveries at their homes until the release
    SubscriberHeld,     // none is on its way any more
    SubscriberRelease,  // send them to its present owner
    ClientRouteFence,   // new owner to every IO: answer the old owner
    ClientRouteAnswer,  // behind the last event this IO posted there for the connection
    ClientRouteClosed,  // old owner to new owner: all have answered
};

enum ClientFilterMask : uint32_t {
    ClientFilterId = 1u << 0,
    ClientFilterAddr = 1u << 1,
    ClientFilterLaddr = 1u << 2,
    ClientFilterType = 1u << 3,
    ClientFilterUser = 1u << 4,
    ClientFilterMaxAge = 1u << 5,
    ClientFilterIdList = 1u << 6,
};

enum class ClientTypeFilter : int8_t {
    Any = -1,
    Normal = 0,
    Master = 1,
    Replica = 2,
    Pubsub = 3,
};

struct PubSubEventItem {
    uint32_t index = 0;
    bool changed = false;
    uint64_t count = 0;
    std::string value;
};

class Server;
struct PubSubNotificationChain;

// A finished PUBLISH/SPUBLISH, batched back to the publisher's own IO thread.
struct PubSubResult {
    uint64_t conn_id = 0;
    uint64_t op_id = 0;
    uint64_t count = 0;
};

// One publish, encoded ONCE at the channel home and shared by every owning IO thread that has a
// subscriber for it.  Refcounted because the owners retire independently: the last one frees it.
//
// `frame` holds the RESP2 delivery exactly as it goes on the wire.  The RESP3 push frame is
// byte-identical except for the leading '*' -> '>' (both element counts are single digits), so one
// encoding serves both protocols.  `body_off` is the offset of the `$<len>\r\n<channel>...` tail,
// which `pmessage` reuses verbatim behind its own 4-element header.
// The home builds immutable frame bytes before mailbox publication. Each queued delivery
// owns one reference: increments are relaxed before transfer, final release uses acq_rel.
// Only the last releaser deletes the blob; building/allocation failure has no local retry.
struct PubSubBlob {
    std::atomic<uint32_t> refs{0};
    bool shard = false;
    uint32_t body_off = 0;
    std::string frame;
    // Home IO only. The reply to the publisher, or the next link of a notification chain, waits
    // until every delivery has its place in a subscriber's inbox.
    uint32_t unplaced = 0;
    uint32_t origin_io = 0;
    PubSubResult result;
    struct PubSubEvent* link = nullptr;
};

// One (blob, destination connection) pair queued for an owning IO thread.  Connections are named
// by process-unique id, never by a cross-thread Client*. `is_pattern` selects the
// `pmessage` shape, including a valid empty pattern.  Each item holds ONE reference on `blob`.
// The source outbox transfers this reference through a mailbox to destination IO;
// forwarding transfers it again without incrementing. Delivery or event cleanup must
// unref exactly once. This value type has no automatic unref destructor.
struct PubSubDelivery {
    PubSubBlob* blob = nullptr;
    uint64_t conn = 0;
    std::string pattern;
    bool is_pattern = false;

    uint64_t bytes() const { return sizeof(*this) + blob->frame.size() + pattern.size(); }
};

// The room in one IO's inbox. MONITOR lines and invalidations hold their size here from before they
// are posted until the IO has handed them to its connections, publications until the sockets of
// their subscribers have taken them (PubSubRoom). The bound is Server::pubsub_room_limit. Zero is
// no bound. The rules, and why nobody waits forever, are in docs/design/network-io.md.
class alignas(64) PubSubInbox {
public:
    // Room for a message of `least` bytes or for more, up to `want`, or zero. Who comes gets half of
    // what is free, so the next one finds room too. In a room that is half free a message of any
    // size goes. While a deal is due who comes leaves half of the room free for it.
    uint64_t reserve(uint64_t least, uint64_t want, uint64_t limit) {
        uint64_t word = room_.load(std::memory_order_seq_cst), grant = want;
        do {
            if (!limit) continue;
            const uint64_t half = limit / 2, held = word & ~kDue, top = word & kDue ? half : limit;
            const uint64_t free = held < top ? top - held : 0;
            grant = std::min(want, std::max(least, free / 2));
            if (grant > free && (word & kDue || held > half)) return 0;
        } while (!room_.compare_exchange_weak(word, word + grant, std::memory_order_seq_cst));
        return grant;
    }
    // The same for a producer that keeps what finds no room. If it gets less than it wants, the next
    // call puts it in line for the rest, and it is called when its turn has come. What it gets then
    // can be less than its first message, or more than it wants, if it has other messages by now.
    // Adds the producers to call.
    uint64_t ask(uint32_t io, uint64_t least, uint64_t want, uint64_t limit, ClimonIoMask& called) {
        Wish& wish = wish_[io];
        if (has(line_, io)) {
            wish.want.store(want, std::memory_order_relaxed);
            return 0;
        }
        uint64_t grant = std::exchange(wish.given, 0);
        if (!grant && !wish.again) grant = reserve(least, want, limit);
        if (!grant) {
            std::lock_guard<std::mutex> lock(mu_);
            wish.least = least;
            wish.want.store(want, std::memory_order_relaxed);
            // Either this sees that half of the room is free, or the release that made it so sees that
            // somebody is in line.
            add(line_, io);
            deal(room_.load(std::memory_order_seq_cst), limit, called);
            if (has(line_, io)) return 0;
            grant = std::exchange(wish.given, 0);
        }
        wish.again = grant < want;
        return grant;
    }
    // A producer has nothing for this IO any more. Returns the producers to call.
    ClimonIoMask leave(uint32_t io, uint64_t limit) {
        uint64_t given;
        {
            std::lock_guard<std::mutex> lock(mu_);
            line_[ClimonIoMask::word(io)].fetch_and(~bit(io), std::memory_order_seq_cst);
            if (!waited_for()) room_.fetch_and(~kDue, std::memory_order_seq_cst);
            given = std::exchange(wish_[io].given, 0);
            wish_[io].again = false;
        }
        return release(given, limit);
    }
    // Returns the producers to call.
    ClimonIoMask release(uint64_t bytes, uint64_t limit) {
        ClimonIoMask called;
        if (!waited_for()) {
            room_.fetch_sub(bytes, std::memory_order_seq_cst);
            if (!waited_for()) return called;
            bytes = 0;
        }
        // The bytes come back under the lock: so half of the room is free for this deal, whatever is
        // put on top before it.
        std::lock_guard<std::mutex> lock(mu_);
        back_ += bytes;
        deal(room_.fetch_sub(bytes, std::memory_order_seq_cst) - bytes, limit, called);
        return called;
    }
    // MONITOR lines come on top. They do not ask for room, but have to wait while there is none. Who
    // has waited is called after the next deal and may send one line then, whatever others have taken
    // by that time. `waited`: this has said true since its last line.
    bool line_waits(uint32_t io, uint64_t limit, bool waited) {
        if (!full(limit)) return false;
        if (!waited)
            add(watch_, io);
        else if (!has(watch_, io))
            return false;
        return full(limit);
    }
    void charge(uint64_t bytes) { room_.fetch_add(bytes, std::memory_order_seq_cst); }
    uint64_t held() const { return room_.load(std::memory_order_seq_cst) & ~kDue; }

private:
    // `least` and `want` belong to the producer; a deal reads them. `given` belongs to the deal while
    // the producer is in line, and to the producer otherwise.
    struct Wish {
        uint64_t least = 0;
        std::atomic<uint64_t> want{0};
        uint64_t given = 0;
        bool again = false;  // the producer got less than it wanted
    };
    using Set = std::atomic<uint64_t>[2];
    static constexpr uint64_t kDue = uint64_t{1} << 63;  // the next deal is due
    static uint64_t bit(uint32_t io) { return uint64_t{1} << (io & 63); }
    static bool has(const Set& set, uint32_t io) {
        return set[ClimonIoMask::word(io)].load(std::memory_order_seq_cst) & bit(io);
    }
    static void add(Set& set, uint32_t io) {
        set[ClimonIoMask::word(io)].fetch_or(bit(io), std::memory_order_seq_cst);
    }
    bool full(uint64_t limit) const {
        const uint64_t word = room_.load(std::memory_order_seq_cst);
        return word & kDue ? (word & ~kDue) > limit / 2 : word >= limit;
    }
    bool waited_for() const {
        return ClimonIoMask::load(line_, std::memory_order_seq_cst) ||
               ClimonIoMask::load(watch_, std::memory_order_seq_cst);
    }

    // Under mu_; `word` is the room as the caller has just found or left it. If half of it is free,
    // those in line get equal parts, but no less than their first message. One part stays free for
    // who comes. Where a message does not fit, the next deal is due and begins with it: there it
    // goes, whatever its size and whatever has come on top. If as much as half of the room has come
    // back and others have taken it, the next deal is due as well.
    void deal(uint64_t word, uint64_t limit, ClimonIoMask& called) {
        const uint64_t half = limit / 2;
        const auto free = [&] {
            return limit ? limit - std::min(limit, word & ~kDue) : UINT64_MAX;
        };
        if (limit && (word & ~kDue) > half) {
            if (back_ >= half && waited_for()) room_.fetch_or(kDue, std::memory_order_seq_cst);
            return;
        }
        const ClimonIoMask line = ClimonIoMask::load(line_);
        const uint64_t count = std::popcount(line.words[0]) + std::popcount(line.words[1]);
        const uint64_t part = free() / (count + 1);
        bool first = word & kDue;
        uint32_t next = ClimonIoMask::kBits;
        for (uint32_t n = 0; n < ClimonIoMask::kBits; ++n) {
            const uint32_t io = (next_ + n) % ClimonIoMask::kBits;
            if (!line.contains(io)) continue;
            Wish& wish = wish_[io];
            uint64_t grant;
            bool goes;
            word = room_.load(std::memory_order_seq_cst);
            do {
                grant = std::min(wish.want.load(std::memory_order_relaxed),
                                 std::max(wish.least, std::min(part, free())));
                goes = first || grant <= free() || (word & ~kDue) <= half;
            } while (goes && !room_.compare_exchange_weak(word, word + grant,
                                                          std::memory_order_seq_cst));
            first = false;
            if (!goes) {
                next = std::min(next, n);
                continue;
            }
            wish.given = grant;
            line_[ClimonIoMask::word(io)].fetch_and(~bit(io), std::memory_order_seq_cst);
            called.add(io);
        }
        back_ = 0;
        if (next < ClimonIoMask::kBits) {
            next_ = (next_ + next) % ClimonIoMask::kBits;
            room_.fetch_or(kDue, std::memory_order_seq_cst);
        } else {
            room_.fetch_and(~kDue, std::memory_order_seq_cst);
        }
        for (uint32_t w = 0; w < 2; ++w)
            if (watch_[w].load(std::memory_order_seq_cst))
                called.words[w] |= watch_[w].exchange(0, std::memory_order_seq_cst);
    }

    std::atomic<uint64_t> room_{0};  // the bytes that are taken, and kDue
    Set line_{};                     // the producers that wait for a deal
    Set watch_{};                    // those that wait with MONITOR lines
    std::mutex mu_;                  // of all below and of kDue; who finds room does not need it
    uint64_t back_ = 0;              // came back since the last deal while somebody waited
    uint32_t next_ = 0;              // with whom the next deal begins
    Wish wish_[ClimonIoMask::kBits];
};

// Who holds the room of a publication once this IO has handed it out. What a subscriber can be sent in
// its next turn needs none after this pass. A subscriber with more keeps the room until its socket has
// taken the bytes. So whatever is under way to the subscribers of an IO, in its inbox or in their
// output, stays within the room. Only this IO looks at it.
class PubSubRoom {
public:
    class Part {
    public:
        Part() = default;
        Part(const Part&) = delete;
        Part& operator=(const Part&) = delete;
        ~Part() { leave(); }
        // The subscriber has nothing left, ends, or moves to another IO.
        void leave() {
            pass_ = 0;
            if (!room_) return;
            room_->back_ += held_;
            (prev_ ? prev_->next_ : room_->first_) = next_;
            if (next_) next_->prev_ = prev_;
            room_ = nullptr;
            prev_ = next_ = nullptr;
            held_ = 0;
        }

    private:
        friend class PubSubRoom;
        PubSubRoom* room_ = nullptr;  // null: it holds none
        Part *prev_ = nullptr, *next_ = nullptr;
        const Client* client_ = nullptr;
        uint64_t held_ = 0;
        uint64_t unsent_ = 0;  // how much output it has if nothing has been sent since the last look
        uint64_t pass_ = 0;    // when that was taken, if it holds none
    };

    bool empty() const { return !first_ && !back_; }
    // Room that no subscriber needs goes back with the next look.
    void give_back(uint64_t bytes) { back_ += bytes; }
    // A publication with `bytes` of room has put `frame` bytes in the output of `client`, which now has
    // `unsent(client)` bytes.
    template <typename Unsent>
    void hold(Part& part, const Client& client, uint64_t bytes, uint64_t frame, Unsent unsent) {
        if (part.room_ || part.pass_ == pass_) {
            part.unsent_ += frame;
        } else {
            part.pass_ = pass_;
            part.unsent_ = unsent(client);
        }
        if (!part.room_) {
            if (part.unsent_ <= turn_) return give_back(bytes);
            part.room_ = this;
            part.client_ = &client;
            part.next_ = first_;
            if (first_) first_->prev_ = &part;
            first_ = &part;
        }
        part.held_ += bytes;
    }
    // Once in a pass, before anything new is handed out. `turn` bytes are what a pass can send to one
    // client. Returns the room to give back. What has been sent since the last look needs none any
    // more. If nothing has, the socket is full and the client slow. It gives up a turn, and its output
    // may grow by as much, up to the limit that closes it.
    template <typename Unsent>
    uint64_t look(uint64_t pass, uint64_t turn, Unsent unsent) {
        pass_ = pass;
        turn_ = turn;
        for (Part* at = first_; at;) {
            Part& part = *std::exchange(at, at->next_);
            const uint64_t left = unsent(*part.client_);
            uint64_t held = std::min(part.held_, left);
            if (left >= part.unsent_) held -= std::min(held, turn);
            part.unsent_ = left;
            back_ += part.held_ - held;
            part.held_ = held;
            if (!held) part.leave();
        }
        return std::exchange(back_, 0);
    }
    uint64_t looked() const { return pass_; }

private:
    Part* first_ = nullptr;
    uint64_t back_ = 0;
    uint64_t pass_ = 0;
    uint64_t turn_ = 0;
};

// Chain-owned channel/message values; reply is a borrowed committed EXEC child slot.
// Only coordinator IO writes that reply, before the chain completion callback releases
// the parent continuation. The chain must outlive every home request/continuation.
struct PubSubNotificationItem {
    std::string channel;
    std::string message;
    Op* reply = nullptr;  // committed EXEC child, completed only on coordinator IO
    bool shard = false;
};

// A list whose first element needs no memory of its own. Most units have one ahead of them.
template <typename T>
class NotifyFew {
public:
    size_t size() const { return size_; }
    bool empty() const { return !size_; }
    T& operator[](size_t i) { return i ? more_[i - 1] : first_; }
    void push_back(T value) {
        size_ ? more_.push_back(std::move(value)) : void(first_ = std::move(value));
        ++size_;
    }
    void pop_back() { --size_ ? more_.pop_back() : void(first_ = T()); }
    // The last one takes its place.
    void erase(size_t i) {
        if (i + 1 != size_) (*this)[i] = std::move((*this)[size_ - 1]);
        pop_back();
    }

private:
    size_t size_ = 0;
    T first_{};
    std::vector<T> more_;
};

// The place of one unit of keyspace events (one command, EXEC, script or expiry) in the order in which
// its keys were changed. docs/design/keyspace-events.md has the rule and its proof. The worker that makes a change
// takes the place in the line of that key at once. The unit ends when its events have a place in the
// mailbox of every subscriber, or when it is certain that it will send none. The owner of the line reads
// that later (Server::NotifyLine), so what it reads comes first here.
struct NotifyPlace {
    static constexpr uint32_t kWaits = UINT32_MAX >> 1, kEnded = kWaits - 1;

    explicit NotifyPlace(uint64_t started) : number(2 * started) {}

    // Twice the answer of at(), and one more if somebody waits. Whoever waits says so under the mutex and
    // looks in the same step. So the next move meets the mark, and then finds the chain in the list.
    std::atomic<uint32_t> state{kWaits << 1};
    std::atomic<uint32_t> shares{1};  // of NotifyTurn
    std::atomic<bool> retired{
        false};  // its worker sends the events, no command before it is still running
    // Twice the number of the unit, and one more as soon as another unit stands behind it. From then on
    // the number stays. A unit only waits for units with smaller numbers, so none can wait for itself.
    std::atomic<uint64_t> number;
    std::mutex mutex;
    std::shared_ptr<PubSubNotificationChain> followers;
    // What has to be ahead of it and may not have ended. Whoever holds the unit owns this: the recorders,
    // then its connection's worker.
    NotifyFew<std::shared_ptr<NotifyPlace>> after;

    // Where its events are: not all sent; all gone through this channel home; with the subscribers.
    uint32_t at() const { return state.load(std::memory_order_acquire) >> 1; }

    // Stands behind `first`. False if that one has the higher number and somebody already relies on ours:
    // whoever is behind us can then be ahead of `first`.
    bool follow(const std::shared_ptr<NotifyPlace>& first) {
        const uint64_t ahead = first->number.fetch_or(1, std::memory_order_acq_rel) | 1;
        uint64_t mine = number.load(std::memory_order_relaxed);
        while (mine <= ahead) {
            if (mine & 1) return false;
            if (number.compare_exchange_weak(mine, ahead + 1, std::memory_order_relaxed)) break;
        }
        after.push_back(first);
        return true;
    }
    // For whoever knows that it takes no more stands. If all that it stands behind has ended or is sure to end,
    // so is this unit, whatever others do. Then nobody can close a circle by waiting for it, and it gets the
    // lowest number: everybody may stand behind it. Returns whether that is so.
    bool settle() {
        for (size_t i = 0; i < after.size(); ++i)
            if (after[i]->at() != kEnded && after[i]->number.load(std::memory_order_relaxed) != 1)
                return false;
        number.store(1, std::memory_order_relaxed);
        return true;
    }
    // Returns the chains that wait for that. They look again.
    std::shared_ptr<PubSubNotificationChain> move(uint32_t to) {
        if (!(state.exchange(to << 1, std::memory_order_acq_rel) & 1)) return {};
        std::lock_guard<std::mutex> lock(mutex);
        return std::move(followers);
    }
    // `chain` waits for the next move. False if the unit is no longer `seen` there.
    bool wait(uint32_t seen, const std::shared_ptr<PubSubNotificationChain>& chain);
};

// Whoever holds a share of a unit may still send events of it: the batch, then its chains. The unit ends
// with the last share, whatever became of the events. docs/design/keyspace-events.md
class NotifyTurn {
public:
    NotifyTurn() = default;
    explicit NotifyTurn(uint64_t now) : place_(std::make_shared<NotifyPlace>(now)) {}  // a new unit
    NotifyTurn(const NotifyTurn& other) : place_(other.place_) {
        if (place_) place_->shares.fetch_add(1, std::memory_order_relaxed);
    }
    NotifyTurn(NotifyTurn&& other) noexcept : place_(std::move(other.place_)) {}
    NotifyTurn& operator=(NotifyTurn other) noexcept {
        place_.swap(other.place_);
        return *this;
    }
    ~NotifyTurn() {
        if (place_ && last() && place_->at() != NotifyPlace::kEnded) end();
    }
    const std::shared_ptr<NotifyPlace>& place() const { return place_; }
    explicit operator bool() const { return place_ != nullptr; }

private:
    bool last() const {
        return place_->shares.load(std::memory_order_acquire) == 1 ||
               place_->shares.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }
    void end();
    std::shared_ptr<NotifyPlace> place_;
};

// The links of one unit, in this order. The coordinator, the worker that enqueues the chain, posts each to the
// home of its channel. It alone accesses index and replies. A request carries its first channel and message
// and hands the home exclusive use of the remaining items in that run. The vector never changes size.
// While requests are under way, all to one home, that home has the unit's `after` and the fields from
// `arrived` on. Mailbox mutex handoffs order these accesses. A shared_ptr alone
// does not synchronize mutation. A continuation that nobody waits for aborts, and allocation exceptions are
// not recovered by this record.
struct PubSubNotificationChain {
    uint32_t coordinator_io = UINT32_MAX;
    uint32_t index = 0;      // the next item to send
    uint32_t under_way = 0;  // requests awaiting answers, all at `home`
    uint32_t home = 0;
    bool counted = false;     // whether these count against the bound (Server::notify_going)
    uint64_t sent_bytes = 0;  // those that do
    uint64_t bytes = 0;       // of all this, held against the coordinator's backlog
    std::vector<PubSubNotificationItem> items;
    Server* counted_by = nullptr;  // until the chain is gone (Server::pubsub_inflight)
    ~PubSubNotificationChain();
    // Its place among the other units. A chain with `completed` is only a part of its unit, or a message:
    // nobody may go when that one has.
    NotifyTurn turn;
    std::shared_ptr<PubSubNotificationChain>
        next;               // of those that wait for a unit, and what comes of it
    uint32_t waits_at = 0;  // the worker that goes on when that unit has moved
    PubSubEvent *arrived = nullptr,
                *arrived_last = nullptr;  // links that somebody ahead holds back
    uint32_t unplaced = 0;                // links that have gone to the subscribers
    bool gone = false;                    // so has the last one: this home ends the unit
    // While the home holds it back: since when, by which unit, and its neighbours in the order of the time.
    uint64_t held_since = 0;
    NotifyPlace* held_by = nullptr;
    PubSubNotificationChain *held_prev = nullptr, *held_next = nullptr;
    Server* server = nullptr;
    // A strict EXEC tracking stage joins every recipient (and stale-route hop)
    // before the next publication starts. Only pending is accessed cross-IO.
    std::vector<PubSubEventItem> tracking_keys;
    uint64_t tracking_writer = 0;
    std::atomic<uint32_t> tracking_pending{0};
    bool tracking_flush = false;  // lost the root's keys before the EXEC IO phase
    bool tracking_stage() const { return tracking_flush || !tracking_keys.empty(); }
    size_t links() const { return tracking_stage() ? 1 : items.size(); }
    void (*completed)(void*) = nullptr;
    void* completion = nullptr;
    // Optional owning context. Chains discarded at shutdown release it without
    // invoking a callback that would access an already stopped IO/client.
    std::shared_ptr<void> completion_owner;
};

inline bool NotifyPlace::wait(uint32_t seen,
                              const std::shared_ptr<PubSubNotificationChain>& chain) {
    std::lock_guard<std::mutex> lock(mutex);
    if (state.fetch_or(1, std::memory_order_acq_rel) >> 1 != seen) return false;
    chain->next = std::move(followers);
    followers = chain;
    return true;
}

// Chains in a row by their own `next`, so that joining cannot fail for want of memory.
struct PubSubChainList {
    std::shared_ptr<PubSubNotificationChain> first;
    PubSubNotificationChain* last = nullptr;
    void push(std::shared_ptr<PubSubNotificationChain> chain) {
        PubSubNotificationChain* const added = chain.get();
        (last ? last->next : first) = std::move(chain);
        last = added;
    }
    std::shared_ptr<PubSubNotificationChain> pop() {
        std::shared_ptr<PubSubNotificationChain> chain = std::move(first);
        first = std::move(chain->next);
        if (!first) last = nullptr;
        return chain;
    }
};

// Heap message owned by its producer until enqueued: IO posts via pubsub_post, EX via
// ThreadCtx::post_pubsub_event_nonblocking. A refused post leaves ownership with the producer;
// after enqueue, the consuming IO owns it.
// Mailbox mutex handoff orders mutable fields. Deliveries own blob references released
// by delivery or pubsub_delete_event; notification/blob shared_ptrs own their payloads.
// ACL permissions and notification reply pointers are borrowed under their protocols.
// Local/remote queues may allocate; wake-marker pressure is handled by the posting path,
// not by this aggregate. Consumers must not retain a raw event pointer after deletion.
struct PubSubEvent {
    PubSubEventKind kind = PubSubEventKind::DeliveryBatch;
    uint32_t origin_io = 0;
    uint32_t target_io = 0;
    // Consecutive publications sharing this request. A home answers once all have their place.
    // On shutdown the last reference of an unplaced blob can drop on another worker.
    uint32_t publications = 1;
    bool last_publication() {
        return std::atomic_ref(publications).fetch_sub(1, std::memory_order_acq_rel) == 1;
    }
    uint64_t bytes = 0;  // held in the target's PubSubInbox
    uint64_t conn_id = 0;
    uint64_t op_id = 0;
    bool pattern = false;
    bool shard = false;
    bool subscribe = false;
    bool rebind = false;
    uint64_t count = 0;
    // Snapshot of the IO destinations selected by a MONITOR/tracking broadcast.  A stale owner
    // forwards only when the target's live owner was absent from this mask, which makes the
    // migration backstop lossless without duplicating a delivery already posted to the new owner.
    ClimonIoMask route_mask;
    uint32_t acl_user_index = 0;
    const void* acl_permissions = nullptr;  // immutable AclPerm; intentionally transport-opaque
    uint32_t client_filter_mask = 0;
    ClientTypeFilter client_type = ClientTypeFilter::Any;
    uint64_t client_id = 0;
    uint64_t client_max_age = 0;
    uint64_t caller_id = 0;
    bool client_skipme = false;
    bool client_old_form = false;
    std::string client_addr;
    std::string client_laddr;
    std::string client_user;
    std::string channel;
    std::string message;
    std::string pattern_text;
    std::vector<PubSubEventItem> items;
    // DeliveryBatch payload: every publish this home resolved for ONE destination IO in one pass,
    // plus every publish reply owed to that same IO.  Both stay in publish order.
    std::vector<PubSubDelivery> deliveries;
    std::vector<PubSubResult> results;
    std::shared_ptr<PubSubNotificationChain> notification;
    // Encode-once MONITOR payload shared by receiving owners; other event kinds leave it null.
    std::shared_ptr<const std::string> blob;
    PubSubEvent* next = nullptr;  // PubSubNotificationChain::arrived
};

}  // namespace tomo
