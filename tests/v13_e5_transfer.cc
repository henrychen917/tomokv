// C1p's production loops, four physical owners, real ring and socket pairs.
// File a long timeout and advance just the registry clock, never sleep to arm a race.
#define main c1p_cases
#include "v13_c1p_unit.cc"
#undef main

struct Transfer : tomo::CoreConcurrencyTest {
    static void run() {
        auto& crew = *new Crew;
        const int32_t s = crew.shard_of(A), x = crew.shard_of(C);
        const auto key = crew.key(s, "stream"), source = crew.key(x, "source");
        const auto p = crew.connect(P), other = crew.connect(C);
        auto deadline = [&](unsigned tid) {
            int64_t at = 0;
            crew.on(tid, [&] { at = blocking_owner_deadline(crew.server.thread(tid), INT64_MAX); });
            return at;
        };
        auto fire = [&](unsigned tid, int64_t now) {
            crew.on(tid, [&] {
                blocking_owner_cycle(crew.server, crew.server.thread(tid),
                                     crew.owners[tid].ring(), now, true);
            });
        };
        auto read = [&] {
            Crew::send(p, wire({"XREAD", "BLOCK", "60000", "STREAMS", key, "$"}));
            crew.all(6);
            require(crew.server.blocking_waiters() == 1, "XREAD parked");
        };
        read();
        const auto at = deadline(A);
        require(at > tomo::now_realtime_ms() && at != INT64_MAX, "absolute timeout");
        crew.install(s, B);
        require(crew.settle() && crew.server.worker_of_shard(s) == B, "adopted");
        check(deadline(A) == INT64_MAX && deadline(B) == at, "the same deadline, new owner only");
        fire(A, at);
        fire(B, at - 1);
        crew.all(3);
        check(Crew::receive(p).empty(), "not early");
        fire(B, at);
        crew.all(6);
        check(Crew::receive(p) == "*-1\r\n", "one timeout after adoption");
        check(!crew.server.blocking_waiters(), "old registration released");

        read();
        auto next = deadline(B);
        require(next > tomo::now_realtime_ms() && next != INT64_MAX, "second timeout");
        check(crew.ask(other, wire({"CLIENT", "UNBLOCK", std::to_string(p.id), "ERROR"})) ==
                  ":1\r\n", "cancel wins");
        crew.all(6);
        check(Crew::receive(p).starts_with("-UNBLOCKED "), "cancel reply");
        for (unsigned i = 0; i <= 64; ++i)
            require(crew.ask(p, wire({"PING"})) == "+PONG\r\n", "reuse the ROB slot");
        fire(B, next);
        check(!crew.server.blocking_waiters() && deadline(B) == INT64_MAX &&
              crew.ask(p, wire({"PING"})) == "+PONG\r\n", "no stale timeout after reuse");

        read();
        next = deadline(B);
        require(next > tomo::now_realtime_ms() && next != INT64_MAX, "close timeout");
        ::close(p.fd);
        require(crew.soon([&] { return crew.gone(p); }), "client freed");
        fire(B, next);
        check(!crew.server.blocking_waiters() && deadline(B) == INT64_MAX, "no stale timeout after close");

        const auto r = crew.connect(P);
        for (bool exec : {false, true}) {
            Crew::send(r, wire({"BLPOP", key, "0"}));
            crew.all(6);
            require(crew.server.blocking_waiters() == 1, "BLPOP parked");
            require(crew.ask(other, wire({"RPUSH", source, "e"})) == ":1\r\n", "source ready");
            auto move = wire({"LMOVE", source, key, "LEFT", "RIGHT"});
            if (exec) move = wire({"MULTI"}) + move + wire({"EXEC"});
            Crew::send(other, move);
            crew.all(20);
            check(Crew::receive(other).ends_with(bulk("e")), "LMOVE result");
            check(Crew::receive(r) == "*2\r\n" + bulk(key) + bulk("e") &&
                  !crew.server.blocking_waiters(), exec ? "EXEC wake" : "LMOVE wake");
        }
    }
};

int main() {
    alarm(60);
    if (!tomo::command_registry_init(true)) return 2;
    Transfer::run();
    std::printf("%s E5 handoff, cancel, ROB reuse, close, LMOVE, EXEC\n",
                Transfer::failures ? "FAIL" : "PASS");
    std::fflush(stdout);
    std::_Exit(Transfer::failures != 0);
}
