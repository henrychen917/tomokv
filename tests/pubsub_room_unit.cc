// The room of an inbox and who holds it (PubSubInbox and PubSubRoom in src/core/pubsub_event.h;
// docs/design/network-io.md, "What a subscriber may have unsent"). Producers that want all of it, the
// worker and the sockets of its subscribers take steps in random order.
//   bounded   what subscribers have unsent is within the room, a turn of each and what full sockets gave up
//   patient   a socket that takes nothing for a while, and then a turn in each pass, is not closed
//   shared    a new producer finds room beside others that want all of it
//   fair      producers that always come in the same order all get their part
//   in turn   a message larger than the room goes although others keep it full
//   returned  all room comes back, also when a client never reads, ends or moves
//   deal, due, leave, large, lines   the rules of the inbox one by one
//   threads   nobody who waits is forgotten, those with lines of MONITOR included
#include "../src/core/pubsub_event.h"
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <thread>
#include <unistd.h>
#include <vector>

namespace tomo {
class Client {
public:
    uint64_t unsent = 0;
    bool closed = false;
};
}  // namespace tomo
using namespace tomo;

static uint64_t seed;
static void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s (seed %lu)\n", what, seed);
    std::exit(1);
}

struct Worker {
    struct Message {
        unsigned client;
        uint64_t bytes;
        // The frame is shorter than its room.
        uint64_t frame() const { return bytes - bytes / 4; }
    };
    const uint64_t limit, room, turn;
    PubSubInbox inbox;
    PubSubRoom held;
    std::vector<Client> client;
    std::vector<std::unique_ptr<PubSubRoom::Part>> part;
    std::deque<std::vector<Message>> mail;
    uint64_t passes = 0;
    ClimonIoMask called;

    Worker(uint64_t limit, uint64_t turn, unsigned clients)
        : limit(limit), room((limit + 1) / 2), turn(turn), client(clients), part(clients) {
        for (auto& p : part) p = std::make_unique<PubSubRoom::Part>();
    }
    static uint64_t unsent(const Client& c) { return c.closed ? 0 : c.unsent; }
    void call(const ClimonIoMask& now) {
        for (unsigned w = 0; w < 2; w++) called.words[w] |= now.words[w];
    }
    void release(uint64_t bytes) { call(inbox.release(bytes, room)); }
    // How a home hands over what it has (IoLoop::pubsub_place_deliveries). Returns how many went.
    template <typename To>
    uint64_t place(unsigned producer, uint64_t messages, uint64_t size, To to) {
        uint64_t gone = 0;
        while (gone < messages) {
            ClimonIoMask now;
            const uint64_t want = (messages - gone) * size;
            const uint64_t grant = inbox.ask(producer, size, want, room, now);
            call(now);
            if (!grant) break;
            std::vector<Message> batch(std::min(grant, want) / size);
            if (const uint64_t rest = grant - batch.size() * size) release(rest);
            if (batch.empty()) continue;  // the room was meant for another message
            for (Message& m : batch) m = {to(), size};
            gone += batch.size();
            mail.push_back(std::move(batch));
        }
        check(inbox.held() <= std::max(room, room / 2 + size), "more than the room");
        return gone;
    }
    // `reads`: a bit for each client whose socket takes a turn in this pass.
    void pass(uint64_t reads) {
        if (const uint64_t back = held.look(++passes, turn, unsent)) release(back);
        for (; !mail.empty(); mail.pop_front())
            for (const Message& m : mail.front()) {
                Client& c = client[m.client];
                if (c.closed) {
                    held.give_back(m.bytes);
                    continue;
                }
                c.unsent += m.frame();
                held.hold(*part[m.client], c, m.bytes, m.frame(), unsent);
            }
        for (unsigned i = 0; i < client.size(); i++)
            if (reads >> i & 1) client[i].unsent -= std::min(client[i].unsent, turn);
    }
};

// The rules of the inbox one by one, in a room of 1200 bytes.
static void deals() {
    const uint64_t room = 1200;
    PubSubInbox inbox;
    ClimonIoMask called;
    const auto ask = [&](unsigned p, uint64_t least, uint64_t want) {
        return inbox.ask(p, least, want, room, called);
    };
    const auto count = [&] { return std::popcount(called.words[0]) + std::popcount(called.words[1]); };
    // Who comes gets half of what is free. For the rest it is in line.
    for (unsigned p = 0; p < 4; p++) check(ask(p, 1, 5000) == 600u >> p, "deal: half of what is free");
    for (unsigned p = 0; p < 4; p++) check(!ask(p, 1, 5000 - (600 >> p)), "deal: the rest waits");
    check(!ask(100, 80, 80) && inbox.held() == 1125, "deal: 75 bytes are left");
    check(!ask(100, 80, 5000), "deal: in line");  // it has more by now
    called = inbox.release(524, room);
    check(!called, "deal: half of the room is not free yet");
    called = inbox.release(1, room);
    check(count() == 5 && called.contains(100) && inbox.held() == 1100, "deal: five parts of six");
    called = {};
    for (unsigned p : {0, 1, 2, 3, 100}) check(ask(p, 1, 5000) == 100, "deal: equal parts");
    for (unsigned p : {0, 1, 2, 3, 100}) check(!ask(p, 1, 5000), "deal: in line again");
    // The sixth part is for who comes. That takes what comes back until it is half of the room.
    for (unsigned n = 0; n < 12; n++) {
        check(ask(5, 50, 50) == 50, "due: too early");
        check(!inbox.release(50, room), "due: half of the room is not free");
    }
    check(!inbox.reserve(50, 50, room), "due: who comes finds room");
    called = inbox.release(500, room);
    check(count() == 5 && inbox.held() == 1100, "due: the deal");
    check(inbox.reserve(50, 50, room) == 50, "due: still after the deal");
    // One has nothing any more. What it was given goes back.
    called = inbox.leave(100, room);
    check(inbox.held() == 1050 && !called, "leave");
    // Messages larger than the room: the first in line goes, and the next deal begins with the other.
    called = {};
    for (unsigned p : {0, 1, 2, 3}) check(ask(p, 1, 5000) == 100 && !ask(p, 1, 5000), "large");
    check(!ask(66, 3000, 3000) && !ask(77, 4000, 4000), "large: in line");
    check(ask(100, 1, 5000) == 75 && !ask(100, 1, 5000), "large: a small one overtakes");
    called = inbox.release(525, room);
    check(count() == 5 && !called.contains(66) && !called.contains(77), "large: do not fit");
    for (unsigned p : {0, 1, 2, 3}) check(ask(p, 1, 5000) == 75 && !ask(p, 1, 5000), "large");
    called = inbox.release(inbox.held() - 600, room);
    check(called.contains(66) && !called.contains(77) && inbox.held() == 3600, "large: first");
    called = inbox.release(3000, room);
    check(called.contains(77) && inbox.held() == 4600, "large: second");
    // Lines of MONITOR come on top and wait while the room is full. After a deal one may go.
    for (unsigned p : {66, 77}) check(ask(p, 1, 1), "lines"), called = inbox.leave(p, room);
    for (unsigned p : {0, 1, 2, 3}) called = inbox.leave(p, room);
    called = inbox.leave(100, room);
    called = inbox.release(inbox.held() - 700, room);
    check(!inbox.line_waits(9, room, false), "lines: there is room");
    inbox.charge(550);
    check(inbox.line_waits(9, room, false) && inbox.line_waits(9, room, true), "lines: full");
    check(!inbox.release(100, room) && !inbox.line_waits(9, room, true), "lines: room again");
    inbox.charge(100);
    check(!ask(5, 1100, 1100) && !inbox.release(300, room), "lines: one stands in line");
    check(inbox.reserve(20, 20, room) == 20 && !inbox.release(300, room), "lines: due");
    check(!inbox.reserve(20, 20, room) && inbox.line_waits(9, room, true), "lines: due as well");
    called = inbox.release(120, room);
    check(called.contains(5) && called.contains(9) && inbox.held() == 1650, "lines: the deal");
    check(!inbox.line_waits(9, room, true), "lines: one may go though the room is full");
    check(inbox.line_waits(9, room, false), "lines: one only");
}

// Producers and the worker as threads. Whoever gets nothing sleeps until it is called.
static uint64_t threads(unsigned producers, unsigned tellers, uint64_t room, uint64_t largest,
                        uint64_t messages) {
    PubSubInbox inbox;
    const unsigned count = producers + tellers;
    std::vector<std::atomic<uint32_t>> bell(count);
    std::atomic<uint64_t> posted{0}, asleep{0};
    std::atomic<unsigned> live{count};
    const auto call = [&](const ClimonIoMask& called) {
        for (unsigned p = 0; p < count; p++)
            if (called.contains(p)) bell[p].store(1), bell[p].notify_one();
    };
    std::thread worker([&] {
        std::mt19937_64 random(seed);
        for (uint64_t mail = 0;;) {
            const bool last = !live.load();
            mail += posted.exchange(0);
            if (!mail && last) break;
            if (!mail) {
                std::this_thread::yield();
                continue;
            }
            const uint64_t back = 1 + random() % mail;
            mail -= back;
            call(inbox.release(back, room));
        }
    });
    std::vector<std::thread> all;
    for (unsigned p = 0; p < producers; p++)
        all.emplace_back([&, p] {
            std::mt19937_64 random(seed * 1000 + p);
            std::deque<uint64_t> box;
            uint64_t bytes = 0;
            for (uint64_t n = 0; n < messages || !box.empty();) {
                for (uint64_t more = random() % 8; more && n < messages; more--, n++) {
                    box.push_back(1 + (random() % 16 ? random() % 100 : random() % largest));
                    bytes += box.back();
                }
                if (box.empty()) continue;
                // A subscriber that moves takes its messages along.
                if (random() % 64 == 0) {
                    const size_t gone = random() % 2 ? box.size() : 1;
                    for (size_t i = 0; i < gone; i++) bytes -= box.front(), box.pop_front();
                    if (box.empty()) call(inbox.leave(p, room));
                    if (box.empty()) continue;
                }
                bell[p].store(0);
                ClimonIoMask called;
                const uint64_t grant = inbox.ask(p, box.front(), bytes, room, called);
                bool own = called.contains(p);
                call(called);
                if (!grant) {
                    check(!own, "threads: called without room");
                    asleep++;
                    bell[p].wait(0);  // a call that is lost ends here
                    continue;
                }
                uint64_t gone = 0;
                while (!box.empty() && gone + box.front() <= grant) {
                    gone += box.front();
                    box.pop_front();
                }
                bytes -= gone;
                if (grant > gone) call(inbox.release(grant - gone, room));
                posted += gone;
            }
            live--;
        });
    for (unsigned p = producers; p < count; p++)
        all.emplace_back([&, p] {
            std::mt19937_64 random(seed * 1000 + p);
            bool waited = false;
            for (uint64_t n = 0; n < messages;) {
                bell[p].store(0);
                if (inbox.line_waits(p, room, waited)) {
                    waited = true;
                    asleep++;
                    if (random() % 4) bell[p].wait(0);  // it also looks again without a call
                    continue;
                }
                waited = false;
                const uint64_t line = 1 + random() % 100;
                inbox.charge(line);
                posted += line;
                n++;
            }
            live--;
        });
    for (auto& thread : all) thread.join();
    worker.join();
    check(!inbox.held(), "threads: room is lost");
    return asleep;
}

int main(int argc, char** argv) {
    const uint64_t rounds = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 400;
    uint64_t passes = 0, closed = 0, most = 0, least_part = 100, longest = 0, asleep = 0;
    deals();
    alarm(300);  // a lost call shows as a hang
    for (seed = 1; seed <= 40; seed++)
        asleep += threads(2 + seed % 7, seed % 4, 50 + seed % 5 * 1000, seed % 3 ? 200 : 8000, 20'000);
    alarm(0);
    for (seed = 1; seed <= rounds; seed++) {
        std::mt19937_64 random(seed);
        const auto below = [&](uint64_t n) { return random() % n; };
        const uint64_t limit = 20'000 + below(200'000), room = (limit + 1) / 2;
        const uint64_t size = 1 + below(room / 16), turn = size + below(room / 4);
        const auto one = [&] { return unsigned(below(2)); };
        {
            Worker w(limit, turn, 3);
            Client &reader = w.client[0], &other = w.client[1], &slow = w.client[2];
            const bool deaf = seed % 2;  // the third client never reads
            const auto flood = [&](unsigned producer) {
                w.place(producer, 4 * limit / size, size, [&] { return deaf && !below(4) ? 2 : one(); });
                if (slow.unsent >= limit && !slow.closed) slow.closed = true, closed++;
            };
            // Two producers want everything, and both readers take a turn in each pass.
            for (unsigned step = 0; step < 400; step++) {
                if (const uint64_t n = below(4); n < 2)
                    flood(n);
                else
                    w.pass(3);
                check(reader.unsent + other.unsent <= room + 2 * turn, "bounded");
                if (!deaf)
                    check(reader.unsent + other.unsent <= w.inbox.held() + 2 * turn,
                          "bounded: unsent bytes have no room");
            }
            // The socket of one is full for as long as half of its limit allows, again and again. When
            // it has room, what came too much meanwhile is sent before more comes.
            for (unsigned times = 0; times < 5; times++) {
                for (uint64_t full = (limit / 2 - size) / turn; full > 1; full--) {
                    flood(0);
                    flood(1);
                    w.pass(2);
                    most = std::max(most, 100 * reader.unsent / limit);
                    check(reader.unsent < limit, "patient: closed while the socket is full");
                }
                for (uint64_t n = 0; reader.unsent > room + turn; n++) {
                    check(n <= room / turn + 2, "patient: the backlog stays");
                    flood(0);
                    flood(1);
                    w.pass(3);
                }
            }
            // A third producer has one message. The others always come first.
            for (unsigned n = 0; n < 50; n++) {
                uint64_t waited = 0;
                while (!w.place(2, 1, size, [] { return 1u; })) {
                    w.pass(3);
                    flood(0);
                    flood(1);
                    check(++waited <= 2 * (room / turn + 2), "shared");
                }
            }
            // The producers have nothing more. One client ends, one moves to another worker, one never
            // reads.
            for (unsigned p = 0; p < 3; p++) w.call(w.inbox.leave(p, room));
            w.pass(0);
            w.part[0].reset();
            w.part[1]->leave();
            for (uint64_t n = 0; !w.held.empty(); n++) {
                check(n <= room / turn + 2, "returned: a client that does not read keeps its room");
                w.pass(0);
            }
            check(!w.inbox.held(), "returned: room is lost");
            passes += w.passes;
        }
        {
            // Many producers that want everything and come in the same order in every pass.
            Worker w(limit, turn, 2);
            const unsigned producers = 3 + below(30);
            std::vector<uint64_t> got(producers);
            for (unsigned n = 0; n < 200 * producers; n++) {
                for (unsigned p = 0; p < producers; p++) got[p] += w.place(p, 4 * limit / size, size, one);
                w.pass(3);
            }
            uint64_t all = 0;
            for (const uint64_t n : got) all += n;
            const uint64_t part = 100 * *std::min_element(got.begin(), got.end()) * producers / all;
            least_part = std::min(least_part, part);
            check(part >= 75, "fair");
            passes += w.passes;
        }
        {
            // Some producers have so much under way that the room is never half free. They never get
            // less than they ask for, so they never wait. Another one has messages larger than all of
            // the room and is slow to come when it is called.
            Worker w(limit, std::max<uint64_t>(1, room / 32), 2);
            const uint64_t little = std::max<uint64_t>(4, room / 64), large = room + below(room / 4);
            for (unsigned times = 0; times < 5; times++) {
                uint64_t waited = 0;
                unsigned slow = 0;
                for (bool gone = false; !gone; waited++) {
                    for (unsigned p = 0; p < 8; p++)
                        while (w.inbox.held() < room * 3 / 4 && w.place(p, 1, little, one)) {
                        }
                    if (waited < 20) {
                        // the others fill the room first
                    } else if (w.called.contains(100) || waited == 20) {
                        if (++slow < 5 && waited != 20) {
                            w.pass(3);
                            continue;
                        }
                        slow = 0;
                        w.called.words[1] = 0;
                        gone = w.place(100, 1, large, one);
                    }
                    check(waited < 20 + 200, "in turn");
                    longest = std::max(longest, waited);
                    w.pass(3);
                }
                for (unsigned n = 0; n < 100; n++) w.pass(3);
            }
            passes += w.passes;
        }
    }
    std::printf("PASS pubsub room: %lu rounds, %lu passes, %lu%% of the limit at most, %lu clients that never "
                "read closed, the last producer got %lu%% of an equal part, a large message waited %lu passes, "
                "threads slept %lu times\n",
                rounds, passes, most, closed, least_part, longest - 20, asleep);
}
