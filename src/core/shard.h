// Physical store ownership, bucket routing and migration contracts. Included by
// server.h, thread.h and command/store consumers; there is no fixed inclusion point.
// A shard owns a contiguous sub-range of the 16384 routing buckets, every key hashing
// into it, and one FlatStore. Only its current executor may read or mutate store data
// and indexes outside the read-local protocol. Armed foreign readers probe immutable
// records under table-generation checks and rotation QSBR. The owner applies
// accepted access reports. Foreign reads never retry or permit
// in-place overwrite. Dedicated wake/gauge atomics below have their own cross-thread
// interfaces. With the lane off, deletion frees immediately unless
// the send path holds an explicit borrow.
//
// The keyspace is a flat set of shards, independent of worker count and L3 topology.
// Ownership moves whole stores without copying keys. A domain change does not move
// memory or preserve cache residency: the destination refills its working set.
// home_domain() and migration_cost_bytes() expose that placement cost. Every
// per-owner store binding must move inside the same quiesced ownership transition.
// Migration is a real cost: an LB that prices it at zero will thrash.
#pragma once
#include <atomic>
#include "../base/tomo_assert.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include "../base/topology.h"
#include "../base/exbatch_control.h"
#include "../store/flatstore.h"
#include "../cmd/notify.h"
#include "../cmd/txn_key_table.h"
#include "watch_list.h"

namespace tomo {

class Client;
class Op;
class Server;
struct MultiExecState;
struct TxnClaim;
struct ShardLayoutLock;

// 16,384 buckets. Chosen so changing the shard count reassigns bucket RANGES rather than rehashing
// keys: a key's bucket never changes, only which shard owns that bucket.
inline constexpr uint32_t kNumBuckets = 16384;
inline constexpr uint32_t kBucketMask = kNumBuckets - 1;

// The router takes the LOW bits. FlatStore mixes before indexing so its slot choice stays
// independent of these — see the clustering trap in flatstore.h.
inline uint32_t bucket_of(uint64_t hash) { return static_cast<uint32_t>(hash) & kBucketMask; }

// Owns the store, WATCH registries, optional notification/LB state and owner-local
// statistics. Server owns the Shard allocation; server/Client/Op/sink pointers are
// borrowed. Initialization precedes workers; store data/index, registry and statistics
// mutation belongs to the current executor, with transfers only while owners are quiesced.
// Cross-owner producers call signal_blocking_ready(); data publishers use
// blocking_publish_fence before checking the seq_cst waiter count to avoid a lost wake.
// Read-local consumers use FlatStore's immutable/QSBR interface and publish access
// records for the owner. Published gauges
// are relaxed snapshots; plain private fields require owner access or a quiescence
// fence. Allocation failures follow the delegated store/registry APIs; no generic
// rollback or back-pressure policy is supplied by this wrapper.
class /* TOMO_TOOL_BIND Shard */ Shard {
public:
    Shard() = default;
    ~Shard();
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    void /* TOMO_TOOL_BIND init */ init(Server* server, int32_t id, uint32_t bucket_begin,
                                        uint32_t bucket_end, uint32_t zc_min,
                                        const TypeLimits& type_limits,
                                        const StreamLimits& stream_limits) {
        TOMO_ASSERT(bucket_begin <= bucket_end && bucket_end <= kNumBuckets);
        server_ = server;
        id_ = id;
        bucket_begin_ = bucket_begin;
        bucket_end_ = bucket_end;
        set_zc_min(zc_min);
        type_limits_ = type_limits;
        stream_limits_ = stream_limits;
        store_.bind_expired_counter(&stats_.expired);
        store_.bind_evicted_counter(&stats_.evicted);
        store_.bind_rehash_counter(&stats_.rehashes);
        flat_notify_sink_.context = this;
        flat_notify_sink_.enabled = notify_flat_enabled;
        flat_notify_sink_.emit = notify_flat_emit;
        notify_bind_flat_store(&store_, &flat_notify_sink_);
    }

    // A cross-owner script executes against a private, executor-thread-local workbench. It owns
    // every routing bucket logically, borrows nothing, and deliberately does not join the global
    // notification binding list or bind AOF/MVCC/maxmemory state. Nested notify-aware handlers pass
    // this sink explicitly, so the normal event builder still sees their exact command sequence.
    void init_private(Server* server, int32_t id, const TypeLimits& type_limits,
                      const StreamLimits& stream_limits) {
        server_ = server;
        id_ = id;
        bucket_begin_ = 0;
        bucket_end_ = kNumBuckets;
        zc_min_ = 0;
        type_limits_ = type_limits;
        stream_limits_ = stream_limits;
        store_.bind_expired_counter(&stats_.expired);
        store_.bind_evicted_counter(&stats_.evicted);
        flat_notify_sink_.context = this;
        flat_notify_sink_.enabled = notify_flat_enabled;
        flat_notify_sink_.emit = notify_flat_emit;
    }

    int32_t id() const { return id_; }
    bool owns(uint32_t bucket) const { return bucket >= bucket_begin_ && bucket < bucket_end_; }
    uint32_t bucket_begin() const { return bucket_begin_; }
    uint32_t bucket_end() const { return bucket_end_; }
    uint32_t zc_min() const { return zc_min_; }
    void set_zc_min(uint32_t value) { zc_min_ = value; }
    int64_t now_ms() const { return now_ms_; }
    const TypeLimits& type_limits() const { return type_limits_; }
    void set_type_limits(const TypeLimits& value) { type_limits_ = value; }
    const StreamLimits& stream_limits() const { return stream_limits_; }
    void set_stream_limits(const StreamLimits& value) { stream_limits_ = value; }

    void set_cached_now_ms(int64_t now_ms) {
#if TOMO_STRICT_BUILD
        // STRICT4MK: a task start, poll or maintenance pass is not a change;
        // certificates use per-key marks, so nothing is counted here.
        now_ms = std::max(now_ms, store_.strict_expired_through());
#endif
        now_ms_ = now_ms;
        store_.set_cached_now_ms(now_ms);
    }
#if TOMO_STRICT_BUILD
    // Cleanup that only inspects retained records is not a value change. A
    // collapse changes the visible ticket and goes through the physical
    // exchange, which marks the key.
    void strict_cleanup_now_ms(int64_t now_ms) {
        now_ms_ = std::max(now_ms, store_.strict_expired_through());
        store_.set_cached_now_ms(now_ms_);
    }
#endif
    // Install an OPERATION-WIDE expiry cut for the duration of one fan-out fragment. Unlike
    // set_cached_now_ms it takes the instant as it is: the strict engine's cuts are its own.
    void pin_now_ms(int64_t now_ms) {
        now_ms = CommandClock::enter(now_ms);
        now_ms_ = now_ms;
        store_.set_cached_now_ms(now_ms);
    }
    void set_no_touch(bool value) { store_.set_no_touch(value); }
    // A fixed limit of this shard's own: fixtures without a server.
    bool configure_maxmemory(bool enabled, uint64_t shard_limit, MaxmemoryPolicy policy,
                             uint32_t samples) {
        return store_.configure_maxmemory(enabled, shard_limit, policy, samples);
    }
    // A lease on the server's one budget (store/memory_budget.h).
    bool configure_maxmemory(bool enabled, MemoryBudget& budget, MaxmemoryPolicy policy,
                             uint32_t samples) {
        return store_.configure_maxmemory(enabled, budget, policy, samples);
    }
    void bind_atomic_state(FlatStore::AtomicTicketFn ticket_fn, void* ticket_ctx,
                           std::atomic<uint64_t>* activity, std::atomic<uint64_t>* script_intents) {
        store_.bind_atomic_state(ticket_fn, ticket_ctx, activity, script_intents,
                                 &stats_.atomic_predecessor_reads, &stats_.atomic_chain_max,
                                 &stats_.atomic_promotions, &stats_.atomic_records_freed,
                                 &stats_.atomic_entries, &stats_.atomic_gauge_underflows);
    }
    uint32_t active_expire(uint32_t budget) {
        const uint32_t work = store_.active_expire(budget);
        if (work) publish_active_expire_reap_lag();
        return work;
    }

    // Refreshed from the committed live-config mailbox once per executor pass. A null
    // store sink is the complete off state: no notification allocation or callback is reachable.
    void set_notify_mask(uint32_t mask) {
        notify_mask_ = mask | (notify_mask_ & (kTrackingFlushOwed | kNotifyWantsRoom));
    }
    uint32_t notify_mask() const { return notify_mask_; }
    void note_save_change(uint64_t count = 1) {
        save_changes_.fetch_add(count, std::memory_order_relaxed);
    }
    uint64_t save_changes() const { return save_changes_.load(std::memory_order_relaxed); }
    void set_notify_context(Op* carrier, Op* source, uint64_t order_base) {
        notify_carrier_ = carrier;
        notify_source_ = source;
        if (notify_state_) notify_state_->arg_source = nullptr;
        // The layout-locked slot holds the unscaled child ordinal. Keep
        // extension storage cold and let it travel with the shard.
        if (order_base >= UINT32_MAX) {
            if (!notify_state_) notify_state_ = std::make_unique<NotifyShardState>();
            notify_state_->extended_unit = order_base;
            notify_order_base_ = UINT32_MAX;
        } else {
            notify_order_base_ = static_cast<uint32_t>(order_base);
        }
    }
    Op* notify_carrier() const { return notify_carrier_; }
    Op* notify_source() const { return notify_source_; }
    uint64_t notify_order_base() const {
        return notify_order_base_ == UINT32_MAX ? notify_state_->extended_unit : notify_order_base_;
    }
    uint64_t notify_call(const Op& source) const {
        return notify_state_ && notify_state_->call_source == &source ? notify_state_->call : 0;
    }
    std::unique_ptr<NotifyShardState>& notify_state_slot() { return notify_state_; }
    void bind_notify_pending(bool* pending) {
        want_notify_room(false);  // the last owner had asked for room, this one has not
        notify_pending_ = pending;
    }
    void notify_output_created() {
        if (notify_pending_) *notify_pending_ = true;
    }
    // The owed whole-cache invalidation shares the mask word: noting it cannot fail, and it
    // moves with the shard. No event class or observer uses this bit.
    static constexpr uint32_t kTrackingFlushOwed = 1u << 31;
    void owe_tracking_flush(bool owed) {
        notify_mask_ =
            owed ? notify_mask_ | kTrackingFlushOwed : notify_mask_ & ~kTrackingFlushOwed;
    }
    bool tracking_flush_owed() const { return notify_mask_ & kTrackingFlushOwed; }
    // The delivery of this shard's notices was refused by a full channel. A bit of the same word.
    static constexpr uint32_t kNotifyWantsRoom = 1u << 30;
    void want_notify_room(bool wants) {
        notify_mask_ = wants ? notify_mask_ | kNotifyWantsRoom : notify_mask_ & ~kNotifyWantsRoom;
    }
    bool notify_wants_room() const { return notify_mask_ & kNotifyWantsRoom; }
    bool notify_output_pending() const {
        return tracking_flush_owed() || (notify_state_ && !notify_state_->keyless.empty());
    }
    Server* server() const { return server_; }
    // The blocking registry pointer/map are owner-only; cross-thread INFO/publication
    // uses the waiter count and dirty atomics. A committer reads the seq_cst waiter count
    // after blocking_publish_fence; the registering waiter adds itself then rechecks.
    // These form a Dekker pair: at least one side sees the other, so a newly visible
    // write cannot lose its wake. The no-waiter guard is one load (a mov on x86-64).
    bool has_blocking_waiters() const {
        return blocking_waiters_.load(std::memory_order_seq_cst) != 0;
    }
    uint64_t blocking_waiters() const { return blocking_waiters_.load(std::memory_order_seq_cst); }
    // The fence a cross-owner producer runs between publishing its data (commit ticket / push) and
    // reading has_blocking_waiters(). The owner-local push path needs no fence: the owner that
    // mutated the key is the thread that services its own waiters.
    static void blocking_publish_fence() { std::atomic_thread_fence(std::memory_order_seq_cst); }
    // The blocked clients of this shard may have something to take. Only the owner writes the
    // flag. Another thread raises the shard's count in the server instead
    // (Server::BlockingSignal), after its data is published, and wakes the owner. Nobody
    // resets a count, so no signal is lost to an owner that takes an earlier one.
    // The owner checks blocking_dirty_pending after arm_blocked's seq_cst fence. The seq_cst
    // increment pairs with that check: a signal during a park is seen, or the park is seen by
    // the producer's wake. (Defined after Server.)
    inline void owe_blocked_clients() const;
    inline void set_blocking_dirty();
    inline void signal_blocking_ready() const;
    inline bool take_blocking_dirty();
    inline bool blocking_dirty_pending() const;
    // Owner-local transaction-boundary notes travel with the physical shard in reserved
    // route bytes; registry offsets and the Shard stride remain fixed.
    enum : uint8_t { TxnServeNote = 1, TxnWatchNote = 2, TxnBlindNote = 4 };
    void note_txn_boundary(uint8_t kind) { reserved_route_[0] |= kind; }
    uint8_t txn_boundary_notes() const { return reserved_route_[0]; }
    void clear_txn_boundary_notes(uint8_t kinds = 7) { reserved_route_[0] &= ~kinds; }
    void*& blocking_registry_slot() { return blocking_registry_; }
    // seq_cst addition is the registering waiter's Dekker publication (see has_blocking_waiters).
    // Removal is relaxed: a disappearing waiter does not need a new wake decision.
    void blocking_waiter_added() { blocking_waiters_.fetch_add(1, std::memory_order_seq_cst); }
    void blocking_waiter_removed() { blocking_waiters_.fetch_sub(1, std::memory_order_relaxed); }

    FlatStore& store() { return store_; }
    const FlatStore& store() const { return store_; }

    template <bool kNotify>
    KvObj* store_find(uint64_t hash, Slice key) {
        if constexpr (kNotify) return store_.find_notify(hash, key, &flat_notify_sink_);
        return store_.find(hash, key);
    }
    // Redis attaches keyspace hit/miss accounting to lookupKeyRead*, not to commands. Keeping the
    // distinction at TomoKV's equivalent lookup boundary makes multi-key reads count per key while
    // write lookups remain invisible even when the command returns the old value.
    void note_keyspace_read(const KvObj* object) {
        if (object)
            stats_.hits++;
        else
            stats_.misses++;
    }
    template <bool kNotify>
    KvObj* store_find_read(uint64_t hash, Slice key) {
        KvObj* object = store_find<kNotify>(hash, key);
        note_keyspace_read(object);
        return object;
    }
    KvObj* store_find_read_no_touch(uint64_t hash, Slice key) {
        KvObj* object = store_.find_no_touch(hash, key);
        note_keyspace_read(object);
        return object;
    }
    template <bool kNotify>
    FlatStore::InsertResult store_insert(uint64_t hash, KvObj* object) {
        if constexpr (kNotify) return store_.insert_notify(hash, object, &flat_notify_sink_);
        return store_.insert(hash, object);
    }
    template <bool kNotify>
    bool store_erase(uint64_t hash, Slice key,
                     FlatStore::EraseEvent event = FlatStore::EraseEvent::Del) {
        if constexpr (kNotify) return store_.erase_notify(hash, key, &flat_notify_sink_, event);
        return store_.erase(hash, key);
    }
    template <bool kNotify>
    FlatStore::OverwriteResult store_try_overwrite(uint64_t hash, Slice key, Slice value) {
        if constexpr (kNotify)
            return store_.try_overwrite_notify(hash, key, value, &flat_notify_sink_);
        return store_.try_overwrite(hash, key, value);
    }
    bool word_publish_has_claims() const { return !watch_reservations_.empty(); }
    struct WordPublishClaimGuard {
        bool active;
        bool previous = false;
        explicit WordPublishClaimGuard(bool claimed) : active(claimed) {
            if (active) {
                previous = word_publish_suppressed;
                word_publish_suppressed = true;
            }
        }
        ~WordPublishClaimGuard() {
            if (active) word_publish_suppressed = previous;
        }
    };
    template <bool kNotify>
    FlatStore::TtlResult store_set_expire(uint64_t hash, Slice key, int64_t at) {
        WordPublishClaimGuard guard(word_publish_has_claims());
        if constexpr (kNotify) return store_.set_expire_notify(hash, key, at, &flat_notify_sink_);
        return store_.set_expire(hash, key, at);
    }
    template <bool kNotify>
    FlatStore::TtlResult store_persist(uint64_t hash, Slice key) {
        WordPublishClaimGuard guard(word_publish_has_claims());
        if constexpr (kNotify) return store_.persist_notify(hash, key, &flat_notify_sink_);
        return store_.persist(hash, key);
    }

    // WATCH records belong to this shard's executor and borrow Client pointers protected
    // by the connection's WATCH lifetime/generation (watch_list.h). Registry mutations are
    // owner-only; transfer preserves the registry as part of the whole shard. The connection's
    // IO reserved every record, so linking one needs no memory here.
    using WatchReservation = TxnReservation;
    __attribute__((always_inline)) bool has_watches() const {
        TOMO_EXBATCH_TWIN(legacy, 3);
        return has_watches_;
    legacy:
        return !watchers_.empty() || !watch_reservations_.empty();
    }
    // Register, or give up for good, this shard's part of a list. False: a write or an EXEC on one
    // of the keys is still undecided, and the same call continues later. A removal with `wait`
    // unset does not hold back for that decision.
    bool watch_add(const std::shared_ptr<WatchList>& list);
    bool watch_remove(WatchList& list, bool wait);
    // The same for one key, outside any command (owner fixtures).
    bool watch_add(Slice key, Client* client, uint64_t generation, uint16_t db = 256);
    void watch_database_swap(uint8_t first, uint8_t second);
    bool watch_database_swap(uint8_t first, uint8_t second, uint8_t physical_first,
                             uint8_t physical_second,
                             std::vector<std::pair<Client*, uint64_t>>* deferred = nullptr);
    void watch_remove(Slice key, Client* client, uint64_t generation);
    bool watch_validate_and_reserve(Slice key, Client* client, uint64_t generation,
                                    const void* token, std::atomic<uint64_t>* epoch,
                                    std::atomic<bool>* aborted, std::atomic<uint32_t>* refs,
                                    bool mutates, MultiExecState* unit = nullptr,
                                    bool reserve = true);
    bool watch_write_ready(Slice key, const void* token = nullptr);
    bool watch_group_write_ready(Slice key, const void* token = nullptr);
    bool watch_foreign_writer(Slice key, const void* token);
    bool watch_unit_writes() const;
    bool watch_key_ready(const TxnKeyName& key, const void* token, bool all_units);
    template <bool Fifo>
    bool watch_key_ready_impl(const TxnKeyName& key, const void* token, bool all_units,
                              uint64_t stamp = UINT64_MAX);
    bool watch_fifo_write_ready(Slice key, const void* token);
    bool watch_fifo_all_write_ready(const void* token);
    bool watch_absent_now(std::span<const TxnClaim> keys) const;
    bool watch_place_unit(std::span<const TxnClaim> keys, WatchReservation unit,
                          const struct MultiRetryPromoter* promoter = nullptr, bool packed = false);
    void watch_finish_unit(std::span<const TxnClaim> keys, const void* token,
                           const struct MultiRetryPromoter* promoter = nullptr);
    void watch_promote_unit_waiter(const TxnKeyName& key,
                                   const struct MultiRetryPromoter* promoter);
    bool watch_writer_mark(Slice key, const void* token, bool whole, uint64_t stamp);
    uint64_t watch_writer_stamp(Slice key, const void* token, bool whole = false) const;
    void watch_writer_forget(const void* token);
    void watch_writer_check(Slice key, bool whole, uint64_t stamp);
    bool watch_writer_unmark(Slice key, const void* token, bool whole = false);
    bool watch_txn_write_ready(Slice key, MultiExecState& state);
    bool watch_txn_write_ready(Slice key, MultiExecState& state, uint64_t hash);
    bool watch_write_settled(Slice key, uint64_t hash, const void* token);
    void watch_reserve_write(Slice key, Client* writer, uint64_t writer_generation,
                             const void* token, std::atomic<uint64_t>* epoch,
                             std::atomic<bool>* aborted, std::atomic<uint32_t>* refs);
    void watch_write_committed(Slice key, const void* token = nullptr);
    void watch_physical_delete(Slice key, bool expired);
    bool watch_all_write_ready(const void* token = nullptr);
    bool watch_flush(int physical_db = -1);
    bool watch_reserve_flush(int physical_db, const void* token, std::atomic<uint64_t>* epoch,
                             std::atomic<bool>* aborted, std::atomic<uint32_t>* refs);
    bool watch_finalize_reservation(const TxnKeyName& key);
    bool watch_finalize_queue(const TxnKeyName& key, TxnKeyQueue& queue);
#if TOMO_STRICT_BUILD
    // A unit that has read this key (`whole`: every key here) has taken effect at `ticket`, and is over on
    // this shard. Until the prefix M has come there, a write to the key makes a version (order::UnseenReads),
    // and the next read of its connection finds what the unit has found (Looks). `conn` is 0 if that
    // read waits for the reply of the unit: M is there by then.
    inline void read_until_seen(bool whole, uint64_t hash, uint64_t ticket, uint64_t conn);
#endif
    bool /* TOMO_TOOL_BIND watch_append_reservation */ watch_append_reservation(
        const TxnKeyName& key, const WatchReservation& reservation, TxnWaiter* handle = nullptr);
    void watch_prune_stale(const TxnKeyName& key);
    // The record's namespace is the one its database names now.
    bool watch_active(const WatchRecord& record) const;
    // Every registration of its client's current generation in the `wanted` namespaces, and whether
    // emptying or replacing the namespace changes the key: it is there, or its deadline has passed
    // unnoticed.
    template <class Wanted, class Fn>
    void watch_visit_changed(Wanted&& wanted, Fn&& fn) {
        // As the command at hand sees the keys (the read context of the store): by what is decided, and in a
        // transaction with its own earlier writes. Another undecided change marks the watches itself, when it
        // is decided.
        const WatchRecord* run =
            nullptr;  // records of one key are neighbours, one lookup serves all
        bool present = false;
        watchers_.visit([&](WatchRecord& record) {
            if (!wanted(record.ns)) return;
            if (!run || !record.names(run->slice(), run->hash))
                present = store_.find_and_leave(record.hash, record.slice()) != nullptr;
            run = &record;
            if (watch_current(record))
                fn(record, present || (record.expire_at_ms >= 0 && record.expire_at_ms < now_ms_));
        });
    }
    static bool watch_current(const WatchRecord& record);

    // ---- locality --------------------------------------------------------------------------------
    // The L3 domain this shard's working set is currently resident in — i.e. the domain of the
    // worker that has been executing it. Set on first execution and on migration.
    uint32_t home_domain() const { return home_domain_; }

    // What moving this shard would cost: bytes the new domain must re-pull through the fabric.
    size_t migration_cost_bytes() const { return store_.resident_estimate(); }

    // Published for cross-shard readers (DBSIZE, INFO). Updated once per executed batch that may have
    // changed them (ExLoop::publish_moved) rather than per op: a per-op store to a line that other threads poll is exactly the shared-line write the
    // design avoids everywhere else. Slightly stale by construction, which is correct for a stat.
    [[gnu::noinline]] void publish_size() noexcept;
    // The number of keys alone, for a group of writes that is about to complete: DBSIZE after its
    // reply has to be exact. The other counts follow at the end of the batch.
    void publish_keys() noexcept {
        if (published_size_.load(std::memory_order_relaxed) != store_.size()) publish_size();
    }
    uint32_t published_size() const { return published_size_.load(std::memory_order_relaxed); }
    uint64_t published_dataset_bytes() const {
        return published_dataset_bytes_.load(std::memory_order_relaxed);
    }
    // Queue admission and placement need the whole payload. INFO reads the
    // components separately so it can also report the dataset and overhead.
    uint64_t published_obj_bytes() const {
        const auto& state = store_.embed_fit_stats();
        const auto bytes = published_dataset_bytes() +
                           state.published_cached.load(std::memory_order_relaxed) +
                           state.published_retained.load(std::memory_order_relaxed);
        // Only an armed store has a boot-latched sidecar for foreign reads.
        return store_.read_local_enabled()
                   ? bytes + store_.hash_view_charge(FlatStore::ViewCharge::Physical)
                   : bytes;
    }
    uint32_t published_expires() const {
        return published_expires_.load(std::memory_order_relaxed);
    }
    uint32_t published_active_expire_reap_lag_ms_max() const {
        return published_active_expire_reap_lag_ms_max_.load(std::memory_order_relaxed);
    }
    uint64_t published_evicted() const {
        return published_evicted_.load(std::memory_order_relaxed);
    }

    // Time accounting belongs to the physical worker. Only the independent
    // execution and locality diagnostics below follow the physical shard.
    void note_execution(uint32_t worker_domain) {
        stats_.ops++;
        if (home_domain_ == kNoDomain) {
            home_domain_ = worker_domain;
            return;
        }
        if (worker_domain != home_domain_) stats_.foreign_ops++;
    }

    // Records that ownership moved to a worker in `new_domain`. Residency is now stale.
    void note_migration(uint32_t new_domain) {
        if (new_domain != home_domain_) {
            stats_.migrations++;
            stats_.migrated_bytes += migration_cost_bytes();
            home_domain_ = new_domain;
        }
    }

    // Per-shard counters have one executor writer; no allocation or back-pressure.
    // A per-command counter in shared state would write a shared cache line on the hot path.
    // FlatStore-bound words use owner_increment and owner_load to preserve
    // the external binding API. Capture reads foreign_ops before ops.
    struct Stats {
        OwnerCounter ops{};
        OwnerCounter hits{};
        OwnerCounter misses{};
        uint64_t expired = 0;
        uint64_t evicted = 0;
        // THE actionable locality signal: ops executed by a worker in a different L3 domain than the
        // one holding this shard's working set. A high ratio means placement is wrong, and it is the
        // number a LB controller should act on — not a guess from thread ids or core counts.
        OwnerCounter foreign_ops{};
        OwnerCounter migrations{};
        OwnerCounter migrated_bytes{};
        uint64_t atomic_predecessor_reads = 0;
        uint64_t atomic_chain_max = 0;
        uint64_t atomic_promotions = 0;
        uint64_t atomic_records_freed = 0;
        uint64_t atomic_entries = 0;
        // Counts decrements exceeding the charged version bytes. This is an accounting
        // fault and must stay zero; tests/execfix.py checks it in both atomic modes.
        // The runtime records the fault without aborting the process.
        uint64_t atomic_gauge_underflows = 0;
        // Times a transaction met an OLDER, still-UNDECIDED unit of the SAME connection on this
        // owner -- the window in which those two units' commit tickets can invert AND in which
        // the older unit's installed-but-withdrawable candidate is exposed to the transaction
        // through the store's connection-scoped RYOW overlay. ONE site raises it: ExLoop::execute(),
        // where the transaction FRAGMENT is parked behind such a unit before it installs anything
        // here. It is a real hold, and it is what stops an aborted MSETNX's candidate from being
        // cloned into an acknowledged transaction write (tests/multirace.py). Cold, and on a path
        // that already walks the owner's pending list.
        // It must be able to read zero -- a transaction with no such predecessor never touches it
        // -- so a non-zero reading is proof the window opened rather than proof the test ran.
        // The question "did the park fire EARLY ENOUGH" is a different one and deliberately does
        // NOT share this counter: multi.inc's prepare_write_key() re-asks it at install time and
        // reports violations through INFO atomic_exec_order_late (multi_exec_order_late()), which
        // must read zero. Summing the two would hide a violation inside a number that is non-zero
        // by design, leaving the park's safety argument with no falsifier.
        OwnerCounter atomic_exec_order_holds{};
        // Times watch_finalize_reservation() answered "not ready" because the reservation's epoch
        // was still 0, i.e. a unit was turned into a Retry by an undecided WATCH reservation. It
        // is the ONLY direct evidence that the WATCH-liveness path was entered at all, so
        // tests/watchlive.py asserts it advanced before believing a clean run. Reached only from
        // the reservation registry, which stays empty until the first WATCH: no WATCH, no cost.
        OwnerCounter watch_reservation_waits{};
        // Counts atomic-group reservations added to keys that already carry a foreign
        // undecided reservation. Two such overlaps across two shards can form a wait-for
        // cycle if writers wait on each other. tests/watchlive.py requires this count
        // to advance in armed cases; it can remain zero without WATCH or overlap.
        OwnerCounter watch_reservation_coexist{};
        // Times a transaction's WATCH validation took the serialization in which a foreign
        // atomic-group write to that watched key lands FIRST, and therefore aborted instead of
        // waiting for that group's decision. Counting it keeps the semantic choice visible.
        OwnerCounter watch_reservation_precommit_aborts{};
        // Cold tail, deliberately last: keyspace table rebuilds started by this shard, reported as
        // INFO keyspace_rehashes so a scan-under-resize test can assert the hazard it guards
        // actually fired. Written once per resize and read only by INFO, so it must not push any
        // field the per-op path touches onto a different cache line.
        uint64_t rehashes = 0;
    };
    Stats& stats() { return stats_; }
    const Stats& stats() const { return stats_; }

    double foreign_ratio() const {
        return stats_.ops
                   ? static_cast<double>(stats_.foreign_ops) / static_cast<double>(stats_.ops)
                   : 0.0;
    }

private:
    // Only registry mutations call this, on the shard owner. The bit travels
    // with the Shard across an ownership transfer; there is no per-owner mirror.
    void refresh_has_watches() {
        TOMO_EXBATCH_TWIN(legacy, 30);
        has_watches_ = !watchers_.empty() || !watch_reservations_.empty();
    legacy:;
    }
    void arm_watches() {
        TOMO_EXBATCH_TWIN(legacy, 30);
        has_watches_ = true;
    legacy:;
    }
    void watch_unlink(WatchRecord& record);

    void publish_active_expire_reap_lag() {
        const uint32_t value = store_.active_expire_reap_lag_ms_max();
        if (value > published_active_expire_reap_lag_ms_max_.load(std::memory_order_relaxed))
            published_active_expire_reap_lag_ms_max_.store(value, std::memory_order_relaxed);
    }

    friend struct ShardLayoutLock;
    friend struct TxnLinearOracle;  // test-only frozen registry, TOMO_TXN_ORACLE
    friend struct TxnIndexTest;
    int32_t id_ = -1;
    // Route endpoints fit kNumBuckets (16384) in uint16 values. Their packing keeps
    // the WATCH gate in the hot header; FlatStore and statistics offsets are fixed.
    uint16_t bucket_begin_ = 0;
    uint16_t bucket_end_ = 0;
    bool has_watches_ = false;
    uint8_t reserved_route_[3]{};
    uint32_t zc_min_ = 0;
    int64_t now_ms_ = 0;
    uint32_t home_domain_ = kNoDomain;
    std::atomic<uint32_t> published_size_{0};
    std::atomic<uint64_t> published_dataset_bytes_{0};
    std::atomic<uint32_t> published_expires_{0};
    // Occupies the four-byte alignment gap before published_evicted_.
    std::atomic<uint32_t> published_active_expire_reap_lag_ms_max_{0};
    std::atomic<uint64_t> published_evicted_{0};
    FlatStore store_;
    Stats stats_;
    TypeLimits type_limits_;
    // Keep type limits, the dirty flag and stream budgets in their fixed cold slots;
    // blocking-registry and WATCH-map offsets are part of the layout contract.
    std::atomic<bool> blocking_dirty_{false};
    void* blocking_registry_ = nullptr;
    std::atomic<uint64_t> blocking_waiters_{0};
    StreamLimits stream_limits_;
    WatchIndex watchers_;
    std::byte reserved_watchers_[24]{};  // keeps the offsets below
    // One key can carry several undecided reservations at once -- see WatchReservation::blocking.
    TxnKeyTable watch_reservations_;
    // Notification bindings belong to the cold tail. Moving server_ into the hot
    // header would shift store/statistics fields and their cache-line placement.
    Server* server_ = nullptr;
    FlatNotifySink flat_notify_sink_{};
    uint32_t notify_mask_ = 0;
    uint32_t notify_order_base_ = 0;
    Op* notify_carrier_ = nullptr;
    Op* notify_source_ = nullptr;
    bool* notify_pending_ = nullptr;
    std::unique_ptr<NotifyShardState> notify_state_;
    // Retired bucket arrays and cursor. Preserve the c1 save counter offset.
    uint64_t retired_bucket_census_[4]{};
    // Cold save-policy tail. Only this shard's owner increments it; the designated IO cron owner
    // samples it once per second. Atomicity makes that cross-thread sample data-race-free.
    std::atomic<uint64_t> save_changes_{0};
};

struct ShardLayoutLock {
    static constexpr size_t watch_offset = offsetof(Shard, has_watches_);
    static constexpr size_t watchers_offset = offsetof(Shard, watchers_);
    static constexpr size_t reservations_offset = offsetof(Shard, watch_reservations_);
    static constexpr size_t store_offset = offsetof(Shard, store_);
    static constexpr size_t stats_offset = offsetof(Shard, stats_);
};

// The atomic_torn gate geometry depends on the 1440-byte Shard stride and hot-statistics offset.
static_assert(sizeof(Shard) == 1440);
static_assert(kNumBuckets <= UINT16_MAX);
static_assert(ShardLayoutLock::watch_offset == 8);
static_assert(ShardLayoutLock::watchers_offset == 1216);
static_assert(ShardLayoutLock::reservations_offset == 1272);
static_assert(ShardLayoutLock::store_offset == 56);
static_assert(ShardLayoutLock::stats_offset == 1000);

// Owner-thread RAII guard borrowing a Shard for one fragment. Installs its operation
// expiry cut, then restores the per-pass clock on Complete, Retry or exception exit.
// A zero cut disables the guard; interpreting an unstamped cut as 1970 would hide
// the keyspace. No publication, allocation or waiting occurs; the shard must outlive
// the guard, and no other owner may mutate its clock during the scope.
class PinnedNowMs {
public:
    // Keep the saved clock and the armed bit in the fragment. Even an equal
    // nonzero cut must restore the clock if nested execution changed it.
    [[gnu::always_inline]] PinnedNowMs(Shard& shard, int64_t cut_ms)
        : shard_(shard), saved_(shard.now_ms()), armed_(cut_ms != 0) {
        if (__builtin_expect(armed_, true)) shard_.pin_now_ms(cut_ms);
    }
    [[gnu::always_inline]] ~PinnedNowMs() {
        if (__builtin_expect(armed_, true)) shard_.pin_now_ms(saved_);
    }
    PinnedNowMs(const PinnedNowMs&) = delete;
    PinnedNowMs& operator=(const PinnedNowMs&) = delete;

private:
    Shard& shard_;
    const int64_t saved_;
    const bool armed_;
};

// Owns the authoritative atomic bucket map and one serialized transfer descriptor.
// Each packed word contains an immutable physical Shard id and its mutable executor
// owner; keys and tables stay put. Boot builds the map before worker access.
// Transfer callers must quiesce both executors and install destination bookkeeping
// before commit_transfer release-publishes the ownership edge and then bucket routes.
// An acquire reader may see the current or preceding owner; ExLoop forwards stale
// routes before store access. Ordinary readers do not consult the descriptor.
// begin_transfer returns false on invalid geometry, mismatched ownership or contention;
// commit/finish abort on an invalid phase. No allocation, retry or wait is performed.
class Router {
public:
    static constexpr uint32_t kNoOwner = UINT16_MAX;

    enum class TransferPhase : uint8_t { Idle = 0, Preparing = 1, Committed = 2 };

    // ceil(sid * buckets / shards) is the inverse of floor(bucket * shards / buckets).
    // Sharing the boundary with Shard::init keeps migration and LB signal ranges exact.
    static constexpr uint32_t uniform_begin(uint32_t sid, uint32_t nshards) {
        return (sid * kNumBuckets + nshards - 1) / nshards;
    }

    void build_uniform(int32_t nshards) {
        nshards_ = nshards;
        for (uint32_t b = 0; b < kNumBuckets; b++) {
            const int32_t s = static_cast<int32_t>(b * nshards / kNumBuckets);
            owner_[b].store(pack(s, kNoOwner), std::memory_order_relaxed);
        }
    }

    int32_t shard_of(uint64_t hash) const {
        return unpack_shard(owner_[bucket_of(hash)].load(std::memory_order_relaxed));
    }
    int32_t shard_of_bucket(uint32_t bucket) const {
        return bucket < kNumBuckets ? unpack_shard(owner_[bucket].load(std::memory_order_acquire))
                                    : -1;
    }

    uint32_t owner_of(uint64_t hash) const { return owner_of_bucket(bucket_of(hash)); }
    uint32_t owner_of_bucket(uint32_t bucket) const {
        // owner_[] is one atomic packed owner+shard word, so this load cannot tear.  PREPARING does
        // not modify it; after commit, observing the previous owner is a safe stale route.
        return unpack_owner(owner_[bucket].load(std::memory_order_acquire));
    }

    // Boot-only population. Runtime ownership changes must use begin/commit/finish_transfer so
    // destination entries cannot become visible before the ownership edge.
    void set_initial_owner(uint32_t begin, uint32_t end, uint32_t thread_id) {
        if (begin >= end || end > kNumBuckets || thread_id >= kNoOwner) std::abort();
        if (phase_.load(std::memory_order_relaxed) != TransferPhase::Idle) std::abort();
        for (uint32_t bucket = begin; bucket < end; bucket++) {
            const uint32_t entry = owner_[bucket].load(std::memory_order_relaxed);
            owner_[bucket].store(pack(unpack_shard(entry), thread_id), std::memory_order_relaxed);
        }
    }

    // Both EX loops must be at migration safe points before this call.  The source remains the
    // owner after a successful begin; commit_transfer() performs the one ownership handoff.
    bool begin_transfer(uint32_t begin, uint32_t end, uint32_t source, uint32_t destination) {
        if (begin >= end || end > kNumBuckets || source == destination || source >= kNoOwner ||
            destination >= kNoOwner)
            return false;
        if (transfer_writer_.test_and_set(std::memory_order_acquire)) return false;
        if (phase_.load(std::memory_order_acquire) != TransferPhase::Idle) {
            transfer_writer_.clear(std::memory_order_release);
            return false;
        }
        for (uint32_t bucket = begin; bucket < end; bucket++) {
            if (unpack_owner(owner_[bucket].load(std::memory_order_acquire)) != source) {
                transfer_writer_.clear(std::memory_order_release);
                return false;
            }
        }

        transfer_begin_.store(begin, std::memory_order_relaxed);
        transfer_end_.store(end, std::memory_order_relaxed);
        transfer_source_.store(source, std::memory_order_relaxed);
        transfer_destination_.store(destination, std::memory_order_relaxed);
        phase_.store(TransferPhase::Preparing, std::memory_order_release);

        return true;
    }

    void commit_transfer() {
        if (phase_.load(std::memory_order_acquire) != TransferPhase::Preparing) std::abort();
        const uint32_t begin = transfer_begin_.load(std::memory_order_relaxed);
        const uint32_t end = transfer_end_.load(std::memory_order_relaxed);
        const uint32_t destination = transfer_destination_.load(std::memory_order_relaxed);

        // This is the single logical ownership edge.  Both executors are quiesced, and the
        // destination's bookkeeping is already installed, so old entries are now safe stale
        // routes.  Publish each destination entry only after the destination is valid.
        phase_.store(TransferPhase::Committed, std::memory_order_release);
        for (uint32_t bucket = begin; bucket < end; bucket++) {
            const uint32_t entry = owner_[bucket].load(std::memory_order_relaxed);
            owner_[bucket].store(pack(unpack_shard(entry), destination), std::memory_order_release);
        }
    }

    void finish_transfer() {
        if (phase_.load(std::memory_order_acquire) != TransferPhase::Committed) std::abort();
        phase_.store(TransferPhase::Idle, std::memory_order_release);
        transfer_writer_.clear(std::memory_order_release);
    }

    // A prepared transfer whose claim was lost. No route has changed.
    void cancel_transfer() {
        if (phase_.load(std::memory_order_acquire) != TransferPhase::Preparing) std::abort();
        phase_.store(TransferPhase::Idle, std::memory_order_release);
        transfer_writer_.clear(std::memory_order_release);
    }

    TransferPhase transfer_phase() const { return phase_.load(std::memory_order_acquire); }
    int32_t nshards() const { return nshards_; }

private:
    static uint32_t pack(int32_t shard, uint32_t owner) {
        return (owner << 16) | static_cast<uint32_t>(shard);
    }
    static int32_t unpack_shard(uint32_t entry) { return static_cast<int32_t>(entry & UINT16_MAX); }
    static uint32_t unpack_owner(uint32_t entry) { return entry >> 16; }

    int32_t nshards_ = 0;
    std::atomic<uint32_t> owner_[kNumBuckets] = {};
    std::atomic<TransferPhase> phase_{TransferPhase::Idle};
    std::atomic<uint32_t> transfer_begin_{0};
    std::atomic<uint32_t> transfer_end_{0};
    std::atomic<uint32_t> transfer_source_{kNoOwner};
    std::atomic<uint32_t> transfer_destination_{kNoOwner};
    std::atomic_flag transfer_writer_ = ATOMIC_FLAG_INIT;
};

}  // namespace tomo
