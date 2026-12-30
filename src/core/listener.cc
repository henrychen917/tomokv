// CONFIG port, bind and AOF changes rendezvous on the physical IO issuers.
// Each worker owns its native descriptors and their accept completions.

#include "io_loop.h"
#include <barrier>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <linux/rtnetlink.h>
#include <optional>
#include <sys/stat.h>

namespace tomo {
// This existing cold IO unit also owns the restricted busy-pass instantiations.
// The definitions and state remain in script_busy.inc; only unit membership moves.
template void IoLoop::script_busy_connections<false>(Op*, bool, uint64_t);
template void IoLoop::script_busy_connections<true>(Op*, bool, uint64_t);

namespace {
constexpr uint32_t kListeners = 3 * kMaxThreads;
constexpr UrKind kinds[] = {UrKind::Accept, UrKind::TlsAccept, UrKind::UnixAccept};

}

// The shared state outlives rebinds. Preserve the first-use reservation and its failure order.
struct ListenerState {
    // Stable slot 3 * home plus the TCP, TLS or UNIX index.
    struct Listener {
        int fd = -1;
        uint32_t home = 0, owner = 0, reserved = 0;
        UrKind kind = UrKind::Accept;
        const TlsContext* tls = nullptr;
        bool armed = false, cancel_pending = false, cancel_submitted = false;
    };
    struct Local {
        bool registered[kListeners] = {};
        alignas(8) unsigned char reserved[24];
    };
    std::array<Listener, kListeners> listeners;
    std::array<Local, kMaxThreads> local;
    uint64_t reserved{};

    static IoLoop* io(Server& srv, uint32_t tid) {
        return static_cast<IoLoop*>(srv.thread(tid).io_role_context_);
    }
    static int& native(IoLoop& io, UrKind kind) {
        return kind == UrKind::UnixAccept  ? io.unix_listen_fd_
               : kind == UrKind::TlsAccept ? io.tls_listen_fd_
                                           : io.listen_fd_;
    }
    void admit(IoLoop& io, int fd, UrKind kind, const NapiIncoming* incoming = nullptr) {
        if (io.epoll_) {
            if (io.srv_->read_local_enabled())
                io.admit_retained_fd<true, true>(fd, kind, incoming);
            else
                io.admit_retained_fd<true, false>(fd, kind, incoming);
        } else {
            if (io.srv_->read_local_enabled())
                io.admit_retained_fd<false, true>(fd, kind, incoming);
            else
                io.admit_retained_fd<false, false>(fd, kind, incoming);
        }
    }

    // Prepare all replacements before touching the old sockets.
    // Only the physical issuer touches its ring or epoll instance.
    // Contract: cfgfix_rebind owns this plan through an exclusive worker rendezvous. next owns
    // replacement descriptors until commit exchanges them into listener records; destruction
    // closes unconsumed replacements. All workers meet join barriers, and all_okay uses two
    // barriers so no worker overwrites a phase result before peers read it. Failed preparation
    // leaves commit false.
    struct Rebind {
        Server& server;
        ListenerState& state;
        std::array<int, kListeners> next;
        std::barrier<> join;
        std::atomic<bool> okay{true};
        std::atomic<bool> pending{false};
        uint16_t port;
        std::string bind;
        std::string error;
        bool listeners, old_aof, want_aof;
        std::optional<AppendFsyncPolicy> enable_policy;
        uint32_t writer = UINT32_MAX;
        Rebind(Server& s, ListenerState& state, uint16_t p, std::string address, int aof)
            : server(s),
              state(state),
              join(s.nthreads()),
              port(p),
              bind(std::move(address)),
              listeners(p != s.cfg().port || bind != s.cfg().bind_addr),
              old_aof(s.aof().configured()),
              want_aof(aof < 0 ? old_aof : aof != 0) {
            next.fill(-1);
            for (uint32_t tid = 0; tid < s.nthreads(); ++tid)
                if (s.serves_clients(tid) && (!old_aof || s.aof().writer_is(tid))) writer = tid;
        }
        ~Rebind() {
            for (int fd : next)
                if (fd >= 0) {
                    if (server.cfg().pin_threads)
                        napi_close_listener(fd);
                    else
                        ::close(fd);
                }
        }
        bool all_okay() {
            join.arrive_and_wait();
            const bool result = okay.load();
            // Nobody may publish the next phase's result before all peers
            // have sampled this phase, including a failing writer.
            join.arrive_and_wait();
            return result;
        }
    };
    static bool retry_pending(const IoLoop& loop, UrKind kind) {
        return std::any_of(loop.deferred_timers_.begin(), loop.deferred_timers_.end(),
                           [&](const auto& timer) {
                               return timer.kind == IoLoop::DeferredTimerKind::AcceptRetry &&
                                      timer.slow_started_ns == loop.accept_generation(kind) &&
                                      timer.op_id == static_cast<uint64_t>(kind);
                           });
    }
    static void fence_rebound_accept(IoLoop& loop, io_uring_cqe& cqe) {
        const auto kind = ur_kind(cqe.user_data);
        if (kind != UrKind::Accept && kind != UrKind::TlsAccept) return;
        // A failed cancellation can leave the original arm live on rollback.
        // Its terminal completion must still drive the ordinary rearm.
        if (loop.accept_armed_ref(kind)) return;
        if (cqe.res < 0)
            cqe.user_data = ur_tag(UrKind::MigrateCancel, nullptr);
        else
            cqe.flags |= IORING_CQE_F_MORE;
    }
    // An owner that is still inside a command can wait for room in its log channel. So the log's
    // writer empties the channels until everybody is here, as it does in every wait of a snapshot.
    static bool serve_log(void* context, unsigned tid) {
        auto& server = static_cast<Rebind*>(context)->server;
        auto* loop = io(server, tid);
        if (!loop || !server.aof().writer_is(tid)) return false;
        server.aof().runtime_pump(server.thread(tid), loop->ring_);
        std::this_thread::yield();
        return true;
    }
    // Contract: Each rendezvous worker calls with its physical tid and any IO context. Barriers
    // coordinate the elected AOF writer with per-owner queue flush/binding work. Existing
    // open installs, drain timeout or persistence failure set okay false; all_okay propagates
    // refusal before rebinding. Bindings are removed on all owners before the writer frees AOF
    // state.
    static void aof_worker(Rebind& plan, IoLoop* loop, unsigned tid) {
        if (plan.old_aof == plan.want_aof) return;
        if (!plan.all_okay()) return;
        auto& server = plan.server;
        auto& manager = server.aof();
        // Finished groups can still own an admission until their IO retires the reply.
        // The cut only needs the end of installation, just as for a snapshot.
        if (tid == 0 && (plan.writer == UINT32_MAX || server.atomic_apply_inflight())) {
            plan.error = "AOF configuration requires completed atomic commands";
            plan.okay.store(false);
        }
        if (tid == 0 && !plan.want_aof && manager.holding_replies()) {
            // Only the initial rewrite can release a held reply, and it cannot run during this
            // rendezvous. Every worker is here, so the owner-private queues can be read.
            for (uint32_t owner = 0; owner < server.nthreads(); ++owner)
                if (manager.completions_pending(owner)) {
                    plan.error = "write replies are waiting for the initial AOF rewrite";
                    plan.okay.store(false);
                }
        }
        if (!plan.all_okay()) return;
        if (plan.want_aof) {
            if (tid == plan.writer &&
                !manager.runtime_enable(server.thread(tid), loop->ring_, plan.error))
                plan.okay.store(false);
        } else {
            // Every owner flushes its own producer and completion queue. Only
            // the elected IO touches persistence CQEs; ordinary client work
            // remains parked. Keep the original bindings on any drain error.
            const uint64_t deadline = now_ns() + 5000000000ull;
            for (;;) {
                if (tid == 0) plan.pending.store(false);
                plan.join.arrive_and_wait();
                if (tid == plan.writer) manager.runtime_pump(server.thread(tid), loop->ring_);
                if (!cfgfix_executor_control(server, tid, 2)) plan.pending.store(true);
                plan.join.arrive_and_wait();
                // An owner can post its last frame and report no private
                // work. Sample the shared queue only after all such posts.
                if (tid == plan.writer && manager.pending_chunks()) plan.pending.store(true);
                if (tid == 0 && (manager.failed() || now_ns() >= deadline)) {
                    plan.error = "AOF producers could not drain";
                    plan.okay.store(false);
                }
                plan.join.arrive_and_wait();
                const bool again = plan.okay.load() && plan.pending.load();
                plan.join.arrive_and_wait();
                if (!again) break;
            }
            if (plan.okay.load() && tid == plan.writer &&
                !manager.runtime_disable(server.thread(tid), loop->ring_, plan.error))
                plan.okay.store(false);
        }
        if (!plan.all_okay()) return;
        for (Shard* shard : server.thread(tid).shards())
            shard->store().bind_aof(plan.want_aof ? &manager : nullptr, shard->id(), 0);
        if (!cfgfix_executor_control(server, tid, plan.want_aof ? 1 : 0)) std::abort();
        if (loop && !plan.want_aof) loop->aof_reopen_replies();
        if (loop) loop->aof_bound_ = plan.want_aof;
        if (tid == 0) {
            // A combined SET must arm the initial rewrite hold before any owner resumes.
            if (plan.want_aof && plan.enable_policy) manager.set_fsync_policy(*plan.enable_policy);
            const_cast<Config&>(server.cfg()).appendonly = plan.want_aof;
        }
        plan.join.arrive_and_wait();
        // No owner can retain a channel or producer binding when it is freed.
        if (!plan.want_aof && tid == plan.writer) manager.runtime_reset();
        plan.join.arrive_and_wait();
    }
    // Contract: The exclusive CONFIG rendezvous calls once per physical worker with a shared
    // Rebind plan. Each issuer reserves/cancels/registers its own kernel state; join barriers
    // separate reservation, cancellation/AOF, descriptor commit and rearming. The caller holds
    // listener-control admission. okay=false rolls back replacement registrations; failures of
    // required committed kernel updates abort. Successful accepts keep their ordinary-loop
    // lifetime obligations.
    static void rebind_worker(void* context, unsigned tid) {
        auto& plan = *static_cast<Rebind*>(context);
        auto& state = plan.state;
        auto* loop = io(plan.server, tid);
        if (!plan.listeners) {
            aof_worker(plan, loop, tid);
            return;
        }
        if (loop) {
            // Reserve epoll registrations without changing the old set.
            for (unsigned i = 0; i < kListeners; ++i) {
                const auto& listener = state.listeners[i];
                if (listener.kind == UrKind::UnixAccept || listener.owner != tid ||
                    plan.next[i] < 0)
                    continue;
                if (loop->epoll_) {
                    const auto tag = loop->accept_tag(listener.kind, true);
                    if (!set_nonblocking(plan.next[i]) ||
                        !loop->ep_.add(plan.next[i], EPOLLIN, tag))
                        plan.okay.store(false);
                }
            }
        }
        plan.join.arrive_and_wait();
        if (plan.okay.load() && loop) {
            // Cancel by descriptor, never ANY: live client and persistence CQEs
            // retain their original lifetimes. The sync fence runs on issuer.
            loop->accept_quiescing_ = true;
            if (!loop->epoll_) {
                loop->ring_.submit_and_reap();
                for (auto& listener : state.listeners) {
                    if (listener.fd < 0 || listener.kind == UrKind::UnixAccept ||
                        listener.owner != tid)
                        continue;
                    io_uring_sync_cancel_reg cancel{};
                    cancel.fd = listener.fd;
                    cancel.flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
                    cancel.timeout.tv_sec = 5;
                    int rc;
                    do {
                        rc = io_uring_register_sync_cancel(loop->ring_.raw(), &cancel);
                    } while (rc == -EINTR);
                    if (rc < 0 && rc != -ENOENT)
                        plan.okay.store(false);
                    else {
                        // A later AOF apply failure keeps these descriptors,
                        // but rollback still owes them a fresh accept arm.
                        // Deferred CQEs may already have left the kernel queue.
                        // Retire this arm even on rollback. A failed cancellation
                        // of the other kind must leave its generation unchanged.
                        if (loop->accept_armed_ref(listener.kind))
                            loop->advance_accept(listener.kind);
                        loop->accept_armed_ref(listener.kind) = false;
                    }
                }
                // Fence old accepts without executing unrelated client CQEs
                // inside the rendezvous. Preserve successful accepts for the
                // normal loop, but remove their obsolete rearm obligation.
                loop->ring_.submit_and_reap();
                unsigned head;
                io_uring_cqe* cqe;
                io_uring_for_each_cqe(loop->ring_.raw(), head, cqe)
                    fence_rebound_accept(*loop, *cqe);
            }
        }
        plan.join.arrive_and_wait();
        aof_worker(plan, loop, tid);
        plan.join.arrive_and_wait();
        const bool commit = plan.okay.load();
        if (loop) {
            auto& own = state.local[tid];
            for (unsigned i = 0; i < kListeners; ++i) {
                auto& listener = state.listeners[i];
                if (listener.kind == UrKind::UnixAccept) continue;
                const int old = listener.fd, next = plan.next[i];
                if (loop->epoll_) {
                    if (!commit && listener.owner == tid && next >= 0) loop->ep_.del(next);
                    // backoff_accept removes the old fd from epoll. Only a
                    // matching owner retry accounts for a missing registration.
                    if (commit && own.registered[i] && old >= 0 && !loop->ep_.del(old) &&
                        !(errno == ENOENT && retry_pending(*loop, listener.kind)))
                        std::abort();
                }
                if (commit)
                    own.registered[i] = loop->epoll_ ? listener.owner == tid && next >= 0
                                                     : own.registered[i] && next >= 0;
            }
        }
        plan.join.arrive_and_wait();
        if (tid == 0 && commit) {
            for (unsigned i = 0; i < kListeners; ++i) {
                auto& listener = state.listeners[i];
                if (listener.kind == UrKind::UnixAccept) continue;
                if (listener.fd >= 0) {
                    if (plan.server.cfg().pin_threads)
                        napi_close_listener(listener.fd);
                    else
                        ::close(listener.fd);
                }
                listener.fd = std::exchange(plan.next[i], -1);
                listener.armed = listener.cancel_pending = listener.cancel_submitted = false;
            }
            // Retain the address independently of CONFIG table vector storage.
            static std::string configured_bind;
            configured_bind.swap(plan.bind);
            auto& cfg = const_cast<Config&>(plan.server.cfg());
            cfg.port = plan.port;
            cfg.bind_addr = configured_bind.c_str();
        }
        plan.join.arrive_and_wait();
        if (loop) {
            if (commit) {
                // The Unix socket and its generation survive rebind. Retire
                // only the retry obligations of the two replaced kinds.
                std::erase_if(loop->deferred_timers_, [](const auto& timer) {
                    return timer.kind == IoLoop::DeferredTimerKind::AcceptRetry &&
                           (timer.op_id == static_cast<uint64_t>(UrKind::Accept) ||
                            timer.op_id == static_cast<uint64_t>(UrKind::TlsAccept));
                });
                loop->advance_accept(UrKind::Accept);
                loop->advance_accept(UrKind::TlsAccept);
                loop->configured_port_ = plan.port;
                loop->listener_install();
                loop->accept_armed_ = loop->tls_accept_armed_ = false;
                loop->accept_pending_ = loop->tls_accept_pending_ = false;
            }
            loop->accept_quiescing_ = false;
            if (!loop->epoll_) {
                for (auto& listener : state.listeners) {
                    if (listener.fd < 0 || listener.owner != tid) continue;
                    if (!loop->accept_armed_ref(listener.kind) &&
                        !retry_pending(*loop, listener.kind))
                        loop->arm_accept(listener.kind);
                }
                loop->ring_.submit();
            }
        }
    }
};

namespace {
// CONFIG may replace an overlapping address on our own port, so an ordinary
// exclusive bind would reject our old listeners as well. Inspect the kernel's
// listening sockets, excluding only the descriptors owned by this server. Like
// the boot probe this is a preflight, not a process-lifetime port reservation.
// Contract: The CONFIG rebind caller supplies stable listener records under control admission.
// Use a local netlink socket to inspect IPv4/IPv6 listening sockets, excluding this server's
// descriptor inodes. Return false with an error on conflicts, incomplete inspection or
// syscalls; the RAII socket closes on exit. This preflight does not reserve the port against
// later binds.
bool rebind_exclusive(const ListenerState& state, const char* address, uint16_t port,
                      std::string& error) {
    in_addr wanted{};
    if (!cfg_listener_address(address, wanted)) {
        error = "invalid address";
        return false;
    }
    if (!port) return true;
    std::array<ino_t, kListeners> owned{};
    unsigned count = 0;
    for (const auto& listener : state.listeners)
        if (listener.fd >= 0) {
            struct stat info {};
            if (::fstat(listener.fd, &info) != 0) {
                error = std::strerror(errno);
                return false;
            }
            owned[count++] = info.st_ino;
        }
    const int fd = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    if (fd < 0) {
        error = std::strerror(errno);
        return false;
    }
    struct Close {
        int fd;
        ~Close() { ::close(fd); }
    } close{fd};
    timeval timeout{2, 0};
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
        error = std::strerror(errno);
        return false;
    }
    struct Request {
        nlmsghdr header;
        inet_diag_req_v2 body;
    } request{};
    request.header.nlmsg_len = sizeof(request);
    request.header.nlmsg_type = SOCK_DIAG_BY_FAMILY;
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    request.header.nlmsg_seq = 1;
    request.body.sdiag_protocol = IPPROTO_TCP;
    request.body.idiag_states = 1u << 10;  // TCP_LISTEN
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    for (const uint8_t family : {AF_INET, AF_INET6}) {
        request.body.sdiag_family = family;
        request.header.nlmsg_seq = family;
        if (::sendto(fd, &request, sizeof(request), 0, reinterpret_cast<sockaddr*>(&kernel),
                     sizeof(kernel)) != sizeof(request)) {
            error = std::strerror(errno);
            return false;
        }
        for (;;) {
            alignas(nlmsghdr) char buffer[16384];
            const auto received = ::recv(fd, buffer, sizeof(buffer), MSG_TRUNC);
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0 || received > static_cast<ssize_t>(sizeof(buffer))) {
                error = "could not inspect listener ownership";
                return false;
            }
            int remaining = static_cast<int>(received);
            for (auto* header = reinterpret_cast<nlmsghdr*>(buffer); NLMSG_OK(header, remaining);
                 header = NLMSG_NEXT(header, remaining)) {
                if (header->nlmsg_flags & NLM_F_DUMP_INTR) {
                    error = "listener ownership changed during inspection";
                    return false;
                }
                if (header->nlmsg_type == NLMSG_DONE) goto family_done;
                if (header->nlmsg_type != SOCK_DIAG_BY_FAMILY ||
                    header->nlmsg_len < NLMSG_LENGTH(sizeof(inet_diag_msg))) {
                    error = "could not inspect listener ownership";
                    return false;
                }
                const auto* socket = static_cast<const inet_diag_msg*>(NLMSG_DATA(header));
                if (ntohs(socket->id.idiag_sport) != port) continue;
                uint32_t bound = socket->id.idiag_src[0];
                if (family == AF_INET6) {
                    // IPv6-only sockets do not reserve any IPv4 endpoint. A dual
                    // stack wildcard or mapped address does, including REUSEPORT.
                    int length = header->nlmsg_len - NLMSG_LENGTH(sizeof(*socket));
                    auto* attr = reinterpret_cast<const rtattr*>(socket + 1);
                    bool known = false, only = false;
                    for (; RTA_OK(attr, length); attr = RTA_NEXT(attr, length)) {
                        if (attr->rta_type == INET_DIAG_SKV6ONLY && RTA_PAYLOAD(attr) >= 1) {
                            known = true;
                            only = *static_cast<const uint8_t*>(RTA_DATA(attr));
                        }
                    }
                    if (!known) {
                        error = "could not inspect IPv6 listener ownership";
                        return false;
                    }
                    if (only) continue;
                    const auto* source = socket->id.idiag_src;
                    if (source[0] || source[1] || (source[2] && source[2] != htonl(0xffff)))
                        continue;
                    if (!source[2] && source[3]) continue;
                    bound = source[3];
                }
                if (wanted.s_addr && bound && wanted.s_addr != bound) continue;
                if (std::find(owned.begin(), owned.begin() + count, socket->idiag_inode) !=
                    owned.begin() + count)
                    continue;
                error = std::strerror(EADDRINUSE);
                return false;
            }
        }
    family_done:;
    }
    return true;
}
}

// Contract: The CONFIG command's executing worker supplies caller for the global exclusive
// rendezvous. Acquire cfgfix control admission, prepare descriptors, then have each physical
// issuer apply its part behind worker barriers. Errors return false with diagnostics; scope
// guards release admission and close uncommitted sockets. Successful commit transfers
// descriptor ownership and may request AOF rewrite; no partially prepared replacement is
// installed before the commit decision.
bool cfgfix_rebind(Server& server, uint32_t caller, uint16_t port, const std::string& bind,
                   std::string& error, int appendonly,
                   std::optional<AppendFsyncPolicy> enable_policy, bool cut) {
    const bool last_listener = server.cfg().port && !port && !server.cfg().tls_port &&
                               !(server.cfg().unixsocket && *server.cfg().unixsocket);
    if (port == server.cfg().port && bind == server.cfg().bind_addr &&
        (appendonly < 0 || (appendonly != 0) == server.aof().configured()))
        return true;
    // SO_REUSEPORT is needed for per-IO sockets, but must not merge the
    // plaintext listener with our live TLS group. Redis's bind rejects this.
    if (port && port == server.cfg().tls_port) {
        error = std::strerror(EADDRINUSE);
        return false;
    }
    // A scattered switch can already hold control across its drain. Its caller
    // then owns the release, including on every failure before the rendezvous.
    if (!cut && !cfgfix_control_begin(server)) {
        error = kCfgfixBusy;
        return false;
    }
    struct Finish {
        Server& server;
        bool held = true;
        ~Finish() {
            if (held) cfgfix_control_end(server);
        }
    } finish{server, !cut};
    if (!listener_reserve(server, error)) return false;
    auto& state = *server.listeners_;
    if (port != server.cfg().port || bind != server.cfg().bind_addr) {
        // The current set can still admit up to its live limit throughout
        // staging. Each issuer opens the new TCP and TLS sockets before it
        // can give up either old one. The existing reserve includes the
        // current sockets, rings, database doorbells and shared file budget.
        const uint64_t staged =
            uint64_t{server.nthreads()} * ((port != 0) + (server.cfg().tls_port != 0));
        const uint64_t peak =
            std::max<uint64_t>(server.maxclients(), server.live_clients()) + staged;
        if (staged && server.open_file_client_capacity(peak, server.cfg().port) < peak) {
            error = std::strerror(EMFILE);
            return false;
        }
        if (bind.find('\0') != std::string::npos) {
            error = "invalid address";
            return false;
        }
        if (!rebind_exclusive(state, bind.c_str(), port, error) ||
            !rebind_exclusive(state, bind.c_str(), server.cfg().tls_port, error))
            return false;
    }
    // A reused listener table still needs a new worker barrier for each
    // plan. Allocate it before opening any replacement descriptors.
    std::optional<ListenerState::Rebind> staging;
    try {
        staging.emplace(server, state, port, bind, appendonly);
    } catch (const std::bad_alloc&) {
        error = "out of memory";
        return false;
    }
    auto& plan = *staging;
    plan.enable_policy = enable_policy;
    for (unsigned i = 0; plan.listeners && i < 3 * server.nthreads(); ++i) {
        auto& listener = state.listeners[i];
        if (listener.kind == UrKind::UnixAccept || listener.home >= server.nthreads()) continue;
        const bool tcp = listener.kind == UrKind::Accept;
        const uint16_t next_port = tcp ? port : server.cfg().tls_port;
        if (!next_port) continue;
        if (listener.fd < 0) listener.owner = listener.home;
        plan.next[i] = IoLoop::make_reuseport_listener(
            bind.c_str(), next_port, server.cfg().tcp_backlog, !tcp,
            server.cfg().pin_threads ? server.thread(listener.owner).cpu() : -1);
        if (plan.next[i] < 0) {
            error = std::strerror(errno);
            return false;
        }
    }
    // Nothing else brings a sleeping member to the rendezvous, and the whole server would wait for it:
    // ring them right after the request is published (before the caller waits).
    if (!server.debug_sleep_coordinator().exclusive(
            caller, server.nthreads(), &plan, ListenerState::rebind_worker,
            [](void* s, unsigned origin) {
                static_cast<Server*>(s)->wake_peers_from(origin, true);
            },
            &server, ListenerState::serve_log)) {
        error = "listener control rendezvous timed out";
        return false;
    }
    if (!plan.okay.load()) {
        error = plan.error.empty() ? "listener registration or cancellation failed"
                                   : "appendonly: " + plan.error;
        return false;
    }
    if (finish.held) cfgfix_control_end(server);
    finish.held = false;
    if (last_listener)
        std::fprintf(stderr,
                     "WARNING: CONFIG SET removed the last listener, "
                     "only existing connections can restore it\n");
    if (!plan.old_aof && plan.want_aof) server.aof().request_rewrite();
    return true;
}

bool listener_reserve(Server& srv, std::string& error) {
    if (srv.listeners_) return true;
    try {
        auto state = std::make_shared<ListenerState>();
        for (uint32_t tid = 0; tid < srv.nthreads(); ++tid) {
            auto* io = ListenerState::io(srv, tid);
            for (unsigned k = 0; k < 3; ++k) {
                auto& listener = state->listeners[3 * tid + k];
                listener.home = listener.owner = tid;
                listener.kind = kinds[k];
                if (!io) continue;  // serverless role/quota fixtures have no network loop
                listener.fd = ListenerState::native(*io, kinds[k]);
                listener.tls = io->tls_context_;
                if (listener.fd >= 0 && io->epoll_)
                    state->local[tid].registered[3 * tid + k] = true;
            }
        }
        srv.listeners_ = std::move(state);
        return true;
    } catch (const std::bad_alloc&) {
        error = "ERR could not reserve listener state";
        return false;
    }
}

void IoLoop::listener_admit(int fd, UrKind kind) {
    const auto incoming = napi_incoming(fd, kind != UrKind::UnixAccept);
    auto& state = *srv_->listeners_;
    state.admit(*this, fd, kind, &incoming);
}

void IoLoop::listener_stale(io_uring_cqe* cqe, UrKind kind) {
    // on_accept already proved this generation stale. A success still
    // owns its fd, but neither success nor cancellation owns the new arm.
    if (cqe->res >= 0) listener_admit(cqe->res, kind);
}

void IoLoop::listener_install() {
    if (!srv_->listeners_) return;  // no listeners in serverless role models
    auto& state = *srv_->listeners_;
    for (unsigned k = 0; k < 3; ++k) {
        const auto& listener = state.listeners[3 * self_->id() + k];
        ListenerState::native(*this, kinds[k]) = listener.fd;
    }
}

void IoLoop::listener_retry_accept(UrKind kind) {
    if (!accept_quiescing_) {
        arm_accept(kind);
        return;
    }
    if (!srv_->listeners_) return;
    accept_quiescing_ = false;
    accept_pending_ = false;
    for (auto& listener : srv_->listeners_->listeners) {
        if (listener.fd < 0 || listener.owner != self_->id()) continue;
        if (!accept_armed_ref(listener.kind)) arm_accept(listener.kind);
    }
}

void IoLoop::listener_shutdown() {
    if (!srv_ || !self_ || !srv_->listeners_) return;
    auto& state = *srv_->listeners_;
    for (auto& listener : state.listeners) {
        if (listener.fd < 0 || listener.owner != self_->id()) continue;
        listener.fd = -1;  // IoLoop destruction closes native descriptors
    }
}
}  // namespace tomo
