// Serverless. Each fault runs in its own process so an old throwing chunk
// allocator or an unchecked allocation cannot mask another observation.
#include "src/core/io_loop.h"
#include <cstdio>
#include <sys/wait.h>
#include "v13_buffers_narrow.inc"

namespace {
using namespace tomo;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}
enum class Fault { None, Narrow, Input, Grow, Chunk, Reply, Segment, Payload };
Fault fault;
unsigned hits;
const void* watched;
unsigned frees;
bool fail(Fault which) {
    if (fault != which) return false;
    ++hits;
    return true;
}
void control() {
    check(hits > 0, "allocation site was reached");
    fault = Fault::None;
    Client peer(-1);
    check(peer.rbuf() && peer.rob().acquire(), "independent client makes progress");
}
}  // namespace

extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t n) {
    if (fault == Fault::Narrow) check(n != 0, "metadata byte count wrapped to zero");
    if ((n == kRbufInitial && fail(Fault::Input)) || fail(Fault::Reply) ||
        fail(Fault::Segment) || fail(Fault::Payload))
        return nullptr;
    return __real_malloc(n);
}
extern "C" void* __real_realloc(void*, size_t);
extern "C" void* __wrap_realloc(void* p, size_t n) {
    if (fail(Fault::Grow)) return nullptr;
    return __real_realloc(p, n);
}
extern "C" void __real_sdallocx(void*, size_t, int);
extern "C" void __wrap_sdallocx(void* p, size_t n, int flags) {
    if (p == watched) ++frees;
    __real_sdallocx(p, n, flags);
}
extern "C" void* __real__ZnamSt11align_val_t(size_t, std::align_val_t);
extern "C" void* __wrap__ZnamSt11align_val_t(size_t n, std::align_val_t a) {
    if (fail(Fault::Chunk)) throw std::bad_alloc();
    return __real__ZnamSt11align_val_t(n, a);
}
extern "C" void* __real__ZnamSt11align_val_tRKSt9nothrow_t(size_t, std::align_val_t,
                                                           const std::nothrow_t&);
extern "C" void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(size_t n, std::align_val_t a,
                                                           const std::nothrow_t& tag) {
    if (fail(Fault::Chunk)) return nullptr;
    return __real__ZnamSt11align_val_tRKSt9nothrow_t(n, a, tag);
}

namespace tomo {
struct CoreConcurrencyTest {
    static void join_or_accept(bool accept, bool registered = true) {
        Config cfg;
        cfg.databases = 1;
        cfg.shards = 16;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.key_lb = cfg.client_lb = 0;
        auto server = std::make_unique<Server>();
        check(server->prepare_boot(cfg) && server->init(cfg), "fused fixture");
        command_bind_server(server.get());
        auto loop = std::make_unique<IoLoop>();
        loop->srv_ = server.get();
        loop->self_ = &server->thread(server->placement().ifid_threads().front());
        loop->epoll_ = loop->initialized_ = true;
        int fd[2];
        check(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd), "socketpair");
        if (accept) {
            if (registered) check(loop->ep_.init(), "working epoll set");
            fault = Fault::Input;
            loop->admit_fd<true, true>(fd[0], UrKind::UnixAccept);
            check(!server->live_clients() && loop->self_->clients().empty() &&
                      loop->self_->sig().accept_err == 1,
                  "receive allocation failed before attach and cancelled the slot");
            control();
        } else {
            auto* client = new Client(fd[0]);
            client->set_ifid_thread(loop->self_->id());
            loop->self_->add_client(client);
            server->client_accepted();
            auto& rob = client->rob();
            Op* op = rob.acquire();
            std::string big(8193, 'v');
            check(op && op->push_arg({"SET", 3}) && op->push_arg({"key", 3}) &&
                      op->push_arg({big.data(), static_cast<uint32_t>(big.size())}),
                  "SET frame");
            op->spec = command_lookup(op->arg(0));
            l4prebuild_prepare_set(*op, 0, 1);
            watched = op->zc_ptr;
            check(watched && !op->has_scatter_state() && !op->has_notify_state() &&
                      !op->has_multi_state() && !op->has_blocking_state(),
                  "prebuilt SET tag is exclusive");
            op->state.store(OpState::Issued);
            rob.publish();
            // The same client is also held by the active list. Join must deduplicate it.
            loop->mark_active(client);
            loop->shutdown_clients_after_join();
            check(frees == 1 && !server->live_clients(), "joined discard exactly once");
            Op scatter;
            scatter.zc_shard = Op::kScatterReplyMarker;
            scatter.zc_ptr = big.data();
            l4prebuild_discard_set(scatter);
            check(scatter.has_scatter_state(), "completed scatter survives prebuild discard");
        }
        check(fcntl(fd[0], F_GETFD) == -1 && errno == EBADF, "accepted fd released");
        close(fd[1]);
    }
};
}  // namespace tomo

namespace {
void narrow() {
    NarrowQueue<1> q;
    constexpr unsigned edge = (UINT8_MAX + 1) / 2;
    for (unsigned i = 0; i < edge; ++i) q.append_borrow("p", 1, i);
    fault = Fault::Narrow;
    q.append_static("x", 1);
    check(q.size() == edge && q.byte_size() == edge, "overflow refused with prefix intact");
    unsigned next = 0;
    q.release_all([&](int32_t shard, const char*) { check(shard == int(next++), "loan order"); });
    check(next == edge, "loans released once");
}
void grow() {
    Client c(-1);
    auto* p = c.rbuf();
    std::memset(p, '*', c.rcap());
    c.commit_read(c.rcap());
    size_t offered = 1;
    fault = Fault::Grow;
    check(!c.read_space(1, offered, false) && !hits && !offered, "pinned storage untouched");
    check(!c.read_space(1, offered, true) && !offered && c.rbuf() == p &&
              c.rlen() == c.rcap() && p[c.rlen() - 1] == '*',
          "failed grow preserves old bytes");
    control();
    check(c.read_space(1, offered, true) && offered, "growth after relief");
}
void chunk(bool local) {
    Rob<64> rob;
    fault = Fault::Chunk;
    auto* op = local ? rob.acquire_read_local() : rob.acquire();
    check(!op && rob.quiesced(), "no published chunk after OOM");
    control();
}
void reply() {
    SmallBuf<8> buf;
    buf.append("prefix");
    fault = Fault::Reply;
    buf.append("suffix");
    check(buf.size() == 6 && !std::memcmp(buf.data(), "prefix", 6), "no partial append");
    control();
}
void segments(bool payload) {
    SegmentQueue<1> q;
    q.append_borrow("p", 1, 1);
    if (payload) {
        fault = Fault::Payload;
        q.append_buf("x", 1);
    } else {
        fault = Fault::Segment;
        q.append_static("x", 1);
    }
    check(q.size() == 1 && q.byte_size() == 1, "old loan preserved on failed append");
    unsigned released = 0;
    q.release_all([&](int, const char*) { ++released; });
    check(released == 1, "exactly one release");
    control();
}
}  // namespace

int main(int argc, char** argv) {
    check(command_registry_init(false), "command registry");
    struct Case { const char* name; void (*run)(); };
    const Case cases[] = {
        {"M.M14", [] { CoreConcurrencyTest::join_or_accept(false); }},
        {"B.B33", narrow},
        {"E.N08/registration-control", [] { CoreConcurrencyTest::join_or_accept(true, false); }},
        {"E.N08/accept", [] { CoreConcurrencyTest::join_or_accept(true); }},
        {"E.N08/grow", grow},
        {"E.N08/ROB", [] { chunk(false); }},
        {"E.N08/RL", [] { chunk(true); }},
        {"M.M01/reply", reply},
        {"M.M01/metadata", [] { segments(false); }},
        {"M.M01/payload", [] { segments(true); }},
    };
    unsigned failed = 0, ran = 0;
    for (auto test : cases) {
        if (argc > 1 && std::strcmp(test.name, argv[1])) continue;
        ++ran;
        const pid_t pid = fork();
        check(pid >= 0, "fork");
        if (!pid) {
            test.run();
            _exit(0);
        }
        int status;
        check(waitpid(pid, &status, 0) == pid, "waitpid");
        failed += status != 0;
        std::fprintf(stderr, "%s %s status=%d\n", status ? "FAIL" : "PASS", test.name, status);
    }
    return !ran || failed != 0;
}
