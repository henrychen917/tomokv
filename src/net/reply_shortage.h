// The system has no more memory to give for unsent replies: who goes, and what happens until then.
//
// The reply that finds no room is stored all the same, as a loan against the memory of the client
// that holds the most, and a ROUND begins: every worker puts down what each of its clients holds
// now, and the largest is disconnected by the rule of maxmemory-clients (client_budget.h). A round
// chooses until what the chosen clients held covers what was lent. The figures below say how much
// that is. Design, proof and model: docs/design/reply-memory.md.
#pragma once
#include "../base/accounting.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace tomo::output_limit {

// The process runs exactly one engine. Bound outstanding output even with both
// Redis limits disabled. Reserve the entire replacement before releasing old
// storage. A loan takes nothing here, for it allocates nothing: its bytes count
// as memory of the client that keeps them from being freed (Client::allocated_bytes),
// which `maxmemory-clients` and the output limits bound.
struct Credit {
    std::atomic<uint64_t> used{0};
    // How far `used` may grow: what the machine can give now (follow).
    std::atomic<uint64_t> capacity{PTRDIFF_MAX};
    std::atomic<uint64_t> closes{0};  // connections that lost a reply to it (INFO)

    bool take(size_t n) {
        const uint64_t cap = capacity.load(std::memory_order_relaxed);
        uint64_t old = used.load(std::memory_order_relaxed);
        do {
            if (n > cap || old > cap - n) return false;
        } while (!used.compare_exchange_weak(old, old + n, std::memory_order_relaxed));
        return true;
    }
    // Lent beyond what the system could give. Blocks that go back pay for it like all others.
    uint64_t owed() const {
        const uint64_t cap = capacity.load(std::memory_order_seq_cst);
        const uint64_t now = used.load(std::memory_order_seq_cst);
        return now > cap ? now - cap : 0;
    }
    // Nobody knows which connection an error here belongs to.
    void give(size_t n) { (void)tomokv_accounting::take_off(used, n, "reply storage of all clients"); }
};
inline Credit storage;

// Storage that is taken stays taken. What may be taken is that and what the machine can give. A
// reading that does not cover what is lent leaves the limit where it is, or the loan is forgotten.
inline void follow(uint64_t can_give) {
    if (can_give < storage.owed()) return;
    const uint64_t used = std::min<uint64_t>(storage.used.load(std::memory_order_relaxed), PTRDIFF_MAX);
    storage.capacity.store(can_give > uint64_t(PTRDIFF_MAX) - used ? uint64_t(PTRDIFF_MAX) : used + can_give,
                           std::memory_order_seq_cst);
}

struct Shortage {
    static constexpr uint32_t kNobody = UINT32_MAX;
    // Every pass of a worker looks at these two, and they change with a round only.
    alignas(64) std::atomic<uint64_t> round{0};  // the round under way, or 0
    std::atomic<uint32_t> chosen{kNobody};  // the worker whose turn it is to disconnect a client
    alignas(64) std::atomic<uint64_t> coming{0};  // what chosen clients held that is not back yet
    // By the figures that workers published last (ClientBudget::publish).
    // Values on loan are left out: they stay where they are when the client goes.
    std::atomic<uint64_t> held{0};    // memory of all clients
    std::atomic<uint64_t> covers{0};  // of those that may be chosen
    // The last round found that all clients that may be chosen hold less than was asked for.
    std::atomic<bool> nobody{false};
    std::atomic<uint64_t> wanted{0};  // and this much was missing
    std::atomic<uint64_t> rounds{0};
    bool served = false;              // workers run that hold rounds (not so in unit fixtures)

    // Any worker, for a block of `n` bytes. False: no eviction could pay for it, and the connection
    // that asked is closed. More than all clients hold is never lent, so what is lent comes back.
    bool lend(uint64_t n) {
        if (!served) return false;
        uint64_t old = storage.used.load(std::memory_order_relaxed), owes;
        do {
            const uint64_t cap = storage.capacity.load(std::memory_order_relaxed);
            const uint64_t back = coming.load(std::memory_order_relaxed);
            owes = old + n > cap ? old + n - cap : 0;
            if (owes > back && (owes > std::max(old, held.load(std::memory_order_relaxed)) ||
                (nobody.load(std::memory_order_relaxed) &&
                 owes > back + covers.load(std::memory_order_relaxed)))) return false;
        } while (!storage.used.compare_exchange_weak(old, old + n, std::memory_order_seq_cst));
        // Whoever ends a round looks at what is owed after that (finish), and this looks at the round
        // after it raised the figure. One of the two sees the other.
        if (owes > coming.load(std::memory_order_seq_cst)) open();
        return true;
    }
    // The rest, but for open() out of lend(), runs under the lock of the client figures.
    // A chosen client is freed. If it gave back less than it was counted for, the next one goes.
    void returned(uint64_t bytes) {
        (void)tomokv_accounting::take_off(coming, bytes, "memory of chosen clients");
        if (storage.owed() > coming.load(std::memory_order_seq_cst)) open();
    }
    void open() {
        uint64_t none = 0;
        if (!round.load(std::memory_order_seq_cst))
            round.compare_exchange_strong(none, rounds.fetch_add(1, std::memory_order_relaxed) + 1,
                                          std::memory_order_seq_cst);
    }
    void finish() {
        chosen.store(kNobody, std::memory_order_relaxed);
        round.store(0, std::memory_order_seq_cst);
        if (storage.owed() > coming.load(std::memory_order_seq_cst)) open();
    }
    // Nobody can pay. What is lent stays with those who have it.
    void forgive(uint64_t owed) { storage.capacity.fetch_add(owed, std::memory_order_seq_cst); }
    // Loans, or a refusal, are under way: the figures leave out what is on loan.
    bool watched() const {
        return round.load(std::memory_order_relaxed) || nobody.load(std::memory_order_relaxed);
    }
    // A reading says that the system can give again what was missing.
    void relief(uint64_t can_give) {
        if (nobody.load(std::memory_order_relaxed) && can_give >= wanted.load(std::memory_order_relaxed))
            nobody.store(false, std::memory_order_relaxed);
    }
    // Something to do for this worker, which last put down its figures for round `reported`.
    bool due(uint32_t worker, uint64_t reported) const {
        const uint64_t now = round.load(std::memory_order_acquire);
        return __builtin_expect(now != 0, false) &&
               (now != reported || chosen.load(std::memory_order_acquire) == worker);
    }
};
inline Shortage shortage;

}  // namespace tomo::output_limit
