// Serverless fault tests at the parser, receive and writeback boundaries.
// Only the provided-buffer registration syscall is stubbed.
#include "src/core/io_loop.h"
#include <sys/wait.h>

namespace {
using namespace tomo;
enum class Fault { None, Grow, Chunk, Copy, Park };
Fault fault;
unsigned hits, skip, frees;
const void* watched;
bool refuse(Fault site) {
    if (fault != site) return false;
    if (skip) {
        --skip;
        return false;
    }
    ++hits;
    if (site == Fault::Park) fault = Fault::None;
    return true;
}
void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}
}  // namespace

extern "C" int __wrap_io_uring_register_buf_ring(io_uring*, io_uring_buf_reg*, unsigned) noexcept {
    return 0;
}
extern "C" void __real_sdallocx(void*, size_t, int);
extern "C" void __wrap_sdallocx(void* p, size_t n, int flags) {
    if (p == watched) ++frees;
    __real_sdallocx(p, n, flags);
}
extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t n) {
    return refuse(Fault::Copy) ? nullptr : __real_malloc(n);
}
extern "C" void* __real_realloc(void*, size_t);
extern "C" void* __wrap_realloc(void* p, size_t n) {
    return refuse(Fault::Grow) ? nullptr : __real_realloc(p, n);
}
extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t n) {
    if (refuse(Fault::Park)) throw std::bad_alloc();
    return __real__Znwm(n);
}
extern "C" void* __real__ZnamSt11align_val_t(size_t, std::align_val_t);
extern "C" void* __wrap__ZnamSt11align_val_t(size_t n, std::align_val_t a) {
    if (refuse(Fault::Chunk)) throw std::bad_alloc();
    return __real__ZnamSt11align_val_t(n, a);
}
extern "C" void* __real__ZnamSt11align_val_tRKSt9nothrow_t(size_t, std::align_val_t,
                                                          const std::nothrow_t&);
extern "C" void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(size_t n, std::align_val_t a,
                                                          const std::nothrow_t& tag) {
    return refuse(Fault::Chunk) ? nullptr : __real__ZnamSt11align_val_tRKSt9nothrow_t(n, a, tag);
}

namespace tomo {
struct CoreConcurrencyTest {
    enum class Path { Normal, Reorder, Single, Multi, Held, Detached, Park, Join, JoinR7 };

    static void joined(IoLoop& io, Client* c, uint32_t owner, bool reorder) {
        auto& remote = io.srv_->thread(owner);
        require(owner != io.self_->id() && io.self_->init_task_inbox_local_fused() &&
                    remote.init_task_inbox_local_fused(), "remote owner");
        const std::string value(8193, 'v');
        const std::string wire = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$" +
                                 std::to_string(value.size()) + "\r\n" + value + "\r\n";
        size_t avail;
        auto* dest = c->read_space(wire.size(), avail, true);
        require(dest && avail >= wire.size(), "whole SET fits");
        std::memcpy(dest, wire.data(), wire.size());
        c->commit_read(wire.size());
        io.epoll_ = io.initialized_ = true;
        if (reorder) io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(c);
        else io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(c);
        require(c->rob().in_flight() == 1 && c->rpos() == wire.size(), "SET published");
        unsigned tasks = 0;
        remote.drain_tasks_unmasked([&](const Task& t) {
            require(t.client == c && t.op_id == 0, "unexecuted SET task");
            ++tasks;
        });
        Op& op = c->rob().at(0);
        watched = op.zc_ptr;
        require(tasks == 1 && watched && !op.has_scatter_state() && !op.has_notify_state() &&
                    !op.has_blocking_state() && !op.has_multi_state(), "exclusive remote SET");

        // Real scatter allocation behind the unfinished head. Neither the prebuild cleanup
        // nor the completed-prefix drain is entitled to consume its arena.
        auto* scan = c->rob().acquire();
        require(scan && scan->push_arg(Slice("KEYS")) && scan->push_arg(Slice("*")), "KEYS argv");
        scan->spec = command_lookup(scan->arg(0));
        ScatterDispatch dispatch;
        require(xshard_prepare(*io.srv_, *scan, io.scatter_pool_, io.self_->id(), c->id(),
                               dispatch, false) == ScatterPrepare::Ready, "real KEYS scatter");
        scan->attach_scatter_state(dispatch.state);
        scan->zc_shard = Op::kScatterReplyMarker;
        l4prebuild_discard_set(*scan);
        require(scan->scatter_state() == dispatch.state && !frees, "completed scatter preserved");
        scan->state.store(OpState::Done);
        c->rob().publish();
        io.shutdown_clients_after_join();
        require(frees == 1 && !io.srv_->live_clients(), "joined SET discarded once");
    }
    static void input(Path path) {
        Config cfg;
        cfg.databases = 1;
        cfg.shards = 16;
        cfg.read_local = 0;
        cfg.reorder = path == Path::Reorder || path == Path::JoinR7;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.key_lb = cfg.client_lb = 0;
        auto srv = std::make_unique<Server>();
        require(srv->prepare_boot(cfg) && srv->init(cfg), "fixture init");
        command_bind_server(srv.get());
        auto loop = std::make_unique<IoLoop>();
        auto& io = *loop;
        io.srv_ = srv.get();
        io.self_ = &srv->thread(srv->placement().ifid_threads().front());
        const auto owner = srv->worker_of_shard(srv->router().shard_of(FlatStore::hash_key(Slice("key"))));
        if (owner == io.self_->id()) io.self_ = &srv->thread(srv->placement().ifid_threads().back());
        const auto tid = io.self_->id();
        int fd[2];
        require(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd), "socket pair");
        auto* c = new Client(fd[0]);
        c->set_authenticated(true);
        c->set_ifid_thread(tid);
        c->set_wb_slot(io.self_->assign_wb_slot(c));
        io.self_->add_client(c);
        srv->client_accepted();
        if (path == Path::Join || path == Path::JoinR7) {
            joined(io, c, owner, path == Path::JoinR7);
            require(fcntl(fd[0], F_GETFD) < 0, "joined fd closed");
            close(fd[1]);
            return;
        }
        std::memset(c->rbuf(), '*', c->rcap());
        c->commit_read(c->rcap());
        if (path == Path::Single || path == Path::Multi) c->note_partial(c->rlen());
        RecvMultishotCounters stats;
        auto& pass = pass_request_states[tid];
        if (path == Path::Normal || path == Path::Reorder) {
            fault = Fault::Chunk;
            if (path == Path::Normal)
                io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(c);
            else
                io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(c);
        } else if (path == Path::Single) {
            fault = Fault::Grow;
            io.arm_recv<false>(c);
        } else {
            io.msr_on_ = true;
            io.msr_stats_ = &stats;
            auto& buffers = io.msr_ring_;
            require(!buffers.setup(io.ring_.raw(), 2, ::getpagesize()), "provided buffers");
            if (path == Path::Park || path == Path::Detached) pass = std::make_unique<PassRequests>();
            c->msr_set(Client::kMsrEligible | Client::kMsrArmed);
            c->set_recv_armed(true);
            if (path != Path::Multi) {
                Op* op = c->rob().acquire();
                require(op, "pin slot");
                op->state.store(OpState::Issued);
                c->rob().publish();
                if (path == Path::Park) fault = Fault::Park;
                // The read buffer takes in all that arrives. What waits in line is only what the
                // query limit refuses. Here it is put there directly, by a request that has ended.
                io.msr_ended(c, 1);
                buffers.take(0);
                io.msr_park(c, 0, 0, 1);
                io.msr_release(c, 0);
                if (c->receive_failed()) io.force_close_client(c);
                if (path != Path::Park)
                    require(c->msr_held() && io.msr_held_ == 1 &&
                                (pass ? pass->owned_bytes == 1 : buffers.pinned() == 1),
                            "held input witnessed");
                op->state.store(OpState::Done);
                c->rob().drain([](Op&) {});
                if (path != Path::Park) {
                    c->note_partial(c->rlen());
                    fault = Fault::Grow;
                    io.msr_deliver_visit(c);
                } else if (c->closing()) io.close_client(c);
            } else {
                fault = Fault::Grow;
                require(!io.msr_complete(c, 1, IORING_CQE_F_BUFFER), "no parse on OOM");
            }
            require(!c->msr_held() && !io.msr_held_ && !buffers.pinned() &&
                        (!pass || (pass->held.empty() && pass->parked.empty() && !pass->owned_bytes)),
                    "all parked bytes and pins returned");
        }
        require(hits == 1 && c->closing() && c->dead() && c->rob().quiesced() &&
                    !srv->live_clients() && !c->recv_armed() && fcntl(fd[0], F_GETFD) < 0,
                "failure settles once through the close fence");
        fault = Fault::None;
        io.reap_dead();
        io.reap_dead();
        close(fd[1]);
    }
};
}  // namespace tomo

namespace {
enum class Output { Spill, Fill, Code, Loan, Suppressed, Tls, Commit, Pin };
void output(Output path) {
    WbEngine wb;
    Ring ring;
    LoopSignals sig;
    uint32_t now = 0;
    std::atomic<uint8_t> limits{0};
    unsigned released = 0;
    int pair[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "output pair");
    Client c(pair[0]);
    wb.bind(&ring, &released, [](void* p, int32_t shard, const char* bytes) {
        require(shard == 1 && *bytes == 'v', "original loan");
        ++*static_cast<unsigned*>(p);
    }, nullptr, [](void*, Client&, Op&) {}, &limits, nullptr,
    [](void*, Client& client) { client.mark_closing(); return true; }, &now, &sig);
    auto* op = c.rob().acquire<true>();
    require(op, "reply slot");
    std::string big(kWbufInline + 1, 'a');
    bool loan = false;
    if (path == Output::Commit) {
        Shard shard;
        require(op->push_arg(Slice("SET")) && op->push_arg(Slice("key")) &&
                    op->push_arg(Slice("new")) && op->push_arg(Slice("GET")), "SET GET argv");
        op->spec = command_lookup(op->arg(0));
        op->hash = FlatStore::hash_key(op->key());
        auto* old = kvobj_new_string(op->key(), Slice(big));
        require(old && shard.store().insert(op->hash, old) == FlatStore::InsertResult::Inserted,
                "old value");
        fault = Fault::Copy;
        op->spec->handler(shard, *op);
        auto* installed = shard.store().find_resident(op->hash, op->key());
        require(hits && installed && installed->str_value() == Slice("new"), "commit preserved");
    } else if (path == Output::Pin) {
        loan = true;
        require(c.append_borrow_segment("v", 1, 1), "older loan");
        c.set_send_inflight(true);
        for (unsigned i = 0; i < 7; ++i) c.append_static_segment("s", 1);
        op->sink().append("+OK\r\n");
    } else if (path == Output::Spill) {
        op->arm_direct(c.fill_buf().data(), c.fill_buf().cap());
        op->sink().append("*1\r\n");
        fault = Fault::Copy;
        reply_bulk(op->sink(), Slice(big));
    } else if (path == Output::Fill) {
        reply_bulk(op->sink(), Slice(big));
    } else if (path == Output::Code) {
        c.append_fill(big.data(), kWbufInline);
        reply_ok(op->sink());
    } else {
        loan = true;
        for (unsigned i = 0; i < 7; ++i) c.append_static_segment("s", 1);
        op->sink().append("$1\r\n");
        op->zc_ptr = "v";
        op->zc_len = op->zc_shard = 1;
        skip = 1;  // header fits the last inline slot, fail the next allocation
    }
    op->state.store(OpState::Done);
    c.rob().publish();
    fault = Fault::Copy;
    bool submit = true;
    if (path == Output::Suppressed) wb.prepare_suppressing(c, submit, false);
    else if (path == Output::Tls) wb.prepare_ktls<true, true>(c, submit);
    else wb.prepare<true, true>(c, submit);
    require(hits && !submit && c.closing() && c.rob().quiesced(), "terminal retirement");
    wb.pump<true>(c);
    char byte;
    require(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN, "no partial wire");
    wb.teardown(c);
    if (path == Output::Pin) {
        require(c.has_pending_segments() && !released, "outstanding send still pins loan");
        c.set_send_inflight(false);
        wb.teardown(c);
    }
    require(released == unsigned(loan), "each loan returned once");
    Client peer(pair[0]);
    Op* ok = peer.rob().acquire<true>();
    require(ok, "peer slot");
    reply_ok(ok->sink());
    ok->state.store(OpState::Done);
    peer.rob().publish();
    wb.serve<true, false, true>(peer);
    char pong[5];
    require(recv(pair[1], pong, sizeof(pong), MSG_DONTWAIT) == 5 &&
                !std::memcmp(pong, "+OK\r\n", 5), "other sink progresses during failure");
    close(pair[0]);
    close(pair[1]);
}

void split() {
    SegmentQueue<4, 2> q;
    q.append_static("p", 1);
    skip = 1;
    fault = Fault::Copy;
    q.append_buf("abc", 3, "def", 3);
    require(hits && q.size() == 1 && q.byte_size() == 1, "multi-piece append rolls back");
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    using Test = CoreConcurrencyTest;
    struct Case { const char* name; void (*test)(); };
#define INPUT(name) {#name, [] { Test::input(Test::Path::name); }}
#define OUTPUT(name) {#name, [] { output(Output::name); }}
    const Case cases[] = {INPUT(Normal), INPUT(Reorder), INPUT(Single), INPUT(Multi), INPUT(Held),
                          INPUT(Detached), INPUT(Park), OUTPUT(Spill), OUTPUT(Fill), OUTPUT(Code),
                          OUTPUT(Loan), OUTPUT(Suppressed), OUTPUT(Tls), OUTPUT(Commit), OUTPUT(Pin), INPUT(Join), INPUT(JoinR7), {"split", split}};
    int errors = 0;
    for (auto [name, test] : cases) {
        auto pid = fork();
        require(pid >= 0, "fork");
        if (!pid) { test(); _exit(0); }
        int status;
        require(waitpid(pid, &status, 0) == pid, "waitpid");
        std::fprintf(stderr, "%s %s status=%d\n", status ? "FAIL" : "PASS", name, status);
        errors += status != 0;
    }
    return errors != 0;
}
