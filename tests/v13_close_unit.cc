// Close card: what a connection still owes when it closes (v13_loop.h has the hand-driven loop).
// v13_close_live.py checks the same rules end to end.
#include "tests/v13_loop.h"

namespace tomo {
struct NetcmdRegression {
#include "v13_loop.inc"

    // E.N03. The kernel completed a receive before CLIENT KILL closed the connection. The command
    // issued before the kill runs once, and the bytes behind it start nothing.
    static void late_receive() {
        Loop<false> loop;
        auto victim = loop.connect(), other = loop.connect();
        const std::string counter = loop.key(0, "late");
        loop.pass();
        loop.send(victim, wire({"INCR", counter}));
        while (victim.client->rob().dispatch_id() == 0) loop.pass();
        loop.pass();  // the next receive is armed
        require(victim.client->recv_armed(), "an outstanding receive");
        loop.send(victim, wire({"INCR", counter}) + wire({"INCR", counter}));
        loop.io.ring_.submit_and_reap();
        require(loop.io.ring_.buffered_completion_ready(), "a positive completion not yet consumed");
        loop.io.force_close_client(victim.client);
        const auto rest = loop.finish(victim);
        check(rest.ended && loop.released(victim), "N03 the killed connection is released");
        check(rest.bytes.empty(), "N03 a killed connection gets no reply");
        const std::string value = loop.ask(other, wire({"GET", counter}));
        check(value == bulk("1"), "N03 only the command issued before the kill runs: " + value);
    }

    // E.N01. No submission entry while the last replies of a closing connection are served.
    static void missing_entry() {
        Loop<false> loop;
        auto conn = loop.connect();
        loop.pass();
        loop.send(conn, wire({"PING"}) + wire({"QUIT"}));
        loop.io.ring_.submit_and_reap();
        require(loop.io.ring_.buffered_completion_ready(), "the request arrived");
        auto& entries = loop.io.ring_.raw()->sq.ring_entries;
        const unsigned size = std::exchange(entries, 0u);
        for (unsigned i = 0; i < 4; ++i) loop.pass();
        entries = size;
        const auto got = loop.finish(conn);
        check(got.bytes == "+PONG\r\n+OK\r\n" && got.ended,
              "N01 replies wait for a submission entry: '" + got.bytes + "'");
        check(loop.released(conn), "N01 the connection is released");
    }

    // K.N5. The peer sent FIN, reads nothing for an hour, then reads everything.
    template <bool kEp>
    static void half_close_clock() {
        Loop<kEp> loop;
        auto conn = loop.connect();
        const std::string value(3 << 20, 'v');  // more than a Unix socket buffers
        const std::string key = loop.key(0, "big");
        const std::string request = wire({"SET", key, value});
        std::string seeded;
        for (size_t at = 0; seeded.empty();) {
            const ssize_t n = ::send(conn.peer, request.data() + at, request.size() - at, MSG_DONTWAIT);
            if (n > 0) at += n;
            loop.turns(1);
            seeded = loop.read(conn);
        }
        require(seeded == "+OK\r\n", "value stored");
        loop.send(conn, wire({"GET", key}) + wire({"PING"}));
        require(!::shutdown(conn.peer, SHUT_WR), "peer FIN");
        loop.turns(20);
        require(loop.io.receive_eof_pending(conn.client) && conn.client->buffered_output_bytes(),
                "half-closed with unsent output");
        const uint64_t now = now_ns() / 1000000;
        for (const uint64_t ms : {999, 1000, 1001, 1100, 5000, 3600000}) {
            (void)loop.io.deferred_timer_pass(now + ms);
            if (conn.client->closing()) {
                check(false, "K.N5 a half-closed reader is cut off after " + std::to_string(ms) + " ms");
                return;
            }
        }
        const auto got = loop.finish(conn);
        check(got.ended && got.bytes == bulk(value) + "+PONG\r\n",
              "K.N5 every reply arrives in order: " + std::to_string(got.bytes.size()) + " bytes");
        check(loop.released(conn), "K.N5 the connection is released");
    }

    // E.N02. The cancellation of a multishot receive came too late to end it, and the peer is quiet.
    static void late_cancel() {
        Loop<false> loop;
        require(loop.io.msr_on_, "multishot receive");
        auto conn = loop.connect(true);
        for (unsigned i = 0; i < 4; ++i) loop.pass();
        require(conn.client->msr_armed(), "an armed multishot receive");
        conn.client->msr_set(Client::kMsrCancel);  // answered -EALREADY: the request lives on
        loop.send(conn, wire({"QUIT"}));
        const auto got = loop.finish(conn);
        check(got.bytes == "+OK\r\n" && got.ended && loop.released(conn),
              "N02 a quiet peer keeps the closed connection");
    }

    // E.K01. An older transaction wounds the command, and the connection closes before the retry.
    // An orderly close still owes the command and its reply. A lost connection abandons both.
    // QUIT waits for every older command (core/broad_order.h) and these groups hold the parser, so
    // the state is set directly. v13_close_strict_unit.cc has the reader that a close can overtake.
    static void wounded(const char* command, bool forced) {
        Loop<true> loop;
        auto conn = loop.connect(), other = loop.connect();
        const std::string a = loop.key(0, "a"), b = loop.key(1, "b");
        std::string request, reply = "+OK\r\n", want_a = "$-1\r\n", want_b = bulk("v");
        const std::string name(command);
        if (name != "msetnx")
            require(loop.ask(other, wire({"SET", a, "v"})) == "+OK\r\n", "source key");
        if (name == "rename") {
            request = wire({"RENAME", a, b});
        } else if (name == "msetnx") {
            request = wire({"MSETNX", a, "v", b, "v"});
            reply = ":1\r\n";
            want_a = want_b;
        } else if (name == "exec") {
            require(loop.ask(conn, wire({"MULTI"})) == "+OK\r\n" &&
                        loop.ask(conn, wire({"DEL", a})) == "+QUEUED\r\n" &&
                        loop.ask(conn, wire({"SET", b, "v"})) == "+QUEUED\r\n", "transaction queued");
            request = wire({"EXEC"});
            reply = "*2\r\n:1\r\n+OK\r\n";
        } else {
            request = wire({"EVAL", "redis.call('DEL', KEYS[1]) return redis.call('SET', KEYS[2], 'v')",
                            "2", a, b});
        }
        loop.send(conn, request);
        const uint64_t slot = conn.client->rob().dispatch_id();
        for (unsigned i = 0; i < 100 && conn.client->rob().dispatch_id() == slot; ++i) loop.pass();
        require(conn.client->rob().dispatch_id() == slot + 1, "command issued");
        Op& op = conn.client->rob().at(slot);
        // What txn_wound leaves for the older transaction's victim, before any owner has run it.
        TxnPhase placing = TxnPhase::Placing;
        uint64_t undecided = 0;
        if (op.has_multi_state()) {
            auto& unit = *static_cast<MultiExecState*>(op.multi_state());
            require(unit.decision.phase.compare_exchange_strong(placing, TxnPhase::Wounded) &&
                        unit.decision.epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch),
                    "EXEC wounded");
            unit.decision.aborted.store(true);
        } else {
            ScatterState* unit = op.scatter_state();
            require(unit && unit->group_attempt() &&
                        unit->group_attempt()->phase.compare_exchange_strong(placing, TxnPhase::Wounded) &&
                        unit->epoch.compare_exchange_strong(undecided, kAtomicCancelledEpoch),
                    "group wounded");
            unit->aborted.store(true);
        }
        if (forced) {
            loop.io.force_close_client(conn.client);
            reply.clear();
            want_a = name == "msetnx" ? "$-1\r\n" : bulk("v");
            want_b = "$-1\r\n";
        } else {
            conn.client->mark_closing();
            loop.io.mark_active(conn.client);
        }
        const auto got = loop.finish(conn);
        const std::string label = "K01 " + name + (forced ? ", lost connection: " : ", orderly close: ");
        check(got.bytes == reply, label + "the reply was '" + got.bytes + "'");
        check(got.ended && loop.released(conn), label + "the connection is not released");
        const std::string value_a = loop.ask(other, wire({"GET", a}));
        const std::string value_b = loop.ask(other, wire({"GET", b}));
        check(value_a == want_a && value_b == want_b, label + "wrong keys afterwards");
    }

    // The seven IO threads this process does not run have no clients. Give their KILL answers.
    template <class L>
    static void answer_for_others(L& loop) {
        for (uint32_t tid : loop.f.server.placement().ifid_threads()) {
            if (tid == loop.f.io_id) continue;
            std::deque<PubSubEvent*> requests;
            loop.f.server.thread(tid).take_pubsub_events(requests);
            for (PubSubEvent* request : requests) {
                loop.f.server.client_scatter_io_replied();
                PubSubEvent* result = loop.io.pubsub_new_event(PubSubEventKind::ClientKillResult);
                result->conn_id = request->conn_id;
                result->op_id = request->op_id;
                loop.io.pubsub_post(loop.f.io_id, result);
                loop.io.pubsub_delete_event(request);
            }
        }
    }

    // E.K03. KILL answers after the victim's accepted commands, not merely after its socket closed.
    static void kill_order() {
        Loop<true> loop;
        auto killer = loop.connect(), victim = loop.connect(), second = loop.connect();
        const std::string key = loop.key(0, "fence");
        const auto kill = [&](const std::string& request) {
            loop.send(killer, request);
            std::string early;
            for (unsigned i = 0; i < 50; ++i) {  // no owner runs meanwhile
                loop.pass();
                answer_for_others(loop);
                early += loop.read(killer);
            }
            return early;
        };
        const auto issue = [&](auto& conn, const std::string& value) {
            loop.send(conn, wire({"SET", key, value}));
            for (unsigned i = 0; i < 100 && conn.client->rob().quiesced(); ++i) loop.pass();
            require(!conn.client->rob().quiesced(), "the victim's write waits for its owner");
        };
        const auto expect = [&](const std::string& early, const std::string& want, const char* what) {
            check(early.empty(), std::string("K03 KILL answered before the write of ") + what);
            const std::string got = early + loop.ask(killer, wire({"GET", key}), want.size() - early.size());
            check(got == want, std::string("K03 the count, then the write of ") + what + ": " + got);
        };
        issue(victim, "one");
        expect(kill(wire({"CLIENT", "KILL", "ID", std::to_string(victim.id)})), ":1\r\n" + bulk("one"),
               "its victim");
        // The same for a client whose connection was already gone. It is not counted again.
        issue(second, "two");
        loop.io.force_close_client(second.client);
        expect(kill(wire({"CLIENT", "KILL", "TYPE", "normal", "SKIPME", "yes"})), ":0\r\n" + bulk("two"),
               "a lost connection");
    }

    // Two clients on two IO threads kill each other. Each has only its own KILL in flight, which
    // must not count as work to wait for, or neither would ever get its answer.
    static void kill_mutual() {
        Loop<true> loop;
        auto one = loop.connect();
        loop.send(one, wire({"CLIENT", "KILL", "ID", "7"}));  // the other client, on IO thread 0
        for (unsigned i = 0; i < 20; ++i) loop.pass();
        require(!one.client->rob().quiesced(), "a KILL that waits for the other thread");
        PubSubEvent* event = loop.io.pubsub_new_event(PubSubEventKind::ClientKillRequest);
        event->origin_io = 0;
        event->conn_id = 7;
        event->client_filter_mask = ClientFilterId;
        event->client_id = one.id;
        loop.f.server.client_scatter_started();
        loop.io.pubsub_post(loop.f.io_id, event);
        for (unsigned i = 0; i < 20; ++i) loop.pass();
        std::deque<PubSubEvent*> events;
        loop.f.server.thread(0).take_pubsub_events(events);
        uint64_t killed = 0;
        for (PubSubEvent* answer : events) {
            if (answer->kind == PubSubEventKind::ClientKillResult) killed += answer->count;
            loop.io.pubsub_delete_event(answer);
        }
        check(killed == 1, "K03 two clients that kill each other wait forever");
    }

    // E.K02. The command ran for 3.4 s on the connection's own IO thread, under `timeout 1`. The
    // clock of that pass stood still, so the reply carries the second in which the command began.
    static void timeout_own_thread() {
        Loop<true> loop;
        loop.f.server.set_timeout(1);
        auto conn = loop.connect();
        loop.turns(2);
        const auto cron = [&](uint64_t beat_ms, uint64_t now_ms) {
            loop.io.client_cron_beat_ms_ = beat_ms;
            loop.io.cached_now_ms_ = now_ms;
            loop.io.cached_now_s_ = static_cast<uint32_t>(now_ms / 1000);
            (void)loop.io.client_cron_pass(10);
            return !conn.client->closing();
        };
        conn.client->set_last_interaction_s(50);
        if (!cron(50'100, 53'400)) {
            check(false, "K02 the thread's own command was counted as the client's silence");
            return;
        }
        uint64_t now_ms = 53'500;
        while (now_ms < 60'000 && cron(now_ms, now_ms)) now_ms += 100;
        check(now_ms >= 54'000 && now_ms <= 56'000,
              "K02 true silence still ends the connection: " + std::to_string(now_ms) + " ms");
    }

    // E.K04. Whole-second clocks for MAXAGE. A connection that still sends its last replies counts.
    static void kill_filter() {
        Loop<true> loop;
        auto killer = loop.connect();
        loop.io.cached_now_ms_ = 10'900;
        auto old = loop.connect();
        PubSubEvent event;
        event.client_filter_mask = ClientFilterMaxAge;
        event.client_max_age = 2;
        check(command_client_filter_match(*old.client, event, 12'000) &&
                  !command_client_filter_match(*old.client, event, 11'999),
              "K04 connected in second 10, MAXAGE 2 matches from second 12");

        const std::string key = loop.key(0, "big");
        require(loop.ask(killer, wire({"SET", key, std::string(100'000, 'v')})) == "+OK\r\n",
                "value stored");
        std::string many;
        for (unsigned i = 0; i < 20; ++i) many += wire({"GET", key});
        loop.send(old, many + wire({"QUIT"}));
        loop.turns(100);
        require(!loop.released(old) && old.client->closing() && old.client->buffered_output_bytes(),
                "a close that waits to send");
        loop.send(killer, wire({"CLIENT", "KILL", "ID", std::to_string(old.id)}));
        std::string got;
        for (unsigned i = 0; i < 50; ++i) {
            loop.pass();
            answer_for_others(loop);
            got += loop.read(killer);
        }
        check(got == ":1\r\n" && loop.released(old), "K04 KILL ends a close that waits to send: " + got);
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using N = tomo::NetcmdRegression;
    std::vector<tomo::HandCase> cases{
        {"late_receive", N::late_receive},
        {"missing_entry", N::missing_entry},
        {"half_close_clock uring", N::half_close_clock<false>},
        {"half_close_clock epoll", N::half_close_clock<true>},
        {"late_cancel", N::late_cancel},
        {"kill_order", N::kill_order},
        {"kill_mutual", N::kill_mutual},
        {"kill_filter", N::kill_filter},
        {"timeout_own_thread", N::timeout_own_thread},
    };
    for (const char* command : {"rename", "msetnx", "exec", "script"})
        for (const bool forced : {false, true})
            cases.push_back({command, [=] { N::wounded(command, forced); }});
    return tomo::run_hand_cases("v13_close_unit", cases, argc > 1 ? argv[1] : nullptr, N::failures);
}
