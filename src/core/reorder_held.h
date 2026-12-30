// Growing inbox extension, owned by one physical executor. Sidecar allocated at boot
// only with --reorder 1; overflow storage grows on demand. Tasks retain the same Client/ROB lifetime as lane entries.
#pragma once
#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <array>
#include <atomic>
#include <string>
#include <iterator>
#include <memory>
#include <span>
#include <new>
#include "thread.h"
#include "../net/rob.h"
#if TOMO_HELD_INFO
#include "held_info.h"
#endif
// Serverless bounds witnesses; no release-build counters or storage.
#ifndef TOMO_R7_SCAN_VISIT
#define TOMO_R7_SCAN_VISIT() ((void)0)
#define TOMO_R7_SCAN_CONSTRUCT() ((void)0)
#endif
namespace tomo::r7 {
// WHEN A HELD READ BEGINS. Never inside a sweep of short work, always in the turn of long work behind it.
// Held reads and paused commands are long work. An owner takes turns between long work and everything else
// that it does (LongYieldAccount): however long a pass is and however many reads are held, long work gets
// half of the time while something else waits, or less where the others gain more by it than long work
// loses (time_share.h), and all of it while nothing else waits. In its turn,
// beginning held reads and going on with paused commands get equal time again (HeldSides). Held reads begin
// in the order they came. docs/design/long-reads.md has the proof, and
// what the numbers covered up that used to be here (50 us per pass, another rule from 32 held on, with
// four levels of it by 100 ms, 10 ms of protection).
// Each held task occupies one of its connection's 64 ROB slots; full ROBs stop
// parsing. Every held task owns its live ROB position until execution.
// Reserve both links and membership before accepting the hold.
struct HeldSides {
    int64_t ahead = 0;  // time that beginning had more than going on, since both have work
    void turn(bool both) { if (!both) ahead = 0; }
    // Whoever cannot in this turn, although it has work, is not forgotten: the next turn begins with it.
    bool begins(bool can_begin, bool can_go_on) const { return can_begin && (!can_go_on || ahead <= 0); }
    void took(bool begun, uint64_t ns) {
        const auto time = int64_t(std::min<uint64_t>(ns, INT64_MAX / 4));
        ahead += begun ? time : -time;
    }
};
// Embed one window. Further capacity is funded only by live commands.
inline constexpr unsigned kHeldCap = kRobWindow;
// `turns` were served with `turn_units` units, `turns_carried` were too short to serve one.
inline constexpr const char* held_fields[] = {
    "held_now", "held_peak", "held_admissions",
    "follower_holds", "forced_admissions", "barrier_admissions", "held_full", "prepare_admissions",
    "short_pass_held", "unit_max_ns", "held_wait_max_ns", "turns", "turns_carried", "turn_units",
    "begun_ns", "went_on_ns", "held_capacity", "held_grows", "held_shrinks",
    "held_grow_failures", "uniform_batches", "follower_batches", "follower_batch_tasks",
    "barrier_all_admissions", "barrier_connection_admissions", "barrier_empty_specials",
    "admission_touches", "ordered_admissions", "unsampled_batches", "progress_passes"};
enum HeldCounter { HeldNow, HeldPeak, HeldAdmissions, FollowerHolds, ForcedAdmissions, BarrierAdmissions,
    HeldFull, PrepareAdmissions, ShortPassHeld, UnitMaxNs, HeldWaitMaxNs, Turns, TurnsCarried, TurnUnits,
    BegunNs, WentOnNs, HeldCapacity, HeldGrows, HeldShrinks, HeldGrowFailures,
    UniformBatches, FollowerBatches, FollowerBatchTasks, BarrierAllAdmissions, BarrierConnectionAdmissions,
    BarrierEmptySpecials, AdmissionTouches, OrderedAdmissions, UnsampledBatches, ProgressPasses,
    HeldCounters };
static_assert(std::size(held_fields) == HeldCounters);
inline constexpr unsigned kHeldNil = UINT32_MAX;
struct HeldEntry {
    Task task{}; uint64_t since = 0;
    unsigned prev = kHeldNil, next = kHeldNil;
    unsigned client_prev = kHeldNil, client_next = kHeldNil;
    uint64_t sequence = 0;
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
        if (sequence == UINT64_MAX && !size && !servicing) sequence = 0;
        if (size < capacity && sequence != UINT64_MAX) return true;
        if (capacity > UINT32_MAX / 4 || sequence == UINT64_MAX) { ++counts[HeldFull]; return false; }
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
    uint64_t service_end = 0;
    bool was_frozen = false, servicing = false;
    HeldSides sides;
    // A command of the whole server runs behind the reads that were held when it came, not behind those
    // that come later. While one waits at the head of a lane nothing more is held, so the queue runs empty.
    // The last sweep that saw one; 0: none.
    uint64_t barrier_sweep = 0;
    bool closed(uint64_t sweep) const { return barrier_sweep && sweep - barrier_sweep <= 1; }
    uint64_t sequence = 0;
    // The handoff supplies the current seal on the giver and clears it on either exit.
    // Only the giver reads or writes this preference. It grants no permission.
    int32_t preferred_shard = -1;
    void held_first(int32_t shard) { preferred_shard = shard; }
    unsigned preferred(uint64_t through) const {
        if (preferred_shard >= 0) {
            for (unsigned at = head; at != kHeldNil && queue[at].sequence <= through;
                 at = queue[at].next) {
                const auto& task = queue[at].task;
                if (task.shard == preferred_shard) return first(task.client);
            }
        }
        return kHeldNil;
    }
    bool captured(uint64_t through) const {
        return size && queue[head].sequence <= through;
    }
    std::array<uint64_t, HeldCounters> counts{};
    std::array<std::atomic<uint64_t>, HeldCounters> snapshot{};
    // Keep test controls in trailing padding: external command TUs use the
    // production sidecar offsets and array stride even in serverless fixtures.
#ifdef TOMO_HELD_UNIT
    bool fail_growth = false;
    unsigned growth_control = 0;
#endif
#if TOMO_HELD_INFO
    HeldInfo info;
#endif
    bool unused() const { return !size && capacity <= kHeldCap; }
    bool contains(const Client* client) const {
        return size && connections[slot(client)].count;
    }
    void push(Task task, uint64_t now) {
        if (size == capacity || !task.client) std::abort();
        auto& connection = connections[slot(task.client)];
        const unsigned index = free_head;
        free_head = queue[index].next;
        queue[index] = {task, now, tail, kHeldNil, connection.last, kHeldNil, ++sequence};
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
