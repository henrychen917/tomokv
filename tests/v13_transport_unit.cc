// One socket edge or completion at a time. Reuse the hand-driven server fixture and
// the in-memory TLS peer. Only the provided-ring registration and fault sites are stubbed.
#include "v13_b6_fixture.inc"

namespace {
using tomo::CoreConcurrencyTest;
void check(bool ok, const char* what) { CoreConcurrencyTest::require(ok, what); }

int socket_fd = -1;
unsigned attempts;
enum class Fault { None, Interrupt, ShortInterrupt, Zero, Block } fault;
io_uring_buf_ring* provided;
io_uring* refuse_once;

extern "C" int __real_io_uring_submit(io_uring*);
extern "C" int __wrap_io_uring_submit(io_uring* ring) {
    if (ring != refuse_once) return __real_io_uring_submit(ring);
    refuse_once = nullptr;
    return -EAGAIN;
}

ssize_t inject() {
    ++attempts;
    if (fault == Fault::Zero) return 0;
    if (fault == Fault::Block) { errno = EAGAIN; return -1; }
    if (fault == Fault::ShortInterrupt && attempts == 1) return 1;
    if (fault == Fault::Interrupt || fault == Fault::ShortInterrupt) {
        fault = Fault::None;
        errno = EINTR;
        return -1;
    }
    return 2;  // no fault
}

extern "C" int __wrap_io_uring_register_buf_ring(io_uring*, io_uring_buf_reg* reg, unsigned) noexcept {
    provided = reinterpret_cast<io_uring_buf_ring*>(reg->ring_addr);
    return 0;
}
extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int fd, void* p, size_t n, int flags) {
    if (fd == socket_fd && inject() < 0) return -1;
    return __real_recv(fd, p, n, flags);
}
extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* p, size_t n, int flags) {
    if (fd == socket_fd) {
        check(n, "positive send offer");
        auto action = inject();
        if (action <= 0) return action;
        if (action == 1) n = 1;
    }
    return __real_send(fd, p, n, flags);
}
extern "C" ssize_t __real_sendmsg(int, const msghdr*, int);
extern "C" ssize_t __wrap_sendmsg(int fd, const msghdr* m, int flags) {
    if (fd == socket_fd) {
        check(m->msg_iovlen && m->msg_iov->iov_len, "nonempty vector");
        auto action = inject();
        if (action <= 0) return action;
        if (action == 1) return __real_send(fd, m->msg_iov->iov_base, 1, flags);
    }
    return __real_sendmsg(fd, m, flags);
}

// A consumed SQE is no longer in the SQ, even when MORE keeps its request alive.
struct Queue {
    io_uring_sqe entries[8]{};
    unsigned head{};
    void bind(tomo::Ring& ring) {
        auto& q = ring.raw()->sq;
        q.sqes = entries;
        q.khead = &head;
        q.ring_entries = std::size(entries);
        q.ring_mask = q.ring_entries - 1;
    }
    io_uring_sqe take(tomo::Ring& ring, tomo::UrKind kind, tomo::Client& c) {
        check(ring.sq_ready() == 1, "one SQE");
        auto s = entries[head++ & ring.raw()->sq.ring_mask];
        check(kind == tomo::UrKind::MigrateCancel ? tomo::ur_kind(s.user_data) == kind :
              s.user_data == tomo::ur_tag(kind, &c), "request tag");
        return s;
    }
};
constexpr std::string_view frame = "*2\r\n$4\r\nPING\r\n$4\r\npong\r\n";
constexpr auto prefix = frame.substr(0, frame.size() - 1);
constexpr auto suffix = frame.substr(prefix.size());
constexpr std::string_view reply = "$4\r\npong\r\n";
}

namespace tomo {
struct LbPlannerTest {
    CoreConcurrencyTest::Fixture<true> f{true, 8, 16, kSingleDatabase ? 1u : 16u};
    IoLoop& io = f.io;
    IoLoop target;
    WbEngine& wb = io.wb_;
    int fd[2];
    Queue source, destination;
    RecvMultishotCounters stats;
    Client c;
    unsigned releases{};
    std::unique_ptr<SSL, decltype(&SSL_free)> peer{nullptr, SSL_free};
    bool shadow{};

    int pair() {
        check(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd), "socketpair");
        return socket_fd = fd[0];
    }
    LbPlannerTest() : c(pair()) {
        f.client(c);
        c.set_authenticated(true);
        io.self_->add_client(&c);
        f.server.client_accepted();
        command_client_connected(&c, "unit", "unit", false, 1);
        io.climon_track_client(&c);
        io.fused_executor_ = &f.loops[f.io_id];
        target.self_ = &f.server.thread(f.destination);
        target.srv_ = &f.server;
        target.fused_executor_ = &f.loops[f.destination];
        source.bind(io.ring_);
        destination.bind(target.ring_);
        io.cached_now_s_ = 100;
        wb.bind(&io.ring_, this, [](void* p, int32_t shard, const char* data) {
            check(shard == 3 && data == reply.data(), "original loan");
            ++static_cast<LbPlannerTest*>(p)->releases;
        }, nullptr, [](void*, Client&, Op&) {}, f.server.client_obuf_armed_ptr(),
        nullptr, [](void*, Client&) { return false; }, &io.cached_now_s_, &io.self_->sig());
    }
    ~LbPlannerTest() {
        command_client_disconnected(&c);
        io.self_->clients().clear();
        target.self_->clients().clear();
        if (!c.dead()) ::close(fd[0]);
        ::close(fd[1]);
    }

    void edge(uint32_t events) {
        check(io.ep_.init() && io.ep_.add(fd[0], events | EPOLLET, ur_tag(UrKind::Recv, &c)),
              "ET registration");
        check(io.ep_.wait(0) == 1 && (io.ep_.event(0).events & events), "one readiness edge");
    }
    void answered() {
        auto replies = c.rob().drain([](Op& op) {
            op_materialise_code(op);
            check(std::string_view(op.reply.data(), op.reply.size()) == reply, "exact PING reply");
        });
        check(replies == 1 && !c.multibulk_pending() && c.rpos() == c.rlen(), "one command");
    }
    void pending() {
        check(c.multibulk_pending() && c.multibulk_frontier().completed == 1 &&
              c.rob().quiesced(), "split after first argument");
    }
    void park() {
        check(c.in_active() && c.recv_armed(), "quiet armed client");
        c.set_in_active(false);
        io.active_.erase(&c);
    }
    void complete(IoLoop& owner, UrKind kind, int res, unsigned flags = 0) {
        io_uring_cqe e{};
        e.user_data = ur_tag(kind, &c);
        e.res = res;
        e.flags = flags;
        if (shadow) owner.r7_on_cqe<true, false, true>(&e);
        else owner.on_cqe<true, false, true>(&e);
        if (res > 0) active(owner);
    }
    void active(IoLoop& owner) {
        if (c.in_active() && c.has_input() && !c.closing()) {
            if (shadow) owner.r7_parse_and_dispatch<true, kGenthreadIfidBatchOps>(&c);
            else owner.parse_and_dispatch<true, kGenthreadIfidBatchOps>(&c);
        }
    }
    void plain(Queue& q, IoLoop& owner, std::string_view data) {
        auto s = q.take(owner.ring_, UrKind::Recv, c);
        check(s.addr && s.len >= data.size(), "recv offer");
        std::memcpy(reinterpret_cast<void*>(s.addr), data.data(), data.size());
        complete(owner, UrKind::Recv, data.size());
    }
    void multi(unsigned bid, int result, bool more) {
        unsigned tail = provided->tail;
        complete(io, UrKind::RecvMulti, result, IORING_CQE_F_BUFFER |
                 (bid << IORING_CQE_BUFFER_SHIFT) | (more ? IORING_CQE_F_MORE : 0));
        io.msr_publish();
        check(provided->tail == tail + 1 && !io.msr_ring_.pinned() && !c.msr_held(),
              "one selected buffer returned");
    }

    void adaptive(unsigned size, bool scarce) {
        io.msr_on_ = true;
        io.msr_stats_ = &stats;
        auto& pool = io.msr_ring_;
        check(!recv_ring_controls[f.io_id] && !pool.setup(io.ring_.raw(), 4, ::getpagesize()) &&
              size <= pool.size(), "adaptive pool");
        c.msr_set(Client::kMsrEligible);
        io.arm_recv<false>(&c);
        source.take(io.ring_, UrKind::RecvMulti, c);
        // The final LF wins the race with cancellation. The large inline
        // request and each later direct receive must be parsed exactly once.
        std::string data = "PING";
        data.resize(size - std::string_view("pong\r").size(), ' ');
        data += "pong\r";
        std::memcpy(pool.data(0), data.data(), size);
        multi(0, size, true);
        check(c.msr_armed() && !c.msr_single() && !stats.cancels,
              "data size alone cannot cancel multishot");
        io.arm_recv<false>(&c);
        check(!io.ring_.sq_ready() && c.recv_armed(), "no overlapping direct request");
        *pool.data(1) = '\n';
        multi(1, 1, false);
        answered();
        io.arm_recv<false>(&c);
        source.take(io.ring_, UrKind::RecvMulti, c);
        complete(io, UrKind::RecvMulti, -ENOBUFS);
        check(c.msr_single() && c.msr_streak() == kRecvBridgeArmed, "shortage arms direct bridge");
        if (scarce) {
            std::vector<uint32_t> held;
            for (unsigned bid = 0; bid < pool.count(); ++bid)
                held.push_back(pool.slice_new(bid, pool.take(bid), 1));
            check(pool.pinned() == pool.count(), "all buffers pinned");
            io.arm_recv<false>(&c);
            plain(source, io, frame);
            answered();
            check(c.msr_single() && !stats.to_multishot, "direct while supply held");
            for (auto slice : held)
                check(pool.release_if_idle(pool.slice_free(slice)), "return shared buffer");
            io.msr_publish();
        }
        if (!scarce) {
            io.arm_recv<false>(&c);
            plain(source, io, frame);
            answered();
        }
        check(c.msr_streak() == kRecvBridgeDone, "direct receive finished bridge");
        io.arm_recv<false>(&c);
        source.take(io.ring_, UrKind::RecvMulti, c);
        std::memcpy(pool.data(2), frame.data(), frame.size());
        multi(2, frame.size(), false);
        answered();
        check(stats.arms == 3 && stats.ends == 3 && !c.msr_single() && !c.msr_streak() &&
              !pool.pinned() && !c.recv_armed(), "one balanced switch back");
    }
    void receive(bool msr, bool move, int error) {
        auto kind = msr ? UrKind::RecvMulti : UrKind::Recv;
        if (msr) {
            io.msr_on_ = true;
            io.msr_stats_ = &stats;
            check(!io.msr_ring_.setup(io.ring_.raw(), 4, ::getpagesize()), "pool");
            recv_ring_controls[f.io_id] = std::make_unique<RecvRingControl>();
            // A stable population, with no pending shrink on return.
            recv_ring_controls[f.io_id]->goal = io.msr_ring_.count();
            recv_ring_controls[f.io_id]->size.store(io.msr_ring_.count());
            c.msr_set(Client::kMsrEligible);
        }
        io.arm_recv<false>(&c);
        if (msr) {
            source.take(io.ring_, kind, c);
            std::memcpy(io.msr_ring_.data(0), prefix.data(), prefix.size());
            multi(0, prefix.size(), true);
            multi(1, -error, true);
            io.arm_recv<false>(&c);
            check(c.recv_armed() && c.msr_armed() && !io.ring_.sq_ready() &&
                  !stats.ends && !c.closing(), "MORE retains request");
        } else {
            plain(source, io, prefix);
            io.arm_recv<false>(&c);
            auto s = source.take(io.ring_, kind, c);
            check(s.addr == reinterpret_cast<uintptr_t>(c.rbuf() + c.rlen()), "saved offset");
        }
        pending();
        park();
        if (move) {
            std::string why;
            check(target.prepare_client_transfer_capacity(1), "destination capacity");
            check(io.request_client_transfer(&c, f.destination, why), "move armed");
            auto cancel = source.take(io.ring_, UrKind::MigrateCancel, c);
            check(cancel.user_data == io.find_client_migration(&c)->cancel_token, "cancel generation");
            io_uring_cqe ack{};
            ack.user_data = cancel.user_data;
            ack.res = -ENOENT;
            if (shadow) io.r7_on_cqe<true, false, true>(&ack);
            else io.on_cqe<true, false, true>(&ack);
            check(c.recv_armed() && io.find_client_migration(&c), "cancel ack is not the fence");
        }
        c.set_last_interaction_s(7);
        if (msr) multi(2, -error, false);
        else complete(io, kind, -error);
        check(!c.dead() && !c.closing() && !c.recv_armed() && c.last_interaction_s() == 7,
              "terminal transient releases only receive pin");
        pending();
        if (msr) check(!c.msr_armed() && stats.ends == 1 &&
                       !recv_ring_controls[f.io_id]->requests[0], "terminal MSR accounting");
        if (move) {
            check(c.ifid_thread() == f.destination && !io.ring_.sq_ready() &&
                  target.drain_client_transfers<false>(true) == 1, "one destination adoption");
            plain(destination, target, suffix);
        } else {
            check(c.in_active(), "issuer owes retry");
            io.arm_recv<false>(&c);
            io.arm_recv<false>(&c);
            if (msr) {
                source.take(io.ring_, kind, c);
                *io.msr_ring_.data(3) = suffix.front();
                multi(3, suffix.size(), false);
                check(stats.arms == 2 && stats.ends == 2 && stats.completions == 4 &&
                      !recv_ring_controls[f.io_id]->requests[0], "balanced pool and requests");
            } else plain(source, io, suffix);
        }
        answered();
        recv_ring_controls[f.io_id].reset();
    }

    TlsConn& tls() {
        auto& t = *io.tls_slots_.emplace_back(std::make_unique<TlsConn>());
        c.set_tls_slot(0);
        peer.reset(NetcmdRegression::connect_tls(t));
        // Keep both SSL sessions and sequence numbers, replace only the test wire.
        SSL_set_bio(peer.get(), BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
        std::string error;
        check(t.install_memory_bio(error), "server BIO");
        t.state_ = TlsConn::State::MemoryUserspace;
        return t;
    }
    std::string encrypt(std::string_view bytes) {
        check(SSL_write(peer.get(), bytes.data(), bytes.size()) == int(bytes.size()), "peer write");
        auto* bio = SSL_get_wbio(peer.get());
        std::string wire(BIO_ctrl_pending(bio), 0);
        check(wire.size() > bytes.size() && BIO_read(bio, wire.data(), wire.size()) == int(wire.size()),
              "peer record");
        return wire;
    }
    void cipher(std::string_view bytes) {
        io.arm_tls_recv<false, true>(&c);
        auto s = source.take(io.ring_, UrKind::TlsRecv, c);
        check(s.addr && s.len >= bytes.size(), "BIO receive offer");
        std::memcpy(reinterpret_cast<void*>(s.addr), bytes.data(), bytes.size());
        complete(io, UrKind::TlsRecv, bytes.size());
    }
    void tls_receive(int error) {
        auto& t = tls();
        cipher(encrypt(prefix));
        pending();
        const auto last = encrypt(suffix);
        cipher(std::string_view(last).substr(0, last.size() - 1));
        check(t.wanted() == TlsOp::WantRead && !t.input_pending(), "partial TLS record");
        io.arm_tls_recv<false, true>(&c);
        auto s = source.take(io.ring_, UrKind::TlsRecv, c);
        check(t.reserved_input_ == reinterpret_cast<char*>(s.addr), "BIO reservation pinned");
        park();
        c.set_last_interaction_s(7);
        complete(io, UrKind::TlsRecv, -error);
        check(!c.closing() && !c.recv_armed() && !t.reserved_input_ && c.in_active() &&
              c.last_interaction_s() == 7, "retry releases only the BIO reservation");
        pending();
        cipher(std::string_view(last).substr(last.size() - 1));
        answered();
        check(!t.reserved_input_ && !t.input_pending(), "no BIO debt");
    }
    void socket_poll(int error) {
        auto& t = *io.tls_slots_.emplace_back(std::make_unique<TlsConn>());
        c.set_tls_slot(0);
        peer.reset(NetcmdRegression::connect_tls(t));
        check(SSL_write(peer.get(), prefix.data(), prefix.size()) == int(prefix.size()),
              "first TLS record");
        check(io.drive_tls<false, true>(&c), "socket TLS");
        active(io);
        pending();
        source.take(io.ring_, UrKind::TlsReadPoll, c);
        complete(io, UrKind::TlsReadPoll, -error);
        check(!c.closing() && c.recv_armed() && t.poll_armed(TlsOp::WantRead),
              "transient poll rearmed");
        source.take(io.ring_, UrKind::TlsReadPoll, c);
        check(SSL_write(peer.get(), suffix.data(), suffix.size()) == int(suffix.size()),
              "final TLS record");
        complete(io, UrKind::TlsReadPoll, POLLIN);
        answered();
    }
    void tls_edge() {
        auto& t = tls();
        auto data = encrypt(frame);
        check(::send(fd[1], data.data(), data.size(), 0) == int(data.size()), "queued record");
        edge(EPOLLIN);
        fault = Fault::Interrupt;
        if (shadow) io.r7_arm_tls_recv<true, true>(&c);
        else io.arm_tls_recv<true, true>(&c);
        check(attempts == 2 && !c.recv_armed() && !t.reserved_input_, "EINTR retries same BIO");
        active(io);
        answered();
    }

    void tls_slow_close() {
        auto& t = tls();
        io.arm_tls_recv<false, true>(&c);
        source.take(io.ring_, UrKind::TlsRecv, c);
        c.append_fill(reply.data(), reply.size());
        check(wb.pump_tls(c, t), "slow peer flight");
        auto first = source.take(io.ring_, UrKind::TlsSend, c);
        c.mark_closing();
        check(c.send_inflight() && c.recv_armed() && t.reserved_input_ &&
              t.output_pending() && first.len > 1, "independent BIO pins");
        complete(io, UrKind::TlsRecv, -ECANCELED);
        check(!t.reserved_input_ && !t.input_pending() && !c.recv_armed() &&
              c.send_inflight() && t.output_pending(), "cancel only ingress");
        auto* input = SSL_get_rbio(peer.get());
        check(BIO_write(input, reinterpret_cast<void*>(first.addr), 1) == 1, "one byte accepted");
        complete(io, UrKind::TlsSend, 1);
        if (!c.send_inflight()) wb.pump_tls(c, t);
        auto rest = source.take(io.ring_, UrKind::TlsSend, c);
        check(rest.addr == first.addr + 1 && rest.len == first.len - 1 &&
              BIO_write(input, reinterpret_cast<void*>(rest.addr), rest.len) == int(rest.len),
              "close drains original ciphertext suffix");
        complete(io, UrKind::TlsSend, rest.len);
        char bytes[TlsConn::kBioBytes];
        int n = SSL_read(peer.get(), bytes, sizeof(bytes));
        check(n == int(reply.size()) && std::string_view(bytes, n) == reply &&
              !t.output_pending() && !c.send_inflight() && !io.ring_.sq_ready(),
              "exact final record and no pins");
        io.close_client(&c);
        check(c.dead(), "orderly close after final send");
    }

    void database_wake() {
        Ring issuer;
        auto& map = f.server.databases();
        const int bell = map.wake_fd(f.io_id);
        check(bell >= 0 && issuer.init(8), "database wake issuer");
        refuse_once = issuer.raw();
        check(map.watch_wake(f.io_id, issuer), "transient enter leaves database poll owned");
        check(!refuse_once && issuer.sq_ready() == 1, "one retained poll");
        const uint64_t signal = 1;
        check(::write(bell, &signal, sizeof(signal)) == sizeof(signal), "ring database bell");
        issuer.submit_and_reap();
        check(!issuer.sq_ready() && issuer.for_each_cqe([](io_uring_cqe* e) {
            check(e->user_data == ur_tag(UrKind::DatabaseWake, nullptr) && (e->res & POLLIN),
                  "original poll tag");
        }) == 1, "single wake after retry");
    }

    void zero_close() {
        // A peer that always returns zero cannot cause a second kernel submit.
        // Retain the loan until both the send and the outstanding read leave.
        check(c.append_borrow_segment(reply.data(), reply.size(), 3), "held loan");
        c.set_recv_armed(true);
        c.set_last_interaction_s(7);
        check(wb.pump(c), "submit loan");
        source.take(io.ring_, UrKind::Send, c);
        complete(io, UrKind::Send, 0);
        check(c.transport_lost() && c.recv_armed() && !c.send_inflight() && !releases &&
              !io.ring_.sq_ready() && c.last_interaction_s() == 7, "zero waits only on receive");
        complete(io, UrKind::Recv, -EINTR);
        io.close_client(&c);
        check(c.dead() && !io.ring_.sq_ready() && releases == 1 &&
              wb.stats().sends_submitted == 1, "close settles once after last pin");
    }

    void send(bool segmented, bool encrypted, Fault inject_fault, bool native) {
        TlsConn* t = encrypted ? &tls() : nullptr;
        if (segmented) check(c.append_borrow_segment(reply.data(), reply.size(), 3), "loan");
        else c.append_fill(reply.data(), reply.size());
        auto pump = [&] { return t ? wb.pump_tls<true>(c, *t) : wb.pump<true>(c); };
        if (native) {
            check((t ? wb.pump_tls(c, *t) : wb.pump(c)) && c.send_inflight(), "send in flight");
            source.take(io.ring_, t ? UrKind::TlsSend : UrKind::Send, c);
        } else {
            edge(EPOLLOUT);
            if (encrypted) {
                fault = Fault::Block;
                check(!pump() && t->output_pending() && attempts == 1, "ciphertext staged");
                attempts = 0;
            }
            fault = inject_fault;
        }
        c.set_last_interaction_s(7);
        if (inject_fault == Fault::ShortInterrupt) {
            check(pump() && attempts == 3 && !wb.take_send_failure(), "partial, EINTR, finish");
            char buf[TlsConn::kBioBytes];
            auto n = ::recv(fd[1], buf, sizeof(buf), 0);
            check(n > 0 && wb.stats().bytes_sent == size_t(n), "exact accepted count");
            if (t) {
                check(!t->output_pending() && BIO_write(SSL_get_rbio(peer.get()), buf, n) == n,
                      "complete record");
                n = SSL_read(peer.get(), buf, sizeof(buf));
            }
            check(n == int(reply.size()) && std::string_view(buf, n) == reply &&
                  c.nothing_to_write() && releases == unsigned(segmented), "one exact reply");
            return;
        }
        if (native) {
            bool ok = t ? wb.on_tls_send_complete(c, *t, 0) : wb.on_send_complete(c, 0);
            check(!ok && !c.send_inflight() && !io.ring_.sq_ready(), "zero CQE is terminal");
        } else {
            check(!pump() && attempts == 1 && wb.take_send_failure() && !wb.take_send_failure(),
                  "zero syscall latches one terminal failure");
        }
        check(c.last_interaction_s() == 7 && !wb.stats().bytes_sent && !releases &&
              !wb.stats().short_writes && wb.stats().send_errors == 1 &&
              (t ? t->output_pending() : (segmented ? c.has_pending_segments() : !c.wsent())),
              "unchanged cursor and clock until teardown");
        wb.teardown(c);
        wb.teardown(c);
        check(releases == unsigned(segmented), "one release on teardown");
    }
};
}

int main(int argc, char** argv) {
    using namespace tomo;
    check(argc == 3 && command_registry_init(false), "arguments and registry");
    std::string_view test(argv[1]), mode(argv[2]);
    auto u = std::make_unique<LbPlannerTest>();
    u->shadow = mode == "r7";
    if (test == "database-wake") u->database_wake();
    else if (test == "tls-slow-close") u->tls_slow_close();
    else if (test.starts_with("adaptive-"))
        u->adaptive(::getpagesize() / 2 + (test == "adaptive-below" ? -1 :
                    test == "adaptive-above" ? 1 : 0), test == "adaptive-held");
    else if (test == "zero-close") u->zero_close();
    else if (test == "tls-edge") u->tls_edge();
    else if (test.starts_with("rx-")) {
        int error = test.ends_with("-intr") ? EINTR : EAGAIN;
        if (test.starts_with("rx-tls")) u->tls_receive(error);
        else if (test.starts_with("rx-poll")) u->socket_poll(error);
        else u->receive(test.find("msr") != test.npos, test.find("move") != test.npos, error);
    } else u->send(test.find("loan") != test.npos, test.find("tls") != test.npos,
                   test.starts_with("zero") ? Fault::Zero : Fault::ShortInterrupt,
                   test.ends_with("-cq"));
    std::printf("PASS %s %s\n", argv[1], argv[2]);
}
