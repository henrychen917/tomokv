// Independent clocks for arrival and device return. No sleep-based assertions.
#include "src/persist/recovery_stream.h"
#include "src/persist/storage_io.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <deque>
#include <set>
#include <random>
#include <thread>

using namespace tomo;
namespace {
void service() {
    storage::Window w;
    // Two arrivals 10 ns apart and 100 ns until the first completion.
    // Repeated observations of a full device are never completions.
    w.observe(10, 80, false);
    w.observe(20, 80, false);
    auto first = w.issue(160, 20, 8);
    assert(w.full() && w.credit() == 1 && !w.rounds);
    w.complete(first, 120, true);
    assert(w.credit() == 2 && w.rounds == 1);
    auto pair = [&](uint64_t now, uint64_t elapsed, bool blocked) {
        w.observe(now, 160, blocked);
        auto a = w.issue(160, now, 8);
        auto b = w.issue(160, now, 8);
        assert(w.full());
        w.complete(b, now + elapsed, true);
        assert(w.full() && w.credit() == 2);
        w.complete(a, now + elapsed, true);
    };
    pair(150, 90, true);
    assert(w.credit() == 4 && w.rounds == 2);
    // Better rate, rising age. The slowest head rules out another trial.
    storage::Ticket tickets[4];
    w.observe(250, 640, true);
    for (auto& t : tickets) t = w.issue(160, 350, 8);
    for (auto t : tickets) w.complete(t, 400, true);
    assert(w.credit() == 2 && w.hold && w.completed_bytes == 1120);
    pair(500, 20, true);
    assert(w.credit() == 2 && w.hold);
    pair(600, 30, false);
    assert(w.credit() == 1 && !w.hold);
    const auto rounds = w.rounds;
    w.observe(650, 100, true);
    w.complete(w.issue(100, 650, 8), 670, false);
    assert(w.credit() == 1 && w.rounds == rounds && !w.full());
    w.restart();
    w.observe(1000, 80, false);
    w.observe(1200, 80, false);
    w.complete(w.issue(160, 1200, 8), 1210, true);
    assert(w.credit() == 1);  // sparse arrivals
    std::puts("PASS arrivals, complete rounds, stalled head, rising wait, hold, cancel, thin");
}

void funding() {
    constexpr uint64_t frame = 65536;
    auto price = [](uint64_t room, unsigned vectors, unsigned bytes) {
        return storage::Limits::derive({room, vectors, bytes}, 8, 16, frame, 256, 80);
    };
    auto wide = price(1ull << 34, 11, UINT32_MAX);
    assert(wide.frames == 5 && wide.depth == storage::slots);
    auto few = price(1ull << 34, 1024, 3 * frame);
    assert(few.frames == 3 && few.depth == storage::slots);
    const auto one = price(1ull << 34, 2, frame);
    const auto minimum = (one.fixed + one.per_depth) * (1 + storage::streams);
    const auto tight = price(minimum, 1024, UINT32_MAX);
    assert(tight.frames == 1 && tight.depth == 1);
    // Below that a stream still has its one frame, and no budget beside it. It never fails to start.
    for (const auto& least : {price(minimum - 1, 1024, UINT32_MAX), price(0, 1024, UINT32_MAX),
                              price(1ull << 34, 1, UINT32_MAX), price(1ull << 34, 2, 0)})
        assert(least.frames == 1 && least.depth == 1 && !least.payload_limit);
    assert(storage::streams * tight.share < minimum);
    assert(wide.fixed + wide.per_depth * wide.depth <= wide.share);
    assert(wide.payload_limit < wide.share);
    auto a = std::make_shared<storage::Account>(tight.payload_limit);
    const auto used = a->limit - frame;
    storage::Charge builder;
    builder.set(a, used);
    assert(!a->over());
    {
        // The budget is no wall: what is allocated is recorded, and over() tells the next writer
        // to wait. A frame is priced again when it is sealed, up or down.
        storage::Charge control, extra;
        control.set(a, frame);
        assert(a->over() && a->peak == a->limit);
        extra.set(a, 1);
        assert(a->used == a->limit + 1 && a->peak == a->limit + 1 && extra.bytes() == 1);
        control.set(a, frame / 2);
        assert(a->used == used + frame / 2 + 1 && a->peak == a->limit + 1 && !a->over());
        control.set(a, frame);
        assert(a->over());
    }
    assert(a->used == used && !a->over());
    a->limit.store(used);  // the machine has less now: the same bytes are over the budget
    assert(a->over());
    std::weak_ptr<storage::Account> retired = a;
    a.reset();
    assert(!retired.expired());  // an old generation can still own the builder
    std::printf("PASS byte and IOV caps, budget without refusal, minimum combined room=%llu, retained charge=%llu\n",
                (unsigned long long)minimum, (unsigned long long)used);
}

// What the rule gives on other machines (see docs/CONSTANTS.md): the memory that is available,
// the workers and shards that the server would start with, and the real price of a log frame.
void machines() {
    struct Machine {
        const char* name;
        double available_mb;
        uint32_t workers;
    };
    constexpr double GB = 1024;
    const Machine list[] = {
        {"M1 EPYC 9754, 125 GB, 100 GB available, 64 workers", 100 * GB, 64},
        {"M2 desktop, 32 GB, 24 GB available", 24 * GB, 16},
        {"M3 laptop, 16 GB, 8 GB available", 8 * GB, 14},
        {"M4 two sockets, 128 GB, 100 GB available", 100 * GB, 56},
        {"M5 ARM, 128 GB, 110 GB available", 110 * GB, 64},
        {"M6 VM, 8 GB, 5 GB available", 5 * GB, 4},
        {"M7 container of 512 MB, 400 MB left", 400, 2},
        {"M7 the same, 100 MB left", 100, 2},
        {"M7 the same, 10 MB left", 10, 2},
        {"M8 board, 4 GB, 2 GB available", 2 * GB, 4},
        {"M9 768 GB, 700 GB available", 700 * GB, 128},
        {"M9 the same, 1 GB left", 1 * GB, 128},
    };
    constexpr uint64_t frame = 147624;  // kChunkCost of a build of this day; the ratio is what counts
    std::puts("  room for records that wait for the log: budget, and how much is staged at 10 MB/s and "
              "2 GB/s of disk");
    for (const auto& m : list) {
        const uint64_t available = uint64_t(m.available_mb * 1024 * 1024);
        const auto l = storage::Limits::derive({available, 1024, 0x7ffff000}, m.workers, m.workers * 8,
                                               frame, 256, 80);
        assert(l.frames >= 1 && l.depth >= 1 && l.payload_limit <= available / 3);
        const double mb = l.payload_limit / 1048576.0;
        std::printf("  %-52s %9.1f MB = %4.1f%%, %7.0f s, %6.1f s\n", m.name, mb,
                    100.0 * l.payload_limit / available, mb / 10, mb / 2048);
    }
    std::puts("PASS the log starts and has a budget on every machine of the list");
}

// Streams of records of all sizes, cut into frames at any place and mixed in one file, come back whole,
// in order, and with little more in memory than the largest record.
void recovery() {
    std::mt19937 random(13);
    const auto pick = [&](uint32_t n) { return uint32_t(random() % n); };
    for (unsigned round = 0; round < 60; ++round) {
        const uint32_t count = 1 + pick(9), most = round % 3 ? 300 : 200'000;
        std::vector<std::vector<std::vector<uint8_t>>> records(count);
        std::vector<std::vector<uint8_t>> streams(count);
        for (uint32_t s = 0; s < count; ++s)
            for (uint32_t i = 0, n = pick(400); i < n; ++i) {
                std::vector<uint8_t> record(8 + pick(i % 50 ? 200 : most));
                for (auto& byte : record) byte = uint8_t(random());
                snapshot_put_u64(record.data(), record.size());
                streams[s].insert(streams[s].end(), record.begin(), record.end());
                records[s].push_back(std::move(record));
            }
        // The file: frames of the streams in any order, with bytes between them that belong to nobody.
        std::vector<uint8_t> file(pick(100));
        std::vector<FrameIndex> frames(count);
        std::vector<size_t> done(count);
        FrameIndex::Mark mark{};
        for (uint32_t left = count; left;) {
            const uint32_t s = pick(count);
            if (done[s] > streams[s].size()) continue;
            const size_t rest = streams[s].size() - done[s];
            const size_t n = std::min<size_t>(rest, 1 + pick(round % 2 ? 500 : kSnapshotChunkBytes));
            if (!rest) {
                done[s] = SIZE_MAX;
                --left;
                continue;
            }
            // A frame that is taken back leaves no trace.
            mark = frames[s].mark();
            frames[s].add(file.size() + 7, 12345);
            frames[s].cut(mark);
            if (pick(4) == 0) file.resize(file.size() + pick(3000));
            frames[s].add(file.size(), n);
            file.insert(file.end(), streams[s].begin() + ptrdiff_t(done[s]),
                        streams[s].begin() + ptrdiff_t(done[s] + n));
            done[s] += n;
        }
        char path[] = "build/recovery-stream-XXXXXX";
        const int fd = ::mkstemp(path);
        assert(fd >= 0 && ::unlink(path) == 0);
        assert(::write(fd, file.data(), file.size()) == ssize_t(file.size()));
        RecoveryStreams plan;
        plan.file = std::make_shared<const RecoveryFile>(fd);
        plan.frames = frames;
        for (uint32_t s = 0; s < count; ++s) assert(plan.frames[s].bytes() == streams[s].size());
        // A window over the whole file gives the same bytes, whatever is asked for.
        RecoveryWindow window(*plan.file, file.size());
        for (uint64_t at = 0; at < file.size();) {
            const size_t n = std::min<uint64_t>(1 + pick(pick(5) ? 200 : 150'000), file.size() - at);
            assert(!std::memcmp(window.view(at, n), file.data() + at, n));
            at += pick(3) ? n : n / 2 + 1;
        }
        struct Records {
            const std::vector<std::vector<uint8_t>>& want;
            uint64_t wanted_of;  // how much of a record has to come in one piece
            size_t next = 0;
            bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
                total = snapshot_get_u64(h);
                wanted = std::min(total, wanted_of);
                return true;
            }
            bool record(const uint8_t* bytes, uint64_t total) {
                assert(total == want[next].size());
                assert(!std::memcmp(bytes, want[next].data(), std::min<uint64_t>(total, wanted_of)));
                ++next;
                return true;
            }
        };
        std::vector<uint32_t> which;
        std::deque<Records> readers;
        std::deque<RecordAssembler<8>> assemblers;
        for (uint32_t s = 0; s < count; ++s) {
            which.push_back(s);
            readers.push_back({records[s], round % 4 ? UINT64_MAX : 8});
            assemblers.emplace_back();
        }
        std::string error;
        assert(plan.feed(which, [&](size_t i, const uint8_t* bytes, uint64_t length) {
            return assemblers[i].feed(bytes, length, readers[i]);
        }, error));
        for (uint32_t s = 0; s < count; ++s)
            assert(readers[s].next == records[s].size() && assemblers[s].whole());
        // A stream that ends early says where.
        RecordAssembler<8> cut;
        Records reader{records[0], UINT64_MAX};
        if (!records[0].empty()) {
            const auto& first = records[0][0];
            assert(cut.feed(first.data(), 5, reader) && cut.in_header() && !cut.whole());
            if (first.size() > 9) {
                assert(cut.feed(first.data() + 5, 4, reader) && !cut.in_header() && !cut.whole());
            }
        }
    }
    TicketSet tickets;
    assert(tickets.empty() && tickets.insert(64) && !tickets.insert(64) && tickets.insert(63));
    assert(tickets.count(63) && tickets.count(64) && !tickets.count(65) && tickets.size() == 2);
    std::puts("PASS recovery: records of every size through frames of every size, one pass over the file");
}

void channel() {
    struct Frame {
        std::vector<uint8_t> bytes;
        size_t sequence;
    };
    storage::Channel<Frame, 1024> q;
    LoopSignals sig{};
    const std::atomic<uint32_t> credit{2};
    constexpr unsigned count = storage::slots * storage::slots;
    auto publish = [&](size_t i) {
        auto frame = std::make_unique<Frame>();
        frame->bytes.reserve(1024);  // charge capacity even for one byte
        frame->bytes.push_back(uint8_t(i));
        return q.offer(frame.get(), sig, credit, [&] {
            frame->sequence = i;
            frame.release();
        });
    };
    assert(publish(0) && publish(1) && !publish(2));
    std::thread reader([&] {
        for (size_t i = 0; i < count; ++i) {
            Frame* f = nullptr;
            while (!q.recv(f)) std::this_thread::yield();
            assert(f->sequence == i && f->bytes[0] == uint8_t(i));
            delete f;
            q.retire();
        }
    });
    for (size_t n = 2; n < count; ++n)
        while (!publish(n)) std::this_thread::yield();
    reader.join();
    assert(q.quiesced() && !q.depth() && q.peak == 2 * (1024 + sizeof(Frame)));
    std::printf("PASS concurrent capacity accounting, peak=%llu, transfers=%u\n",
                (unsigned long long)q.peak, count);
}

// The line of a shard: order, both ends, units that keep their place when they are refused.
void line() {
    struct Unit {
        int id;
        std::unique_ptr<Unit> after;
        Unit* last = nullptr;
    };
    storage::Line<Unit> l;
    static_assert(sizeof(l) == sizeof(void*));
    assert(l.empty() && !l.back() && !l.pop());
    for (int i = 0; i < 4; ++i) {
        l.push(std::make_unique<Unit>(Unit{i, nullptr}));
        assert(l.back()->id == i);
    }
    std::vector<int> seen;
    const auto take = [&](std::unique_ptr<Unit>& u) {
        seen.push_back(u->id);
        u.reset();
        return true;
    };
    assert(l.pass(take) && !l.pass([](auto& u) { return u->id != 1; }) && l.back()->id == 3);
    l.push(std::make_unique<Unit>(Unit{4, nullptr}));
    while (!l.empty()) assert(l.pass(take));
    assert((seen == std::vector<int>{0, 1, 2, 3, 4}) && !l.back());
    // One alone that is refused is first and last again.
    l.push(std::make_unique<Unit>(Unit{9, nullptr}));
    assert(!l.pass([](auto&) { return false; }) && l.back()->id == 9);
    // A long line goes without recursion.
    for (int i = 0; i < 1 << 20; ++i) l.push(std::make_unique<Unit>(Unit{i, nullptr}));
    std::puts("PASS line: order, a refused unit keeps its place, a million units end without recursion");
}

// A refused producer sleeps until it is woken. Whatever the timing, somebody wakes it: a run that
// loses one wake hangs here. A record of several frames uses the credit up as a whole.
void waiting() {
    struct Frame {
        std::vector<uint8_t> bytes;
        std::unique_ptr<Frame> next;
        size_t sequence = 0;
    };
    storage::Channel<Frame, 1024> q;
    LoopSignals sig{};
    const std::atomic<uint32_t> credit{2};
    std::atomic<uint32_t> bell{0};
    constexpr size_t count = 200000;
    std::atomic<uint64_t> sleeps{0};
    std::thread producer([&] {
        for (size_t i = 0; i < count; ++i) {
            auto unit = std::make_unique<Frame>();
            unit->sequence = i;
            unit->bytes.reserve(1024);
            if (i % 7 == 0) {
                unit->next = std::make_unique<Frame>();
                unit->next->bytes.reserve(5 * 1024);
            }
            for (;;) {
                const uint32_t heard = bell.load();
                if (q.offer(unit.get(), sig, credit, [&] { unit.release(); })) break;
                // Neither waiting nor rung: the word has been claimed and the bell comes. Look again.
                if (q.waiting()) {
                    ++sleeps;
                    bell.wait(heard);
                }
            }
        }
    });
    for (size_t i = 0; i < count;) {
        Frame* f = nullptr;
        if (!q.recv(f)) continue;
        assert(f->sequence == i++);
        delete f;
        q.retire();
        if (q.claim_waiter()) {
            ++bell;
            bell.notify_one();
        }
    }
    producer.join();
    assert(!q.depth() && q.quiesced());
    std::printf("PASS refused producers sleep and are woken: %llu sleeps in %zu units\n",
                (unsigned long long)sleeps.load(), count);
}

// More credit is room as well. The writer takes nothing here, its writes only return: whatever the timing, a
// producer that was refused looks at the new credit, or it is woken. If it did neither, this would hang.
void more_credit() {
    struct Frame {
        std::vector<uint8_t> bytes;
    };
    LoopSignals sig{};
    constexpr uint32_t turns = 3000, most = 32;
    std::atomic<uint64_t> sleeps{0};
    for (uint32_t turn = 0; turn < turns; ++turn) {
        storage::Channel<Frame, 1024> q[1];
        storage::Window window;
        std::atomic<uint32_t> bell{0}, posted{0};
        std::thread producer([&] {
            for (uint32_t i = 0; i < most; ++i) {
                auto frame = std::make_unique<Frame>();
                frame->bytes.reserve(1024);
                for (;;) {
                    const uint32_t heard = bell.load();
                    if (q[0].offer(frame.get(), sig, window.depth, [&] { frame.release(); })) break;
                    if (q[0].waiting()) {
                        ++sleeps;
                        bell.wait(heard);
                    }
                }
                posted.store(i + 1);
            }
        });
        uint64_t now = 1;
        for (uint32_t depth = 1; depth < most; depth *= 2) {
            while (posted.load() < depth) std::this_thread::yield();
            for (uint32_t pause = (turn * 7 + depth) % 97; pause; --pause) __builtin_ia32_pause();
            // One circulation, each a little better than the last one, with a producer that was refused.
            storage::Ticket out[most];
            for (uint32_t i = 0; i < depth; ++i) out[i] = window.issue(1024, now, most);
            window.pressured = true;
            for (uint32_t i = 0; i < depth; ++i) window.complete(out[i], now + 1000, true);
            now += 2000;
            assert(window.credit() == 2 * depth && window.raised);
            storage::tell_credit(window, q, 1, [&](uint32_t) {
                ++bell;
                bell.notify_one();
            });
            assert(!window.raised);
        }
        producer.join();
        for (Frame* f = nullptr; q[0].recv(f); q[0].retire()) delete f;
    }
    std::printf("PASS more credit reaches a producer that was refused, %llu sleeps\n",
                (unsigned long long)sleeps.load());
}

// The age of an owner's oldest record that is still owed, against the list of all its frames: whatever the
// pattern of writes, of waits in a line and of steps of the log, a hold is never late, and at most an
// eighth of the bound early. A held owner posts no more.
void owed() {
    std::mt19937_64 random(7);
    uint64_t holds = 0, earliest = 0, steps = 0;
    constexpr uint64_t bound = 8000;
    for (unsigned round = 0; round < 2000; ++round) {
        storage::Owed log;
        std::atomic<uint64_t> covered{0};
        std::deque<std::pair<uint64_t, uint64_t>> all;  // since, place
        uint64_t now = 100000, place = 0;
        const uint64_t gap = 1 + random() % (round % 2 ? 300 : 6000), log_step = 2 + random() % 40;
        bool late = false;
        for (unsigned step = 0; step < 300; ++step, ++steps) {
            now += random() % gap;
            if (!late && random() % 4) {
                // One in eight stood in the line of its shard before it was posted.
                const uint64_t since = random() % 8 ? now : now - random() % (bound / 2);
                place += 1 + random() % 5;
                log.note(since, place, bound);
                all.emplace_back(since, place);
            }
            if (!(random() % log_step) && !all.empty()) {
                covered = all[random() % all.size()].second;
                while (!all.empty() && all.front().second <= covered) all.pop_front();
            }
            uint64_t oldest = now;
            for (const auto& frame : all) oldest = std::min(oldest, frame.first);
            const bool before = late;
            late = log.late(now, bound, covered);
            assert(late || now - oldest <= bound);
            if (late) earliest = std::max(earliest, bound - std::min(bound, now - oldest));
            holds += late && !before;
            assert(late == log.older(now, bound) && (all.empty() || log.any()));
        }
        log.forget();
        assert(!log.any() && !log.older(now + 9 * bound, bound));
    }
    assert(holds > 1000 && earliest <= bound / 8);
    std::printf("PASS the age of the oldest record: %llu holds in %llu steps, none late, the earliest by "
                "%.1f %% of the bound\n", (unsigned long long)holds, (unsigned long long)steps,
                100.0 * earliest / bound);

    // What is staged is worth as much time as the writes say that had more behind them, and any that took long. One
    // that took all there was has to take three times as long, a sync and a failed write say nothing.
    storage::LogWindow w;
    constexpr uint64_t ms = 1000000, slow = storage::LogWindow::noticeable;
    uint64_t at = 1000 * ms;
    const auto turn = [&](uint64_t charged, uint64_t ns, bool more, bool ok = true) {
        w.observe(at, 100, !more);  // that somebody was refused once is no sign of it
        w.more = more;
        const bool sure = w.left || w.behind || more;
        const auto t = w.launch(100, charged, at, 1);
        assert(w.began == at);
        // Under way for that long already: the pace is not better than that, and before not than any so far.
        const uint64_t count = sure ? slow : storage::LogWindow::hiccup;
        assert(w.pace_now(at + slow - 1) == w.pace);
        assert(w.pace_now(at + count) ==
               std::min<uint64_t>({w.pace, w.shown, storage::LogWindow::per_second(charged, count)}));
        if (!sure) assert(w.pace_now(at + count - 1) == std::min<uint64_t>(w.pace, w.shown));
        at += ns;
        w.complete(t, at, ok);
        assert(!w.began && w.pace_now(at + 99 * ns) == w.pace);
    };
    assert(w.pace == UINT64_MAX);
    turn(300, ms, true);  // at once, however little it was
    assert(w.pace == UINT64_MAX);
    turn(300, ms, false);  // the end of that
    turn(3000, ms, false);  // the best so far, for want of any other
    assert(w.pace == UINT64_MAX && w.shown == 3'000'000);
    turn(300, storage::LogWindow::hiccup - 1, false);
    assert(w.pace == UINT64_MAX && w.shown == 3'000'000);
    turn(500000, 100 * ms, true);
    assert(w.pace == 5'000'000);
    turn(300, ms, false);
    turn(0, 500 * ms, false);
    turn(300, 500 * ms, false, false);
    assert(w.pace == 5'000'000);
    turn(4000, ms, false);
    assert(w.pace == 5'000'000);
    turn(8000, ms, false);  // better all the same
    assert(w.pace == 8'000'000 && w.shown == 8'000'000);
    // One long write is a guess. The next better one refutes it, and a measure takes its place.
    turn(100000, 100 * ms, false);
    assert(w.pace == 1'000'000 && w.guessed);
    turn(3000, ms, false);
    assert(w.pace == UINT64_MAX && !w.guessed);
    turn(100000, 100 * ms, false);
    turn(80000, 20 * ms, true);
    assert(w.pace == 4'000'000 && !w.guessed);
    // Short writes one behind the other say it together, with the time between them, as long as each leaves
    // something: a log that many workers write faster than its one worker can take, on whatever device. One that
    // takes all there is ends them, and then it does not matter when the next one comes.
    w.restart();
    const auto writes = [&](unsigned n, uint64_t charged) {
        while (n--) {
            turn(charged, ms, true);
            at += ms;
        }
    };
    writes(5, 4000);
    assert(w.pace == UINT64_MAX);
    turn(4000, ms, false);
    assert(w.pace == storage::LogWindow::per_second(24000, 11 * ms));
    w.restart();
    writes(4, 4000);
    turn(4000, ms, false);
    at += 100 * ms;
    writes(5, 4000);
    assert(w.pace == UINT64_MAX);
    turn(4000, ms, true);
    assert(w.pace == storage::LogWindow::per_second(24000, 11 * ms));
    at += ms;
    // What else its worker does counts up to 10 ms. Beyond that it is away: nobody is held for the pace then, and
    // it does not count.
    w.restart();
    turn(4000, ms, true);
    at += 8 * ms;
    turn(4000, ms, true);
    assert(w.pace == storage::LogWindow::per_second(8000, 10 * ms));
    w.restart();
    for (int i = 0; i < 9; ++i) turn(4000, ms, true), at += 300 * ms;
    assert(w.pace == UINT64_MAX && w.busy == 9 * ms);
    turn(4000, ms, true);
    assert(w.pace == storage::LogWindow::per_second(40000, 10 * ms));
    at += ms;
    // Then each 10 ms change a tenth of it, since a worker does much else in one of them and nothing in the next.
    const auto near = [&](uint64_t rate) { return w.pace > rate - rate / 50 && w.pace < rate + rate / 50; };
    const uint64_t before = w.pace;
    writes(6, 400000);
    assert(w.pace > before && w.pace < 25'000'000);
    writes(600, 400000);
    assert(near(200'000'000));
    writes(600, 4000);
    assert(near(2'000'000));
    // A worker that comes every 50 ms and takes all: so little was there, and not so slow is the log.
    for (int i = 0; i < 20; ++i) turn(4000, ms, false), at += 50 * ms;
    w.restart();
    for (int i = 0; i < 100; ++i) turn(400, ms, false), at += 50 * ms;
    assert(w.pace == UINT64_MAX && w.pace_now(at) == UINT64_MAX);
    // As long as more is staged than the log writes in 10 ms it is behind, whatever a single write leaves, and what
    // it does counts from 10 ms on. Afterwards one write shows what the device can do.
    turn(2'000'000, 1000 * ms, true);
    assert(w.pace == 2'000'000);
    turn(2000, ms, false);
    w.settle_room(at, 500 * ms, 1000000);
    for (int i = 0; i < 600; ++i) {
        turn(4000, ms, false);
        w.settle_room(at, 500 * ms, 1000000);
        at += ms;
    }
    assert(near(4'000'000) && w.behind);
    w.settle_room(at, 500 * ms, 10000);
    turn(8000, ms, false);
    assert(w.pace == 8'000'000 && !w.behind);
    // For half a second it was not behind: it has no pace.
    for (int i = 0; i < 400; ++i) {
        turn(10, ms, false);
        w.settle_room(at, 500 * ms, 0);
        assert(w.pace == 8'000'000);
    }
    for (int i = 0; i < 200; ++i) {
        turn(10, ms, false);
        w.settle_room(at, 500 * ms, 0);
    }
    assert(w.pace == UINT64_MAX);
    // A write that ends in a sync is a write no longer.
    turn(1000000, 1000 * ms, true);
    assert(w.pace == 1'000'000);
    turn(1000, ms, false);
    w.restart();
    turn(1000000, 1000 * ms, true);
    w.observe(at, 100, true);
    auto linked = w.launch(100, 1000, at, 1);
    assert(w.pace_now(at + 100 * ms) == 10000);
    w.land(linked, at + 100 * ms, true);
    assert(w.pace == 10000 && !w.began && w.pace_now(at + 900 * ms) == 10000);
    w.complete(linked, at + 900 * ms, true);
    assert(w.pace == 10000);
    // Several writes make a round of the device's depth. The time between them is nobody's fault.
    w.restart();
    w.depth = 4;
    for (int i = 0; i < 100; ++i) turn(3000, ms, false), at += 200 * ms;
    assert(w.pace == UINT64_MAX && w.pace_now(at) == UINT64_MAX && w.shown == 3'000'000);
    // Nor what its worker did elsewhere until it saw that the write had ended. What it slept was the device.
    w.restart();
    w.more = false;
    uint64_t idle = 7 * ms;
    const auto seen = [&](uint64_t passes, uint64_t command, uint64_t sleep) {
        w.look(at, idle);
        w.observe(at, 100, false);
        const auto t = w.launch(100, 100000, at, 1);
        for (; passes; --passes) w.look(at += ms, idle);
        at += command + sleep;
        idle += sleep;
        assert(w.away(at, idle) == command);
        w.complete(t, at, true, w.away(at, idle));
        w.look(at, idle);
    };
    seen(1, 90 * ms, 0);
    assert(w.pace == UINT64_MAX && w.shown == storage::LogWindow::per_second(100000, 91 * ms));
    seen(50, 50 * ms, 0);
    assert(w.pace == 2'000'000 && w.guessed);
    seen(1, 90 * ms, 0);  // that long at most, so it can be no better
    assert(w.pace == 2'000'000);
    seen(1, 10 * ms, 0);
    assert(w.pace == UINT64_MAX);
    seen(10, 50 * ms, 40 * ms);
    assert(w.pace == 2'000'000 && w.guessed);
    // Two at once: under way is what has not ended.
    w.restart();
    w.observe(at, 100, false);
    const auto one = w.launch(100, 1000, at, 4), two = w.launch(100, 2000, at + ms, 4);
    assert(w.load == 3000);
    w.complete(one, at + 2 * ms, true);
    assert(w.began == at && w.flying == 1);
    w.complete(two, at + 3 * ms, true);
    assert(!w.began && !w.flying);
    w.restart();
    assert(w.pace == UINT64_MAX);
    std::puts("PASS the pace of the writes, in bytes of what is staged");
}

// The room of a log that is slower than its producers, with the real window: frames of 0.1 ms each, one write at a
// time, a producer that is held while more is staged than the room. `cap`: what one write takes at most.
void overload() {
    constexpr uint64_t us = 1000, ms = 1000 * us, most = 500 * ms, step = 100 * us;
    struct Machine {
        const char* name;
        double offered, device;  // bytes in a second
        double other;            // what the writer's worker does besides, for the time of one write
        uint64_t cap;
        uint64_t burst, pause;  // or 0: all the time
        uint64_t stop = 0;      // for so long the log writes nothing once, as when it turns to its next increment
        uint64_t away = 0;      // for so long the worker is in one command, twice as often as not
        uint64_t stuck = 0;     // staged for good: the parts of a group that nobody decides
    };
    std::mt19937_64 random(11);
    for (const Machine m : {Machine{"one writer behind many workers, small frames", 360e6, 600e6, 1.5, 160000, 0, 0},
                            {"the same, eight times as much offered", 2880e6, 600e6, 1.5, 160000, 0, 0},
                            {"large frames", 6e9, 2e9, .1, 32000000, 0, 0},
                            {"a disk of 10 MB/s", 300e6, 10e6, 0, 32000000, 0, 0},
                            {"a disk of 125 MB/s", 1e9, 125e6, 0, 32000000, 0, 0},
                            {"a file system with 5 ms for each call", 600e6, 32e6, .1, 160000, 0, 0},
                            {"bursts of 0.2 s, one each second", 400e6, 400e6, 1.5, 160000, 200 * ms, 800 * ms},
                            {"a fast disk, much at once and all the time", 4e9, 6e9, .2, 32000000, 0, 0},
                            {"small writes, and none for 0.8 s", 10e6, 600e6, 1.5, 160000, 0, 0, 800 * ms},
                            {"the worker in commands of 50 ms", 200e6, 2e9, .1, 32000000, 0, 0, 0, 50 * ms},
                            {"the same, each write leaves something", 200e6, 2e9, .1, 4000000, 0, 0, 0, 50 * ms},
                            {"in commands of 200 ms, few writes", 1e5, 2e9, .1, 32000000, 0, 0, 0, 200 * ms, 30000000}}) {
        const double most_rate = m.device / (1 + m.other);
        storage::LogWindow w;
        std::deque<std::pair<uint64_t, uint64_t>> queue;  // since, bytes
        storage::Ticket writing{};
        uint64_t now = 1000 * ms, used = m.stuck, peak = 0, done = 0, ends = 0, load = 0, late_sum = 0, late_n = 0;
        uint64_t held_steps = 0, longest = 0, held_since = 0;
        bool hiccup = false;
        uint64_t elsewhere = 0;  // since it last looked
        const uint64_t begin = now, end = now + 12000 * ms, steady = now + 6000 * ms;
        // A second of small writes before, as every server has them.
        for (uint64_t at = now - 1000 * ms; at < now; at += 10 * ms) {
            w.observe(at, 200, false);
            const uint64_t took = 50 * us + uint64_t(200 / m.device * 1e9);
            const auto small = w.launch(200, 200, at, 1);
            w.complete(small, at + took, true);
            w.settle_room(at + took, most, 0);
        }
        for (; now < end; now += step) {
            const uint64_t phase = m.burst ? (now - begin) % (m.burst + m.pause) : 0;
            const bool present = !m.away || (now - begin) % (m.away * 3 / 2) >= m.away;
            const uint64_t looked = w.looked;
            const bool held = now <= looked + w.noticeable && used > w.room(std::min(now, looked), most);
            if (!held) held_since = 0;
            else if (!held_since) held_since = now;
            if (held_since) longest = std::max(longest, now - held_since);
            held_steps += held;
            if (!held && (!m.burst || phase < m.burst)) {
                const uint64_t bytes = uint64_t(m.offered * double(step) / 1e9);
                queue.emplace_back(now, bytes);
                used += bytes;
            }
            peak = std::max(peak, used);
            if (load && now >= ends && present) {
                used -= load;
                if (now >= steady) done += load;
                w.pressured |= random() % 2;  // the depth goes up and down, as with a ring
                w.complete(writing, now, true, elsewhere);
                w.settle_room(now, most, used);
                // Its other work: nothing now, much then.
                ends = now + uint64_t(double(load) / m.device * 1e9 * m.other * double(random() % 2000) / 1000);
                load = 0;
            }
            elsewhere = present ? 0 : elsewhere + step;
            if (present) w.look(now, 0);  // the completions have been taken
            // One long write goes before it, since the device is busy with the same thing.
            const bool stopped = now - begin >= 5000 * ms && now - begin < 5000 * ms + m.stop, last = now - begin >= 4900 * ms;
            if (!load && !queue.empty() && now >= ends && !stopped && present) {
                if (now >= steady) late_sum += now - queue.front().first, ++late_n;
                while (!queue.empty() && load < m.cap) {
                    w.observe(queue.front().first, queue.front().second, false);
                    load += queue.front().second;
                    queue.pop_front();
                }
                w.more = !queue.empty();
                writing = w.launch(load, load, now, 4);
                ends = now + std::max<uint64_t>(step, uint64_t(double(load) / m.device * 1e9));
                if (m.stop && last && !std::exchange(hiccup, true)) ends = now + 40 * ms;
            }
        }
        const double pace = double(done) / (double(end - steady) / 1e9), wait = double(late_sum) / double(late_n) / 1e6;
        std::printf("  %-46s %6.0f of %6.0f MB/s, a frame waits %6.1f ms, at most %7.1f MB staged (%4.0f ms), "
                    "longest hold %4.0f ms, room %3.0f ms\n", m.name, pace / 1e6, most_rate / 1e6, wait, double(peak) / 1e6,
                    double(peak) / most_rate * 1e3, double(longest) / 1e6, double(std::min(most, w.allowed.load())) / 1e6);
        if (m.burst || m.offered < most_rate) {
            assert(m.stop ? longest < 12 * ms : !held_steps);  // the rest of the long write, and nothing in the stop
            continue;
        }
        assert(pace > .9 * most_rate);
        const bool whole = m.cap > uint64_t(m.device * .02);  // a round takes long: the device sets the time
        assert(wait < (whole ? 600 : 40));
        assert(double(peak) < 1.4 * most_rate * .5 + 2 * std::sqrt(double(m.offered) * 160000));
    }
    std::puts("PASS a log that is behind works at its pace, with a short queue where that costs nothing");
}

void ahead() {
    std::mt19937_64 random(5);
    uint64_t steps = 0, widest = 0;
    for (const uint64_t width : {1, 63, 64, 65, 1000, 300000}) {
        storage::Ahead ring;
        std::set<uint64_t> model;
        uint64_t frontier = random() % 1000000;
        for (unsigned step = 0; step < 300000; ++step, ++steps) {
            const uint64_t at = frontier + 1 + (random() % 3 ? random() % width : 0);
            if (at == frontier + 1) {
                assert(!ring.erase(at) && !model.count(at));
                ++frontier;
                while (ring.erase(frontier + 1)) {
                    assert(model.erase(frontier + 1));
                    ++frontier;
                }
                assert(!model.count(frontier + 1));
            } else {
                assert(ring.insert(at, frontier) == model.insert(at).second);
            }
            widest = std::max<uint64_t>(widest, model.size());
        }
    }
    std::printf("PASS places above a gap: %llu steps, at most %llu at once\n", (unsigned long long)steps,
                (unsigned long long)widest);
}

void rotation() {
    NotifyMask mask{};
    uint32_t cursor = 63, id = 0;
    for (auto i : {0, 63, 64, 127}) mask.publish(i);
    for (auto expected : {63u, 64u, 127u, 0u}) {
        storage::Ready ready(mask, cursor, NotifyMask::kBits, false);
        assert(ready.next(id) && id == expected);
        mask.publish(63);  // a refill is not part of the captured set
    }
    assert(mask.peek(0) == (1ull << 63) && !mask.peek(1));
    std::puts("PASS producer rotation across notification words and hot refill");
}
}
int main() {
    service();
    funding();
    machines();
    channel();
    line();
    waiting();
    more_credit();
    owed();
    overload();
    ahead();
    recovery();
    rotation();
}
