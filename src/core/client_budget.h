// Allocation pressure is separate from the wire-byte limits in output_limit.h.
// The IO owner supplies the amount. No observer follows another IO's pointers.
//
// Two reasons make a client go, and one rule says which: the largest. The limit of
// maxmemory-clients is exceeded, or the system has no memory for more unsent replies
// (net/reply_shortage.h).
#pragma once

#include "../base/accounting.h"
#include "../net/reply_shortage.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>

namespace tomo {

// Input already went through cfg_process_normalize (including memory suffixes,
// integer range and the spelling of percentages). Keep Redis's signed encoding.
inline int64_t client_budget_setting(std::string_view text) {
    const bool percent = text.ends_with('%');
    if (percent) text.remove_suffix(1);
    int64_t n;
    const auto end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, n);
    if (r.ec != std::errc{} || r.ptr != end || n < 0 || (percent && n > 100)) std::abort();
    return percent ? -n : n;
}

template <size_t Owners>
class ClientBudget {
public:
    // Embedded in the existing catalog node. Extraction preserves its address
    // and charge through rollback, commitment and destination installation.
    struct Balance {
        uint64_t bytes = 0;
        uint32_t owner = 0;
        bool closing = false;
        bool exempt = false;  // CLIENT NO-EVICT ON
        uint64_t lent = 0;    // of `bytes`, values on loan, as a round of the shortage found them
        // What the system gets back when this client goes.
        uint64_t worth() const { return bytes - std::min(bytes, lent); }
        uint64_t covers() const { return closing || exempt ? 0 : worth(); }
    };

    // Serial writers: boot and the maxmemory configuration publication.
    void configure(uint64_t memory, std::optional<int64_t> setting) {
        if (setting) setting_ = *setting;
        uint64_t bytes;
        if (setting_ >= 0) bytes = setting_;
        else {
            // No maxmemory means no percentage base. Avoid both overflow
            // near UINT64_MAX and mistaking a sub-byte limit for disabled.
            bytes = static_cast<__uint128_t>(memory) * (-setting_) / 100;
            if (memory && !bytes) bytes = 1;
        }
        limit_.store(bytes, std::memory_order_release);
    }
    uint64_t limit() const { return limit_.load(std::memory_order_acquire); }
    uint64_t bytes() const { return total_.load(std::memory_order_relaxed); }
    uint64_t evicted() const { return evicted_.load(std::memory_order_relaxed); }
    bool over() const {
        const auto cap = limit();
        return cap && projected_.load(std::memory_order_relaxed) > cap;
    }
    // For whoever holds no lock: there may be somebody to choose.
    bool wanting() const {
        return over() || output_limit::shortage.round.load(std::memory_order_acquire);
    }

    // All mutations below run under the catalog mutex. Keep closing storage
    // charged until teardown, but never spend an expected return twice.
    void publish(Balance& item, uint64_t bytes, uint32_t owner, bool closing, uint64_t lent = 0) {
        if (owner >= Owners || item.owner >= Owners) std::abort();
        (void)tomokv_accounting::take_off(local_[item.owner], item.bytes, "client memory of a worker");
        local_[owner] += bytes;
        // One writer at a time (the catalog's mutex): a plain load and store. A sum that went
        // below zero unseen would read as an enormous one, and evict every client.
        const auto move = [](std::atomic<uint64_t>& sum, uint64_t off, uint64_t on, const char* name) {
            if (off == on) return;
            uint64_t value = sum.load(std::memory_order_relaxed);
            (void)tomokv_accounting::take_off(value, off, name);
            sum.store(value + on, std::memory_order_relaxed);
        };
        move(total_, item.bytes, bytes, "client memory of all workers");
        move(projected_, item.closing ? 0 : item.bytes, closing ? 0 : bytes, "client memory that stays");
        change(item, [&] {
            item.bytes = bytes;
            item.lent = lent;
            item.owner = owner;
            item.closing = closing;
        });
    }
    void exempt(Balance& item, bool on) {
        if (item.exempt == on) return;
        change(item, [&] { item.exempt = on; });
    }

    // Worker `io` has published what its clients hold now, for this round of the shortage.
    struct Report { bool first = false, complete = false; };
    Report report(uint32_t io, uint64_t round) {
        auto& s = output_limit::shortage;
        if (s.round.load(std::memory_order_acquire) != round) return {};
        reported_[io] = round;
        Report out{std::exchange(seen_, round) != round, settled_ != round};
        // The figures of this round say who has got what was lent until now, and not what follows.
        // So this much is what the round is for.
        if (out.first) asked_ = missing();
        for (size_t i = 0; i < Owners; ++i) out.complete &= !local_[i] || reported_[i] == round;
        return out;
    }
    // The figures of this round are complete, and `can_give` was read after the allocator gave back
    // what nobody uses. Nobody has to go if that is enough.
    void settle(uint64_t round, uint64_t can_give) {
        auto& s = output_limit::shortage;
        if (s.round.load(std::memory_order_acquire) != round) return;
        settled_ = round;
        output_limit::follow(can_give);
        if (!lacking()) s.finish();
    }

    // Who goes. `each` calls its argument with (id, balance, eligible, client) for every client.
    // Without `confirm` it names the largest client of worker `io`, or the worker that has it. With
    // it, that client is claimed if it still is the largest.
    template <class Client>
    struct Choice {
        Client* client = nullptr;
        uint32_t peer = output_limit::Shortage::kNobody;  // the largest is one of this worker
        bool for_room = false;     // not maxmemory-clients: the system has no memory for replies
        uint64_t promised = 0;     // tell the shortage once this memory is back
    };
    template <class Client, class Each>
    Choice<Client> choose(Each&& each, uint32_t io, Client* confirm = nullptr) {
        auto& s = output_limit::shortage;
        const bool cap = over();
        bool room = lacking();
        // Clients have read their replies meanwhile, and that was enough.
        if (!room && s.round.load(std::memory_order_acquire) == settled_ && settled_) s.finish();
        if (!cap && !room) return {};
        Balance* best = nullptr;
        Client* largest = nullptr;
        uint64_t best_id = 0, most = 0, all = 0;
        each([&](uint64_t id, Balance& item, bool eligible, Client* client) {
            if (item.closing || item.exempt || !eligible) return;
            // For room it is what comes back that counts, for the limit what is charged.
            const uint64_t bytes = cap ? item.bytes : item.worth();
            all += item.worth();
            if (!bytes) return;
            if (!best || bytes > most || (bytes == most && id < best_id)) {
                most = bytes;
                best = &item;
                largest = client;
                best_id = id;
            }
        });
        if (const uint64_t lack = std::min(asked_, missing()); room && lack > all) {
            // All of them together would not cover it, so none goes for it. Clients with NO-EVICT
            // hold the memory. From here on whoever asks for more gets nothing, and is closed.
            // What was lent since the figures were taken is for another round.
            s.wanted.store(lack, std::memory_order_relaxed);
            s.nobody.store(true, std::memory_order_relaxed);
            s.forgive(lack);
            s.finish();
            room = false;
            if (!cap) return {};
        }
        if (!best) {
            // Nobody by these figures. If more was lent since, a new round takes new ones.
            if (room) s.finish();
            return {};
        }
        if (room) s.chosen.store(best->owner, std::memory_order_release);
        if (best->owner != io) return {nullptr, best->owner};
        if (!confirm) return {largest};
        if (largest != confirm) return {};
        const uint64_t bytes = best->worth();
        claim(*best, cap);
        // Its memory counts for a round that is under way, whatever the reason was.
        const bool promised = s.round.load(std::memory_order_acquire);
        if (promised) {
            s.coming.fetch_add(bytes, std::memory_order_seq_cst);
            asked_ -= std::min(asked_, bytes);
            s.nobody.store(false, std::memory_order_relaxed);
            if (room && !lacking()) s.finish();
        }
        return {confirm, output_limit::Shortage::kNobody, !cap, promised ? bytes : 0};
    }
    uint64_t owner_bytes(uint32_t io) const { return local_[io]; }
    void claim(Balance& item, bool over_limit = true) {
        if (item.closing) return tomokv_accounting::error("client chosen for eviction twice", 0, item.bytes);
        publish(item, item.bytes, item.owner, true, item.lent);
        if (over_limit)
            evicted_.store(evicted_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

private:
    // Lent, and not covered by clients that go already.
    static uint64_t missing() {
        const uint64_t owed = output_limit::storage.owed();
        return owed - std::min(owed, output_limit::shortage.coming.load(std::memory_order_seq_cst));
    }
    // A round is under way, its figures are complete, and what it is for is not covered.
    bool lacking() const {
        const auto& s = output_limit::shortage;
        const uint64_t round = s.round.load(std::memory_order_acquire);
        return round && settled_ == round && asked_ && missing();
    }
    template <class How>
    void change(Balance& item, How&& how) {
        auto& s = output_limit::shortage;
        (void)tomokv_accounting::take_off(held_, item.worth(), "memory that clients hold");
        (void)tomokv_accounting::take_off(covers_, item.covers(), "memory of clients that may be chosen");
        how();
        s.held.store(held_ += item.worth(), std::memory_order_relaxed);
        s.covers.store(covers_ += item.covers(), std::memory_order_relaxed);
    }
    int64_t setting_ = 0;
    std::atomic<uint64_t> limit_{0};
    std::atomic<uint64_t> total_{0}, projected_{0}, evicted_{0};
    uint64_t local_[Owners]{};
    uint64_t held_ = 0, covers_ = 0;  // Balance::worth and Balance::covers of all
    uint64_t reported_[Owners]{}, seen_ = 0, settled_ = 0, asked_ = 0;
};
} // namespace tomo
