// Serverless. Use real SPSC completion lanes, the IO peer-post path and home fanout.
#include "src/core/io_loop.h"
#include <barrier>
#include <cstring>
#include <set>
#include <thread>

static unsigned matches, compares;
extern "C" bool real_match(tomo::Slice, tomo::Slice, bool)
    asm("__real__ZN4tomo18command_glob_matchENS_5SliceES0_b");
extern "C" bool count_match(tomo::Slice, tomo::Slice, bool)
    asm("__wrap__ZN4tomo18command_glob_matchENS_5SliceES0_b");
extern "C" bool count_match(tomo::Slice pattern, tomo::Slice text, bool nocase) {
    ++matches;
    return real_match(pattern, text, nocase);
}
extern "C" int __real_memcmp(const void*, const void*, size_t);
extern "C" int __wrap_memcmp(const void* a, const void* b, size_t n) {
    ++compares;
    return __real_memcmp(a, b, n);
}

namespace tomo {
struct CoreConcurrencyTest {
    static constexpr unsigned kOffers = 10000;
    static constexpr uint64_t kLimit = 64 * 1024;
    Server server;
    IoLoop io[3];

    CoreConcurrencyTest() {
        for (unsigned i = 0; i < std::size(io); ++i) {
            server.threads_.push_back(std::make_unique<ThreadCtx>());
            server.thread(i).init(i, Role::Ifid, std::size(io), 0);
            check(server.thread(i).init_task_inbox_local_fused(), "task inbox");
            io[i].self_ = &server.thread(i);
            io[i].srv_ = &server;
        }
        const_cast<std::vector<uint32_t>&>(server.placement().ifid_threads()) = {0, 1, 2};
        ClientOutputBufferLimits limits;
        limits.pubsub.hard_bytes = kLimit;
        server.store_client_output_buffer_limits(limits);
    }

    static void check(bool ok, const char* why) {
        if (!ok) {
            std::printf("FAIL %s\n", why);
            std::exit(1);
        }
    }

    void markers(bool full) {
        std::barrier start(2);
        std::vector<std::unique_ptr<Client>> clients[2];
        for (unsigned i : {0, 1}) {
            auto& src = io[i];
            auto& dst = server.thread(1 - i);
            for (unsigned j = 0; j < kInboxSlots - unsigned(!full); ++j) {
                auto& c = clients[i].emplace_back(std::make_unique<Client>(-1));
                c->retire_queued().store(true);
                check(dst.post<Door::Client>(*src.self_, src.ring_, c.get()) == Posted::Yes, "fill lane");
            }
            if (full)
                check(dst.post<Door::Client>(*src.self_, src.ring_, nullptr) == Posted::Kept, "lane was not full");
        }
        auto peer = [&](unsigned i) {
            IoLoop& src = io[i];
            start.arrive_and_wait();
            auto* e = src.pubsub_new_event(PubSubEventKind::DeliveryBatch);
            e->deliveries.push_back({src.pubsub_blob_new("channel", "payload", false), 1, {}, false});
            src.pubsub_post(1 - i, e);
            // Both peers must return before either is allowed to consume a completion.
            start.arrive_and_wait();
            // Retry once against the still-full peer. The marker must stay owed without any more
            // traffic, and without a pass that asks again.
            if (src.pubsub_pass_pending_) src.pubsub_pass_flush();
            start.arrive_and_wait();
            unsigned seen = 0;
            auto take = [&](Client* c) {
                if (!c) {
                    src.pubsub_drain_events();
                    return;
                }
                check(seen < clients[1 - i].size() && clients[1 - i][seen++].get() == c &&
                      c->retire_queued().exchange(false), "completion lost, duplicated or reordered");
            };
            src.self_->drain_clients(take);
            check(seen == clients[1 - i].size(), "incomplete drain");
            start.arrive_and_wait();
            if (server.climon_armed() != src.climon_armed_cached_) src.climon_refresh_armed();
            // As run_loop does: a refused marker waits for the door Room, which the drain of the
            // peer has raised, and for nothing else.
            check(!full || (src.self_->any_door_up() && src.self_->take_task_room()), "no news of room");
            if (src.delivery_markers_) src.pubsub_pass_pending_ = true;
            if (src.pubsub_pass_pending_) src.pubsub_pass_flush();
            start.arrive_and_wait();
            src.self_->drain_clients(take);
        };
        std::thread other(peer, 1);
        peer(0);
        other.join();
        check(server.pubsub_deliveries() == 2 && !server.pubsub_inflight() &&
              !server.pubsub_blobs(), "expected one delivery per peer and no leaked event");
        std::printf("PASS peer markers, %zu completions each\n", clients[0].size());
    }

    // B.B20. Many members of one pattern, then many patterns of one member.
    void patterns() {
        auto& home = io[0];
        const unsigned members = 4096;
        for (unsigned i = 1; i <= members; ++i) {
            check(home.pubsub_home_add_pattern("a*", {1, i}), "new member");
            check(!home.pubsub_home_add_pattern("a*", {1, i}), "duplicate member");
        }
        check(home.pubsub_home_add_pattern("*b", {1, 1}), "second pattern");
        check(home.pubsub_home_remove_pattern("a*", members) &&
              !home.pubsub_home_remove_pattern("a*", members), "remove once");
        PubSubEvent request;
        request.channel = "ab";
        const auto n = home.pubsub_home_publish(request);
        std::set<std::pair<uint64_t, std::string>> targets;
        for (const auto& d : home.pubsub_outbox_[1].deliveries) targets.emplace(d.conn, d.pattern);
        check(n == members && targets.size() == n, "each member once per pattern");
        std::printf("patterns=2 members=%u matches=%u deliveries=%lu\n", members, matches, n);
        check(matches == 2, "one glob evaluation per distinct pattern");

        unsigned cost[2];
        for (unsigned round : {0u, 1u}) {
            compares = 0;
            for (unsigned i = 0; i < (512u << round); ++i) {
                const std::string name = "pattern:" + std::to_string(10000 + 10000 * round + i);
                check(home.pubsub_home_add_pattern(name, {1, 1}), "new pattern");
                check(home.pubsub_home_remove_pattern(name, 1), "known pattern");
                check(home.pubsub_home_add_pattern(name, {1, 1}), "new pattern again");
            }
            cost[round] = compares;
        }
        std::printf("key compares for 512 patterns %u, for 1024 more %u\n", cost[0], cost[1]);
        check(cost[1] <= 4 * std::max(cost[0], 1u), "an update must not scan the other patterns");
    }

    // The inbox of the suspended IO, taken out but not consumed.
    std::deque<PubSubEvent*> held;
    static uint64_t size_of(const PubSubEvent& e) {
        uint64_t n = e.blob ? e.blob->size() : 0;
        for (const auto& d : e.deliveries) n += d.blob->frame.size();
        for (const auto& item : e.items) n += item.value.size();
        return n;
    }
    uint64_t queued() {
        std::deque<PubSubEvent*> more;
        [&](auto& thread) {  // the base has no flush request to return
            if constexpr (requires { flushed |= thread.take_pubsub_events(more); })
                flushed |= thread.take_pubsub_events(more);
            else
                thread.take_pubsub_events(more);
        }(server.thread(1));
        held.insert(held.end(), more.begin(), more.end());
        uint64_t n = 0;
        for (const auto* e : held) n += size_of(*e);
        return n;
    }
    bool flushed = false;

    // The suspended IO consumes one event. Returns whether that called the producer back.
    bool consume() {
        PubSubEvent* e = held.front();
        held.pop_front();
        for (const auto& d : e->deliveries) seen.push_back(d.blob->frame);
        io[1].pubsub_delete_event(e);
        return io[0].self_->drain_clients([](Client* c) { check(!c, "marker"); }) != 0;
    }
    std::vector<std::string> seen;

    // B.B30. A publisher with a window of 64 offers 10,000 messages to a subscriber whose IO is
    // suspended. A second subscriber lives on an IO that runs.
    void pressure() {
        auto& home = io[0];
        const std::string payload(1000, 'p');
        check(home.pubsub_home_add_channel("slow", {1, 7}, false) &&
              home.pubsub_home_add_channel("live", {2, 8}, false), "subscribers");
        unsigned offered = 0, answered = 0, live = 0;
        auto pass = [&] {
            home.pubsub_pass_flush();
            std::deque<PubSubEvent*> events;
            server.thread(2).take_pubsub_events(events);
            for (auto* e : events) {
                live += e->deliveries.size();
                for (const auto& r : e->results) {
                    if (r.conn_id != 9) continue;
                    check(r.op_id == answered++ && r.count == 1, "replies keep their order");
                }
                io[2].pubsub_delete_event(e);
            }
        };
        auto publish = [&](const char* channel, uint64_t conn, uint64_t op) {
            PubSubEvent request;
            request.origin_io = 2;
            request.conn_id = conn;
            request.op_id = op;
            request.channel = channel;
            request.message = std::to_string(op) + ":" + payload;
            home.pubsub_home_publish(request);
        };
        auto offer = [&] {
            for (bool moved = true; moved;) {
                const unsigned before = answered;
                for (; offered < kOffers && offered - answered < kRobWindow; ++offered)
                    publish("slow", 9, offered);
                pass();
                moved = answered != before;
            }
        };
        offer();
        const uint64_t inbox = queued(), waiting = size_of_outbox(home);
        publish("live", 10, 0);
        pass();
        std::printf("offered=%u answered=%u inbox=%lu waiting=%lu limit=%lu other subscriber %u\n",
                    offered, answered, inbox, waiting, kLimit, live);
        check(inbox <= kLimit && waiting <= kRobWindow * (payload.size() + 100),
              "queue and retries stay within the limit and the publisher's window");
        check(offered < kOffers && live == 1, "the publisher waits, the other peer does not");
        while (seen.size() < kOffers) {
            if (held.empty()) queued();
            check(!held.empty(), "deliveries stopped although the inbox is empty");
            if (consume()) offer();
        }
        for (unsigned i = 0; i < kOffers; ++i)
            check(seen[i].find(std::to_string(i) + ":" + payload) != std::string::npos,
                  "deliveries keep their order");
        pass();
        check(answered == kOffers && !server.pubsub_inflight() && !server.pubsub_blobs(),
              "every publish answered, nothing left");
        std::printf("PASS %u ordered deliveries after the stall\n", kOffers);
    }
    static uint64_t size_of_outbox(IoLoop& home) {
        uint64_t n = 0;
        if (!home.pubsub_outbox_.empty())
            for (const auto& d : home.pubsub_outbox_[1].deliveries) n += d.blob->frame.size();
        return n;
    }

    // A monitor's IO is suspended: commands wait, no line is dropped.
    void monitor() {
        auto& src = io[0];
        Client client(-1);
        client.set_id(5);
        command_client_connected(&client, "unit", "unit", false, 1);
        server.climon_set_monitor_io(1, true);
        src.climon_armed_cached_ |= Server::kClimonMonitor;
        const std::string argument(1000, 'm');
        unsigned lines = 0;
        for (; lines < kOffers; ++lines) {
            Op* op = client.rob().acquire();
            check(op && op->push_arg(Slice("PING", 4)) &&
                      op->push_arg(Slice(argument.data(), argument.size())), "command");
            op->spec = command_lookup(op->arg(0));
            if (src.climon_armed_gate(&client, *op)) break;
            client.rob().publish();
            op->state.store(OpState::Done);
            client.rob().drain([](Op&) {});
        }
        const uint64_t inbox = queued();
        std::printf("lines=%u inbox=%lu limit=%lu\n", lines, inbox, kLimit);
        check(lines < kOffers && inbox < kLimit + argument.size() + 200, "monitor inbox over its limit");
        check(held.size() == lines, "every fed line is there");
        bool woken = false;
        while (!held.empty()) woken |= consume();
        check(woken && src.pubsub_pass_pending_, "the held IO is called back");
        src.pubsub_pass_flush();
        [](auto& loop) {  // the base has no such bound and fails above
            if constexpr (requires { loop.climon_monitor_full(); })
                check(!loop.climon_monitor_full(), "commands go on");
        }(src);
        std::printf("PASS monitor\n");
        command_client_disconnected(&client);
    }

    // A tracking client's IO is suspended: past the limit its cache is flushed, never forgotten.
    void invalidations() {
        Client client(-1);
        client.set_id(7);
        io[1].climon_conn_get(&client).tracking_on = true;
        server.climon_set_tracking_io(1, true);
        const std::string tail(1000, 'k');
        for (unsigned i = 0; i < kOffers; ++i)
            io[1].tracking_register_key(7, std::to_string(i) + tail,
                                        {tracking_clock_observe(), 0});
        for (unsigned i = 0; i < kOffers; ++i)
            io[0].tracking_broadcast_keys({std::to_string(i) + tail}, 0, tracking_clock_commit());
        const uint64_t inbox = queued();
        std::printf("offered=%u queued events=%zu inbox=%lu limit=%lu flush=%d\n", kOffers,
                    held.size(), inbox, kLimit, flushed);
        check(inbox <= kLimit, "invalidation inbox over its limit");
        check(flushed, "keys were refused without a whole-cache invalidation");
        while (!held.empty()) consume();
        std::printf("PASS invalidations\n");
    }
};
}

int main(int argc, char** argv) {
    if (argc != 2 || !tomo::command_registry_init(false)) return 2;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    auto f = std::make_unique<tomo::CoreConcurrencyTest>();
    std::string arg = argv[1];
    if (arg == "marker" || arg == "room") f->markers(arg == "marker");
    else if (arg == "patterns") f->patterns();
    else if (arg == "pressure") f->pressure();
    else if (arg == "monitor") f->monitor();
    else if (arg == "invalidations") f->invalidations();
    else return 2;
    std::fflush(stdout);
    std::_Exit(0);
}
