#pragma once
// Custody of one shard while it passes from one running worker to another (design 2.11, U13).
//
// One 64-bit word holds the whole decision: epoch, shard, giver, taker and stage. A step that two
// threads can both want is one compare-and-swap of that word, so the loser changes nothing, and an
// answer, a callback or a deadline of an earlier epoch never matches a later one.
//
//   Idle -> Round       install, under Server::shape_transition_mu_
//   Round -> Seal       the giver, once every worker has answered the round
//   Seal -> Surrender   the giver, with nothing left of the shard in its queues: the ONLY claim
//   Round, Seal -> Idle a lift: the deadline, a transition that needs the workers, a closed log
//   Surrender -> Adopt  the giver, after it has published the route
//   Adopt -> Idle       the taker, after it has bound every owner reference
//
// The round measures how long a worker takes to answer and nobody waits in it. It has the seal's deadline all the
// same (last answer plus allowance): a worker inside a long command would keep it open, and no other move could be
// decided meanwhile. In the seal every
// worker first latches (it starts nothing new on the shard), then finishes what it had started,
// posts what it owes the shard, and answers. After its answer it posts nothing that names the
// shard until it sees the epoch end. A borrow to give back or a WATCH to remove stays with the
// worker that owes it and goes to whoever owns the shard by then. So nothing for the shard is in
// any queue when the giver claims it, there is no queue to hand over, and the shard never has two
// consumers. A producer that stalls before it posts is simply one that has not posted yet.
#include "round.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace tomo {
class Client;
class Shard;
}

namespace tomo::shard_seal {

enum class Stage : uint8_t { Idle, Round, Seal, Surrender, Adopt };

inline constexpr const char* name(Stage stage) {
    constexpr const char* names[] = {"idle", "round", "seal", "surrender", "adopt"};
    return names[static_cast<unsigned>(stage)];
}

class Word {
    // epoch:39 | taker:7 | giver:7 | shard:8 | stage:3
    static constexpr unsigned kShard = 3, kFrom = 11, kTo = 18, kEpoch = 25;

public:
    static constexpr uint32_t kWorkers = 128, kShards = 256;
    static constexpr uint64_t kLastEpoch = (uint64_t{1} << (64 - kEpoch)) - 1;

    constexpr Word() = default;
    constexpr explicit Word(uint64_t bits) : bits_(bits) {}
    constexpr Word(uint64_t epoch, uint32_t shard, uint32_t from, uint32_t to, Stage stage)
        : bits_(epoch << kEpoch | uint64_t{to} << kTo | uint64_t{from} << kFrom |
                uint64_t{shard} << kShard | static_cast<uint64_t>(stage)) {}

    constexpr uint64_t bits() const { return bits_; }
    constexpr Stage stage() const { return static_cast<Stage>(bits_ & 7); }
    constexpr uint32_t shard() const { return bits_ >> kShard & (kShards - 1); }
    constexpr uint32_t from() const { return bits_ >> kFrom & (kWorkers - 1); }
    constexpr uint32_t to() const { return bits_ >> kTo & (kWorkers - 1); }
    constexpr uint64_t epoch() const { return bits_ >> kEpoch; }
    constexpr bool live() const { return bits_ & 7; }
    // Only here can a lift still win.
    constexpr bool open() const { return stage() == Stage::Round || stage() == Stage::Seal; }
    constexpr Word at(Stage stage) const {
        return Word((bits_ & ~uint64_t{7}) | static_cast<uint64_t>(stage));
    }
    constexpr bool operator==(const Word&) const = default;

private:
    uint64_t bits_ = 0;
};

// Every stage change. False: another thread moved the word first and nothing has happened.
inline bool step(std::atomic<uint64_t>& word, Word seen, Stage next) {
    uint64_t expected = seen.bits();
    return word.compare_exchange_strong(expected, seen.at(next).bits(), std::memory_order_seq_cst,
                                        std::memory_order_acquire);
}

enum class Lift : uint8_t { Deadline, Withdrawn, Log, Room, Count };

// What one worker has answered. Written by that worker, read by the giver and by every deadline.
struct alignas(64) Seat {
    std::atomic<uint64_t> word{0};
    std::atomic<uint64_t> at{0};       // the answer, or the giver's last progress
    std::atomic<uint64_t> longest{0};  // its longest pass of late, as of its last answer
};

// One worker's own view. No other thread reads or writes it.
struct alignas(64) Desk {
    Word seen;             // the word this worker has served last
    int32_t latched = -1;  // the shard on which it starts nothing new
    int32_t held = -1;     // the shard for which it also posts nothing: it has answered
    // The giver: how far the others had posted to it when it latched, and how much of that it has yet to work off.
    uint32_t posted[Word::kWorkers];
    uint64_t left = 0;
    bool answered = false;    // the seal; in a round, the giver has taken its own positions
    uint64_t since = 0;       // when it latched; in a round, how long the giver took to see it
    uint64_t check = 0;       // no deadline can pass before this
    Shard* frozen = nullptr;  // the giver leaves this one out of its maintenance
    // Operations that were unfinished when it latched and may still reach the shard.
    std::vector<std::pair<Client*, uint64_t>> pending;
};

// The giver's finite drain. Positions are captured once, after the last answer, and unrelated
// work behind them never extends the wait. A giver touches this only once everyone else has
// answered its own epoch: until then the giver of a lifted one may still be looking at it.
struct Drain {
    enum class Step : uint8_t { Lanes, Effects, Frontier } step = Step::Lanes;
    uint32_t lane = 0;  // producers below this have passed their captured position
    uint32_t tasks[Word::kWorkers];
    uint64_t releases[Word::kWorkers];
    uint32_t log = 0;      // position in the giver's channel to the log writer
    uint64_t retired = 0;  // position in the giver's queue behind the readers
    bool logged = false, graced = false;
    bool waited_log = false, waited_readers = false;
    uint64_t since = 0;  // the round only: when the giver took its positions
};

struct Stats {
    std::atomic<uint64_t> installed{0}, refused{0}, moved{0}, lifted[size_t(Lift::Count)]{};
    std::atomic<uint64_t> stale_answers{0}, frames_held{0}, starts_held{0}, debts_held{0};
    // What the held frames and starts waited: each refusal costs its worker's next pass. The balancer's price.
    std::atomic<uint64_t> held_ns{0};
    std::atomic<uint64_t> latch_ns{0}, latch_max_ns{0}, claim_ns{0}, claim_max_ns{0};
    std::atomic<uint64_t> retire_entries{0}, retire_waits{0}, log_waits{0};
    std::atomic<uint64_t> reader_wakes{0}, log_wakes{0};
    static void note(std::atomic<uint64_t>& cell, uint64_t by = 1) {
        cell.fetch_add(by, std::memory_order_relaxed);
    }
    static void peak(std::atomic<uint64_t>& cell, uint64_t value) {
        uint64_t seen = cell.load(std::memory_order_relaxed);
        while (seen < value &&
               !cell.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {}
    }
    uint64_t lifts() const {
        uint64_t total = 0;
        for (const auto& cell : lifted) total += cell.load(std::memory_order_relaxed);
        return total;
    }
};

class Board {
public:
    // Parked workers serve deadlines at the clock's millisecond. No shorter allowance can be kept.
    static constexpr uint64_t kTickNs = 1000000;
    // How many completed seals the longest silence stands for: with so many, one in so many is longer.
    static constexpr uint64_t kSeals = rounds::samples;

    Seat seats[Word::kWorkers];
    Desk desks[Word::kWorkers];
    Drain drain;  // the giver's
    Stats stats;
    std::atomic<uint64_t> began_ns{0}, sealed_ns{0}, claimed_ns{0};
    std::atomic<bool> reader_wait{false};  // the giver may sleep until a reader leaves

    // Installer only, before it publishes the round.
    void open(Word round, uint64_t now) {
        arrivals_.store(tag(round), std::memory_order_relaxed);
        began_ns.store(now, std::memory_order_relaxed);
        reader_wait.store(false, std::memory_order_relaxed);
    }

    enum class Arrival { Stale, Counted, Last };
    // Everyone but the giver, once per round and once per seal. An answer to an earlier epoch
    // finds another tag and counts for nothing.
    Arrival arrive(uint32_t tid, Word word, uint64_t now, uint32_t workers) {
        if (word.stage() == Stage::Seal) stir(now);
        seats[tid].at.store(now, std::memory_order_relaxed);
        seats[tid].word.store(word.bits(), std::memory_order_release);
        uint64_t seen = arrivals_.load(std::memory_order_relaxed);
        do {
            if ((seen ^ tag(word)) >> 8) {
                Stats::note(stats.stale_answers);
                return Arrival::Stale;
            }
        } while (!arrivals_.compare_exchange_weak(seen, seen + 1, std::memory_order_seq_cst,
                                                  std::memory_order_relaxed));
        return (seen & 255) + 2 == workers ? Arrival::Last : Arrival::Counted;
    }
    // The read-modify-writes form one release sequence: true makes every answer's past visible.
    bool all_arrived(Word word, uint32_t workers) const {
        return arrivals_.load(std::memory_order_seq_cst) == tag(word) + workers - 1;
    }
    // The giver turns a full round into an empty seal. A round that was withdrawn and reopened
    // meanwhile carries another tag and is left alone.
    bool turn(Word round, uint32_t workers) {
        uint64_t full = tag(round) + workers - 1;
        return arrivals_.compare_exchange_strong(full, tag(round.at(Stage::Seal)),
                                                 std::memory_order_seq_cst);
    }

    // The giver finished one of its finite drains.
    void milestone(uint32_t tid, Word seal, uint64_t now) {
        if (seal.stage() == Stage::Seal) stir(now);
        seats[tid].at.store(now, std::memory_order_relaxed);
        seats[tid].word.store(seal.bits(), std::memory_order_release);
    }

    // How long nothing may happen before the seal counts as stuck: the longest step that anybody takes. Every step
    // renews the deadline (an answer, tasks worked off by the giver, a drain finished), so it has to cover only one,
    // however many there are: a wake and the rest of a pass (the round has just measured them), a whole pass (each
    // worker tells its longest of late), the giver's log and readers, and the longest silence in the seals that
    // were completed lately (an operation that waits for a third worker is silent for some passes).
    uint64_t measure(uint64_t giver_ns, Word round, uint32_t workers) const {
        const uint64_t start = began_ns.load(std::memory_order_relaxed);
        uint64_t step = giver_ns;
        for (uint32_t tid = 0; tid < workers; ++tid) {
            if (seats[tid].word.load(std::memory_order_acquire) != round.bits()) continue;
            const uint64_t at = seats[tid].at.load(std::memory_order_relaxed);
            step = std::max({step, at > start ? at - start : 0, seats[tid].longest.load(std::memory_order_relaxed)});
        }
        return std::max({step, silence_ns_.load(std::memory_order_relaxed),
                         2 * expired_ns_.load(std::memory_order_relaxed), kTickNs});
    }
    void longest_pass(uint32_t tid, uint64_t ns) {
        seats[tid].longest.store(ns, std::memory_order_relaxed);
    }
    // Something happened in a seal. Remember the longest silence between two such steps.
    void stir(uint64_t now) {
        const uint64_t last = stirred_ns_.exchange(now, std::memory_order_relaxed);
        if (now > last) Stats::peak(silent_ns_, now - last);
    }
    void sealed(uint64_t now) {
        sealed_ns.store(now, std::memory_order_relaxed);
        stirred_ns_.store(now, std::memory_order_relaxed);
        silent_ns_.store(0, std::memory_order_relaxed);
    }
    // A seal was completed. What it needed stands for the next ones, and fades with a gather of them.
    void completed(uint64_t now) {
        stir(now);
        const uint64_t before = silence_ns_.load(std::memory_order_relaxed);
        silence_ns_.store(std::max(silent_ns_.load(std::memory_order_relaxed), before - before / kSeals),
                          std::memory_order_relaxed);
        expired(0);
    }
    void allow(uint64_t ns) { allowance_ns_.store(ns, std::memory_order_relaxed); }
    uint64_t allowance() const { return allowance_ns_.load(std::memory_order_relaxed); }

    // Computed from the answers at every look and stored nowhere. A clear or an extension that
    // arrives late from another epoch therefore has nothing to act on.
    uint64_t deadline(uint64_t since, Word seal, uint32_t workers) const {
        return progress(since, seal, workers) + allowance();
    }
    // The round's: the last answer to it plus what the last seal was allowed (the round times of the giver and the
    // slowest peer, as last measured), and twice a round that ran out, until one is answered by all.
    uint64_t round_allowance() const {
        return std::max(allowance(), 2 * round_expired_ns_.load(std::memory_order_relaxed));
    }
    uint64_t round_deadline(Word round, uint32_t workers) const {
        return progress(began_ns.load(std::memory_order_relaxed), round, workers) + round_allowance();
    }

    // The next allowance is at least twice the attempt that ran out, until one succeeds.
    void expired(uint64_t ns) {
        expired_ns_.store(std::min(ns, UINT64_MAX / 4), std::memory_order_relaxed);
    }
    void round_expired(uint64_t ns) {
        round_expired_ns_.store(std::min(ns, UINT64_MAX / 4), std::memory_order_relaxed);
    }

private:
    static constexpr uint64_t tag(Word word) {
        return (word.epoch() << 1 | (word.stage() == Stage::Seal)) << 8;
    }
    // The last answer to this word, or `since` if there is none yet.
    uint64_t progress(uint64_t since, Word word, uint32_t workers) const {
        uint64_t last = since;
        for (uint32_t tid = 0; tid < workers; ++tid)
            if (seats[tid].word.load(std::memory_order_acquire) == word.bits())
                last = std::max(last, seats[tid].at.load(std::memory_order_relaxed));
        return last;
    }
    alignas(64) std::atomic<uint64_t> arrivals_{0};
    std::atomic<uint64_t> allowance_ns_{kTickNs}, expired_ns_{0}, round_expired_ns_{0};
    std::atomic<uint64_t> stirred_ns_{0}, silent_ns_{0}, silence_ns_{0};
};

}  // namespace tomo::shard_seal
