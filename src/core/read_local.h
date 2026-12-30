// Owns read-local key-overlap predicates and owner-side deferred reclamation. Included
// by ex_loop.h into executor/IO translation units, not as a standalone TU.
// Readers hold foreign pointers only inside a ReadLocalWindow, which spans many reads and
// connections. Outside it a reader publishes infinity. Owners unlink before retirement. Sealing uses
// a post-unlink epoch stamp, and reclamation waits for every active reader to cross it.
// The full retire ring can delay its writer; it never asks readers to retry.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <sched.h>
#include <type_traits>
#include "server.h"
#include "../cmd/command_keys.h"
#include "../base/alloc.h"
#include "../store/kv_block_cache.h"
#ifdef TOMO_RL_CACHE_DEBUG
#include <cstdio>
#include <unordered_set>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "../store/read_local_reclaim.h"

namespace tomo {

inline bool read_local_command_is_mget(const Op& op) {
    return op.spec && command_is_read_local_mget(*op.spec);
}

// A local read is either a point or MGET. The demotion walk rebuilds the
// full pending summary even after finding the first overlapping argument.
template <typename Match>
inline bool read_local_collect(const Op& read, ReadLocalPendingFilter& keys, Match match) {
    if (!read_local_command_is_mget(read)) {
        keys.add(read.hash);
        return match(read.hash);
    }
    bool overlap = false;
    for (uint32_t arg = 1; arg < read.argc(); ++arg) {
        const uint64_t hash = FlatStore::hash_key(read.arg(arg));
        keys.add(hash);
        overlap |= match(hash);
    }
    return overlap;
}

inline bool read_local_command_touches_hash_collect(const Op& read, uint64_t hash,
                                                    ReadLocalPendingFilter& keys) {
    return read_local_collect(read, keys, [hash](uint64_t key) { return hash == key; });
}

inline bool read_local_command_touches_hash(const Op& read, uint64_t hash) {
    if (!read_local_command_is_mget(read)) return read.hash == hash;
    for (uint32_t i = 1; i < read.argc(); ++i)
        if (FlatStore::hash_key(read.arg(i)) == hash) return true;
    return false;
}

inline bool read_local_command_is_precise_point(const Op& op) { return command_point_route(op); }

inline bool read_local_owner_command_is_precise(const Op& op) {
    return read_local_command_is_mget(op) || read_local_command_is_precise_point(op);
}

// A marked broad owner route remains conservative. Marked GETs, MGETs, and ordinary point routes
// carry enough immutable ROB metadata to fence only a later read of the same hash.
inline bool read_local_owner_command_touches_hash(const Op& op, uint64_t hash) {
    if (read_local_command_is_mget(op)) return read_local_command_touches_hash(op, hash);
    if (!read_local_owner_command_is_precise(op)) return true;
    return op.hash == hash;
}

inline bool read_local_commands_overlap(const Op& read, const Op& owner) {
    if (!read_local_command_is_mget(read))
        return read_local_owner_command_touches_hash(owner, read.hash);
    for (uint32_t arg = 1; arg < read.argc(); arg++)
        if (read_local_owner_command_touches_hash(owner, FlatStore::hash_key(read.arg(arg))))
            return true;
    return false;
}

// The window in which a worker may hold pointers into other workers' stores. Owners free nothing
// that they unlinked after it opened, so it spans the copies and all uses of captured pointers and
// nothing else: no Done that depends on another worker, no wait, no owner work runs inside.
// Opening and closing it are one ordered store each to a line of the reader's own, whatever number
// of reads and connections it covers in between. Not nestable.
class ReadLocalWindow {
public:
    ReadLocalWindow(ThreadCtx& self, Server& server) : self_(self), server_(server) {}
    ReadLocalWindow(const ReadLocalWindow&) = delete;
    ReadLocalWindow& operator=(const ReadLocalWindow&) = delete;
    bool is_open() const { return open_; }
    void open() {
        if (open_) return;
        tick_ = self_.resume_read_local_tick(server_.read_local_epoch_word());
        open_ = true;
    }
    void close() {
        if (!open_) return;
        self_.require_read_local_capture();
        self_.publish_read_local_quiescent(tick_);
        open_ = false;
        server_.wake_grace_waiters(self_.id());
        server_.handoff_reader_left();  // an owner may sleep until this very reader leaves
    }
    ~ReadLocalWindow() { close(); }

private:
    ThreadCtx& self_;
    Server& server_;
    uint64_t tick_ = 0;
    bool open_ = false;
};
// The same window, open from the start.
class ReadLocalScope : public ReadLocalWindow {
public:
    ReadLocalScope(ThreadCtx& self, Server& server) : ReadLocalWindow(self, server) { open(); }
};

// Index bookkeeping for the owner's deferred-reclaim ring, kept free of Server/ThreadCtx so it can
// be exercised without a booted process (tests/read_local_ring_unit.cc). Entry slots form a FIFO;
// every entry retired since the previous seal shares ONE stamp (the epoch that seal advanced past),
// recorded once per sealed batch rather than once per entry. The drain tests one stamp per batch and
// never scrubs a slot: the owner assigns every field of a slot before it is live again.
// Single-owner index state; callers provide payload storage and post-unlink stamps.
// No atomics or allocation live here. push requires room and complete slot initialization;
// drain_below requires a proven reader grace floor and a callback that cannot invalidate
// iteration. A full batch ring folds into the newest stamp, delaying reuse safely;
// entry-capacity backpressure is the enclosing queue's responsibility.
struct ReadLocalRetireRing {
    static constexpr uint32_t kCapacity = kReadLocalRetireRingCapacity;
    static_assert((kCapacity & (kCapacity - 1)) == 0);
    // One batch per owner pass that retired anything. When the batch ring is full the next suffix
    // folds into the NEWEST batch under the newer stamp, which can only delay those entries; QSBR
    // always permits reclaiming later, never earlier.
    static constexpr uint32_t kBatchCapacity = 256;
    static_assert((kBatchCapacity & (kBatchCapacity - 1)) == 0);

    // Owner-private FIFO range descriptor. stamp covers count contiguous retired entries;
    // merging may only replace it with a newer stamp, never shorten their grace period.
    struct Batch {
        uint64_t stamp;  // the OLD epoch value returned by the seal's fetch_add
        uint32_t count;  // entries in this batch, contiguous from the drain head
    };

    bool empty() const { return count == 0; }
    bool full() const { return count == capacity; }
    bool has_sealed() const { return batch_count != 0; }
    // Stamp of the oldest sealed batch. Requires has_sealed().
    uint64_t head_stamp() const { return batches[batch_head].stamp; }

    // Claims the next slot for the caller to fill. Requires !full().
    uint32_t push() {
        const uint32_t slot = tail;
        tail = (tail + 1) & (capacity - 1);
        count++;
        unsealed++;
        return slot;
    }

    // Covers every unsealed entry with `stamp` as one batch. Returns how many were sealed.
    uint32_t seal(uint64_t stamp) {
        const uint32_t sealed = unsealed;
        if (!sealed) return 0;
        if (batch_count == kBatchCapacity) {
            Batch& newest = batches[(batch_head + batch_count - 1) & (kBatchCapacity - 1)];
            newest.stamp = stamp;
            newest.count += sealed;
        } else {
            Batch& batch = batches[(batch_head + batch_count) & (kBatchCapacity - 1)];
            batch.stamp = stamp;
            batch.count = sealed;
            batch_count++;
        }
        unsealed = 0;
        return sealed;
    }

    // Pops every sealed batch whose stamp is below `floor`, oldest first, handing each entry slot
    // to `fn` in retirement order. Batches are FIFO with non-decreasing stamps, so the first batch
    // at or above the floor ends the drain exactly where a per-entry test would. Unsealed entries
    // are never popped here.
    template <typename Fn>
    uint32_t drain_below(uint64_t floor, Fn&& fn, uint32_t limit = UINT32_MAX) {
        uint32_t drained = 0;
        while (batch_count && drained < limit) {
            Batch& batch = batches[batch_head];
            if (batch.stamp >= floor) break;
            const auto take = std::min(batch.count, limit - drained);
            for (uint32_t remaining = take; remaining; remaining--) {
                fn(head);
                head = (head + 1) & (capacity - 1);
            }
            count -= take;
            drained += take;
            batch.count -= take;
            if (batch.count) break;  // Keep the original stamp across a partial turn.
            batch_head = (batch_head + 1) & (kBatchCapacity - 1);
            batch_count--;
        }
        popped += drained;
        return drained;
    }

    // Absolute positions in retirement order. Growth relocates slots and changes neither.
    uint64_t retired_total() const { return popped + count; }

    // Pops everything, sealed or not. Only valid once no reader can retain a pointer (shutdown).
    template <typename Fn>
    uint32_t drain_all(Fn&& fn) {
        const uint32_t drained = count;
        while (count) {
            fn(head);
            head = (head + 1) & (capacity - 1);
            count--;
        }
        unsealed = 0;
        batch_head = 0;
        batch_count = 0;
        popped += drained;
        return drained;
    }

    Batch batches[kBatchCapacity] = {};
    uint32_t capacity = kCapacity;
    uint32_t head = 0;
    uint32_t tail = 0;
    uint32_t count = 0;
    uint32_t unsealed = 0;  // entries at the tail not yet covered by a batch
    uint32_t batch_head = 0;
    uint32_t batch_count = 0;
    uint64_t popped = 0;
};

// Physical-owner reclamation queue. Borrow Server/ThreadCtx through shutdown; own the
// entry storage, resize retirements, and reusable block cache. Stores must unlink
// payloads before handing them to the sink, at most once each. Owner-only operations
// seal via the server's seq_cst epoch RMW and reclaim only below the reader grace floor.
// init returns false on allocation failure. Preflight can extend a full FIFO.
// Only legacy producers that have already unlinked can have to wait. After workers join,
// the coordinator must drain_shutdown before destruction; the destructor frees the cache.
class ReadLocalDeferredQueue {
public:
    static constexpr uint32_t kCapacity = ReadLocalRetireRing::kCapacity;
    // Placement counts the queue (including the owner's cache) and the FIFO
    // that init allocates immediately. Any later growth follows live demand.
    static constexpr size_t initial_bytes() {
        return sizeof(ReadLocalDeferredQueue) + sizeof(Entry) * kCapacity;
    }

    // The owner's block cache dies with the owner; nothing can still reference its blocks by then
    // (drain_shutdown ran, and a cached block is by construction referenced by nobody).
    ~ReadLocalDeferredQueue() { block_cache_.release_all(); }

    bool init(Server* server, ThreadCtx* owner) {
        server_ = server;
        owner_ = owner;
        entries_.reset(new (std::nothrow) Entry[kCapacity]);
        if (!entries_) return false;
        block_cache_.bind_ring();
        sink_.context = this;
        sink_.defer = &ReadLocalDeferredQueue::defer_thunk;
        // Every store this owner drives shares ONE cache: a single head array that stays hot in
        // L1 for every armed write, whatever shard the key lands on. See kv_block_cache.h.
        sink_.block_cache = &block_cache_;
        block_cache_.preflight = [](void* context, uint32_t count, size_t bytes, bool lifted) {
            auto& queue = *static_cast<ReadLocalDeferredQueue*>(context);
            // A zero-byte request withdraws an already charged generation
            // into existing cells. No growth or new credit after CONFIG.
            if (!bytes) return count <= queue.capacity() - queue.ring_.count;
            return queue.reserve(count, bytes, lifted);
        };
        sink_.available = [](void* context) {
            return static_cast<ReadLocalDeferredQueue*>(context)->reserve_one();
        };
        sink_.defer_resize = [](void* context, ResizeRetirement* record, uint64_t* table) {
            auto* queue = static_cast<ReadLocalDeferredQueue*>(context);
#ifdef TOMO_RL_CACHE_DEBUG
            queue->dbg_check_owner("defer_resize");
#endif
            // The table is already unreachable. Stamp AFTER that publication, just as sealing
            // the ordinary ring stamps its unlinked suffix. No store callback survives handoff.
            queue->note_pending();
            queue->resizes_.push(record, table, queue->server_->advance_read_local_epoch());
            queue->block_cache_.resize_bytes.store(queue->resizes_.bytes,
                                                   std::memory_order_relaxed);
            if (queue->credit_ != SIZE_MAX) queue->refresh_credit();
        };
        return true;
    }

    ReadLocalRetireSink* sink() { return entries_ ? &sink_ : nullptr; }
    bool empty() const { return ring_.empty() && resizes_.empty(); }
    uint32_t size() const { return ring_.count + resizes_.size(); }
    bool resize_pending() const { return !resizes_.empty(); }
    // A shard may leave only behind its own last entry: a reclaim callback enters the store that
    // retired the entry. Entries that others retire meanwhile stay behind the position. Detached
    // tables never go back to a store and hold no shard.
    uint64_t retired_total() const { return ring_.retired_total(); }
    // `grant`: how many entries the caller may free here, beside the ordinary maintenance.
    bool reclaimed_through(uint64_t position, uint32_t grant) {
        if (ring_.popped < position) drain_ready(grant);
        return ring_.popped >= position;
    }
    // Look only: would reclaimed_through() get further, or does a reader still pin the oldest?
    bool reclaim_ready(bool subscribe = false) const {
        if (empty() || (!ring_.empty() && !ring_.has_sealed())) return true;
        const uint64_t oldest = std::min(ring_.empty() ? UINT64_MAX : ring_.head_stamp(),
                                         resizes_.empty() ? UINT64_MAX : resizes_.head_stamp());
        uint32_t hint = grace_hint_;
        if (server_->read_local_grace_floor(oldest, hint) > oldest) return true;
        return subscribe && !server_->await_grace(owner_->id(), hint, oldest);
    }
    uint32_t capacity() const { return ring_.capacity; }
    size_t pending_bytes() const { return debt_ + resizes_.bytes; }
    // Owner-only grant for pending payloads, extra queue metadata and reusable
    // blocks. A limit reduction cannot grant credit against ungraced payloads.
    // The server grants no credit of its own any more (docs/design/memory-and-eviction.md): under a memory limit
    // an object that waits for its readers stays charged to the store that retired it
    // (FlatStore::retire_read_local_value), so the store's lease on the server's one budget
    // bounds what waits here, and no allowance per worker can refuse a write while the server
    // has room. A credit is still honoured for a queue that is driven without such stores.
    void set_credit(size_t credit) {
        credit_ = credit;
        refresh_credit();
    }
    // What the blocks kept for reuse and the scratch of one local read may take beside the
    // credit. Under a memory limit that is what the server's budget has free, sampled by the
    // owner at its maintenance turn: both give way when the server is at its limit.
    void set_spare_room(size_t bytes) {
        spare_room_ = bytes;
        if (credit_ == SIZE_MAX) block_cache_.trim_credit(std::min(bytes, KvBlockCache::kMaxBytes));
    }
    // The same physical worker owns both this queue and the synchronous
    // read. No owner work or second capture runs while the scratch is live.
    bool can_fit_capture(size_t bytes) const {
        const size_t room = std::min(remaining_credit(), spare_room_);
        return bytes <= room && block_cache_.bytes.load(std::memory_order_relaxed) <= room - bytes;
    }
    // Is a look at the readers worth it for a worker that is busy with commands? A look reads one line
    // per worker, each one written by its reader, so it waits until as much has come together: a
    // line for every retired entry, a line for every 64 bytes of it (its owner wrote those), and one
    // for every pass that left something waiting. So a retired object costs at most one foreign line
    // on any number of workers, nothing waits longer than that many busy passes, and what waits in
    // addition is less than a line per worker, or one object. Under a memory limit every waiting
    // byte is charged to the store, and a worker that runs out of commands looks at once.
    bool look_due() {
        if (empty()) return false;
        const size_t lines = size() + pending_bytes() / 64 + ++passes_waited_;
        return credit_ != SIZE_MAX || spare_room_ != SIZE_MAX || lines >= server_->nthreads();
    }
    bool reserve_one(size_t incoming = 0) { return reserve(1, incoming); }
    // Check the whole release bundle, including a view dropped before
    // retiring its source. Only the owner can consume the reserved room.
    // With the limit lifted only an exhausted allocator refuses. The same holds while nothing else
    // waits: a value larger than the grant could otherwise never be replaced, expired or evicted.
    // It stays charged to the memory limit until its readers are done.
    bool reserve(uint32_t count, size_t incoming, bool lifted = false) {
        if (count > UINT32_MAX - ring_.count) return false;
        lifted |= empty();
        const auto room = [&] { return lifted ? SIZE_MAX : remaining_credit(); };
        if (!room() || incoming > room()) return false;
        while (count > ring_.capacity - ring_.count)
            if (!grow_for(room() - incoming)) return false;
        if (credit_ != SIZE_MAX) {
            const size_t left = remaining_credit();
            block_cache_.trim_credit(left - std::min(left, incoming));
        }
        return true;
    }
    bool grow_for(size_t room) {
        const auto old = ring_.capacity;
        const size_t transient =
            size_t(old) *
                (2 * sizeof(Entry) + sizeof(KvBlockCache::StringRetirement) + 2 * sizeof(size_t)) +
            sizeof(KvBlockCache::Extension);
        if (old <= UINT32_MAX / 4 && transient <= room) {
            if (credit_ != SIZE_MAX)
                block_cache_.trim_credit(std::min(remaining_credit(), room - transient));
            auto next = std::unique_ptr<Entry[]>(new (std::nothrow) Entry[old * 2]);
            if (next && block_cache_.double_window()) {
                for (uint32_t i = 0; i < ring_.count; ++i)
                    next[i] = entries_[(ring_.head + i) & (old - 1)];
                if (!base_)
                    base_ = std::move(entries_);
                else
                    extra_bytes_ -= size_t(old) * (sizeof(Entry) + sizeof(size_t));
                entries_ = std::move(next);
                extra_bytes_ += transient;
                ring_.head = 0;
                ring_.tail = ring_.count;
                ring_.capacity = old * 2;
                refresh_credit();
                return true;
            }
        }
        block_cache_.denied_growth.fetch_add(1, std::memory_order_relaxed);
        block_cache_.release_all();
        return false;
    }

    // Called only by this owner thread, after the object/table is no longer store-reachable.
    // Arguments are not re-validated: the sink is handed out only once entries_ exists (sink()),
    // `reclaim` is always one of FlatStore's static reclamation callbacks, and every producer tests its
    // payload before retiring it. A null in any of them would fault at reclaim in the same pass.
    void defer(void* reclaim_owner, void* payload, size_t auxiliary,
               ReadLocalRetireSink::ReclaimFn reclaim) {
#ifdef TOMO_RL_CACHE_DEBUG
        // A payload may occupy this ring only once. Double retirement inserts the same block
        // into the owner's cache twice, creating a free-list cycle. Reallocation can then
        // corrupt the next pointer or return a block that is still linked. Detect the duplicate
        // at retirement so the failing invariant is identified before cache corruption.
        dbg_check_owner("defer");
        if (!dbg_pending_.insert(payload).second) {
            std::fprintf(
                stderr,
                "\nRLRING-VIOLATION double-retire: payload %p aux %zu reclaim %p (queue %p, "
                "ring count %u)\n",
                payload, auxiliary, reinterpret_cast<void*>(reclaim), static_cast<void*>(this),
                ring_.count);
            std::fflush(stderr);
            std::abort();
        }
#endif
        if (ring_.full()) make_room_after_unlink();
        note_pending();
        const size_t bytes = block_cache_.retirement_bytes(auxiliary);
        debt_ += bytes;
        block_cache_.pending_bytes.store(debt_, std::memory_order_relaxed);
        if (credit_ != SIZE_MAX) refresh_credit();
        Entry& entry = entries_[ring_.push()];
        entry.bytes = bytes;
        entry.owner = reclaim_owner;
        entry.payload = payload;
        entry.auxiliary = auxiliary;
        entry.reclaim = reclaim;
        // The next drain (or rare capacity seal) performs the global epoch RMW after every unlink
        // in this suffix. Sharing that stamp avoids one globally contended RMW per retired object.
    }

    uint32_t drain_ready(uint32_t limit = UINT32_MAX) {
        block_cache_.maintain();
        if (empty()) {
            if (base_) after_drain();
            return 0;
        }
        passes_waited_ = 0;
        seal_pending();
        // One participant scan per owner pass, not per retired allocation. Stamps are FIFO and
        // strictly below the returned floor only after every active tick has crossed them; parked
        // participants contribute infinity because they hold no foreign pointer.
        // Ask only whether the OLDEST sealed stamp has been crossed. Nothing is releasable until it
        // has, so the scan may stop at the first participant still below it (and re-test that one
        // first next pass) instead of loading every participant's tick line each pass. Every
        // non-empty ring has a sealed batch here. Preallocated resize records carry the stamp
        // of their unlink instead; the same participant scan covers both FIFOs.
        const uint64_t oldest = std::min(ring_.empty() ? UINT64_MAX : ring_.head_stamp(),
                                         resizes_.empty() ? UINT64_MAX : resizes_.head_stamp());
        const uint64_t grace_floor = server_->read_local_grace_floor(oldest, grace_hint_);
        if (grace_floor > oldest) server_->drain_local_access(owner_->id());
        // Drain the oldest ready FIFO first. A stream of fresh objects
        // cannot hide a detached table when a turn grants just one action.
        const bool tables_first =
            !resizes_.empty() && (ring_.empty() || resizes_.head_stamp() < ring_.head_stamp());
        uint32_t drained = tables_first ? resizes_.drain_below(grace_floor, limit) : 0;
        drained += ring_.drain_below(
            grace_floor, [this](uint32_t slot) { reclaim_entry(entries_[slot]); }, limit - drained);
        if (!tables_first) drained += resizes_.drain_below(grace_floor, limit - drained);
        after_drain();
        return drained;
    }

    // The owner is short of memory at the server's limit, and what would free it waits here for
    // its readers (docs/design/memory-and-eviction.md, "At the limit"). Free what has passed them; if nothing
    // has, wait for the reader that holds the oldest batch and try once more. A reader leaves
    // its window within one chunk of reads, and a thread that does owner work holds no foreign
    // pointer, so two owners never wait for each other. Not from inside this thread's own
    // window: nobody else could end that. Returns how many entries it freed.
    uint32_t drain_waiting() {
        uint32_t drained = drain_ready();
        if (drained || empty()) return drained;
        if (grace_hint_ >= server_->nthreads() || grace_hint_ == owner_->id() ||
            !ThreadCtx::read_local_publication_parked(owner_->read_local_publication()))
            return 0;
        const uint64_t oldest = std::min(ring_.empty() ? UINT64_MAX : ring_.head_stamp(),
                                         resizes_.empty() ? UINT64_MAX : resizes_.head_stamp());
        server_->wait_grace(owner_->id(), grace_hint_, oldest);
        return drain_ready();
    }

    // All fused threads have joined; no epoch test is needed and no reader can retain a pointer.
    uint32_t drain_shutdown() {
        if (server_ && owner_) server_->drain_local_access(owner_->id());
#ifdef TOMO_RL_CACHE_DEBUG
        // genthread.cc drains every owner's queue from the MAIN thread after pool.join(). That
        // crossing is single-threaded by construction; adopt the caller so the owner assertions
        // below police only live operation, which is where a crossing would be the defect.
        dbg_shutdown_ = true;
        dbg_owner_tid_ = static_cast<long>(::syscall(SYS_gettid));
        block_cache_.dbg_owner_tid = dbg_owner_tid_;
#endif
        const uint32_t drained = ring_.drain_all([this](uint32_t slot) {
            reclaim_entry(entries_[slot]);
        }) + resizes_.drain_all();
        after_drain();
        // Shutdown returns the cache too: the store destructors that follow free the LIVE objects,
        // and these blocks are live to nobody.
        block_cache_.release_all();
        return drained;
    }

private:
    // Intrusive and allocation-free, as in ResizeRetireQueue. Account the
    // actual detached table while its preallocated record still names it.
    struct Tables {
        ResizeRetirement* head = nullptr;
        ResizeRetirement* tail = nullptr;
        uint32_t count = 0;
        size_t bytes = 0;
        bool empty() const { return !head; }
        uint32_t size() const { return count; }
        uint64_t head_stamp() const { return head->stamp; }
        void push(ResizeRetirement* record, uint64_t* table, uint64_t epoch) {
            bytes += malloc_usable_size(table) + sizeof(*record);
            record->stamp = epoch;
            record->table = table;
            record->next = nullptr;
            if (tail)
                tail->next = record;
            else
                head = record;
            tail = record;
            ++count;
        }
        uint32_t drain_below(uint64_t floor, uint32_t limit = UINT32_MAX) {
            const uint32_t before = count;
            while (head && head->stamp < floor && before - count < limit) {
                auto* record = head;
                head = head->next;
                bytes -= malloc_usable_size(record->table) + sizeof(*record);
                delete record;
                --count;
            }
            if (!head) tail = nullptr;
            return before - count;
        }
        uint32_t drain_all() { return drain_below(UINT64_MAX); }
        ~Tables() { drain_all(); }
    } resizes_;
    // Stamps stay on sealed batches, never on the hot payload.
    // One owned retired payload plus borrowed reclaim context/callback, valid until grace.
    // Only the queue owner initializes/consumes live slots; the callback performs the release.
    // The enclosing batch, not this entry, owns its retirement stamp.
    struct Entry {
        void* owner = nullptr;
        void* payload = nullptr;
        size_t auxiliary = 0;
        size_t bytes = 0;
        ReadLocalRetireSink::ReclaimFn reclaim = nullptr;
    };
    size_t debt_ = 0;
    size_t extra_bytes_ = 0;
    size_t credit_ = SIZE_MAX;
    size_t spare_room_ = SIZE_MAX;
    uint32_t passes_waited_ = 0;  // busy passes since the last look at the readers
    std::unique_ptr<Entry[]> base_;
    bool handing_off_ = false;

    void note_pending() {
        if (empty()) block_cache_.pending_since_ns.store(now_ns(), std::memory_order_relaxed);
    }
    size_t remaining_credit() const {
        size_t left = credit_;
        for (size_t debit : {debt_, resizes_.bytes, extra_bytes_}) {
            if (debit >= left) return 0;
            left -= debit;
        }
        return left;
    }
    void refresh_credit() {
        block_cache_.trim_credit(std::min(remaining_credit(), KvBlockCache::kMaxBytes));
    }
    void after_drain() {
        block_cache_.pending_bytes.store(debt_, std::memory_order_relaxed);
        block_cache_.resize_bytes.store(resizes_.bytes, std::memory_order_relaxed);
        if (empty()) block_cache_.pending_since_ns.store(0, std::memory_order_relaxed);
        if (ring_.empty() && base_ && !handing_off_) {
            block_cache_.reset_empty_window();
            entries_ = std::move(base_);
            ring_.capacity = kCapacity;
            ring_.head = ring_.tail = 0;
            extra_bytes_ = 0;
        }
        if (credit_ != SIZE_MAX) refresh_credit();
    }

    static void defer_thunk(void* context, void* owner, void* payload, size_t auxiliary,
                            ReadLocalRetireSink::ReclaimFn reclaim) {
        static_cast<ReadLocalDeferredQueue*>(context)->defer(owner, payload, auxiliary, reclaim);
    }

    // A reclaimed slot is not scrubbed: defer() assigns every field before the slot is live again,
    // and nothing reads a slot outside [head_, tail_).
    void reclaim_entry(Entry& entry) {
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_check_owner("reclaim");
        if (dbg_pending_.erase(entry.payload) != 1) {
            std::fprintf(stderr, "\nRLRING-VIOLATION reclaim-of-unpending: payload %p (queue %p)\n",
                         entry.payload, static_cast<void*>(this));
            std::fflush(stderr);
            std::abort();
        }
#endif
        block_cache_.begin_reclaim();
        entry.reclaim(entry.owner, entry.payload, entry.auxiliary);
        block_cache_.end_reclaim();
        debt_ -= entry.bytes;
    }

    void seal_pending() {
        if (!ring_.unsealed) return;
        // Every object/table in the suffix was unlinked before this seq-cst RMW. The returned old
        // epoch is therefore a valid common retirement stamp for the entire owner-pass batch --
        // recorded once, not once per entry.
        [[maybe_unused]] const uint32_t sealed = ring_.seal(server_->advance_read_local_epoch());
    }

    // Existing void sinks can be reached after the slot is gone. Never drop
    // that obligation or free early on allocation failure. A bound preflight
    // should refuse before unlink and never need this last-resort wait.
    void make_room_after_unlink() {
        handing_off_ = true;
        drain_ready();
        if (!reserve_one()) {
            owner_->require_read_local_quiescent();
            while (ring_.full()) {
                const auto stamp = ring_.head_stamp();
                server_->wait_grace(owner_->id(), grace_hint_, stamp);
                drain_ready();
            }
        }
        handing_off_ = false;
    }

#ifdef TOMO_RL_CACHE_DEBUG
    // The retire ring is the owner's private QSBR list. Both laws -- one thread, each payload
    // resident at most once -- are stated here as assertions in the debug build only.
    long dbg_owner_tid_ = 0;
    bool dbg_shutdown_ = false;
    std::unordered_set<void*> dbg_pending_;
    void dbg_check_owner(const char* op) {
        const long tid = static_cast<long>(::syscall(SYS_gettid));
        if (!dbg_owner_tid_) {
            dbg_owner_tid_ = tid;
            return;
        }
        if (dbg_owner_tid_ != tid && !dbg_shutdown_) {
            std::fprintf(stderr,
                         "\nRLRING-VIOLATION owner: %s on queue %p from tid %ld, owner tid %ld\n",
                         op, static_cast<void*>(this), tid, dbg_owner_tid_);
            std::fflush(stderr);
            std::abort();
        }
    }
#endif

    KvBlockCache block_cache_{};
    Server* server_ = nullptr;
    ThreadCtx* owner_ = nullptr;
    std::unique_ptr<Entry[]> entries_;
    ReadLocalRetireSink sink_;
    ReadLocalRetireRing ring_;
    uint32_t grace_hint_ = UINT32_MAX;  // last participant seen blocking the oldest batch
};

}  // namespace tomo
