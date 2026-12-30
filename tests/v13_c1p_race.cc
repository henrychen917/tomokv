// C1p: src/core/handoff.h alone, raced by real threads. Build it with ThreadSanitizer.
//
// The shard is plain memory. Only the worker that holds it may touch it, and custody passes through
// nothing but the word and the answers, so a hole in the protocol is a data race, work run by the
// wrong worker, or work that is lost. Workers follow the same rules as IoLoop::handoff_control.
// Lifts come from everywhere, as deadlines and boundaries do, also with a word that is long over.
#include "src/core/handoff.h"

#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <time.h>

using namespace tomo::shard_seal;

namespace {
constexpr uint32_t kThreads = 6;
uint64_t clock_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000 + uint64_t(ts.tv_nsec);
}
[[noreturn]] void fail(const char* what) {
    std::printf("FAIL %s\n", what);
    std::fflush(stdout);
    std::_Exit(1);
}

// Single-producer lanes, one per (owner, producer), as in ThreadCtx.
struct Lane {
    std::atomic<uint32_t> posted{0}, finished{0};
    uint64_t items[1024];
};

struct Shard {  // no atomics: custody is the only protection
    uint32_t holder = 0;
    uint64_t sum = 0, runs = 0, moves = 0;
};

struct Arena {
    Board board;
    std::atomic<uint64_t> word{0};
    std::atomic<uint32_t> route{0};
    std::mutex shape;
    Shard shard;
    Lane lanes[kThreads][kThreads];
    std::atomic<bool> stop{false}, quiet{false};
    std::atomic<uint64_t> owed{0}, settled{0}, stale_lifts{0}, held{0};
    std::atomic<uint32_t> left{0};
};

// 0 none, else the one rule that the fault run breaks.
enum Fault { None, PostAfterAnswer, ClaimEarly, BlindClaim } fault = None;

struct Worker {
    Arena& a;
    const uint32_t id;
    std::mt19937_64 rng;
    Desk& desk;
    std::deque<uint64_t> debts;     // private until they are posted
    uint32_t captured[kThreads] = {};
    uint64_t next = 0;
    Word remembered{};              // a word this worker will act on much too late

    Worker(Arena& arena, uint32_t tid) : a(arena), id(tid), rng(tid * 7919 + 1), desk(arena.board.desks[tid]) {}

    Word look() const { return Word(a.word.load(std::memory_order_acquire)); }

    void post_debts() {
        const Word word = look();
        while (!debts.empty()) {
            // A latch binds while its word is live; afterwards the route is published.
            if (fault != PostAfterAnswer && word.live() && desk.held >= 0) {
                a.held.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            const uint32_t owner = a.route.load(std::memory_order_acquire);
            if (rng() % 64 == 0) std::this_thread::yield();  // a stall between route and post
            Lane& lane = a.lanes[owner][id];
            const uint32_t at = lane.posted.load(std::memory_order_relaxed);
            if (at - lane.finished.load(std::memory_order_acquire) == 1024) return;
            lane.items[at % 1024] = debts.front();
            debts.pop_front();
            lane.posted.store(at + 1, std::memory_order_release);
        }
    }

    void owner_pass() {
        for (uint32_t from = 0; from < kThreads; ++from) {
            Lane& lane = a.lanes[id][from];
            uint32_t at = lane.finished.load(std::memory_order_relaxed);
            const uint32_t end = lane.posted.load(std::memory_order_acquire);
            for (; at != end; ++at) {
                if (a.shard.holder != id) fail("the shard ran on a worker that does not hold it");
                a.shard.sum += lane.items[at % 1024];
                ++a.shard.runs;
                a.settled.fetch_add(1, std::memory_order_relaxed);
                lane.finished.store(at + 1, std::memory_order_release);
            }
        }
    }

    void close() {
        desk.latched = desk.held = -1;
        desk.answered = false;
        desk.frozen = nullptr;
        desk.seen = {};
    }

    void lift(Word seen, Lift why) {
        if (step(a.word, seen, Stage::Idle)) Stats::note(a.board.stats.lifted[size_t(why)]);
    }

    void control() {
        const Word word = look();
        if (desk.seen.live() && (!word.live() || word.epoch() != desk.seen.epoch())) close();
        if (word.stage() == Stage::Round) {
            if (desk.seen != word) {
                desk.seen = word;
                if (word.from() != id) (void)a.board.arrive(id, word, clock_ns(), kThreads);
            }
            if (word.from() == id && a.board.all_arrived(word, kThreads)) {
                a.board.allow(a.board.measure(1, word, kThreads));
                if (a.board.turn(word, kThreads)) (void)step(a.word, word, Stage::Seal);
            }
        } else if (word.stage() == Stage::Seal) {
            if (desk.seen != word) {
                desk.seen = word;
                desk.latched = int32_t(word.shard());
                desk.answered = false;
                desk.since = clock_ns();
            }
            if (!desk.answered && debts.empty()) {
                desk.answered = true;
                desk.held = desk.latched;
                if (word.from() == id)
                    a.board.milestone(id, word, clock_ns());
                else
                    (void)a.board.arrive(id, word, clock_ns(), kThreads);
            }
            if (word.from() == id && desk.answered &&
                (fault == ClaimEarly || a.board.all_arrived(word, kThreads)))
                give(word);
            if (rng() % 512 == 0) lift(word, Lift::Deadline);
        } else if (word.stage() == Stage::Adopt && word.to() == id) {
            a.shard.holder = id;
            ++a.shard.moves;
            Stats::note(a.board.stats.moved);
            if (!step(a.word, word, Stage::Idle)) fail("the taker lost the last step");
            close();
        }
        // A deadline or a boundary that read its word long ago.
        if (rng() % 256 == 0) {
            if (remembered.open() && remembered != look()) {
                const uint64_t before = a.board.stats.lifts();
                lift(remembered, Lift::Withdrawn);
                if (remembered.epoch() != look().epoch() && before == a.board.stats.lifts())
                    a.stale_lifts.fetch_add(1, std::memory_order_relaxed);
                // An answer of that epoch, too. It must count for nothing.
                (void)a.board.arrive(id, remembered, clock_ns(), kThreads);
            }
            remembered = look();
        }
    }

    void give(Word word) {
        if (!desk.frozen) {
            desk.frozen = reinterpret_cast<tomo::Shard*>(1);
            for (uint32_t from = 0; from < kThreads; ++from)
                captured[from] = a.lanes[id][from].posted.load(std::memory_order_acquire);
        }
        for (uint32_t from = 0; from < kThreads; ++from)
            if (int32_t(a.lanes[id][from].finished.load(std::memory_order_acquire) - captured[from]) < 0)
                return;
        if (fault == BlindClaim)
            a.word.store(word.at(Stage::Surrender).bits());
        else if (!step(a.word, word, Stage::Surrender))
            return;
        a.shard.holder = kThreads;  // nobody
        a.route.store(word.to(), std::memory_order_release);
        if (rng() % 8 == 0) std::this_thread::yield();
        if (!step(a.word, word.at(Stage::Surrender), Stage::Adopt)) fail("the giver lost its claim");
    }

    void install() {
        std::lock_guard<std::mutex> lock(a.shape);
        const Word last = look();
        if (last.live()) return;
        const uint32_t from = a.route.load(std::memory_order_relaxed), to = rng() % kThreads;
        if (from == to) return;
        const Word round(last.epoch() + 1, 3, from, to, Stage::Round);
        a.board.open(round, clock_ns());
        Stats::note(a.board.stats.installed);
        a.word.store(round.bits(), std::memory_order_seq_cst);
    }

    void run() {
        while (!a.quiet.load(std::memory_order_acquire)) {
            const bool stop = a.stop.load(std::memory_order_relaxed);
            if (!stop && rng() % 4 == 0) {
                debts.push_back(++next * kThreads + id);
                a.owed.fetch_add(1, std::memory_order_relaxed);
            }
            post_debts();
            owner_pass();
            control();
            if (!stop && rng() % 16 == 0) install();
            if (stop && id == 0 && !look().live() && a.owed.load() == a.settled.load())
                a.quiet.store(true, std::memory_order_release);
            if (rng() % 32 == 0) std::this_thread::yield();
        }
        a.left.fetch_add(1);
    }
};

void word_layout() {
    const Word word(Word::kLastEpoch, 255, 127, 126, Stage::Adopt);
    if (word.epoch() != Word::kLastEpoch || word.shard() != 255 || word.from() != 127 ||
        word.to() != 126 || word.stage() != Stage::Adopt || word.at(Stage::Idle).live() ||
        word.at(Stage::Idle).epoch() != word.epoch())
        fail("the word loses a field");
    for (Stage stage : {Stage::Idle, Stage::Surrender, Stage::Adopt})
        if (word.at(stage).open()) fail("a lift could win after the claim");
}

// K.L2: only a participant or a finished drain of this very epoch moves the deadline.
void deadline_rules() {
    static Board board;
    const Word round(5, 3, 0, 1, Stage::Round), seal = round.at(Stage::Seal);
    board.open(round, 1000);
    for (uint32_t tid = 1; tid < 4; ++tid) {
        const auto got = board.arrive(tid, round, 1000 + tid * 2000000, 4);
        if ((got == Board::Arrival::Last) != (tid == 3)) fail("the last answer rings the giver");
    }
    // Every step renews the deadline, so the allowance is the longest single step: here a peer's answer.
    if (board.measure(1000000, round, 4) != 6000000) fail("allowance = the longest step anybody took");
    if (board.measure(8000000, round, 4) != 8000000) fail("the giver's own step counts");
    board.longest_pass(2, 7000000);
    if (board.measure(1000000, round, 4) != 7000000) fail("the longest pass of a peer counts");
    board.expired(9000000);
    if (board.measure(1000000, round, 4) != 18000000) fail("a lifted attempt did not buy more time");
    board.expired(0);
    if (board.measure(1000000, round, 4) != 7000000) fail("a success did not end the back-off");
    if (board.measure(0, Word(4, 3, 0, 1, Stage::Round), 4) != Board::kTickNs)
        fail("an allowance below one tick");
    board.allow(7000000);
    if (!board.turn(round, 4) || board.turn(round, 4)) fail("one full round makes one seal");
    const uint64_t since = 20000000;
    if (board.deadline(since, seal, 4) != 27000000) fail("round answers do not extend a seal");
    if (board.arrive(2, round, 90000000, 4) != Board::Arrival::Stale || board.all_arrived(seal, 4))
        fail("a late round answer counted");
    if (board.deadline(since, seal, 4) != 27000000) fail("a stale answer moved the deadline");
    if (board.arrive(1, seal, 25000000, 4) != Board::Arrival::Counted ||
        board.deadline(since, seal, 4) != 32000000)
        fail("a participant did not renew the deadline");
    board.milestone(0, seal, 30000000);
    if (board.deadline(since, seal, 4) != 37000000) fail("a finished drain did not renew it");
    const Word later(6, 9, 1, 0, Stage::Seal);
    if (board.deadline(40000000, later, 4) != 47000000) fail("an old answer reached a later epoch");
    // The longest silence of a seal that was completed stands for the next ones, and fades.
    static Board quiet;
    const Word next(7, 3, 0, 1, Stage::Round), shut = next.at(Stage::Seal);
    quiet.open(next, 1000000);
    quiet.sealed(2000000);
    quiet.milestone(0, shut, 3000000);
    quiet.milestone(0, shut, 14000000);  // 11 ms of silence, for whatever reason
    quiet.completed(15000000);
    if (quiet.measure(1000000, next, 4) != 11000000) fail("the silence of a completed seal is forgotten");
    for (unsigned i = 1; i <= 200; ++i) {
        quiet.sealed(i * 100000000ull);
        quiet.completed(i * 100000000ull + 500000);
    }
    if (quiet.measure(1000000, next, 4) != Board::kTickNs) fail("the silence of long ago still counts");
    std::printf("PASS K.L2 deadline follows the epoch's own progress\n");
}
}  // namespace

int main(int argc, char** argv) {
    const char* arm = argc > 1 ? argv[1] : "";
    fault = !std::strcmp(arm, "post-after-answer") ? PostAfterAnswer
            : !std::strcmp(arm, "claim-early")     ? ClaimEarly
            : !std::strcmp(arm, "blind-claim")     ? BlindClaim
                                                   : None;
    word_layout();
    deadline_rules();
    static Arena arena;
    std::vector<std::thread> pool;
    for (uint32_t tid = 0; tid < kThreads; ++tid)
        pool.emplace_back([tid] { Worker(arena, tid).run(); });
    const uint64_t end = clock_ns() + 6000000000ull;
    while (clock_ns() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    arena.stop.store(true);
    const uint64_t limit = clock_ns() + 10000000000ull;
    while (arena.left.load() != kThreads && clock_ns() < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (arena.left.load() != kThreads) fail("work was lost or the word is stuck");
    for (auto& thread : pool) thread.join();
    const auto& stats = arena.board.stats;
    const uint64_t moved = stats.moved.load(), lifted = stats.lifts();
    if (arena.shard.runs != arena.owed.load() || arena.shard.moves != moved)
        fail("work was lost or run twice");
    if (!moved || !lifted || !arena.stale_lifts.load() || !arena.held.load() ||
        !stats.stale_answers.load() || stats.installed.load() != moved + lifted)
        fail("a targeted event never happened");
    std::printf("PASS custody: installed %llu moved %llu lifted %llu work %llu held back %llu "
                "stale lifts refused %llu stale answers ignored %llu\n",
                (unsigned long long)stats.installed.load(), (unsigned long long)moved,
                (unsigned long long)lifted, (unsigned long long)arena.shard.runs,
                (unsigned long long)arena.held.load(), (unsigned long long)arena.stale_lifts.load(),
                (unsigned long long)stats.stale_answers.load());
    return 0;
}
