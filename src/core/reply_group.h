// The only nonempty prefix that can wait belongs to an interrupted gate.
// Owner publications contain physical worker ids only. The IO alone owns
// the subscribers, whose Client lifetimes are pinned by the ready FIFO.
#pragma once
#include "../base/geometry.h"
#include "../net/conn.h"
#include "idle_policy.h"
#include <algorithm>
#include <atomic>
#include <vector>

namespace tomo::wblat {
class ShortVisit {
    uint64_t serial_ = 0;
    std::atomic<uint64_t> active_{0}, until_{0};

public:
    // A missing, unbounded or stale estimate never justifies a hold. Publish
    // once for this gather, before executing it. No remote retry or reader lock.
    bool begin(unsigned io, uint64_t origin, uint64_t budget, uint64_t spent, uint64_t now) {
        if (spent >= budget || now < origin || budget >= UINT64_MAX - origin ||
            now - origin >= budget || serial_ == UINT64_MAX / kMaxThreads - 1) return false;
        const auto left = std::min(origin + budget - now, budget - spent);
        until_.store(now + left, std::memory_order_release);
        active_.store(++serial_ * kMaxThreads + io, std::memory_order_release);
        return true;
    }
    void end() { active_.store(0, std::memory_order_release); }
    uint64_t stamp() const { return active_.load(std::memory_order_acquire); }
    uint64_t until() const { return until_.load(std::memory_order_acquire); }
};

class RoomWaits {
    struct Entry {
        Client* client;
        const ShortVisit* visit;
        uint64_t head, end, stamp, deadline;
        unsigned owner;
    };
    // One oldest physical shortage per subscribed owner. No ready prefix
    // depends on allocating this list successfully.
    std::vector<Entry> entries_;
    IdleDeadlines* slots_ = nullptr;
    void* context_ = nullptr;
    void (*wake_)(void*) = nullptr;
    uint64_t armed_ = UINT64_MAX;
    uint64_t* lateness_ = nullptr;
    void debit(const Entry& e, uint64_t now) {
        if (lateness_ && now > e.deadline) *lateness_ += now - e.deadline;
    }
    static void due(void* p, uint64_t token) {
        auto& q = *static_cast<RoomWaits*>(p);
        if (token == q.generation) q.armed_ = UINT64_MAX;
        // Every member is still in the ready FIFO. This pass revisits
        // each against its own absolute cutoff, including equal minima.
    }
    bool schedule() {
        uint64_t next = UINT64_MAX;
        for (const auto& e : entries_) next = std::min(next, e.deadline);
        if (armed_ == next) return true;
        if (next == UINT64_MAX) {
            slots_->cancel(IdleDeadlines::ShortVisit, generation);
        } else {
            if (generation == UINT64_MAX ||
                !slots_->arm(IdleDeadlines::ShortVisit, generation+1, next, due, this,
                             [&]{ wake_(context_); })) return false;
            ++generation;
        }
        armed_ = next;
        return true;
    }
    auto find(Client& c) {
        return std::find_if(entries_.begin(), entries_.end(),
                            [&](const Entry& e) { return e.client == &c; });
    }

public:
    uint64_t generation = 0;
    void bind(IdleDeadlines& slots, void* context, void (*wake)(void*), uint64_t* late = nullptr) {
        lateness_ = late;
        slots_ = &slots;
        context_ = context;
        wake_ = wake;
    }
    bool empty() const { return entries_.empty(); }
    bool contains(Client& c) { return find(c) != entries_.end(); }
    uint64_t cutoff(Client& c) {
        auto it = find(c);
        return it == entries_.end() ? 0 : it->deadline;
    }
    uint64_t mask(unsigned word) const {
        uint64_t owners = 0;
        for (const auto& e : entries_)
            if ((e.owner >> 6) == word) owners |= uint64_t{1} << (e.owner & 63);
        return owners;
    }
    bool changed() const {
        for (const auto& e : entries_)
            if (e.visit->stamp() != e.stamp) return true;
        return false;
    }
    bool cancel(Client& c, uint64_t now = 0) {
        auto it = find(c);
        if (it == entries_.end()) return false;
        debit(*it, now);
        *it = entries_.back();
        entries_.pop_back();
        if (!schedule()) invalidate(now);
        return true;
    }
    void invalidate(uint64_t now) {
        for (const auto& e : entries_) debit(e, now);
        entries_.clear();
        schedule();
    }
    bool keep(Client& c, unsigned owner, const ShortVisit& visit, unsigned io, uint64_t now) {
        const auto stamp = visit.stamp();
        const auto deadline = visit.until();
        auto reject = [&] { cancel(c, now); return false; };
        if (!slots_ || !stamp || stamp % kMaxThreads != io || deadline <= now) return reject();
        const auto head = c.rob().flush_id(), end = c.rob().dispatch_id();
        auto it = find(c);
        if (it != entries_.end()) {
            // Expiry, a different owner/visit or a larger admitted prefix
            // releases the original prefix. Never restart its clock.
            if (it->visit != &visit || it->stamp != stamp || it->owner != owner ||
                it->head != head || it->end != end || it->deadline <= now) return reject();
            it->deadline = std::min(it->deadline, deadline);
        } else {
            for (const auto& e : entries_) if (e.owner == owner) return false;
            try {
                entries_.push_back({&c, &visit, head, end, stamp, deadline, owner});
            } catch (const std::bad_alloc&) { return false; }
        }
        if (!schedule() || visit.stamp() != stamp) return reject();
        return true;
    }
};
}  // namespace tomo::wblat
