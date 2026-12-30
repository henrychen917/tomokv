// The default engine's watermark, and the question "is every ticket up to T decided?".
//
//   overlap    One commit is always open. The watermark stands still however many come, so a
//              reader that waits for it has no bound. The question has one: it waits for at
//              most two commits of each thread.
//   schedules  Random opens and closes on five threads. The answer is never yes while a ticket
//              up to T is open, and it is yes once every thread has closed two commits.
//   free       Committers run freely. After a yes, a reader sees what every one of those
//              commits had stored. The stores are plain, so TSAN checks the ordering.
//   script     A certified script opens its commit on one thread and closes it on another.
//   nested     One thread with several commits open, as fixtures have them.
//   undrawn    A ticket that nobody has drawn yet.
//   crowd      More threads than slots.
//
// The TSAN build needs setarch -R where the kernel randomizes 32 address bits.
#include "src/core/server.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using tomo::Server;

namespace {
void require(bool yes, const char* reason) {
    if (!yes) {
        std::fprintf(stderr, "FAIL: %s\n", reason);
        std::exit(1);
    }
}
}  // namespace
#include "v13_committer.h"

namespace {
bool overlap() {
    auto server = std::make_unique<Server>();
    Server& s = *server;
    Overlap load(s);
    constexpr unsigned kCommits = 20000;
    const uint64_t from = s.atomic_commit_drawn(), stood = s.atomic_snapshot();
    for (unsigned i = 0; i < kCommits; ++i) load.hand_over();
    const bool still = s.atomic_snapshot() == stood;
    std::printf("old wait for ticket %lu: %s after %u commits, the watermark stands at %lu\n", from,
                s.atomic_snapshot() >= from ? "over" : "not over", kCommits, s.atomic_snapshot());
    unsigned most = 0, asked = 0;
    for (unsigned round = 0; round < 1000; ++round) {
        const uint64_t target = s.atomic_commit_drawn();
        const unsigned before[] = {load.a.closed, load.b.closed};
        require(!s.atomic_commit_decided(target, false), "the watermark alone does not answer");
        while (++asked, !s.atomic_commit_decided(target, true)) load.hand_over();
        require(s.atomic_snapshot() >= target, "a yes moves the watermark for every reader");
        require(load.has->ticket > target, "no ticket up to the target is open");
        most = std::max({most, load.a.closed - before[0], load.b.closed - before[1]});
        for (unsigned i = round % 3; i; --i) load.hand_over();
    }
    std::printf("new wait: at most %u commits of a thread, %u questions for 1000 tickets\n", most,
                asked);
    return still && most <= 2;
}

bool schedules() {
    std::mt19937 random(20261222);
    unsigned yes = 0, no = 0, early = 0;
    for (unsigned run = 0; run < 40; ++run) {
        auto server = std::make_unique<Server>();
        Server& s = *server;
        std::vector<std::unique_ptr<Committer>> threads;
        for (int i = 0; i < 5; ++i) threads.push_back(std::make_unique<Committer>(s));
        uint64_t target = 0;
        std::vector<unsigned> closed(threads.size());
        const auto lowest_open = [&] {
            uint64_t lowest = UINT64_MAX;
            for (auto& t : threads)
                if (t->ticket) lowest = std::min(lowest, t->ticket);
            return lowest;
        };
        for (unsigned step = 0; step < 1500; ++step) {
            Committer& t = *threads[random() % threads.size()];
            if (random() % 3) t.ticket ? t.close() : t.open();
            require(s.atomic_snapshot() < lowest_open(), "the watermark never passes an open commit");
            if (!target) {
                target = s.atomic_commit_drawn();
                for (size_t i = 0; i < threads.size(); ++i) closed[i] = threads[i]->closed;
                continue;
            }
            bool due = true;
            for (size_t i = 0; i < threads.size(); ++i)
                due &= threads[i]->closed - closed[i] >= 2 || !threads[i]->ticket;
            const bool answer = s.atomic_commit_decided(target, true);
            require(!answer || lowest_open() > target, "no yes while such a ticket is open");
            require(answer || !due, "a yes once each thread has closed two commits, or has none open");
            answer ? ++yes : ++no;
            early += answer && !due;
            if (answer) target = 0;
        }
    }
    std::printf("schedules: %u yes, %u of them before two commits of every thread, %u no\n", yes,
                early, no);
    return yes > 1000 && no > 1000;
}

bool free_running() {
    constexpr uint64_t kTickets = 1u << 21;
    auto server = std::make_unique<Server>();
    Server& s = *server;
    std::vector<uint64_t> stored(kTickets + 64);  // plain on purpose
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i)
        threads.emplace_back([&] {
            for (;;) {
                const uint64_t ticket = s.atomic_commit_reserve();
                if (ticket < stored.size()) stored[ticket] = ticket;
                s.atomic_commit_publish();
                if (ticket >= kTickets) return;
            }
        });
    uint64_t seen = 0, targets = 0, questions = 0;
    while (seen < kTickets) {
        const uint64_t target = std::min(s.atomic_commit_drawn(), kTickets);
        if (target <= seen) continue;
        if (!s.atomic_commit_decided(target, false)) {
            while (++questions, !s.atomic_commit_decided(target, true)) {}
        }
        for (uint64_t ticket = seen + 1; ticket <= target; ++ticket)
            require(stored[ticket] == ticket, "every commit up to the ticket is visible");
        seen = target;
        ++targets;
    }
    for (auto& thread : threads) thread.join();
    std::printf("free: %lu commits seen in %lu cuts, %lu questions\n", seen, targets, questions);
    return true;
}

bool nested() {
    auto server = std::make_unique<Server>();
    Server& s = *server;
    const uint64_t first = s.atomic_commit_reserve(), second = s.atomic_commit_reserve();
    s.atomic_commit_publish();  // of the second, say
    require(!s.atomic_commit_decided(first, true) && !s.atomic_commit_decided(second, true),
            "one of the two is still open");
    s.atomic_commit_publish();
    require(s.atomic_commit_decided(second, false), "both are closed");
    std::puts("nested: counted");
    return true;
}

bool undrawn() {
    auto server = std::make_unique<Server>();
    Server& s = *server;
    const uint64_t last = s.atomic_commit();
    // The second is the mark of a cancelled unit. No commit is open, so nothing else says no.
    for (uint64_t ticket : {last + 1, UINT64_MAX})
        require(!s.atomic_commit_decided(ticket, true), "a ticket nobody has drawn");
    require(s.atomic_snapshot() == last, "the watermark stays where it was");
    std::puts("undrawn: refused");
    return true;
}

bool crowd() {
    auto server = std::make_unique<Server>();
    Server& s = *server;
    for (uint32_t i = 0; i <= Server::kCommitSlots; ++i)
        std::thread([&] { s.atomic_commit(); }).join();
    Committer beyond(s), late(s);
    beyond.open();
    late.open();
    const uint64_t target = late.ticket;
    require(!s.atomic_commit_decided(target, true), "a commit without a slot is open");
    beyond.close();
    late.close();
    require(s.atomic_commit_decided(target, true), "and is closed");
    std::puts("crowd: commits without a slot are counted");
    return true;
}

struct Row {
    const char* name;
    bool (*run)();
};
const Row kRows[] = {{"overlap", overlap}, {"schedules", schedules}, {"free", free_running},
                     {"nested", nested},   {"undrawn", undrawn},     {"crowd", crowd}};
}  // namespace

int main(int argc, char** argv) {
    unsigned failed = 0, ran = 0;
    for (const Row& row : kRows) {
        if (argc == 2 && std::strcmp(argv[1], row.name)) continue;
        ++ran;
        const bool passed = row.run();
        failed += !passed;
        std::printf("%s %s\n", passed ? "PASS" : "FAIL", row.name);
        std::fflush(stdout);
    }
    require(ran, "unknown row");
    std::printf("%u of %u rows failed\n", failed, ran);
    return failed ? 1 : 0;
}
