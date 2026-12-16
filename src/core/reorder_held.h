// Growing inbox extension, owned by one physical executor. Sidecar allocated at boot
// only with --reorder 1; overflow storage grows on demand. Tasks retain the same Client/ROB lifetime as lane entries.
#pragma once
#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <array>
#include <atomic>
#include <string>
#include <memory>
#include <span>
#include <new>
#include "thread.h"
#if TOMO_HELD_INFO
#include "held_info.h"
#endif
// Serverless bounds witnesses; no release-build counters or storage.
#ifndef TOMO_R7_SCAN_VISIT
#define TOMO_R7_SCAN_VISIT() ((void)0)
#define TOMO_R7_SCAN_CONSTRUCT() ((void)0)
#endif
namespace tomo::r7 {
inline constexpr uint64_t kHeldDeepStepNs = 100000000;
// Below 32 held, rule C guarantees min(S,Q), opportunistically max(S,Q).
// From 32 held, rule A guarantees multiplier*Q per rotation, where
// multiplier = min(held/32, 4, level). A quiet IO pass may continue after
// either budget, checking readiness before every additional unit and
// returning for the millisecond beat. Visible short work waits at most
// multiplier*Q + Lmax per rotation (below 32: min(S,Q)+Lmax), except forced
// connection admissions, barriers and counted allocation/capacity last resorts.
// The level rises per 100 ms under pressure, at most 1 + accumulated deep
// time / 100 ms, and decays per 100 ms below threshold. Short dips carry upward
// progress; deep re-entry restarts downward progress; a down step clears up progress.
// Each held task occupies one of its connection's 64 ROB slots; full ROBs stop
// parsing. Backlog is bounded by 64 times participating connections, then by
// kHeldMax. At maximum, entry + membership storage uses 6,815,744 bytes per owner
// (56-byte linked entries, 24-byte membership slots), plus initial embedded storage.
// Long service retains its budget each rotation as backpressure reaches sockets.
inline constexpr uint64_t kHeldProtectNs = 10000000; // bridge brief arrival gaps
inline constexpr unsigned kHeldCap = 256;
inline constexpr unsigned kHeldMax = 65536;
inline constexpr unsigned kHeldDeep = 32;
inline constexpr const char* held_fields[] = {
    "held_now", "held_peak", "held_admissions", "follower_holds", "forced_admissions",
    "barrier_admissions", "held_full", "prepare_admissions", "short_pass_held",
    "unit_max_ns", "held_wait_max_ns", "deep_services", "deep_units", "unprotected_runs",
    "held_capacity", "held_grows", "held_shrinks", "held_grow_failures", "uniform_batches",
    "follower_batches", "follower_batch_tasks", "deep_multiplier_1", "deep_multiplier_2",
    "deep_multiplier_3", "deep_multiplier_4", "deep_episodes", "deep_episode_max_ns", "deep_time_limited_peak", "deep_steps_up", "deep_steps_down",
    "deep_level_1_ns", "deep_level_2_ns", "deep_level_3_ns", "deep_level_4_ns",
    "barrier_all_admissions", "barrier_connection_admissions", "barrier_empty_specials", "admission_touches", "ordered_admissions", "unsampled_batches", "progress_passes"};
enum HeldCounter { HeldNow, HeldPeak, HeldAdmissions, FollowerHolds, ForcedAdmissions,
    BarrierAdmissions, HeldFull, PrepareAdmissions, ShortPassHeld, UnitMaxNs, HeldWaitMaxNs, DeepServices, DeepUnits, UnprotectedRuns, HeldCapacity, HeldGrows, HeldShrinks, HeldGrowFailures, UniformBatches, FollowerBatches, FollowerBatchTasks, DeepMultiplier1, DeepMultiplier2, DeepMultiplier3, DeepMultiplier4, DeepEpisodes, DeepEpisodeMaxNs, DeepTimeLimitedPeak, DeepStepsUp, DeepStepsDown, DeepLevel1Ns, DeepLevel2Ns, DeepLevel3Ns, DeepLevel4Ns, BarrierAllAdmissions, BarrierConnectionAdmissions, BarrierEmptySpecials, AdmissionTouches, OrderedAdmissions, UnsampledBatches, ProgressPasses, HeldCounters };
inline constexpr unsigned kHeldNil = UINT32_MAX;
struct HeldEntry {
    Task task{}; uint64_t since = 0;
    unsigned prev = kHeldNil, next = kHeldNil;
    unsigned client_prev = kHeldNil, client_next = kHeldNil;
};
// Accumulate the rank and connection evidence as each task is gathered. No Op,
// membership lookup, allocation or clock is involved. Final admission is O(1).
struct HeldBatchFold {
    uint32_t ranks = 0;
    bool multi = false;
#ifdef TOMO_REORDERSCAN_EAGER
    HeldBatchFold() {
        auto wrong = std::make_unique<HeldEntry[]>(kHeldCap);
        asm volatile("" : : "r"(wrong.get()) : "memory");
        TOMO_R7_SCAN_CONSTRUCT();
    }
#endif
    void add(const Task* batch, unsigned n) {
#ifdef TOMO_REORDERSCAN_OLD_DEMOTION
        const unsigned begin = 0; // deletion control: repeat the growing prefix
#else
        const unsigned begin = n - 1;
#endif
        for (unsigned i = begin; i < n; ++i) {
            TOMO_R7_SCAN_VISIT();
            ranks |= batch[i].shard < 0 ? static_cast<uint32_t>(~batch[i].shard) : 0;
            multi |= batch[i].client != batch[0].client;
        }
    }
};
struct alignas(64) HeldOwner {
    std::array<HeldEntry, kHeldCap> initial_queue{};
    std::unique_ptr<HeldEntry[]> grown_queue;
    HeldEntry* queue = initial_queue.data();
    unsigned capacity = kHeldCap;
    unsigned size = 0, head = kHeldNil, tail = kHeldNil, free_head = 0;
    HeldOwner() {
        for (unsigned i = 0; i < capacity; ++i)
            queue[i].next = i + 1 < capacity ? i + 1 : kHeldNil;
    }
    struct Connection { const Client* client = nullptr; unsigned count = 0, first = kHeldNil, last = kHeldNil; };
    std::array<Connection, 2 * kHeldCap> initial_connections{};
    std::unique_ptr<Connection[]> grown_connections;
    std::span<Connection> connections{initial_connections};
    // Allocate both replacements before changing any live state.
    bool make_room() {
        if (size < capacity) return true;
        if (capacity == kHeldMax) { ++counts[HeldFull]; return false; }
#ifdef TOMO_HELD_UNIT
        if (growth_control == 14) return false;
        if (fail_growth) { ++counts[HeldGrowFailures]; return false; }
#endif
        const unsigned next = capacity * 2;
        std::unique_ptr<HeldEntry[]> entries(new (std::nothrow) HeldEntry[next]);
        std::unique_ptr<Connection[]> members(new (std::nothrow) Connection[2 * next]{});
        if (!entries || !members) { ++counts[HeldGrowFailures]; return false; }
        // Slot indices stay stable across growth, including both linked orders.
        for (unsigned i = 0; i < capacity; ++i) entries[i] = queue[i];
#ifdef TOMO_HELD_UNIT
        if (growth_control == 15 && size) entries[head].since = UINT64_MAX;
#endif
        for (unsigned i = capacity; i < next; ++i)
            entries[i].next = i + 1 < next ? i + 1 : kHeldNil;
        free_head = capacity;
        // Rehash counts, including followers, into the enlarged membership table.
        auto old_members = std::move(grown_connections);
        auto old = connections;
        connections = {members.get(), 2 * next};
        for (const auto& member : old)
            if (member.client) connections[slot(member.client)] = member;
        grown_connections = std::move(members);
        grown_queue = std::move(entries);
        queue = grown_queue.get(); capacity = next;
        TOMO_R7_SCAN_CONSTRUCT();
        ++counts[HeldGrows];
        return true;
    }
    // Called from owner service, never from an ordinary batch or take().
    void release_empty() {
        if (size || capacity == kHeldCap) return;
        grown_queue.reset(); grown_connections.reset();
        queue = initial_queue.data(); initial_connections.fill({});
        connections = initial_connections; capacity = kHeldCap;
        head = tail = kHeldNil; free_head = 0;
        for (unsigned i = 0; i < capacity; ++i) {
            queue[i] = {};
            queue[i].next = i + 1 < capacity ? i + 1 : kHeldNil;
        }
        ++counts[HeldShrinks];
    }
    unsigned slot(const Client* client) const {
        unsigned at = (reinterpret_cast<uintptr_t>(client) >> 5) * 0x9e3779b9u;
        at &= connections.size() - 1;
        while (connections[at].client && connections[at].client != client)
            at = (at + 1) & (connections.size() - 1);
        return at;
    }
    HeldEntry& entry(unsigned at) {
        unsigned index = head;
        while (at--) index = queue[index].next;
        return queue[index];
    }
    unsigned first(const Client* client) const { return connections[slot(client)].first; }
    uint64_t service_end = 0, rotation_ns = 0, last_short_ns = 0;
    bool protected_now() const {
        return last_short_ns && rotation_ns - last_short_ns <= kHeldProtectNs;
    }
    bool was_frozen = false, continuation_turn = false;
    std::array<uint64_t, HeldCounters> counts{};
    std::array<std::atomic<uint64_t>, HeldCounters> snapshot{};
    // Only the owning service mutates episode state.
    uint64_t deep_since = 0;
    bool deep_active = false;
    uint64_t deep_last = 0, deep_up_ns = 0, deep_down_ns = 0;
    unsigned deep_level = 1;
    bool deep_observed = false;
    // Keep test controls in trailing padding: external command TUs use the
    // production sidecar offsets and array stride even in serverless fixtures.
#ifdef TOMO_HELD_UNIT
    bool fail_growth = false;
    unsigned growth_control = 0;
#endif
#if TOMO_HELD_INFO
    HeldInfo info;
#endif
    // Attribute intervals to the previously observed regime. Upward residue
    // survives short dips; downward residue restarts on deep re-entry. A down
    // step clears upward residue, so a quiet 3T fully restores burst behavior.
    void advance_deep(uint64_t now, bool deep) {
        constexpr uint64_t step = kHeldDeepStepNs;
        if (deep_observed) {
            uint64_t elapsed = now - deep_last;
            auto& residue = deep_active ? deep_up_ns : deep_down_ns;
            // At most three boundaries; avoid elapsed+residue overflow.
            while (elapsed) {
                // Relief must erase partial pressure even if already at level 1.
                if (!deep_active && deep_level == 1) {
                    const uint64_t remaining = step - std::min(deep_down_ns, step);
                    if (elapsed >= remaining) { deep_up_ns = 0; deep_down_ns = step; }
                    else deep_down_ns += elapsed;
                    counts[DeepLevel1Ns] += elapsed; break;
                }
                const bool can_step = deep_active ? deep_level < 4 :
#ifdef TOMO_HELD_NO_DECAY
                    false;
#else
                    deep_level > 1;
#endif
                if (!can_step) {
                    counts[DeepLevel1Ns + deep_level - 1] += elapsed;
                    residue = 0; break;
                }
                residue = std::min(residue, step - 1);
                const uint64_t part = std::min(elapsed, step - residue);
                counts[DeepLevel1Ns + deep_level - 1] += part;
                residue += part; elapsed -= part;
                if (residue == step) {
                    residue = 0;
                    if (deep_active) { ++deep_level; ++counts[DeepStepsUp]; }
                    else {
                        --deep_level; ++counts[DeepStepsDown]; deep_up_ns = 0;
                    }
                }
            }
        }
        deep_last = now; deep_observed = true;
        if (deep_active) {
            counts[DeepEpisodeMaxNs] = std::max(counts[DeepEpisodeMaxNs], now - deep_since);
        }
        if (deep != deep_active) {
            if (deep) { deep_since = now; ++counts[DeepEpisodes]; deep_down_ns = 0; }
#ifdef TOMO_HELD_RESET_DIP
            else { deep_level = 1; deep_up_ns = 0; }
#endif
            deep_active = deep;
        }
    }
    void end_deep(uint64_t now) {
        advance_deep(now, false);
    }
    unsigned deep_multiplier(uint64_t now) {
        advance_deep(now, size >= kHeldDeep);
        if (size < kHeldDeep) return 1;
        const unsigned depth = std::min(size / kHeldDeep, 4u);
        const unsigned multiplier =
#ifdef TOMO_HELD_IGNORE_TIME
            depth;
#else
            std::min(depth, deep_level);
#endif
        ++counts[DeepMultiplier1 + multiplier - 1];
        if (deep_level < depth) counts[DeepTimeLimitedPeak] = std::max<uint64_t>(counts[DeepTimeLimitedPeak], size);
        return multiplier;
    }
    bool contains(const Client* client) const {
        return size && connections[slot(client)].count;
    }
    void push(Task task, uint64_t now) {
        if (size == capacity || !task.client) std::abort();
        auto& connection = connections[slot(task.client)];
        const unsigned index = free_head;
        free_head = queue[index].next;
        queue[index] = {task, now, tail, kHeldNil, connection.last, kHeldNil};
        if (tail != kHeldNil) queue[tail].next = index;
        else head = index;
        if (connection.last != kHeldNil) queue[connection.last].client_next = index;
        else connection.first = index;
        connection.last = tail = index;
        connection.client = task.client; ++connection.count; ++size;
        counts[HeldPeak] = std::max<uint64_t>(counts[HeldPeak], size);
    }
    HeldEntry take(unsigned at) {
        if (at >= size) std::abort();
        unsigned index = head;
        while (at--) { ++counts[AdmissionTouches]; index = queue[index].next; }
        return take_slot(index);
    }
    HeldEntry take_slot(unsigned index) {
        if (index == kHeldNil || index >= capacity) std::abort();
        ++counts[AdmissionTouches];
        HeldEntry result = queue[index];
        counts[AdmissionTouches] += (result.prev != kHeldNil) + (result.next != kHeldNil) +
            (result.client_prev != kHeldNil) + (result.client_next != kHeldNil);
        unsigned removed = slot(result.task.client);
        auto& connection = connections[removed];
        if (result.prev != kHeldNil) queue[result.prev].next = result.next;
        else head = result.next;
        if (result.next != kHeldNil) queue[result.next].prev = result.prev;
        else tail = result.prev;
        if (result.client_prev != kHeldNil) queue[result.client_prev].client_next = result.client_next;
        else connection.first = result.client_next;
        if (result.client_next != kHeldNil) queue[result.client_next].client_prev = result.client_prev;
        else connection.last = result.client_prev;
        if (!--connections[removed].count) {
            // Reinsert the following probe cluster, so repeated admissions never
            // accumulate tombstones or retain a completed Client pointer.
            connections[removed] = {};
            unsigned next = (removed + 1) & (connections.size() - 1);
            while (connections[next].client) {
                auto connection = connections[next]; connections[next] = {};
                connections[slot(connection.client)] = connection;
                next = (next + 1) & (connections.size() - 1);
            }
        }
        queue[index] = {};
        queue[index].next = free_head; free_head = index;
        --size;
        return result;
    }
    void publish() {
        counts[HeldNow] = size;
        counts[HeldCapacity] = capacity;
#if TOMO_HELD_INFO
        info.publish(*this);
#endif
        for (unsigned i = 0; i < HeldCounters; ++i)
            snapshot[i].store(counts[i], std::memory_order_relaxed);
    }
};
}
