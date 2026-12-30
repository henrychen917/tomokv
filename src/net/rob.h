// Per-connection reorder buffer and read-local ordering metadata, included directly by conn.h
// and core/thread.h (ThreadCtx embeds ReadLocalArmStats). Requests can execute on different
// owners, but retirement follows issue order.
// dispatch_id names the next issue, flush_id the next retirement, slot(id) is id & mask, and
// in_flight is dispatch_id - flush_id. The connection IO owner advances both frontiers.
//
// Equal frontiers mean no published Op remains in flight. Client teardown/migration and buffer
// reuse also require their separate transport, notification, executor-epoch and WATCH fences
// (see conn.h); Done can precede an executor's notification claim.
// Workers access materialized Op chunks through dispatched tasks. dispatch_'s release store and
// drain's acquire order publication to retirement; Op::state release Done/acquire supplies the
// reply-data fence. Chunk pointers themselves are plain pointers, requiring the task hand-off's
// publication before worker access. Atomic frontiers also support ownership transfer.
//
// READ-BUFFER PINNING STILL FALLS OUT. argv Slices point into the connection's read buffer. Because
// retirement is strictly in order, the oldest live op is always slot(flush_id). The connection
// keeps the read buffer pinned until all referencing operations have retired.
//
// Slots materialize in contiguous chunks of eight on first acquisition. At 384 bytes per Op,
// a 64-slot window is 24 KiB if fully materialized. A fresh depth-one connection allocates one
// chunk, but advancing slot IDs eventually materialize all eight even at depth one. The drain
// traverses contiguous storage within each chunk. Retirement marks
// slots Free for reuse, and the destructor releases chunks; oversized Op buffers may shrink
// during retirement. This bounds resident slot storage without scattering one allocation per Op.
#pragma once
#include "../base/geometry.h"
#include "open_writes.h"
#include "../base/owner_counter.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include "../exec/op.h"
#include "client_storage.h"

// A same-width jump occupies the ANDN site's instruction footprint to preserve the
// read-local-off layout. The island inherits the emitting COMDAT
// group and returns without touching the stack. Its only extra mutation is the
// covered MGET fence release; pending cleanup finishes before Done publication.
#if defined(__x86_64__) && defined(__BMI__)
asm(R"(
.ifdef tomo_rlfence_text_pad
    .pushsection .text.rlfence_pad,"ax",@progbits
    .fill tomo_rlfence_text_pad, 1, 0x90
    .popsection
.endif
.macro tomo_rlfence_retire pending, bits, fence
    jmp 991f
    .pushsection .rlfence,"ax?",@progbits
991:
    movq \fence, %rsi
    btq %rsi, \bits
    jnc 992f
    movq $-1, \fence
992:
    andn \pending, \bits, \bits
    jmp 993f
    .popsection
993:
.endm
)");
#endif

namespace tomo {

// IO-stack-scoped policy-2 retirement cut. Default drains retain their dispatch
// frontier. No per-operation branch and no Client/ROB layout growth.
struct RobDrainCut {
    const void* rob = nullptr;
    uint64_t end = UINT64_MAX;
};
inline thread_local RobDrainCut rob_drain_cut;

// THE ROB WINDOW, kRobWindow in base/geometry.h: the maximum number of ops one connection may have in
// flight. The read-local write ring below is sized FROM it -- one number, so the ring can never drift
// out of step with the window its unreachability proof is written against. net/conn.h re-exports it by
// including this file.

// IO-owned buckets interpreted by ScatterArenaPool. Release and migration require
// both empty; their exclusive ends name the last covered publications, not barriers.
struct PlainReadHold {
    static constexpr uint16_t kNone = UINT16_MAX;
    uint16_t a_slot = kNone;
    uint16_t a_end = 0;
    uint16_t b_slot = kNone;
    uint16_t b_end = 0;
    bool live() const { return a_slot != kNone; }
};
static_assert(sizeof(PlainReadHold) == 8);

// Counters embedded in ThreadCtx's ReadLocalStats and borrowed by Rob. The connection IO owner
// updates them when arming, allocating a sidecar or committing a write record; adopt/migration
// installs the owning thread's pointer. Unarmed write streams do not commit ring records, so the
// write_ring_records counter can witness that property. INFO reads the same published words.
struct ReadLocalArmStats {
    OwnerCounter arms{};                // connections a local read armed
    OwnerCounter sidecars{};            // RYOW write-ring sidecars allocated (never at accept)
    OwnerCounter write_ring_records{};  // writes committed into the RYOW write ring
};

// IO-owned. Slot i in the sidecar is always ROB slot i. Only connections that
// both read locally and write need this allocation.
struct alignas(64) ReadLocalRobState {
    static constexpr uint32_t kWriteRingCapacity = kRobWindow;

    // The pending *read* summary may reject an intersection before the exact walk.
    static constexpr uint64_t keyset_filter(uint64_t hash) {
        return (uint64_t{1} << (hash & 63)) | (uint64_t{1} << ((hash >> 32) & 63));
    }

    // A hash can belong to several writes, including the provisional slot.
    // Only the ROB's published mask makes an entry visible to younger reads.
    // A zero slot mask is an empty bucket, so even hash zero is representable.
    struct Bucket {
        uint64_t hash = 0;
        uint64_t slots = 0;
    };
    struct Descriptor {
        uint64_t hash_or_count = 0;
        std::unique_ptr<uint64_t[]> keys;
    };
    uint16_t write_tags[kWriteRingCapacity]{};
    Descriptor writes[kWriteRingCapacity];
    uint64_t keyset_slots = 0;
    std::unique_ptr<Bucket[]> table;
    size_t capacity = 0;
    size_t used = 0;

    size_t locate(uint64_t hash) const {
        size_t i = hash & (capacity - 1);
        while (table[i].slots && table[i].hash != hash) i = (i + 1) & (capacity - 1);
        return i;
    }

    // At most half full, including the entire staged set. Grow before
    // installing any bits so a failed allocation cannot lose an older write.
    bool reserve(uint32_t count) {
        if (count > SIZE_MAX - used) return false;
        const size_t need = used + count;
        if (need <= capacity / 2) return true;
        size_t next = capacity ? capacity : 1;
        while (next / 2 < need) {
            if (next > PTRDIFF_MAX / sizeof(Bucket) / 2) return false;
            next *= 2;
        }
        std::unique_ptr<Bucket[]> grown(new (std::nothrow) Bucket[next]);
        if (!grown) return false;
        table.swap(grown);
        std::swap(capacity, next);
        for (size_t i = 0; i < next; ++i)
            if (grown[i].slots) table[locate(grown[i].hash)] = grown[i];
        return true;
    }

    void insert(uint64_t hash, uint64_t bit) {
        Bucket& entry = table[locate(hash)];
        if (!entry.slots) ++used;
        entry.hash = hash;
        entry.slots |= bit;
    }

    // Close a hole only with an entry whose probe chain crosses it. No
    // tombstones accumulate when the pipeline stays nonempty across wraps.
    void remove(uint64_t hash, uint64_t bit) {
        size_t hole = locate(hash);
        if (!(table[hole].slots & bit)) return;  // duplicate argument
        table[hole].slots &= ~bit;
        if (table[hole].slots) return;
        --used;
        const size_t mask = capacity - 1;
        for (size_t i = (hole + 1) & mask; table[i].slots; i = (i + 1) & mask) {
            const size_t start = table[i].hash & mask;
            if (((hole - start) & mask) < ((i - start) & mask)) {
                table[hole] = table[i];
                hole = i;
            }
        }
        table[hole].slots = 0;
    }

    void release_keysets(uint64_t slots) {
        keyset_slots &= ~slots;
        if (!keyset_slots) {
            table.reset();
            capacity = used = 0;
        }
        while (slots) {
            const unsigned i = __builtin_ctzll(slots);
            auto& write = writes[i];
            if (keyset_slots)
                for (uint64_t j = 0; j < write.hash_or_count; ++j)
                    remove(write.keys[j], uint64_t{1} << i);
            write.keys.reset();
            slots &= slots - 1;
        }
    }
};
// Lock the sidecar at 1216 bytes. It is allocated on the first write after read-local arming,
// so pure-write, pure-read and idle connections do not need it. Its allocation size matters for
// mixed read/write connections. The MGET latest-read fence belongs to Rob itself: a pure-MGET
// connection must not allocate the write-history sidecar to hold one read-side id.
static_assert(sizeof(ReadLocalRobState) == 1216,
              "the armed read-local sidecar grew: re-measure RSS per armed connection");

// Superset summary of every key hash that one connection's still-pending local reads may touch.
// The armed parser ORs a read's keyset in when it marks the slot pending; the words are cleared
// only when the pending bitmap drains to zero and are rewritten only from a walk of the complete
// pending set. Membership is therefore never lost while a read is pending: a miss PROVES that no
// pending read shares the probed hash, a hit merely means "run the exact demotion plan". Same
// hash-conservative contract as the RYOW write ring (a real 64-bit collision may take the owner
// path). Two bits per key across four words provide conservative rejection.
// This value owns its four words; the IO/read-local role updates the Rob instance without internal
// synchronization. A miss permits skipping the exact walk; a hit requires it, with no allocation.
struct ReadLocalPendingFilter {
    static constexpr uint32_t kWords = 4;
    static_assert((kWords & (kWords - 1)) == 0);

    static constexpr uint32_t word_of(uint64_t hash) {
        return static_cast<uint32_t>((hash >> 6) & (kWords - 1));
    }
    void add(uint64_t hash) { words[word_of(hash)] |= ReadLocalRobState::keyset_filter(hash); }
    bool may_contain(uint64_t hash) const {
        const uint64_t bits = ReadLocalRobState::keyset_filter(hash);
        return (words[word_of(hash)] & bits) == bits;
    }
    void merge(const ReadLocalPendingFilter& other) {
        for (uint32_t i = 0; i < kWords; i++) words[i] |= other.words[i];
    }
    void clear() {
        for (uint32_t i = 0; i < kWords; i++) words[i] = 0;
    }

    uint64_t words[kWords] = {};
};
static_assert(sizeof(ReadLocalPendingFilter) == 32, "fills the Rob's spare flush_-line tail");

// Owns lazily allocated Op chunks and optional read-local sidecar; Capacity is a power-of-two
// multiple of eight, at most 64. The IO owner acquires/publishes and drains in order; joined
// shutdown can drain the ready prefix with rebound callbacks. Dispatched
// executors complete Ops with release Done stores, acquired by drain before invoking its sink.
// publish release-stores dispatch_; drain release-stores the final flush frontier. Full acquire
// or failed chunk allocation returns null, and sidecar allocation has an explicit false fallback.
// Destruction requires all users of slots/sidecars to have finished; the caller fences that lifetime.
template <uint32_t Capacity>
class Rob {
    static_assert((Capacity & (Capacity - 1)) == 0, "capacity must be a power of two");
    static_assert(Capacity <= 64, "read-local slot accounting uses one footprint-free word");
    static constexpr uint32_t kMask = Capacity - 1;

public:
    // ---- producer side (the parser / io thread) ------------------------------------------------
    uint64_t dispatch_id() const { return dispatch_.load(std::memory_order_relaxed); }
    uint64_t flush_id() const { return flush_.load(std::memory_order_acquire); }
#if TOMO_STRICT_BUILD
    uint64_t strict_flush_id() const { return flush_.load(std::memory_order_seq_cst); }
#endif

    uint32_t in_flight() const { return static_cast<uint32_t>(dispatch_id() - flush_id()); }
    // The number of the next first slot, for a window with nothing in it (Client::restart_slots).
    uint64_t first_slot_ahead() const { return (dispatch_id() + kMask) & ~uint64_t{kMask}; }
    // Owners read the retirement frontier alone, and only see it grow.
    void restart(uint64_t id) {
        dispatch_.store(id, std::memory_order_release);
        flush_.store(id, std::memory_order_release);
    }
    bool full() const { return in_flight() >= Capacity; }
    bool quiesced() const { return dispatch_id() == flush_id(); }

    // Ordinary strict admission maintains at most one unfinished op, the youngest.
    // A busy escape completing behind it holds BarrierOwner::BusyEscape until a
    // full-prefix scan proves completion; it cannot use this shortcut alone.
    // Done/AofWait are monotone until retirement. Acquire orders effect publication
    // before the subsequent drawn-then-safe watermark loads.
    bool strict_all_finished() const {
        const uint64_t end = dispatch_id();
        if (end == flush_id()) return true;
        const OpState state = at(end - 1).state.load(std::memory_order_acquire);
        return state == OpState::Done || state == OpState::AofWait;
    }
    PlainReadHold& plain_hold() { return plain_hold_; }

    // Claim the next slot to fill. Null when the window is full — the caller must stop parsing and
    // let the sender drain. That backpressure is what bounds memory under a client that pipelines
    // without reading, and dropping it is how a server OOMs on one misbehaving connection.
    // Materialization happens HERE and only here — the parser is the sole allocator, so workers
    // and the sender only ever dereference slots that a publish made real.
    // Codes selects reply-code eligibility at compile time. The ordinary parser passes its Fused
    // template choice; read-local acquisition below explicitly enables codes. With Codes=false,
    // acquire does not enable reply_code_ok_, so the ordinary split path uses byte replies.
    // WbEngine's Coded template specialization separately controls retirement of coded replies.
    template <bool Codes = false>
    [[gnu::always_inline]] Op* acquire(uint8_t route_flags = 0) {
        // Only the issuing IO advances dispatch. The window test and slot
        // selection refer to the same attempt, even on a framing retry.
        const auto id = dispatch_id();
        if (static_cast<uint32_t>(id - flush_id()) >= Capacity) return nullptr;
        return prepare_slot<Codes>(id, route_flags);
    }

    // Two commands ahead is as long as a line takes from another core. A slot that is still in use
    // belongs to its owner and is left alone.
    [[gnu::always_inline]] void warm_ahead(uint64_t id) const {
        const uint64_t next = id + 2;
        if (next - flush_id() >= Capacity) return;
        const uint32_t index = static_cast<uint32_t>(next) & kMask;
        if (const Op* chunk = chunks_[index / kChunkOps])
            chunk[index % kChunkOps].warm_for_parser();
    }

    // The other places where a pass is about to work through the slots of many connections. Their
    // lines come from the cores that wrote them last; asked for in advance, they come together.
    // For the parser: input has arrived, and the next command takes the next slot.
    [[gnu::always_inline]] void warm_next() const {
        const auto index = static_cast<uint32_t>(dispatch_id()) & kMask;
        if (const Op* chunk = chunks_[index / kChunkOps])
            chunk[index % kChunkOps].warm_for_parser();
    }
    // For the sender: the reply that it looks at first.
    [[gnu::always_inline]] void warm_reply() const {
        const auto id = flush_.load(std::memory_order_relaxed);
        if (id == dispatch_id()) return;
        const auto index = static_cast<uint32_t>(id) & kMask;
        chunks_[index / kChunkOps][index % kChunkOps].warm_reply_to_read();
    }
    // For an owner: the directory it finds a slot through.
    [[gnu::always_inline]] void warm_directory() const { __builtin_prefetch(chunks_, 0, 3); }

    // The IO's PassVisit already reserved [dispatch, end) inside the
    // current window. No intervening dispatch or retirement is permitted.
    template <bool Codes>
    [[gnu::always_inline]] Op* prepare_slot(uint64_t id, uint8_t route_flags) {
        Op* op = slot(static_cast<uint32_t>(id) & kMask, true);
        if (!op) [[unlikely]]
            return nullptr;
        warm_ahead(id);
        op->reset<Codes>(route_flags);
        // Not `= Codes ? 1 : 0`: in split that is still a store per op, for a field that is
        // already zero and that nothing in that mode ever reads as anything else.
        if constexpr (Codes) op->reply_code_ok_ = 1;
        return op;
    }

    // A parser retry owns a fresh attempt. Production also cancels on leaving
    // the attempt so no provisional table entries survive a park.
    __attribute__((always_inline)) Op* acquire_read_local(uint8_t route_flags = 0) {
        if (__builtin_expect(staged_write_ != Write::None, false)) cancel_current_write();
        // One dispatch load serves the window test and the slot index. Only this connection's io
        // thread stores dispatch_ (see the header note), and nothing between the two uses stores
        // it, so the loaded value serves both uses without another snapshot.
        const uint64_t dispatch = dispatch_.load(std::memory_order_relaxed);
        if (static_cast<uint32_t>(dispatch - flush_id()) >= Capacity) return nullptr;
        const uint32_t index = static_cast<uint32_t>(dispatch) & kMask;
        Op* op = slot(index, true);
        if (!op) [[unlikely]]
            return nullptr;
        warm_ahead(dispatch);
        const uint64_t keep = ~(uint64_t{1} << index);
        read_local_pending_slots_ &= keep;
        read_local_owner_slots_ &= keep;
        op->reset_read_local(route_flags);
        // The armed read-local parser enables codes, on fused batches
        // specialization; its writeback instantiation also enables coded replies.
        op->reply_code_ok_ = 1;
        return op;
    }

    // Publish the slot claimed by acquire(). RELEASE: everything written into the slot must be
    // visible to the consumer before it can observe the new dispatch_id. Separate from acquire()
    // because the parser may abandon a half-built op without advancing the ROB.
    void publish() {
        if (__builtin_expect(staged_write_ != Write::None, false))
            publish_current_write(dispatch_id());
#if TOMO_STRICT_BUILD
        order::classify_local_completion(at(dispatch_id()));
#endif
        dispatch_.store(dispatch_id() + 1, std::memory_order_release);
    }

#if !TOMO_STRICT_BUILD
    // Plain owner runs have neither staged local writes nor strict stamps.
    void publish_points(uint64_t end) {
        if (staged_write_ != Write::None || end - flush_id() > Capacity) std::abort();
        dispatch_.store(end, std::memory_order_release);
    }
#endif

    // Undo the last publish(). Only legal while the op is still un-dispatched, i.e. no worker can
    // have marked it Done -- which is exactly the refused-dispatch path. Safe even if a sender has
    // already observed the higher dispatch_: it can only have seen the slot as not-Done and stopped,
    // because retirement never touches an op that is not Done.
    void unpublish() {
        const uint64_t id = dispatch_id() - 1;
        retire_writes(read_local_slot_bit(id));
        dispatch_.store(id, std::memory_order_release);
    }

    // The enabled parser marks a slot while its Task still belongs to the local lane. The fused
    // executor clears it only after the read has completed locally or has entered an ordinary
    // owner queue. Thus a later write can distinguish work that still needs venue demotion from an
    // already-executed read.
    // `keys` must cover every hash read_local_command_touches_hash() can report for this op: the
    // demotion planner's pre-check treats a filter miss as proof that no pending read overlaps.
    // `op_id` must be the current dispatch id -- the caller has just loaded it to name the op it
    // is about to publish (io_loop.h, the read-local accept arm), so the load is not repeated here.
    __attribute__((always_inline)) void mark_current_read_local(
        uint64_t op_id, const ReadLocalPendingFilter& keys) {
        mark_current_read_local_slot(op_id);
        read_local_pending_filter_.merge(keys);
    }

    // Point reads contribute one hash. Both read_local_collect() and
    // read_local_command_touches_hash() use op.hash for every local read
    // except MGET. Insert that hash directly so the pending summary covers
    // exactly the same keys without merging three empty words.
    __attribute__((always_inline)) void mark_current_read_local_hash(uint64_t op_id,
                                                                     uint64_t hash) {
        mark_current_read_local_slot(op_id);
        read_local_pending_filter_.add(hash);
    }

    // False proves that no still-pending local read may touch `hash`; true only means "walk".
    bool read_local_pending_may_touch(uint64_t hash) const {
        return read_local_pending_filter_.may_contain(hash);
    }
    const ReadLocalPendingFilter& read_local_pending_filter() const {
        return read_local_pending_filter_;
    }
    // Legal only with a summary just computed over EVERY currently pending read (the planner's
    // complete walk); it restores exactness after false hits without touching the ordinary path.
    void reset_read_local_pending_filter(const ReadLocalPendingFilter& exact) {
        read_local_pending_filter_ = exact;
    }

    // Only local reads can follow a queued MGET. Completion and transfer to
    // owners take prefixes of this run, so its newest MGET covers all older
    // ones. Keep the id here even on a connection with no write ring.
    void arm_current_local_mget_fence() {
        local_mget_fence_id_ = dispatch_id();
    }

    bool local_mget_fence_pending() {
        if (local_mget_fence_id_ == UINT64_MAX) return false;
        if (read_local_id_active(local_mget_fence_id_, dispatch_id(), flush_id())) return true;
        local_mget_fence_id_ = UINT64_MAX;
        return false;
    }

    [[gnu::always_inline]] bool pending_read_local(uint64_t op_id) const {
        const uint64_t dispatch = dispatch_id();
        const uint64_t flush = flush_id();
        return read_local_id_active(op_id, dispatch, flush) &&
               (read_local_pending_slots_ &
                (uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask))) != 0;
    }

    bool has_pending_read_local() const { return read_local_pending_slots_ != 0; }
    // Lane slots this connection holds right now: local reads published and not yet executed (or
    // demoted). The parser's fair-share admission compares THIS, not in_flight(): a
    // reply still waiting for IoLoop::flush_ready's bounded serving FIFO after the AOF reply fence
    // holds no local-lane slot and must not count against the connection's share.
    uint32_t pending_read_local_count() const {
        return static_cast<uint32_t>(__builtin_popcountll(read_local_pending_slots_));
    }

    // Chunk forms for the fused local drain. One dispatch/flush snapshot serves a whole same-client
    // chunk: flush can only pass Done ops and no lane op is Done before this thread publishes it,
    // while dispatch only grows and every lane op published below it, so a snapshot taken once per
    // chunk classifies each entry exactly as a fresh pair would. The mask clear retires the chunk's
    // completed prefix with one store; the ids of in-flight ops are distinct modulo the window.
    [[gnu::always_inline]] bool pending_read_local(uint64_t op_id, uint64_t dispatch,
                                                   uint64_t flush) const {
        return read_local_id_active(op_id, dispatch, flush) &&
               (read_local_pending_slots_ &
                (uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask))) != 0;
    }
    static uint64_t read_local_slot_bit(uint64_t op_id) {
        return uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask);
    }
    // Retires through the same clear-on-empty rule as the per-op form: when the drained chunk was
    // the whole pending set the summary restarts from zero. Keeping old bits after the set empties
    // would grow the filter across read-heavy batches and send later writes to unnecessary exact
    // walks. Both the per-op and chunk clear paths preserve the empty-set reset.
    void complete_pending_read_local_mask(uint64_t bits) {
        if ((read_local_pending_slots_ & bits) != bits) std::abort();
#if defined(__x86_64__) && defined(__BMI__)
        if constexpr (Capacity == 64) {
            asm volatile("tomo_rlfence_retire %2, %0, %1"
                         : "+r"(bits), "+m"(local_mget_fence_id_)
                         : "r"(read_local_pending_slots_)
                         : "rsi", "cc");
            read_local_pending_slots_ = bits;
            if (!bits) read_local_pending_filter_.clear();
        } else
#endif
        {
            read_local_retire_pending_bit(bits);
            if (bits & read_local_slot_bit(local_mget_fence_id_)) local_mget_fence_id_ = UINT64_MAX;
        }
    }
    // Owner-map emptiness is chunk-stable inside the drain: only this thread's parser and
    // demotion add owner slots and neither runs while a chunk executes.
    bool has_read_local_owner() const { return read_local_owner_slots_ != 0; }
    uint32_t collect_pending_read_local(uint64_t hash, bool hash_only, uint64_t* ids,
                                        uint32_t capacity) const {
        if (!read_local_pending_slots_) return 0;
        const uint64_t flush = flush_id();
        const uint32_t begin = static_cast<uint32_t>(flush) & kMask;
        const uint64_t generation = flush & ~uint64_t{kMask};
        uint64_t high = read_local_pending_slots_ & (UINT64_MAX << begin);
        const uint64_t low_mask = begin ? (uint64_t{1} << begin) - 1 : 0;
        uint64_t low = read_local_pending_slots_ & low_mask;
        uint32_t count = 0;
        // Enumerate set bits in logical ROB order across a possible slot-zero wrap.
        auto append = [&](uint64_t bits, uint64_t base) {
            while (bits) {
                const uint32_t index = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint64_t id = base | index;
                if (hash_only && at(id).hash != hash) continue;
                if (count == capacity) std::abort();
                ids[count++] = id;
            }
        };
        append(high, generation);
        append(low, generation + Capacity);
        return count;
    }

    void complete_pending_read_local(uint64_t op_id) {
        const uint64_t bit = uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask);
        if (!(read_local_pending_slots_ & bit)) std::abort();
        read_local_retire_pending_bit(bit);
        read_local_clear_mget_fence(op_id);
    }

    void publish_pending_read_local_to_owner(uint64_t op_id) {
        const uint64_t bit = uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask);
        if (!(read_local_pending_slots_ & bit) || (read_local_owner_slots_ & bit)) std::abort();
        read_local_retire_pending_bit(bit);
        read_local_owner_slots_ |= bit;
        read_local_clear_mget_fence(op_id);
    }

    // Test only unfinished owner work that is older than `before_id`. Parser callers pass the
    // current dispatch id; EX callers pass the local task's id so a younger demotion cannot fence
    // an older read. The predicate supplies GET/MGET keyset overlap without teaching the ROB how
    // commands encode keys.
    // This predicate-templated walk keeps its shell and body together. Many predicate lambdas
    // instantiate it across parsing and local draining; forcing a separately inlined shell would
    // duplicate code at each site. acquire_read_local and read_local_write_conflicts have different
    // hot empty-state checks and keep their own split shapes.
    template <typename Match>
    bool read_local_owner_conflicts_before(uint64_t before_id, Match&& match) {
        if (!read_local_owner_slots_) return false;
        // Use one dispatch/flush snapshot both to prune the bitmap and to reconstruct wrapped IDs.
        // Use a consistent generation boundary: mixing flush snapshots could interpret a retired
        // low slot as belonging to the next ROB generation. IO/read-local callers serialize this walk.
        const uint64_t dispatch = dispatch_id();
        const uint64_t flush = flush_id();
        read_local_owner_slots_ &= active_slots_mask(dispatch, flush);
        uint64_t active = read_local_owner_slots_;
        if (!active) return false;
        const uint64_t before_distance = before_id - flush;
        if (before_distance > dispatch - flush) std::abort();
        const uint32_t begin = static_cast<uint32_t>(flush) & kMask;
        const uint64_t generation = flush & ~uint64_t{kMask};
        uint64_t high = active & (UINT64_MAX << begin);
        const uint64_t low_mask = begin ? (uint64_t{1} << begin) - 1 : 0;
        uint64_t low = active & low_mask;
        bool conflict = false;
        auto inspect = [&](uint64_t bits, uint64_t base) {
            while (bits) {
                const uint32_t index = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                const uint64_t id = base | index;
                const Op& op = at(id);
                if (op.state.load(std::memory_order_acquire) == OpState::Done) {
                    read_local_owner_slots_ &= ~(uint64_t{1} << index);
                    continue;
                }
                if (id - flush < before_distance && match(op)) conflict = true;
            }
        };
        inspect(high, generation);
        inspect(low, generation + Capacity);
        return conflict;
    }

    // Mark an owner-routed read (or the precise point operation that forced its demotion). Younger
    // reads consult this slot only when their keysets overlap; ROB retirement alone orders replies.
    void extend_current_read_local_owner() {
        read_local_owner_slots_ |= uint64_t{1} << (static_cast<uint32_t>(dispatch_id()) & kMask);
    }

    enum class Write : uint32_t { None, Unarmed, All, Hash, Keyset };

    // Reads over several keys that go to the owners wait for the commands under way that write one of them
    // (own_writes_open, scatter_engine.inc). With local reads publish_current_write already
    // marked the slots that can write before the first read. A read must never join that set.
    bool keeps_write_record() const { return read_local_arm_state_ != kReadLocalUnarmed; }
    void start_write_record() { (void)read_local_arm(); }
    // Without local reads it is a list of its own, from the first such read on. Null: not kept, or no memory.
    OpenWrites* open_writes() const {
        return read_local_arm_state_ == kOpenWrites ? open_writes_ : nullptr;
    }
    OpenWrites* start_open_writes(uint64_t drawn) {
        if (read_local_arm_state_ != kReadLocalUnarmed || read_local_state_) std::abort();
        auto* open = new (std::nothrow) OpenWrites(dispatch_id(), drawn);
        if (!open) return nullptr;
        open_writes_ = open;
        read_local_arm_state_ = kOpenWrites;
        return open;
    }

    // A fresh slot is private until publish(). A failed sidecar allocation
    // uses the same bounded fence as a write before the first local read.
    bool mark_current_write() {
        if (staged_write_ != Write::None) std::abort();
        if (read_local_arm_state_ == kReadLocalUnarmed || !prepare_read_local())
            staged_write_ = Write::Unarmed;
        else
            staged_write_ = Write::All;
        return staged_write_ == Write::All;
    }

    bool refine_current_write_hash(uint64_t hash) {
        if (staged_write_ == Write::Unarmed) return true;
        if (staged_write_ != Write::All) std::abort();
        const unsigned i = dispatch_id() & kMask;
        read_local_state_->writes[i].hash_or_count = hash;
        read_local_state_->write_tags[i] = static_cast<uint16_t>(hash);
        staged_write_ = Write::Hash;
        return true;
    }

    // Hash each argument once for both the pending-read precheck and the
    // index. An allocation failure leaves just this slot all-keys. The caller
    // then demotes all older local reads before posting this operation.
    template <typename HashAt>
    bool refine_current_write_keyset(uint32_t count, HashAt hash_at, bool& filter_miss) {
        if (staged_write_ == Write::Unarmed) return false;
        if (staged_write_ != Write::All || !count) std::abort();
        auto& state = *read_local_state_;
        auto& write = state.writes[dispatch_id() & kMask];
        std::unique_ptr<uint64_t[]> keys(new (std::nothrow) uint64_t[count]);
        if (!keys || !state.reserve(count)) return false;
        const uint64_t bit = read_local_slot_bit(dispatch_id());
        bool check = has_pending_read_local();
        filter_miss = true;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t hash = hash_at(i);
            keys[i] = hash;
            if (check && read_local_pending_may_touch(hash)) {
                filter_miss = false;
                check = false;
            }
            state.insert(hash, bit);
        }
        write.hash_or_count = count;
        write.keys = std::move(keys);
        state.keyset_slots |= bit;
        staged_write_ = Write::Keyset;
        return true;
    }

    const uint64_t* staged_keyset_hashes(uint32_t count) const {
        if (staged_write_ != Write::Keyset) return nullptr;
        const auto& write = read_local_state_->writes[dispatch_id() & kMask];
        return write.hash_or_count == count ? write.keys.get() : nullptr;
    }

    bool staged_keyset_touches(uint64_t hash) const {
        if (staged_write_ != Write::Keyset) std::abort();
        const auto& state = *read_local_state_;
        return state.table[state.locate(hash)].slots & read_local_slot_bit(dispatch_id());
    }

    void cancel_current_write() {
        if (staged_write_ == Write::Keyset)
            read_local_state_->release_keysets(read_local_slot_bit(dispatch_id()));
        staged_write_ = Write::None;
    }

    // Tag equality is only a rejection filter for point slots. Check all
    // keysets together with one hash probe, without reading live Op arguments.
    __attribute__((always_inline)) bool read_local_write_conflicts(uint64_t hash) {
        if (__builtin_expect(read_local_arm_state_ != 0, false) && read_local_arm()) return true;
        const uint64_t live = read_local_write_valid_;
        if (!live) return false;
        if (!read_local_write_wide_ && !read_local_write_tag_may_match(live, hash)) return false;
        return read_local_write_conflicts_pending(hash);
    }

    // Direct ROB callers may also ask during a still-open attempt, before
    // the next acquire cancels it. Never treat this as a published slot.
    template <typename Touches>
    bool read_local_write_conflicts(uint64_t hash, Touches&&) {
        if (staged_write_ == Write::Hash &&
            read_local_state_->writes[dispatch_id() & kMask].hash_or_count == hash)
            return true;
        if (staged_write_ == Write::Keyset && staged_keyset_touches(hash)) return true;
        return staged_write_ == Write::All || staged_write_ == Write::Unarmed ||
               read_local_write_conflicts(hash);
    }

    __attribute__((always_inline)) bool read_local_write_tag_may_match(uint64_t live,
                                                                       uint64_t hash) const {
        const uint16_t* tags = read_local_state_->write_tags;
        const uint16_t tag = static_cast<uint16_t>(hash);
        // Compare sixteen tags per group so the compiler can vectorize equality and the bit-weight
        // OR reduction. Drive groups from live bits, not capacity: ctz selects a nonempty group and
        // clearing its mask skips empty groups. Nine live writes in one group need one comparison
        // group even with a 64-slot ring. Test hits against live_g so stale tags cannot create a
        // false match for an absent descriptor; any true tag match still requires the exact walk.
        uint64_t rest = live;
        do {
            const uint32_t g = static_cast<uint32_t>(__builtin_ctzll(rest)) / kTagLanes;
            const uint32_t shift = g * kTagLanes;
            const uint32_t live_g = static_cast<uint32_t>(rest >> shift) & 0xFFFFu;
            uint32_t hits = 0;
            for (uint32_t i = 0; i < kTagLanes; i++)
                hits |= static_cast<uint32_t>(tags[shift + i] == tag) << i;
            if (hits & live_g) return true;
            rest &= ~(uint64_t{0xFFFF} << shift);
        } while (rest);
        return false;
    }

    [[gnu::noinline]] bool read_local_write_conflicts_pending(uint64_t hash) const {
        const auto& state = *read_local_state_;
        const uint64_t wide = read_local_write_wide_;
        if (wide) {
            if (wide & ~state.keyset_slots) return true;
            if (state.table[state.locate(hash)].slots & wide) return true;
        }
        uint64_t points = read_local_write_valid_ & ~wide;
        if (wide && points && !read_local_write_tag_may_match(points, hash)) return false;
        while (points) {
            const unsigned i = __builtin_ctzll(points);
            if (state.writes[i].hash_or_count == hash) return true;
            points &= points - 1;
        }
        return false;
    }
    // The local lane asks only for a yes or no. When that answer would stop an
    // owner command, it needs every matching slot to check execution and tickets.
    // Only published key sets count. A provisional write can share their table.
    uint64_t read_local_matching_writes(uint64_t hash) const {
        uint64_t hits = read_local_unarmed_slots_;
        if (!read_local_write_valid_) return hits;
        const auto& state = *read_local_state_;
        const uint64_t wide = read_local_write_wide_;
        hits |= wide & ~state.keyset_slots;
        if (wide & state.keyset_slots) hits |= state.table[state.locate(hash)].slots & wide;
        for (uint64_t points = read_local_write_valid_ & ~wide; points; points &= points - 1) {
            const unsigned i = __builtin_ctzll(points);
            if (state.writes[i].hash_or_count == hash) hits |= uint64_t{1} << i;
        }
        return hits;
    }

    bool prepare_read_local() {
        if (read_local_state_) return true;
        ReadLocalRobState* state = new (std::nothrow) ReadLocalRobState;
        if (!state) return false;
        read_local_state_ = state;
        if (read_local_arm_stats_) read_local_arm_stats_->sidecars++;
        return true;
    }

    // Installed by the IO thread that owns this connection (adopt_client) and re-pointed at the
    // migration ownership edge, so every increment below is a plain store by the owning thread.
    void set_read_local_arm_stats(ReadLocalArmStats* stats) { read_local_arm_stats_ = stats; }

    // True while reads on this connection are being demoted by the ARMING TRANSIENT rather than by
    // an explicit key conflict. The parser reads it only on the demote path, to attribute the
    // fallback; it is never consulted by a read that is being served.
    bool read_local_arm_fence_live() const { return read_local_arm_state_ == kReadLocalArmFence; }

    // Test hook: the unarmed/armed/transient state, so the unit test can assert the transition
    // rather than infer it. 1 = unarmed, 2 = armed with pre-arming writes still in flight, 0 =
    // armed and recording.
    uint32_t read_local_arm_state() const { return read_local_arm_state_; }

    // ---- retirement side (the connection IO owner) -------------------------------------------------
    // Retire every completed op from the head, in order, handing each reply to `sink`. Stops at the
    // first op still running — a later op finishing early must wait, which is the whole point.
    // The IO owner (or joined shutdown coordinator) supplies a sink that finishes using each
    // reply before its slot is freed.
    // Done acquire orders reply bytes; the final flush_ release publishes the batch retirement.
    // The sink may release command state/stage output; it must not retain an Op across reuse.
    template <typename Sink>
    uint32_t drain(Sink&& sink) {
        const uint64_t dispatched = dispatch_.load(std::memory_order_acquire);
        const uint64_t d =
            rob_drain_cut.rob == this ? std::min(dispatched, rob_drain_cut.end) : dispatched;
        uint64_t f = flush_.load(std::memory_order_relaxed);
        uint32_t n = 0;
#if TOMO_STRICT_BUILD
        // Consume this thread's strict authorization: every reply it admitted
        // must be classified and inside M when it actually retires here.
        const order::RetireCut cut =
            order::retire_cut.rob == this ? order::retire_cut : order::RetireCut{};
        if (cut.rob) order::retire_cut = {};
#endif
        while (f != d) {
            Op& op = *slot(static_cast<uint32_t>(f) & kMask, false);
            if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
#if TOMO_STRICT_BUILD
            if (f < cut.end) order::assert_retired(op, cut.m);
#endif
            sink(op);  // the acquire above orders the reply bytes
#ifdef TOMO_TXNORDER_DEBUG
            txn_debug_writer_retire(&op);
#endif
            if (op.oversized()) op.shrink();  // bounded retention: bursts do not pin heap
            op.state.store(OpState::Free, std::memory_order_relaxed);
            f++;
            n++;
        }
        // One release store for the whole batch rather than one per op: the producer only needs to
        // learn the final position, and each store would otherwise bounce the line.
        if (n) {
            if (__builtin_expect(read_local_write_valid_ | read_local_unarmed_slots_, false))
                retire_writes(active_slots_mask(f, f - n));
            flush_.store(f, std::memory_order_release);
        }
        return n;
    }

    // Resolve a materialized slot by id. Callers must hold the published task/ROB lifetime;
    // indexing alone does not check generations or prevent a stale handle from seeing reuse.
    // Teardown may inspect every physical slot, including chunks never allocated.
    Op* materialized_at(uint64_t id) {
        const uint32_t idx = static_cast<uint32_t>(id) & kMask;
        Op* chunk = chunks_[idx / kChunkOps];
        return chunk ? &chunk[idx % kChunkOps] : nullptr;
    }
    Op& at(uint64_t id) { return *slot(static_cast<uint32_t>(id) & kMask, false); }
    const Op& at(uint64_t id) const { return const_cast<Rob*>(this)->at(id); }

    // IO owns argv and the chunk directory, even for parked or abandoned
    // frames. The worker's capacity publication is independent of OpState.
    size_t allocated_bytes() const {
        size_t bytes = client_storage::heap(read_local_state_ptr());
        if (const OpenWrites* open = open_writes())
            bytes += client_storage::heap(open) + open->bytes();
        for (const Op* chunk : chunks_) {
            if (!chunk) continue;
            bytes += client_storage::array<Op>(kChunkOps);
            for (unsigned i = 0; i < kChunkOps; ++i) {
                bytes += chunk[i].argument_allocation();
                const size_t cap = chunk[i].reply.cap();
                if (cap > kInlineReply) bytes += client_storage::allocation(cap);
            }
        }
        return bytes;
    }

    // Only the IO owner samples at quiescence. A dispatched slot may still be Free.
    size_t retained_reply_heap_bytes() const {
        if (!quiesced()) return 0;
        size_t bytes = 0;
        for (auto* chunk : chunks_)
            if (chunk)
                for (uint32_t i = 0; i < kChunkOps; ++i)
                    if (chunk[i].state.load(std::memory_order_acquire) == OpState::Free)
                        bytes += chunk[i].reply.cap() > kInlineReply ? chunk[i].reply.cap() : 0;
        return bytes;
    }
    // IO owner, while nothing is under way: a retired slot keeps the heap of its reply for the next command.
    // True if there was any.
    bool release_reply_heaps() {
        if (!quiesced()) return false;
        bool released = false;
        for (auto* chunk : chunks_)
            if (chunk)
                for (uint32_t i = 0; i < kChunkOps; ++i) {
                    Op& op = chunk[i];
                    if (op.state.load(std::memory_order_acquire) != OpState::Free ||
                        op.reply.cap() <= kInlineReply)
                        continue;
                    // Retirement already dropped every argv heap. An unpublished slot can be Free
                    // too, and shrink() must not take its argument storage from the parser.
                    if (op.argument_allocation()) continue;
                    op.shrink();
                    released = true;
                }
        return released;
    }
    ~Rob() {
        for (uint32_t i = 0; i < kChunks; i++) delete[] chunks_[i];
        delete read_local_state_ptr();
        delete open_writes();
    }

private:
    friend struct CoreConcurrencyTest;
    static constexpr uint32_t kChunkOps = 8;
    static constexpr uint32_t kChunks = Capacity / kChunkOps;
    static_assert(Capacity % kChunkOps == 0);

    // acquire and acquire_read_local pass may_grow=true on the parser. Other callers require
    // an already materialized chunk and the publication that made its pointer visible.
    __attribute__((always_inline)) Op* slot(uint32_t idx, bool may_grow) {
        Op*& ch = chunks_[idx / kChunkOps];
        if (may_grow && !ch) [[unlikely]] {
            ch = allocate_chunk();
            if (!ch) return nullptr;
        }
        return &ch[idx % kChunkOps];
    }

    [[gnu::noinline]] static Op* allocate_chunk() {
        // Keep array initialization and its failure path out of each acquisition.
        return new (std::nothrow) Op[kChunkOps];
    }

    static constexpr uint64_t capacity_slots_mask() {
        if constexpr (Capacity == 64)
            return UINT64_MAX;
        else
            return (uint64_t{1} << Capacity) - 1;
    }

    static uint64_t active_slots_mask(uint64_t dispatch, uint64_t flush) {
        const uint32_t count = static_cast<uint32_t>(dispatch - flush);
        if (!count) return 0;
        if (count >= Capacity) return capacity_slots_mask();
        const uint32_t begin = static_cast<uint32_t>(flush) & kMask;
        const uint64_t run = (uint64_t{1} << count) - 1;
        uint64_t mask = run << begin;
        if (begin + count > Capacity) mask |= run >> (Capacity - begin);
        return mask & capacity_slots_mask();
    }

    // The fresh position cannot name any older live descriptor.
    static_assert(ReadLocalRobState::kWriteRingCapacity >= Capacity,
                  "the RYOW write ring must cover the whole ROB window");
    static_assert(ReadLocalRobState::kWriteRingCapacity <= 64, "valid_/wide_ slot bitmap width");
    // The tag sweep's vector width. Sixteen because that is the group size GCC turns into a
    // vpcmpeqw plus a bit-weight OR-reduction; see read_local_write_tag_may_match.
    static constexpr uint32_t kTagLanes = 16;
    static_assert(ReadLocalRobState::kWriteRingCapacity % kTagLanes == 0);

    // A pre-arm write costs one slot bit, no sidecar. Freeze that set on
    // the first read. Later writes get their own descriptors immediately.
    static constexpr uint32_t kReadLocalUnarmed = 1;
    static constexpr uint32_t kReadLocalArmFence = 2;
    static constexpr uint32_t kOpenWrites =
        3;  // no local reads in this server: the sidecar is open_writes_

    [[gnu::noinline]] bool read_local_arm() {
        if (read_local_arm_state_ == kReadLocalUnarmed && read_local_arm_stats_)
            read_local_arm_stats_->arms++;
        read_local_arm_state_ = read_local_unarmed_slots_ ? kReadLocalArmFence : 0;
        return read_local_unarmed_slots_ != 0;
    }

    ReadLocalRobState* read_local_state_ptr() const {
        return read_local_arm_state_ == kOpenWrites ? nullptr : read_local_state_;
    }

    // Slot half shared by both mark_current_read_local forms.
    __attribute__((always_inline)) void mark_current_read_local_slot(uint64_t op_id) {
        const uint64_t bit = uint64_t{1} << (static_cast<uint32_t>(op_id) & kMask);
        if (read_local_owner_slots_ & bit) std::abort();
        read_local_pending_slots_ |= bit;
    }

    void read_local_clear_mget_fence(uint64_t op_id) {
        if (local_mget_fence_id_ == op_id) local_mget_fence_id_ = UINT64_MAX;
    }

    static bool read_local_id_active(uint64_t op_id, uint64_t dispatch, uint64_t flush) {
        return op_id - flush < dispatch - flush;
    }

    // Publish only an actual dispatch. IO-local errors (including rejected
    // scatter grammar and queued MULTI children) already carry Done here.
    [[gnu::noinline]] void publish_current_write(uint64_t id) {
        if (at(id).state.load(std::memory_order_relaxed) == OpState::Done) {
            cancel_current_write();
            return;
        }
        const uint64_t bit = read_local_slot_bit(id);
        if (staged_write_ == Write::Unarmed) {
            read_local_unarmed_slots_ |= bit;
            read_local_arm_state_ = kReadLocalUnarmed;
        } else {
            read_local_write_valid_ |= bit;
            if (staged_write_ != Write::Hash) read_local_write_wide_ |= bit;
            if (read_local_arm_stats_) ++read_local_arm_stats_->write_ring_records;
        }
        staged_write_ = Write::None;
    }

    [[gnu::noinline]] void retire_writes(uint64_t slots) {
        read_local_unarmed_slots_ &= ~slots;
        if (!read_local_unarmed_slots_ && read_local_arm_state_ == kReadLocalArmFence)
            read_local_arm_state_ = 0;
        read_local_write_valid_ &= ~slots;
        if (read_local_write_wide_ & slots) {
            read_local_write_wide_ &= ~slots;
            const uint64_t sets = read_local_state_->keyset_slots & slots;
            if (sets) read_local_state_->release_keysets(sets);
        }
    }
    Op* chunks_[kChunks] = {};
    // Dispatch and retirement frontiers occupy separate cache lines. The current IO owner writes
    // both; read-local metadata fills their respective trailing space as documented below.
    alignas(64) std::atomic<uint64_t> dispatch_{0};
    // Only published descriptors appear in these masks. Wide slots are
    // either keysets or all keys. Staging reuses the old force word.
    uint64_t read_local_write_valid_ = 0;
    uint64_t read_local_write_wide_ = 0;
    Write staged_write_ = Write::None;
    uint32_t read_local_arm_state_ = kReadLocalUnarmed;
    uint64_t read_local_unarmed_slots_ = 0;
    uint64_t local_mget_fence_id_ = UINT64_MAX;
    ReadLocalArmStats* read_local_arm_stats_ = nullptr;
    PlainReadHold plain_hold_;  // the dispatch line's existing eight-byte tail
    alignas(64) std::atomic<uint64_t> flush_{0};
    // Pending local reads and earlier owner routes are independent of writes.
    uint64_t read_local_pending_slots_ = 0;
    uint64_t read_local_owner_slots_ = 0;
    union {
        ReadLocalRobState* read_local_state_ = nullptr;
        OpenWrites* open_writes_;  // kOpenWrites
    };
    // Superset of the pending reads' key hashes (see ReadLocalPendingFilter). It completes flush_'s
    // cache line: the parser that marks/probes it already owns that line for the bitmaps above.
    ReadLocalPendingFilter read_local_pending_filter_;

    // Removing a pending read never shrinks the filter (superset stays valid); an empty pending set
    // is the one point where the summary can be reset for free.
    void read_local_retire_pending_bit(uint64_t bit) {
        read_local_pending_slots_ &= ~bit;
        if (!read_local_pending_slots_) read_local_pending_filter_.clear();
    }
};

// The bitmaps, tagged sidecar pointer and pending-key filter occupy the trailing space in
// flush_'s cache line. Locking the complete ROB keeps future accounting from silently
// growing every client.
static_assert(sizeof(Rob<64>) == 192, "Rob<64> layout changed");

}  // namespace tomo
