// Boundary card: SWAPDB against parked waits, late workers and cached reads. v13_loop.h has the
// hand-driven loop. v13_boundary_live.py checks the same rules on a server.
#include "tests/v13_loop.h"
#include "src/cmd/multidb.cc"

#include <optional>
#include <sys/mman.h>

namespace tomo {
// The supervision clock is set back instead of waiting. The base counts from the publication, the
// repair from the monitor's first look.
struct DatabaseMapTest {
    template <class State>
    static void age(State& s, uint64_t ms) {
        const uint64_t past = now_ns() / 1000000 - ms;
        if constexpr (requires { s.supervision_since_ms; }) {
            if (!s.retired.empty()) s.retired.front().since_ms = past;
            if (s.oldest_since_ms.load()) s.oldest_since_ms.store(past);
            if (s.boundary_since_ms.load()) s.boundary_since_ms.store(past);
            s.supervision_since_ms.store(past);
        } else {
            s.release_watch = {s.oldest_since_ms.load(), past, false};
            s.drain_watch = {s.boundary_since_ms.load(), past, false};
        }
    }
    // What two monitor ticks write to the log.
    static std::string log_of(DatabaseMap& map, Server& server) {
        std::fflush(stderr);
        const int saved = ::dup(2), file = ::memfd_create("log", 0);
        ::dup2(file, 2);
        map.monitor(server);
        map.monitor(server);
        std::fflush(stderr);
        ::dup2(saved, 2);
        std::string text(static_cast<size_t>(::lseek(file, 0, SEEK_END)), '\0');
        const auto got = ::pread(file, text.data(), text.size(), 0);
        ::close(file);
        ::close(saved);
        return text.substr(0, got < 0 ? 0 : got);
    }
    static unsigned count(const std::string& text, const char* word) {
        unsigned n = 0;
        for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) ++n;
        return n;
    }

    struct Late {
        size_t held = 0, after = 0;
        unsigned lines = 0;
        bool safe = false;
    };
    // O.S02, K.H8. Worker 1 is inside a pass that started before two further swaps, for an hour.
    // `busy`: another worker is inside a long command as well.
    static Late late_release(bool busy) {
        Late result;
        Server server;
        auto& map = server.databases();
        if (!map.bind_workers(2, &server) || !map.swap(0, 1)) ::_exit(2);
        auto& s = *map.state_;
        map.quiescent(server, 1);
        {
            Server::DatabaseWorkScope pass(server, 1);
            const DatabaseMap::Read held(map);
            if (!map.swap(0, 1) || !map.swap(0, 1)) ::_exit(2);
            map.quiescent(server, 0);
            std::optional<Server::DatabaseWorkScope> command;
            if (busy) command.emplace(server, 0);
            age(s, 3'600'000);
            result.lines = count(log_of(map, server), "waits for a worker");
            result.held = s.retired.size();
            result.safe = held[0] == 1 && map.capture()[0] == 1;
        }
        map.quiescent(server, 1);
        map.monitor(server);
        result.after = s.retired.size();
        return result;
    }
    // K.H8, L.H07. A worker does not acknowledge a swap's drain for an hour.
    static unsigned late_drain() {
        Server server;
        auto& map = server.databases();
        if (!map.bind_workers(2, &server)) ::_exit(2);
        map.boundary_started();
        age(*map.state_, 3'600'000);
        const unsigned lines = count(log_of(map, server), "waits for a worker");
        map.boundary_finished();
        return lines;
    }
};

struct NetcmdRegression {
#include "v13_loop.inc"

    static void late_release(bool busy) {
        const auto late = DatabaseMapTest::late_release(busy);
        check(late.held == 2 && late.safe, "S02 both old maps stay for the late worker");
        check(late.lines == 1, "S02 the log names the wait once: " + std::to_string(late.lines));
        check(late.after == 0, "S02 its acknowledgement releases both");
    }
    static void late_drain() {
        check(DatabaseMapTest::late_drain() == 1, "H8 a late drain is reported once and waited for");
    }

    // L.L01. A parked WAIT or WAITAOF does not hold a swap, whichever way the swap comes.
    static void parked(std::initializer_list<std::string> wait, bool exec) {
        Loop<true> loop(16);
        auto waiter = loop.connect(), swapper = loop.connect(), reader = loop.connect();
        const std::string key = loop.key(0, "k");
        require(loop.ask(waiter, wire({"SET", key, "v"})) == "+OK\r\n", "a write in database 0");
        loop.send(waiter, wire(wait));
        loop.turns(4);
        require(waiter.client->blocked() && waiter.client->barrier_held_by(BarrierOwner::Wait),
                "the wait is parked");
        std::string swap = wire({"SWAPDB", "0", "1"}), want = "+OK\r\n";
        if (exec) {
            swap = wire({"MULTI"}) + swap + wire({"EXEC"});
            want = "+OK\r\n+QUEUED\r\n*1\r\n+OK\r\n";
        }
        const std::string got = loop.ask(swapper, swap, want.size());
        check(got == want, "L01 the swap answers: '" + got + "'");
        const std::string moved = loop.ask(reader, wire({"SELECT", "1"}) + wire({"GET", key}), 12);
        check(moved == "+OK\r\n" + bulk("v"), "L01 other clients go on in the new map: '" + moved + "'");
        check(waiter.client->blocked() && loop.read(waiter).empty(), "L01 the wait goes on");
    }

    // The fence itself. An unfinished write holds the swap, and the WAIT behind it does not even
    // park before that write has finished.
    static void write_fence() {
        Loop<true> loop(16);
        auto waiter = loop.connect();
        const std::string key = loop.key(0, "k");
        loop.send(waiter, wire({"SET", key, "v"}) + wire({"WAIT", "1", "0"}));
        for (unsigned i = 0; i < 4; ++i) loop.pass();  // no owner runs
        require(waiter.client->rob().dispatch_id() == 1, "the write waits for its owner");
        check(!multidb_io_drained(*loop.io.self_), "L01 an unfinished write must hold the swap");
        loop.turns(4);
        require(waiter.client->barrier_held_by(BarrierOwner::Wait), "the wait is parked");
        check(multidb_io_drained(*loop.io.self_), "L01 only the parked wait is left");
    }

    // L.D03, C.C08. Cached names mean another database after a swap.
    enum class Swap { Plain, Exec, Same, Aborted };
    static void tracking(Swap how) {
        Loop<true> loop(16);
        auto cache = loop.connect(), other = loop.connect();
        const std::string push = ">2\r\n$10\r\ninvalidate\r\n_\r\n";
        const std::string hit = loop.key(0, "hit"), miss = loop.key(1, "miss");
        require(loop.ask(other, wire({"SET", hit, "old"})) == "+OK\r\n", "cached value");
        (void)loop.ask(cache, wire({"HELLO", "3"}));
        require(loop.ask(cache, wire({"CLIENT", "TRACKING", "ON"})) == "+OK\r\n", "tracking on");
        const auto read = [&] {
            const std::string want = bulk("old") + "_\r\n";
            return loop.ask(cache, wire({"GET", hit}) + wire({"GET", miss}), want.size()) == want;
        };
        require(read(), "a cached hit and a cached miss");
        std::string swap = wire({"SWAPDB", "0", how == Swap::Same ? "0" : "1"}), want = "+OK\r\n";
        if (how == Swap::Aborted) {
            require(loop.ask(other, wire({"WATCH", "w"})) == "+OK\r\n", "watch");
            require(loop.ask(cache, wire({"SET", "w", "x"})) == "+OK\r\n", "dirty watch");
        }
        if (how == Swap::Exec || how == Swap::Aborted) {
            swap = wire({"MULTI"}) + swap + wire({"EXEC"});
            want = "+OK\r\n+QUEUED\r\n" + std::string(how == Swap::Exec ? "*1\r\n+OK\r\n" : "*-1\r\n");
        }
        require(loop.ask(other, swap, want.size()) == want, "the swap's own reply");
        loop.turns(4);
        const std::string pushed = loop.read(cache);
        const bool changes = how == Swap::Plain || how == Swap::Exec;
        check(pushed == (changes ? push : ""),
              "D03 the cache is told exactly when names change: '" + pushed + "'");
    }
    // The connection that swaps can cache too. EXEC's reply holds a value read before its own swap,
    // so the invalidation follows it. A plain swap's comes before +OK, like FLUSHALL's.
    static void tracking_self() {
        const std::string push = ">2\r\n$10\r\ninvalidate\r\n_\r\n";
        for (const bool exec : {false, true}) {
            Loop<true> loop(16);
            auto cache = loop.connect();
            const std::string hit = loop.key(0, "hit");
            require(loop.ask(cache, wire({"SET", hit, "old"})) == "+OK\r\n", "cached value");
            (void)loop.ask(cache, wire({"HELLO", "3"}));
            require(loop.ask(cache, wire({"CLIENT", "TRACKING", "ON"})) == "+OK\r\n", "tracking on");
            const std::string swap = wire({"SWAPDB", "0", "1"});
            const std::string want = exec ? "+OK\r\n+QUEUED\r\n+QUEUED\r\n*2\r\n" + bulk("old") +
                                                "+OK\r\n" + push
                                          : bulk("old") + push + "+OK\r\n";
            const std::string got = loop.ask(
                cache, exec ? wire({"MULTI"}) + wire({"GET", hit}) + swap + wire({"EXEC"})
                            : wire({"GET", hit}) + swap,
                want.size());
            check(got == want, "D03 own swap, " + std::string(exec ? "EXEC" : "plain") + ": '" + got + "'");
        }
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using N = tomo::NetcmdRegression;
    const std::vector<tomo::HandCase> cases{
        {"late_release idle", [] { N::late_release(false); }},
        {"late_release busy", [] { N::late_release(true); }},
        {"late_drain", N::late_drain},
        {"parked WAIT", [] { N::parked({"WAIT", "1", "0"}, false); }},
        {"parked WAIT, finite", [] { N::parked({"WAIT", "1", "600000"}, false); }},
        {"parked WAIT, EXEC", [] { N::parked({"WAIT", "1", "0"}, true); }},
        {"parked WAITAOF", [] { N::parked({"WAITAOF", "0", "1", "0"}, false); }},
        {"parked WAITAOF, EXEC", [] { N::parked({"WAITAOF", "0", "1", "0"}, true); }},
        {"write_fence", N::write_fence},
        {"tracking plain", [] { N::tracking(N::Swap::Plain); }},
        {"tracking EXEC", [] { N::tracking(N::Swap::Exec); }},
        {"tracking same", [] { N::tracking(N::Swap::Same); }},
        {"tracking aborted", [] { N::tracking(N::Swap::Aborted); }},
        {"tracking_self", N::tracking_self},
    };
    return tomo::run_hand_cases("v13_boundary_unit", cases, argc > 1 ? argv[1] : nullptr, N::failures);
}
