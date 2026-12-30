// C.C14, M.M19, L.L08. Connections with live deliveries move between IOs.
//
// Four real IoLoops share one server. A random scheduler runs the separate steps of their passes
// in any order: install arriving connections, read the inbox, flush the pass, serve output.
// Meanwhile a subscriber that is also a REDIRECT target and a tracking client keep moving.
// `messages`  A publisher, which moves too, waits for each reply before its next message, over
//             channels with different homes. The subscriber must see each one once and in order.
// `direct`    A key written after the client cached it must be invalidated, exactly once.
// `redirect`  The same through the redirect, whose two ends both move.
// `flush`     A FLUSHALL must reach the tracking client wherever it is, also while the only other
//             one at its old IO turns tracking off.
// `routes`    One unrelated event stays in flight throughout, and yet every old route must close.
// `walk`      All but the flushes together.
// `tight`     All of it with inboxes that hold a few hundred bytes.
// `drain`     `messages` with the balancer's own control pass, whose drains also end without a
//             move at every stage.
// `oom`       The new owner cannot store the tracked keys.
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "core_concurrency_unit.cc"
#undef TOMO_CORE_CONCURRENCY_EMBED
#include <random>

namespace {
size_t fail_bytes;
unsigned fail_after, failed;
}
extern "C" void* real_new(size_t) asm("__real__Znwm");
extern "C" void* fault_new(size_t) asm("__wrap__Znwm");
extern "C" void* fault_new(size_t bytes) {
    if (fail_bytes && bytes == fail_bytes && fail_after-- == 0) {
        fail_bytes = 0;
        ++failed;
        throw std::bad_alloc();
    }
    return real_new(bytes);
}

namespace tomo {
struct LbPlannerTest {
    using Core = CoreConcurrencyTest;
    static constexpr unsigned kIos = 4;
    Core::Fixture<true> f{true, kIos, 2 * kIos};
    Server& server = f.server;
    IoLoop io[kIos];
    std::mt19937 random{7};

    // One connection, wherever it is.
    struct Conn {
        Client client{-1};
        std::string wire;      // everything it has been sent
        uint32_t wanted = 0;   // the IO a move goes to
        bool moving = false;
        unsigned moves = 0, abandoned = 0;
    };
    Conn subscriber, tracker, source, publisher;

    static void check(bool ok, const char* why) {
        if (ok) return;
        std::printf("FAIL %s\n", why);
        std::fflush(stdout);
        std::_Exit(1);
    }

    LbPlannerTest() {
        g_ring_epoll_mode = true;  // a ring without a kernel: it has no room for a request
        for (uint32_t i = 0; i < kIos; ++i) {
            io[i].srv_ = &server;
            io[i].self_ = &server.thread(i);
            check(io[i].ring_.init(8), "ring");
        }
        g_ring_epoll_mode = false;
        connect(subscriber, 5, 0, true);
        connect(tracker, 7, 1, true);
        connect(source, 8, 3, false);
        connect(publisher, 9, 2, false);
    }
    void connect(Conn& conn, uint64_t id, uint32_t at, bool resp3) {
        Client& c = conn.client;
        c.set_id(id);
        c.set_resp3(resp3);
        c.set_ifid_thread(at);
        c.set_wb_slot(server.thread(at).assign_wb_slot(&c));
        command_client_connected(&c, "unit", "unit", false, 1);
        io[at].climon_track_client(&c);
        io[at].self_->add_client(&c);
    }
    IoLoop& home(const Conn& conn) { return io[conn.client.ifid_thread()]; }
    bool installed(const Conn& conn) {
        const auto& all = home(conn).self_->clients();
        return std::find(all.begin(), all.end(), &conn.client) != all.end();
    }

    // ---- the steps of a pass ----
    void install(uint32_t at) {
        IoLoop& to = io[at];
        to.self_->drain_client_transfers_unmasked([&](const ClientTransfer& t) {
            check(command_client_migration_install(t.catalog), "catalog");
            to.self_->add_client(t.client);
            t.client->set_wb_slot(to.self_->assign_wb_slot(t.client));
            to.wb_group_attach(*t.client);
            check(to.client_routing_install(t.routing, t.client, t.source),
                  "the new owner could not install the connection");
        });
    }
    void read_inbox(uint32_t at) {
        io[at].self_->sig().iterations++;  // a new pass: what has been sent is room again
        io[at].self_->drain_clients([&](Client* c) {
            check(!c, "only markers");
            io[at].pubsub_drain_events();
        });
    }
    void flush(uint32_t at) {
        io[at].climon_refresh_armed();  // once per batch: it retries what the last pass still owes
        if (io[at].pubsub_pass_pending_) io[at].pubsub_pass_flush();
        io[at].client_routing_cleanup_pass();  // the base closes its routes here
    }
    void serve(Conn& conn) {
        if (!installed(conn)) return;
        Client& c = conn.client;
        for (auto& loop : io) loop.pending_serve_.clear();
        c.set_serve_pending(false);
        conn.wire.append(c.fill_buf().data(), c.fill_buf().size());
        c.fill_buf().clear();
        check(c.nothing_to_write(), "all output is in one buffer here");
    }

    // The source side of a client drain, as IoLoop::lb_control_pass runs it.
    void move(Conn& conn) {
        if (!installed(conn)) return;
        IoLoop& from = home(conn);
        std::string error;
        if (!conn.moving) {
            conn.wanted = random() % kIos;
            if (conn.wanted == from.self_->id() ||
                !from.client_transfer_ready(&conn.client, conn.wanted, error))
                return;
            conn.moving = true;
        }
        const bool sealed = [&](auto& loop) {  // the base has no such step
            if constexpr (requires { loop.pubsub_seal(conn.client); }) {
                const bool answered = loop.pubsub_seal(conn.client);
                if (random() % 8) return answered;
                loop.pubsub_unseal();
                conn.moving = false;
                ++conn.abandoned;
                return false;
            }
            return true;
        }(from);
        if (!sealed || !from.client_transfer_ready(&conn.client, conn.wanted, error)) return;
        check(io[conn.wanted].prepare_client_transfer_capacity(1), "destination capacity");
        // Half of the moves wait for a receive that is still out. Meanwhile something happens that every
        // connection of the worker is told of, as the end of a pause.
        Client& c = conn.client;
        const bool waits = random() % 2;
        c.set_recv_armed(waits);
        check(from.request_client_transfer(&c, conn.wanted, error), error.c_str());
        if (waits) {
            check(c.ifid_thread() == from.self_->id(), "a receive that is out keeps the connection");
            from.mark_active(&c);
            c.set_recv_armed(false);
            from.service_client_migrations<false>();
        }
        check(c.ifid_thread() == conn.wanted, "the connection has moved");
        const auto& walked = from.active_.v;
        check(!c.in_active() && std::find(walked.begin(), walked.end(), &c) == walked.end(),
              "its old worker would go on visiting it");
        conn.moving = false;
        ++conn.moves;
    }

    // ---- traffic ----
    std::deque<std::string> argument;
    Op& command(Conn& conn, std::initializer_list<std::string> words) {
        Op* op = conn.client.rob().acquire();
        for (const std::string& word : words) {
            const std::string& kept = argument.emplace_back(word);
            check(op->push_arg(Slice(kept.data(), kept.size())), "argument");
        }
        return *op;
    }
    // Retire the one command of a connection once it is done.
    bool retire(Conn& conn, std::string& reply) {
        auto& rob = conn.client.rob();
        Op& op = rob.at(rob.flush_id());
        if (op.state.load() != OpState::Done) return false;
        reply.assign(op.reply.data(), op.reply.size());
        rob.drain([](Op&) {});
        conn.client.barrier_release_quiesced();
        conn.client.set_serve_pending(false);
        return true;
    }

    unsigned published = 0;
    bool waiting = false;
    void publish() {
        std::string reply;
        if (waiting) {
            if (!retire(publisher, reply)) return;
            check(reply == ":1\r\n", "one receiver");
            waiting = false;
            return;
        }
        if (!installed(publisher) || publisher.moving) return;
        Op& op = command(publisher, {"PUBLISH", "c" + std::to_string(random() % 8),
                                     std::to_string(published)});
        check(home(publisher).pubsub_start_publish(&publisher.client, op) ==
                  IoLoop::PubSubStartResult::Async, "published");
        ++published;
        waiting = true;
    }

    static constexpr unsigned kKeys = 12;
    static std::string key(char kind, unsigned i) { return kind + std::to_string(100 + i); }
    struct Cached {
        bool enrolled = false;
        unsigned due = 0, seen = 0;  // invalidations owed so far, and received
    };
    Cached direct[kKeys], redirected[kKeys];
    bool tracks(Conn& conn) {
        return installed(conn) && home(conn).climon_conn_.at(conn.client.id()).tracking_on;
    }
    void cache(Conn& reader, Cached* table, char kind) {
        if (!tracks(reader)) return;
        const unsigned i = random() % kKeys;
        if (table[i].enrolled || table[i].seen != table[i].due) return;
        home(reader).tracking_register_key(reader.client.id(), key(kind, i),
                                           {tracking_clock_commit(), 0});
        table[i].enrolled = true;
    }
    void write(Cached* table, char kind) {
        const unsigned i = random() % kKeys;
        table[i].due += std::exchange(table[i].enrolled, false);
        io[random() % kIos].tracking_broadcast_keys({key(kind, i)}, 0, tracking_clock_commit());
    }
    bool wiped = false;             // a FLUSHALL since the last quiet point
    unsigned flushes = 0, all = 0;  // whole-cache invalidations of the tracking client and in total
    void flush_all(uint32_t at) {
        io[at].tracking_broadcast_flush();
        wiped = true;
    }
    void toggle(Conn& conn) {
        if (!installed(conn) || conn.moving) return;
        if (!tracks(conn)) return track(conn, subscriber.client.id());
        auto& loop = home(conn);
        loop.tracking_forget_client(conn.client.id(), loop.climon_conn_.at(conn.client.id()));
        for (Cached& one : redirected) one = {};
    }

    // ---- what arrived ----
    static std::vector<std::string> bulks(const std::string& wire) {
        std::vector<std::string> out;
        for (size_t at = 0; at < wire.size();) {
            const size_t end = wire.find("\r\n", at);
            check(end != std::string::npos, "whole frames only");
            if (wire[at] == '$' && wire[at + 1] != '-') {
                const size_t n = std::stoul(wire.substr(at + 1, end - at - 1));
                out.push_back(wire.substr(end + 2, n));
                at = end + 2 + n + 2;
            } else {
                if (wire[at] == '_') out.push_back("_");
                at = end + 2;
            }
        }
        return out;
    }
    enum Traffic : unsigned { Routes = 1, Messages = 2, Direct = 4, Redirect = 8, Flushes = 16 };
    static constexpr unsigned kExact = Routes | Messages | Direct | Redirect;
    unsigned traffic = 0;
    bool exact() const { return !(traffic & Flushes); }  // no whole-cache invalidation is due
    unsigned received = 0;
    void account(Conn& conn) {
        const auto parts = bulks(conn.wire);
        conn.wire.clear();
        for (size_t i = 0; i < parts.size(); ++i) {
            if (parts[i] == "message") {
                if (parts[i + 2] != std::to_string(received)) {
                    std::printf("expected message %u, got", received);
                    for (size_t j = i; j + 2 < parts.size(); ++j)
                        if (parts[j] == "message") std::printf(" %s", parts[j + 2].c_str());
                    std::printf("\n");
                    check(false, "a delivery was lost, repeated or overtaken");
                }
                ++received;
                i += 2;
            } else if (parts[i] == "invalidate") {
                const std::string& name = parts[++i];
                if (name == "_") {
                    check(!exact(), "nothing here needs a whole-cache invalidation");
                    ++all;
                    flushes += &conn == &tracker;
                    for (Cached& one : &conn == &tracker ? direct : redirected) one = {};
                    continue;
                }
                Cached* table = name[0] == 'd' ? direct : redirected;
                ++table[std::stoul(name.substr(1)) - 100].seen;
            } else {
                check(parts[i] == "subscribe", "unexpected frame");
                i += 1;
            }
        }
    }

    void step() {
        const uint32_t at = random() % kIos;
        switch (random() % 16) {
            case 0: case 1: return install(at);
            case 2: case 3: case 4: return read_inbox(at);
            case 5: case 6: case 7: return flush(at);
            case 8: return serve(subscriber);
            case 9: return serve(tracker);
            case 10: return move(subscriber);
            case 11: return move(tracker);
            case 12:
                if (traffic & Messages) publish();
                return;
            case 13:
                if (traffic & Direct)
                    random() % 2 ? cache(tracker, direct, 'd') : write(direct, 'd');
                return;
            case 14:
                if (traffic & Redirect)
                    random() % 2 ? cache(source, redirected, 'r') : write(redirected, 'r');
                return;
            default:
                if (traffic & Flushes)
                    switch (random() % 32) {
                        case 0: return flush_all(at);
                        case 1: case 2: return toggle(source);
                    }
                return move(random() % 2 ? source : publisher);
        }
    }
    void pass() {
        for (uint32_t at = 0; at < kIos; ++at) {
            install(at);
            read_inbox(at);
            flush(at);
        }
        for (Conn* conn : {&subscriber, &tracker, &source, &publisher}) {
            serve(*conn);
            if (conn->moving) move(*conn);  // finish or give up what has started
        }
    }
    void settle() {
        for (unsigned round = 0; round < 60; ++round) {
            pass();
            if (waiting) publish();
        }
    }
    void verify() {
        settle();
        const unsigned before = flushes;
        account(subscriber);
        account(tracker);
        check(!std::exchange(wiped, false) || flushes > before,
              "a FLUSHALL did not reach the tracking client");
        if (waiting || received != published)
            std::printf("published %u, received %u, last reply %s\n", published, received,
                        waiting ? "missing" : "there");
        check(!waiting && received == published, "a publish or its delivery is missing");
        for (unsigned i = 0; i < kKeys; ++i)
            for (Cached* one : {&direct[i], &redirected[i]}) {
                if (one->seen == one->due || (!exact() && one->seen > one->due)) continue;
                std::printf("key %u %s: %u of %u\n", i, one == &direct[i] ? "direct" : "redirected",
                            one->seen, one->due);
                check(false, "an invalidation was lost or repeated");
            }
        check(!home(source).climon_conn_.at(8).broken_redirect,
              "the redirect target was never gone");
        if (!(traffic & Routes)) return;
        for (auto& loop : io)
            check(loop.routing_forward_.empty(), "a route waits for unrelated traffic");
        check(server.pubsub_inflight() == 1, "only the unrelated event is left");
    }

    // One subscription command of the subscriber, with nothing else going on.
    void modify(std::initializer_list<std::string> words, bool pattern, bool subscribe) {
        Op& op = command(subscriber, words);
        home(subscriber).pubsub_start_modify(&subscriber.client, op, pattern, subscribe);
        for (unsigned round = 0; round < 8; ++round) pass();
        std::string reply;
        check(retire(subscriber, reply) && subscriber.client.subscriber_mode(), "acknowledged");
        serve(subscriber);
        subscriber.wire.clear();
    }
    // A move at a quiet point. The connection's first command at its new place changes its
    // subscriptions, and the homes must know it by its new address then.
    bool extra = false;
    void resubscribe() {
        const unsigned before = subscriber.moves;
        for (unsigned tries = 0; subscriber.moves == before; ++tries) {
            check(tries < 10000, "the subscriber cannot move");
            move(subscriber);
            for (uint32_t at = 0; at < kIos; ++at) {
                read_inbox(at);
                flush(at);
            }
        }
        const uint32_t at = subscriber.client.ifid_thread();
        install(at);
        extra = !extra;
        modify({extra ? "SUBSCRIBE" : "UNSUBSCRIBE", "x"}, false, extra);
        modify({extra ? "PSUBSCRIBE" : "PUNSUBSCRIBE", "x*"}, true, extra);
        const IoLoop::PubSubRef here{at, subscriber.client.id()};
        const auto& channels = io[io[0].pubsub_home_for("x")].pubsub_channels_;
        check(extra ? channels.contains("x") &&
                          channels.at("x").refs == std::vector<IoLoop::PubSubRef>{here}
                    : !channels.contains("x"), "the channel's home");
        for (unsigned i = 0; i < 8; ++i) {
            const std::string name = "c" + std::to_string(i);
            check(io[io[0].pubsub_home_for(name)].pubsub_channels_.at(name).refs ==
                      std::vector<IoLoop::PubSubRef>{here}, "one address per subscription");
        }
        for (auto& loop : io)
            check(loop.pubsub_patterns_.empty() != extra, "the pattern's homes");
    }
    void track(Conn& conn, uint64_t redirect) {
        auto& loop = home(conn);
        auto& state = loop.climon_conn_get(&conn.client);
        state.tracking_on = true;
        state.redirect = redirect;
        ++loop.climon_local_trackers_;
        server.climon_tracking_added();
        server.climon_set_tracking_io(loop.self_->id(), true);
    }

    void begin(unsigned select, uint64_t limit) {
        traffic = select;
        ClientOutputBufferLimits limits;
        limits.pubsub.hard_bytes = limit;
        server.store_client_output_buffer_limits(limits);
        modify({"SUBSCRIBE", "c0", "c1", "c2", "c3", "c4", "c5", "c6", "c7"}, false, true);
        track(tracker, 0);
        track(source, subscriber.client.id());
        io[0].pubsub_new_event(PubSubEventKind::MonitorFeed);  // stays in flight
    }
    void drain() {
        begin(Messages | Routes, 0);
        for (auto& loop : io) loop.lb_controller_armed_ = true;
        unsigned moved = 0, ended = 0;
        for (unsigned round = 0; round < 20000; ++round) {
            const uint32_t from = subscriber.client.ifid_thread(), to = (from + 1) % kIos;
            check(io[to].prepare_client_transfer_capacity(1), "destination capacity");
            server.lb_client_move_ = {subscriber.client.id(), from, to, 1};
            server.lb_coordinator_ = from;
            server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
            server.lb_epoch_.fetch_add(1);
            server.lb_stage_.store(LbStage::ClientDrain);
            server.lb_ack(to);
            const auto other_step = [&] {
                const uint32_t at = random() % kIos;
                switch (random() % 7) {
                    case 0: return install(at);
                    case 1: case 2: return read_inbox(at);
                    case 3: case 4: return flush(at);
                    case 5: return serve(subscriber);
                    default: return publish();
                }
            };
            const unsigned patience = random() % 60;
            for (unsigned i = 0; server.lb_stage() == LbStage::ClientDrain; ++i) {
                if (i == patience) {
                    server.lb_deadline_ns_.store(1);
                    server.lb_stage_timed_out();
                }
                if (random() % 4 == 0) io[from].lb_control_pass();
                other_step();
            }
            (subscriber.client.ifid_thread() == to ? moved : ended)++;
            for (unsigned i = random() % 20; i; --i) other_step();
            // Whatever the drain has kept back, the next control pass releases.
            io[from].lb_control_pass();
            verify();
        }
        std::printf("%u drains moved the subscriber, %u ended without; %u messages\n", moved, ended,
                    received);
        check(moved > 1000 && ended > 1000 && received > 1000, "both outcomes");
    }

    void walk(unsigned select, uint64_t limit = 0) {
        begin(select, limit);
        for (unsigned round = 0; round < 400; ++round) {
            for (unsigned i = 0; i < 1000; ++i) step();
            verify();
            resubscribe();
        }
        std::printf("subscriber moved %u times (%u abandoned), tracker %u; %u messages, "
                    "%u whole-cache invalidations\n", subscriber.moves, subscriber.abandoned,
                    tracker.moves, received, all);
        check(exact() || flushes > 100, "real flushes");
        check(subscriber.moves > 1000 && tracker.moves > 1000 &&
                  (received > 1000 || !(traffic & Messages)), "real moves");
        if (!(traffic & Routes)) return;
        // A connection can close while its old route is still open.
        while (!tracker.moves || !installed(tracker) || tracker.moving) step();
        for (const unsigned before = tracker.moves; tracker.moves == before;) step();
        while (!installed(tracker)) step();
        home(tracker).climon_untrack_client(&tracker.client);
        home(tracker).self_->remove_client(&tracker.client);
        command_client_disconnected(&tracker.client);
        settle();
        for (auto& loop : io) check(loop.routing_forward_.empty(), "the route of a closed one");
    }

    // M.M19. The k-th copy of a key fails while the new owner enters the tracked keys. A second
    // client there tracks some of them too. Either the key is known there, or the client is told
    // to drop its whole cache.
    void oom() {
        Conn& neighbour = publisher;  // on IO 2
        neighbour.client.set_resp3(true);
        track(tracker, 0);
        track(neighbour, 0);
        const std::string tail(100, 'x');
        const auto name = [&](unsigned i) { return key('d', i) + tail; };
        unsigned lost = 0, k = 0;
        for (;; ++k) {
            const uint32_t from = tracker.client.ifid_thread(), to = from == 1 ? 2 : 1;
            for (unsigned i = 0; i < 4; ++i) {
                io[from].tracking_register_key(7, name(i), {tracking_clock_commit(), 0});
                if (i % 2) io[2].tracking_register_key(9, name(i), {tracking_clock_commit(), 0});
            }
            std::string error;
            check(io[to].prepare_client_transfer_capacity(1) &&
                      io[from].request_client_transfer(&tracker.client, to, error), error.c_str());
            fail_bytes = name(0).size() + 1;
            fail_after = k;
            failed = 0;
            install(to);
            fail_bytes = 0;
            settle();
            const bool flushed = tracker.wire.find("\r\n_\r\n") != std::string::npos;
            check(flushed == bool(failed), "a lost key costs exactly one whole-cache invalidation");
            lost += flushed;
            tracker.wire.clear();
            neighbour.wire.clear();
            for (unsigned i = 0; i < 4; ++i)
                io[0].tracking_broadcast_keys({name(i)}, 0, tracking_clock_commit());
            settle();
            unsigned mine = 0, other = 0;
            for (unsigned i = 0; i < 4; ++i) {
                mine += tracker.wire.find(name(i)) != std::string::npos;
                other += neighbour.wire.find(name(i)) != std::string::npos;
            }
            check((flushed || mine == 4) && other == 2, "no key without an invalidation");
            check(!server.climon_tracking_items() && !server.climon_tracking_keys(),
                  "correct counts");
            tracker.wire.clear();
            neighbour.wire.clear();
            if (!failed) break;
        }
        std::printf("%u failing copies, %u whole-cache invalidations\n", k, lost);
        check(k >= 4, "faults reached");
    }
};
}

int main(int argc, char** argv) {
    using T = tomo::LbPlannerTest;
    T::check(argc >= 2 && tomo::command_registry_init(false), "a mode, and maybe a seed");
    auto test = std::make_unique<T>();
    if (argc > 2) test->random.seed(std::stoul(argv[2]));
    const std::string_view mode(argv[1]);
    if (mode == "messages") test->walk(T::Messages);
    else if (mode == "direct") test->walk(T::Direct);
    else if (mode == "redirect") test->walk(T::Redirect);
    else if (mode == "flush") test->walk(T::Flushes);
    else if (mode == "routes") test->walk(T::Routes);
    else if (mode == "walk") test->walk(T::kExact);
    else if (mode == "tight") test->walk(T::kExact | T::Flushes, 300);
    else if (mode == "drain") test->drain();
    else if (mode == "oom") test->oom();
    else return 2;
    std::printf("PASS %s\n", argv[1]);
    std::fflush(stdout);
    std::_Exit(0);
}
