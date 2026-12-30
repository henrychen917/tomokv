// Consumer-owned slot arena partitioned into private SPSC rings, used by ThreadCtx in thread.h.
// Each physical producer writes one contiguous power-of-two block; blocks never share cache lines.
// Release/acquire tail and head frontiers protect slot publication/reuse. The retired frontier
// separately tracks callback completion. Repartition checks are deliberately absent from every
// push/pop path: base/mask/capacity are read without synchronization or generation checks.
// The fused boot geometry is immutable across ownership transfers.
#pragma once
#include "../base/wide_counter.h"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>
#include "exqueue.h"

namespace tomo {

// Queue alignment uses the canonical cache-line size.
inline constexpr size_t kMaskedQueueCacheLine = tomo::kCacheLine;
static_assert(kMaskedQueueCacheLine == tomo::kCacheLine);

// Cold read-side aggregate.  Each underlying counter has exactly one writer: the arena consumer
// records observed lane depth, and the lane's sole producer records refusals and their arena sample.
struct MaskedQueueDiagnostics {
    uint32_t lane_high_water = 0;
    uint64_t lane_full_events = 0;
    WideCount arena_occupancy_at_lane_full_sum = 0;
    WideCount arena_capacity_at_lane_full_sum = 0;

    double arena_occupancy_at_lane_full() const {
        return arena_capacity_at_lane_full_sum
                   ? static_cast<double>(arena_occupancy_at_lane_full_sum) /
                         static_cast<double>(arena_capacity_at_lane_full_sum)
                   : 0.0;
    }
};

// Contract: the consumer owns the allocation and all consumer lines; each producer exclusively
// owns one producer line. Init/growth/remask require external exclusion of queue users and no
// outstanding reservations. Destruction requires all users stopped. Slot contents publish with
// release tail/acquire tail and become reusable with release head/acquire head; retire marks
// callback completion separately. Full lanes refuse without publication; reservations hold
// capacity until consumed/cancelled. Invalid layouts or allocation failures return false; misuse
// of reservation accounting aborts. Callbacks must not throw after externally visible effects.
template <typename T, uint32_t MaxProducers>
class MaskedSpscArray {
    static_assert(std::is_nothrow_default_constructible_v<T>);
    static_assert(std::is_nothrow_destructible_v<T>);
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(kMaskedQueueCacheLine % sizeof(T) == 0,
                  "slot size must tile a cache line so producer blocks cannot share one");

    // Consumer-written frontiers/cache and diagnostics. base/mask/capacity are installed only
    // while quiesced; producers acquire head before reusing slots. The consumer's own
    // quiescence checks (owner_quiesced before its ExDrain ACK, remask_quiesced) acquire
    // retired against each producer's tail.
    struct alignas(kMaskedQueueCacheLine) ConsumerLine {
        std::atomic<uint32_t> head{0};
        std::atomic<uint32_t> retired{0};
        uint32_t tail_cached = 0;
        uint32_t base = 0;
        uint32_t mask = 0;
        uint32_t capacity = 0;
        std::atomic<uint32_t> lane_high_water{0};
    };

    // Sole-producer frontiers, reservation ceiling and counters. Consumers acquire tail before
    // reading slots. Layout fields are immutable during a tenure; diagnostics are approximate.
    struct alignas(kMaskedQueueCacheLine) ProducerLine {
        std::atomic<uint32_t> tail{0};
        uint32_t head_cached = 0;
        uint32_t base = 0;
        uint32_t mask = 0;
        uint32_t capacity = 0;
        // Reservations lower this producer-private ceiling; publication/cancellation restores it.
        uint32_t available_capacity = 0;

        // A 32-bit arena times a 64-bit refusal count needs at most
        // 96 bits for either sum. Only a failed push samples the arena.
        // Both extensions fit in the existing producer line.
        std::atomic<uint64_t> lane_full_events{0};
        std::atomic<uint64_t> arena_occupancy_at_lane_full_sum{0};
        std::atomic<uint64_t> arena_capacity_at_lane_full_sum{0};
        std::atomic<uint32_t> occupied_high{0}, capacity_high{0};
        std::atomic<bool> sampling{false};
    };

    // Owns two isolated metadata lines for one SPSC pair; slot storage belongs to the arena.
    struct Lane {
        ConsumerLine consumer;
        ProducerLine producer;
    };

    static_assert(sizeof(ConsumerLine) == kMaskedQueueCacheLine);
    static_assert(sizeof(ProducerLine) == kMaskedQueueCacheLine);
    static_assert(sizeof(Lane) == 2 * kMaskedQueueCacheLine);

public:
    MaskedSpscArray() = default;
    ~MaskedSpscArray() { release_slots(); }
    MaskedSpscArray(const MaskedSpscArray&) = delete;
    MaskedSpscArray& operator=(const MaskedSpscArray&) = delete;

    // Called by the physical consumer after pinning. Slot pages remain untouched until a
    // producer publishes work; NUMA placement now follows that first producer write.
    bool init_local(uint32_t producers, uint32_t slots_per_thread, const std::vector<uint32_t>& io,
                    const std::vector<uint32_t>& ex) {
        if (slots_ || !producers || producers > MaxProducers ||
            !std::has_single_bit(slots_per_thread))
            return false;
        producers_ = producers;
        const uint64_t wanted = static_cast<uint64_t>(producers) * slots_per_thread;
        if (wanted > UINT32_MAX) return false;
        if (!allocate_slots(static_cast<uint32_t>(wanted))) return false;
        if (remask_quiesced(io, ex)) return true;
        release_slots();
        producers_ = 0;
        return false;
    }

    template <uint32_t Slots>
    bool init_local_fused(uint32_t producers) {
        return init_local_fused(producers, Slots);
    }

    // One physical producer, one immutable ring, even for self posts. The
    // stride may contain trailing cache-line padding that is never spendable.
    bool init_local_fused(uint32_t producers, uint32_t slots) {
        if (slots_ || !producers || producers > MaxProducers || !std::has_single_bit(slots) ||
            slots > UINT32_MAX / 2)
            return false;
        constexpr uint32_t line = kMaskedQueueCacheLine / sizeof(T);
        const uint32_t stride = slots < line ? line : slots;
        const uint64_t wanted = uint64_t(producers) * stride;
        if (wanted > UINT32_MAX || wanted > SIZE_MAX / sizeof(T) ||
            !allocate_slots(static_cast<uint32_t>(wanted)))
            return false;
        producers_ = producers;
        install_uniform(slots, stride);
        return true;
    }

private:
    void install_uniform(uint32_t slots, uint32_t stride) {
        uint32_t cursor = 0;
        for (uint32_t p = 0; p < producers_; p++) {
            ConsumerLine& c = lanes_[p].consumer;
            ProducerLine& q = lanes_[p].producer;
            c.head.store(0, std::memory_order_relaxed);
            c.retired.store(0, std::memory_order_relaxed);
            c.tail_cached = 0;
            c.base = cursor;
            c.mask = slots - 1;
            c.capacity = slots;
            q.tail.store(0, std::memory_order_relaxed);
            q.head_cached = 0;
            q.base = cursor;
            q.mask = slots - 1;
            q.capacity = slots;
            q.available_capacity = slots;
            cursor += stride;
        }
    }

public:
    // Cold growth hook.  No caller may use it outside the same parked/quiesced discipline as
    // remask_quiesced(); push() checks lane capacity but never grows or allocates storage.
    bool grow_quiesced(uint32_t wanted, const std::vector<uint32_t>& io,
                       const std::vector<uint32_t>& ex) {
        if (wanted <= total_slots_ || !all_quiesced()) return false;
        T* replacement = allocate(wanted);
        if (!replacement) return false;
        T* old = slots_;
        const uint32_t old_count = total_slots_;
        slots_ = replacement;
        total_slots_ = wanted;
        if (!remask_quiesced(io, ex)) {
            destroy(replacement, wanted);
            slots_ = old;
            total_slots_ = old_count;
            return false;
        }
        destroy(old, old_count);
        return true;
    }

    // Legacy cold fixtures exercise quiescent growth. Roles never allocate
    // separate banks or change a producer's share of this allocation.
    bool remask_quiesced(const std::vector<uint32_t>& io, const std::vector<uint32_t>& ex) {
        if (!slots_ || !producers_ || io.size() + ex.size() != producers_ || !all_quiesced())
            return false;
        bool assigned[MaxProducers]{};
        for (const auto* ids : {&io, &ex})
            for (auto p : *ids) {
                if (p >= producers_ || assigned[p]) return false;
                assigned[p] = true;
            }
        for (uint32_t p = 0; p < producers_; ++p)
            if (lanes_[p].producer.available_capacity != lanes_[p].producer.capacity) return false;
        const uint32_t slots = std::bit_floor(total_slots_ / producers_);
        if (slots < kMaskedQueueCacheLine / sizeof(T) || slots > UINT32_MAX / 2) return false;
        install_uniform(slots, slots);
        return true;
    }

    // Producer side.  This is ExQueue::push with only the slot address changed to base+(tail&mask).
    bool push(uint32_t producer, T value) {
        ProducerLine& p = lanes_[producer].producer;
        ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        const uint32_t next = tail + 1;
        // Producer reservations are capacity credits, not pre-published holes. reserve() removes
        // those credits from available_capacity, so ordinary pushes cannot spend them.
        if (next - p.head_cached > p.available_capacity) {
            p.head_cached = c.head.load(std::memory_order_acquire);
            if (next - p.head_cached > p.available_capacity) {
                note_lane_full(p);
                return false;
            }
        }
        slots_[p.base + (tail & p.mask)] = value;
        p.tail.store(next, std::memory_order_release);
        return true;
    }

    template <typename Prepare>
    bool push_prepared(uint32_t producer, T value, Prepare&& prepare) {
        ProducerLine& p = lanes_[producer].producer;
        ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        const uint32_t next = tail + 1;
        if (next - p.head_cached > p.available_capacity) {
            p.head_cached = c.head.load(std::memory_order_acquire);
            if (next - p.head_cached > p.available_capacity) {
                note_lane_full(p);
                return false;
            }
        }
        prepare(value);
        slots_[p.base + (tail & p.mask)] = value;
        p.tail.store(next, std::memory_order_release);
        return true;
    }

    bool push_batch(uint32_t producer, const T* values, uint32_t count) {
        if (!count) return true;
        ProducerLine& p = lanes_[producer].producer;
        ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        if (count > p.available_capacity) return false;
        const uint32_t next = tail + count;
        if (next - p.head_cached > p.available_capacity) {
            p.head_cached = c.head.load(std::memory_order_acquire);
            if (next - p.head_cached > p.available_capacity) {
                note_lane_full(p);
                return false;
            }
        }
        for (uint32_t i = 0; i < count; i++) slots_[p.base + ((tail + i) & p.mask)] = values[i];
        p.tail.store(next, std::memory_order_release);
        return true;
    }

    template <typename Prepare>
    bool push_batch_prepared(uint32_t producer, const T* values, uint32_t count,
                             Prepare&& prepare) {
        if (!count) return true;
        ProducerLine& p = lanes_[producer].producer;
        ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        if (count > p.available_capacity) return false;
        const uint32_t next = tail + count;
        if (next - p.head_cached > p.available_capacity) {
            p.head_cached = c.head.load(std::memory_order_acquire);
            if (next - p.head_cached > p.available_capacity) {
                note_lane_full(p);
                return false;
            }
        }
        for (uint32_t i = 0; i < count; i++) {
            T value = values[i];
            prepare(value);
            slots_[p.base + ((tail + i) & p.mask)] = value;
        }
        p.tail.store(next, std::memory_order_release);
        return true;
    }

    // The two names describe the same physical SPSC lane. Private callers
    // must also observe in-call reservations made by earlier local reads.
    template <uint32_t>
    bool push_fused_private(uint32_t producer, T value) {
        return push(producer, value);
    }

    template <uint32_t, typename Prepare>
    bool push_fused_private_prepared(uint32_t producer, T value, Prepare&& prepare) {
        return push_prepared(producer, value, static_cast<Prepare&&>(prepare));
    }
    template <uint32_t>
    bool push_fused_private_batch(uint32_t producer, const T* values, uint32_t count) {
        return push_batch(producer, values, count);
    }
    template <uint32_t, typename Prepare>
    bool push_fused_private_batch_prepared(uint32_t producer, const T* values, uint32_t count,
                                           Prepare&& prepare) {
        return push_batch_prepared(producer, values, count, static_cast<Prepare&&>(prepare));
    }
    template <uint32_t>
    uint32_t fused_private_free_slots(uint32_t producer) const {
        return producer_free_slots(producer);
    }

    uint32_t capacity(uint32_t producer) const { return lanes_[producer].consumer.capacity; }

    uint32_t producer_free_slots(uint32_t producer) const {
        const ProducerLine& p = lanes_[producer].producer;
        const ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        const uint32_t head = c.head.load(std::memory_order_acquire);
        const auto outstanding = tail - head;
        return outstanding < p.available_capacity ? p.available_capacity - outstanding : 0;
    }

    // An uninterrupted producer can fill a private prefix in place. No other
    // producer operation (including a reservation) may intervene before
    // publish. The acquired head only advances, so the budget covers both
    // existing reservations and the IO's older demand throughout the run.
    // The consumer writes its position all the time. It is asked for only
    // when the room known so far is less than the run may need.
    struct FreshRun {
        ProducerLine* line;
        T* slots;
        uint32_t tail, remaining;
        // Built in place: a copy from the stack would be one wide load behind several stores, with
        // the wait that one_store.h describes.
        template <class... Args>
        bool append(Args&&... args) {
            if (!remaining) return false;
            std::construct_at(&slots[tail++ & line->mask], std::forward<Args>(args)...);
            --remaining;
            return true;
        }
        void publish() { line->tail.store(tail, std::memory_order_release); }
    };
    FreshRun fresh_run(uint32_t producer, uint32_t floor, uint32_t wanted) {
        auto& lane = lanes_[producer];
        auto& p = lane.producer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        const auto room = [&] {
            const uint32_t used = tail - p.head_cached;
            const uint32_t free = used < p.available_capacity ? p.available_capacity - used : 0;
            return free > floor ? free - floor : 0;
        };
        uint32_t known = room();
        if (known < wanted) {
            p.head_cached = lane.consumer.head.load(std::memory_order_acquire);
            known = room();
        }
        return {&p, slots_ + p.base, tail, known};
    }

    // Reserve capacity without publishing a tail or manufacturing an unreadable hole. Ordinary
    // pushes remain legal and account for reserved above; push_reserved() later publishes at the
    // then-current tail and cannot fail. All methods are called by the lane's sole producer.
    // A fresh point must leave the older waiters' floor in addition to
    // outstanding reservations. One acquired head suffices for both tests:
    // only this producer can consume space and the consumer only adds it.
    [[gnu::always_inline]] bool reserve_fresh(uint32_t producer, uint32_t floor) {
        auto& lane = lanes_[producer];
        auto& p = lane.producer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        const auto full = [&] {
            const uint32_t outstanding = tail - p.head_cached;
            return outstanding >= p.available_capacity ||
                   p.available_capacity - outstanding <= floor;
        };
        if (full()) {
            p.head_cached = lane.consumer.head.load(std::memory_order_acquire);
            if (full()) return false;
        }
        --p.available_capacity;
        return true;
    }

    bool reserve(uint32_t producer, uint32_t count) {
        if (!count) return true;
        ProducerLine& p = lanes_[producer].producer;
        ConsumerLine& c = lanes_[producer].consumer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        p.head_cached = c.head.load(std::memory_order_acquire);
        if (count > p.available_capacity || tail - p.head_cached > p.available_capacity - count)
            return false;
        p.available_capacity -= count;
        return true;
    }

    void cancel_reservation(uint32_t producer, uint32_t count) {
        ProducerLine& p = lanes_[producer].producer;
        if (count > p.capacity - p.available_capacity) std::abort();
        p.available_capacity += count;
    }

    void push_reserved(uint32_t producer, T value) {
        ProducerLine& p = lanes_[producer].producer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        if (p.available_capacity >= p.capacity || tail - p.head_cached >= p.capacity) std::abort();
        slots_[p.base + (tail & p.mask)] = value;
        p.tail.store(tail + 1, std::memory_order_release);
        p.available_capacity++;
    }

    template <typename Prepare>
    void push_reserved_prepared(uint32_t producer, T value, Prepare&& prepare) {
        ProducerLine& p = lanes_[producer].producer;
        const uint32_t tail = p.tail.load(std::memory_order_relaxed);
        if (p.available_capacity >= p.capacity || tail - p.head_cached >= p.capacity) std::abort();
        prepare(value);
        slots_[p.base + (tail & p.mask)] = value;
        p.tail.store(tail + 1, std::memory_order_release);
        p.available_capacity++;
    }

    // Consumer side.  Per-producer head/tail caches are the scan points used by both the summary
    // bitmap drain and the mask-independent full sweep.
    template <uint32_t>
    bool pop_fused_private_unretired(uint32_t producer, T& out) {
        return pop_unretired(producer, out);
    }

    bool pop_unretired(uint32_t producer, T& out) {
        ConsumerLine& c = lanes_[producer].consumer;
        ProducerLine& p = lanes_[producer].producer;
        const uint32_t head = c.head.load(std::memory_order_relaxed);
        if (head == c.tail_cached) {
            c.tail_cached = p.tail.load(std::memory_order_acquire);
            if (head == c.tail_cached) return false;
            const uint32_t observed_depth = c.tail_cached - head;
            if (observed_depth > c.lane_high_water.load(std::memory_order_relaxed))
                c.lane_high_water.store(observed_depth, std::memory_order_relaxed);
        }
        out = slots_[c.base + (head & c.mask)];
        c.head.store(head + 1, std::memory_order_release);
        return true;
    }

    bool pop(uint32_t producer, T& out) { return pop_unretired(producer, out); }

    // Consumer only, for a task whose publication the caller has seen (a captured depth). The line
    // of the producer's tail, which the producer writes with every post, stays untouched.
    const T& peek(uint32_t producer, uint32_t ahead) const {
        const ConsumerLine& c = lanes_[producer].consumer;
        return slots_[c.base + ((c.head.load(std::memory_order_relaxed) + ahead) & c.mask)];
    }

    // Consumer only. The producer cannot reuse this slot until pop releases
    // head. The caller must finish inspecting it before that pop or a remask.
    const T* front(uint32_t producer) const {
        const auto& lane = lanes_[producer];
        const auto& c = lane.consumer;
        const uint32_t head = c.head.load(std::memory_order_relaxed);
        if (head == lane.producer.tail.load(std::memory_order_acquire)) return nullptr;
        return &slots_[c.base + (head & c.mask)];
    }

    void retire(uint32_t producer) {
        ConsumerLine& c = lanes_[producer].consumer;
        c.retired.store(c.retired.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    void retire_n(uint32_t producer, uint32_t count) {
        if (!count) return;
        ConsumerLine& c = lanes_[producer].consumer;
        c.retired.store(c.retired.load(std::memory_order_relaxed) + count,
                        std::memory_order_release);
    }
    bool quiesced(uint32_t producer) const {
        const ConsumerLine& c = lanes_[producer].consumer;
        const ProducerLine& p = lanes_[producer].producer;
        return c.retired.load(std::memory_order_acquire) == p.tail.load(std::memory_order_acquire);
    }
    // A finite prefix of one lane, as in ExQueue.
    uint32_t posted(uint32_t producer) const {
        return lanes_[producer].producer.tail.load(std::memory_order_acquire);
    }
    bool finished(uint32_t producer, uint32_t position) const { return !left(producer, position); }
    uint32_t left(uint32_t producer, uint32_t position) const {
        const auto ahead = static_cast<int32_t>(
            position - lanes_[producer].consumer.retired.load(std::memory_order_acquire));
        return ahead > 0 ? ahead : 0;
    }
    bool all_quiesced() const {
        for (uint32_t p = 0; p < producers_; p++)
            if (!quiesced(p)) return false;
        return true;
    }
    // The consumer can read the entries up to this depth (peek): the load of the tail is the one that
    // the producer's publication is paired with. On x86 it is an ordinary load.
    uint32_t depth(uint32_t producer) const {
        const ConsumerLine& c = lanes_[producer].consumer;
        const ProducerLine& p = lanes_[producer].producer;
        return p.tail.load(std::memory_order_acquire) - c.head.load(std::memory_order_relaxed);
    }

    // Consumer-only: the 100us full-lane sweep records its sampled depth as a high-water mark.
    // Producers do not load this diagnostic on successful pushes.
    uint32_t sample_depth(uint32_t producer) {
        ConsumerLine& c = lanes_[producer].consumer;
        const ProducerLine& p = lanes_[producer].producer;
        const uint32_t depth =
            p.tail.load(std::memory_order_relaxed) - c.head.load(std::memory_order_relaxed);
        if (depth > c.lane_high_water.load(std::memory_order_relaxed))
            c.lane_high_water.store(depth, std::memory_order_relaxed);
        return depth;
    }

    template <typename Extract>
    uint64_t newest_nonzero(uint32_t producer, Extract&& extract) const {
        const ConsumerLine& c = lanes_[producer].consumer;
        const ProducerLine& p = lanes_[producer].producer;
        const uint32_t head = c.head.load(std::memory_order_relaxed);
        uint32_t tail = p.tail.load(std::memory_order_acquire);
        while (tail != head) {
            const uint64_t value = extract(slots_[c.base + ((--tail) & c.mask)]);
            if (value) return value;
        }
        return 0;
    }

    uint32_t total_slots() const { return total_slots_; }

    size_t reserved_bytes() const { return mapping_bytes(size_t(total_slots_) * sizeof(T)); }
    size_t touched_bytes() const { return mapping_resident_bytes(slots_, reserved_bytes()); }
    const void* storage_address() const { return slots_; }  // cold residency inspection

    MaskedQueueDiagnostics diagnostics() const {
        MaskedQueueDiagnostics out;
        for (uint32_t p = 0; p < producers_; p++) {
            const ConsumerLine& consumer = lanes_[p].consumer;
            const ProducerLine& line = lanes_[p].producer;
            const uint32_t high_water = consumer.lane_high_water.load(std::memory_order_relaxed);
            if (high_water > out.lane_high_water) out.lane_high_water = high_water;
            // One nonblocking observation. Include both weights or
            // neither if this diagnostic overlapped a refused push.
            const auto events = line.lane_full_events.load(std::memory_order_acquire);
            out.lane_full_events += events;
            const WideCount occupied =
                (WideCount(line.occupied_high.load(std::memory_order_acquire)) << 64) |
                line.arena_occupancy_at_lane_full_sum.load(std::memory_order_acquire);
            const WideCount capacity =
                (WideCount(line.capacity_high.load(std::memory_order_acquire)) << 64) |
                line.arena_capacity_at_lane_full_sum.load(std::memory_order_acquire);
            if (line.sampling.load(std::memory_order_acquire) ||
                events != line.lane_full_events.load(std::memory_order_acquire))
                continue;
            out.arena_occupancy_at_lane_full_sum += occupied;
            out.arena_capacity_at_lane_full_sum += capacity;
        }
        return out;
    }

private:
    void note_lane_full(ProducerLine& p) {
        uint64_t occupancy = 0;
        for (uint32_t lane = 0; lane < producers_; lane++) {
            const ConsumerLine& c = lanes_[lane].consumer;
            const ProducerLine& q = lanes_[lane].producer;
            const uint32_t head = c.head.load(std::memory_order_acquire);
            // A different lane may have moved both frontiers since
            // the head load. Count at most that lane's physical capacity.
            occupancy += std::min(q.capacity, q.tail.load(std::memory_order_acquire) - head);
        }
        auto add = [](auto& low, auto& high, uint64_t delta) {
            const auto next = low.load(std::memory_order_relaxed) + delta;
            if (next < delta)
                high.store(high.load(std::memory_order_relaxed) + 1, std::memory_order_release);
            low.store(next, std::memory_order_release);
        };
        p.sampling.store(true, std::memory_order_release);
        add(p.arena_capacity_at_lane_full_sum, p.capacity_high, total_slots_);
        add(p.arena_occupancy_at_lane_full_sum, p.occupied_high, occupancy);
        p.lane_full_events.store(p.lane_full_events.load(std::memory_order_relaxed) + 1,
                                 std::memory_order_release);
        p.sampling.store(false, std::memory_order_release);
    }

    static T* allocate(uint32_t count) {
        const size_t bytes = static_cast<size_t>(count) * sizeof(T);
        void* raw = lazy_mapping(bytes);
        if (!raw) return nullptr;
        // Byte-array lifetime creation supplies implicit-lifetime T objects without running
        // Task's default member initializers. No slot is read before release publication.
        ::new (raw) std::byte[bytes];
        return reinterpret_cast<T*>(raw);
    }
    static void destroy(T* slots, uint32_t count) {
        if (slots) ::munmap(slots, static_cast<size_t>(count) * sizeof(T));
    }
    bool allocate_slots(uint32_t count) {
        slots_ = allocate(count);
        if (!slots_) return false;
        total_slots_ = count;
        return true;
    }
    void release_slots() {
        destroy(slots_, total_slots_);
        slots_ = nullptr;
        total_slots_ = 0;
    }

    Lane lanes_[MaxProducers];
    T* slots_ = nullptr;
    uint32_t producers_ = 0;
    uint32_t total_slots_ = 0;
};

}  // namespace tomo
