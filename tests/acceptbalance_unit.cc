// No worker, listener, ring, sleep or load generator. Exercise production admission,
// inbox consumers and joined-owner disposal with state-only owners and real socket fds.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#include <array>
#include <barrier>
#include <thread>
#include <openssl/ssl.h>
#define private public
#include "src/net/tls.h"
#undef private
#include "src/core/io_loop.h"
#include "tests/post_from.h"

namespace {
tomo::Server* observed_server = nullptr;
uint32_t observed_target = 0;
int observed_fd = -1;
bool fail_registration = false;
bool return_eof = false;
unsigned adoption_observations = 0;
void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL acceptbalance: %s\n", message); std::exit(1); }
}
}
extern "C" int __real_epoll_ctl(int, int, int, epoll_event*);
extern "C" int __wrap_epoll_ctl(int epfd, int op, int fd, epoll_event* event) {
    if (fd == observed_fd && op == EPOLL_CTL_ADD) {
        require(observed_server->accept_inflight(observed_target) == 1,
                "reservation covers registration, including failure");
        if (fail_registration) { errno = EINVAL; return -1; }
    }
    return __real_epoll_ctl(epfd, op, fd, event);
}
extern "C" ssize_t __wrap_recv(int fd, void*, size_t, int) {
    if (fd == observed_fd) {
        require(observed_server->accept_inflight(observed_target) == 1 &&
                    observed_server->thread(observed_target).client_count() >= 1,
                "reservation overlaps adopted count before receive/EOF");
        ++adoption_observations;
        if (return_eof) return 0;
    }
    errno = EAGAIN;
    return -1;
}
namespace tomo {
struct CoreConcurrencyTest {
    struct Fixture {
        Server server;
        std::unique_ptr<IoLoop[]> loops;
        std::vector<std::unique_ptr<Client>> dummy;
        Fixture(bool explicit_placement = true, unsigned n = 8) : loops(new IoLoop[n]) {
            cpu_set_t cpus;
            require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity");
            std::vector<int> allowed;
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) if (CPU_ISSET(cpu, &cpus)) allowed.push_back(cpu);
            require(allowed.size() >= 8, "eight allowed CPUs required");
            // No worker is started. Boot requires one distinct CPU per logical owner.
            while (allowed.size() < n) allowed.push_back(allowed.back() + 1);
            std::string domain, placement;
            for (unsigned i = 0; i < n; ++i) {
                if (i) domain += '+';
                domain += std::to_string(allowed[i]);
            }
            require(server.topo_.declare(domain.c_str(), {allowed, {}, {}}), "topology");
            if (explicit_placement) {
                for (unsigned i = 0; i < n; ++i) {
                    if (i) placement += ',';
                    placement += "ifid@" + std::to_string(allowed[i]);
                }
                require(server.placement_.build_fused(server.topo_, placement.c_str()), "fused");
            } else require(server.placement_.build_fused(server.topo_, nullptr), "automatic");
            require(server.placement_.total_threads() == n, "roles");
            Config cfg;
            cfg.shards = 16;
            cfg.databases = 1;
            cfg.thread_mode = ThreadMode::Fused;
            cfg.key_lb = cfg.client_lb = 0;
            cfg.protected_mode = 0;
            cfg.pin_threads = false;  // Exercise accept balancing rather than CPU placement.
            cfg.save.clear();
            require(server.init(cfg), "server state init");
            require(bool(server.accept_inflight_), "reservation book allocated");
            for (unsigned i = 0; i < n; ++i) {
                auto& io = loops[i];
                io.srv_ = &server;
                io.self_ = &server.thread(i);
                io.epoll_ = true;
                require(io.ep_.init(), "epoll set without ring/listener");
            }
        }
        ~Fixture() {
            observed_fd = -1;
            for (auto& c : dummy) server.thread(c->ifid_thread()).remove_client(c.get());
            dummy.clear();
            for (unsigned i = 0; i < server.nthreads(); ++i) {
                loops[i].initialized_ = true;
                loops[i].shutdown_clients_after_join();
                loops[i].shutdown_clients_after_join();
            }
            zeros();
            require(server.live_clients() == 0, "all global client slots released");
        }
        void zeros() {
            for (unsigned i = 0; i < server.nthreads(); ++i)
                require(server.accept_inflight(i) == 0, "all reservations zero directly");
        }
        void count(unsigned tid, unsigned n) {
            for (unsigned i = 0; i < n; ++i) {
                auto c = std::make_unique<Client>(-1);
                c->set_ifid_thread(tid);
                server.thread(tid).add_client(c.get());
                dummy.push_back(std::move(c));
            }
        }
        void reserve(unsigned target) {
            uint32_t seen = server.accept_inflight(target);
            require(server.accept_inflight_cas(target, seen, seen + 1), "fixture reservation");
        }
        Client* fresh(unsigned target) {
            int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            require(fd >= 0, "TCP socket without listener");
            auto* c = new Client(fd);
            c->set_ifid_thread(target);
            c->set_id(server.next_client_id().fetch_add(1));
            server.client_accepted();
            reserve(target);
            return c;
        }
        void observe(Client* c) {
            observed_server = &server;
            observed_target = c->ifid_thread();
            observed_fd = c->fd();
        }
        void post(unsigned from, Client* c, unsigned target) {
            require(post_from<Door::Client>(server.thread(target), from, c, loops[from].ring_,
                                                       server.thread(from).sig()), "publish");
        }
    };
    static void chooser() {
        for (unsigned n : {8u, 32u, 64u}) {
            Fixture f(true, n);
            auto& io = f.loops[n - 1];
            require(io.accept_balance_target().first == n - 1, "U1 equal loads stay local");
            f.count(n - 1, 3);
            io.accept_scan_ = 2;
            require(io.accept_balance_target().first == 2, "U1 rotating minimum");
            io.accept_scan_ = 2;
            require(io.accept_balance_target().first == 3, "U2 next choice sees reservation");
            f.server.accept_handoff_landed(2);
            f.server.accept_handoff_landed(3);
            f.zeros();
            io.accept_scan_ = 2;
            require(io.accept_balance_target().first == 2, "U2 release restores choice");
            f.server.accept_handoff_landed(2);
        }
        {
            Fixture f; f.count(7, 1);

            require(f.loops[7].accept_balance_target().first != 7, "U1 one extra client hands off");
            for (unsigned i = 0; i < 7; ++i)
                if (f.server.accept_inflight(i)) f.server.accept_handoff_landed(i);
        }
        {
            Fixture f(false);
            for (unsigned i = 0; i < 6; ++i) f.count(i, i == 0 ? 4 : 2);
            const auto target = f.loops[0].accept_balance_target().first;
            require(target >= 6 && target < 8, "U1 uses an empty fused worker");
            f.server.accept_handoff_landed(target);
        }
        std::puts("ok U1 chooser table; U2 reservation visibility/release (8/32/64, automatic)");
    }
    static void publication() {
        Fixture f;
        f.reserve(7); // own effective load, with an empty source client list
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        require(fd >= 0, "admission fd");
        f.loops[7].admit_retained_fd<true>(fd, UrKind::Accept);
        require(f.server.thread(7).clients().empty(), "U3 source never adopts");
        unsigned seen = 0;
        f.server.thread(0).drain_clients_unmasked([&](Client* c) {
            require(c && c->fd() == fd && c->ifid_thread() == 0 && !c->retire_queued() &&
                        !c->recv_armed(), "U3 exact fresh Client published with target owner");
            ++seen;
            f.observe(c);
            f.loops[0].adopt_accept_handoff<true>(c);
            int value = 0; socklen_t len = sizeof(value);
            require(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &len) == 0 && value == 1,
                    "TCP adoption preserves NODELAY");
            require(getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &value, &len) == 0 && value == 1,
                    "TCP adoption preserves keepalive");
            require(f.loops[0].socket_address(fd, false, true).find("unix") == std::string::npos,
                    "TCP address grammar");
        });
        require(seen == 1 && f.server.accept_inflight(0) == 0, "U3 one landing");
        f.server.accept_handoff_landed(7);
        std::puts("ok U3 production admission/publication/TCP adoption");
    }
    static void receiver(bool busy, bool failure, bool eof) {
        Fixture f;
        auto* fresh = f.fresh(0);
        f.observe(fresh);
        auto* completion = new Client(-1);
        completion->set_id(f.server.next_client_id().fetch_add(1));
        completion->set_ifid_thread(0);
        completion->retire_queued().store(true);
        completion->mark_dead(); // no socket or global slot; owned until shutdown
        f.server.thread(0).add_client(completion);
        f.post(1, fresh, 0); f.post(2, completion, 0); f.post(3, nullptr, 0);
        fail_registration = failure; return_eof = eof;
        adoption_observations = 0;
        if (busy) {
            f.server.thread(0).drain_clients_unmasked(
                [&](Client* c) { f.loops[0].script_busy_take_client<true>(c); });
            require(f.loops[0].script_busy_client_posts_.size() == 2 &&
                        completion->retire_queued(), "busy completion/null deferral unchanged");
        } else f.loops[0].collect_retire_work<true, true>(true);
        require(f.server.accept_inflight(0) == 0, "U4 exactly one decrement");
        if (failure) require(f.server.thread(0).sig().accept_err == 1 && fresh->dead(),
                             "epoll registration failure actually closed the fresh client");
        else require(adoption_observations == 1, "adoption overlap observed");
        f.loops[0].collect_retire_work<true, true>(true);
        f.zeros();
        require(!completion->retire_queued(), "completion eventually retires");
        fail_registration = return_eof = false;
        std::printf("ok U4 receiver=%s epoll_failure=%d EOF=%d\n", busy ? "busy" : "normal",
                    failure, eof);
    }
    static void shutdown() {
        Fixture f;
        auto* pending = f.fresh(3);
        f.loops[0].pending_handoffs_[3].push_back(pending);
        // Duplicate ownership reference must not double-release or double-delete.
        f.loops[0].pending_handoffs_[3].push_back(pending);
        auto* inbox = f.fresh(1);
        f.post(0, inbox, 1);
        auto* completion = new Client(-1);
        completion->set_ifid_thread(1); completion->mark_dead();
        completion->retire_queued().store(true);
        f.post(2, completion, 1); f.post(3, nullptr, 1);
        f.loops[0].initialized_ = f.loops[1].initialized_ = true;
        f.loops[0].shutdown_clients_after_join();
        require(f.server.accept_inflight(3) == 0 && f.server.accept_inflight(1) == 1,
                "pending released against recorded target only");
        f.loops[0].shutdown_clients_after_join();
        require(f.server.accept_inflight(1) == 1, "repeated cleanup does not release inbox");
        f.loops[1].shutdown_clients_after_join();
        f.loops[1].shutdown_clients_after_join();
        f.zeros();
        require(f.server.live_clients() == 0, "shutdown returns global reservations");
        std::puts("ok shutdown pending/inbox/duplicate/completion/null/repeated cleanup");
    }
    static void full_channel() {
        // One worker does not empty its inbox. What waits for it stays, in order; the
        // connections of the other workers go on.
        Fixture f;
        auto& io = f.loops[0];
        unsigned filled = 0;
        while (f.server.thread(1).post<Door::Client>(f.server.thread(0), io.ring_, nullptr) != Posted::Kept) ++filled;
        Client* kept[2];
        const auto arrive = [&](unsigned target) {
            auto* c = f.fresh(target);
            io.pending_handoffs_[target].push_back(c);
            return c;
        };
        kept[0] = arrive(1);
        arrive(2);
        kept[1] = arrive(1);
        arrive(3);
        arrive(2);
        require(io.flush_handoffs() == 3, "a full channel holds back its own connections only");
        require(io.flush_handoffs() == 0, "nothing more can go");
        unsigned seen = 0;
        for (unsigned tid : {2u, 3u})
            f.server.thread(tid).drain_clients_unmasked([&](Client* c) {
                require(c && c->ifid_thread() == tid, "each at its own worker");
                ++seen;
                f.loops[tid].script_busy_take_client<true>(c);
            });
        require(seen == 3, "all three arrived");
        f.server.thread(1).drain_clients_unmasked([&](Client* c) { require(!c, "fillers first"); });
        require(io.flush_handoffs() == 2, "room lets the rest go");
        unsigned at = 0;
        f.server.thread(1).drain_clients_unmasked([&](Client* c) {
            require(at < 2 && c == kept[at++], "in the order of their arrival");
            f.loops[1].script_busy_take_client<true>(c);
        });
        require(at == 2 && io.pending_handoffs_.empty(), "none left behind");
        std::printf("ok full channel of one worker (%u entries) and two others\n", filled);
    }
    static void tls_landing() {
        // Socketpair only. Leave a unique minimum and overload the acceptor.
        TlsContext context(SSL_CTX_new(TLS_server_method()));
        require(context.native() != nullptr, "TLS context");
        for (bool refuse : {false, true}) {
            Fixture f;
            for (unsigned i = 0; i < 8; ++i) {
                f.loops[i].tls_context_ = refuse && !i ? nullptr : &context;
                if (i) f.count(i, i == 7 ? 3 : 1);
            }
            int sockets[2];
            require(!::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                                  sockets), "TLS fixture socketpair");
            f.loops[7].admit_retained_fd<true>(sockets[0], UrKind::TlsAccept);
            require(f.server.accept_inflight(0) == 1 && f.loops[7].tls_slots_.empty() &&
                    !f.server.thread(7).sig().tls_handshakes_started &&
                    f.server.thread(7).client_count() == 3, "source hands off before TLS");
            for (unsigned i = 0; i < 8; ++i) {
                const auto n = f.server.thread(i).drain_clients_unmasked(
                    [&](Client* c) { f.loops[i].script_busy_take_client<true>(c); });
                require(n == (i == 0), "one TLS arrival at unique minimum");
            }
            f.zeros();
            auto& target = f.server.thread(0);
            if (refuse) {
                require(!target.client_count() && !target.sig().tls_handshakes_started &&
                        target.sig().accept_err == 1 && !f.server.live_clients() &&
                        ::fcntl(sockets[0], F_GETFD) == -1 && errno == EBADF,
                        "TLS refusal returns admission and closes the fd");
            } else {
                require(target.client_count() == 1 && target.sig().tls_handshakes_started == 1,
                        "destination starts one handshake");
                auto* c = target.clients().back();
                require(c->ifid_thread() == 0 && c->is_tls() &&
                        f.loops[0].tls_slot_conn(c) && f.loops[7].tls_slots_.empty(),
                        "TLS sidecar belongs exclusively to landing owner");
            }
            ::close(sockets[1]);
        }
        std::puts("ok U3 TLS landing and refusal on unique destination");
    }
    static void off_and_config() {
        for (const char* value : {"0", "1", "255", "256", "-1", "bad"}) {
            Config cfg; ConfigParseState state;
            const int rc = parse_config_args({"--accept-balance", value}, cfg, state, 2, "unit");
            require(rc != kConfigParsed, "retired accept-balance rejected");
        }
    }
    static void concurrent_landings() {
        Fixture f;
        // Four overloaded acceptors race for four lighter owners. Every owner
        // alone mutates its vector and drains its real production inbox.
        for (unsigned tid = 1; tid < 8; tid += 2) f.count(tid, 64);
        std::barrier start(8);
        std::atomic<unsigned> producers_done{0};
        std::array<unsigned, 8> remote{};
        std::vector<std::thread> workers;
        for (unsigned tid = 0; tid < 8; ++tid) workers.emplace_back([&, tid] {
            auto& io = f.loops[tid];
            start.arrive_and_wait();
            for (unsigned i = 0; i < 256; ++i) {
                const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                require(fd >= 0, "stress socket");
                const auto before = f.server.thread(tid).client_count();
                io.admit_retained_fd<true>(fd, UrKind::Accept);
                if (f.server.thread(tid).client_count() == before) ++remote[tid];
                io.flush_handoffs();
                io.collect_retire_work<true, true>(true);
            }
            producers_done.fetch_add(1, std::memory_order_release);
            const uint64_t deadline = now_ns() + 30ull * 1000000000;
            for (;;) {
                io.flush_handoffs();
                io.collect_retire_work<true, true>(true);
                const bool finished = producers_done.load(std::memory_order_acquire) == 8;
                uint64_t pending = 0;
                for (unsigned target = 0; target < 8; ++target)
                    pending += f.server.accept_inflight(target);
                if (finished && !pending) break;
                require(now_ns() < deadline, "stress landing drain is bounded");
                std::this_thread::yield();
            }
        });
        for (auto& worker : workers) worker.join();
        unsigned moved = 0;
        uint64_t owned = 0;
        for (unsigned tid = 0; tid < 8; ++tid) {
            moved += remote[tid];
            owned += f.server.thread(tid).client_count();
            require(f.server.thread(tid).clients().size() == f.server.thread(tid).client_count(),
                    "stress owner vector/count agreement");
        }
        require(moved > 0, "concurrent remote handoffs actually exercised");
        require(f.server.live_clients() == 2048 && owned == 2048 + 4 * 64,
                "concurrent admission/landing conserves every client");
        f.zeros();
        std::printf("PASS acceptbalance multithreaded chooser/landing clients=2048 remote=%u\n",
                    moved);
    }
};
}
int main() {
    require(tomo::command_registry_init(false), "command registry");
    tomo::CoreConcurrencyTest::chooser();
    tomo::CoreConcurrencyTest::publication();
    for (bool busy : {false, true}) {
        tomo::CoreConcurrencyTest::receiver(busy, false, false);
        tomo::CoreConcurrencyTest::receiver(busy, true, false);
        tomo::CoreConcurrencyTest::receiver(busy, false, true);
    }
    tomo::CoreConcurrencyTest::shutdown();
    tomo::CoreConcurrencyTest::full_channel();
    tomo::CoreConcurrencyTest::tls_landing();
    tomo::CoreConcurrencyTest::off_and_config();
    std::puts("PASS acceptbalance serverless");
    return 0;
}
