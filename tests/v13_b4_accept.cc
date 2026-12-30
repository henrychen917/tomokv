// Reuse the state-only Server, real epoll registrations, socket wrappers and
// joined-owner checks. No listeners, workers, benchmark or gate.
#define main c1_accept_unit
#include "acceptbalance_unit.cc"
#undef main

namespace tomo {
struct ScriptBusyTest {
    using Fixture = CoreConcurrencyTest::Fixture;
    static void defaults(Fixture& f) {
        // The inherited fixture explicitly turns CPU steering off. Restore
        // the shipping configuration before the first admission.
        const Config cfg;
        const_cast<Config&>(f.server.cfg()).pin_threads = cfg.pin_threads;
        for (unsigned i = 0; i < f.server.nthreads(); ++i)
            napi_init_io(i, f.server.placement().cpu_of_thread(i));
    }
    static void accept(Fixture& f, unsigned from, int cpu, bool local = false) {
        int fd = ::socket(local ? AF_UNIX : AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        require(fd >= 0, "socket");
        const NapiIncoming in{cpu, 0, 0, 0};
        f.loops[from].admit_retained_fd<true>(fd, local ? UrKind::UnixAccept : UrKind::Accept, &in);
    }
    static void drain(Fixture& f) {
        for (unsigned i = 0; i < f.server.nthreads(); ++i)
            f.loops[i].collect_retire_work<true, true>(true);
        f.zeros();
    }
    // Without a home every difference is evened out. With one, that worker may have up to twice as many as
    // the one with the fewest, and then gets the next.
    static void even(Fixture& f, unsigned clients, bool homed = false) {
        drain(f);
        unsigned lo = UINT32_MAX, hi = 0, total = 0;
        for (unsigned i = 0; i < f.server.nthreads(); ++i) {
            const auto count = f.server.thread(i).client_count();
            require(f.server.thread(i).clients().size() == count, "owned count");
            lo = std::min(lo, count);
            hi = std::max(hi, count);
            total += count;
        }
        std::printf("owned=%u workers=%u min=%u max=%u\n", total, f.server.nthreads(), lo, hi);
        require(total == clients && f.server.live_clients() == clients, "every client landed");
        require(hi - lo <= 1 || (homed && accept_place::stays_home(hi - 1, lo)),
                "fresh fill or full refill must be even");
    }
    static void fill(bool local) {
        Fixture f(true, 32);
        defaults(f);
        for (unsigned i = 0; i < 256; ++i) accept(f, 0, -1, local);
        even(f, 256);
        for (unsigned i = 0; i < 16; ++i)
            while (f.server.thread(i).client_count())
                f.loops[i].close_client(f.server.thread(i).clients().back());
        require(f.server.live_clients() == 128, "partial close actually removed half");
        for (unsigned i = 0; i < 128; ++i)
            accept(f, 31, f.server.placement().cpu_of_thread(31), i % 2);
        even(f, 256, true);
    }
    static void concurrent() {
        constexpr unsigned n = 64;
        Fixture f(true, n);
        defaults(f);
        std::barrier start(n);
        std::vector<std::thread> work;
        for (unsigned i = 0; i < n; ++i) work.emplace_back([&, i] {
            start.arrive_and_wait();
            // A different number of accepts per worker with one packet CPU.
            for (unsigned j = 0; j < 1 + i % 4; ++j) {
                accept(f, i, f.server.placement().cpu_of_thread(0));
                f.loops[i].collect_retire_work<true, true>(true);
            }
        });
        for (auto& t : work) t.join();
        even(f, n / 4 * (1 + 2 + 3 + 4), true);
    }
    static void ties() {
        Fixture f;
        defaults(f);
        const int cpu = f.server.placement().cpu_of_thread(1);
        accept(f, 7, cpu);
        drain(f);
        require(f.server.thread(1).client_count() == 1, "incoming CPU wins count tie");
        accept(f, 7, cpu);
        drain(f);
        require(f.server.thread(1).client_count() == 1, "incoming CPU cannot bypass count");
        std::string info;
        napi_info(info, 1, true);
        require(info.find("placed_same_cpu=1") != std::string::npos, "actual owner telemetry");
    }
    static void tls(bool refuse, bool abandon) {
        TlsContext ctx(SSL_CTX_new(TLS_server_method()));
        require(ctx.native(), "TLS ctx");
        Fixture f;
        defaults(f);
        for (unsigned i = 0; i < 8; ++i) {
            f.loops[i].tls_context_ = refuse && i == 0 ? nullptr : &ctx;
            if (i) f.count(i, 1);
        }
        int fd[2];
        require(!::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fd),
                "TLS socketpair");
        f.loops[7].admit_retained_fd<true>(fd[0], UrKind::TlsAccept);
        require(f.server.accept_inflight(0) == 1 && f.loops[7].tls_slots_.empty(),
                "source posted TLS without attaching");
        if (!abandon) {
            f.server.thread(0).drain_clients_unmasked(
                [&](Client* c) { f.loops[0].script_busy_take_client<true>(c); });
            f.zeros();
            if (refuse) {
                require(f.server.thread(0).sig().accept_err == 1 && !f.server.live_clients() &&
                        ::fcntl(fd[0], F_GETFD) == -1 && errno == EBADF, "TLS refusal unwind");
            } else {
                require(f.server.thread(0).client_count() == 1 &&
                        f.server.thread(0).sig().tls_handshakes_started == 1 &&
                        f.loops[0].tls_slot_conn(f.server.thread(0).clients().back()),
                        "destination owns and starts TLS");
            }
        }
        ::close(fd[1]);
    }
};
}
int main(int argc, char** argv) {
    require(argc == 2 && tomo::command_registry_init(false), "case and registry");
    using Test = tomo::ScriptBusyTest;
    using Old = tomo::CoreConcurrencyTest;
    std::string test(argv[1]);
    if (test == "tcp" || test == "unix") Test::fill(test == "unix");
    else if (test == "concurrent") Test::concurrent();
    else if (test == "ties") Test::ties();
    else if (test == "tls" || test == "refuse" || test == "abandon")
        Test::tls(test == "refuse", test == "abandon");
    else if (test == "full") Old::full_channel();
    else if (test == "controls") {
        Old::publication();
        for (bool busy : {false, true}) {
            Old::receiver(busy, false, false);
            Old::receiver(busy, true, false);
            Old::receiver(busy, false, true);
        }
        Old::shutdown();
        Old::off_and_config();
    } else return 2;
    std::printf("PASS B4 %s\n", argv[1]);
}
