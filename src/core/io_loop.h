// Owns connection IO: accept, receive, parse, route, publish, retire, and send.
// Included by the server/command translation units that need IoLoop; pubsub.inc and climon.inc
// supply members inside this class, and read_local_parse.inc supplies parser statements.
// In fused mode the same physical thread also executes its owned shards; split mode hands tasks
// to executor threads. Reply retirement and sending stay with the connection's IO owner.
// Publish ROB entries before owner tasks, retain receive buffers while argv/kernel references
// exist, and recheck inbound work after announcing a park. R7 envelopes mirror marked methods.
//
//   out  task_in of the shard's owner        a parsed op to execute
//   in   ready mask / client_in             completed ops to retire and send
#pragma once
#include "../net/query_limit_stats.h"
#include "../net/idle_buffers.h"
#include <array>
#include <deque>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <new>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "server.h"
#include "signalacct.h"
#include "connreset.h"
#include "wb_rule.h"
#include "signal.h"
#include "ex_loop.h"
#include "genthread_pipeline.h"
#include "../net/conn.h"
#include "../net/resp.h"
#include "../net/uring.h"
#include "../net/recv_multishot.h"
#include "../net/recv_ring_control.h"
#include "pass_requests.h"
#include "broad_order.h"
#include "../net/epoll.h"
#include "../net/napi.h"
#include "../net/wb.h"
#include "../net/tls.h"
#include "../cmd/command.h"
#include "../cmd/scripting.h"
#include "../cmd/debug_sleep.h"
#include "../cmd/slowlog.h"
#include "../cmd/blocking.h"
#include "../cmd/auth.h"
#include "../cmd/acl.h"
#include "../cmd/multi.h"
#include "../cmd/notify.h"
#include "../cmd/server_tail.h"
#include "../cmd/xshard.h"
#include "../snapshot/snapshot.h"
#include "../persist/aof.h"

namespace tomo {

// Receive requests use the connection buffer's initial quantum.

// IO and EX responsibilities compose on one physical thread in fused mode:
//
//   io    IoLoop    recv+parse+retire+send; owns the whole client
//   ex    ExLoop    execute+notify; never sends

// Each instance owns one physical thread's transport state and its current IO-role clients.
// Each worker initializes its own loop dormant during boot and activates it on that same
// thread before its role loop. Connection work, including fused execution, runs there too.
// Coordinator-only teardown requires joined workers. Server/ThreadCtx and the
// TLS context are borrowed. Task queues publish with release ordering; reply retirement observes
// executor completion before releasing buffers. Migration must quiesce kernel and executor users.
// Full queues leave frames/retries pending; transport failures close through deferred reclamation.
class /* TOMO_TOOL_BIND IoLoop */ IoLoop {
    friend struct FlipListenerState;
    friend bool cfgfix_rebind(Server&, uint32_t, uint16_t, const std::string&, std::string&, int);
    friend bool fliplisten_reserve(Server&, std::string&);
    friend struct CoreConcurrencyTest;
    friend struct LbPlannerTest;
    friend struct ScriptBusyTest;
    friend struct Adapt1Test;
#ifdef TOMO_CORE_CONCURRENCY_TEST
    inline static void (*test_after_lb_observe_)(IoLoop&) = nullptr;
    // Fixture observes successful ordinary-owner dispatch, after publication and before retirement.
    // No observer storage, branch or call exists in release builds.
    inline static void (*test_owner_publication_)(const Task&) = nullptr;
    inline static void (*test_strict_before_inline_)(Op&) = nullptr;
    inline static void (*test_strict_after_cut_)() = nullptr;
    // Runs between the FLIP control pass's stage load and its first stage test.
    inline static void (*test_after_stage_sample_)(uint32_t, FlipStage) = nullptr;
    inline static bool test_live_epoch_ack_test_ = false;
#endif
    friend struct wb_rule::Phase2;
    friend struct wb_rule::HeldPhase2;

public:
    WbEngine& engine() { return wb_; }
    uint32_t reap_atomic_deferred() {
#if TOMO_STRICT_BUILD
        if (fused_executor_) fused_executor_->strict_reap_held();
#endif
        return scatter_pool_.reap_deferred(UINT32_MAX) + multi_owner_reap_entry(*this);
    }

    // Boot-only initialization: borrow srv/self/TLS context, take the supplied Unix listener,
    // and bind completion callbacks before activating this IO role. The caller must keep the
    // borrowed objects alive through teardown; dormant initialization leaves listeners inactive.
    // Returns false on ring, wake registration, epoll, or activation failure; partial resources
    // remain attached for teardown. Runs on self_'s worker thread. Dormant initialization
    // (every current caller) publishes nothing cross-thread; otherwise activate() release-
    // publishes ring_/wb_ through ThreadCtx::set_ring/set_wb_engine.
    // Each IO has its own SO_REUSEPORT listener so kernel hashing distributes connections.
    // Boot must exclude another server process on the port: reuseport also permits that process
    // to receive connections, so successful bind alone cannot establish exclusive server ownership.
    bool init(Server* srv, ThreadCtx* self, const char* addr, uint16_t port,
              int unix_listen_fd = -1, const TlsContext* tls_context = nullptr,
              bool dormant = false) {
        srv_ = srv;
        self_ = self;
        strict_order_ = srv_->cfg().strict_order != 0;
        script_busy_global_ = srv_->script_busy_global_word();
        (void)addr;
        configured_port_ = port;
        tls_context_ = tls_context;
        unix_listen_fd_ = unix_listen_fd;
        epoll_ = srv_->cfg().net_io == NetIoEngine::Epoll;
        cache_writeback_config();
        accept_balance_ = srv_->cfg().accept_balance;
        age_sample_rate_cached_ = srv_->effective_age_sample_rate();
        age_signals_armed_ = age_sample_rate_cached_ != 0;
        client_lb_signal_armed_ = srv_->client_lb_signals_enabled();
        lb_controller_armed_ = srv_->lb_controller_enabled();
        if (!ring_.init(4096)) return false;
        ring_.bind_entry_counters(self_->id(), false);
        if (!epoll_) {
            const int setting = std::atoi(cfg_process_value(srv_->cfg(),
                cfg_process_find(Slice("pass-requests"))));
            if (setting) {
                auto state = std::make_unique<PassRequests>();
                state->setting = setting;
                state->active.store(setting > 0, std::memory_order_relaxed);
                pass_request_states[self_->id()] = std::move(state);
            }
        }
        pass_requests_local = pass_request_states[self_->id()].get();
        msr_init();  // multishot receive: provided-buffer ring, registered on this issuer
        if (!srv_->databases().watch_wake(self_->id(), ring_)) return false;
        if (epoll_ && !init_epoll()) return false;
        napi_init_io(self_->id(), self_->cpu(), epoll_ ? ep_.fd() : ring_.raw()->ring_fd,
                     epoll_, srv_->cfg().net_busy_poll_us, srv_->cfg().net_prefer_busy_poll);
        wb_.bind(
            &ring_, this,
            [](void* ctx, int32_t shard, const char* ptr) {
                static_cast<IoLoop*>(ctx)->queue_borrow_release(shard, ptr);
            },
            this,
            [](void* ctx, Client& client, Op& op) {
                auto* loop = static_cast<IoLoop*>(ctx);
                if (__builtin_expect(loop->climon_local_trackers_ != 0, false))
                    loop->tracking_retire_read(client, op);
                const bool was_blocked = client.blocked();
                NotifyBatch* notifications = nullptr;
                if (op.has_scatter_state()) {
                    loop->climon_flush_completed(op);
                    notifications = notify_take_batch(op);
                    latency_xshard_retire(
                        *loop->srv_, *loop->self_, loop->ring_, client, op, loop->scatter_pool_,
                        loop->self_->id(), loop,
                        [](void* release_ctx, int32_t shard, const char* ptr) {
                            static_cast<IoLoop*>(release_ctx)->queue_borrow_release(shard, ptr);
                        },
                        [](void* release_ctx) {
                            static_cast<IoLoop*>(release_ctx)->wb_.note_zc_suppressed_tls();
                        });
                } else if (op.has_blocking_state()) {
                    notifications = notify_take_batch(op);
                    latency_blocking_retire(*loop->srv_, client, op, *loop->self_);
                } else if (op.has_multi_state()) {
                    auto wb_slow = loop->wb_slow_scope(true);
                    notifications = notify_take_batch(op);
                    loop->tracking_finish_multi(
                        client, *static_cast<MultiExecState*>(op.multi_state()), notifications);
                    latency_multi_retire(*loop, client, op);
                } else if (__builtin_expect(op.has_notify_state(), false)) {
                    notifications = notify_take_batch(op);
                }
                if (__builtin_expect(notifications != nullptr, false))
                    notify_retire_batch_entry(*loop, notifications, client.id());
                if (was_blocked && !client.blocked()) {
                    // A blocking wait is timeout-exempt, so its parked duration cannot become the
                    // idle age the first cron pass sees after retirement. The socket send refresh is
                    // too late: cron runs later in this same IO pass, before its CQE can arrive.
                    client.set_last_interaction_s(loop->cached_now_s_);
                    // One-shot test synchronizer: make that vulnerable retirement -> cron ordering
                    // deterministic. Production never arms it, and the blocking path is already cold.
                    if (loop->srv_->debug_blocking_timeout_reap_take())
                        loop->client_cron_beat_ms_ = 0;
                }
            },
            srv_->client_obuf_armed_ptr(), this,
            [](void* ctx, Client& client) {
                return static_cast<IoLoop*>(ctx)->client_obuf_check(&client, true);
            },
            &cached_now_s_, &self_->sig());
        wb_.bind_plain_hold([](void* ctx, Client& client) {
            auto* loop = static_cast<IoLoop*>(ctx);
            auto& rob = client.rob();
#if TOMO_STRICT_BUILD
            if (rob.plain_hold().live())
#endif
            loop->scatter_pool_.plain_hold_retire(*loop->srv_, rob.plain_hold(), rob.flush_id(),
                                                  rob.quiesced(), loop->self_->id());
#if TOMO_STRICT_BUILD
            order::wake_retired(loop->srv_->strict_iop(), client, loop->self_->id());
#endif
        });
        wb_.set_cold_send_classification(false);  // O1 submits at the ordinary IO boundary.
        initialized_ = true;
        return dormant || activate();
    }

    ~IoLoop() {
        if (self_) pubsub_shutdown_events();
        fliplisten_shutdown();
        if (listen_fd_ >= 0) close_listener(listen_fd_);
        if (tls_listen_fd_ >= 0) close_listener(tls_listen_fd_);
        if (unix_listen_fd_ >= 0) ::close(unix_listen_fd_);
        multi_shutdown_entry(*this);
        shutdown_clients_after_join();
    }

    // Coordinator only, after all workers join. The normal two-pass reaper is
    // insufficient once no future pass can consume its queue or kernel pins.
    void shutdown_clients_after_join();
    void shutdown_on_issuer();
    // Coordinator only, after all workers join and before the stores release their atomic
    // records: drop the PIN references of cross-owner script activations abandoned between their
    // PIN and UNPIN waves. Defined in shutdown.cc, like the two members above.
    static void shutdown_release_abandoned_script_pins(Server& srv);
    // Worker-stack guard borrowing this loop; runs issuer-side shutdown before the worker
    // exits. The loop must outlive the guard. It owns no client and publishes no state itself.
    struct ShutdownOnIssuer {
        IoLoop& loop;
        ~ShutdownOnIssuer() { loop.shutdown_on_issuer(); }
    };

    static int make_reuseport_listener(const char* addr, uint16_t port, uint32_t backlog = 511,
                                       bool defer_accept = false, int incoming_cpu = -1) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
        if (defer_accept) setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &one, sizeof(one));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        if (::inet_pton(AF_INET, addr, &sa.sin_addr) != 1) {
            ::close(fd);
            return -1;
        }
        if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
            ::close(fd);
            return -1;
        }
        if ((incoming_cpu < 0 ? ::listen(fd, static_cast<int>(backlog))
                              : napi_listen(fd, static_cast<int>(backlog), incoming_cpu)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    void close_listener(int fd) {
        if (srv_ && srv_->cfg().net_incoming_cpu) napi_close_listener(fd);
        else ::close(fd);
    }

    Ring& ring() { return ring_; }

    // Boot-only listener transfer. Persistence loading and IoLoop allocation/init can therefore
    // complete before the AF_UNIX pathname starts accepting. The caller retains fd ownership on
    // failure and releases it only after this method succeeds.
    bool attach_listener(int fd) {
        if (fd < 0 || !initialized_ || active_role_ || prepared_role_ || unix_listen_fd_ >= 0)
            return false;
        unix_listen_fd_ = fd;
        return true;
    }

    // Epoll can allocate kernel registration state. Reserve the actual destination registration
    // while the source still owns the connection; destination readiness events are owner-checked
    // and ignored until commit. io_uring has no per-fd destination registration to reserve.
    bool prepare_client_registration(Client* client) {
        return !epoll_ || ep_.add(client->fd(), EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
                                  ur_tag(UrKind::Recv, client));
    }
    void cancel_client_registration(Client* client) {
        if (epoll_ && !ep_.del(client->fd())) std::abort();
    }

    bool activate() {
        if (!initialized_) return false;
        refresh_save_cron_writer();
#if TOMO_SPLIT_BUILD
        // An IO tenure that begins inside a live FLIP (EX -> IO, after the role store) holds its
        // closes until that FLIP retires, like every IO that acknowledged IoDrain: RoleReady and
        // completion compare its transferred connections with its quota exactly.
        flip_close_pin_ = flip_stage_holds_closes(srv_->flip_stage());
#endif
        if (active_role_) {
            self_->set_ring(&ring_);
            self_->set_wb_engine(&wb_);
            return true;
        }
        if (!prepare_activation()) return false;
        accept_quiescing_ = accepts_paused();
#if TOMO_SPLIT_BUILD
        if (accept_quiescing_) fliplisten_install();
#endif
        accept_cancel_submitted_ = tls_accept_cancel_submitted_ = false;
        self_->set_ring(&ring_);
        self_->set_wb_engine(&wb_);
        active_role_ = true;
        return true;
    }

    // Prepare every fallible role-tenure resource while the thread is still an EX owner and no
    // connection or bucket ownership edge has occurred. ExLoop invokes this through ThreadCtx's
    // type-erased role hook on the physical thread that owns this IoLoop.
    bool prepare_activation() {
        if (!initialized_) return false;
        // The request-side hook only reserves shared cold storage on an active
        // IO. It never mutates that physical owner's ring or tenure.
        if (active_role_) {
#if TOMO_SPLIT_BUILD
            std::string error;
            return fliplisten_reserve(*srv_, error);
#else
            return true;  // no FLIP listener hand-off to reserve (tomokv-split only)
#endif
        }
        if (prepared_role_) return true;
#if TOMO_SPLIT_BUILD
        if (accepts_paused()) return fliplisten_prepare_activation();
#endif
        auto fail = [&]() {
            if (listen_fd_ >= 0) {
                close_listener(listen_fd_);
                listen_fd_ = -1;
            }
            if (tls_listen_fd_ >= 0) {
                close_listener(tls_listen_fd_);
                tls_listen_fd_ = -1;
            }
            prepared_role_ = false;
            return false;
        };
        accept_generation_++;
        if (configured_port_ && listen_fd_ < 0) {
            listen_fd_ = make_reuseport_listener(srv_->cfg().bind_addr, configured_port_,
                                                 srv_->cfg().tcp_backlog, false,
                                                 srv_->cfg().net_incoming_cpu ? self_->cpu() : -1);
            if (listen_fd_ < 0) return fail();
        }
        if (tls_context_ && tls_listen_fd_ < 0) {
            tls_listen_fd_ = make_reuseport_listener(srv_->cfg().bind_addr, srv_->cfg().tls_port,
                                                     srv_->cfg().tcp_backlog, true,
                                                     srv_->cfg().net_incoming_cpu ? self_->cpu() : -1);
            if (tls_listen_fd_ < 0) return fail();
        }
        if (epoll_ && !register_epoll_listeners()) return fail();
        if (srv_->aof().configured() && !aof_bound_) {
            std::string error;
            if (!srv_->aof().bind_writer(*self_, ring_, error)) {
                std::fprintf(stderr, "AOF writer init failed: %s\n", error.c_str());
                return fail();
            }
            aof_bound_ = true;
        }
        prepared_role_ = true;
        return true;
    }

    void cancel_prepared_activation() {
        if (active_role_) return;
#if TOMO_SPLIT_BUILD
        fliplisten_cancel_activation();
#endif
        prepared_role_ = false;
    }

    void deactivate() {
        if (!active_role_) return;
        if (!self_->clients().empty() || !client_migrations_.empty()) std::abort();
        // Channel homes are members of the live IO set. A thread leaving that set retires its
        // owner-local indexes here; every new/surviving IO rebuilds the next epoch in RoleReady.
        pubsub_clear_home_indexes();
        // ClientCommit installed the listeners on surviving IO rings. Closing a listener
        // here would destroy its accept/SYN queues; only process shutdown closes one.
        if (unix_listen_fd_ >= 0 || listen_fd_ >= 0 || tls_listen_fd_ >= 0) std::abort();
        accept_generation_++;  // makes any late multishot CQE recognisably stale
        accept_cancel_submitted_ = tls_accept_cancel_submitted_ = false;
        active_role_ = false;
        prepared_role_ = false;
    }

    // Called only on this loop's physical thread by the migration control lane. The public split
    // keeps preflight (no state change) distinct from request (source remains owner until an async
    // recv cancellation has acknowledged that the old ring released Client*).
    bool client_transfer_ready(Client* client, uint32_t destination, std::string& error,
                               bool hold_for_commit = false) const {
        if (!client || destination >= srv_->nthreads() || destination == self_->id()) {
            error = "invalid client transfer owner";
            return false;
        }
        if (client->ifid_thread() != self_->id() || client->dead() || client->closing()) {
            error = "connection is not live on the source IO thread";
            return false;
        }
        if (script_busy_pending(client)) {
            error = "connection has deferred script-busy transport events";
            return false;
        }
        uint32_t directory_owner = UINT32_MAX;
        if (!command_client_directory_find(client->id(), directory_owner) ||
            directory_owner != self_->id()) {
            error = "connection directory is not owned by the source IO thread";
            return false;
        }
        if (client->is_tls()) {
            error = "TLS connection has owner-local engine state";
            return false;
        }
        // A multishot receive that ended with EOF behind parked bytes owes receive_fin here.
        if (receive_eof_pending(client) || (client->msr_flags() & Client::kMsrEof)) {
            error = "connection is draining its end of stream";
            return false;
        }
        const auto protocol_idle = [&] {
#if TOMO_SPLIT_BUILD
            if (hold_for_commit && flip_output_held(client)) return client->flip_held_output_idle();
            return hold_for_commit ? client->flip_migration_protocol_idle()
                                   : client->migration_protocol_idle();
#else
            (void)hold_for_commit;  // only FLIP (tomokv-split) holds a transfer for its commit
            return client->migration_protocol_idle();
#endif
        };
        if (!protocol_idle()) {
            error = "connection ROB, reply, borrow, or owner-local protocol state is busy";
            return false;
        }
        if (!wb_.migration_ready(*client)) {
            error = "connection has a deferred out-of-band frame";
            return false;
        }
        if (!climon_migration_ready(client)) {
            error = "connection has transient CLIENT/MONITOR/TRACKING state";
            return false;
        }
        if (!client_executor_quiesced(client) || !protocol_idle()) {
            error = "connection has an unfinished executor completion";
            return false;
        }
        return true;
    }

    bool prepare_client_transfer_capacity(uint32_t incoming) {
        try {
            self_->clients().reserve(self_->clients().size() + incoming);
            active_.v.reserve(active_.v.size() + incoming);
            pubsub_local_.reserve(pubsub_local_.size() + incoming);
            climon_conn_.reserve(climon_conn_.size() + incoming);
        } catch (const std::bad_alloc&) {
            return false;
        }
        return self_->reserve_wb_slots(incoming) && command_client_migration_reserve(incoming);
    }

    bool request_client_transfer(Client* client, uint32_t destination, std::string& error) {
        return epoll_ ? request_client_transfer_impl<true>(client, destination, false, error)
                      : request_client_transfer_impl<false>(client, destination, false, error);
    }

    bool prepare_client_transfer(Client* client, uint32_t destination, std::string& error) {
        return epoll_ ? request_client_transfer_impl<true>(client, destination, true, error)
                      : request_client_transfer_impl<false>(client, destination, true, error);
    }

    bool reserve_client_transfer_state(uint32_t count) {
        try {
            client_migrations_.reserve(client_migrations_.size() + count);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool client_transfers_idle() const { return client_migrations_.empty(); }
    bool client_transfers_prepared() const {
        for (const auto& migration : client_migrations_)
            if (!migration.prepared) return false;
        return true;
    }
    void commit_prepared_client_transfers() {
        if (epoll_)
            commit_prepared_client_transfers_impl<true>();
        else
            commit_prepared_client_transfers_impl<false>();
    }
    void cancel_prepared_client_transfers() {
        if (epoll_)
            cancel_prepared_client_transfers_impl<true>();
        else
            cancel_prepared_client_transfers_impl<false>();
    }
    uint64_t client_transfer_failures() const { return client_transfer_failures_; }

    // ---- epoll engine: registration -----------------------------------------------------------
    // Everything that will ever be waited on is registered ONCE here. Listeners are
    // level-triggered on purpose: a listener that we stop accepting from (maxclients reached, a
    // failed Client allocation) must keep telling us there is a backlog, and an edge we consumed
    // and could not act on would be gone. Connections are edge-triggered for the opposite reason --
    // see net/epoll.h. The doorbell eventfd is level-triggered and drained explicitly.
    bool init_epoll() {
        if (!ep_.init()) return false;
        // The cross-thread doorbell exists for the lifetime of the physical thread. Role-tenure
        // listeners are added by activate() and removed by close() in deactivate().
        if (ring_.wake_fd() < 0) return false;
        if (!ep_.add(ring_.wake_fd(), EPOLLIN, ur_tag(UrKind::Wake, nullptr))) return false;
        const int database_fd = srv_->databases().wake_fd(self_->id());
        if (database_fd >= 0 &&
            !ep_.add(database_fd, EPOLLIN, ur_tag(UrKind::DatabaseWake, nullptr)))
            return false;
        return ring_.shutdown_fd() < 0 ||
               ep_.add(ring_.shutdown_fd(), EPOLLIN, ur_tag(UrKind::Shutdown, nullptr));
    }

    bool register_epoll_listeners() {
        auto add_listener = [&](int fd, UrKind kind) {
            if (fd < 0) return true;
            if (!set_nonblocking(fd)) return false;
            return ep_.add(fd, EPOLLIN, ur_tag(kind, nullptr));
        };
        if (!add_listener(listen_fd_, UrKind::Accept)) return false;
        if (!add_listener(tls_listen_fd_, UrKind::TlsAccept)) return false;
        if (!add_listener(unix_listen_fd_, UrKind::UnixAccept)) return false;
        return true;
    }

#if TOMO_SPLIT_BUILD  // split-role IO loop entries (tomokv-split)
    // Choose the split-loop specialization once per role entry. Template arguments select
    // Unix listeners, TLS listeners, and epoll versus io_uring, keeping those engine/shape
    // branches outside per-operation dispatch. Notification handlers follow the same principle:
    // parse_and_dispatch selects CommandSpec::handler_notify shadow rows (cmd/command.h)
    // from the per-batch notify_armed_ cache.
    void run_split() {
        const bool has_unix =
            unix_listen_fd_ >= 0 || (srv_->cfg().unixsocket && *srv_->cfg().unixsocket) ||
            srv_->cfg().accept_balance != 0;
        if (epoll_) {
            if (tls_context_) {
                if (has_unix)
                    run_loop<true, true, true, false>();
                else
                    run_loop<false, true, true, false>();
            } else {
                if (has_unix)
                    run_loop<true, false, true, false>();
                else
                    run_loop<false, false, true, false>();
            }
            return;
        }
        if (tls_context_) {
            if (has_unix)
                run_loop<true, true, false, false>();
            else
                run_loop<false, true, false, false>();
        } else {
            if (has_unix)
                run_loop<true, false, false, false>();
            else
                run_loop<false, false, false, false>();
        }
    }

    void run() {
        // This is a split-role entry, including after FLIP. It has no R7 arm.
        run_split();
    }

#endif
    void bind_fused_executor(FusedExLoop* executor) { fused_executor_ = executor; }

    // Even with empty inboxes and no new CQEs, IO may owe a buffered
    // parse, reply or ring entry. Epoll needs a poll to see socket input.
    bool r7_held_io_busy() const {
        return g_ring_epoll_mode || receive_work_pending_ || !capacity_waiters_.empty() ||
               !pending_serve_.empty() || ring_.buffered_completion_ready() ||
               ring_.completion_service_needed();
    }

    void fused_executor_completion(Client* client) {
        if (!client || client->dead()) return;
        // A completion notice also drives blocked/scatter continuations. WB's
        // prefix filter must never suppress that scheduling edge.
        mark_active(client);
        if (wblat::local && !wblat::local->news(*client, wblat::CompletionNews)) return;
        enqueue_serve(client);
    }

    void run_fused();

private:
    friend struct NetcmdRegression;
    void refresh_age_sampling() {
        const uint32_t wanted = srv_->effective_age_sample_rate();
        if (wanted == age_sample_rate_cached_) return;
        age_sample_rate_cached_ = wanted;
        age_signals_armed_ = wanted != 0;
        self_->sig().configure_age_sampling(wanted);
        if (!wanted) {
            rob_head_ages_.clear();
            rob_head_ages_.rehash(0);
        }
    }

    enum class DispatchResult : uint8_t {
        Progress,
        NeedInput,
        Error,
        Closed,
    };

    // Cold owner-managed re-entry state; IoLoop has no locked layout. These vectors
    // retain readiness/EOF events without running control or teardown in a Lua hook.
    uint64_t script_busy_generation_ = 0;
    std::unordered_map<Client*, uint64_t> script_busy_first_;
    bool script_busy_active_ = false;
    // H1 candidate: the Server's process-wide busy word (a static zero until init binds it, so
    // serverless fixtures that never call init read "no script busy").
    inline static const std::atomic<uint64_t> kNoScriptBusy{0};
    const std::atomic<uint64_t>* script_busy_global_ = &kNoScriptBusy;
    Client* script_busy_client_ = nullptr;
    bool script_busy_function_ = false;
    std::vector<epoll_event> script_busy_epoll_;
    std::vector<std::pair<Client*, bool>> script_busy_ends_;
    std::vector<std::pair<Client*, bool>> script_busy_closes_;
    std::deque<Client*> script_busy_client_posts_;
#include "script_busy.inc"
#include "recv_multishot.inc"

    // Source-IO transfer record. Borrows client until the owner edge; owns rollback fd,
    // catalog/routing allocations, and destination registration until commit or cancellation
    // explicitly consumes them. It is not RAII cleanup. The source keeps the client alive
    // until the original receive releases its kernel pointer; failed preparation rolls back.
    struct ClientMigration {
        Client* client = nullptr;
        uint32_t destination = 0;
        bool cancel_submitted = false;
        bool hold_for_commit = false;
        bool prepared = false;
        bool destination_registered = false;
        int source_backup_fd = -1;
        void* catalog = nullptr;
        void* routing = nullptr;
    };

    friend bool multi_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
#if TOMO_STRICT_BUILD
    friend bool strict_read_dispatch_entry(IoLoop&, Client&, Op&, uint32_t); TOMO_STRICT_LEAN_FRIENDS
#endif
    template <bool IofusedPrivateQueue>
    friend bool multi_dispatch_entry_impl(IoLoop&, Client&, Op&, uint32_t);
    friend bool auth_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
    friend bool acl_dispatch_entry(IoLoop&, Client&, Op&, uint32_t, uint8_t);
    friend bool acl_finish_dispatch_denial(IoLoop&, Client&, Op&, uint32_t, AclDeniedReason,
                                           uint32_t);
    friend void acl_command_entry(IoLoop&, Client&, Op&);
    friend void acl_broadcast_user_change(IoLoop&, uint32_t, const AclPerm*, bool);
    friend void multi_retire_entry(IoLoop&, Client&, Op&);
    friend bool multi_exec_io_commands(IoLoop&, MultiExecState&);
    friend uint32_t multi_owner_pass_entry(IoLoop&);
    friend uint32_t xshard_flush_snapshot_progress(Server&, ThreadCtx&);
    template <bool IofusedPrivateQueue>
    friend uint32_t multi_owner_pass_entry_impl(IoLoop&);
    friend uint32_t multi_owner_reap_entry(IoLoop&);
    friend void multi_close_entry(IoLoop&, Client&);
    friend void multi_shutdown_entry(IoLoop&);
    friend void notify_retire_batch_entry(IoLoop&, NotifyBatch*, uint64_t);
#include "pubsub.inc"

    // Run an IO tenure on self_'s physical worker until stop or a role change. HasUnix/HasTls
    // select listener support; kEp selects socket readiness; Fused permits local owner work;
    // Requires initialized transport and the matching fused executor when that path is enabled.
    // Owns client queues during the tenure. Publish read-local epochs before foreign probes and
    // park the publication before waiting; arm_blocked plus inbound rechecks prevents lost wakes.
    // Queue/SQE pressure is retried on later passes; idle waits are bounded. Exit parks read-local
    // state and drains deferred closes, while the shutdown guards own final issuer/join teardown.
    /* TOMO_TOOL_FUNCTION run_loop */
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND run_loop */ run_loop() {
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_loop_scope(self_->id(), nullptr);
#endif
        struct BusyBinding {
            BusyBinding(IoLoop* loop) {
                script_bind_busy_pass(loop, [](void* raw, Op* op, bool function, uint64_t generation) {
                    static_cast<IoLoop*>(raw)->script_busy_connections<kEp>(op, function, generation);
                });
            }
            ~BusyBinding() { script_bind_busy_pass(nullptr, nullptr); }
        } busy_binding(this);
        // Phase 1: bind tenure state, read-local publication, and listener receives.
        LoopSignals& sig = self_->sig();
        IoTenure tenure(sig);
        Ring::RegisteredFd registered_io(Fused ? &ring_ : nullptr);
        Ring::RegisteredFd registered_ex(
            Fused && fused_executor_ ? &fused_executor_->ring() : nullptr);
        // Thread identity is fixed for this run. Hoist hint addressing out of
        // both boundaries rather than rediscovering it through the executor.
        const auto* const owner_bell = &fused_owner_bells[self_->id()];
        wb_rule::IdleWindow wb_idle;
        wb_rule::LatencyWindow wb_latency;
        auto* const wb_groups = srv_->wb_group_thread(self_->id());
        wblat::Binding wb_binding(wb_groups);
        wb_group_bind();
        Server::DebugSleepWorker sleep_worker(srv_->debug_sleep_coordinator(), self_->id());
        if constexpr (Fused) {
            if (srv_->read_local_enabled()) {
                // Resume BEFORE sampling the epoch, as at the network-wait boundary.
                if (ThreadCtx::read_local_publication_parked(self_->read_local_publication()))
                    self_->resume_read_local_tick();
                self_->publish_read_local_tick(srv_->read_local_epoch());
                self_->set_read_local_lane_active(true);
            }
        }
        if constexpr (!kEp) {
            if (listen_fd_ >= 0) arm_accept(UrKind::Accept);
            if constexpr (HasTls) arm_accept(UrKind::TlsAccept);
            if constexpr (HasUnix)
                if (unix_listen_fd_ >= 0) arm_accept(UrKind::UnixAccept);
        }
        while (!self_->stop_flag().load(std::memory_order_relaxed) && self_->role() == Role::Ifid) {
            PassRequestWindow request_window;
            // Phase 2: snapshot pass controls and reclaim clients past their grace steps.
            srv_->debug_sleep_poll(self_->id());
            const uint64_t pass_ns = tenure.pass();
            if (wb_groups) wb_groups->pass(pass_ns);
            wb_clock_ = {pass_ns / 1000, wb_groups ? uint16_t{0} : wb_latency.bound_us(), false, UINT32_MAX,
                         wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 ? &wb_latency : nullptr};
            Server::DatabaseWorkScope database_work(*srv_, self_->id());
#ifdef TOMO_MDBQSBR_TEST
            if (DatabaseMapTestHooks::loop_pass) {
                DatabaseMapTestHooks::loop_pass(*srv_, *self_, 0);
                continue;
            }
#endif
            /* TOMO_TOOL_BIND lb_pass_begin */
            lb_pass_begin();    // one shared pause snapshot before any connection parsing
            flip_pass_begin();  // one acquire before any parser or cron in this IO pass
            refresh_notify_config();
            // One relaxed (unordered) load of the shared feature mask per IO batch;
            // per-operation hooks use the cached armed decision.
            if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_, false))
                climon_refresh_armed();
            const bool pause_armed = climon_pause_armed();
            const bool client_cron_armed = !flip_dispatch_paused() && srv_->client_cron_armed();
            const bool client_lb_signal_armed = client_lb_signal_armed_;
            // The elected IO checks periodic saves on the one-second beat and signal stops
            // every pass, so a signal request does not wait for the next save-cron deadline.
            // Election is private: never read Placement's mutable vectors on a hot pass.
            const bool save_cron_armed = !flip_dispatch_paused() && save_cron_writer_;
            const bool client_cron_newly_armed = client_cron_armed && !client_cron_was_armed_;
            if (!client_cron_armed && __builtin_expect(client_cron_was_armed_, false)) {
                // Turning the last client cron consumer off also retires output accounting once.
                // The disabled write-back specialization then has no per-serve cleanup branch.
                for (Client* c : self_->clients()) c->stop_obuf_tracking();
            }
            client_cron_was_armed_ = client_cron_armed;
            sig.iterations++;
            if constexpr (Fused) fused_executor_->long_yield_begin_rotation();
            reap_dead();  // free clients dead for a full iteration -- see close_client
            scatter_pool_.reap_deferred();

            uint32_t did = 0;
            uint32_t wb_completions = 0;
            {
                // The pass-boundary clock is already sampled. Reuse that same cut for
                // every monotonic millisecond consumer instead of issuing separate clock_gettime
                // reads for pause, cron and WAIT. A pass is microseconds; their public granularity
                // is milliseconds or seconds.
                bool pass_time_cached = pause_armed || client_cron_armed || save_cron_armed ||
                                        client_lb_signal_armed || lb_controller_armed_ ||
                                        !deferred_timers_.empty();
                if (__builtin_expect(pass_time_cached, true)) {
                    cached_now_ms_ = pass_ns / 1000000ull;
                    cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                }
                if (__builtin_expect(pause_armed && cached_now_ms_ >= climon_pause_deadline_ms_,
                                     false))
                    climon_release_pause();
                if (client_cron_newly_armed) {
                    for (Client* c : self_->clients()) c->set_last_interaction_s(cached_now_s_);
                    client_cron_beat_ms_ = cached_now_ms_;
                }
                if (self_->sample_depth(pass_ns / 1000)) {
                    // CLOCK_THREAD_CPUTIME_ID can require a real syscall. cpu_ns is diagnostic
                    // only (model demand uses wall-idle; physical placement uses busy/idle), so sample it
                    // on the 100us signal beat instead of every hot pass.
                    sig.cpu_ns = thread_cpu_ns();
                    refresh_age_sampling();
                    if (age_signals_armed_) sample_rob_head_age(sig.cached_now_us);
                }
                // Phase 3: drain transport, migrations, owner work, and reply retirement.
                // A dropped accept re-arm means the server stops taking connections entirely, so it
                // is retried every pass until it lands.
                if constexpr (!kEp) {
                    if (accept_pending_) fliplisten_retry_accept(UrKind::Accept);
                    if constexpr (HasTls)
                        if (tls_accept_pending_) arm_accept(UrKind::TlsAccept);
                    if constexpr (HasUnix)
                        if (unix_accept_pending_) arm_accept(UrKind::UnixAccept);
                }
                // BUGS9: frames refused for capacity retry, oldest first, before this pass's receive
                // completions parse fresh frames (capacity_wait.inc).
                if (__builtin_expect(!capacity_waiters_.empty(), false))
                    did += capacity_wait_retry([this](Client* c) {
                        if constexpr (HasTls)
                            if (c->is_tls()) return parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
                        return parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
                    });
                {
                    // In epoll mode this drains the doorbell mailbox instead of a CQ ring; the tag
                    // stream, and therefore this switch, is identical. See uring.h.
                    did += ring_.for_each_cqe(
                        [&](io_uring_cqe* cqe) { on_cqe<HasTls, kEp, Fused>(cqe); });
                    if constexpr (!kEp) {
                        msr_publish();  // returned provided buffers, one store
                        if (recv_ring_controls[self_->id()]) msr_ring_pass(pass_ns);
                    }
                    if constexpr (kEp) did += epoll_pass<HasUnix, HasTls, Fused>(0);
                }
                did += service_client_migrations<kEp>();
                did += drain_client_transfers<kEp>();
                did += scatter_pool_.refresh_snapshot_floor(*srv_, self_->id());
                if constexpr (HasUnix) did += flush_handoffs();
                if constexpr (Fused) {
                    if (owner_bell->runnable.load(std::memory_order_relaxed))
                        did += fused_executor_->fused_owner_turn();
                }
                did += multi_owner_pass_entry(*this);
                if (aof_writer_bound()) did += srv_->aof().writer_pass(*self_, ring_);
                if (snapshot_writer_bound()) did += srv_->snapshot().writer_pass(*self_, ring_);
                if (__builtin_expect(!deferred_timers_.empty(), false)) {
                    // CQ processing above may have created the first timer after the prologue.
                    if (!pass_time_cached) {
                        cached_now_ms_ = pass_ns / 1000000ull;
                        cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                        pass_time_cached = true;
                    }
                    did += deferred_timer_pass(cached_now_ms_);
                }
                did += flush_borrow_releases();
                if constexpr (Fused) {
                    if (__builtin_expect(!routing_forward_.empty(), false))
                        client_routing_cleanup_pass();
                    did += flush_ready<HasTls, kEp, true, HasUnix, false>();
                } else {
                    wb_completions = collect_retire_work<HasUnix, kEp>();
                    did += wb_completions;
                    if (__builtin_expect(!routing_forward_.empty(), false))
                        client_routing_cleanup_pass();
                    did += flush_ready<HasTls, kEp>();
                }
                if constexpr (Fused)
                    did += fused_executor_->long_yield_owner_service([](void* context) {
                        auto& loop = *static_cast<IoLoop*>(context);
                        return loop.self_->long_yield_inbound_ready(true) || loop.ring_.long_yield_completion_ready();
                    }, this, &ring_
#ifdef TOMO_SIGNALACCT_WITNESS
                    , [](void* witness) { static_cast<IoTenure<>*>(witness)->did_submit(); }, &tenure
#endif
                    );
                if constexpr (Fused) {
                    if (owner_bell->runnable.load(std::memory_order_relaxed))
                        did += fused_executor_->fused_owner_turn();
                }
                // Phase 4: advance role/load control and deadline-driven maintenance.
                did += flip_control_pass<kEp>();
                if (__builtin_expect(
                        client_lb_signal_armed && cached_now_ms_ >= lb_client_signal_beat_ms_,
                        false)) {
                    did += lb_client_signal_pass();
                    lb_client_signal_beat_ms_ = cached_now_ms_ + 1000;
                }
                did += /* TOMO_TOOL_BIND lb_control_pass */ lb_control_pass();
                did += lb_wake_all_pass();
                if (__builtin_expect(client_cron_armed && cached_now_ms_ >= client_cron_beat_ms_,
                                     false)) {
                    const uint32_t hz = srv_->client_hz();
                    did += client_cron_pass(hz);
                    client_cron_beat_ms_ = cached_now_ms_ + 1000 / hz;
                }
                if (__builtin_expect(save_cron_armed && (srv_->signal_shutdown_pending() ||
                                                         cached_now_ms_ >= save_cron_beat_ms_),
                                     false)) {
                    did += srv_->save_cron_pass(*self_, ring_);
                    save_cron_beat_ms_ = cached_now_ms_ + 1000;
                }
            }
            if (wb_config_.policy == 1) wb_idle.observe(pass_ns, wb_clock_.completed);
            if constexpr (!Fused) {
                if (!did && wb_config_.policy == 1 && !pending_serve_.empty() && wb_idle.active(pass_ns))
                    did = 1;
            }
#if TOMO_STRICT_BUILD
            srv_->ord_poll(self_->id());
#endif
            // Phase 5: submit useful work, or sweep all clients before considering a park.
            // Flush prepared SQEs before looping. Recv re-arms and cross-ring wakes are
            // PREPARED during the work section but only reach the kernel on submit; taking
            // the busy path without submitting strands them in the SQ forever, and the peer
            // that is waiting on that wake never runs.
            if (did) {
                {
                    ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.did_submit();
#endif
                }
                continue;
            }

            // Nothing to do: declare intent to block, re-check (a producer may have pushed between
            // the last drain and the flag being set), then wait.
            // Mask-independent sweep before parking. The mask is a hint for the hot path; it must
            // not be the only thing that can find queued work, or one lost bit wedges a connection
            // forever. Runs only when this thread has already concluded it has nothing to do.
            IdleStats::note(srv_->idle_stats(self_->id()).empty_passes);
            uint32_t sweep_work = 0;
            // The sweep's resume visits recompute this: true iff a connection still holds a
            // frame the global atomic window refused (script_window_resume).
            self_->atomic_admission_state().credit_wait = false;
            sweep_work = sweep<HasUnix, HasTls, kEp, Fused>();
            if (sweep_work) {
                {
                    ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.sweep_submit();
#endif
                }
                continue;
            }

            // Phase 6: publish the park, recheck every wake source, then wait and resume.
            // Idle accounting includes publication, inbound recheck,
            // epoll callbacks, the wait, and resume/clear.
            Span idle(sig.idle_ns);
            if (wb_config_.policy == 1) wb_idle.park();
#if !TOMO_STRICT_BUILD
            if (!capacity_waiters_.empty()) capacity_batch_park();
#endif
            const unsigned wait_ms = idle_timeout_ms(idle.start_ns() / 1000);
            if constexpr (Fused) {
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->publish_read_local_parked(srv_->read_local_epoch());
            }
            self_->arm_blocked();
#if TOMO_STRICT_BUILD
            const bool order_pending = srv_->ord_prepare_park(self_->id());
#endif
            // Paired with SlowScope's seq_cst publication before its parked
            // check. Either this recheck sees a changed owner or its wake sees us.
            const bool wb_busy_ready = wb_groups && wb_groups->busy_changed();
            const bool local_io_ready = receive_work_pending_ || ring_.buffered_completion_ready();
            // Credit-doorbell waiter: retired window credit has no inbound-channel entry.
            // Publish this IO after arm_blocked(), then recheck; a retirement's
            // Server::atomic_credit_doorbell() rings it so credit need not wait for the park timeout.
            const bool credit_room =
                __builtin_expect(self_->atomic_admission_state().credit_wait, false) &&
                srv_->atomic_credit_wait_arm(self_->id());
            // Fused owners: recheck owned shards' blocking dirty flags after the
            // arm_blocked fence, so a producer's lost conditional wake does not strand a blocked
            // client until the timeout. Cold: gated on a blocked client existing anywhere.
            [[maybe_unused]] const bool blocking_owed =
                Fused && __builtin_expect(srv_->blocking_waiters() != 0, false) &&
                blocking_owner_dirty_pending(*self_);
            // The IO retry lane is a park predicate too. Its producers CAS the head (seq_cst) and
            // then wake only a parked IO; this load after arm_blocked() is the other Dekker half,
            // so either it sees the node or the producer sees parked_ set and rings.
            const bool retry_ready = __builtin_expect(
                srv_->multi_retry_lane(self_->id()).head.load(std::memory_order_seq_cst) != nullptr,
                false);
            if (retry_ready) multi_retry_lane_note_pending();
            if constexpr (kEp) {
                // The park. Same 50ms ceiling as the ring wait, and for the same reason: the stop
                // flag is only re-read at the top of the loop, so an unbounded block would make
                // shutdown depend on a connection arriving.
                if constexpr (Fused) {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !blocking_owed && !retry_ready &&
                        !fused_executor_->fused_owner_ready() &&
                        !self_->any_fused_inbound() &&
                        !fused_executor_->long_yield_park_pending()
#if TOMO_STRICT_BUILD
                        && !order_pending
#endif
                        ) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        epoll_pass<HasUnix, HasTls, Fused>(wait_ms);
                        database_work.resume();
                    }
                } else if (!wb_busy_ready && !local_io_ready && !credit_room && !retry_ready && !self_->any_io_inbound()) {
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.park();
#endif
                    IdleStats::note(srv_->idle_stats(self_->id()).parks);
                    database_work.park();
                    epoll_pass<HasUnix, HasTls, false>(wait_ms);
                    database_work.resume();
                }
            } else {
                if constexpr (Fused) {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !blocking_owed && !retry_ready &&
                        !fused_executor_->fused_owner_ready() &&
                        !self_->any_fused_inbound() &&
                        !fused_executor_->long_yield_park_pending()
#if TOMO_STRICT_BUILD
                        && !order_pending
#endif
                        ) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        ring_.submit_and_wait(1, wait_ms);
                        database_work.resume();
                    } else
                        ring_.submit_and_reap();
                } else {
                    if (!wb_busy_ready && !local_io_ready && !credit_room && !retry_ready && !self_->any_io_inbound()) {
#ifdef TOMO_SIGNALACCT_WITNESS
                        tenure.park();
#endif
                        IdleStats::note(srv_->idle_stats(self_->id()).parks);
                        database_work.park();
                        ring_.submit_and_wait(1, wait_ms);
                        database_work.resume();
                    } else
                        ring_.submit_and_reap();
                }
            }
            if constexpr (Fused) {
                // Become active conservatively before sampling the epoch. With the retirement RMW
                // and grace scan in the same seq-cst order, a reclaimer either sees this old tick
                // and waits or completed while we were parked; the epoch sample then acquires that
                // unlink before any later foreign slot probe.
                if (__builtin_expect(srv_->read_local_enabled(), false)) {
                    self_->resume_read_local_tick();
                    self_->publish_read_local_tick(srv_->read_local_epoch());
                }
            }
            self_->clear_blocked();
        }
        if constexpr (Fused) {
            if (fused_executor_) fused_executor_->long_yield_rotation(true);
        }
        // Phase 7: end the tenure, park read-local state, and finish deferred reclamation.
        const auto io_tenure = tenure.finish(self_->role() != Role::Ifid,
                                             self_->stop_flag().load(std::memory_order_relaxed));
        if constexpr (Fused) {
            // The read loop is over for this tenure. Teardown may take longer than another
            // owner's bounded retire queue can tolerate, but it performs no foreign store probe.
            if (srv_->read_local_enabled()) {
                self_->set_read_local_lane_active(false);
                self_->publish_read_local_parked(srv_->read_local_epoch());
            }
        }
        // Append after the read-local park: diagnostic allocation must not pin QSBR.
        srv_->record_io_tenure(self_->id(), io_tenure);
        // A close requested by the last pass's read/send path has no later flush_ready to drain it,
        // and an undrained entry would show up as a live connection in the shutdown accounting.
        if constexpr (kEp) {
            while (!epoll_closes_.empty()) {
                Client* victim = epoll_closes_.back();
                epoll_closes_.pop_back();
                epoll_close_now(victim);
            }
        }
        // The physical worker's AOF lifetime guard flushes its last owner state. The
        // writer continues draining until every physical worker has stopped posting.
        // The normal loop deliberately keeps a dead Client for two prologues so stale channel
        // entries cannot race its delete. At process shutdown all producers have observed the
        // shared stop flag and this IO owner is quiescent; finish those two deterministic grace
        // steps so TlsConn/SSL/BIO ownership is released before shutdown accounting is printed.
        reap_dead();
        reap_dead();
        wb_clock_.latency = nullptr;  // stack estimator ends with this IO tenure
    }

    // ---- submission -----------------------------------------------------------------------------
    void arm_accept(UrKind kind) {
        if (self_->role() != Role::Ifid || accept_quiescing_) return;
        const bool unix_socket = kind == UrKind::UnixAccept;
        const bool tls_socket = kind == UrKind::TlsAccept;
        io_uring_sqe* s = ring_.sqe();
        // sqe() can still return null when the submission queue is saturated. Writing through it
        // corrupts memory, and losing the accept re-arm silently stops the server taking
        // connections at all — so this is checked, counted, and retried on the next pass.
        if (!s) {
            self_->sig().sqe_starved++;
            if (unix_socket)
                unix_accept_pending_ = true;
            else if (tls_socket)
                tls_accept_pending_ = true;
            else
                accept_pending_ = true;
            return;
        }
        const int listener = unix_socket  ? unix_listen_fd_
                             : tls_socket ? tls_listen_fd_
                                          : listen_fd_;
        io_uring_prep_multishot_accept(s, listener, nullptr, nullptr, 0);
        s->user_data =
            ur_tag(kind, reinterpret_cast<void*>(static_cast<uintptr_t>(accept_generation_)));
        accept_armed_ref(kind) = true;
        if (unix_socket)
            unix_accept_pending_ = false;
        else if (tls_socket)
            tls_accept_pending_ = false;
        else
            accept_pending_ = false;
    }

    // ONE recv in flight per connection. While it is armed the kernel holds a raw pointer into the
    // read buffer, so nothing may move or realloc that buffer until the completion arrives.
    //
    // EPOLL READS THE SOCKET HERE INSTEAD. There is no submission to make, so the same call site
    // that "arms" a uring recv performs the recv itself, and recv_armed_ changes meaning to
    // "we reached EAGAIN, an edge is owed" (see net/epoll.h). Two consumers enforce lifetime
    // and progress: `stuck` in flush_ready keeps the connection active while the flag is false,
    // so a read stopped by buffer pressure is retried; safe_to_release refuses to free the
    // connection while the flag is true.
    uint64_t query_buffer_limit(const Client& c) const {
        return __builtin_expect(
                   (srv_->security_flags() & Server::kSecurityAuth) && !c.authenticated(), false)
                   ? std::min<uint64_t>(client_query_buffer_limit_, 1024 * 1024)
                   : client_query_buffer_limit_;
    }
    uint64_t queued_query_bytes(const Client& c) const {
        const auto* pass = pass_request_states[self_->id()].get();
        return (pass ? pass->queued(&c) : 0) +
               (__builtin_expect(c.multi_session() != nullptr, false) ? multi_session_query_bytes(c) : 0);
    }
    bool query_buffer_exceeded(const Client& c) const {
        return c.query_buffer_exceeded(query_buffer_limit(c), queued_query_bytes(c)) &&
               note_query_limit_disconnect_once(c);
    }
    [[gnu::noinline, gnu::cold]] bool note_query_limit_disconnect_once(const Client& c) const {
        // epoll defers teardown until its active-set walk ends; the same client can be
        // checked again by the parser before that close. Count the first close request only.
        if (c.closing() || c.dead()) return true;
        for (const Client* queued : epoll_closes_)
            if (queued == &c) return true;
        return note_query_limit_disconnect();
    }

    template <bool kEp>
    void arm_recv(Client* c) {
        if (__builtin_expect(script_busy_active_, false) &&
            (!script_busy_eligible(c) || c->rob().full())) return;
        if (c->recv_armed() || c->closing() || find_client_migration(c)) return;
        if constexpr (kEp) {
            epoll_recv(c);
            return;
        }
        // Multishot receive: one request stays armed across completions (recv_multishot.inc).
        // msr_arm returns true only for a connection in its single-shot state, which takes the
        // plain recv below.
        if (__builtin_expect(msr_on_, false) && c->msr_eligible() && !msr_arm(c)) return;
        size_t avail = 0;
        // may_grow ONLY at quiescence: realloc moves the buffer that every in-flight argv Slice
        // points into. See Conn::read_space.
        const bool may_grow = c->rob().quiesced();
        char* dst = c->read_space(kRbufInitial, avail, may_grow, proto_max_bulk_len_,
                                  query_buffer_limit(*c), queued_query_bytes(*c));
        if (!dst) return;  // no usable space yet: let the ROB drain first
        io_uring_sqe* s = ring_.sqe();
        if (!s) {
            self_->sig().sqe_starved++;
            receive_work_pending_ = true;
            return;
        }  // retried from flush_ready next pass
        io_uring_prep_recv(s, c->fd(), dst, avail, 0);
        s->user_data = ur_tag(UrKind::Recv, c);
        c->set_recv_armed(true);
    }

    // Read until the socket is drained, the buffer will not take more, or the connection ends.
    // Draining fully is the edge-triggered obligation; stopping early WITHOUT setting recv_armed_
    // is how we remember that no further edge is coming and that we owe ourselves a retry.
    // Bytes are committed but NOT parsed here: this runs inside flush_ready's walk over the active
    // set, and parse_and_dispatch can close connections (CLIENT KILL) whose removal from that set
    // would invalidate the walk's iterator. The pass's re-parse step consumes them.
    void epoll_recv(Client* c) {
        for (;;) {
            size_t avail = 0;
            char* dst = c->read_space(kRbufInitial, avail, c->rob().quiesced(), proto_max_bulk_len_,
                                      query_buffer_limit(*c), queued_query_bytes(*c));
            if (!dst) return;  // no usable space: stay un-armed so a later pass retries
            const ssize_t n = ::recv(c->fd(), dst, avail, MSG_DONTWAIT);
            if (n > 0) {
                self_->sig().epoll_recvs++;
                self_->sig().net_input_bytes.store(
                    self_->sig().net_input_bytes.load(std::memory_order_relaxed) +
                        static_cast<uint64_t>(n),
                    std::memory_order_relaxed);
                c->commit_read(static_cast<size_t>(n));
                if (query_buffer_exceeded(*c)) {
                    epoll_request_close(c);
                    return;
                }
                c->set_last_interaction_s(cached_now_s_);
                if (static_cast<size_t>(n) < avail) {
                    c->set_recv_armed(true);
                    return;
                }
                continue;  // filled the offer: there may be more behind it
            }
            if (n == 0) {
                if (c->is_tls()) receive_tls_end(c);
                else receive_fin(c, true);
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->set_recv_armed(true);
                return;
            }
            if (c->is_tls() && errno == EIO) receive_tls_end(c);
            else epoll_request_close(c);
            return;
        }
    }

    /* TOMO_TOOL_FUNCTION arm_tls_recv */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND arm_tls_recv */ arm_tls_recv(Client* c) {
        ScriptBusyTransportGuard busy_failure{*this, c};
        if (__builtin_expect(script_busy_active_, false) &&
            (!script_busy_eligible(c) || c->rob().full())) return;
        if (c->recv_armed() || c->closing()) return;
        TlsConn* tls = tls_engine(c);
        if (!tls || tls->input_ended || !tls->memory_bio()) return;
        // Any engine output is submitted before another socket read. This is the memory-BIO
        // flush-before-read rule that prevents WANT_READ from hiding a required write.
        if (tls->output_pending()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            if (tls->output_pending()) return;
        }
        // Ciphertext or decrypted plaintext already inside the engine must be drained before a
        // new zero-copy BIO reservation is pinned. Otherwise a ROB-full pipeline can arm an empty
        // socket recv while its next complete command is already waiting in OpenSSL, deadlocking
        // a request/response client until it happens to send unrelated bytes.
        if (tls->input_pending()) return;
        char* dst = nullptr;
        const int avail = tls->reserve_input(dst, kRbufInitial);
        if (avail <= 0) return;
        if constexpr (kEp) {
            const ssize_t n = ::recv(c->fd(), dst, static_cast<size_t>(avail), MSG_DONTWAIT);
            if (n > 0) {
                self_->sig().epoll_recvs++;
                on_tls_recv<kEp, Fused>(c, static_cast<int>(n));
                return;
            }
            tls->abandon_input();
            if (n == 0) {
                if (!tls->handshaking()) receive_tls_end(c);
                else epoll_request_close(c);
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                c->set_recv_armed(true);
                return;
            }
            epoll_request_close(c);
            return;
        } else {
            io_uring_sqe* s = ring_.sqe();
            if (!s) {
                tls->abandon_input();
                self_->sig().sqe_starved++;
                receive_work_pending_ = true;
                return;
            }
            io_uring_prep_recv(s, c->fd(), dst, static_cast<unsigned>(avail), 0);
            s->user_data = ur_tag(UrKind::TlsRecv, c);
            c->set_recv_armed(true);
        }
    }

    // Under epoll the readiness interest for a connection is armed once at accept and covers BOTH
    // directions permanently, so there is nothing to submit: recording the want on the TlsConn is
    // the whole operation, and the edge that satisfies it is already on its way. recv_armed_ is
    // still set for the same reason as the uring path -- it is what keeps the connection parked
    // instead of spinning drive_tls until the peer moves.
    template <bool kEp>
    void arm_tls_socket_poll(Client* c, TlsOp wanted) {
        if (c->closing()) return;
        TlsConn* tls = tls_engine(c);
        if (!tls || tls->poll_armed(wanted)) return;
        if constexpr (kEp) {
            tls->set_poll_armed(wanted, true);
            c->set_recv_armed(true);
            return;
        } else {
            io_uring_sqe* s = ring_.sqe();
            if (!s) {
                self_->sig().sqe_starved++;
                receive_work_pending_ = true;
                return;
            }
            const unsigned mask =
                (wanted == TlsOp::WantWrite ? POLLOUT : POLLIN) | POLLERR | POLLHUP | POLLRDHUP;
            io_uring_prep_poll_add(s, c->fd(), mask);
            s->user_data =
                ur_tag(wanted == TlsOp::WantWrite ? UrKind::TlsWritePoll : UrKind::TlsReadPoll, c);
            // The kernel-reference fence covers polls: a poll CQE names Client just like recv.
            tls->set_poll_armed(wanted, true);
            c->set_recv_armed(true);
        }
    }

    // Only the elected observer drains request edges: other workers must leave the wake
    // available even if its poll is between completion and rearm. Observe late writes here
    // even after shutdown_from_cron cleared the pending bit following a failed save.
    __attribute__((noinline)) void signal_shutdown_wake() {
        if (save_cron_writer_) signal_doorbell_consume_request();
    }

    // ---- epoll engine: the readiness pass -------------------------------------------------------
    //
    // What this does NOT do is as important as what it does: for a connection it records readiness
    // and puts the connection back in the active set, and nothing else. The actual recv, parse,
    // retire and send all happen in flush_ready, one frame up, exactly as they do under io_uring.
    // Two reasons. First, parse_and_dispatch can close OTHER connections (CLIENT KILL) and running
    // it from here, mid-event-array, would mean a Client is freed while a later epoll_event in the
    // same batch still names it. Second, keeping every state transition in one place is what makes
    // "epoll changes only how the thread waits" true rather than aspirational.
    // Consume readiness on this IO worker; ep_ and registrations must be initialized.
    // Only listeners admit clients here. Client events change readiness/active-set state,
    // not application parsing, because later events may still name a client. Skip foreign,
    // dead, installing or migrating clients. Timeout/error returns zero. Accepted connections,
    // wake/database/shutdown edges and client readiness count as progress, so the next pass
    // drains payloads that arrived after its earlier drain.
    /* TOMO_TOOL_FUNCTION epoll_pass */
    template <bool HasUnix, bool HasTls, bool Fused = false>
    uint32_t /* TOMO_TOOL_BIND epoll_pass */ epoll_pass(int timeout_ms) {
        std::vector<epoll_event> deferred;
        deferred.swap(script_busy_epoll_);
        const int n = ep_.wait(deferred.empty() ? timeout_ms : 0);
        if (n <= 0 && deferred.empty()) return 0;
        self_->sig().epoll_events += static_cast<uint64_t>(n);
        uint32_t work = 0;
        for (size_t i = 0; i < size_t(n) + deferred.size(); i++) {
            const epoll_event& ev = i < deferred.size() ? deferred[i] : ep_.event(i - deferred.size());
            switch (ur_kind(ev.data.u64)) {
                case UrKind::Accept:
                    work += epoll_accept<true, Fused>(UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    if constexpr (HasTls) work += epoll_accept<true, Fused>(UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    if constexpr (HasUnix) work += epoll_accept<true, Fused>(UrKind::UnixAccept);
                    break;
                case UrKind::Wake:
                    // Drain the level-triggered doorbell so it cannot report the same edge every pass.
                    // Count the wake as work: a producer posts its mailbox payload before ringing, but
                    // this pass drains the mailbox before reaching epoll. A payload arriving between
                    // those drains still needs another pass even after this bell is consumed. Otherwise
                    // the loop could park until the bounded timeout with a queued, already-rung payload.
                    ring_.drain_wake_fd();
                    self_->sig().wakes_recv++;
                    work++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    work++;
                    break;
                case UrKind::Shutdown:
                    signal_shutdown_wake();
                    work++;
                    break;
                case UrKind::Recv: {
                    Client* c = ur_ptr<Client>(ev.data.u64);
                    // During FLIP preflight the fd may already be registered here while source
                    // ownership is still live. Do not touch even a flag until the owner edge.
                    if (!c || c->ifid_thread() != self_->id() || c->dead() ||
                        c->wb_slot() == Client::kWbMigrationInstalling || find_client_migration(c))
                        break;
                    // EPOLLERR/EPOLLHUP are folded into the read side on purpose: the recv that
                    // follows returns 0 or the real errno, and close_client is then reached through
                    // the one path that already knows how to tear a connection down.
                    if ((ev.events & EPOLLRDHUP) && (!c->is_tls() || !tls_engine(c))) receive_fin(c, false);
                    if (ev.events & (EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP))
                        c->set_recv_armed(false);
                    if (ev.events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) enqueue_serve(c);
                    // A TLS connection parked on WANT_READ/WANT_WRITE recorded that want on its
                    // TlsConn (arm_tls_socket_poll has nothing to submit under this engine, since
                    // both directions are already armed). This edge is the answer to whichever want
                    // is outstanding, so retire BOTH and let drive_tls re-record what it still
                    // needs -- the same converge-by-retry the poll CQE gives the uring engine. A
                    // want left recorded would make arm_tls_socket_poll a no-op forever and park
                    // the handshake.
                    if constexpr (HasTls) {
                        if (TlsConn* tls = tls_slot_conn(c)) {
                            tls->set_poll_armed(TlsOp::WantRead, false);
                            tls->set_poll_armed(TlsOp::WantWrite, false);
                            c->set_recv_armed(false);
                        }
                    }
                    mark_active(c);
                    work++;
                    break;
                }
                default:
                    work += fliplisten_epoll(ev.data.u64);
                    break;
            }
        }
        return work;
    }

    // ---- completions ----------------------------------------------------------------------------
    template <bool kEp, bool ImmediateProgress = true, bool ClassifySend = false>
    void on_plain_send_cqe(io_uring_cqe* cqe) {
        Client* c = ur_ptr<Client>(cqe->user_data);
        if (c->dead()) {
            // sendmsg's msghdr/iovecs and borrowed payload remain live through this CQE.
            wb_.on_dead_send_complete(*c, cqe->res);
            return;
        }
        if (!wb_.on_send_complete<ImmediateProgress, ClassifySend>(*c, cqe->res))
            close_client(c);
        else if constexpr (!ImmediateProgress) {
            if (!c->nothing_to_write()) enqueue_serve(c);
            mark_active(c);
        }
    }

    template <bool kEp, bool ImmediateProgress = true, bool ClassifySend = false>
    void on_tls_send_cqe(io_uring_cqe* cqe) {
        Client* c = ur_ptr<Client>(cqe->user_data);
        TlsConn* tls = tls_engine(c);
        if (!tls) {
            close_client(c);
            return;
        }
        if (c->dead()) {
            wb_.on_dead_tls_send_complete(*c, *tls, cqe->res);
            return;
        }
        if (!wb_.on_tls_send_complete<ImmediateProgress, ClassifySend>(*c, *tls, cqe->res))
            close_client(c);
        else {
            if constexpr (!ImmediateProgress)
                if (!c->nothing_to_write() || tls->output_pending()) enqueue_serve(c);
            mark_active(c);
        }
    }

    // Dispatch one ring completion on its issuing IO worker, with template flags matching
    // the loop's transport/role. The CQE is borrowed for this call; tagged clients remain
    // alive through the receive/send/poll fences. Handlers release pins or transfer work,
    // close failed transports, and retain retryable submissions; this switch owns no queue.
    /* TOMO_TOOL_FUNCTION on_cqe */
    template <bool HasTls, bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_cqe */ on_cqe(io_uring_cqe* cqe) {
        constexpr bool ImmediateSendProgress = true;
        if constexpr (!HasTls) {
            // The no-TLS specialization dispatches only plain transport and shared control tags.
            switch (ur_kind(cqe->user_data)) {
                case UrKind::Accept:
                    on_accept<kEp, Fused>(cqe, UrKind::Accept);
                    break;
                case UrKind::UnixAccept:
                    on_accept<kEp, Fused>(cqe, UrKind::UnixAccept);
                    break;
                case UrKind::Recv:
                    on_recv<false, kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::RecvMulti:
                    if constexpr (!kEp) on_recv_multishot<Fused>(cqe);
                    break;
                case UrKind::Send:
                    on_plain_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::Wake:
                    self_->sig().wakes_recv++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    break;
                case UrKind::Shutdown:
                    if (!self_->stop_flag().load(std::memory_order_relaxed)) {
                        signal_shutdown_wake();
                        ring_.rearm_shutdown_poll();
                    }
                    break;
                case UrKind::SnapshotStart:
                    if constexpr (Fused)
                        fused_executor_->fused_snapshot_start(
                            ur_ptr<SnapshotManager>(cqe->user_data));
                    break;
                case UrKind::AofIo:
                    srv_->aof().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                               cqe->res);
                    break;
                case UrKind::SnapshotIo:
                    srv_->snapshot().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                                    cqe->res);
                    break;
                case UrKind::Close:
                    break;
                case UrKind::MigrateCancel:
                    break;
                case UrKind::TlsReadPoll:
                    break;
                case UrKind::TlsWritePoll:
                    break;
                default:
                    fliplisten_cqe(cqe);
                    break;
            }
        } else {
            switch (ur_kind(cqe->user_data)) {
                case UrKind::Accept:
                    on_accept<kEp, Fused>(cqe, UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    on_accept<kEp, Fused>(cqe, UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    on_accept<kEp, Fused>(cqe, UrKind::UnixAccept);
                    break;
                case UrKind::Recv:
                    on_recv<true, kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::RecvMulti:
                    if constexpr (!kEp) on_recv_multishot<Fused>(cqe);
                    break;
                case UrKind::TlsRecv:
                    on_tls_recv<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res);
                    break;
                case UrKind::Send:
                    on_plain_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::TlsSend:
                    on_tls_send_cqe<kEp, ImmediateSendProgress, false>(cqe);
                    break;
                case UrKind::TlsReadPoll:
                    on_tls_socket_poll<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res,
                                                   TlsOp::WantRead);
                    break;
                case UrKind::TlsWritePoll:
                    on_tls_socket_poll<kEp, Fused>(ur_ptr<Client>(cqe->user_data), cqe->res,
                                                   TlsOp::WantWrite);
                    break;
                case UrKind::Wake:
                    self_->sig().wakes_recv++;
                    break;
                case UrKind::DatabaseWake:
                    srv_->databases().consume_wake(self_->id(), ring_);
                    break;
                case UrKind::Shutdown:
                    if (!self_->stop_flag().load(std::memory_order_relaxed)) {
                        signal_shutdown_wake();
                        ring_.rearm_shutdown_poll();
                    }
                    break;
                case UrKind::SnapshotStart:
                    if constexpr (Fused)
                        fused_executor_->fused_snapshot_start(
                            ur_ptr<SnapshotManager>(cqe->user_data));
                    break;
                case UrKind::AofIo:
                    srv_->aof().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                               cqe->res);
                    break;
                case UrKind::SnapshotIo:
                    srv_->snapshot().on_io_complete(*self_, ring_, ur_ptr<void>(cqe->user_data),
                                                    cqe->res);
                    break;
                case UrKind::Close:
                    break;
                case UrKind::MigrateCancel:
                    break;
                default:
                    fliplisten_cqe(cqe);
                    break;
            }
        }
    }

    void rearm_accept(io_uring_cqe* cqe, UrKind kind) {
        if (!(cqe->flags & IORING_CQE_F_MORE)) {
            accept_armed_ref(kind) = false;
            self_->sig().accept_rearm++;
            arm_accept(kind);
        }
    }

    bool& accept_armed_ref(UrKind kind) {
        if (kind == UrKind::UnixAccept) return unix_accept_armed_;
        if (kind == UrKind::TlsAccept) return tls_accept_armed_;
        return accept_armed_;
    }

#if TOMO_SPLIT_BUILD
    bool accepts_quiesced() const { return fliplisten_quiet(); }
#endif

#if !TOMO_SPLIT_BUILD
    // Only a FLIP pauses accepts; database boundaries admit (see the split build's body below).
    static constexpr bool accepts_paused() { return false; }
#else
    bool accepts_paused() const {
        const FlipStage stage = srv_->flip_stage();
        // SWAPDB borrows the dispatch fence, but never converts an IO owner.
        // Closing accepts here resets a concurrent swapper before its first
        // command. Admit it normally; its unconsumed frames obey the
        // execution boundary, including after this IO acknowledged the drain.
        // Use one stage snapshot so admission cannot mix two transitions.
        if constexpr (!kSingleDatabase)
            if (stage >= FlipStage::DatabaseIoDrain && stage <= FlipStage::DatabaseRun)
                return false;
        return stage != FlipStage::Idle;
    }

    void quiesce_accepts_for_conversion() { fliplisten_quiesce(); }

    bool restore_accepts_after_rollback() {
        // Admission and rearming follow the rollback acknowledgement barrier.
        return accepts_quiesced();
    }
#endif

    /* TOMO_TOOL_FUNCTION on_accept */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_accept */ on_accept(io_uring_cqe* cqe, UrKind kind) {
        io_uring_cqe saved = *cqe;
        cqe = &saved;
        const uint64_t generation = reinterpret_cast<uintptr_t>(ur_ptr<void>(cqe->user_data));
        if (generation != accept_generation_ || self_->role() != Role::Ifid) {
            fliplisten_stale(cqe, kind);
            return;
        }
        if (cqe->res < 0) {
            // Report failed accepts: without the error a resource limit can look like a hung listener.
            self_->sig().accept_err++;
            if (cqe->res == -EMFILE || cqe->res == -ENFILE) {
                accept_armed_ref(kind) = false;
                backoff_accept(kind);
                return;
            }
            rearm_accept(cqe, kind);
            return;
        }
        if (accepts_paused()) {
            fliplisten_retain(cqe->res, kind);
            rearm_accept(cqe, kind);
            return;
        }
        admit_fd<kEp, Fused>(cqe->res, kind);
        rearm_accept(cqe, kind);
    }

    // Epoll's accept: the listener only told us there is a backlog, so drain it. Level-triggered
    // registration means an unfinished drain is re-reported rather than lost, but draining to
    // EAGAIN here keeps one epoll_wait per burst instead of one per connection.
    /* TOMO_TOOL_FUNCTION epoll_accept */
    template <bool kEp, bool Fused = false>
    uint32_t /* TOMO_TOOL_BIND epoll_accept */ epoll_accept(UrKind kind) {
        if (accepts_paused()) return 0;
        const int listener = kind == UrKind::UnixAccept  ? unix_listen_fd_
                             : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                         : listen_fd_;
        if (listener < 0) return 0;
        uint32_t taken = 0;
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EINTR) continue;
                if (errno == EMFILE || errno == ENFILE) {
                    self_->sig().accept_err++;
                    backoff_accept(kind);
                    return taken;
                }
                if (errno != EAGAIN && errno != EWOULDBLOCK) self_->sig().accept_err++;
                return taken;
            }
            taken++;
            admit_fd<kEp, Fused>(fd, kind);
            if (__builtin_expect(script_busy_active_, false) && taken >= kRobWindow) return taken;
        }
    }

    // Everything an accepted fd goes through before it becomes a served connection. Shared by both
    // engines verbatim: maxclients, protected mode, Client allocation, TLS attachment, unix
    // round-robin handoff. Only the way the fd ARRIVED differs, which is the whole engine boundary.
    /* TOMO_TOOL_FUNCTION admit_fd */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND admit_fd */ admit_fd(int fd, UrKind kind) {
        if (accepts_paused()) {
            fliplisten_retain(fd, kind);
            return;
        }
        admit_retained_fd<kEp, Fused>(fd, kind);
    }

    // Take an accepted fd on this IO worker, reserve the global client slot, then adopt it
    // or release-post a Unix handoff. Requires a listener kind matching the fd and live IO
    // placement. Admission/allocation/TLS refusal closes the fd and cancels the reservation;
    // a full handoff channel retains the Client in pending_handoffs_ for retry. Container
    // allocation exceptions are not recovered in this method.
    /* TOMO_TOOL_FUNCTION admit_retained_fd */
    template <bool kEp, bool Fused = false>
    __attribute__((always_inline)) void /* TOMO_TOOL_BIND admit_retained_fd */ admit_retained_fd(
        int fd, UrKind kind, const NapiIncoming* retained = nullptr) {
        const bool unix_socket = kind == UrKind::UnixAccept;
        const bool tls_socket = kind == UrKind::TlsAccept;
        NapiAccept placement(fd, self_->id(), !unix_socket, retained);
        self_->sig().accepts++;
        if (tls_socket)
            self_->sig().tls_accepts++;
        else
            self_->sig().plain_accepts++;
        // Redis admits exactly maxclients. IO threads accept concurrently, so the slot is
        // reserved before any other admission work and every later refusal releases it.
        if (!srv_->client_reserve()) {
            static constexpr char kErr[] = "-ERR max number of clients reached\r\n";
            if (!tls_socket) {
                const ssize_t sent =
                    ::send(fd, kErr, sizeof(kErr) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0)
                    self_->sig().net_output_bytes.store(
                        self_->sig().net_output_bytes.load(std::memory_order_relaxed) +
                            static_cast<uint64_t>(sent),
                        std::memory_order_relaxed);
            }
            ::close(fd);
            srv_->note_rejected_conn();
            return;
        }
        if (__builtin_expect(srv_->protected_mode() && !srv_->requirepass_enabled() &&
                                 !peer_is_local(fd, unix_socket),
                             false)) {
            static constexpr char kDenied[] =
                "-DENIED Redis is running in protected mode because protected mode is enabled and no password is set for the default user. In this mode connections are only accepted from the loopback interface. If you want to connect from external computers to Redis you may adopt one of the following solutions: 1) Just disable protected mode sending the command 'CONFIG SET protected-mode no' from the loopback interface by connecting to Redis from the same host the server is running, however MAKE SURE Redis is not publicly accessible from internet if you do so. Use CONFIG REWRITE to make this change permanent. 2) Alternatively you can just disable the protected mode by editing the Redis configuration file, and setting the protected mode option to 'no', and then restarting the server. 3) If you started the server manually just for testing, restart it with the '--protected-mode no' option. 4) Set up an authentication password for the default user. NOTE: You only need to do one of the above things in order for the server to start accepting connections from the outside.\r\n";
            if (!tls_socket) {
                const ssize_t sent =
                    ::send(fd, kDenied, sizeof(kDenied) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0)
                    self_->sig().net_output_bytes.store(
                        self_->sig().net_output_bytes.load(std::memory_order_relaxed) +
                            static_cast<uint64_t>(sent),
                        std::memory_order_relaxed);
            }
            ::close(fd);
            srv_->note_rejected_connection();
            srv_->client_reserve_cancel();
            return;
        }
        auto* c = new (std::nothrow) Client(fd);
        if (!c) {
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        // Read-local sidecars are allocated on the first write after a local read arms the
        // connection, by its IO owner. Idle and pure-read clients need no write-ring allocation.
        // Allocation failure there uses the unarmed contract without rejecting this connection.
        if (tls_socket && !attach_tls(c)) {
            delete c;
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        c->set_authenticated(!srv_->requirepass_enabled());
        c->set_acl_user_idx(kAclDefaultUser);
        c->set_id(srv_->next_client_id().fetch_add(1, std::memory_order_relaxed));
        if (__builtin_expect(accept_balance_ != 0, false) && !tls_socket &&
            (unix_socket || !srv_->cfg().net_incoming_cpu)) {
            const uint32_t target = accept_balance_target();
            placement.owner(target);
            c->set_ifid_thread(target);
            if (target == self_->id())
                adopt_client<kEp, Fused>(c, unix_socket);
            else if (!srv_->thread(target).post_client(self_->id(), c, ring_, self_->sig()))
                pending_handoffs_.push_back(c);
        } else if (unix_socket) {
            const auto& ios = srv_->placement().ifid_threads();
            const uint32_t target = ios[unix_rr_++ % ios.size()];
            c->set_ifid_thread(target);
            if (target == self_->id())
                adopt_client<kEp, Fused>(c, true);
            else if (!srv_->thread(target).post_client(self_->id(), c, ring_, self_->sig()))
                pending_handoffs_.push_back(c);
        } else {
            c->set_ifid_thread(self_->id());
            adopt_client<kEp, Fused>(c, false, tls_socket);
        }
    }

    // Accept-only approximate loads, not an instantaneous snapshot of two atomics.
    // Read reservations first: observing a release also observes the preceding adopted
    // count. A concurrent adoption can temporarily count twice, never needs a reader retry.
    // CAS prevents publishing against the same observed reservation word; four failed
    // attempts fall back locally. This is not a hard bound on simultaneous accept skew.
    [[gnu::cold, gnu::noinline]] uint32_t accept_balance_target() {
        const uint32_t own = self_->id();
        const auto& ios = srv_->placement().ifid_threads();
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            const uint32_t own_pending = srv_->accept_inflight(own);
            const uint64_t own_load = uint64_t(own_pending) + self_->client_count();
            uint32_t best = own, seen = own_pending;
            uint64_t best_load = own_load;
            const uint32_t start = accept_scan_++ % ios.size();
            for (uint32_t i = 0; i < ios.size(); ++i) {
                const uint32_t tid = ios[(start + i) % ios.size()];
                const uint32_t pending = srv_->accept_inflight(tid);
                const uint64_t load = uint64_t(pending) + srv_->thread(tid).client_count();
                if (load < best_load) {
                    best = tid;
                    best_load = load;
                    seen = pending;
                }
            }
            if (best == own || own_load < best_load + accept_balance_) return own;
            if (srv_->accept_inflight_cas(best, seen, seen + 1)) return best;
        }
        return own;
    }

    // Only fresh inbox entries own an accept reservation; completions/null hints do not.
    // Retain it through adoption, including epoll failure/close and immediate receive EOF.
    // No interval before add_client or before failure disposal loses the connection count.
    template <bool kEp>
    [[gnu::cold, gnu::noinline]] void adopt_accept_handoff(Client* c) {
        const uint32_t target = c->ifid_thread();
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        const bool unix_socket = ::getsockname(c->fd(), reinterpret_cast<sockaddr*>(&address),
                                               &length) == 0 && address.ss_family == AF_UNIX;
        adopt_client<kEp>(c, unix_socket);
        srv_->accept_handoff_landed(target);
    }

    std::string socket_address(int fd, bool unix_socket, bool remote) const {
        if (unix_socket)
            return std::string(srv_->cfg().unixsocket ? srv_->cfg().unixsocket : "unix") + ":0";
        sockaddr_in address{};
        socklen_t len = sizeof(address);
        char ip[INET_ADDRSTRLEN] = "unknown";
        const int result = remote ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&address), &len)
                                  : ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &len);
        if (result == 0) ::inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip));
        char out[INET_ADDRSTRLEN + 16];
        std::snprintf(out, sizeof(out), "%s:%u", ip, ntohs(address.sin_port));
        return out;
    }

    bool peer_is_local(int fd, bool unix_socket) const {
        if (unix_socket) return true;
        sockaddr_in peer{};
        socklen_t len = sizeof(peer);
        if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) != 0) return false;
        return (ntohl(peer.sin_addr.s_addr) & 0xff000000u) == 0x7f000000u;
    }

    TlsConn* tls_slot_conn(const Client* c) {
        if (!c || !c->is_tls() || c->tls_slot() >= tls_slots_.size()) return nullptr;
        return tls_slots_[c->tls_slot()].get();
    }

    TlsConn* tls_engine(const Client* c) {
        TlsConn* tls = tls_slot_conn(c);
        return tls && !tls->ktls() ? tls : nullptr;
    }

    bool attach_tls(Client* c) {
        try {
            auto conn = std::make_unique<TlsConn>();
            std::string error;
            auto& auth = const_cast<Config&>(srv_->cfg()).tls_auth_clients;
            if (!conn->init(*tls_context_,
                            std::atomic_ref<TlsAuthClients>(auth).load(std::memory_order_relaxed),
                            c->fd(), true, error)) {
                std::fprintf(stderr, "TLS connection init failed: %s\n", error.c_str());
                return false;
            }
            uint32_t slot;
            if (!tls_free_slots_.empty()) {
                slot = tls_free_slots_.back();
                tls_free_slots_.pop_back();
                tls_slots_[slot] = std::move(conn);
            } else {
                slot = static_cast<uint32_t>(tls_slots_.size());
                tls_slots_.push_back(std::move(conn));
            }
            c->set_tls_slot(slot);
            self_->sig().tls_handshakes_started++;
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    __attribute__((noinline)) void release_tls(Client* c) {
        if (!c->is_tls()) return;
        const uint32_t slot = c->tls_slot();
        if (slot >= tls_slots_.size() || !tls_slots_[slot]) std::abort();
        if (tls_slots_[slot]->was_ktls()) {
            if (!self_->sig().tls_ktls_active) std::abort();
            self_->sig().tls_ktls_active--;
        }
        tls_slots_[slot].reset();
        tls_free_slots_.push_back(slot);
        c->set_tls_slot(Client::kNoTlsSlot);
        self_->sig().tls_connections_freed++;
    }

    ClientMigration* find_client_migration(const Client* client) {
        for (ClientMigration& migration : client_migrations_)
            if (migration.client == client) return &migration;
        return nullptr;
    }
    const ClientMigration* find_client_migration(const Client* client) const {
        for (const ClientMigration& migration : client_migrations_)
            if (migration.client == client) return &migration;
        return nullptr;
    }

    void erase_client_migration(const Client* client) {
        for (size_t i = 0; i < client_migrations_.size(); i++) {
            if (client_migrations_[i].client != client) continue;
            client_migrations_[i] = client_migrations_.back();
            client_migrations_.pop_back();
            return;
        }
        std::abort();
    }

    template <bool kEp>
    void cancel_client_transfer(Client* client) {
        ClientMigration* migration = find_client_migration(client);
        if (!migration) std::abort();
        if constexpr (kEp) {
            if (migration->destination_registered) {
                srv_->thread(migration->destination).cancel_client_registration(client);
                migration->destination_registered = false;
            }
            if (migration->source_backup_fd < 0) std::abort();
            const int original = client->replace_fd(migration->source_backup_fd);
            migration->source_backup_fd = -1;
            ::close(original);  // destination registration was removed above
        }
        if (migration->catalog) {
            if (!command_client_migration_install(migration->catalog)) std::abort();
            migration->catalog = nullptr;
        }
        if (migration->routing) {
            client_routing_discard(migration->routing);
            migration->routing = nullptr;
        }
        const uint64_t client_id = client->id();
        erase_client_migration(client);
        srv_->lb_client_move_cancelled(client_id);
        client_transfer_failures_++;
        mark_active(client);
        arm_recv<kEp>(client);
    }

    // Begin migration on the source IO worker while it still owns client. Require protocol,
    // executor, and writeback quiescence and a current/prepared destination IO. Reserve local
    // state and both epoll outcomes before detach; io_uring waits for the original receive.
    // commit_client_transfer publishes ownership: inside this call for epoll non-FLIP moves,
    // from service_client_migrations after io_uring's receive fence, or later from
    // commit_prepared_client_transfers for FLIP. False means preflight refusal with error set
    // or an epoll preparation rollback with error empty. True means committed, prepared or
    // waiting for the io_uring receive fence; a synchronous io_uring rollback also returns true.
    // Rollback-registration inconsistencies abort rather than waive the ownership fence.
    template <bool kEp>
    bool request_client_transfer_impl(Client* client, uint32_t destination, bool hold_for_commit,
                                      std::string& error) {
        if (!client_transfer_ready(client, destination, error, hold_for_commit)) return false;
#if TOMO_SPLIT_BUILD
        if (srv_->thread(destination).role() != Role::Ifid &&
            !(srv_->flip_stage() != FlipStage::Idle &&
              srv_->flip_final_role(destination) == Role::Ifid)) {
#else
        if (srv_->thread(destination).role() != Role::Ifid) {
#endif
            error = "destination thread is not a current or prepared IO owner";
            return false;
        }
        if (find_client_migration(client)) {
            error = "connection transfer is already active";
            return false;
        }
        if (!srv_->thread(destination).client_transfer_free_slots(self_->id())) {
            error = "destination connection-transfer inbox is full";
            return false;
        }
        try {
            client_migrations_.push_back(ClientMigration{
                client, destination, false, hold_for_commit, false, false, -1, nullptr, nullptr});
        } catch (const std::bad_alloc&) {
            error = "could not allocate connection-transfer state";
            return false;
        }
        try {
            // Node storage is prepared separately below; this reserves enough buckets for every
            // migration already admitted on this source, so commit insertion cannot rehash.
            routing_forward_.reserve(routing_forward_.size() + client_migrations_.size());
        } catch (const std::bad_alloc&) {
            client_migrations_.pop_back();
            error = "could not allocate connection-routing forwarding state";
            return false;
        }

        if (client->in_active()) {
            client->set_in_active(false);
            active_.erase(client);
        }
        capacity_wait_forget(client);  // BUGS9: the destination re-queues it if refused there
        if constexpr (kEp) {
            // Reserve BOTH possible outcomes before removing the original source interest. The
            // duplicate is already registered on source: rollback adopts that fd without ADD.
            ClientMigration* migration = find_client_migration(client);
            const int backup = ::fcntl(client->fd(), F_DUPFD_CLOEXEC, 0);
            if (backup < 0 || !ep_.add(backup, EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
                                       ur_tag(UrKind::Recv, client))) {
                if (backup >= 0) ::close(backup);
                erase_client_migration(client);
                mark_active(client);
                error = "could not reserve source epoll rollback registration";
                return false;
            }
            migration->source_backup_fd = backup;
            if (!srv_->thread(destination).prepare_client_registration(client)) {
                if (!ep_.del(backup)) std::abort();
                ::close(backup);
                erase_client_migration(client);
                mark_active(client);
                error = "could not reserve destination epoll registration";
                return false;
            }
            migration->destination_registered = true;
            if (!ep_.del(client->fd())) {
                srv_->thread(destination).cancel_client_registration(client);
                if (!ep_.del(backup)) std::abort();
                ::close(backup);
                erase_client_migration(client);
                mark_active(client);
                error = "could not detach original source epoll registration";
                return false;
            }
            client->set_recv_armed(
                false);  // epoll held no buffer pointer; the old edge is discarded
            return finish_client_transfer<kEp>(client);
        }
        return service_client_migrations<kEp>() != 0 || find_client_migration(client) != nullptr;
    }

    template <bool kEp>
    bool finish_client_transfer(Client* client) {
        ClientMigration* migration = find_client_migration(client);
        if (!migration || client->recv_armed()) return false;
        // Parked multishot buffers belong to this ring: copy them into the read buffer first.
        if constexpr (!kEp)
            if (__builtin_expect(client->msr_held(), false) && !msr_settle_transfer(client))
                return false;
        if (migration->prepared) return true;
        const uint32_t destination = migration->destination;
        ThreadCtx& target = srv_->thread(destination);
        if (!target.client_transfer_free_slots(self_->id())) return false;

        std::string error;
        if (!client_transfer_ready(client, destination, error, migration->hold_for_commit)) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        if (!client_routing_prepare(*migration, error)) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        migration->catalog = command_client_migration_extract(client);
        if (!migration->catalog) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        if (migration->hold_for_commit) {
            migration->prepared = true;
            return true;
        }

        return commit_client_transfer<kEp>(client);
    }

    template <bool kEp>
    bool commit_client_transfer(Client* client) {
        ClientMigration* migration = find_client_migration(client);
        if (!migration || !migration->catalog || client->recv_armed()) return false;
        if (client->rob().plain_hold().live()) std::abort();
        if (client->msr_held()) std::abort();  // provided buffers never cross rings
        const uint32_t destination = migration->destination;
#if TOMO_SPLIT_BUILD
        const bool flip_transfer = migration->hold_for_commit;
        const bool session_transfer = flip_transfer && client->multi_session();
#endif
        ThreadCtx& target = srv_->thread(destination);
        if (!target.client_transfer_free_slots(self_->id())) std::abort();
        if constexpr (kEp) {
            if (!migration->destination_registered || migration->source_backup_fd < 0) std::abort();
            if (!ep_.del(migration->source_backup_fd))
                std::abort();  // dup close alone leaves interest
            ::close(migration->source_backup_fd);
            migration->source_backup_fd = -1;
        }
        void* const catalog = migration->catalog;
        void* const routing = migration->routing;
        std::vector<PubSubEvent*> rebind_events;
        client_routing_commit_extract(*migration, rebind_events);

        // Everything below was reserved or validated above. The owner store is deliberately last
        // among source touches. A failed transport push after the capacity check is an invariant
        // failure: attempting rollback would make ownership ambiguous.
        const uint64_t client_id = client->id();
#if TOMO_SPLIT_BUILD
        if (flip_transfer) flip_output_detach(client);
#endif
        wb_group_detach(*client);
        self_->release_wb_slot(client->wb_slot());
        // Destination epoll readiness may arrive as soon as the owner store publishes. This
        // sentinel keeps those events inert until the pre-reserved client/catalog/WB install.
        client->set_wb_slot(Client::kWbMigrationInstalling);
        idle_buffers_.forget(client->id());
        if (!self_->remove_client(client)) std::abort();

        const ClientTransfer transfer{client, catalog, routing, self_->id()};
        // Last source-side touch before the owner store, so the moved connection's cold arm
        // counters land on the thread that will actually be doing the arming from here on.
        client->rob().set_read_local_arm_stats(target.read_local_arm_stats_or_null());
        client_work_fences_.erase(client);
        client->set_ifid_thread(destination);  // THE single connection ownership edge
        command_client_directory_move(client_id, destination);
        if (!target.post_client_transfer(self_->id(), transfer, ring_, self_->sig())) std::abort();
        // These ModifyRequests were allocated while source still owned the connection. Posting
        // after the owner edge lets every channel home resolve the live destination. The receiver
        // drains its transfer inbox before pub/sub events, so a newly routed delivery cannot beat
        // installation of the moved local catalog.
        for (PubSubEvent* event : rebind_events) {
            srv_->pubsub_event_created();
            pubsub_post(event->target_io, event);
        }
#if TOMO_SPLIT_BUILD
        if (flip_transfer) {
            srv_->flip_note_client_transferred(client_id, destination);
            if (session_transfer) srv_->flip_note_session_transferred();
        }
#endif
        erase_client_migration(client);  // pointer comparison only; source never dereferences
        srv_->lb_client_move_committed(client_id, self_->id(), destination);
        return true;
    }

    template <bool kEp>
    void commit_prepared_client_transfers_impl() {
        while (!client_migrations_.empty()) {
            ClientMigration& migration = client_migrations_.back();
            if (!migration.prepared || !commit_client_transfer<kEp>(migration.client)) std::abort();
        }
    }

    template <bool kEp>
    void cancel_prepared_client_transfers_impl() {
        while (!client_migrations_.empty())
            cancel_client_transfer<kEp>(client_migrations_.back().client);
    }

    template <bool kEp>
    uint32_t service_client_migrations() {
        uint32_t work = 0;
        // finish_client_transfer erases by swap, so an index advances only when its entry remains.
        for (size_t i = 0; i < client_migrations_.size();) {
            ClientMigration& migration = client_migrations_[i];
            Client* client = migration.client;
            if (!client->recv_armed()) {
                const size_t before = client_migrations_.size();
                (void)finish_client_transfer<kEp>(client);
                if (client_migrations_.size() != before) {
                    work++;
                    continue;
                }
                i++;
                continue;
            }
            if constexpr (!kEp) {
                if (!migration.cancel_submitted) {
                    io_uring_sqe* sqe = ring_.sqe();
                    if (!sqe) {
                        self_->sig().sqe_starved++;
                        i++;
                        continue;
                    }
                    // A multishot request carries its own tag; its final completion is the fence.
                    const bool multishot = client->msr_armed();
                    io_uring_prep_cancel64(
                        sqe, ur_tag(multishot ? UrKind::RecvMulti : UrKind::Recv, client), 0);
                    sqe->user_data = ur_tag(UrKind::MigrateCancel, client);
                    if (multishot) client->msr_set(Client::kMsrCancel);
                    migration.cancel_submitted = true;
                    work++;
                }
            }
            i++;
        }
        return work;
    }

    template <bool kEp>
    uint32_t drain_client_transfers(bool unmasked = false) {
        auto take = [&](const ClientTransfer& transfer) {
            Client* client = transfer.client;
            if (!client || client->ifid_thread() != self_->id()) std::abort();
            if (client->rob().plain_hold().live()) std::abort();
            if (!command_client_migration_install(transfer.catalog)) std::abort();
            if (!client_routing_install(transfer.routing, client, transfer.source)) std::abort();
            try {
                self_->add_client(client);
            } catch (...) {
                std::abort();
            }
            client->set_wb_slot(self_->assign_wb_slot(client));
            wb_group_attach(*client);
#if TOMO_SPLIT_BUILD
            flip_output_adopt(client);  // LB supplies no held serve: a no-op for LB transfers
#endif
            // Epoll's actual registration was installed during reversible preflight. io_uring
            // needs no registration; arm_recv below retries harmless SQ starvation.
            mark_active(client);
            arm_recv<kEp>(client);
        };
        return unmasked ? self_->drain_client_transfers_unmasked(take)
                        : self_->drain_client_transfers(take);
    }

    bool closing_client_ready(Client* client);
#if TOMO_SPLIT_BUILD  // FLIP maneuver: output holds, drains, plans and rollback (tomokv-split)
    bool flip_output_hold();
    void flip_output_prepare();
    void flip_output_unhold(Client* client);
    bool flip_output_plan();
    void flip_output_release();
    void flip_output_adopt(Client* client);
    void flip_output_detach(Client* client);
    bool flip_output_held(const Client* client) const;
    void flip_output_observe();
    bool flip_post_drain() const;
    uint8_t flip_immovable_kind(const Client* client) const;
    bool flip_immovable_refused();
    bool flip_client_drained(const Client* client, bool coordinator) const;
    bool flip_timers_drained() const;
    void flip_skip_stayers();
    bool flip_client_stays(const Client* client) const;
    void flip_borrow_hold();
    void flip_borrow_resume();
    void flip_borrow_release();
    bool flip_session_drain_refused() const;
    bool flip_session_close_held();

    bool flip_io_drained() const {
        if (!script_busy_ends_.empty() || !script_busy_epoll_.empty() ||
            !script_busy_closes_.empty() || !script_busy_client_posts_.empty()) return false;
        if (!pending_serve_.empty() || !pending_releases_.empty() || !pending_handoffs_.empty() ||
            !flip_timers_drained() || !client_migrations_.empty() || !epoll_closes_.empty() ||
            !dead_next_.empty() || !dead_ready_.empty() || !multi_deferred_.empty() ||
            !pending_multi_cleanups_.empty() || !pubsub_notification_chains_.empty() ||
            !self_->io_inbound_quiesced() || srv_->pubsub_inflight() != 0 ||
            srv_->pubsub_pending() != 0)
            return false;
        // close_client removes a connection from ThreadCtx::clients before its
        // lifetime fence releases live_clients. Such a connection stays active
        // for retry. Planning before that retry would see a false ownership-count
        // violation; committing could also strand its cleanup on a former IO.
        // While this IO's FLIP pin holds (a later drain of the same FLIP), a closing
        // connection is held BEFORE that removal: it is still owned and counted, it stays
        // on this surviving IO, and waiting for it here would wait for the FLIP itself.
        if (!flip_close_pin_)
            for (Client* client : active_.v)
                if (client->closing() && !client->dead()) return false;
        for (Client* client : self_->clients()) {
            if (flip_close_pin_ && client->closing()) continue;
            const bool coordinator_op = self_->id() == srv_->flip_coordinator() &&
                                        client == flip_client_ &&
                                        flip_epoch_local_ == srv_->flip_epoch();
            if (!flip_client_drained(client, coordinator_op)) return false;
        }
        return true;
    }

    bool flip_candidate_clients_ready(std::string& error) const {
        const uint32_t planned = srv_->flip_source_clients(self_->id());
        for (uint32_t ordinal = 0; ordinal < planned; ordinal++) {
            Client* client = srv_->flip_client_at(self_->id(), ordinal);
            if (!client) continue;  // this source retained a durable blocker in its plan row
            if (client == flip_client_ || client->ifid_thread() != self_->id()) {
                error = "the weighted FLIP connection set changed after planning";
                return false;
            }
            // Pinned, so still allocated and owned here. A planned connection that is closing
            // never becomes transferable: it is dropped when this source claims the epoch.
            if (client->closing()) continue;
            std::string refused;
            if (!client_transfer_ready(client, srv_->flip_client_destination(self_->id(), ordinal),
                                       refused, true)) {
                error =
                    refused.empty() ? "a weighted FLIP connection is not transferable" : refused;
                return false;
            }
        }
        return true;
    }

    // Source side, after this IO claimed the ClientPrepare epoch. A non-null planned entry is
    // either still pinned here (allocated and owned) or a detached transfer. A closing entry that
    // is not detached is dropped exactly once: forgotten in the plan row (so it is never read
    // again once the pin is released) and its quota unit moved off its planned destination.
    void flip_drop_closing_planned(uint32_t planned, bool converting_to_ex) {
        for (uint32_t ordinal = 0; ordinal < planned; ordinal++) {
            Client* client = srv_->flip_client_at(self_->id(), ordinal);
            if (!client || !client->closing() || find_client_migration(client)) continue;
            srv_->flip_drop_planned_client(self_->id(),
                                           srv_->flip_client_destination(self_->id(), ordinal),
                                           !converting_to_ex);
            srv_->flip_forget_planned_client(self_->id(), ordinal);
            flip_output_unhold(client);
            flip_dropped_local_++;
        }
    }

    // IoDrain orders LB moves and the knob-off UNIX producer: the move is posted
    // before LB leaves ClientMoving, and the UNIX owner posts before acknowledging.
    // Accept balancing has multiple producers, so this ordering alone cannot drain
    // their late handoffs. After all acks the coordinator also waits for reservations.
    bool flip_io_drain_ordered() const {
        if (srv_->lb_stage() == LbStage::ClientMoving) return false;
        const uint32_t unix_owner = srv_->unix_owner_tid();
        return unix_owner >= srv_->nthreads() || unix_owner == self_->id() ||
               srv_->flip_acked(unix_owner, FlipStage::IoDrain);
    }

    static bool flip_stage_holds_closes(FlipStage stage) {
        return stage >= FlipStage::Planning && stage <= FlipStage::Rollback;
    }

    // Reached only while flip_close_pin_ is set: the teardown gate (pubsub_disconnect_ready)
    // holds a close until the FLIP that set the pin retires, then clears the stale flag.
    __attribute__((noinline, cold)) bool flip_close_held() {
        if (flip_stage_holds_closes(srv_->flip_stage())) return true;
        flip_close_pin_ = false;
        return false;
    }

    void flip_wake_all() {
        for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
            if (tid == self_->id()) continue;
            Ring* target = srv_->thread(tid).ring();
            if (!target) continue;
            if (ring_.msg_to(*target, ur_tag(UrKind::Wake, nullptr)))
                self_->sig().wakes_sent++;
            else
                self_->sig().sqe_starved++;
        }
    }

#endif
    void lb_schedule_wake_all() { lb_wake_cursor_ = 0; }

    uint32_t lb_wake_all_pass() {
        if (lb_wake_cursor_ == UINT32_MAX) return 0;
        while (lb_wake_cursor_ < srv_->nthreads()) {
            const uint32_t tid = lb_wake_cursor_++;
            if (tid == self_->id()) continue;
            Ring* target = srv_->thread(tid).ring();
            if (!target) continue;
            if (ring_.msg_to(*target, ur_tag(UrKind::Wake, nullptr))) {
                self_->sig().wakes_sent++;
                continue;
            }
            self_->sig().sqe_starved++;
            lb_wake_cursor_--;  // retry this exact target after the pending SQEs are submitted
            return 1;
        }
        lb_wake_cursor_ = UINT32_MAX;
        return 1;
    }

#if TOMO_SPLIT_BUILD  // FLIP maneuver: stage publication and completion (tomokv-split)
    void flip_publish_stage(FlipStage stage) {
        srv_->flip_set_stage(stage);
        flip_wake_all();
    }

    void finish_flip_command(const char* error = nullptr) {
        // An automatic FLIP is issued by the main monitor and deliberately owns no client ROB
        // slot. Manual FLIP retains the exact asynchronous completion path below.
        if (!flip_client_) return;
        if (flip_epoch_local_ != srv_->flip_epoch()) std::abort();
        Op& op = flip_client_->rob().at(flip_op_id_);
        if (error)
            reply_err(op.sink(), error);
        else
            reply_ok(op.sink());
        op.state.store(OpState::Done, std::memory_order_release);
        enqueue_serve(flip_client_);
        mark_active(flip_client_);
        flip_client_ = nullptr;
        flip_op_id_ = 0;
    }

    void flip_enter_rollback(const std::string& error) {
        srv_->flip_note_failure(error);
        if (srv_->flip_stage() != FlipStage::Rollback) flip_publish_stage(FlipStage::Rollback);
    }

#endif

    template <class Id>
    __attribute__((always_inline)) bool lb_parse_paused(Id id) const {
        uint64_t pause;
        // The ordinary path loads its private pause snapshot. An offline behaviour-twin ELF
        // can replace this patch site with a jump to the comparison gate. Metadata shares the
        // COMDAT group so discarded inline copies cannot leave stale patch sites.
        asm goto(
            "1: movq %[cache], %[pause]\n"
            "2:\n"
            ".pushsection .lbplanner_gates,\"?\",@progbits\n"
            ".quad 1b, 2b, %l[pre]\n"
            ".popsection\n"
            : [pause] "=r"(pause)
            : [cache] "m"(lb_pause_id_)
            :
            : pre);
        return pause && (pause == UINT64_MAX || pause == id());
    pre:
        return lb_controller_armed_ && srv_->lb_should_pause_pad(self_->id(), id());
    }

    // Comparison entry points for offline controls; the ordinary call graph does not enter them.
    void lb_pass_begin_pad();
    uint32_t lb_control_actuate_pad();
    uint32_t lb_control_pass_pad();

    __attribute__((noinline)) void lb_pass_begin() {
        if (!lb_controller_armed_) return;
        const LbStage stage = srv_->lb_stage();
        uint64_t pause = 0;
        if (stage == LbStage::IoDrain || stage == LbStage::ExDrain)
            pause = UINT64_MAX;
        else if (stage == LbStage::ClientDrain) {
            auto record = srv_->lb_client_read();
            if (record) {
                const LbClientMove move = srv_->lb_client_move();
                if (move.source == self_->id()) pause = move.id;
            }
        }
        lb_pause_id_ = pause;
    }

    // Advance load-balancer control at this IO's pass tail, after all sampled owner tasks
    // are posted or abandoned. Stage reads acquire the controller's publication; acknowledgements
    // and wakes let the coordinator progress after the corresponding drains. Each IO may
    // attempt plan consumption and acknowledge drains in shared controller state; the elected
    // coordinator consumes the plan, advances stages/timeouts and commits shard transfers.
    // In ClientDrain the destination reserves capacity and acknowledges; the source CASes
    // the stage to ClientMoving and starts the transfer. Busy clients or resource failures
    // refuse a move; pending stages and failed wakes remain runnable for retry/timeout.
    __attribute__((noinline)) uint32_t lb_control_pass() {
        if (!lb_controller_armed_) return 0;
        // Observe drains published during this pass as well as those seen at its start.
        // This separate control-tail acquire never enters the per-connection parse gate.
        const auto observed = srv_->lb_observe(self_->id());
        if (!observed.ready) return 1;
        const LbStage stage = observed.stage;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_after_lb_observe_) test_after_lb_observe_(*this);
#endif
        if (stage == LbStage::PlanReady) {
            if (srv_->lb_consume_plan(self_->id())) {
                lb_schedule_wake_all();
                return 1;
            }
            // A deferred consumption (busy transition lock, an old reader still retiring) is
            // retried every pass: nothing wakes the coordinator of a plan it has not yet taken,
            // and the pending plan refuses SAVE/BGSAVE and listener changes meanwhile.
            return srv_->lb_stage() == LbStage::PlanReady && srv_->lb_coordinator() == self_->id();
        }
        if (stage != LbStage::ClientDrain) lb_client_wake_pending_ = false;
        if (stage == LbStage::Idle || stage == LbStage::ClientMoving) return 0;
        // The coordinator itself can be executing a slow held command. Let
        // the first available IO tail enforce the shared reorder deadline.
        if ((stage == LbStage::IoDrain || stage == LbStage::ExDrain) &&
            srv_->held_owners() && srv_->lb_timed_out()) {
            srv_->lb_stage_timed_out();
            lb_schedule_wake_all();
            return 1;
        }
        if (stage == LbStage::IoDrain) {
            // This control tail is outside dispatch: all owner samples taken by this IO
            // have either been posted (including quiet batches) or abandoned for reparse.
            if (srv_->lb_ack_observed(self_->id(), observed)) {
                lb_schedule_wake_all();
            }
            if (self_->id() == srv_->lb_coordinator()) {
                if (srv_->lb_begin_ex_drain()) {
                    lb_schedule_wake_all();
                    return 1;
                }
                if (srv_->lb_timed_out()) {
                    srv_->lb_stage_timed_out();
                    lb_schedule_wake_all();
                    return 1;
                }
            }
            return 1;  // keep servicing the bounded drain; do not park waiting for the guard
        }
        if (stage == LbStage::ExDrain) {
            if (self_->id() == srv_->lb_coordinator()) {
                if (srv_->lb_all_ex_acked()) {
                    (void)srv_->lb_commit_shard_plan(cached_now_ms_);
                    lb_schedule_wake_all();
                    return 1;
                } else if (srv_->lb_timed_out()) {
                    srv_->lb_stage_timed_out();
                    lb_schedule_wake_all();
                    return 1;
                }
            }
            return 1;
        }

        auto record = srv_->lb_client_read();
        if (!record) return 1;  // this observed drain was withdrawn; no readiness wait
        const LbClientMove move = srv_->lb_client_move();
        auto wake_source = [&]() {
            Ring* source = srv_->thread(move.source).ring();
            if (source && ring_.msg_to(*source, ur_tag(UrKind::Wake, nullptr))) {
                self_->sig().wakes_sent++;
                lb_client_wake_pending_ = false;
            } else {
                self_->sig().sqe_starved++;
            }
            return 1u;
        };
        if (lb_client_wake_pending_) return wake_source();
        uint32_t work = 0;
        if (move.destination == self_->id() && observed.ack != observed.tag()) {
            if (!prepare_client_transfer_capacity(1)) {
                srv_->lb_refuse_client_request();
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
            if (!srv_->lb_ack_observed(self_->id(), observed)) return 1;
            lb_client_wake_pending_ = true;
            work += wake_source();
        }
        if (move.source == self_->id() && srv_->lb_stage() == LbStage::ClientDrain) {
            Client* selected = nullptr;
            for (Client* client : self_->clients())
                if (client->id() == move.id) {
                    selected = client;
                    break;
                }
            if (!selected || selected->ifid_thread() != self_->id()) {
                srv_->lb_refuse_client_request();
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
            std::string error;
            if (client_transfer_ready(selected, move.destination, error)) {
                if (!srv_->lb_acked(move.destination)) {
                    // Charge only a real readiness/ACK wait, after consulting the fence.
                    // Busy clients are refused below on this first tail, with their reason.
                    if (srv_->lb_drain_pass_expired(self_->id(), stage)) {
                        lb_pause_id_ = 0;
                        lb_schedule_wake_all();
                    }
                    return 1;
                }
                if (!srv_->lb_client_move_started(move.id, cached_now_ms_)) return 1;
                const bool started = request_client_transfer(selected, move.destination, error);
                if (!started) srv_->lb_client_move_cancelled(move.id);
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
            // Busy predicates may need more work than our drain budget allows. Decline this candidate
            // immediately; none of the lifetime, ROB, output, or protocol fences may be waived.
            if (srv_->lb_refuse_stalled(srv_->lb_epoch(), lb_stall_reason(error))) {
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
            if (selected->is_tls() || selected->multi_session() != nullptr || selected->blocked()) {
                srv_->lb_refuse_client_request();
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
        }
        if (self_->id() == srv_->lb_coordinator() && srv_->lb_timed_out()) {
            srv_->lb_stage_timed_out();
            lb_schedule_wake_all();
            return 1;
        }
        return work + 1;
    }

#if TOMO_SPLIT_BUILD  // FLIP role commit (tomokv-split)
    void flip_commit_roles_and_evacuate_shards() {
        // The exact final owner of every physical shard was chosen and reserved before CLIENT
        // COMMIT. A future EX may receive into its dormant shard vector while dispatch is paused;
        // this avoids a staging owner and makes every changed shard cross exactly one owner edge.
        for (uint32_t sid = 0; sid < srv_->nshards(); sid++) {
            const uint32_t source = srv_->worker_of_shard(static_cast<int32_t>(sid));
            const uint32_t destination = srv_->flip_shard_destination(sid);
            if (source == destination) continue;
            if (!srv_->transfer_shard_quiesced(static_cast<int32_t>(sid), source, destination))
                std::abort();
            srv_->flip_note_bucket_transferred();
        }

        for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
            const Role target = srv_->flip_candidate_target(tid);
            if (target == Role::Idle) continue;
            if (srv_->thread(tid).role() == target) continue;  // peer changed with its SMT unit
            srv_->flip_change_role(tid, target);  // direct old->new store; no Idle ownership hole
            if (Ring* peer = srv_->thread(tid).ring())
                (void)ring_.msg_to(*peer, ur_tag(UrKind::Wake, nullptr));
        }
        flip_publish_stage(FlipStage::RoleReady);
    }

#endif
    // Advance a database-map boundary on this IO worker after dispatch. Acquire Done states
    // before acknowledging IO drain. The elected owner advances DatabaseIoDrain ->
    // DatabaseExDrain -> DatabaseRun after the required acknowledgements. It ends the boundary
    // (Idle + wake) when the initiating op is Done or retired, or immediately if its client
    // closes while that op is still unpublished. Ordinary dispatch stays fenced until the
    // boundary ends. Closing clients in active_ participate in the drain;
    // unready work retains the boundary and reports progress for another control pass.
    __attribute__((noinline)) uint32_t database_control_pass() {
        auto& map = srv_->databases();
        const auto stage = srv_->flip_stage();
        const bool coordinator = self_->id() == map.boundary_owner.load();
        if (coordinator) {
            Client* client = map.boundary_client.load();
            const uint64_t id = map.boundary_op.load();
            if (client &&
                ((client->closing() && client->rob().dispatch_id() == id) ||
                 client->rob().flush_id() > id ||
                 (client->rob().dispatch_id() > id &&
                  client->rob().at(id).state.load(std::memory_order_acquire) == OpState::Done))) {
                srv_->database_boundary_end(*client, id);
                return 1;
            }
            // The boundary's own op (SWAPDB, or an EXEC around it) is still executing.
            if (stage == FlipStage::DatabaseRun) map.note_drain_waiting();
        }
        if (stage == FlipStage::DatabaseIoDrain) {
            // Judge the drain only for a live boundary epoch this IO still owes (flip_stage_owed:
            // the sample may belong to a boundary that has already ended).
            if (flip_owed(stage)) {
                // This tail follows publication of every local parse/post batch.
                // Done proves execution; socket output need not drain. Parked blocking
                // commands retain their deadlines and are remapped after publication.
                bool drained = multidb_io_drained(*self_);
                // Closing clients can already have left ThreadCtx::clients(), but
                // remain in the IO active set until their executor references drain.
                for (size_t i = 0; drained && i < active_.size(); ++i) {
                    const auto& rob = active_.at(i)->rob();
                    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id)
                        if (rob.at(id).state.load(std::memory_order_acquire) != OpState::Done &&
                            !blocking_namespace_quiesced(rob.at(id))) {
                            drained = false;
                            break;
                        }
                }
                if (drained)
                    srv_->flip_ack(self_->id(), stage);
                else
                    map.note_drain_waiting();  // a command in flight holds SWAPDB, as on Redis
            }
            if (coordinator && srv_->flip_all_role_acked(Role::Ifid, stage)) {
                srv_->flip_set_stage(FlipStage::DatabaseExDrain);
                map.wake_workers();
            }
        } else if (stage == FlipStage::DatabaseExDrain) {
            if (fused_executor_ && flip_owed(stage) && fused_executor_->flip_quiesced())
                srv_->flip_ack(self_->id(), stage);
            if (coordinator) {
                bool drained = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); ++tid)
                    if (srv_->live_executor(tid) && !srv_->flip_acked(tid, stage)) drained = false;
                if (drained) {
                    srv_->flip_set_stage(FlipStage::DatabaseRun);
                    map.wake_workers();
                }
            }
        }
        // Keep the control transaction progressing even if all network peers sleep.
        // Ordinary dispatch remains fenced until the boundary ends, including abandonment.
        return 1;
    }

    // Test whether this thread still owes the sampled FLIP/database-boundary stage.
    bool flip_owed(FlipStage stage) const {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        // Negative control: use the current epoch's acknowledgement without revalidating
        // that the sampled stage is still live.
        if (test_live_epoch_ack_test_) return !srv_->flip_acked(self_->id(), stage);
#endif
        return srv_->flip_stage_owed(self_->id(), stage);
    }

    // Advance FLIP on this IO worker using the pass snapshot plus a live acquired stage.
    // Each acknowledgement must belong to the sampled epoch; an Idle snapshot cannot ACK
    // a drain that later parsing might cross. Prepare resources and quiesce owners before
    // publishing client/role changes. This IO owns its local migration/pin state; only the
    // coordinator advances global stages. Before ClientCommit, refusal/timeout rolls back;
    // after ownership commit, complete installation without exposing ambiguous ownership.
    template <bool kEp>
    uint32_t flip_control_pass() {
        // An Idle pass may finish publishing work before acknowledging a newly opened drain.
        // Defer that acknowledgement to the next pass: sweep/epoll can still parse after this
        // tail, and they must never dispatch through an Idle snapshot AFTER a drain ACK.
        // Phase 1: reconcile the pass snapshot with the live epoch and resume held resources.
        if (__builtin_expect(flip_stage_snapshot_ == FlipStage::Idle, true)) return 0;
        // Keep the live acquire on the armed control path. A previous stage may have finished
        // and a new epoch started during this pass; its stage/ACK must not use the old sample.
        const FlipStage stage = srv_->flip_stage();
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_after_stage_sample_) test_after_stage_sample_(self_->id(), stage);
#endif
        if (flip_stage_snapshot_ != kNoFlipSnapshot) flip_stage_snapshot_ = stage;
        if (stage == FlipStage::Idle) {
#if TOMO_SPLIT_BUILD
            flip_close_pin_ =
                false;  // the FLIP retired: held closes resume (pubsub_disconnect_ready)
#endif
            return 0;
        }
        if constexpr (!kSingleDatabase)
            if (stage <= FlipStage::DatabaseRun) return database_control_pass();
#if !TOMO_SPLIT_BUILD
        // No FLIP exists in the default build: only database boundaries leave Idle.
        return 0;
#else
        flip_borrow_resume();
        fliplisten_resume();
        flip_output_prepare();
        // A pinned close may have refused this epoch earlier in this IO pass.
        // Do not drop/unpin it in ClientPrepare before rollback retires the FLIP.
        if (stage < FlipStage::ClientCommit) {
            std::string failure;
            if (srv_->flip_failed(failure)) {
                if (self_->id() == srv_->flip_coordinator()) flip_enter_rollback(failure);
                return 1;
            }
        }

        // Each stage action tests Server::flip_stage_owed(), never flip_acked() alone: `stage` was
        // sampled above and may belong to a FLIP that has since finished.
        // Phase 2: perform this worker's drain, prepare, install, or rollback action.
        if (stage == FlipStage::IoDrain && flip_owed(stage)) {
            // A pin left by an earlier FLIP must not hide a detached close from this drain.
            flip_close_pin_ = false;
            fliplisten_quiesce();
            if (!flip_session_drain_refused() && !flip_immovable_refused() && accepts_quiesced() &&
                flip_io_drained() && flip_io_drain_ordered() && flip_output_hold()) {
                // Hold every close before it leaves ThreadCtx::clients until the FLIP retires.
                // Late accept handoffs may still append here; the coordinator waits for their
                // reservations before planning. A converting IO releases the pin once its
                // ClientPrepare is decided.
                flip_close_pin_ = true;
                srv_->flip_ack(self_->id(), stage);
            }
        } else if (stage == FlipStage::IoPrepare && flip_owed(stage)) {
            if (!flip_output_plan())
                srv_->flip_note_failure("ERR FLIP could not reserve socket-output handover");
            if (!fliplisten_prepare())
                srv_->flip_note_failure("ERR FLIP could not register destination listeners");
            if (!prepare_client_transfer_capacity(srv_->flip_incoming_clients(self_->id())))
                srv_->flip_note_failure("ERR FLIP could not reserve destination connection state");
            srv_->flip_ack(self_->id(), stage);
        } else if (stage == FlipStage::ClientPrepare && flip_owed(stage)) {
            const bool converting_to_ex = srv_->flip_candidate_target(self_->id()) == Role::Ex;
            if (converting_to_ex) quiesce_accepts_for_conversion();
            const uint32_t planned = srv_->flip_source_clients(self_->id());
            if (planned && flip_prepare_epoch_ != srv_->flip_epoch()) {
                flip_skip_stayers();
                std::string ready_error;
                if (!flip_candidate_clients_ready(ready_error)) {
                    // A busy pipelined connection can drain while dispatch is held. Leave the epoch
                    // unclaimed and retry readiness on each pass; report failure only at the FLIP deadline.
                    // A transient in-flight reply must not veto preparation, and a stuck connection must
                    // still fail rather than bypass the quiescence fences.
                    if (srv_->flip_timed_out()) {
                        flip_prepare_epoch_ = srv_->flip_epoch();
                        srv_->flip_note_failure("ERR FLIP cannot quiesce a connection: " +
                                                ready_error);
                    }
                } else {
                    flip_prepare_epoch_ = srv_->flip_epoch();
                    flip_dropped_local_ = flip_skipped_local_;
                    if (!reserve_client_transfer_state(planned)) {
                        srv_->flip_note_failure(
                            "ERR FLIP could not reserve source connection state");
                    } else {
                        for (uint32_t ordinal = 0; ordinal < planned; ordinal++) {
                            Client* client = srv_->flip_client_at(self_->id(), ordinal);
                            if (!client) continue;            // retained on this surviving source
                            if (client->closing()) continue;  // dropped below, never detached
                            std::string error;
                            if (!prepare_client_transfer(
                                    client, srv_->flip_client_destination(self_->id(), ordinal),
                                    error)) {
                                srv_->flip_note_failure("ERR FLIP could not detach a connection: " +
                                                        error);
                                break;
                            }
                        }
                    }
                }
            }
            const bool accepts_ready = !converting_to_ex || accepts_quiesced();
            // While the quiesce retry above has not yet claimed the epoch, no prepare has run and
            // client_transfers_prepared() is vacuously true over an empty migration list -- the
            // mismatch test below would misread "still draining" as "set changed" and kill the
            // flip on its first not-ready iteration. Judge outcomes only after the prepare
            // actually ran for THIS flip epoch.
            const bool prepared_this_epoch =
                planned == 0 || flip_prepare_epoch_ == srv_->flip_epoch();
            // A planned connection closing before its detach, or whose detach lost the race with
            // its peer's EOF (cancelled, then held closing by the pin), stays out of the transfer.
            if (planned && prepared_this_epoch)
                flip_drop_closing_planned(planned, converting_to_ex);
            const uint32_t expected = planned - (planned ? flip_dropped_local_ : 0);
            const bool transfers_prepared = client_transfers_prepared();
            // A converting IO keeps no connection. Once every remaining planned connection is
            // detached (none can close any more), its dropped ones finish closing before
            // ClientInstall, which waits for them while reading Placement before any role store.
            if (converting_to_ex && prepared_this_epoch && transfers_prepared &&
                client_migrations_.size() == expected)
                flip_close_pin_ = false;
            if (prepared_this_epoch && transfers_prepared &&
                client_migrations_.size() == expected && accepts_ready)
                srv_->flip_ack(self_->id(), stage);
            else if (prepared_this_epoch && transfers_prepared &&
                     client_migrations_.size() != expected)
                srv_->flip_note_failure(
                    "ERR FLIP source connection set changed during reversible preflight");
        } else if (stage == FlipStage::ClientCommit && flip_owed(stage)) {
            fliplisten_install();
            if (srv_->flip_source_clients(self_->id()))
                commit_prepared_client_transfers_impl<kEp>();
            // Ownership is already published: discard source pointers without dereferencing.
            flip_held_output_.clear();
            srv_->flip_ack(self_->id(), stage);
        } else if (stage == FlipStage::ClientInstall && flip_owed(stage)) {
            const bool converting_to_ex = srv_->flip_candidate_target(self_->id()) == Role::Ex;
            // EX is frozen at this stage, so this execution/transit drain fences notify,
            // pub/sub, tracking, and client-scatter messages which were posted just after a peer's
            // earlier IoDrain acknowledgement. The global event count prevents every consumer
            // from acknowledging while a payload is still between queues. Listener accepts stay
            // cancelled until the final quota check and retained-descriptor admission barrier.
            if (flip_io_drained() && self_->client_transfers_quiesced() &&
                (!converting_to_ex || accepts_quiesced())) {
                flip_output_observe();
                srv_->flip_ack(self_->id(), stage);
            }
        } else if (stage == FlipStage::RoleReady && flip_owed(stage)) {
            refresh_save_cron_writer();
            if (flip_pubsub_rehome_epoch_ != srv_->flip_epoch()) {
                flip_pubsub_rehome_epoch_ = srv_->flip_epoch();
                pubsub_rehome_local(flip_pubsub_rehome_epoch_);
            }
            if (self_->client_transfers_quiesced() &&
                self_->client_count() == srv_->flip_client_quota(self_->id()) &&
                srv_->pubsub_inflight() == 0)
                srv_->flip_ack(self_->id(), stage);
        } else if (stage == FlipStage::Rollback && flip_owed(stage)) {
            const bool converting_to_ex = srv_->flip_candidate_target(self_->id()) == Role::Ex;
            fliplisten_quiesce();
            if (client_transfers_prepared() && accepts_quiesced()) {
                cancel_prepared_client_transfers_impl<kEp>();
                flip_output_release();
                if (converting_to_ex && !restore_accepts_after_rollback()) return 1;
                srv_->flip_ack(self_->id(), stage);
            }
        }

        // Phase 3: let the coordinator decide rollback and advance acknowledged stages.
        if (self_->id() != srv_->flip_coordinator()) return 1;

        std::string failure;
        // A pending SIGTERM/SIGINT stop is served by the save cron, which no IO runs while
        // a FLIP stage is live. Withdraw a reversible FLIP at once (later stages are bounded and
        // complete); a FLIP begun while the stop is pending is withdrawn the same way.
        if (stage < FlipStage::ClientCommit && stage != FlipStage::Rollback &&
            srv_->signal_shutdown_pending())
            srv_->flip_note_failure("ERR FLIP aborted: the server is shutting down");
        if (stage < FlipStage::ClientCommit && stage != FlipStage::Rollback &&
            srv_->flip_timed_out())
            srv_->flip_note_failure("ERR FLIP timed out before the ownership commit");
        const bool failed = srv_->flip_failed(failure);
        if (failed && stage < FlipStage::ClientCommit && stage != FlipStage::Rollback) {
            flip_enter_rollback(failure);
            return 1;
        }

        switch (stage) {
            case FlipStage::IoDrain:
                if (srv_->flip_all_role_acked(Role::Ifid, stage) &&
                    srv_->flip_accept_handoffs_drained()) {
                    if (!srv_->flip_build_client_plan(flip_client_, failure))
                        flip_enter_rollback(failure);
                    else if (!fliplisten_plan())
                        flip_enter_rollback("ERR FLIP could not reserve listener handover");
                    else
                        flip_publish_stage(FlipStage::IoPrepare);
                }
                break;
            case FlipStage::IoPrepare: {
                bool ex_io_prepared = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); tid++)
                    if (srv_->flip_candidate_target(tid) == Role::Ifid &&
                        !srv_->flip_acked(tid, stage))
                        ex_io_prepared = false;
                if (srv_->flip_all_role_acked(Role::Ifid, stage) && ex_io_prepared)
                    flip_publish_stage(FlipStage::ExDrain);
                break;
            }
            case FlipStage::ExDrain:
                if (srv_->flip_all_role_acked(Role::Ex, stage)) {
                    if (!srv_->flip_reserve_shard_plan(failure))
                        flip_enter_rollback(failure);
                    else
                        flip_publish_stage(FlipStage::ClientPrepare);
                }
                break;
            case FlipStage::ClientPrepare:
                if (srv_->flip_all_role_acked(Role::Ifid, stage)) {
                    // Serialize the irreversible listener/ownership commit with cold close refusal.
                    // A failure observed under this mutex prevents entering ClientCommit.
                    std::lock_guard<std::mutex> lock(srv_->flip_error_mu_);
                    if (!srv_->flip_failed_.load(std::memory_order_acquire)) {
                        fliplisten_commit();
                        flip_publish_stage(FlipStage::ClientCommit);
                    }
                }
                break;
            case FlipStage::ClientCommit:
                if (srv_->flip_all_role_acked(Role::Ifid, stage))
                    flip_publish_stage(FlipStage::ClientInstall);
                break;
            case FlipStage::ClientInstall:
                if (srv_->flip_all_role_acked(Role::Ifid, stage))
                    flip_commit_roles_and_evacuate_shards();
                break;
            case FlipStage::RoleReady: {
                bool ready = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
                    const Role target = srv_->flip_candidate_target(tid);
                    if (target != Role::Idle && srv_->thread(tid).ready_role() != target)
                        ready = false;
                }
                if (ready) {
                    if (srv_->flip_all_role_acked(Role::Ifid, stage)) {
                        flip_publish_stage(FlipStage::ShardCommit);
                        flip_publish_stage(FlipStage::ExInstall);
                    }
                }
                break;
            }
            case FlipStage::ExInstall:
                if (srv_->flip_all_role_acked(Role::Ex, stage) && fliplisten_finish(false)) {
                    srv_->flip_finish_active();
                    finish_flip_command();
                }
                break;
            case FlipStage::Rollback:
                if (srv_->flip_all_role_acked(Role::Ifid, stage) &&
                    srv_->flip_all_role_acked(Role::Ex, stage) && fliplisten_finish(true)) {
                    srv_->flip_refuse_active();
                    finish_flip_command(failure.empty() ? "ERR FLIP refused" : failure.c_str());
                }
                break;
            default:
                break;
        }
        flip_wake_all();
        return 1;
#endif
    }

    // Adopt a live accepted/handed-off client on its destination IO worker. Requires an
    // owned fd and reserved global client slot; transfer reception supplies cross-thread
    // visibility before entry. Install local epoll/WB/catalog state before arming input.
    // Registration failure enters deferred close. SQE starvation keeps the client active
    // for receive retry; container/catalog allocation recovery is not established here.
    /* TOMO_TOOL_FUNCTION adopt_client */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND adopt_client */ adopt_client(Client* c, bool unix_socket,
                                                        bool tls_socket = false) {
        // ARMED ONCE FOR THIS OWNERSHIP TENURE. Both directions are edge triggered. Normal teardown
        // still lets ::close() deregister; migration alone pre-registers destination + rollback
        // interests and removes the old tenure's original registration around the owner edge.
        // Registration belongs here rather than at accept because an AF_UNIX connection can be
        // accepted by one IO thread and owned by another.
        if constexpr (kEp) {
            if (!set_nonblocking(c->fd()) ||
                !ep_.add(c->fd(), EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
                         ur_tag(UrKind::Recv, c))) {
                std::fprintf(stderr, "epoll registration failed for client fd %d\n", c->fd());
                self_->sig().accept_err++;
                self_->add_client(c);
                c->set_wb_slot(self_->assign_wb_slot(c));
                wb_group_attach(*c);
                close_client(c);
                return;
            }
        }
        if (!unix_socket) {
            int one = 1;
            setsockopt(c->fd(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            const uint32_t interval = srv_->tcp_keepalive();
            if (interval) {
                setsockopt(c->fd(), SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
                const int idle = static_cast<int>(interval);
                const int intvl = std::max(1, idle / 3);
                const int count = 3;
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
                setsockopt(c->fd(), IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
            }
        }
        c->set_last_interaction_s(cached_now_s_ ? cached_now_s_
                                                : static_cast<uint32_t>(now_ns() / 1000000000ull));
        c->set_ifid_thread(self_->id());
        // The armed lane's cold counters belong to whichever thread owns the connection; this is
        // the one place ownership is taken (accept, AF_UNIX handoff, and migration rollback all
        // arrive here), and the migration edge re-points it for the destination.
        c->rob().set_read_local_arm_stats(self_->read_local_arm_stats_or_null());
        // The ready-mask slot is assigned immediately: WE are the sender, for life.
        c->set_wb_slot(self_->assign_wb_slot(c));
        wb_group_attach(*c);
        self_->add_client(c);
        const std::string addr = socket_address(c->fd(), unix_socket, true);
        const std::string laddr = socket_address(c->fd(), unix_socket, false);
        const uint64_t accepted_ms = cached_now_ms_ ? cached_now_ms_ : now_ns() / 1000000ull;
        command_client_connected(c, addr.c_str(), laddr.c_str(), unix_socket, accepted_ms);
        climon_track_client(c);
        if (tls_socket) {
            TlsConn* tls = tls_slot_conn(c);
            if (tls && tls->fd_handshake()) {
                (void)drive_tls<kEp, Fused>(c);
                if (!c->closing() && tls->ktls())
                    arm_recv<kEp>(c);
                else if (!c->closing() && tls->memory_userspace())
                    arm_tls_recv<kEp, Fused>(c);
            } else {
                arm_tls_recv<kEp, Fused>(c);
            }
        } else {
            // Multishot receive: plain TCP only; TLS and AF_UNIX keep single-shot recv.
            if (__builtin_expect(msr_on_, false) && !unix_socket) c->msr_set(Client::kMsrEligible);
            arm_recv<kEp>(c);
        }
        // Keep the client reachable after SQE starvation: the active-set read phase retries
        // receive arming until it succeeds. An accepted client with no receive and no active-set
        // entry has no future event that can make it progress.
        mark_active(c);
    }

    uint32_t flush_handoffs() {
        uint32_t sent = 0;
        while (!pending_handoffs_.empty()) {
            Client* c = pending_handoffs_.front();
            ThreadCtx& target = srv_->thread(c->ifid_thread());
            if (!target.post_client(self_->id(), c, ring_, self_->sig())) break;
            pending_handoffs_.pop_front();
            sent++;
        }
        return sent;
    }

    // Consume the original receive completion on the issuing IO worker. The kernel has
    // released its buffer pointer at entry; preserve bytes racing migration cancellation
    // without parsing on the departing owner. Live normal clients commit bytes then parse
    // and remain active. EOF enters the drain lifecycle; failures/limits close, while a
    // cancel used for buffer maintenance keeps the connection eligible for retry.
    /* TOMO_TOOL_FUNCTION on_recv */
    template <bool HasTls, bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_recv */ on_recv(Client* c, int res) {
        c->set_recv_armed(false);  // the kernel has released its pointer
        if (res > 0)
            self_->sig().net_input_bytes.store(
                self_->sig().net_input_bytes.load(std::memory_order_relaxed) +
                    static_cast<uint64_t>(res),
                std::memory_order_relaxed);
        if (find_client_migration(c)) {
            // The original Recv CQE, not the cancel CQE, is the old-ring pointer fence. Preserve
            // bytes which won the race with cancellation but do not parse them on the losing owner.
            if (res > 0) {
                c->commit_read(static_cast<size_t>(res));
                if (query_buffer_exceeded(*c)) {
                    cancel_client_transfer<kEp>(c);
                    close_client(c);
                    return;
                }
                (void)finish_client_transfer<kEp>(c);
            } else if (res == -ECANCELED) {
                (void)finish_client_transfer<kEp>(c);
            } else {
                // Rollback normally re-arms reception. EOF already released the
                // original kernel pin; hold admission across that rollback.
                const bool eof = res == 0 && !c->closing();
                if (eof) c->set_recv_armed(true);
                cancel_client_transfer<kEp>(c);
                if (eof)
                    receive_fin(c, true);
                else
                    close_client(c);
            }
            return;
        }
        // A send error can close the fd while this recv is still owned by io_uring. The Client stays
        // alive until this CQE arrives, but it is a corpse: positive bytes must not resurrect it by
        // parsing and dispatching new Tasks after the teardown quiescence fence.
        if (c->dead()) return;
        if (res <= 0) {
            // Only the original Recv CQE releases the kernel's raw buffer pointer. A cancel
            // acknowledgement is insufficient. Migration already consumed its own cancels above.
            if (res == -ECANCELED && !c->closing()) {
                client_buffer_cron(c);
                mark_active(c);
                return;
            }
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), res == 0 ? "recv_eof" : "recv_error",
                            std::source_location::current(), res);
#endif
            if (!c->closing() && c->is_tls() && (res == 0 || res == -EIO))
                receive_tls_end(c);
            else if (res == 0 && !c->closing())
                receive_fin(c, true);
            else
                close_client(c);
            return;
        }
        // Adaptive receive: count this receive toward the connection's switch back to multishot.
        if constexpr (!kEp)
            if (__builtin_expect(msr_on_, false)) msr_single_recv(c, res);
        c->commit_read(static_cast<size_t>(res));
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
        if (!pass_requests_local || !pass_requests_local->limit() || c->is_tls()) {
            if constexpr (HasTls) {
                if (c->is_tls())
                    parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
                else
                    parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
            } else {
                parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
            }
        }
        // Deliberately NOT re-armed here. flush_ready() re-arms AFTER it may have reset the read
        // buffer; arming first would leave the kernel holding a pointer that the reset then moves.
        mark_active(c);
    }

    // Consume one multishot receive completion (plain TCP connections on the
    // io_uring engine) on the issuing IO worker. msr_complete copies the provided buffer's bytes
    // into the read buffer through the same commit path as on_recv, returns or parks the buffer,
    // and settles end-of-request, migration, close and corpse states (recv_multishot.inc). Only
    // freshly committed bytes of a live connection reach the parser, exactly as in on_recv; the
    // request stays armed while IORING_CQE_F_MORE is set, so nothing is re-armed here either.
    /* TOMO_TOOL_FUNCTION on_recv_multishot */
    template <bool Fused = false>
    void /* TOMO_TOOL_BIND on_recv_multishot */ on_recv_multishot(io_uring_cqe* cqe) {
        Client* c = ur_ptr<Client>(cqe->user_data);
        if (!msr_complete(c, cqe->res, cqe->flags)) return;
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
        if (!pass_requests_local || !pass_requests_local->limit())
            parse_entry<false, Fused ? kGenthreadIfidBatchOps : 0>(c);
        mark_active(c);
    }

    // Advance this IO-owned client's TLS handshake, pending output, and plaintext parsing.
    // Requires no pinned inbound BIO frontier during SSL read/handshake. flush_ready's
    // io_uring path skips this call while recv_armed(); on_tls_recv commits the BIO first,
    // and adopt_client runs before receive arming. Socket-poll and epoll callers may have
    // recv_armed() set: poll arming and epoll's owed-edge flag pin no BIO frontier.
    // Borrow the TLS slot, flush output before further reads,
    // and grow receive storage only at ROB quiescence. WANT_READ/WRITE arms retry readiness;
    // Terminal input enters the EOF admission drain before teardown. True means the TLS engine has
    // not failed or is waiting, not that application work necessarily progressed.
    /* TOMO_TOOL_FUNCTION drive_tls */
    template <bool kEp, bool Fused = false>
    bool /* TOMO_TOOL_BIND drive_tls */ drive_tls(Client* c) {
        ScriptBusyTransportGuard busy_failure{*this, c};
        TlsConn* tls = tls_slot_conn(c);
        if (!tls) return false;
        if (tls->input_ended) return true;
        if (tls->ktls()) return true;

        if (tls->handshaking() && tls->fd_handshake()) {
            const TlsOp result = tls->handshake();
            if (result == TlsOp::WantRead || result == TlsOp::WantWrite) {
                if (result == TlsOp::WantRead)
                    self_->sig().tls_want_read++;
                else
                    self_->sig().tls_want_write++;
                arm_tls_socket_poll<kEp>(c, result);
                return true;
            }
            if (result == TlsOp::Progress) {
                self_->sig().tls_handshakes_completed++;
                if (tls->ktls())
                    self_->sig().tls_ktls_active++;
                else
                    self_->sig().tls_ktls_fallback++;
            } else {
                self_->sig().tls_handshakes_failed++;
                if (!tls->last_error().empty())
                    std::fprintf(stderr, "TLS client %llu: %s\n",
                                 static_cast<unsigned long long>(c->id()),
                                 tls->last_error().c_str());
                close_client(c);
                return false;
            }
            if (tls->ktls()) return true;
        }

        if (tls->socket_userspace() && tls->has_pinned_plain()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            if (tls->has_pinned_plain()) {
                arm_tls_socket_poll<kEp>(c, tls->wanted());
                return true;
            }
        }

        if (tls->output_pending() || c->send_inflight()) {
            (void)wb_.pump_tls<kEp, false>(*c, *tls);
            return !tls->failed();
        }

        if (tls->handshaking()) {
            const TlsOp result = tls->handshake();
            if (result == TlsOp::WantRead)
                self_->sig().tls_want_read++;
            else if (result == TlsOp::WantWrite)
                self_->sig().tls_want_write++;
            else if (result == TlsOp::Progress) {
                self_->sig().tls_handshakes_completed++;
                self_->sig().tls_ktls_fallback++;
            }
            (void)wb_.pump_tls<kEp, false>(*c,
                                           *tls);  // alerts and handshake flights are flushed first
            if (result == TlsOp::Error || result == TlsOp::GracefulEof) {
                self_->sig().tls_handshakes_failed++;
                if (!tls->last_error().empty())
                    std::fprintf(stderr, "TLS client %llu: %s\n",
                                 static_cast<unsigned long long>(c->id()),
                                 tls->last_error().c_str());
                close_client(c, tls->output_pending() || c->send_inflight());
                return false;
            }
            if (!tls->connected() || tls->output_pending() || c->send_inflight()) return true;
        }

        [[maybe_unused]] bool decrypted = false;
        while (tls->connected()) {
            size_t avail = 0;
            bool may_grow = c->rob().quiesced();
            char* dst = c->read_space(kRbufInitial, avail, may_grow, proto_max_bulk_len_,
                                      query_buffer_limit(*c), queued_query_bytes(*c));
            if (!dst) break;
            const TlsIoResult result = tls->read_plain(dst, avail);
            if (result.op == TlsOp::Progress) {
                // Only decrypted bytes enter the RESP buffer. Ciphertext counts are committed to
                // the BIO in on_tls_recv and can never reach this cursor.
                c->commit_read(result.bytes);
                self_->sig().net_input_bytes.store(
                    self_->sig().net_input_bytes.load(std::memory_order_relaxed) + result.bytes,
                    std::memory_order_relaxed);
                c->set_last_interaction_s(cached_now_s_);
                if (query_buffer_exceeded(*c)) {
                    close_client(c);
                    return false;
                }
                self_->sig().tls_plaintext_input_bytes += result.bytes;
                decrypted = true;
                if (tls->output_pending()) {
                    (void)wb_.pump_tls<kEp, false>(*c, *tls);
                    break;
                }
                continue;
            }
            if (result.op == TlsOp::WantRead) {
                self_->sig().tls_want_read++;
                if (tls->socket_userspace()) arm_tls_socket_poll<kEp>(c, result.op);
            } else if (result.op == TlsOp::WantWrite) {
                self_->sig().tls_want_write++;
                if (tls->socket_userspace())
                    arm_tls_socket_poll<kEp>(c, result.op);
                else
                    (void)wb_.pump_tls<kEp, false>(*c, *tls);
            } else {
                // Do not send close_notify before accepted application work has drained.
                receive_tls_end(c);
            }
            break;
        }
        {
            if (decrypted || c->rpos() < c->rlen())
                parse_entry<true, Fused ? kGenthreadIfidBatchOps : 0>(c);
        }
        return !tls->failed();
    }

    /* TOMO_TOOL_FUNCTION on_tls_socket_poll */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_tls_socket_poll */ on_tls_socket_poll(Client* c, int res,
                                                                    TlsOp wanted) {
        TlsConn* tls = tls_slot_conn(c);
        if (!tls) {
            close_client(c);
            return;
        }
        tls->set_poll_armed(wanted, false);
        c->set_recv_armed(tls->any_poll_armed());
        if (c->dead()) return;
        if (c->closing() || res < 0) {
            close_client(c);
            return;
        }
        (void)drive_tls<kEp, Fused>(c);
        mark_active(c);
    }

    /* TOMO_TOOL_FUNCTION on_tls_recv */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_tls_recv */ on_tls_recv(Client* c, int res) {
        c->set_recv_armed(false);
        TlsConn* tls = tls_engine(c);
        if (!tls) {
            close_client(c);
            return;
        }
        if (c->dead()) {
            tls->abandon_input();
            return;
        }
        if (res <= 0) {
            tls->abandon_input();
            if (res == 0 && !tls->handshaking())
                receive_tls_end(c);
            else
                close_client(c);
            return;
        }
        if (!tls->commit_input(static_cast<size_t>(res))) {
            std::fprintf(stderr, "TLS client %llu: ciphertext BIO commit rejected %d bytes\n",
                         static_cast<unsigned long long>(c->id()), res);
            close_client(c);
            return;
        }
        self_->sig().tls_ciphertext_input_bytes += static_cast<uint64_t>(res);
        c->set_last_interaction_s(cached_now_s_);
        (void)drive_tls<kEp, Fused>(c);
        mark_active(c);
    }

    static bool read_local_mget(const Op& op) {
        return op.spec && command_is_read_local_mget(*op.spec);
    }

    static void read_local_clear_reply(Op& op) {
        op.clear_reply();  // bytes AND the reply code
        op.zc_ptr = nullptr;
        op.zc_len = 0;
        op.zc_shard = -1;
    }

    // Attribute demoted reads to explicit live-write conflict (InflightWrite) or to the
    // arming fence (ArmTransient), which can recur after sidecar allocation failure.
    // Writes published before the first local read
    // have no descriptors, so they fence subsequent local reads until they retire. Keep
    // that transient distinct from steady-state key conflicts to diagnose repeated arming.
    static ReadLocalFallbackReason read_local_write_fallback_reason(const Rob<kRobWindow>& rob) {
        return rob.read_local_arm_fence_live() ? ReadLocalFallbackReason::ArmTransient
                                               : ReadLocalFallbackReason::InflightWrite;
    }

    // A demotion is planned before the stateful MONITOR/tracking gate. A complete plan is not
    // published until ACL and FLIP admit the current frame; per-producer reservations make that
    // later commit infallible. If the scatter snapshot window accepts only a prefix, that
    // prefix contains exclusively older, already-admitted reads and is committed before the
    // current frame crosses any stateful hook; the unconsumed frame is then safe to reparse.
    // MGET remains one ROB operation, but its cold fallback expands here through the
    // scatter planner into one owner Task per touched shard.
    // IO-worker-local reservation owner, also used by the fused executor on that same
    // physical thread. Borrows loop/client; owns scratch, unpublished scatter states, and
    // producer task credits until commit transfers them. Requires immutable live ROB metadata
    // and stable routing during the parse/owner pass. Destruction cancels unused credits and
    // scatter state; no work is published by preparation alone. Allocation/capacity refusal
    // leaves a retryable frame; partial success contains only older, already-admitted reads.
    [[gnu::cold, gnu::noinline]] void note_read_local_key_kept(
        Rob<kRobWindow>& rob, const bool* selected = nullptr, uint32_t pending = 0) {
        uint32_t kept = 0;
        if (selected) {
            for (uint32_t i = 0; i < pending; ++i) kept += !selected[i];
        } else {
            uint64_t ids[kRobWindow];
            kept = rob.collect_pending_read_local(0, false, ids, kRobWindow);
        }
        if (kept) srv_->rl_drain_counters(self_->id()).note_key_kept(kept);
    }

    class /* TOMO_TOOL_BIND ReadLocalDemotionPlan */ ReadLocalDemotionPlan {
    private:
        enum class ReadKind : uint8_t { Ordinary, Scatter, Error };

        // Scratch owned by one demotion plan. ids/reasons/kinds/scatter/scatter_tasks are
        // initialized for the whole selected set. A partial plan shrinks count_ to the prepared
        // prefix; commit_reads still reads suffix ids/reasons in
        // [partial_begin_, partial_begin_ + partial_count_). owners/remaining are valid below
        // nowners_. Scatter pointers own unpublished states until commit or discard; arrays are
        // worker-private and rely on the enclosing ROB/window bounds, with no atomic publication.
        struct Storage {
            uint64_t ids[kRobWindow];
            ScatterState* scatter[kRobWindow];
            uint16_t scatter_tasks[kRobWindow];
            ReadKind kinds[kRobWindow];
            ReadLocalFallbackReason reasons[kRobWindow];
            uint32_t owners[kMaxThreads];
            uint32_t remaining[kMaxThreads];
        };

    public:
        ReadLocalDemotionPlan() = default;
        ~ReadLocalDemotionPlan() { cancel(); }
        ReadLocalDemotionPlan(const ReadLocalDemotionPlan&) = delete;
        ReadLocalDemotionPlan& operator=(const ReadLocalDemotionPlan&) = delete;

        // Prepare on the client's IO/fused worker with an inactive plan and valid fallback
        // arrays/reason. Select overlapping pending reads, close MGET overlap transitively,
        // and reserve every destination's producer credits before any hook can commit.
        // Returns true for no work, a complete plan, or a partial older-read prefix; callers
        // must inspect partial(). False cancels prepared resources for retry. Invalid argument
        // combinations abort. No task or ROB completion is published here.
        bool prepare(IoLoop& loop, Client* client, uint64_t hash, bool require_hash_match,
                     int32_t reserve_shard = -1,
                     ReadLocalFallbackReason reason = ReadLocalFallbackReason::ContextOwnerKey,
                     bool reserve_current_without_reads = false,
                     const uint64_t* fallback_ids = nullptr,
                     const ReadLocalFallbackReason* fallback_reasons = nullptr,
                     uint32_t fallback_count = 0, const Op* intersect_command = nullptr,
                     bool intersect_filter_miss = false) {
            // Phase 1: validate the request and refine precise write hazards before early exits.
            if (loop_ || !client) std::abort();
            if (reason == ReadLocalFallbackReason::None) std::abort();
            if ((fallback_ids == nullptr) != (fallback_reasons == nullptr) ||
                (fallback_count != 0) != (fallback_ids != nullptr) ||
                (fallback_count && intersect_command) ||
                (intersect_filter_miss && !intersect_command))
                std::abort();
            Rob<kRobWindow>& rob = client->rob();
            // The variadic registry routes even one-key DEL/UNLINK here,
            // after mark_current_write() staged a conservative generation. Refine
            // this already-taken broad-write edge before either early-out: younger
            // reads need the point hash even when there are no pending older reads.
            // Ordinary GET/SET never enter this classification. The executor/scatter
            // route uses xshard_prepare, which handles argc==2.
            if (reason == ReadLocalFallbackReason::InflightWrite && !require_hash_match &&
                reserve_shard < 0 && !fallback_count && !intersect_command) {
                Op& write = rob.at(rob.dispatch_id());
                if (write.spec && (write.spec->flags & CmdFlags::MultiShard) && write.argc() == 2 &&
                    (write.cmd_name().eq_icase("del") || write.cmd_name().eq_icase("unlink")) &&
                    loop.fused_executor_->read_local_point_writes_precise()) {
                    hash = FlatStore::hash_key(write.arg(1));
                    (void)rob.refine_current_write_hash(hash);
                    write.mark_read_local_precise_write();
                    require_hash_match = true;
                }
            }
            const bool reserve_current = reserve_current_without_reads && reserve_shard >= 0;
            // A caller that already walked a complete precise keyset may pass its authoritative
            // pending-filter miss. Consume it before reloading the same filter; hit/unknown remains
            // false and takes the exact-selection path below.
            if (!reserve_current && !fallback_count && intersect_filter_miss)
                return true;
            // Current intersect callers also passed a known hit when they reach the exact path.
            // Unknown remains safe without this shortcut: collecting an empty set returns below.
            if (!intersect_command && !rob.has_pending_read_local() && !reserve_current)
                return true;
            // Superset pre-check (ReadLocalPendingFilter, rob.h): the filter holds every key hash
            // any still-pending local read of this connection can touch, so a miss PROVES that no
            // pending read shares the point hash / any declared key of the exact command. The
            // ordinary disjoint write returns here without allocating or walking anything; a hit
            // runs the exact plan below. EX seeds are selected by id, and a reserved
            // current op needs the plan regardless of reads, so neither consults the filter.
            if (!reserve_current && !fallback_count && !intersect_command && require_hash_match &&
                !rob.read_local_pending_may_touch(hash)) {
                if (reason != ReadLocalFallbackReason::InflightWrite)
                    loop.note_read_local_key_kept(rob);
                return true;
            }
            // Select on the stack; Storage is only paid for once a read is actually demoted or
            // the current op must be reserved.
            // Phase 2: select pending reads and close transitive key overlap.
            uint64_t ids[kRobWindow];
            ReadLocalFallbackReason reasons[kRobWindow];
            bool selected[kRobWindow] = {};
            const uint32_t pending = rob.collect_pending_read_local(0, false, ids, kRobWindow);
            for (uint32_t i = 0; i < pending; i++) reasons[i] = reason;
            bool selective = false;
            bool any_selected = false;
            // The key-walking modes visit every pending read, so they also recompute the exact
            // pending-key filter and hand it back: false hits never accumulate.
            ReadLocalPendingFilter exact;
            bool exact_known = false;
            if (pending && fallback_count) {
                selective = true;
                for (uint32_t seed = 0; seed < fallback_count; seed++) {
                    if (fallback_reasons[seed] == ReadLocalFallbackReason::None) continue;
                    bool found = false;
                    for (uint32_t i = 0; i < pending; i++) {
                        if (ids[i] != fallback_ids[seed]) continue;
                        selected[i] = true;
                        any_selected = true;
                        reasons[i] = fallback_reasons[seed];
                        found = true;
                        break;
                    }
                    if (!found) std::abort();
                }
            } else if (pending && intersect_command) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] = read_local_commands_overlap_precise_keyset_collect(
                        rob.at(ids[i]), *intersect_command, exact);
#ifdef TOMO_RLKEY_NC_PLAN
                    selected[i] = false;
#endif
                    any_selected |= selected[i];
                }
            } else if (pending && require_hash_match) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] =
                        read_local_command_touches_hash_collect(rob.at(ids[i]), hash, exact);
#ifdef TOMO_RLKEY_NC_PLAN
                    selected[i] = false;
#endif
                    any_selected |= selected[i];
                }
            }
            if (exact_known) rob.reset_read_local_pending_filter(exact);
            if (selective && any_selected) {
                // MGET makes key overlap a graph rather than a single hash. Close every selective
                // parser or EX seed transitively: if a selected MGET touches an otherwise unrelated
                // key, its older/later local read of that key must join the same owner wave too.
                // With nothing selected the closure is the identity, so it is skipped.
                bool changed;
                do {
                    changed = false;
                    for (uint32_t i = 0; i < pending; i++) {
                        if (selected[i]) continue;
                        const Op& candidate = rob.at(ids[i]);
                        for (uint32_t prior = 0; prior < pending; prior++) {
                            if (!selected[prior] ||
                                !read_local_commands_overlap(candidate, rob.at(ids[prior])))
                                continue;
                            selected[i] = true;
                            reasons[i] = ReadLocalFallbackReason::ContextOwnerKey;
                            changed = true;
                            break;
                        }
                    }
                } while (changed);
            }
            // Only the transitive key closure leaves the lane. Disjoint pending reads
            // remain local; ROB retirement still preserves reply order.
            if (selective &&
                (any_selected || (!fallback_count && reason != ReadLocalFallbackReason::InflightWrite)))
                loop.note_read_local_key_kept(rob, selected, pending);
            uint32_t count = pending;
            if (selective) {
                uint32_t out = 0;
                for (uint32_t i = 0; i < pending; i++) {
                    if (!selected[i]) continue;
                    ids[out] = ids[i];
                    reasons[out] = reasons[i];
                    out++;
                }
                count = out;
            }
            if (!count && !reserve_current) return true;
            // Phase 3: prepare scatter state for the selected prefix and count owner demand.
            storage_.reset(new (std::nothrow) Storage);
            if (!storage_) return false;
            count_ = count;
            for (uint32_t i = 0; i < count_; i++) {
                storage_->ids[i] = ids[i];
                storage_->reasons[i] = reasons[i];
            }

            loop_ = &loop;
            client_ = client;
            for (uint32_t i = 0; i < count_; i++) {
                storage_->kinds[i] = ReadKind::Ordinary;
                storage_->scatter[i] = nullptr;
                storage_->scatter_tasks[i] = 0;
            }
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (read_local_mget(op)) {
                    read_local_clear_reply(op);
                    ScatterDispatch dispatch;
                    const ScatterPrepare prepared =
                        xshard_prepare(*loop.srv_, op, loop.scatter_pool_, loop.self_->id(),
                                       client->id(), dispatch, false, client);
                    if (prepared == ScatterPrepare::Backpressure) {
                        // A local run can contain more cross-shard reads than the
                        // snapshot window admits concurrently. Publish the already prepared ROB
                        // prefix as one ordered wave and leave this op plus the exact selected
                        // remainder tagged in the local lane. The next EX pass demotes only entries
                        // that overlap the unfinished owner wave; parser callers reparse their
                        // unconsumed current frame after the same prefix commit.
                        if (i) {
                            const uint32_t selected_count = count_;
                            partial_begin_ = i;
                            partial_count_ = selected_count - i;
                            count_ = i;
                            partial_ = true;
                            break;
                        }
                        cancel();
                        return false;
                    }
                    if (prepared == ScatterPrepare::Error) {
                        storage_->kinds[i] = ReadKind::Error;
                        continue;
                    }
                    if (prepared == ScatterPrepare::Ready) {
                        storage_->kinds[i] = ReadKind::Scatter;
                        storage_->scatter[i] = dispatch.state;
                        storage_->scatter_tasks[i] = dispatch.nshards;
                        for (uint32_t task = 0; task < dispatch.nshards; task++) {
                            const int32_t shard = xshard_dispatch_shard(dispatch, task);
                            if (shard < 0) std::abort();
                            add_owner(loop.srv_->worker_of_shard(shard));
                        }
                        continue;
                    }
                }
                if (op.shard < 0) std::abort();
                add_owner(loop.srv_->worker_of_shard(op.shard));
            }
            if (!partial_ && reserve_shard >= 0) {
                reserved_current_worker_ =
                    static_cast<int32_t>(loop.srv_->worker_of_shard(reserve_shard));
                add_owner(static_cast<uint32_t>(reserved_current_worker_));
            }

            // Phase 4: reserve all producer credits, rolling back every partial reservation on refusal.
            uint32_t reserved = 0;
            for (; reserved < nowners_; reserved++) {
                if (!loop.srv_->thread(storage_->owners[reserved])
                         .reserve_task_slots(loop.self_->id(), storage_->remaining[reserved]))
                    break;
            }
            if (reserved != nowners_) {
                for (uint32_t i = 0; i < reserved; i++)
                    loop.srv_->thread(storage_->owners[i])
                        .cancel_task_reservation(loop.self_->id(), storage_->remaining[i]);
                discard_prepared_reads();
                clear();
                return false;
            }
            reservations_live_ = true;
            return true;
        }

        bool active() const { return loop_ != nullptr; }
        bool current_reserved() const { return reserved_current_worker_ >= 0; }
        bool partial() const { return partial_; }
        uint32_t read_count() const { return count_; }

        // Commit a prepared plan on the same IO/fused worker after its admission gates pass.
        // The selected local reads already occupy published ROB slots. Transfer scatter ownership
        // to those Ops and release-post tasks using reserved credits; release-store Done for
        // local errors. Preserve fallback tags on an uncommitted suffix. This consumes the read
        // prefix once, retaining a current-operation reservation if needed; invalid accounting
        // aborts, and this phase has no queue-capacity refusal.
        void commit_reads() {
            if (!loop_) return;
            Rob<kRobWindow>& rob = client_->rob();
            bool completed_locally = false;
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (loop_->wb_group_policy()) op.wb_owners_lo = op.wb_owners_hi = 0;
                if (storage_->kinds[i] == ReadKind::Error) {
                    rob.complete_pending_read_local(storage_->ids[i]);
                    op.state.store(OpState::Done, std::memory_order_release);
                    completed_locally = true;
                    continue;
                }
                if (storage_->kinds[i] == ReadKind::Scatter) {
                    ScatterState* state = storage_->scatter[i];
                    if (!state || !storage_->scatter_tasks[i]) std::abort();
                    ScatterDispatch dispatch;
                    dispatch.state = state;
                    dispatch.nshards = storage_->scatter_tasks[i];
                    op.attach_scatter_state(state);
                    storage_->scatter[i] = nullptr;  // the Op/IO retirement path owns it now
                    loop_->self_->note_command(op.spec->id);
                    for (uint32_t task = 0; task < dispatch.nshards; task++) {
                        const int32_t shard = xshard_dispatch_shard(dispatch, task);
                        const uint32_t worker = loop_->srv_->worker_of_shard(shard);
                        if (loop_->wb_group_policy()) wblat::route(*client_, op, storage_->ids[i], worker, true);
                        loop_->srv_->thread(worker).post_task_reserved_quiet(
                            loop_->self_->id(), Task{client_, storage_->ids[i], shard, state},
                            loop_->self_->sig());
                        consume(worker);
                        loop_->touch_worker(worker);
                    }
                } else {
                    const uint32_t worker = loop_->srv_->worker_of_shard(op.shard);
                    if (loop_->wb_group_policy()) wblat::route(*client_, op, storage_->ids[i], worker);
                    loop_->srv_->thread(worker).post_task_reserved_quiet(
                        loop_->self_->id(), Task{client_, storage_->ids[i], -1, nullptr},
                        loop_->self_->sig());
                    consume(worker);
                    loop_->touch_worker(worker);
                }
                rob.publish_pending_read_local_to_owner(storage_->ids[i]);
            }
            // A partial plan's suffix is still local. Publish its exact fallback tags only after
            // the prepared prefix is irrevocable; cancel/backpressure before commit must leave the
            // lane untouched so a later EX pass can probe it normally.
            for (uint32_t i = 0; i < partial_count_; i++) {
                const uint32_t pending = partial_begin_ + i;
                loop_->fused_executor_->preserve_local_read_fallback(
                    client_, storage_->ids[pending], storage_->reasons[pending]);
            }
            if (count_) {
                ReadLocalStats& stats = loop_->self_->read_local_stats();
                for (uint32_t i = 0; i < count_; i++) {
                    loop_->fused_executor_->note_local_read_demoted(rob.at(storage_->ids[i]));
                    stats.note_fallback(storage_->reasons[i],
                                        read_local_mget(rob.at(storage_->ids[i])));
                    if (rob.at(storage_->ids[i]).spec->flags & CmdFlags::ReadLocalHash)
                        loop_->self_->read_local_hash_stats().note_fallback(storage_->reasons[i]);
                }
            }
            if (completed_locally) {
                // Error lowering can finish an MGET locally; release its fence through the
                // ordinary completion wake in both O1 modes.
                loop_->fused_executor_completion(client_);
            }
            count_ = 0;  // every prepared scatter/marker is now owned by its published Op
            if (reserved_current_worker_ < 0) {
                for (uint32_t i = 0; i < nowners_; i++)
                    if (storage_->remaining[i]) std::abort();
                clear();
            }
        }

        void post_current(const Task& task, uint32_t worker) {
            if (!loop_ || reserved_current_worker_ != static_cast<int32_t>(worker)) std::abort();
            if (loop_->wb_group_policy())
                wblat::route(*client_, client_->rob().at(task.op_id), task.op_id, worker, task.scatter != nullptr);
            loop_->srv_->thread(worker).post_task_reserved_quiet(loop_->self_->id(), task,
                                                                 loop_->self_->sig());
            consume(worker);
            loop_->touch_worker(worker);
            for (uint32_t i = 0; i < nowners_; i++)
                if (storage_->remaining[i]) std::abort();
            clear();
        }

    private:
        void add_owner(uint32_t worker) {
            uint32_t at = 0;
            while (at != nowners_ && storage_->owners[at] != worker) at++;
            if (at == nowners_) {
                if (nowners_ == kMaxThreads) std::abort();
                storage_->owners[nowners_] = worker;
                storage_->remaining[nowners_] = 0;
                nowners_++;
            }
            storage_->remaining[at]++;
        }

        void consume(uint32_t worker) {
            uint32_t at = 0;
            while (at != nowners_ && storage_->owners[at] != worker) at++;
            if (at == nowners_ || !storage_->remaining[at]) std::abort();
            storage_->remaining[at]--;
        }

        void discard_prepared_reads() {
            if (!loop_ || !client_) return;
            Rob<kRobWindow>& rob = client_->rob();
            for (uint32_t i = 0; i < count_; i++) {
                Op& op = rob.at(storage_->ids[i]);
                if (storage_->scatter[i]) {
                    xshard_abandon_unpublished(storage_->scatter[i], loop_->scatter_pool_,
                                               loop_->self_->id());
                    storage_->scatter[i] = nullptr;
                }
                if (read_local_mget(op)) read_local_clear_reply(op);
            }
        }

        void cancel() {
            if (!loop_) return;
            if (reservations_live_)
                for (uint32_t i = 0; i < nowners_; i++)
                    if (storage_->remaining[i])
                        loop_->srv_->thread(storage_->owners[i])
                            .cancel_task_reservation(loop_->self_->id(), storage_->remaining[i]);
            discard_prepared_reads();
            clear();
        }

        void clear() {
            loop_ = nullptr;
            client_ = nullptr;
            count_ = nowners_ = 0;
            partial_begin_ = partial_count_ = 0;
            reserved_current_worker_ = -1;
            reservations_live_ = false;
            partial_ = false;
            storage_.reset();
        }

        IoLoop* loop_ = nullptr;
        Client* client_ = nullptr;
        std::unique_ptr<Storage> storage_;
        uint32_t count_ = 0;
        uint32_t nowners_ = 0;
        uint32_t partial_begin_ = 0;
        uint32_t partial_count_ = 0;
        int32_t reserved_current_worker_ = -1;
        bool reservations_live_ = false;
        bool partial_ = false;
    };

public:
    /* TOMO_TOOL_FUNCTION fused_demote_local_read_batch */
    bool /* TOMO_TOOL_BIND fused_demote_local_read_batch */ fused_demote_local_read_batch(
        Client* client, const uint64_t* probed, const ReadLocalFallbackReason* fallbacks,
        uint32_t probed_count, uint32_t& demoted) {
        ReadLocalDemotionPlan plan;
        if (!plan.prepare(*this, client, 0, false, -1, ReadLocalFallbackReason::ContextOwnerKey,
                          false, probed, fallbacks, probed_count))
            return false;
        demoted = plan.read_count();
        if (!demoted) std::abort();
        plan.commit_reads();
        (void)flush_ifid_posts();
        return true;
    }

private:
    struct EmptyReadLocalDemotionPlan {};

    void touch_worker(uint32_t worker) {
        if (touched_[worker]) return;
        touched_[worker] = true;
        touched_list_[ntouched_++] = worker;
    }

    // Dispatch a prepared atomic write on its connection's IO worker. Requires nonempty
    // valid shard routing, an unpublished current ROB slot, and zero dispatch_needed_ entries.
    // Check every owner inbox before attaching state and publishing the group/ROB entry;
    // then release-post one ordered bundle per owner and defer their wakes to the parse tail.
    // Capacity refusal abandons unpublished scatter state and restores scratch to zero.
    // After publication a refused post or inconsistent shard total is an invariant abort.
    /* TOMO_TOOL_FUNCTION dispatch_atomic_scatter */
    __attribute__((noinline)) bool /* TOMO_TOOL_BIND dispatch_atomic_scatter */
    dispatch_atomic_scatter(Client* c, Op& op, const ScatterDispatch& dispatch) {
        // Only atomic writes enter this frame. Ordinary GET/SET and the plain scatter arm keep
        // their own scratch; no capacity-sized Task default construction lives on their frame.
        // Stack storage scales with this group's shards/participants and allocates no heap.
        const uint32_t nshards = dispatch.nshards;
        const uint32_t self_id = self_->id();
        struct Route {
            uint32_t owner;
            int32_t shard;
        };
        auto* routes = static_cast<Route*>(__builtin_alloca(sizeof(Route) * nshards));
        auto* participants = static_cast<uint32_t*>(
            __builtin_alloca(sizeof(uint32_t) * std::min(nshards, kMaxThreads)));
        uint32_t* const needed = dispatch_needed_;
        uint32_t nparticipants = 0;
        for (uint32_t i = 0; i < nshards; ++i) {
            const int32_t sid = xshard_dispatch_shard(dispatch, i);
            const uint32_t tid = srv_->worker_of_shard(sid);
            std::construct_at(routes + i, Route{tid, sid});
            if (needed[tid]++ == 0) participants[nparticipants++] = tid;
        }
        for (uint32_t p = 0; p < nparticipants; ++p) {
            const uint32_t tid = participants[p];
            if (srv_->thread(tid).task_free_slots(self_id) < needed[tid]) {
                // The only retry exit: no ROB publication or group count yet. Clear every
                // touched owner before abandoning, including those after the refusing owner.
                for (uint32_t q = 0; q < nparticipants; ++q) needed[participants[q]] = 0;
                xshard_abandon_unpublished(dispatch.state, scatter_pool_, self_id);
                return false;
            }
        }
        // Allocate the bundle only after capacity succeeds. Construct only the used Tasks,
        // including their zero enqueue stamps. Destruction is trivial after the queues copy them.
        static_assert(std::is_trivially_destructible_v<Task>);
        auto* posts = static_cast<Task*>(__builtin_alloca(sizeof(Task) * nshards));
        auto* participant_begin =
            static_cast<uint32_t*>(__builtin_alloca(sizeof(uint32_t) * nparticipants));
        const uint64_t op_id = c->rob().dispatch_id();
        op.attach_scatter_state(dispatch.state);
        if (wb_group_policy())
            for (uint32_t p = 0; p < nparticipants; ++p)
                wblat::route(*c, op, op_id, participants[p], true);
#if TOMO_STRICT_BUILD
        order::publish_nb(*c, op, dispatch.barrier, srv_->atomic_snapshot());
#endif
        c->atomic_group_started();
        c->rob().publish();
        uint32_t cursor = 0;
        for (uint32_t p = 0; p < nparticipants; ++p) {
            const uint32_t tid = participants[p];
            participant_begin[p] = cursor;
            cursor += needed[tid];
            needed[tid] = participant_begin[p];  // demand becomes this owner's fill cursor
        }
        for (uint32_t i = 0; i < nshards; ++i) {
            const auto route = routes[i];
            std::construct_at(posts + needed[route.owner]++, c, op_id, route.shard, dispatch.state);
        }
        // Restore zero-on-entry before every remaining exit, including invariant aborts.
        for (uint32_t p = 0; p < nparticipants; ++p) needed[participants[p]] = 0;
        if (cursor != nshards) std::abort();
        for (uint32_t p = 0; p < nparticipants; ++p) {
            const uint32_t tid = participants[p];
            const uint32_t begin = participant_begin[p];
            const uint32_t end = p + 1 < nparticipants ? participant_begin[p + 1] : nshards;
            // Capacity precedes publication; each owner receives one ordered bundle with one
            // queue-tail store. The parse pass folds notification for all touched owners.
            if (!srv_->thread(tid).post_tasks_quiet(self_id, posts + begin, end - begin,
                                                    self_->sig()))
                std::abort();
            touch_worker(tid);
        }
        return true;
    }

    [[gnu::cold]] [[gnu::noinline]] bool prepare_long_yield_diagnostic(Op* op) {
        if ((op->argc() == 2 || op->argc() == 3) &&
            op->arg(1).eq_icase("long-yield-diagnostics")) {
            uint64_t diagnostic_shard = 0;
            if (op->argc() == 2 || (command_parse_scan_cursor(op->arg(2), diagnostic_shard) &&
                                   diagnostic_shard < srv_->nshards())) {
                // Owner-private TLS must be read on the chosen shard's owner,
                // including in split placement; DEBUG is otherwise IO-local.
                op->hash = 0;
                op->shard = static_cast<int32_t>(diagnostic_shard);
                return true;
            }
        }
        return false;
    }

    template <class Take>
    [[gnu::cold]] [[gnu::noinline]] void script_busy_replay_client_post(Take& take) {
        Client* c = script_busy_client_posts_.front();
        script_busy_client_posts_.pop_front();
        take(c);
    }

    // ---- parse -> route -> publish -----------------------------------------------------------------
    // Parse buffered frames on the connection's IO owner. Requires stable receive storage and
    // a matching fused executor for local-read paths; NoBorrow selects handlers safe for TLS.
    // BatchOps bounds a fused pass; zero uses ROB capacity as the bound. Stamp one read cut/map before routing, publish ROB entries before
    // release-posting tasks, and advance input only once a reply or task is committed (empty
    // inline frames excepted). Full queues, barriers, or admission limits leave input for retry.
    // NeedInput means no complete frame was consumed this pass; an incomplete tail after
    // progress returns Progress. Protocol/size errors close or stage a closing reply. Completion is ordered by
    // the ROB, and touched owners receive their folded notifications before this pass returns.
    [[gnu::cold, gnu::noinline]] void note_strict_wait(StrictOrderEvent event);
    [[gnu::noinline]] bool strict_commits_visible() const;
#if TOMO_STRICT_BUILD
    [[gnu::noinline]] bool strict_older_writes_performed(Client& client);
#endif
    [[gnu::noinline]] uint64_t strict_retire_limit(Client& client);
    template <bool HasTls, bool kEp, bool Fused, bool Reordered = false>
    [[gnu::noinline]] uint32_t strict_serve();
    [[gnu::cold, gnu::noinline]] DispatchResult strict_script_busy_parse(Client* c);
    [[gnu::always_inline]] DispatchResult script_busy_parse_entry(Client* c) {
        if (__builtin_expect(strict_order_, false) && !kStrictBuild) return strict_script_busy_parse(c);
        return script_busy_parse(c);
    }
    [[gnu::noinline]] PubSubStartResult pubsub_start_publish_chained(Client* client, Op& op);
    void strict_tracking_send(const std::shared_ptr<PubSubNotificationChain>& chain);
    void strict_tracking_done(PubSubEvent& event);

    template <bool NoBorrow, uint32_t BatchOps>
    [[gnu::noinline]] DispatchResult strict_dispatch(Client* c);
    template <bool NoBorrow, uint32_t BatchOps>
    [[gnu::noinline]] DispatchResult r7_strict_dispatch(Client* c);

    template <bool NoBorrow, uint32_t BatchOps = 0>
    [[gnu::always_inline]] DispatchResult parse_entry(Client* c) {
        if (__builtin_expect(strict_order_, false))
            return strict_dispatch<NoBorrow, BatchOps>(c);
        return parse_and_dispatch<NoBorrow, BatchOps>(c);
    }
    template <bool NoBorrow, uint32_t BatchOps = 0>
    [[gnu::always_inline]] DispatchResult r7_parse_entry(Client* c) {
        if (__builtin_expect(strict_order_, false))
            return r7_strict_dispatch<NoBorrow, BatchOps>(c);
        return r7_parse_and_dispatch<NoBorrow, BatchOps>(c);
    }

    /* TOMO_TOOL_FUNCTION parse_and_dispatch */
    template <bool NoBorrow, uint32_t BatchOps = 0, bool Strict = false>
    DispatchResult /* TOMO_TOOL_BIND parse_and_dispatch */ parse_and_dispatch(Client* c) {
        // H1 candidate: while any thread's script is past busy-reply-threshold every thread
        // answers through the restricted busy parser (BUSY / allow-busy commands only).
        if (__builtin_expect(script_busy_active_, false) ||
            __builtin_expect(script_busy_global_->load(std::memory_order_relaxed) != 0, false)) {
            if constexpr (Strict && !kStrictBuild) return strict_script_busy_parse(c);
            else return script_busy_parse(c);
        }
        if constexpr (Strict && !kStrictBuild) {
            if (!c->rob().strict_all_finished()) {
                note_strict_wait(StrictOrderEvent::Unfinished);
                return DispatchResult::NeedInput;
            }
        }
        // Phase 1: snapshot connection limits, controller gates, and the pass read cut.
        // Split readers and fused batches need the same ROB hazards, MGET fence,
        // admission, and demotion protocol as the baseline fused reader.
        static constexpr bool Fused = (BatchOps == kGenthreadIfidBatchOps);
        [[maybe_unused]] const bool read_local_enabled =
            Fused && __builtin_expect(read_local_bookkeeping_, false);
        Client& conn = *c;
        if (__builtin_expect(query_buffer_exceeded(conn), false)) {
            force_close_client(c);  // Redis query-buffer overflow closes without a protocol reply.
            return DispatchResult::Error;
        }
        if constexpr (Strict && !kStrictBuild) {
            if constexpr (Fused)
                if (read_local_enabled) fused_executor_->strict_local_read_begin();
        } else {
        if constexpr (Fused)
            if (read_local_enabled && !fused_executor_->read_local_parse_slice())
                return DispatchResult::Progress;
        }
        Rob<kRobWindow>& rob = c->rob();
        wblat::GroupScope wb_group(*c, wb_group_policy());
        LoopSignals& sig = self_->sig();
        const uint32_t pass_rpos = conn.rpos();
        const char* const pass_rbuf = conn.rbuf();
        const uint32_t pass_rlen = conn.rlen();
        const uint32_t self_id = self_->id();
        auto task_free_slots = [&](ThreadCtx& owner) { return owner.task_free_slots(self_id); };
        auto post_task_quiet = [&](ThreadCtx& owner, const Task& task) {
            if (wb_group_policy()) wblat::route(*c, rob.at(task.op_id), task.op_id, owner.id(), task.scatter != nullptr);
            return owner.post_task_quiet(self_id, task, sig);
        };
        DispatchResult result = DispatchResult::Progress;
        bool head_candidate = true;  // only the pass's FIRST dispatch can be the direct head
        const uint8_t security_flags = srv_->security_flags();
        const bool auth_required = (security_flags & Server::kSecurityAuth) != 0;
        const bool acl_active = (security_flags & Server::kSecurityAcl) != 0;
        const bool notify_armed = notify_armed_;
        const uint64_t pass_max_bulk_len = proto_max_bulk_len_;
        const bool default_bulk_limit = pass_max_bulk_len == 512ull * 1024 * 1024;
        // IoDrain waits for this whole parse/post pass before opening ExDrain. A task whose
        // owner was sampled here therefore reaches that owner before it can acknowledge.
        const bool lb_pause_this_pass = lb_parse_paused([&] { return c->id(); });
        if (__builtin_expect(lb_pause_this_pass, false)) {
#ifdef TOMO_LB_STALL_DEBUG
            srv_->lb_debug_park(self_id, pass_rlen - pass_rpos);
#endif
            flip_fingerprint_finish_pass();
            return result;
        }
        // Idle can become a drain while parsing, but that drain cannot commit until this IO's
        // later ACK. A paused sample remains conservative through completion. All per-frame
        // map stamping, demotion and dispatch gates use this same decision; no mixed-stage
        // stamp can escape. The coordinator connection below retains its immediate live gate.
        const bool flip_pause_this_pass = flip_dispatch_paused();
        // ONE epoch for the whole parse pass, not one per op. Monotonicity needs the stamps to be
        // non-decreasing along the connection, not distinct: every op this pass parses may share
        // the pass's cut, and the next pass's cut is >= this one because the sequence only moves
        // forward. The freshness floor survives the fold -- the pass starts after the bytes it
        // parses arrived, so no read is ever older than its own arrival, which is what keeps the
        // disjoint-window case (a writer's reply fully precedes the reader's send) correct.
        // EXEC and scripts remain atomic at --atomic 0, including groups admitted after this
        // pass begins. Their future versions must be excluded even if tracking is idle now.
        uint64_t pass_read_cut = srv_->atomic_snapshot();
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if constexpr (Strict && !kStrictBuild) if (test_strict_after_cut_) test_strict_after_cut_();
#endif
        bool pass_hold = false;
        uint8_t pass_hold_bucket = 0;
        uint64_t pass_hold_end = 0;
        uint64_t batch_start_ops = 0;
        [[maybe_unused]] bool read_local_batch = false;
        // LANE ADMISSION: how many lane slots (pending local reads) this connection may
        // hold during this pass. UINT32_MAX unless the thread's local-read lane is under pressure,
        // in which case it is the lane divided among the active connections
        // (ExLoop::read_local_lane_quota). The pressure byte is tested FIRST and on its own,
        // because active_.size() would otherwise be evaluated eagerly on every pass and active_
        // lives on an IoLoop cache line this pass never otherwise touches -- see
        // read_local_lane_under_pressure(). Steady state: one byte test per pass on a line the pass
        // already owns; the per-op compare below is a popcount against a register.
        [[maybe_unused]] uint32_t read_local_quota = UINT32_MAX;
        if constexpr (Fused)
            if (read_local_enabled &&
                __builtin_expect(fused_executor_->read_local_lane_under_pressure(), false))
                read_local_quota = fused_executor_->read_local_lane_quota(active_.size());
        if constexpr (BatchOps != 0) batch_start_ops = sig.ops;
        // Split O1 needs no per-op schedule budget. This IO thread owns both parsing and
        // retirement, and no WB stage runs inside this parse pass: acquire() already stops at
        // the 64-slot ROB boundary. Local/error completions publish Done; they do not retire.
        for (;;) {
            // Phase 2: reserve a ROB slot and parse a frame without consuming retryable input.
            PassRequests* pass_budget = c->is_tls() ? nullptr : pass_requests_local;
            if (pass_budget && conn.rpos() < conn.rlen() && pass_budget->full()) break;
            PassRequestCharge request_charge(pass_budget, rob);
            if constexpr (BatchOps != 0)
                if (sig.ops - batch_start_ops >= BatchOps) break;
            // The coordinator's own connection already holds the unfinished FLIP head. Do not
            // parse behind it. Other connections may still parse the FLIP report/control command
            // below so live-vs-target remains observable while the dispatch barrier is active.
            // A FLIP command can start on this IO after the outer pass sampled Idle. Its own
            // unfinished head must still stop reparsing immediately. Test the private pointer
            // first: all other connections avoid this shared load entirely.
#if TOMO_SPLIT_BUILD
            if (__builtin_expect(c == flip_client_ && srv_->flip_dispatch_paused(), false)) break;
#endif
            if (c->scatter_barrier() || c->parse_backpressure()) break;
            if constexpr (Fused)
                if (read_local_enabled && rob.local_mget_fence_pending()) break;
            if constexpr (Strict && !kStrictBuild) {
#ifndef TOMO_STRICT_NC_FENCE
                if (!rob.strict_all_finished()) {
                    note_strict_wait(StrictOrderEvent::Unfinished);
                    if (conn.rpos() == pass_rpos) result = DispatchResult::NeedInput;
                    break;
                }
#endif
                if (!strict_commits_visible()) {
                    note_strict_wait(StrictOrderEvent::Watermark);
                    break;  // No connection completion wakes a watermark waiter.
                }
            }
            Op* op;
            bool immediate_stream = false;
            if constexpr (Fused) {
                op = read_local_enabled ? rob.acquire_read_local(conn.op_route_flags())
                                        : rob.acquire<true>(conn.op_route_flags());
                // Both fused arms set reply_code_ok_ and use coded replies;
                // only the split parser below keeps byte replies.
            } else {
                op = rob.acquire<false>(conn.op_route_flags());  // 2s keeps the byte path
            }
            if (!op) [[unlikely]] break;  // window full: backpressure; let replies drain first
            if (wb_group_policy()) wblat::prepare(*op);
            else {
                op->wb_dispatch_us = wb_clock_.now_us;
                op->wb_latency_sample = false;
            }
            using DemotionPlan =
                std::conditional_t<Fused, ReadLocalDemotionPlan, EmptyReadLocalDemotionPlan>;
            [[maybe_unused]] std::optional<DemotionPlan> read_local_demotion;
            if constexpr (Fused)
                if (read_local_enabled) {
                    read_local_demotion.emplace();
                    ++read_local_plan_constructions_;
                }
            [[maybe_unused]] bool read_local_owner_conflict = false;
            [[maybe_unused]] ReadLocalFallbackReason read_local_owner_conflict_reason =
                ReadLocalFallbackReason::None;
            [[maybe_unused]] ReadLocalFallbackReason read_local_fallback_reason =
                ReadLocalFallbackReason::None;
            [[maybe_unused]] bool extend_read_local_batch = false;
            [[maybe_unused]] bool read_local_mget_candidate = false;
            [[maybe_unused]] bool read_local_write_hazard = false;
            [[maybe_unused]] bool read_local_eligible_decided = false;
            [[maybe_unused]] bool read_local_eligible = false;
            [[maybe_unused]] bool read_local_commit_at_ordinary = false;
            [[maybe_unused]] bool read_local_commit_before_lowering = false;
            [[maybe_unused]] bool read_local_point_prehashed = false;
            // Keys a local read hands to Rob::mark_current_read_local: every MGET key hashed by
            // the eligibility walk below (no second hashing pass). A point read reports exactly
            // one hash and reaches mark_current_read_local_hash() without building a summary.
            [[maybe_unused]] ReadLocalPendingFilter read_local_pending_keys{};
            // Owner-task demand this read would need if demoted: GET one, MGET its touched-shard
            // bound. Computed once here; the lane room gate and the lane append both consume it.
            [[maybe_unused]] uint32_t read_local_lane_demand = 1;
            uint32_t pos = conn.rpos();
            const char* err = nullptr;
            op->rbuf_off = pos;
            // The authenticated path uses constant-folded parser limits. Pre-AUTH connections
            // use the smaller explicit limits; a nondefault bulk limit selects the bounded parser.
            bool security_check = auth_required && !conn.authenticated();
            ParseResult pr;
            if (__builtin_expect(conn.multibulk_pending(), false)) {
                pr = conn.resume_multibulk(pos, *op, &err, security_check ? 10 : 1024 * 1024,
                                           security_check ? 16384 : pass_max_bulk_len);
            } else if (__builtin_expect(pos < pass_rlen && pass_rbuf[pos] != '*', false)) {
                pr = resp_parse_inline(pass_rbuf, pass_rlen, pos, *op, &err, conn.inline_scanned());
            } else if (__builtin_expect(security_check, false)) {
                pr = resp_parse_t<true, true>(pass_rbuf, pass_rlen, pos, *op, &err, 10, 16384,
                                              &conn.multibulk_frontier());
            } else if (__builtin_expect(default_bulk_limit, true)) {
                pr = resp_parse_t<false, true>(pass_rbuf, pass_rlen, pos, *op, &err, 0, 0,
                                               &conn.multibulk_frontier());
            } else {
                pr = resp_parse_t<true, true>(pass_rbuf, pass_rlen, pos, *op, &err, 1024 * 1024,
                                              pass_max_bulk_len, &conn.multibulk_frontier());
            }
            security_check |= acl_active;

            if (pr == ParseResult::Empty) [[unlikely]] {
                conn.advance_parse(pos - conn.rpos());
                continue;
            }
            if (pr == ParseResult::Incomplete) [[unlikely]] {
                if (pos < pass_rlen && pass_rbuf[pos] == '*') conn.suspend_multibulk();
                if (pass_rlen == UINT32_MAX) {
                    finish_locally(c, *op, "ERR command exceeds receive buffer limit");
                    conn.advance_parse(pass_rlen - conn.rpos());
                    c->mark_closing();
                    result = DispatchResult::Error;
                    break;
                }
                // No complete frame was consumed in this pass. The buffered tail is deliberately
                // left in place; only a new recv/readability completion may make it actionable.
                if (conn.rpos() == pass_rpos) result = DispatchResult::NeedInput;
                break;
            }
            if (pr == ParseResult::Error) [[unlikely]] {
                if (op->reply.size())
                    finish_prebuilt(c, *op);
                else {
                    if (auth_required && !conn.authenticated())
                        err = resp_preauth_error(pass_rbuf, pass_rlen, conn.rpos(),
                                                 pass_max_bulk_len, err);
                    finish_locally(c, *op, err ? err : "ERR protocol error");
                }
                conn.advance_parse(pass_rlen - conn.rpos());
                c->mark_closing();
                result = DispatchResult::Error;
                break;
            }
            // The parse cursor is deliberately NOT advanced here. It advances only once this op is
            // certain to be answered — see the dispatch-refusal path below for why.
            const uint32_t consumed = pos - conn.rpos();

            // Phase 3: validate command grammar, choose handlers, and stamp the database map.
            const CommandSpec* spec = command_lookup(op->cmd_name());
            if (!spec) [[unlikely]] {
                conn.advance_parse(consumed);
                // Redis names the command and echoes the first arguments; client libraries and
                // humans both read this line to tell a typo from an unsupported command. The
                // shape is exact: each argument is quoted and followed by one space, the argument
                // list stops once it reaches 128 bytes, and the argument that crosses that line
                // is truncated to the remaining budget (so the trailing space is always there,
                // even with no arguments at all).
                char message[512];
                const Slice name = op->cmd_name();
                int used = std::snprintf(message, sizeof(message),
                                         "ERR unknown command '%.*s', with args beginning with: ",
                                         static_cast<int>(name.n), name.p);
                if (used < 0 || static_cast<size_t>(used) >= sizeof(message))
                    used = static_cast<int>(sizeof(message)) - 1;
                const int args_begin = used;
                for (uint32_t i = 1; i < op->argc(); i++) {
                    const int args_len = used - args_begin;
                    if (args_len >= 128) break;
                    const int budget = 128 - args_len;
                    const int room = static_cast<int>(sizeof(message)) - used;
                    const int wrote =
                        std::snprintf(message + used, static_cast<size_t>(room), "'%.*s' ",
                                      static_cast<int>(std::min<uint32_t>(
                                          op->arg(i).n, static_cast<uint32_t>(budget))),
                                      op->arg(i).p);
                    if (wrote < 0 || wrote >= room) {
                        used = static_cast<int>(sizeof(message)) - 1;
                        break;
                    }
                    used += wrote;
                }
                finish_locally(c, *op, message);
                continue;
            }
            if (!command_arity_ok(*spec, op->argc())) {
                // Routed containers and SLOWLOG keep a broad container bound in the registry so
                // malformed requests are rejected before ACL and MULTI. On this already-taken
                // cold error path, recover Redis's more specific subcommand name/grammar.
                const bool container_reply = command_reply_container_outer_arity(
                    *op, *spec, auth_required && !conn.authenticated());
                conn.advance_parse(consumed);
                if (container_reply) {
                    finish_prebuilt(c, *op);
                    continue;
                }
                char message[128];
                char command[64];
                const size_t name_len = std::min(std::strlen(spec->name), sizeof(command) - 1);
                for (size_t i = 0; i < name_len; i++) {
                    const char ch = spec->name[i];
                    command[i] =
                        (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
                }
                command[name_len] = '\0';
                std::snprintf(message, sizeof(message),
                              "ERR wrong number of arguments for '%s' command", command);
                finish_locally(c, *op, message);
                continue;
            }
            if ((spec->flags & (CmdFlags::SubcmdRoute | CmdFlags::ClientCommandName)) &&
                command_reply_container_subcommand_arity(*op, *spec, c)) {
                // A known child has its own generated arity and Redis checks that before ACL and
                // MULTI. Unknown children continue to the cold AUTH/ACL hook or container
                // handler, where lookup errors precede authentication checks.
                conn.advance_parse(consumed);
                finish_prebuilt(c, *op);
                continue;
            }
            if constexpr (Fused) {
                // A consecutive GET can reuse the first member's stable connection gates. Any
                // other frame ends the run but keeps parsing; later writes demote only conflicting
                // unresolved reads instead of turning the run into a connection-wide hold.
                if (read_local_enabled && read_local_batch) {
                    extend_read_local_batch = (spec->flags & CmdFlags::ReadLocalEligible) &&
                                              !command_is_read_local_mget(*spec) &&
                                              conn.multi_session() == nullptr &&
                                              rob.pending_read_local_count() < read_local_quota &&
                                              fused_executor_->local_read_lane_has_room();
                    if (!extend_read_local_batch) read_local_batch = false;
                }
            }
            // Select notification and TLS handler specializations before executor publication.
            // notify_armed_ combines keyspace notifications with CLIENT/MONITOR/TRACKING arming
            // (see climon_refresh_armed), so they share one dispatch decision. Executors receive
            // the selected spec and need no notification-mask load on the execution path.
            if (__builtin_expect(notify_armed, false)) {
                spec = command_notify_variant(spec);
                if constexpr (NoBorrow) spec = command_tls_variant(spec);
                op->spec = spec;
            } else {
                if constexpr (NoBorrow) spec = command_tls_variant(spec);
                op->spec = spec;
            }
            if (wb_group_policy()) wblat::command(*op, *spec);
            auto arm_broad = [this](Client* client) { barrier_arm(client, BarrierOwner::Broad); };
            BroadOrderPublication<!Strict || kStrictBuild, decltype(arm_broad)> broad_order(arm_broad);
            if constexpr (!Strict || kStrictBuild) {
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
                // One predictable test of the already-hot barrier field. The
                // keyed path never scans the ROB, including while publications wait.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Publish), false) &&
                    !command_is_publish(*op)) break;
                if (__builtin_expect(command_is_broad_admission(*op), false)) {
#if TOMO_STRICT_BUILD
                    if (!strict_older_writes_performed(*c)) break;
#endif
                    // A broad route conflicts with the entire older prefix, including
                    // local reads and unbarriered scatters. Wait before hooks, snapshot
                    // capture or demotion; owner queue order alone is insufficient.
                    // Completion is enough: replies need not have been flushed.
                    if (command_is_publish(*op)) {
                        // Only older non-publishes order this channel-home FIFO.
                        if (!broad_all_finished<true>(rob)) break;
                    } else {
                        if (!broad_all_finished(rob)) break;
                        broad_order.arm(c);
                    }
                }
#endif
            }
            // One immutable map for ALL keys, before any route/hash/RYOW work.
            // The separately compiled DB-0 runtime emits none of this lane.
            if constexpr (!kSingleDatabase) {
                // An IO that already acknowledged a database drain may receive
                // more input (or accept a new client). Do not capture the old map
                // while paused: the swap could finish before the later dispatch
                // check, letting an old physical stamp through the new Idle stage.
                // Starting from Idle is safe: a new boundary needs this pass's
                // tail acknowledgement before it can publish its map.
                if (flip_pause_this_pass && !(spec->flags & CmdFlags::FlipAsync) &&
                    !multidb_dispatch_allowed(*srv_, *c)) {
                    c->set_flip_backpressure(true);
                    break;
                }
                multidb_stamp(*srv_, *op, conn.session().db_index);
            }
            // Phase 4: plan local-read admission/demotion before any stateful command hooks.
#include "read_local_parse.inc"
            if constexpr (Fused) {
                if (read_local_enabled && read_local_demotion->active() &&
                    read_local_demotion->partial()) {
                    if (__builtin_expect(flip_pause_this_pass, false) &&
                        !(spec->flags & CmdFlags::FlipAsync) &&
                        !(!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))) {
                        c->set_flip_backpressure(true);
                        break;
                    }
                    // Only older, already-admitted reads are published here. The current frame is
                    // still unconsumed, the FLIP fence above admitted publication, and it has not
                    // crossed MONITOR/tracking or ACL, so it can be reparsed after the bounded wave
                    // without replaying stateful hooks.
                    read_local_demotion->commit_reads();
                    break;
                }
            }
            if (__builtin_expect(flip_pause_this_pass, false) &&
                !(spec->flags & CmdFlags::FlipAsync) &&
                !(!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))) {
                // No ordinary request may create IO-local fanout or executor work after the first
                // drain acknowledgement. Leave the frame unconsumed and unpublished: TCP framing
                // keeps younger frames behind it without a ROB barrier, while FlipAsync commands
                // at the head of other connections remain reachable throughout the pause.
                c->set_flip_backpressure(true);
                break;
            }
            // Phase 5: apply security/persistence gates and lower transactions and IO commands.
            // FLIP holds precede stateful hooks. Later backpressure exits may
            // reparse this frame; the armed gate keys its receipt by ROB number.
            if (__builtin_expect(notify_armed, false) &&
                __builtin_expect(climon_armed_gate(c, *op), false))
                break;
            if (__builtin_expect(security_check, false) &&
                acl_dispatch_entry(*this, conn, *op, consumed, security_flags))
                continue;
            if (__builtin_expect(srv_->aof().failed(), false) && srv_->aof().deny_command(*op)) {
                multi_mark_queue_error(conn);
                conn.advance_parse(consumed);
                finish_prebuilt(c, *op);
                continue;
            }
            if constexpr (Fused) {
                // This must follow the per-frame FLIP gate above: demotion itself publishes owner
                // Tasks. Non-point routes may touch any key, so move every unresolved local read
                // before any of their lowering paths can publish.
                if (read_local_enabled && read_local_commit_before_lowering) {
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
            }
            if (__builtin_expect((spec->flags & CmdFlags::Transaction) != 0, false) ||
                __builtin_expect(conn.multi_session() != nullptr, false)) {
                if constexpr (Fused) {
                    if (read_local_enabled &&
                        __builtin_expect((spec->flags & CmdFlags::ReadLocalEligible) &&
                                             multi_session_active(conn),
                                         false))
                        self_->read_local_stats().note_fallback(ReadLocalFallbackReason::Multi,
                                                                command_is_read_local_mget(*spec));
                }
                if constexpr (Strict) {
                    // EXEC's IO effects may publish before the parent retires.
                    // First retire older events/invalidations into this IO's FIFO.
                    if (op->cmd_name().eq_icase("exec") && !rob.quiesced() &&
                        (notify_config_armed_ || (srv_->climon_armed() & Server::kClimonTracking))) {
                        note_strict_wait(StrictOrderEvent::Publish);
                        break;
                    }
                }
#if TOMO_STRICT_BUILD
#ifndef TOMO_STRICT3_EXEC_NO_WAIT
                if (op->cmd_name().eq_icase("exec") && multi_session_writes(conn) &&
                    !strict_older_writes_performed(conn)) break;
#endif
#endif
                if (multi_dispatch_entry(*this, conn, *op, consumed)) continue;
            }
            const bool config_scatter =
                (spec->flags & CmdFlags::ConfigRoute) && command_config_routes_all_shards(*op);

            // RESP2 enters subscribed mode after its first subscription acknowledgement. Only the
            // Redis subscriber command set is legal until the last subscription is removed.
            const bool subscriber_mode = __builtin_expect(c->subscriber_mode(), false);
            if (subscriber_mode) {
                if (op->cmd_name().eq_icase("reset")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    climon_reset_client(c, *op);
                    pubsub_start_reset(c, *op);
                    sig.ops++;
                    mark_active(c);
                    break;
                }
                if (op->resp3()) goto subscriber_checks_done;
                const bool subscription_control = op->cmd_name().eq_icase("subscribe") ||
                                                  op->cmd_name().eq_icase("unsubscribe") ||
                                                  op->cmd_name().eq_icase("psubscribe") ||
                                                  op->cmd_name().eq_icase("punsubscribe") ||
                                                  op->cmd_name().eq_icase("ssubscribe") ||
                                                  op->cmd_name().eq_icase("sunsubscribe");
                if (op->cmd_name().eq_icase("ping")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    pubsub_reply_ping(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
                if (!subscription_control && !op->cmd_name().eq_icase("quit")) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    pubsub_reply_restricted(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
            }
        subscriber_checks_done:
#if TOMO_STRICT_BUILD
            if (strict_read_dispatch_entry(*this, conn, *op, consumed)) continue;
#endif
            if (spec->flags & CmdFlags::PubSub) {
                if constexpr (Strict) {
#ifndef TOMO_STRICT_NC_PUBLISH
                    const bool publish = op->cmd_name().eq_icase("publish") ||
                                         op->cmd_name().eq_icase("spublish");
                    if (publish && (notify_config_armed_ ||
                                    (srv_->climon_armed() & Server::kClimonTracking))) {
                        if (!rob.quiesced()) {
                            note_strict_wait(StrictOrderEvent::Publish);
                            break;  // Retirement runs in this IO's serve phase.
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        if (pubsub_start_publish_chained(c, *op) == PubSubStartResult::Async) {
                            sig.ops++;
                            mark_active(c);
                        } else {
                            finish_prebuilt(c, *op);
                        }
                        continue;
                    }
#endif
                }
                conn.advance_parse(consumed);
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                const PubSubStartResult result = pubsub_start_command(c, *op);
                if (result == PubSubStartResult::Async) {
                    sig.ops++;
                    mark_active(c);
                    if (__builtin_expect(c->scatter_barrier(), false)) break;
                    continue;
                }
                finish_prebuilt(c, *op);
                // A CLIENT subcommand may have just armed or disarmed this lane, invalidating
                // the pass-local armed cache above. Ending the pass is the cheapest correct
                // answer: the next one re-reads it. One predicted-false test on a branch GET and
                // SET never enter.
                if (__builtin_expect(climon_armed_dirty_, false)) {
                    climon_armed_dirty_ = false;
                    break;
                }
                continue;
            }

            // Connection-local commands never reach a worker — the cheapest class, and the one most
            // easily wasted by routing it anyway.
            if ((spec->flags & CmdFlags::ConnLocal) ||
                ((spec->flags & CmdFlags::ConfigRoute) && !config_scatter)) {
                // SCRIPT/FUNCTION read and mutate state that in-flight EVAL/EVALSHA/FCALL
                // activations produce or consume, so they observe same-connection program order
                // through the ROB-head barrier the blocking lowering already uses. Everything
                // else keeps the parse-time answer. The barrier break runs FIRST so a barred op
                // retries from scratch before any lane hook fires.
                if (__builtin_expect((spec->flags & CmdFlags::OrderedLocal) != 0, false) &&
                    rob.in_flight() != 0)
                    break;
#if TOMO_SPLIT_BUILD  // the FLIP mutation form (tomokv-split)
                if (__builtin_expect((spec->flags & CmdFlags::FlipAsync) != 0, false) &&
                    op->argc() == 3) {
                    auto parse_count = [](Slice input, uint32_t& value) {
                        if (!input.n) return false;
                        uint64_t parsed = 0;
                        for (uint32_t i = 0; i < input.n; i++) {
                            if (input.p[i] < '0' || input.p[i] > '9') return false;
                            parsed = parsed * 10 + static_cast<uint32_t>(input.p[i] - '0');
                            if (parsed > UINT32_MAX) return false;
                        }
                        value = static_cast<uint32_t>(parsed);
                        return true;
                    };
                    uint32_t target_io = 0, target_ex = 0;
                    std::string error;
                    bool started =
                        parse_count(op->arg(1), target_io) && parse_count(op->arg(2), target_ex);
                    if (!started) {
                        error = "ERR FLIP io and ex must be unsigned integers";
                        srv_->flip_note_refused();
                    } else
                        started = srv_->flip_begin(target_io, target_ex, self_id, error);
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    if (!started || srv_->flip_stage() == FlipStage::Idle) {
                        if (started)
                            reply_ok(op->sink());
                        else
                            reply_err(op->sink(), error.c_str());
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        mark_active(c);
                        continue;
                    }
                    flip_client_ = c;
                    flip_op_id_ = rob.dispatch_id();
                    flip_epoch_local_ = srv_->flip_epoch();
                    rob.publish();  // sole unfinished op on the coordinator connection
                    mark_active(c);
                    break;
                }
#endif
                // DEBUG SLEEP orders behind older replies, then retains its ROB slot while
                // every worker rendezvouses and pauses. Other DEBUG forms use their own handler path.
                if (__builtin_expect((spec->flags & CmdFlags::DebugSleep) != 0, false)) {
                    if (prepare_long_yield_diagnostic(op)) goto ordinary_shard_ready;
                    if (op->argc() == 2 && op->arg(1).eq_icase("rehash-state")) {
                        // This diagnostic reads mutable table counters. ConfigRoute normally
                        // executes on the connection's IO thread, even though it passes shard 0
                        // to the handler. Dispatch to the real owner instead, using the ordinary
                        // queue/forwarding/publication path below. No read performs maintenance.
                        op->hash = 0;
                        op->shard = 0;
                        goto ordinary_shard_ready;
                    }
                    if (op->argc() == 3 && op->arg(1).eq_icase("sleep") && !rob.quiesced()) break;
                    uint64_t delay_us = 0;
                    const uint64_t slow_started =
                        __builtin_expect(slowlog_armed_, false) ? now_ns() : 0;
                    DebugSleepResult sleep = debug_sleep_prepare(*srv_, *c, *op, delay_us);
                    if (sleep != DebugSleepResult::NotSleep) {
                        const int started =
                            sleep == DebugSleepResult::Deferred
                                ? debug_sleep_timer_start(c, rob.dispatch_id(), delay_us,
                                                          slow_started, slowlog_arm_)
                                : -1;
                        if (started == 0) break;  // another sleep owns the process-wide pause
                        if (started > 0) {
                            conn.advance_parse(consumed);
                            self_->note_command(spec->id);
                            flip_fingerprint_note(*spec, *op);
                            rob.publish();
                            c->set_blocked(true);
                            // As with WAIT, retirement releases the barrier only after the timer's
                            // reply has been staged and the ROB becomes quiescent.
                            barrier_arm(c, BarrierOwner::Sleep);
                            mark_active(c);
                            break;
                        }
                        if (sleep == DebugSleepResult::Deferred)
                            reply_err(op->sink(), "ERR out of memory");
                        if (__builtin_expect(slowlog_armed_, false)) {
                            timespec wall{};
                            ::clock_gettime(CLOCK_REALTIME, &wall);
                            slowlog_recorder(
                                self_id, c->id(), *op, now_ns() - slow_started,
                                static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000,
                                slowlog_arm_, true, slow_started);
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        mark_active(c);
                        continue;
                    }
                }
                // An unsatisfied WAIT has no shard work, but Redis keeps the connection parked
                // until its deadline (zero means forever). Publish an unfinished ROB slot and let
                // this connection's IO owner complete it. MULTI does not enter this branch: its
                // IoLocal child calls cmd_wait at retirement and receives :0 immediately.
                if (__builtin_expect((spec->flags & CmdFlags::DeferredLocal) != 0, false)) {
                    uint64_t timeout_ms = 0;
                    const uint64_t latency_started =
                        __builtin_expect(srv_->latency_tracking(), false) ? latency_tracking_start()
                                                                          : 0;
                    const WaitCommandResult wait = server_tail_prepare_wait(*op, timeout_ms, c);
                    if (wait == WaitCommandResult::Unsatisfied) {
                        // Pending slices participate in CONFIG no's discard. Do not
                        // retain an old probe duration in the parked timer itself.
                        if (latency_started) latency_tracking_part(self_id, *op, latency_started);
                        if (!deferred_timer_start(c, rob.dispatch_id(), DeferredTimerKind::WaitZero,
                                                  timeout_ms, 0, slowlog_arm_)) {
                            if (latency_started) latency_tracking_forget(*op);
                            reply_err(op->sink(), "ERR out of memory");
                        } else {
                            conn.advance_parse(consumed);
                            self_->note_command(spec->id);
                            flip_fingerprint_note(*spec, *op);
                            rob.publish();
                            c->set_blocked(true);
                            // Released by the quiescence backstop, not here: a parked WAIT's own
                            // completion (deferred_timer_pass) fires before its op retires, and
                            // dropping the barrier there would let younger frames parse ahead of
                            // the WAIT reply's staging. BarrierOwner::Wait identifies
                            // this claim until retirement makes the ROB quiescent.
                            barrier_arm(c, BarrierOwner::Wait);
                            mark_active(c);
                            break;
                        }
                    } else if (wait == WaitCommandResult::Immediate) {
                        server_tail_reply_wait(*op, c);
                    }
                    // Error already carries its exact validation reply. Immediate already carries
                    // :0. Both retire through the ordinary local completion path below.
                    latency_tracking_finish(self_id, *op, latency_started);
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    flip_fingerprint_note(*spec, *op);
                    op->state.store(OpState::Done, std::memory_order_release);
                    rob.publish();
                    enqueue_serve(c);
                    mark_active(c);
                    continue;
                }
                // RESET clears this lane's connection state (monitor mode, tracking registration,
                // CLIENT REPLY mode) before the ordinary handler writes +RESET. One predicted-
                // false flag test on a word the dispatcher already holds, on an already-cold
                // command class -- no name comparison, and nothing on the ordinary path.
                if (__builtin_expect((spec->flags & CmdFlags::Climon) != 0, false))
                    climon_reset_client(c, *op);
                conn.advance_parse(consumed);
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                command_set_local_context(c, self_);
                snapshot_bind_io(self_, &ring_);
                const bool acl_command = __builtin_expect(op->cmd_name().eq_icase("acl"), false);
                const uint64_t slow_started =
                    __builtin_expect(slowlog_armed_, false) ? now_ns() : 0;
                {
                    auto wb_slow = wb_slow_scope(spec->wb_class() == wblat::Heavy);
                    if (acl_command)
                        acl_command_entry(*this, conn, *op);
                    else
                        spec->handler(srv_->shard(0), *op);
                }
                if (__builtin_expect(slowlog_armed_, false)) {
                    timespec wall{};
                    ::clock_gettime(CLOCK_REALTIME, &wall);
                    slowlog_recorder(
                        self_id, c->id(), *op, now_ns() - slow_started,
                        static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000,
                        slowlog_arm_, true, slow_started);
                }
                snapshot_bind_io(nullptr, nullptr);
                command_set_local_context(nullptr, nullptr);
                op->state.store(OpState::Done, std::memory_order_release);
                rob.publish();
                enqueue_serve(c);
                mark_active(c);
                if (c->closing()) {
                    result = DispatchResult::Closed;
                    break;
                }
                if (acl_command) break;
                if (op->cmd_name().eq_icase("select") || op->cmd_name().eq_icase("reset")) break;
                if (__builtin_expect(climon_armed_dirty_, false)) {
                    climon_armed_dirty_ = false;
                    break;
                }
                continue;
            }

            // Phase 6: stamp owner hazards and lower blocking and cross-shard operations.
            // This command only needs an owner-local same-connection pending lookup when an older
            // cross-shard atomic group was already in flight. Set the immutable bit before the
            // current group increments the count, so a group never treats itself as a predecessor.
            if (c->has_atomic_group_io()) op->mark_atomic_hazard();
            // PIN THE READ CUT IN PROGRAM ORDER. Same-connection ops are prepared here, in the
            // order the client sent them, so a cut taken no later than here is monotone along the
            // connection for free -- which is exactly the property "a later reply may not be older
            // than an earlier one" needs and that sampling at EXECUTION cannot give. Writes are
            // excluded on purpose (see Op::read_cut_lo). The stamp shares a line reset() dirtied.
            // Blocking commands are excluded as well, and not for cost: a parked one is
            // re-prepared by blocking_resume_move() long after its arrival, so a cut pinned at
            // first dispatch would make the resumed read answer from before the write that woke
            // it. They need no cut anyway -- a blocking command is a whole-connection barrier
            // (it waits to be ROB head and stops the parse pass), so nothing younger on this
            // connection is even prepared until it has finished.
            // The one exception is XREAD's immediate form (the form that cannot park): it
            // answers in this pass like any read, so it joins the ordinary read cut/hold.
            immediate_stream = (spec->flags & CmdFlags::Blocking) &&
                (spec->flags & CmdFlags::StreamRoute) && !blocking_wants_dispatch(*op);
#ifndef TOMO_STRICT_NC_CUT
            if constexpr (!Strict || kStrictBuild)
#endif
            {
#ifdef TOMO_TORNREG_OFF
            // Keep independent scatter/script and local-read cuts and holds intact.
            if (read_local_eligible ||
                (spec->flags & (CmdFlags::AllShards | CmdFlags::MultiShard |
                                CmdFlags::ConfigRoute | CmdFlags::ScriptRoute)))
#endif
            if (!(spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
                (__builtin_expect(!(spec->flags & CmdFlags::Blocking) || immediate_stream, true))) {
                if (__builtin_expect(
#ifdef TOMO_TORNREG_PER_READ
                        true,
#else
                        !pass_hold,
#endif
                        false) && rob.in_flight() != 0) [[unlikely]] {
                    auto& hold = rob.plain_hold();
                    pass_read_cut = scatter_pool_.plain_hold_begin(
                        *srv_, hold, pass_read_cut, static_cast<uint16_t>(rob.dispatch_id()),
                        pass_hold_bucket, self_id);
                    pass_hold_end = pass_hold_bucket == 1 ? hold.a_end : hold.b_end;
                    pass_hold = true;
                }
                op->set_read_cut(pass_read_cut);
                if (immediate_stream) srv_->s1a_note(self_id, 0);
            }
            }

            if (spec->flags & CmdFlags::Blocking) [[unlikely]] {
                // Only forms that may park need blocking lowering and its connection barrier.
                if (immediate_stream)
                    goto nonblocking_dispatch;
                // A blocking command is a connection barrier, including against older frames.
                // Waiting to issue it until the ROB head preserves same-connection program order
                // without teaching the owner registry about younger operations.
                if (rob.in_flight() != 0) break;
                BlockingDispatch dispatch;
                const BlockingPrepare prepared =
                    blocking_prepare(*srv_, *c, *op, rob.dispatch_id(), dispatch);
                if (prepared == BlockingPrepare::Error) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
                uint32_t needed[kMaxThreads] = {};
                for (uint32_t i = 0; i < dispatch.nshards; i++) {
                    const int32_t sid = blocking_dispatch_shard(dispatch, i);
                    needed[srv_->worker_of_shard(sid)]++;
                }
                bool room = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
                    if (needed[tid] && task_free_slots(srv_->thread(tid)) < needed[tid]) {
                        room = false;
                        break;
                    }
                }
                if (!room) {
                    blocking_destroy_unpublished(dispatch.state);
                    capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                    break;
                }
                const uint64_t op_id = rob.dispatch_id();
                op->attach_blocking_state(dispatch.state);
                blocking_start(dispatch.state, dispatch.nshards);
#if TOMO_STRICT_BUILD
                if constexpr (Fused) order::mark_barrier(*op);
#endif
                rob.publish();
                for (uint32_t i = 0; i < dispatch.nshards; i++) {
                    const int32_t sid = blocking_dispatch_shard(dispatch, i);
                    const uint32_t tid = srv_->worker_of_shard(sid);
                    ThreadCtx& owner = srv_->thread(tid);
                    const Task task{c, op_id, sid, reinterpret_cast<ScatterState*>(dispatch.state)};
                    if (!post_task_quiet(owner, task)) std::abort();
                    if (!touched_[tid]) {
                        touched_[tid] = true;
                        touched_list_[ntouched_++] = tid;
                    }
                }
                self_->note_command(spec->id);
                flip_fingerprint_note(*spec, *op);
                conn.advance_parse(consumed);
                sig.ops++;
                c->set_blocked(true);
                // The Blocking owner spans the WHOLE parked lifetime, including the move scatter
                // blocking_resume_move() converts this op into: that conversion reuses the ROB
                // slot and inherits this claim rather than taking a second one, so exactly one
                // acquire is matched by exactly one release in blocking_retire() OR
                // blocking_scatter_retire(), whichever of the two exits runs.
                barrier_arm(c, BarrierOwner::Blocking);
                // TEST HOOK (DEBUG BARRIER-HOLD): pin a SECOND owner on this connection so the
                // blocking release has something to fail to drop. The geometry it manufactures is
                // unreachable in production -- which is exactly why it has to be injected.
                //
                // Armed THROUGH barrier_arm on purpose, so this is the positive control for
                // barrier_owner_overlaps as well: with the latch on, every blocking dispatch adds
                // exactly one overlap, which is what proves the counter can count. The production
                // assertion (overlaps == 0) is then read from a phase where the latch is off, and
                // means something, instead of being a number nothing was ever able to move.
                if (__builtin_expect(srv_->debug_barrier_hold_armed(), false))
                    barrier_arm(c, BarrierOwner::Debug);
                mark_active(c);
                break;
            }

        nonblocking_dispatch:
            // Ordinary single-key commands never enter the scatter engine. Keep xshard_prepare's
            // own classification guard for its other callers, but avoid paying the cross-TU call
            // just to discover that GET/SET have none of the three scatter-routing flags.
            if constexpr (Fused)
                if (read_local_enabled && read_local_mget_candidate && read_local_eligible) {
                    if constexpr (Strict && !kStrictBuild) {
                        if (head_candidate) {
                            head_candidate = false;
                            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                                auto& fb = c->fill_buf();
                                op->direct = fb.data();
                                op->direct_cap = static_cast<uint32_t>(fb.cap());
                            }
                        }
                        if (wb_group_policy()) wblat::route(*c, *op, rob.dispatch_id(), self_id);
#ifdef TOMO_CORE_CONCURRENCY_TEST
                        if (test_strict_before_inline_) test_strict_before_inline_(*op);
#endif
                        read_local_fallback_reason = fused_executor_->strict_local_read(*op);
                        if (read_local_fallback_reason == ReadLocalFallbackReason::None) {
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        continue;
                        }
                        read_local_eligible = false;
                    } else {
                    goto ordinary_dispatch;
                    }
                }
            if (!(spec->flags &
                  (CmdFlags::AllShards | CmdFlags::MultiShard | CmdFlags::ConfigRoute)))
                goto ordinary_dispatch;
            {
                ScatterDispatch scatter_dispatch;
#if !TOMO_STRICT_BUILD
                // The strict parser waits for unfinished operations between
                // frames, so it cannot batch a run of atomic MSETs here.
                if constexpr (!Strict) scatter_dispatch.buffered_suffix = pos < pass_rlen;
#endif
                auto scatter_prepared = xshard_prepare(
                    *srv_, *op, scatter_pool_, self_id, c->id(), scatter_dispatch, false, c);
#if !TOMO_STRICT_BUILD
                if constexpr (!Strict) {
                    if (scatter_prepared == ScatterPrepare::BatchWait) [[unlikely]] {
                        // Leave this frame intact. MSET needs no snapshot slot, so
                        // don't also park it behind script_window_resume's cut gate.
                        c->hold_batch();
                        capacity_wait_join(c);
                        if (c->capacity_wait()) break;
                        // FIFO allocation failed. No work was published or reserved.
                        // Fall back once to the ordinary BUGS9 waiver immediately.
                        scatter_dispatch.buffered_suffix = false;
                        scatter_prepared = xshard_prepare(
                            *srv_, *op, scatter_pool_, self_id, c->id(), scatter_dispatch, false, c);
                    }
                }
#endif
                pass_read_cut = std::max(pass_read_cut, scatter_pool_.confirmed_snapshot_cut());
                if (scatter_prepared == ScatterPrepare::Error) [[unlikely]] {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    if constexpr (Fused)
                        if (read_local_enabled && read_local_mget_candidate &&
                            read_local_fallback_reason != ReadLocalFallbackReason::None)
                            self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                                    true);
                    continue;
                }
                if (scatter_prepared == ScatterPrepare::Backpressure) [[unlikely]] {
                    // Leave this frame unconsumed and retry it when a window slot retires. TCP framing
                    // naturally keeps younger frames behind it; no ROB-quiescence barrier is needed.
                    c->set_atomic_backpressure(true);
                    if (!srv_->atomic_can_admit(self_id)) capacity_wait_join(c);  // BUGS9
                    break;
                }
                if (scatter_prepared == ScatterPrepare::Ready) [[likely]] {
                    // scatter_dispatch.barrier covers second-wave scatters and all-shard commands.
                    // Second-wave owner tasks originate on an EX producer channel
                    // (publish_phase2 destination installs, LMPOP/ZMPOP
                    // retries, or script apply), while ordinary tasks originate on this IO channel.
                    // ThreadCtx::drain_tasks visits producer channels by ID: without this wait an
                    // older ordinary op could run after the second wave and answer from after a
                    // store it precedes. Same-connection ordering is required on both sides.
                    //
                    // Wait for the ROB head before starting the scatter, leave its frame unconsumed while
                    // waiting, and arm the barrier against younger frames after publication. Plain
                    // single-wave scatters such as MGET, MSET/DEL groups and direct RENAME post every
                    // task from this IO and do not need this barrier.
                    if (scatter_dispatch.barrier && rob.in_flight() != 0) [[unlikely]] {
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                        break;
                    }
                    // Read-only/plain scatters keep the compact V3 dispatch arm. Constructing route and
                    // bundle arrays for MGET added work without helping its already-cheap individual
                    // queue stores. Atomic writes take the bundled arm below, where fan-out dominates.
                    if (!scatter_dispatch.atomic_write) {
                        // The demand array is a zero-on-entry member and the participant list is
                        // uninitialised stack, so neither the 512-byte zero-init nor the walk over
                        // every configured thread happens here. A 2-key cross-shard read touches two
                        // owners whether the server runs 4 threads or 128.
                        uint32_t* const needed = dispatch_needed_;
                        uint32_t participants[kMaxThreads];
                        uint32_t nparticipants = 0;
                        for (uint32_t i = 0; i < scatter_dispatch.nshards; i++) {
                            const int32_t sid = xshard_dispatch_shard(scatter_dispatch, i);
                            const uint32_t tid = srv_->worker_of_shard(sid);
                            if (needed[tid]++ == 0) participants[nparticipants++] = tid;
                        }
                        bool room = true;
                        for (uint32_t p = 0; p < nparticipants; p++) {
                            const uint32_t tid = participants[p];
                            if (task_free_slots(srv_->thread(tid)) < needed[tid]) {
                                room = false;
                                break;
                            }
                        }
                        // Restore the zero-on-entry invariant before EVERY exit from this arm.
                        for (uint32_t p = 0; p < nparticipants; p++) needed[participants[p]] = 0;
                        if (!room) {
                            xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_,
                                                       self_id);
                            capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                            break;
                        }
                        const uint64_t op_id = rob.dispatch_id();
                        op->attach_scatter_state(scatter_dispatch.state);
#if TOMO_STRICT_BUILD
                        if constexpr (Fused) if (scatter_dispatch.barrier) order::mark_barrier(*op);
                        // PFCOUNT's SnapshotWrite is a cache refresh, not an order write.
                        TOMO_ASSERT(scatter_dispatch.barrier || !(spec->flags & CmdFlags::Write));
#endif
                        rob.publish();
                        pass_hold_end = rob.dispatch_id();
                        for (uint32_t i = 0; i < scatter_dispatch.nshards; i++) {
                            const int32_t sid = xshard_dispatch_shard(scatter_dispatch, i);
                            const uint32_t tid = srv_->worker_of_shard(sid);
                            ThreadCtx& owner = srv_->thread(tid);
                            const Task task{c, op_id, sid, scatter_dispatch.state};
                            if (!post_task_quiet(owner, task)) std::abort();
                            if (!touched_[tid]) {
                                touched_[tid] = true;
                                touched_list_[ntouched_++] = tid;
                            }
                        }
                        self_->note_command(spec->id);
                        flip_fingerprint_note(*spec, *op);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        if constexpr (Fused)
                            if (read_local_enabled && read_local_mget_candidate &&
                                read_local_fallback_reason != ReadLocalFallbackReason::None) {
                                self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                                        true);
                            }
                        head_candidate = false;
                        if (scatter_dispatch.barrier) barrier_arm(c, BarrierOwner::Scatter);
                        mark_active(c);
                        continue;
                    }

                    if (!dispatch_atomic_scatter(c, *op, scatter_dispatch)) {
                        capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                        break;
                    }
                    self_->note_command(
                        spec->id);  // one public command, not one count per shard task
                    flip_fingerprint_note(*spec, *op);
                    conn.advance_parse(consumed);
                    sig.ops++;
                    head_candidate = false;
                    if (scatter_dispatch.barrier) barrier_arm(c, BarrierOwner::Scatter);
                    mark_active(c);
                    continue;
                }
            }

        ordinary_dispatch:
            // The ordinary key position is registry metadata. Container children and the other
            // special routes refine it in the CursorShard hook below.
            if (spec->flags & CmdFlags::CursorShard) {
                if (!command_prepare_scan_route(*srv_, *op, self_->id(), c->id())) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
            } else if (spec->flags & CmdFlags::RandomShard) {
                uint64_t random = next_random();
                uint32_t start = static_cast<uint32_t>(random % srv_->nshards());
                uint32_t chosen = start;
                for (uint32_t n = 0; n < srv_->nshards(); n++) {
                    const uint32_t candidate = (start + n) % srv_->nshards();
                    if (srv_->shard(static_cast<int32_t>(candidate)).published_size()) {
                        chosen = candidate;
                        break;
                    }
                }
                op->hash = random;
                op->shard = static_cast<int32_t>(chosen);
            } else {
                if (!read_local_point_prehashed) {
                    op->hash = FlatStore::hash_key(op->arg(static_cast<uint32_t>(spec->first_key)));
                    op->shard = srv_->router().shard_of(op->hash);
                }
            }

        ordinary_shard_ready:
            if constexpr (Fused) {
                if (read_local_enabled && read_local_commit_at_ordinary) {
                    // prepare() reserved the selected reads and this operation before any stateful
                    // parser hook. Publish the reads first; the retained current credit makes the
                    // ordinary owner append below infallible and preserves SPSC FIFO.
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
                // The shared classifier sets this exactly for armed GET/MGET. No intervening
                // path changes spec; reuse that result instead of testing its flags again.
                if (read_local_enabled && __builtin_expect(read_local_eligible_decided, false)) {
                    if (read_local_eligible) {
                        if (head_candidate) {
                            head_candidate = false;
                            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                                SmallBuf<kWbufInline>& fb = c->fill_buf();
                                op->direct = fb.data();
                                op->direct_cap = static_cast<uint32_t>(fb.cap());
                            }
                        }
                        const uint64_t op_id = rob.dispatch_id();
                        if (wb_group_policy()) wblat::route(*c, *op, op_id, self_id);
                        if constexpr (Strict && !kStrictBuild) {
    #ifdef TOMO_CORE_CONCURRENCY_TEST
                        if (test_strict_before_inline_) test_strict_before_inline_(*op);
#endif
                        read_local_fallback_reason = fused_executor_->strict_local_read(*op);
                            if (read_local_fallback_reason == ReadLocalFallbackReason::None) {
                        op->state.store(OpState::Done, std::memory_order_release);
                        rob.publish();
                        enqueue_serve(c);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        continue;
                            }
                            read_local_eligible = false;
                        } else {
                        op->mark_read_local();
                        // Every hash read_local_command_touches_hash(*op, .) can match must enter
                        // the pending filter here (GET: op->hash; MGET: the keys hashed above).
                        // A point read reports exactly one, so it sets that word directly instead
                        // of merging a summary whose other three words it had just zeroed.
                        if (read_local_mget_candidate)
                            rob.mark_current_read_local(op_id, read_local_pending_keys);
                        else
                            rob.mark_current_read_local_hash(op_id, op->hash);
                        if (read_local_mget_candidate) rob.arm_current_local_mget_fence();
                        rob.publish();
                        pass_hold_end = rob.dispatch_id();
                        // Room was proved by local_read_lane_has_room(read_local_lane_demand)
                        // above for this very op (run extension at the top of the frame, run head
                        // in the gate chain); nothing between there and here consumes lane room.
                        fused_executor_->enqueue_local_read(c, op_id, read_local_lane_demand);
                        conn.advance_parse(consumed);
                        sig.ops++;
                        flip_fingerprint_note(*spec, *op);
                        mark_active(c);
                        read_local_batch = !read_local_mget_candidate;
                        // Fill at most the fused IFID quantum; intervening ordinary frames
                        // simply end this run. MGET holds a one-command cut fence until local
                        // validation or irrevocable owner demotion, so stop this parse pass now.
                        if (read_local_mget_candidate) break;
                        continue;
                        }
                    }
                }
            }

            // Phase 7: publish an ordinary owner task, rolling back a refused queue push.
            const uint32_t worker_id = srv_->worker_of_shard(op->shard);
            ThreadCtx& worker = srv_->thread(worker_id);
            if constexpr (Fused) {
                if (spec->id == g_hot_command_specs.set->id && op->arg(2).n > kEmbedThreshold &&
                    worker_id != self_id &&
                    !read_local_enabled)
                    l4prebuild_prepare_set(*op);
            }

            // Publish the ROB slot before posting the task. Otherwise an owner could complete
            // and notify before dispatch_ includes the operation; a consumer could spend that
            // notification on an apparently empty ROB and leave the reply stranded.
            //
            // Direct replies require a ROB head and an empty fill buffer. Check only the first
            // dispatch of a pass: later dispatches cannot qualify, and in_flight() reads flush_,
            // a cache line written by reply retirement. The worker may format the eligible reply
            // in the supplied fill-buffer region.
            if (head_candidate) {
                head_candidate = false;
                if (rob.in_flight() == 0 && c->nothing_to_write()) {
                    SmallBuf<kWbufInline>& fb = c->fill_buf();
                    op->direct = fb.data();
                    op->direct_cap = static_cast<uint32_t>(fb.cap());
                }
            }
            if (!wb_group_policy())
            op->wb_latency_sample = wb_config_.policy == 1 && wb_config_.complete_wait_us < 0 &&
                command_length_class(*spec) != CommandLengthClass::Long;
            Task t{c, rob.dispatch_id(), -1, nullptr};
#if TOMO_STRICT_BUILD
            uint64_t strict_saved_nb = order::none;
            if constexpr (Fused) strict_saved_nb = order::publish_nb(*c, *op, false, srv_->atomic_snapshot());
#endif
            rob.publish();
            bool posted = false;
            if constexpr (Fused) {
                if (read_local_enabled && read_local_demotion->current_reserved()) {
                    read_local_demotion->post_current(t, worker_id);
                    posted = true;
                }
            }
            if (!posted) {
                // Fresh ordinary dispatch has no earlier owner or formed group.
                // Reuse the live Op/worker id instead of resolving the ROB again
                // through the scatter/retry routing wrapper.
                if (wb_group_policy()) wblat::route_first(*op, worker_id);
                posted = worker.post_task_quiet(self_id, t, sig);
            }
            if (!posted) {
#if TOMO_STRICT_BUILD
                if constexpr (Fused) order::rollback_nb(*c, *op, strict_saved_nb);
#endif
                rob.unpublish();  // a refused push must leave NO trace -- including in the ROB
                capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                if constexpr (Fused) l4prebuild_discard_set(*op);
                // A refused push leaves both the ROB publication frontier and parse cursor untouched.
                // Consuming bytes without queuing an operation would lose its reply. Leave this frame
                // for a later parse pass after the owner inbox has room.
                break;
            }
            pass_hold_end = rob.dispatch_id();
#ifdef TOMO_CORE_CONCURRENCY_TEST
            if (test_owner_publication_) test_owner_publication_(t);
#endif
            if constexpr (Fused) {
                // Count only after the owner task is irrevocably queued. A refused SPSC push
                // unpublishes and reparses this frame; charging before it would double-count and
                // could report a fallback for a retry that later takes the local lane.
                if (read_local_enabled &&
                    read_local_fallback_reason != ReadLocalFallbackReason::None) {
                    self_->read_local_stats().note_fallback(read_local_fallback_reason,
                                                            read_local_mget_candidate);
                    if (spec->flags & CmdFlags::ReadLocalHash)
                        self_->read_local_hash_stats().note_fallback(read_local_fallback_reason);
                }
            }
            conn.advance_parse(consumed);
            sig.ops++;
            flip_fingerprint_note(*spec, *op);
            touch_worker(worker_id);
            mark_active(c);
        }
        {
            // Phase 8: notify each touched owner once and finish the pass fingerprint.
            if (pass_hold)
                ScatterArenaPool::plain_hold_cover(rob.plain_hold(), pass_hold_bucket,
                                                   static_cast<uint16_t>(pass_hold_end));
            // One notify per worker per parse pass, not per op. The pushes above are already
            // visible in the queues; this publishes the "look here" bit and pays the wake decision
            // once.
            for (uint32_t i = 0; i < ntouched_; i++) {
                const uint32_t wkr = touched_list_[i];
                touched_[wkr] = false;
                srv_->thread(wkr).flush_task_notify(self_id, ring_, sig);
            }
            ntouched_ = 0;
        }
        flip_fingerprint_finish_pass();
        return result;
    }

    uint32_t flush_ifid_posts() {
        LoopSignals& sig = self_->sig();
        const uint32_t self_id = self_->id();
        const uint32_t posted = ntouched_;
        for (uint32_t i = 0; i < ntouched_; i++) {
            const uint32_t wkr = touched_list_[i];
            touched_[wkr] = false;
            srv_->thread(wkr).flush_task_notify(self_id, ring_, sig);
        }
        ntouched_ = 0;
        return posted;
    }

#if TOMO_SPLIT_BUILD
    // Sampled fingerprint gate: one owner-private word decides whether this pass walks
    // argv and updates the fingerprint counters. With --flip-auto 0 (including every 1s
    // boot), the sampling word is never zero and the body is skipped.
    void flip_fingerprint_note(const CommandSpec& spec, const Op& op) {
        if (__builtin_expect(self_->flip_fingerprint().pass_sampled(), false))
            flip_fingerprint_note_sampled(spec, op);
    }

    // Pass end: the unsampled pass counts down; the sampled pass publishes and draws its gap. The
    // draw is taken here, once per sampled pass, never eagerly per pass.
    void flip_fingerprint_finish_pass() {
        FlipFingerprintWriter& writer = self_->flip_fingerprint();
        if (__builtin_expect(!writer.enabled(), true)) return;
        if (writer.finish_parse_pass()) writer.arm(next_random());
    }

    __attribute__((noinline)) void flip_fingerprint_note_sampled(const CommandSpec& spec,
                                                                 const Op& op) {
        FlipFingerprintWriter& writer = self_->flip_fingerprint();
        uint32_t keys = 0;
        uint32_t first = 0, last = 0, step = 1;
        if (spec.first_key > 0 && static_cast<uint32_t>(spec.first_key) < op.argc()) {
            first = static_cast<uint32_t>(spec.first_key);
            last = spec.last_key < 0 ? op.argc() - 1
                                     : std::min<uint32_t>(spec.last_key, op.argc() - 1);
            step = spec.key_step > 0 ? static_cast<uint32_t>(spec.key_step) : 1;
            if (last >= first) keys = (last - first) / step + 1;
        }
        uint64_t value_bytes = 0;
        for (uint32_t arg = 1; arg < op.argc(); arg++) {
            const bool key = keys && arg >= first && arg <= last && (arg - first) % step == 0;
            if (!key) value_bytes += op.arg(arg).n;
        }
        FlipFingerprintClass command_class = FlipFingerprintClass::Other;
        if (spec.flags & CmdFlags::Blocking) {
            command_class = FlipFingerprintClass::Blocking;
        } else if (keys > 1 && srv_->atomic_enabled() && (spec.flags & CmdFlags::MultiShard)) {
            command_class = FlipFingerprintClass::AtomicGrouped;
        } else if (keys > 1) {
            command_class = spec.flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)
                                ? FlipFingerprintClass::MultiWrite
                                : FlipFingerprintClass::MultiRead;
        } else if (spec.flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) {
            command_class = FlipFingerprintClass::Write;
        } else if (spec.flags & CmdFlags::Readonly) {
            command_class = FlipFingerprintClass::Read;
        }
        writer.note_command(command_class, keys, value_bytes);
    }

#else
    // FLIP workload fingerprints are compiled out (tomokv-split only): no per-frame or per-pass
    // work and no sampling state. The parse paths' calls are empty.
    void flip_fingerprint_note(const CommandSpec&, const Op&) {}
    void flip_fingerprint_finish_pass() {}
#endif

    // THE ONE DOOR ONTO THE PARSE BARRIER. Every owner parks a connection through here so the
    // overlap -- two owners holding the barrier at once -- is COUNTED rather than assumed absent.
    // A blocking op is alone in its ROB: dispatch waits for all older ops to retire, then the
    // barrier stops younger frames; a resumed move reuses that slot and inherits its owner bit.
    // No external production path adds another owner while it is parked.
    // barrier_owner_overlaps is that argument's live assertion, and a validation run that
    // wants the two-owner geometry gates on it rather than trusting the prose. Cold by
    // construction: broad/session/scatter waits and publication batches use this door.
    // GET and SET never reach it. Repeated publishes keep their existing single claim.
    void barrier_arm(Client* c, BarrierOwner who) {
        if (__builtin_expect(c->scatter_barrier() || c->barrier_held_by(BarrierOwner::Publish), false))
            srv_->note_barrier_overlap();
        c->barrier_acquire(who);
    }

    void finish_locally(Client* c, Op& op, const char* err) {
        reply_err(op.reply, err);
        finish_prebuilt(c, op);
    }

    void finish_prebuilt(Client* c, Op& op) {
        // Unknown-command and arity errors precede the ordinary armed gate.
        if (!op.spec && (climon_armed_cached_ & Server::kClimonReply)) climon_mark_reply(c, op);
        op.state.store(OpState::Done, std::memory_order_release);
        c->rob().publish();
        enqueue_serve(c);
        mark_active(c);
    }

    uint64_t next_random() {
        random_state_ ^= random_state_ << 13;
        random_state_ ^= random_state_ >> 7;
        random_state_ ^= random_state_ << 17;
        return random_state_;
    }

    // Queue a teardown instead of performing it. Used only by the epoll engine's synchronous
    // read/send paths, which run inside flush_ready's walk over the active set. Deliberately does
    // NOT pre-mark the client closing: close_client's first block (deferred-WAIT cancel, blocking
    // cancel, TLS shutdown, ::shutdown of the socket) is guarded by !closing() and would be skipped.
    void epoll_request_close(Client* c) {
        if (__builtin_expect(script_busy_active_, false)) {
            close_client(c);
            return;
        }
        if (c->dead()) return;
        for (Client* queued : epoll_closes_)
            if (queued == c) return;
        epoll_closes_.push_back(c);
    }

    // Tear down NOW, then discard any send failure the teardown itself produced. That second half
    // is load-bearing: close_client flushes a TLS alert / close_notify through the same engine, and
    // a failure latched there would be picked up by the NEXT connection's take_send_failure() and
    // close a perfectly healthy client. The latch is a one-slot channel, so every close must leave
    // it empty.
    void epoll_close_now(Client* c, bool drain_tls_output = false) {
        close_client(c, drain_tls_output);
        (void)wb_.take_send_failure();
    }

    void mark_active(Client* c) {
        if (c->dead())
            return;  // a corpse from the deferred-free list: entry consumed, nothing to do
        if (c->in_active()) return;  // one load, not a scan of the whole set
        c->set_in_active(true);
        active_.insert(c);
    }

    // ---- inbound: workers telling us a client has completed ops -----------------------------------
    // Inbound from workers: "ops are Done" -- the claimed-post fallback for a conn with no
    // ready-mask slot. Either way the answer is the same: put the client back in the active set.
    /* TOMO_TOOL_FUNCTION sweep */
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
    uint32_t /* TOMO_TOOL_BIND sweep */ sweep() {
        uint32_t work = 0;
        if constexpr (HasUnix) work += flush_handoffs();
        if constexpr (Fused) {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() +
                    flush_ready<HasTls, kEp, true, HasUnix, true>();
        } else {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() + collect_retire_work<HasUnix, kEp>(true) +
                    flush_ready<HasTls, kEp>();
        }
        if (__builtin_expect(!routing_forward_.empty(), false)) client_routing_cleanup_pass();
        if (snapshot_writer_bound()) work += srv_->snapshot().writer_pass(*self_, ring_, true);
        if (aof_writer_bound()) work += srv_->aof().writer_pass(*self_, ring_, true);
        return work;
    }

    void queue_borrow_release(int32_t shard, const char* ptr) {
        pending_releases_.push_back(BorrowRelease{shard, ptr});
        flush_borrow_releases();
    }

    uint32_t flush_borrow_releases() {
        uint32_t n = 0;
        while (!pending_releases_.empty()) {
            const BorrowRelease r = pending_releases_.front();
            ThreadCtx& owner = srv_->thread(srv_->worker_of_shard(r.shard));
            if (!owner.post_release(self_->id(), r, ring_, self_->sig())) break;
            pending_releases_.pop_front();
            n++;
        }
        return n;
    }

    template <bool HasUnix, bool kEp>
    uint32_t collect_retire_work(bool unmasked = false) {
        uint32_t pubsub_work = 0;
        auto take = [&](Client* c) {
            if (!c) {
                pubsub_work += pubsub_drain_events();
                return;
            }
            // AF_UNIX accept handoffs use this channel without claiming retirement.
            // Executor completions always CAS retire_queued false->true before posting, so the bit
            // distinguishes the two meanings without adding a Client field or a catalog lock here.
            if constexpr (HasUnix)
                if (!c->retire_queued().load(std::memory_order_acquire)) {
                    adopt_accept_handoff<kEp>(c);
                    return;
                }
            c->retire_queued().store(false, std::memory_order_release);
            if (c->dead()) return;
            if (wblat::local && !wblat::local->news(*c, wblat::CompletionNews)) {
                mark_active(c);
                return;
            }
            enqueue_serve(c);  // a posted client is a serve request
            mark_active(c);
        };
        uint32_t busy_posts = 0;
        while (!script_busy_client_posts_.empty()) {
            script_busy_replay_client_post(take);
            ++busy_posts;
        }
        uint32_t n = unmasked ? self_->drain_clients_unmasked(take) : self_->drain_clients(take);
        n += busy_posts;
        // Workers mark completed-work bursts in the ready mask. Map each slot to its client,
        // enqueue serving, and mark it active. Read-side activity alone need not poll an
        // executor-written completion line on every pass.
        const uint32_t words = self_->wb_slot_words();
        for (uint32_t w = 0; w < words; w++) {
            uint64_t bits = self_->ready().take(w);
            while (bits) {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                bits &= bits - 1;
                Client* c = self_->wb_slot_client(w * 64 + b);
                if (c && !c->dead()) {
                    mark_active(c);
                    if (!wblat::local || wblat::local->news(*c, wblat::CompletionNews)) {
                        enqueue_serve(c);
                    }
                    n++;
                }
            }
        }
        if (n) wb_clock_.completed = true;
        return n + pubsub_work;
    }

    // Capped passes use a separate body so their cursor/mutation bookkeeping
    // cannot change the ordinary traversal's inlining budget. Overload calls
    // this every pass; it is deliberately neither cold nor unlikely.
    /* TOMO_TOOL_FUNCTION visit_active_rotating */
    template <bool HasTls, bool kEp, bool Fused>
    __attribute__((noinline)) uint32_t visit_active_rotating() {
        uint32_t work = 0;
        PassRequestTraversal<true> scan(pass_requests_local, active_.size());
        for (size_t idx = scan.start(); scan.valid(idx, active_.size());) {
            const uint64_t charged_before = scan.before(active_.size());
            Client* c = active_.at(idx);
            Client& conn = *c;
            DispatchResult dispatch_result = DispatchResult::Progress;
            TlsConn* tls = nullptr;
            if constexpr (HasTls) tls = tls_engine(c);
            if (backstop_pass_ && !c->serve_pending()) enqueue_serve(c);

            if constexpr (HasTls) {
                if (tls) {
                    // BIO_nwrite0 pins the input-ring frontier until the recv CQE commits it.
                    // SSL_write and opposite-direction BIO reads are proven safe while pinned,
                    // but SSL_read/SSL_accept consume the same direction and can move that
                    // frontier. Only the recv completion may drive inbound TLS while armed.
                    if (!c->closing() && !c->recv_armed())
                        (void)drive_tls<kEp, Fused>(c);
                    else if (tls->userspace()) {
                        // A synchronous transport (socket-userspace SSL_write, epoll memory BIO)
                        // sends one plaintext unit per call and completes no CQE. Progress is work,
                        // or the loop parks with units left until the idle timeout.
                        if (wb_.pump_tls<kEp>(*c, *tls)) work++;
                        if (tls->socket_userspace() && tls->has_pinned_plain())
                            arm_tls_socket_poll<kEp>(c, tls->wanted());
                    }
                    // A successful fd handshake can switch transport under drive_tls().
                    tls = tls_engine(c);
                    if constexpr (kEp)
                        if (wb_.take_send_failure()) epoll_request_close(c);
                }
            }

            // Reset only when the ROB is quiescent AND no recv is outstanding — see conn.h. Then
            // re-arm, in that order.
            if (c->scatter_barrier()) {
                broad_release_busy_escape(*c);
                if (c->blocked() && blocking_resume_move(*srv_, *self_, ring_, *c, scatter_pool_)) {
                    enqueue_serve(c);
                    work++;
                }
                // TEST HOOK (DEBUG BARRIER-HOLD) release, BEFORE the quiescence backstop so a
                // cleared latch and the backstop can both land in the same pass. Guarded on the
                // connection's own bit first, so production pays one byte test inside an arm that
                // already only runs when a barrier is set -- the server-wide load never happens.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Debug), false) &&
                    !srv_->debug_barrier_hold_armed())
                    c->barrier_release(BarrierOwner::Debug);
                // With nothing in flight every production owner has completed by definition, so
                // this releases all of them at once. It is the backstop for the four owners
                // (WAIT, EXEC, pub/sub, CLIENT fan-out) that have no owner-scoped release site.
                if (c->rob().quiesced()) c->barrier_release_quiesced();
            }
            if (c->atomic_backpressure())
                script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
            // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
            // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
            // after the FLIP and retries the still-unconsumed frame in the re-parse below.
            if (c->flip_backpressure() &&
                (!flip_dispatch_paused() ||
                 (!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))))
                c->set_flip_backpressure(false);
            // Under epoll the second half of this guard is vacuous and would be actively
            // harmful: recv_armed_ means "an edge is owed", not "the kernel holds a pointer into
            // this buffer" (nothing ever does under this engine), so testing it would make the
            // steady state -- armed and quiet -- the one state in which the append-only read
            // buffer never resets, and a long-lived connection would grow to the soft cap and
            // stall there. Quiescence alone is the real precondition, and it still holds.
            // An armed multishot recv (recv_multishot.inc) receives into provided buffers,
            // never into rbuf, so it does not pin the read buffer either.
            if (c->rob().quiesced() &&
                (kEp || !conn.recv_armed() || (__builtin_expect(msr_on_, false) && conn.msr_armed())))
                conn.reset_rbuf_at_quiescence();
            // Multishot bytes parked while the read buffer was full: deliver what fits now, before
            // the re-parse below, so they are parsed in the pass that freed the room.
            if constexpr (!kEp)
                if (__builtin_expect(msr_on_, false) && conn.msr_held() && !c->closing())
                    msr_deliver_visit(c);
            // Fill from the socket BEFORE the re-parse below, so bytes that arrived while the ROB
            // window was full are parsed in the same pass that freed the slots.
            if constexpr (kEp) {
                // A closing epoll connection owes no readiness edge. Clear recv_armed_ here because
                // there is no receive CQE to clear it; leaving it set prevents safe_to_release forever.
                // CLIENT KILL on itself uses mark_closing() to send its reply before teardown, so it
                // also needs this cleanup even when close_client() has not initiated the close.
                // io_uring needs no clear: arm_recv refuses closing clients, and the outstanding
                // receive CQE clears the flag. Cover: tests/climon.py "KILL self close-after-reply".
                if (c->closing()) c->set_recv_armed(false);
                if (!c->closing()) {
                    if constexpr (HasTls) {
                        if (tls)
                            arm_tls_recv<kEp, Fused>(c);
                        else
                            arm_recv<kEp>(c);
                    } else {
                        arm_recv<kEp>(c);
                    }
                    if constexpr (HasTls)
                        if (tls) {
                            (void)drive_tls<kEp, Fused>(c);
                            tls = tls_engine(c);
                        }
                    if (wb_.take_send_failure()) epoll_request_close(c);
                }
            }

            // Re-parse the buffered remainder. parse_and_dispatch stops when the ROB window fills
            // and is otherwise only driven by recv completions, so a client that sent a whole
            // pipeline in ONE write would get `window` replies and then hang. Retiring frees slots,
            // which is what makes the rest parseable.
            if (!c->closing() && conn.rpos() < conn.rlen() && !c->scatter_barrier() &&
                !c->parse_backpressure()) {
                // CLIENT PAUSE leaves the parsed frame at rpos. Count progress only when the cursor
                // moves while paused, so a held frame does not spin until its deadline. Select the
                // parser using c->is_tls(): that transport property survives a kTLS handoff even when
                // the userspace TLS slot is no longer the active engine.
                if (__builtin_expect(climon_pause_armed(), false)) {
                    const uint32_t rpos_before = conn.rpos();
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = parse_entry< true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = parse_entry< false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    if (conn.rpos() != rpos_before) work++;
                } else {
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = parse_entry< true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = parse_entry< false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    if (__builtin_expect(dispatch_result != DispatchResult::NeedInput, true))
                        work++;
                }
            }

            if constexpr (!kEp) {
                if constexpr (HasTls) {
                    if (tls && tls->memory_bio())
                        arm_tls_recv<kEp, Fused>(c);
                    else if (!tls)
                        arm_recv<kEp>(c);
                } else {
                    arm_recv<kEp>(c);
                }
            }

            // Progress marker: a full window with unparsed bytes (or an unarmed recv) means this
            // conn must stay active so later passes retry once retiring frees slots. We are our own
            // sender, so no poke protocol is needed -- the flush_ready pass IS the retry.
            const bool stuck = (conn.rpos() < conn.rlen() && c->rob().full()) ||
                               (!conn.recv_armed() && !c->closing());

            // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
            // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
            const bool more_input =
                conn.rpos() < conn.rlen() && dispatch_result != DispatchResult::NeedInput;
            const bool tls_output = tls && (tls->output_pending() || c->send_inflight());
            receive_work_pending_ |= more_input && !c->closing() && !c->rob().full() &&
                !c->scatter_barrier() && !c->parse_backpressure() &&
                !climon_pause_armed() && !flip_dispatch_paused();
            const bool done = c->rob().quiesced() && !more_input && !stuck && !c->serve_pending() &&
                              c->nothing_to_write() && !tls_output;
            // Completion/input/output notifications restore active membership.
            // A full ROB's buffered suffix cannot run until a completion; an
            // armed quiet receive likewise needs no parser visit each pass.
            // A blocked/barrier continuation can refuse its first resume (for
            // example, full task lanes). It still owes an IO retry even when
            // no additional owner notification will arrive.
            const bool dormant_idle = c->wb_dormant() && !c->closing() && !tls_output &&
                c->nothing_to_write() && (conn.recv_armed() || c->rob().full()) &&
                (!more_input || c->rob().full()) && !c->parse_backpressure() &&
                !c->blocked() && !c->scatter_barrier();
            // A close reached from inside the body (drive_tls, and under epoll the read/send
            // paths) may already have removed this client from the set and swapped an unvisited
            // one into its slot. Re-check identity before deciding, and do not advance past a slot
            // whose occupant changed -- the loop bound shrinks with every removal, so this
            // terminates.
            const bool still_here = idx < active_.size() && active_.at(idx) == c;
            scan.charged(idx, charged_before, still_here);
            if (!still_here) {
                scan.erased(idx, active_.size());
                continue;
            }
            if ((done || dormant_idle) && !c->closing()) {
                c->set_in_active(false);
                active_.erase_at(idx);
                scan.erased(idx, active_.size());
            } else if (c->closing() && !tls_output && closing_client_ready(c)) {
                // Both teardown fences need other workers to finish their current passes.
                // Defer in place: close_client's erase+reinsert retry would revisit this client
                // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                // so two closing IOs could each prevent the other's captured epoch from ending.
                if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                    note_close_fence_wait(c);
                    idx++;
                } else {
                    c->set_in_active(false);
                    active_.erase_at(idx);
                    scan.erased(idx, active_.size());
                    close_client(c);
                }
            } else {
                if (c->closing() && !tls_output) note_close_fence_wait(c);
                idx++;
            }
        }
        return work;
    }

    // ---- retire -> stage bytes -> send -------------------------------------------------------------
    // In both thread modes this IO owner reclaims unpinned receive buffers, rearms receives,
    // retires replies and serves output.
    // Service this IO worker's active clients, then the captured serving FIFO. Requires
    // matching transport/role flags and stable client lifetimes; callbacks may mutate active_,
    // so traverse it by index. Respect receive/BIO pins before buffer reuse and observe ROB
    // completion before retirement. A fused executor pass follows parsing (owner work in 1s,
    // local reads); pub/sub fanout precedes
    // serving. Full ROBs, SQE shortage, and close fences retain retry reachability; AOF send
    // gating returns accumulated work without sending until the durability target is ready.
    /* TOMO_TOOL_FUNCTION flush_ready */
    template <bool HasTls, bool kEp, bool Fused = false, bool HasUnix = false,
              bool SweepPass = false>
    uint32_t /* TOMO_TOOL_BIND flush_ready */ flush_ready() {
        script_busy_replay_ends();
        uint32_t work = 0;
        receive_work_pending_ = false;
        backstop_pass_ = (++flush_tick_ >= kFlushBackstopEvery);
        if (backstop_pass_) flush_tick_ = 0;

        // Phase 1: rearm and parse active connections before serving their replies.
        // Receive arming precedes send work so reply backlogs do not leave drained sockets
        // without a receive. Indexed traversal tolerates close/retry mutations of active_.
        if (kEp || !pass_requests_local || !pass_requests_local->rotating) {
            for (size_t idx = 0; idx < active_.size();) {
                Client* c = active_.at(idx);
                Client& conn = *c;
                DispatchResult dispatch_result = DispatchResult::Progress;
                TlsConn* tls = nullptr;
                if constexpr (HasTls) tls = tls_engine(c);
                if (backstop_pass_ && !c->serve_pending()) enqueue_serve(c);

                if constexpr (HasTls) {
                    if (tls) {
                        // BIO_nwrite0 pins the input-ring frontier until the recv CQE commits it.
                        // SSL_write and opposite-direction BIO reads are proven safe while pinned,
                        // but SSL_read/SSL_accept consume the same direction and can move that
                        // frontier. Only the recv completion may drive inbound TLS while armed.
                        if (!c->closing() && !c->recv_armed())
                            (void)drive_tls<kEp, Fused>(c);
                        else if (tls->userspace()) {
                            // A synchronous transport (socket-userspace SSL_write, epoll memory BIO)
                            // sends one plaintext unit per call and completes no CQE. Progress is work,
                            // or the loop parks with units left until the idle timeout.
                            if (wb_.pump_tls<kEp>(*c, *tls)) work++;
                            if (tls->socket_userspace() && tls->has_pinned_plain())
                                arm_tls_socket_poll<kEp>(c, tls->wanted());
                        }
                        // A successful fd handshake can switch transport under drive_tls().
                        tls = tls_engine(c);
                        if constexpr (kEp)
                            if (wb_.take_send_failure()) epoll_request_close(c);
                    }
                }

                // Reset only when the ROB is quiescent AND no recv is outstanding — see conn.h. Then
                // re-arm, in that order.
                if (c->scatter_barrier()) {
                    broad_release_busy_escape(*c);
                    if (c->blocked() && blocking_resume_move(*srv_, *self_, ring_, *c, scatter_pool_)) {
                        enqueue_serve(c);
                        work++;
                    }
                    // TEST HOOK (DEBUG BARRIER-HOLD) release, BEFORE the quiescence backstop so a
                    // cleared latch and the backstop can both land in the same pass. Guarded on the
                    // connection's own bit first, so production pays one byte test inside an arm that
                    // already only runs when a barrier is set -- the server-wide load never happens.
                    if (__builtin_expect(c->barrier_held_by(BarrierOwner::Debug), false) &&
                        !srv_->debug_barrier_hold_armed())
                        c->barrier_release(BarrierOwner::Debug);
                    // With nothing in flight every production owner has completed by definition, so
                    // this releases all of them at once. It is the backstop for the four owners
                    // (WAIT, EXEC, pub/sub, CLIENT fan-out) that have no owner-scoped release site.
                    if (c->rob().quiesced()) c->barrier_release_quiesced();
                }
                if (c->atomic_backpressure())
                    script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
                // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
                // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
                // after the FLIP and retries the still-unconsumed frame in the re-parse below.
                if (c->flip_backpressure() &&
                    (!flip_dispatch_paused() ||
                     (!kSingleDatabase && multidb_dispatch_allowed(*srv_, *c))))
                    c->set_flip_backpressure(false);
                // Under epoll the second half of this guard is vacuous and would be actively
                // harmful: recv_armed_ means "an edge is owed", not "the kernel holds a pointer into
                // this buffer" (nothing ever does under this engine), so testing it would make the
                // steady state -- armed and quiet -- the one state in which the append-only read
                // buffer never resets, and a long-lived connection would grow to the soft cap and
                // stall there. Quiescence alone is the real precondition, and it still holds.
                // An armed multishot recv (recv_multishot.inc) receives into provided buffers,
                // never into rbuf, so it does not pin the read buffer either.
                if (c->rob().quiesced() &&
                    (kEp || !conn.recv_armed() || (__builtin_expect(msr_on_, false) && conn.msr_armed())))
                    conn.reset_rbuf_at_quiescence();
                // Multishot bytes parked while the read buffer was full: deliver what fits now, before
                // the re-parse below, so they are parsed in the pass that freed the room.
                if constexpr (!kEp)
                    if (__builtin_expect(msr_on_, false) && conn.msr_held() && !c->closing())
                        msr_deliver_visit(c);
                // Fill from the socket BEFORE the re-parse below, so bytes that arrived while the ROB
                // window was full are parsed in the same pass that freed the slots.
                if constexpr (kEp) {
                    // A closing epoll connection owes no readiness edge. Clear recv_armed_ here because
                    // there is no receive CQE to clear it; leaving it set prevents safe_to_release forever.
                    // CLIENT KILL on itself uses mark_closing() to send its reply before teardown, so it
                    // also needs this cleanup even when close_client() has not initiated the close.
                    // io_uring needs no clear: arm_recv refuses closing clients, and the outstanding
                    // receive CQE clears the flag. Cover: tests/climon.py "KILL self close-after-reply".
                    if (c->closing()) c->set_recv_armed(false);
                    if (!c->closing()) {
                        if constexpr (HasTls) {
                            if (tls)
                                arm_tls_recv<kEp, Fused>(c);
                            else
                                arm_recv<kEp>(c);
                        } else {
                            arm_recv<kEp>(c);
                        }
                        if constexpr (HasTls)
                            if (tls) {
                                (void)drive_tls<kEp, Fused>(c);
                                tls = tls_engine(c);
                            }
                        if (wb_.take_send_failure()) epoll_request_close(c);
                    }
                }

                // Re-parse the buffered remainder. parse_and_dispatch stops when the ROB window fills
                // and is otherwise only driven by recv completions, so a client that sent a whole
                // pipeline in ONE write would get `window` replies and then hang. Retiring frees slots,
                // which is what makes the rest parseable.
                if (!c->closing() && conn.rpos() < conn.rlen() && !c->scatter_barrier() &&
                    !c->parse_backpressure()) {
                    // CLIENT PAUSE leaves the parsed frame at rpos. Count progress only when the cursor
                    // moves while paused, so a held frame does not spin until its deadline. Select the
                    // parser using c->is_tls(): that transport property survives a kTLS handoff even when
                    // the userspace TLS slot is no longer the active engine.
                    if (__builtin_expect(climon_pause_armed(), false)) {
                        const uint32_t rpos_before = conn.rpos();
                        if constexpr (HasTls) {
                            if (c->is_tls())
                                dispatch_result = parse_entry< true,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                            else
                                dispatch_result = parse_entry< false,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        } else {
                            dispatch_result = parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        }
                        if (conn.rpos() != rpos_before) work++;
                    } else {
                        if constexpr (HasTls) {
                            if (c->is_tls())
                                dispatch_result = parse_entry< true,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                            else
                                dispatch_result = parse_entry< false,
                                Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        } else {
                            dispatch_result = parse_entry< false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        }
                        if (__builtin_expect(dispatch_result != DispatchResult::NeedInput, true))
                            work++;
                    }
                }

                if constexpr (!kEp) {
                    if constexpr (HasTls) {
                        if (tls && tls->memory_bio())
                            arm_tls_recv<kEp, Fused>(c);
                        else if (!tls)
                            arm_recv<kEp>(c);
                    } else {
                        arm_recv<kEp>(c);
                    }
                }

                // Progress marker: a full window with unparsed bytes (or an unarmed recv) means this
                // conn must stay active so later passes retry once retiring frees slots. We are our own
                // sender, so no poke protocol is needed -- the flush_ready pass IS the retry.
                const bool stuck = (conn.rpos() < conn.rlen() && c->rob().full()) ||
                                   (!conn.recv_armed() && !c->closing());

                // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
                // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
                const bool more_input =
                    conn.rpos() < conn.rlen() && dispatch_result != DispatchResult::NeedInput;
                const bool tls_output = tls && (tls->output_pending() || c->send_inflight());
                receive_work_pending_ |= more_input && !c->closing() && !c->rob().full() &&
                    !c->scatter_barrier() && !c->parse_backpressure() &&
                    !climon_pause_armed() && !flip_dispatch_paused();
                const bool done = c->rob().quiesced() && !more_input && !stuck && !c->serve_pending() &&
                                  c->nothing_to_write() && !tls_output;
                // Completion/input/output notifications restore active membership.
                // A full ROB's buffered suffix cannot run until a completion; an
                // armed quiet receive likewise needs no parser visit each pass.
                // A blocked/barrier continuation can refuse its first resume (for
                // example, full task lanes). It still owes an IO retry even when
                // no additional owner notification will arrive.
                const bool dormant_idle = c->wb_dormant() && !c->closing() && !tls_output &&
                    c->nothing_to_write() && (conn.recv_armed() || c->rob().full()) &&
                    (!more_input || c->rob().full()) && !c->parse_backpressure() &&
                    !c->blocked() && !c->scatter_barrier();
                // A close reached from inside the body (drive_tls, and under epoll the read/send
                // paths) may already have removed this client from the set and swapped an unvisited
                // one into its slot. Re-check identity before deciding, and do not advance past a slot
                // whose occupant changed -- the loop bound shrinks with every removal, so this
                // terminates.
                if (idx >= active_.size() || active_.at(idx) != c) continue;
                if ((done || dormant_idle) && !c->closing()) {
                    c->set_in_active(false);
                    active_.erase_at(idx);
                } else if (c->closing() && !tls_output && closing_client_ready(c)) {
                    // Both teardown fences need other workers to finish their current passes.
                    // Defer in place: close_client's erase+reinsert retry would revisit this client
                    // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                    // so two closing IOs could each prevent the other's captured epoch from ending.
                    if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                        note_close_fence_wait(c);
                        idx++;
                    } else {
                        c->set_in_active(false);
                        active_.erase_at(idx);
                        close_client(c);
                    }
                } else {
                    if (c->closing() && !tls_output) note_close_fence_wait(c);
                    idx++;
                }
            }
        } else {
            if constexpr (!kEp) work += visit_active_rotating<HasTls, kEp, Fused>();
        }
        // Phase 2: process deferred closes outside the active-set traversal.
        // The epoll engine's deferred closes. A synchronous recv/send discovers a dead peer several
        // frames inside the walk above; closing it THERE would mutate the set under the walk, so
        // the sites queue instead and the teardown happens here, between phases, where nothing is
        // iterating. Duplicates are harmless -- close_client is idempotent on an already-dead
        // client and simply retries one whose quiescence fence has not opened yet.
        if constexpr (kEp) {
            while (!epoll_closes_.empty()) {
                Client* victim = epoll_closes_.back();
                epoll_closes_.pop_back();
                epoll_close_now(victim);
            }
        }

        // Phase 3: run one fused executor pass and collect its completions: the owner batch
        // in 1s.
        // The fused loop rotates whole streams: finish the bounded IFID phase above, execute one
        // batch, collect its local self-lane completions, then enter the write-back phase.
        if constexpr (Fused) {
            work += SweepPass ? fused_executor_->fused_baseline_sweep()
                              : fused_executor_->fused_baseline_pass();
            work += collect_retire_work<HasUnix, kEp>(SweepPass);
        }

        // Phase 4: flush pub/sub fanout before any subscriber serving.
        // PUB/SUB PASS BOUNDARY -- between parsing and serving, on purpose. Everything this pass
        // parsed is resolved and appended to its subscribers' buffers HERE, so the serving phase
        // (Phase 5, wb_rule::Phase2::serve) sends one coalesced write per subscriber instead of
        // one per message. Off/unarmed servers pay one
        // predicted branch on a bool; all the machinery is out-of-line and cold.
        if (__builtin_expect(pubsub_pass_pending_, false)) work += pubsub_pass_flush();

        // Phase 5: honor the AOF reply fence, then serve the captured FIFO once.
        if (wblat::local) wb_group_poll();
        if (!pending_serve_.empty()) {
            AofManager& aof = srv_->aof();
            if (__builtin_expect(aof.configured(), false)) {
                if (!aof_gate_target_) aof_gate_target_ = aof.posted_sequence();
                if (!aof.reply_gate_ready(aof_gate_target_)) {
                    aof.register_send_gate_wait(self_->id());
                    return work;
                }
            }
            aof_gate_target_ = 0;
        } else {
            aof_gate_target_ = 0;
        }
        if (__builtin_expect(strict_order_, false))
            return work + strict_serve<HasTls, kEp, Fused>();
        return work + wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused>(*this);
    }

    void enqueue_serve(Client* c) {
        if (c->wb_dormant()) {
            srv_->wb_group_thread(self_->id())->wake(*c);
            pending_serve_.push_back(c);
            return;
        }
        if (c->serve_pending()) return;  // already queued
        c->set_serve_pending(true);
        pending_serve_.push_back(c);
    }

    // IO owns both ROB frontiers, so this 100us signal beat can maintain head_since without a
    // Client field or a per-operation hook. The active set bounds the walk to connections already
    // carrying work. Entries not seen in this beat are erased, which also makes client teardown and
    // pointer reuse harmless without touching either lifecycle hot path.
    void sample_rob_head_age(uint64_t now_us) {
        LoopSignals& sig = self_->sig();
        if (++rob_age_generation_ == 0) {
            rob_head_ages_.clear();
            rob_age_generation_ = 1;
        }
        uint64_t oldest_us = 0;
        bool observed = false;
        for (size_t i = 0; i < active_.size(); i++) {
            Client* client = active_.at(i);
            if (!client || client->dead()) continue;
            const uint64_t head = client->rob().flush_id();
            if (head == client->rob().dispatch_id()) continue;
            auto [it, inserted] = rob_head_ages_.try_emplace(client);
            RobHeadAge& age = it->second;
            if (inserted || age.head_id != head) {
                age.head_id = head;
                age.head_since_us = now_us;
            }
            age.seen_generation = rob_age_generation_;
            oldest_us = std::max(oldest_us, now_us - age.head_since_us);
            observed = true;
        }
        for (auto it = rob_head_ages_.begin(); it != rob_head_ages_.end();) {
            if (it->second.seen_generation != rob_age_generation_)
                it = rob_head_ages_.erase(it);
            else
                ++it;
        }
        if (observed)
            sig.observe_oldest_age(oldest_us);
        else
            sig.clear_oldest_age();
    }

    enum class DeferredTimerKind : uint8_t {
        WaitZero,
        DebugSleepOk,
        TrackingOn,
        ReceiveFin,
        ReceiveEof,
        AcceptRetry
    };
    // IO-owned tagged continuation. Client/ROB references are borrowed until completion
    // or cancellation. Kind selects deadline/ticket and overloaded op_id/slow_started_ns;
    // AcceptRetry carries a listener generation without a Client. Vector removal owns no
    // client deletion; completion publishes Done, and close cancels client timers first.
    struct DeferredTimer {
        Client* client = nullptr;
        uint64_t op_id = 0;
        uint64_t deadline_ms =
            0;  // WAIT deadline (0 = forever), or a DEBUG SLEEP completion ticket
        uint64_t slow_started_ns = 0;
        SlowlogArm slowlog_arm{};
        DeferredTimerKind kind = DeferredTimerKind::WaitZero;
    };

    // Cold EOF lifecycle. ReceiveFin keeps retrying an epoll short read until recv(0).
    // ReceiveEof holds recv_armed as an admission fence, with no kernel buffer pin.
    // For these two kinds op_id/slow_started_ns snapshot flush_id/output bytes.
    void receive_fin(Client* client, bool input_ended);
    void receive_tls_end(Client* client);
    bool receive_tls_draining(Client* client);
    bool receive_eof_pending(const Client* client) const;
#if TOMO_SPLIT_BUILD
    bool receive_eof_blocks_flip(const Client* client) const;
#endif
    void receive_eof_forget(Client* client);
    bool receive_eof_pass(size_t index, uint64_t now_ms);

    [[gnu::cold, gnu::noinline]] void backoff_accept(UrKind kind) {
        // Stop level-triggered readiness as well as uring rearming. The
        // owner-local timer service wakes the issuer; no per-command state or
        // sleeping worker is introduced. Generation checks discard retired roles.
        const int fd = kind == UrKind::UnixAccept  ? unix_listen_fd_
                       : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                   : listen_fd_;
        if (epoll_) (void)ep_.del(fd);
        try {
            deferred_timers_.push_back(DeferredTimer{nullptr,
                                                     static_cast<uint64_t>(kind),
                                                     now_ns() / 1000000ull + 100,
                                                     accept_generation_,
                                                     {},
                                                     DeferredTimerKind::AcceptRetry});
        } catch (const std::bad_alloc&) {
            std::fprintf(stderr, "Out of memory scheduling accept retry\n");
            (void)srv_->request_signal_shutdown();
        }
    }

    int debug_sleep_timer_start(Client* client, uint64_t op_id, uint64_t delay_us,
                                uint64_t slow_started_ns, const SlowlogArm& arm) {
        // Reserve ownership before publishing a pause; an allocation failure must not leave
        // a process-wide action without a corresponding command result.
        try {
            deferred_timers_.push_back(DeferredTimer{client, op_id, 0, slow_started_ns, arm,
                                                     DeferredTimerKind::DebugSleepOk});
        } catch (const std::bad_alloc&) {
            return -1;
        }
        const uint64_t ticket = srv_->debug_sleep_start(delay_us, self_->id());
        if (!ticket) {
            deferred_timers_.pop_back();
            return 0;
        }
        deferred_timers_.back().deadline_ms = ticket;
        return 1;
    }

    bool deferred_timer_start(Client* client, uint64_t op_id, DeferredTimerKind kind,
                              uint64_t delay_ms, uint64_t slow_started_ns,
                              const SlowlogArm& slowlog_arm) {
        const uint64_t now_ms = now_ns() / 1000000ull;
        const uint64_t deadline_ms = !delay_ms                        ? 0
                                     : delay_ms > UINT64_MAX - now_ms ? UINT64_MAX
                                                                      : now_ms + delay_ms;
        try {
            deferred_timers_.push_back(
                DeferredTimer{client, op_id, deadline_ms, slow_started_ns, slowlog_arm, kind});
        } catch (const std::bad_alloc&) {
            return false;
        }
        srv_->blocking_client_parked();
        return true;
    }

    // Advance timers on their IO owner using the pass's monotonic millisecond sample.
    // Timer-held clients/ROB slots must remain live until completion/cancellation. Dispatch
    // EOF/accept continuations by kind; release-store completed command replies as Done,
    // remove the timer, and enqueue serving. Unready timers stay pending; stale listener
    // generations are discarded and failed accept registration schedules another retry.
    uint32_t deferred_timer_pass(uint64_t now_ms) {
        uint32_t completed = 0;
        for (size_t i = 0; i < deferred_timers_.size();) {
            const DeferredTimer timer = deferred_timers_[i];
            if (timer.kind == DeferredTimerKind::ReceiveFin ||
                timer.kind == DeferredTimerKind::ReceiveEof) {
                if (receive_eof_pass(i, now_ms))
                    completed++;
                else
                    i++;
                continue;
            }
            if (timer.kind == DeferredTimerKind::AcceptRetry) {
                if (now_ms < timer.deadline_ms) {
                    ++i;
                    continue;
                }
                deferred_timers_[i] = deferred_timers_.back();
                deferred_timers_.pop_back();
                if (timer.slow_started_ns != accept_generation_ || self_->role() != Role::Ifid ||
                    accept_quiescing_)
                    continue;
                const UrKind kind = static_cast<UrKind>(timer.op_id);
                if (epoll_) {
                    const int fd = kind == UrKind::UnixAccept  ? unix_listen_fd_
                                   : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                               : listen_fd_;
                    if (fd >= 0 && !ep_.add(fd, EPOLLIN, ur_tag(kind, nullptr)))
                        backoff_accept(kind);
                } else {
                    arm_accept(kind);
                }
                ++completed;
                continue;
            }
            const bool ready =
                timer.kind == DeferredTimerKind::DebugSleepOk
                    ? srv_->debug_sleep_complete(timer.deadline_ms)
                : timer.kind == DeferredTimerKind::TrackingOn
                    ? srv_->tracking_config_ready(timer.deadline_ms)
                    : (timer.deadline_ms && now_ms >= timer.deadline_ms) ||
                          server_tail_wait_ready(timer.client->rob().at(timer.op_id), timer.client);
            if (!ready) {
                i++;
                continue;
            }
            Client* client = timer.client;
            Op& op = client->rob().at(timer.op_id);
            if (timer.kind == DeferredTimerKind::WaitZero) {
                const uint64_t started = __builtin_expect(srv_->latency_tracking(), false)
                                             ? latency_tracking_start()
                                             : 0;
                server_tail_reply_wait(op, client);
                if (started) {
                    latency_tracking_part(self_->id(), op, started);
                    latency_tracking_retire(self_->id(), op);
                }
            } else {
                reply_ok(op.sink());
                if (timer.slowlog_arm.armed()) {
                    timespec wall{};
                    ::clock_gettime(CLOCK_REALTIME, &wall);
                    slowlog_recorder(
                        self_->id(), client->id(), op, now_ns() - timer.slow_started_ns,
                        static_cast<int64_t>(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000,
                        timer.slowlog_arm, true, timer.slow_started_ns);
                }
            }
            op.state.store(OpState::Done, std::memory_order_release);
            client->set_blocked(false);
            client->set_last_interaction_s(cached_now_s_);
            if (timer.kind == DeferredTimerKind::WaitZero) srv_->blocking_client_unparked();
            deferred_timers_[i] = deferred_timers_.back();
            deferred_timers_.pop_back();
            enqueue_serve(client);
            mark_active(client);
            completed++;
        }
        return completed;
    }

    bool deferred_timer_cancel(Client* client) {
        bool cancelled = false;
        for (size_t i = 0; i < deferred_timers_.size();) {
            const DeferredTimer timer = deferred_timers_[i];
            if (timer.client != client) {
                i++;
                continue;
            }
            Op& op = client->rob().at(timer.op_id);
            op.state.store(OpState::Done, std::memory_order_release);
            if (timer.kind == DeferredTimerKind::WaitZero) srv_->blocking_client_unparked();
            deferred_timers_[i] = deferred_timers_.back();
            deferred_timers_.pop_back();
            cancelled = true;
        }
        if (cancelled) client->set_blocked(false);
        return cancelled;
    }

    bool client_obuf_check(Client* c, bool async) {
        if (c->closing() || c->dead()) return false;
        if (!srv_->client_obuf_class_armed(c->subscriber_mode())) {
            c->stop_obuf_tracking();
            return false;
        }
        c->start_obuf_tracking();
        const ClientLimitsConfigSnapshot limits = srv_->client_limits_snapshot(self_->id());
        const ClientBufferLimit& limit = c->subscriber_mode() ? limits.pubsub : limits.normal;
        if (!limit.hard_bytes && !limit.soft_bytes) {
            c->set_obuf_soft_since_s(0);
            return false;
        }
        uint64_t used = c->obuf_bytes() + wb_.deferred_output_bytes(*c);
        const auto pending = pubsub_pending_.find(c->id());
        if (pending != pubsub_pending_.end()) used += pending->second.deferred.size();
        bool over = limit.hard_bytes && used >= limit.hard_bytes;
        if (!over && limit.soft_bytes && used >= limit.soft_bytes) {
            if (!c->obuf_soft_since_s())
                c->set_obuf_soft_since_s(cached_now_s_);
            else if (cached_now_s_ - c->obuf_soft_since_s() > limit.soft_seconds)
                over = true;
        } else if (!over) {
            c->set_obuf_soft_since_s(0);
        }
        if (!over) return false;

        srv_->note_client_output_buffer_limit_disconnect();
        if (async)
            std::fprintf(
                stderr,
                "Client id=%llu scheduled to be closed ASAP for overcoming of output buffer limits.\n",
                static_cast<unsigned long long>(c->id()));
        else
            std::fprintf(stderr, "Client id=%llu closed for overcoming of output buffer limits.\n",
                         static_cast<unsigned long long>(c->id()));
        force_close_client(c);
        return true;
    }

    [[gnu::noinline, gnu::cold]] void client_buffer_cron(Client* c) {
        if (find_client_migration(c)) return;
        TlsConn* tls = tls_engine(c);
        // Userspace TLS pins its BIO/poll, not Client::rbuf. kTLS and plaintext recv pin rbuf;
        // a multishot recv receives into provided buffers and pins nothing here.
        const bool pinned = !epoll_ && c->recv_armed() && !c->msr_armed() && (!tls || tls->ktls());
        if (!idle_buffers_.visit(*c, cached_now_ms_, pinned, tls && tls->has_pinned_plain()))
            return;
        io_uring_sqe* sqe = ring_.sqe();
        if (!sqe) return;  // the next cron visit retries without touching the pinned allocation
        io_uring_prep_cancel64(sqe, ur_tag(UrKind::Recv, c), 0);
        // No Client pointer on the acknowledgement: it can outlive the original Recv CQE.
        sqe->user_data = ur_tag(UrKind::MigrateCancel, nullptr);
    }

    unsigned idle_timeout_ms(uint64_t now_us = now_ns() / 1000ull) const {
        const uint64_t now_ms = now_us / 1000;
        uint64_t deadline = now_ms + kParkNetMs;  // park_net.h: the missed-wake safety net
#ifndef TOMO_CLOSEFENCE_NEGATIVE
        // Epoch progress has no completion/wakeup producer. A fence-only close is deliberately
        // not sweep work (spinning here can pin a peer's epoch). Bound its next audit instead.
        for (const Client* client : active_.v)
            if (client->closing()) {
                deadline = std::min(deadline, now_ms + 1);
                break;
            }
#endif
        // The cron beat is a second rescue of a missed wake; the diagnostic build drops it too.
        if (!kParkNetStretched && client_cron_was_armed_)
            deadline = std::min(deadline, client_cron_beat_ms_);
        // Connection timers have no external producer to wake their owner.
        for (const auto& timer : deferred_timers_)
            if ((timer.kind == DeferredTimerKind::WaitZero ||
                 timer.kind == DeferredTimerKind::AcceptRetry) &&
                timer.deadline_ms)
                deadline = std::min(deadline, timer.deadline_ms);
            else if (timer.kind == DeferredTimerKind::TrackingOn)
                // Owner acknowledgements publish a mailbox word, not an IO
                // completion. Only this cold control wait needs a short poll.
                deadline = std::min(deadline, now_ms + 1);
        return wb_clock_.park_timeout_ms(
            deadline > now_ms ? static_cast<unsigned>(deadline - now_ms) : 0,
            now_us - wb_clock_.now_us);
    }

    uint32_t client_cron_pass(uint32_t hz) {
        auto& clients = self_->clients();
        // Once per second, on the existing cron wakeup, without touching the
        // command path or reading a live executor's reply heap.
        static thread_local uint64_t retention_sample_second = UINT64_MAX;
        if (retention_sample_second != cached_now_s_) {
            retention_sample_second = cached_now_s_;
            uint64_t exec_bytes = 0, reply_bytes = 0;
            for (const Client* c : clients) {
                if (find_client_migration(const_cast<Client*>(c))) continue;
                exec_bytes += multi_recycled_bytes(c->multi_session());
                reply_bytes += c->retained_reply_heap_bytes();
            }
            srv_->sample_retention(self_->id(), TxnCounter::RetainedExecBytes, exec_bytes);
            srv_->sample_retention(self_->id(), TxnCounter::RetainedReplyBytes, reply_bytes);
            srv_->sample_retention(self_->id(), TxnCounter::RetentionExecReleases, exec_retention_releases);
            srv_->sample_retention(self_->id(), TxnCounter::RetentionReplyReleases, reply_retention_releases);
        }
        const size_t initial = clients.size();
        if (!initial) {
            idle_buffers_.purge_reclaimed(cached_now_ms_);
            client_cron_cursor_ = 0;
            return 0;
        }
        size_t visits = initial / hz;
        if (visits < kClientCronMinVisits)
            visits = std::min(initial, static_cast<size_t>(kClientCronMinVisits));

        const uint32_t timeout = srv_->timeout();
        uint32_t work = 0;
        for (size_t visited = 0; visited < visits && !clients.empty(); visited++) {
            if (client_cron_cursor_ >= clients.size()) client_cron_cursor_ = 0;
            Client* c = clients[client_cron_cursor_];
            const size_t before = clients.size();
            bool closed = false;
            if (timeout && !c->blocked() && !c->subscriber_mode() && !c->closing() &&
                cached_now_s_ - c->last_interaction_s() > timeout) {
                force_close_client(c);
                closed = true;
            } else if (client_obuf_check(c, false)) {
                closed = true;
            }
            if (!closed) client_buffer_cron(c);
            work++;
            // close_client removes by swap-with-back. Revisit this index so the swapped-in client
            // is not skipped; if teardown is still pending, advance past the unchanged entry.
            if (!closed || clients.size() == before) client_cron_cursor_++;
        }
        idle_buffers_.purge_reclaimed(cached_now_ms_);
        return work;
    }

    uint32_t lb_client_signal_pass() {
        lb_client_observations_.clear();
        if (lb_client_observations_.capacity() < self_->clients().size())
            lb_client_observations_.reserve(self_->clients().size());
        for (Client* client : self_->clients()) {
            if (client->dead()) continue;
            lb_client_observations_.push_back(
                {client->id(), client->rob().dispatch_id(), client->rob().in_flight()});
        }
        srv_->lb_publish_client_observations(self_->id(), lb_client_observations_);
        return static_cast<uint32_t>(lb_client_observations_.size());
    }

    bool aof_writer_bound() const {
        // bind_writer succeeds on each configured IO, but only the elected one writes.
        // aof_bound_ stays sticky across IO->EX->IO because the ring binding spans role tenures.
        return aof_bound_ && srv_->aof().writer_is(self_->id());
    }

    bool snapshot_writer_bound() {
        if (!self_->snapshot_writer_bound()) return false;
        if (srv_->snapshot().writer_is(self_->id())) return true;
        // Only this IO can start a new snapshot using its writer identity. A peer may select
        // itself after Idle, but cannot race a new epoch onto this private latch.
        self_->set_snapshot_writer_bound(false);
        return false;
    }

    void flip_pass_begin() { flip_stage_snapshot_ = srv_->flip_stage(); }

    __attribute__((noinline)) bool flip_dispatch_paused() const {
        // Standalone/cold callers outside run_loop have no pass snapshot. Use their
        // live fence (including serverless witnesses); every production pass sets this byte.
        return (flip_stage_snapshot_ == kNoFlipSnapshot ? srv_->flip_stage()
                                                        : flip_stage_snapshot_) != FlipStage::Idle;
    }

    void refresh_save_cron_writer() {
        // Boot/CONFIG and the RoleReady acquire are the only election readers. Role stores
        // precede RoleReady, and another conversion cannot begin before this IO acknowledges.
        // activate() can run between individual role stores: do not inspect Placement then.
        const auto stage = srv_->flip_stage();
        if (stage != FlipStage::Idle && stage != FlipStage::RoleReady) return;
        const auto& owners = srv_->placement().ifid_threads();
        save_cron_writer_ = !owners.empty() && owners.front() == self_->id();
        // Keep the elected looker even with save "". A signal can set kSignalShutdown after
        // CONFIG captured its mailbox, without changing the config version. save_cron_pass()
        // rechecks the live policy on its cold beat, including that signal/CONFIG race.
    }

    void refresh_notify_config() {
        LiveConfigSnapshot snapshot;
        if (!srv_->live_config_snapshot_if_changed(self_->id(), notify_config_version_, snapshot))
            return;
        notify_config_armed_ = snapshot.notify_events != 0;
        save_config_armed_ = snapshot.save_armed;
        refresh_save_cron_writer();
        notify_armed_ = notify_config_armed_ || save_config_armed_ || climon_armed_cached_ != 0;
        proto_max_bulk_len_ = snapshot.proto_max_bulk_len;
        client_query_buffer_limit_ = snapshot.client_query_buffer_limit;
        // Connection-local commands never reach an executor, so the IO thread owns their timing.
        // Same snapshot, same pass, no extra load.
        slowlog_arm_.slowlog_us = snapshot.slowlog_log_slower_than;
        slowlog_arm_.latency_ms = snapshot.latency_monitor_threshold;
        slowlog_arm_.latency_tracking = snapshot.latency_tracking;
        latency_tracking_bind(snapshot.latency_tracking);
        // RYOW, owner-tail and MGET fences outlive a latency-tracking switch.
        // Only lane admission is vetoed by tracking, in read_local_parse.inc.
        read_local_bookkeeping_ = srv_->read_local_enabled();
        slowlog_armed_ = slowlog_arm_.armed();
        if (srv_->read_local_enabled()) {
            fused_executor_->set_read_local_point_writes_precise(
                snapshot.maxmemory == 0 || snapshot.policy == MaxmemoryPolicy::NoEviction);
            fused_executor_->set_read_local_keymiss_notify(
                (snapshot.notify_events & NOTIFY_KEY_MISS) != 0);
        }
        notify_config_version_ = snapshot.version;
    }

    [[gnu::cold]] [[gnu::noinline]] void script_busy_defer_close(Client* c, bool drain_tls_output) {
        if (c != script_busy_client_ && !c->dead()) {
            (void)wb_.take_send_failure();
            for (auto& pending : script_busy_closes_) {
                if (pending.first != c) continue;
                pending.second |= drain_tls_output;
                return;
            }
            // Do not mark_closing here: the first ordinary close must still
            // cancel blocking/timers, shut down TLS and break kernel pins.
            script_busy_closes_.emplace_back(c, drain_tls_output);
            mark_active(c);
        }
    }

    // Policy/administrative closes override terminal-input admission. Transport failures
    // still preserve accepted commands through close_client's drain guard.
    [[gnu::cold]] [[gnu::noinline]] void force_close_client(Client* c) {
        if (receive_tls_draining(c)) srv_->note_txn(self_->id(), TxnCounter::TlsForcedCloses);
        receive_eof_forget(c);
        close_client(c);
    }

    // Close on the connection's IO owner; c must remain allocated and cannot be migrated
    // concurrently. Cancel timers/blocking state and stop transport input, but retain TLS
    // output when requested. Pub/sub, ROB/kernel, and acquired executor-scope fences must
    // all clear before releasing catalogs, the fd, and WB slot. Mark dead once and defer
    // Client deletion across inbox-drain grace passes. Unready fences reinsert active work;
    // allocation failure in the executor fence also keeps the client alive for retry.
    void close_client(Client* c, bool drain_tls_output = false
#ifdef TOMO_CONNRESET_TRACE
                      ,
                      std::source_location site = std::source_location::current()
#endif
    ) {
        if (__builtin_expect(script_busy_active_, false)) {
            script_busy_defer_close(c, drain_tls_output);
            return;
        }
        // Closing is idempotent: receive and send failures may both request it. A dead client
        // is already on the deferred-free list; inserting it twice would cause a double delete.
        if (c->dead()) return;
        // Failed output cannot revoke commands accepted before terminal TLS input.
        if (receive_tls_draining(c)) {
            mark_active(c);
            return;
        }
        receive_eof_forget(c);
        command_client_closing(c);
        climon_unpark_paused(c);
        if (c->wb_dormant()) enqueue_serve(c);
        if (!c->closing()) {
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), "close_begin", site);
#endif
            c->mark_closing();
            if (deferred_timer_cancel(c)) enqueue_serve(c);
            if (c->blocked() && blocking_cancel_client(*srv_, *self_, ring_, *c)) enqueue_serve(c);
            TlsConn* slot_tls = tls_slot_conn(c);
            if (slot_tls && slot_tls->ktls() && !c->send_inflight() &&
                !slot_tls->shutdown_started()) {
                // recv(EIO) is how kTLS reports peer close_notify. The first SSL_shutdown call
                // emits our close_notify through TLS_TX without entering the application path.
                (void)slot_tls->shutdown();
            }
            TlsConn* tls = tls_engine(c);
            if (tls && tls->userspace() && !tls->shutdown_started()) {
                (void)tls->shutdown();
                (void)wb_.pump_tls_any(*c, *tls);
            }
            // Under epoll recv_armed_ records an owed edge, not a kernel buffer pointer.
            // A closing socket owes no edge; clear these flags or safe_to_release can retain
            // the Client indefinitely.
            if (epoll_) {
                c->set_recv_armed(false);
                c->set_send_inflight(false);
            }
            (void)wb_.take_send_failure();
            // Break any in-flight recv/send NOW: safe_to_release refuses to free while the kernel
            // holds a buffer pointer (recv_armed / send_inflight), and those only clear when their
            // CQEs come back -- which a half-open peer might never trigger on its own.
            const bool pending_tls_output = tls && (tls->output_pending() || c->send_inflight());
            if (drain_tls_output && pending_tls_output && tls->input_ended)
                srv_->note_txn(self_->id(), TxnCounter::TlsShutdownDrains);
            if (!(drain_tls_output && pending_tls_output)) ::shutdown(c->fd(), SHUT_RDWR);
        }
        // Multishot receive: cancel the request (retried on every attempt) and return parked
        // buffers. Its final completion clears recv_armed for the safe_to_release fence below.
        if (__builtin_expect(c->msr_flags() != 0, false)) msr_close(c);
        multi_close_entry(*this, *c);
        if (TlsConn* tls = tls_engine(c)) {
            if (drain_tls_output && (tls->output_pending() || c->send_inflight())) {
                mark_active(c);
                return;
            }
        }
        // Release only at the quiescence fence: a worker may still hold a Task that resolves through
        // this ROB. Anything else is a use-after-free under pipelining. (The retryable wait paths,
        // with their mark_active leak guard, are below.)
        if (!pubsub_disconnect_ready(c)) {
            note_close_fence_wait(c);
            mark_active(c);
            return;
        }
        c->set_in_active(false);
        active_.erase(c);
        capacity_wait_forget(c);  // BUGS9
        idle_buffers_.forget(c->id());
        (void)self_->remove_client(c);
        // A quiescence wait must remain reachable: mark_active puts an otherwise idle
        // client back on the retry path. Only a quiesced, claim-free client may release
        // its slot and die; returning without that retry would retain the whole allocation.
        if (!c->safe_to_release() || !client_executor_quiesced(c) || !c->safe_to_release()) {
            note_close_fence_wait(c);
            mark_active(c);
            return;
        }
        if (c->rob().plain_hold().live()) std::abort();
        finish_close_fence_wait(c);
        client_work_fences_.erase(c);
        climon_untrack_client(c);
        command_client_disconnected(c);
        srv_->aof().forget_client(c->id());
        wb_group_detach(*c);
        self_->release_wb_slot(c->wb_slot());
        c->set_wb_slot(Client::kNoWbSlot);
        wb_.teardown(*c);
#ifdef TOMO_CONNRESET_TRACE
        connreset::note(*c, self_->id(), "fd_release", site);
#endif
        ::close(c->fd());
        // At this fence the socket is gone and all recv/send/poll references
        // have drained. Count live TLS connections here, independently of the
        // extra iteration retaining Client for late executor inbox messages.
        // reap_dead's idempotent release remains the cleanup fallback.
        release_tls(c);
        srv_->client_released();
        srv_->lb_forget_client(c->id());
        // NOT delete. An ex-side claimed post may still sit un-consumed in our inbound channels
        // naming this client. Every such entry was pushed BEFORE this point, and channels are FIFO
        // with their mask bits set -- so ONE full
        // collect_retire_work pass consumes all of them. Park the corpse for one loop iteration and
        // free it at the top of the one after; the drain lambda skips dead clients.
        c->mark_dead();
        dead_next_.push_back(c);
    }

    // IO-owned timestamps live in the existing lifetime-fence sidecar. Telemetry allocation
    // failure cannot waive a lifetime check or disable the independently bounded park.
    [[gnu::cold]] [[gnu::noinline]] void note_close_fence_wait(Client* client) {
        try {
            auto& fence = client_work_fences_[client];
            const uint64_t now = now_ns();
            if (!fence.close_started_ns) {
                fence.close_started_ns = now;
                srv_->note_close_fence_wait(self_->id());
            }
            srv_->note_close_fence_elapsed(self_->id(), (now - fence.close_started_ns) / 1000);
        } catch (const std::bad_alloc&) {}
    }
    [[gnu::cold]] [[gnu::noinline]] void finish_close_fence_wait(Client* client) {
        auto it = client_work_fences_.find(client);
        if (it != client_work_fences_.end() && it->second.close_started_ns)
            srv_->note_close_fence_elapsed(self_->id(),
                (now_ns() - it->second.close_started_ns) / 1000);
    }

    // Called only after the connection is ROB-quiescent and no longer dispatching. The
    // acquire on Done precedes this snapshot, so every executor that could still hold
    // this Client published its odd scope before we sample. Wait for EACH such scope
    // to end, without requiring all executors to be idle at the same instant.
    bool client_executor_quiesced(Client* client) const {
        try {
            auto [it, inserted] = client_work_fences_.try_emplace(client);
            ClientWorkFence& fence = it->second;
            const uint64_t dispatch = client->rob().dispatch_id();
            if (inserted || fence.dispatch != dispatch) {
                fence.dispatch = dispatch;
                for (uint32_t tid = 0; tid < srv_->nthreads(); tid++)
                    fence.epochs[tid] = srv_->client_work_epoch(tid);
            }
            bool ready = true;
            for (uint32_t tid = 0; tid < srv_->nthreads(); tid++) {
                // This IO's synchronous fused stack cannot run concurrently with teardown;
                // its pipeline/serve fences cover retained local handles.
                if (tid == self_->id() || !(fence.epochs[tid] & 1)) continue;
                if (srv_->client_work_epoch(tid) == fence.epochs[tid])
                    ready = false;
                else
                    fence.epochs[tid] = 0;
            }
            return ready;
        } catch (const std::bad_alloc&) {
            return false;  // Keep the Client and retry; allocation failure cannot waive lifetime.
        }
    }

    // Free everything that has been dead for a full iteration. Called once per loop pass, BEFORE
    // this pass's drains, so a corpse parked in pass N is freed in pass N+2's prologue -- after the
    // whole of pass N+1 (including its channel drains) ran with the corpse still readable.
    void reap_dead() {
        // Keep dead clients while a serving FIFO entry or kernel CQE can still name them.
        // The serving budget can extend a FIFO entry beyond the minimum two-prologue grace;
        // send CQEs pin msghdr/iovecs/borrowed payloads, and receives pin buffer/user_data.
        // These fences extend grace for exactly that lifetime. teardown() before deletion
        // idempotently returns borrowed records that the close path could not release.
        size_t keep = 0;
        for (Client* c : dead_ready_) {
            if (c->serve_pending() || c->send_inflight() || c->recv_armed()) {
                dead_ready_[keep++] = c;
                continue;
            }
            wb_.teardown(*c);
            release_tls(c);
            latency_tracking_forget_client(*c);
            delete c;
        }
        dead_ready_.resize(keep);
        dead_ready_.insert(dead_ready_.end(), dead_next_.begin(), dead_next_.end());
        dead_next_.clear();
    }

    void wb_note_reason(wb_rule::Reason reason) {
        // This IO thread is the row's only writer: a plain load and store, not a locked add.
        auto& counter = srv_->wb_byte_row(self_->id()).reasons[static_cast<unsigned>(reason)];
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    void wb_group_routes() {
        auto* row = wblat::local;
        if (!row) return;
        const auto version = row->threads[0].routes.value.load(std::memory_order_acquire);
        if (version == row->seen_routes) return;
        for (Client* c : self_->clients())
            if (!c->dead()) {
                wblat::remap(*c, self_->id(),
                [&](Slice key) { return srv_->router().shard_of(FlatStore::hash_key(key)); },
                [&](unsigned shard) { return srv_->worker_of_shard(shard); });
                if (c->wb_dormant()) row->news(*c, wblat::OtherNews);
            }
        row->seen_routes = version;
    }
    void wb_group_bind() {
        if (auto* row = srv_->wb_group_thread(self_->id())) {
            row->notify_context = this;
            row->notify = [](void* context, Client* c) {
                auto& loop = *static_cast<IoLoop*>(context);
                loop.enqueue_serve(c);
                loop.mark_active(c);
            };
        }
    }
    void wb_group_attach(Client& c) {
        if (auto* row = srv_->wb_group_thread(self_->id())) row->attach(c, ReadyMask::kSlots);
    }
    void wb_group_detach(Client& c) {
        if (auto* row = srv_->wb_group_thread(self_->id())) row->detach(c);
    }
    void wb_group_poll() {
        wb_group_routes();
        if (wblat::local) wblat::local->poll();
    }
    void wb_group_begin(Client& c) { if (wblat::local && !c.dead()) wblat::local->begin_visit(c); }
    void wb_group_end(Client& c) { if (wblat::local && !c.dead()) wblat::local->end_visit(c); }
    void wb_group_hold(Client& c) { wblat::local->hold(c); }
    wblat::SlowScope wb_slow_scope(bool heavy) {
        return wblat::SlowScope(heavy && wb_group_policy() ? srv_->wb_group_thread(self_->id()) : nullptr, heavy, [&] {
            for (unsigned i = 0; i < srv_->nthreads(); ++i)
                if (i != self_->id()) srv_->thread(i).wake_if_parked(ring_, self_->sig());
            ring_.submit_and_reap();
        });
    }
    bool wb_group_policy() const { return wb_config_.policy == 2; }
    void cache_writeback_config() {
        wb_config_ = {static_cast<uint8_t>(srv_->cfg().wb_policy),
                      static_cast<uint8_t>(srv_->cfg().wb_small_pipe),
                      srv_->cfg().wb_complete_wait_us};
    }

    Server* srv_ = nullptr;
    // IO-private snapshot of executor scopes for a non-dispatching, ROB-quiescent client.
    // Acquired completion precedes epoch capture. Odd captured scopes must end before
    // migration/free; dispatch identifies when to recapture. Holds no executor ownership.
    struct ClientWorkFence {
        uint64_t dispatch = UINT64_MAX;
        uint64_t close_started_ns = 0;
        uint64_t epochs[kMaxThreads] = {};
    };
    ThreadCtx* self_ = nullptr;
    static constexpr uint32_t kFlushBackstopEvery = 64;
    // IO-owned writeback FIFO. Each composite pass visits its captured entries once;
    // deferred entries retain serve_pending as a lifetime/deduplication pin.
    std::deque<Client*> pending_serve_;
    std::deque<BorrowRelease> pending_releases_;
    std::deque<Client*> pending_handoffs_;
    std::vector<ClientMigration> client_migrations_;  // source-owned until old-ring fence completes
    uint64_t client_transfer_failures_ = 0;
#if TOMO_SPLIT_BUILD
    Client* flip_client_ = nullptr;  // coordinator's sole unfinished FLIP ROB slot
    uint64_t flip_op_id_ = 0;
    uint64_t flip_epoch_local_ = 0;
    uint64_t flip_prepare_epoch_ = 0;
    uint64_t flip_pubsub_rehome_epoch_ = 0;
#else
    // splitout: FLIP-only IoLoop members are compiled out of the default build; inert padding of
    // the same size keeps every other member's offset (I-2 compares IoLoop offsets too).
    alignas(8) unsigned char flip_command_storage_[40];
#endif
    // Allocates only for an unsatisfied WAIT or positive DEBUG SLEEP; never on ordinary commands.
    std::vector<DeferredTimer> deferred_timers_;
    ScatterArenaPool scatter_pool_;  // touched only by this connection-owning IO thread
    uint32_t flush_tick_ = 0;
    bool backstop_pass_ = false;
    bool receive_work_pending_ = false;  // existing padding before wb_config_
    wb_rule::Settings wb_config_;  // fixed for this IO lifetime
    wb_rule::PassClock wb_clock_;  // existing pass-clock cut; no per-connection clock reads
    static constexpr uint32_t kClientCronMinVisits = 5;
    uint64_t client_cron_beat_ms_ = 0;
    uint64_t lb_client_signal_beat_ms_ = 0;
    uint64_t lb_pause_id_ =
        0;  // IO-private pass-start snapshot: 0=open, UINT64_MAX=all, else selected id
    uint64_t save_cron_beat_ms_ = 0;
    size_t client_cron_cursor_ = 0;
    uint64_t cached_now_ms_ = 0;
    uint32_t cached_now_s_ = 0;
    bool client_cron_was_armed_ = false;
    bool client_lb_signal_armed_ = false;
    bool lb_controller_armed_ = false;
    bool lb_client_wake_pending_ = false;
    bool age_signals_armed_ = false;
    bool save_cron_writer_ = false;  // elected owner, independent of live save/shutdown policy
    static constexpr FlipStage kNoFlipSnapshot = static_cast<FlipStage>(UINT8_MAX);
    FlipStage flip_stage_snapshot_ = kNoFlipSnapshot;
    // FLIP connection-set pin. Set at this IO's IoDrain acknowledgement (or at an
    // IO tenure activated inside a live FLIP); close_client then stops BEFORE the connection
    // leaves ThreadCtx::clients until the FLIP retires. Counts stay equal to the plan's quotas,
    // planned Client* stay allocated, and no close reads Placement while roles are stored. A
    // converting IO releases it once its ClientPrepare is decided. Uses padding without shifting hot members.
#if TOMO_SPLIT_BUILD
    bool flip_close_pin_ = false;
#else
    unsigned char flip_close_pin_storage_;
#endif
    uint32_t age_sample_rate_cached_ = 0;
    uint32_t lb_wake_cursor_ = UINT32_MAX;
    // Planned connections this source dropped (closing at ClientPrepare) in flip_prepare_epoch_.
    // Owner-private; occupies padding before lb_client_observations_.
#if TOMO_SPLIT_BUILD
    uint32_t flip_dropped_local_ = 0;
#else
    uint32_t flip_dropped_local_storage_;
#endif
    std::vector<LbClientObservation> lb_client_observations_;
    struct RobHeadAge {
        uint64_t head_id = 0;
        uint64_t head_since_us = 0;
        uint64_t seen_generation = 0;
    };
    // Empty and allocation-free while controller age sampling is disarmed.
    std::unordered_map<Client*, RobHeadAge> rob_head_ages_;
    uint64_t rob_age_generation_ = 0;
    bool touched_[kMaxThreads] = {};           // dedupe flags for the current parse pass
    uint32_t touched_list_[kMaxThreads] = {};  // the workers actually fed, dense
    uint32_t ntouched_ = 0;
    // Per-owner task demand for plain AND atomic scatter dispatch. INVARIANT: every entry is zero
    // on entry to and on exit from either arm (atomic also restores its temporary fill cursors),
    // so neither arm zeroes the whole array and
    // never walks it. Cost becomes proportional to the shards this op actually touches instead
    // of to the configured thread count.
    uint32_t dispatch_needed_[kMaxThreads] = {};
    std::vector<Client*> dead_next_;   // corpses parked this iteration
    std::vector<Client*> dead_ready_;  // corpses freed at the next prologue
    int listen_fd_ = -1;
    int tls_listen_fd_ = -1;
    int unix_listen_fd_ = -1;
    uint16_t configured_port_ = 0;
    uint64_t accept_generation_ = 0;
    uint64_t accept_cancel_generation_ = 0;
    bool initialized_ = false;
    bool active_role_ = false;
    bool prepared_role_ = false;
    bool aof_bound_ = false;
    Ring ring_;
    // The second engine's state. `epoll_` is boot-latched and read only by run() (to pick the
    // instantiation) and by the two cold non-templated members that cannot carry it in their type
    // (close_client, and adopt_client's failure path). The set itself is never created in uring
    // mode -- its fd stays -1 and nothing else in it is touched.
    bool epoll_ = false;
    EpollSet ep_;
    std::vector<Client*> epoll_closes_;  // teardowns deferred out of the active-set walk
    WbEngine wb_;
    bool accept_pending_ = false;
    bool tls_accept_pending_ = false;
    bool unix_accept_pending_ = false;
    bool accept_armed_ = false;
    bool tls_accept_armed_ = false;
    bool unix_accept_armed_ = false;
    bool accept_quiescing_ = false;
    bool accept_cancel_submitted_ = false;
    bool tls_accept_cancel_submitted_ = false;
    uint64_t unix_rr_ = 0;
    uint64_t random_state_ = 0x9e3779b97f4a7c15ULL;
    uint64_t aof_gate_target_ = 0;

    // Owner-private active clients, borrowed until deferred reclamation; membership is guarded
    // by Client::in_active. Dispatch and retirement add work without scanning idle clients.
    // Walk by index: close/retry paths can append and reallocate the vector, invalidating
    // iterators. Erase swaps the last client into the gap, so callers must recheck the occupant.
    // This container publishes nothing across threads. Allocation failure is not handled here.
    struct PtrSet {
        std::vector<Client*> v;
        void insert(Client* c) { v.push_back(c); }
        size_t size() const { return v.size(); }
        Client* at(size_t i) { return v[i]; }
        // Swap-with-back rather than vector::erase: order in the active set carries no meaning, and
        // erase() shifts every element after the removed one.
        void erase_at(size_t i) {
            v[i] = v.back();
            v.pop_back();
        }
        void erase(Client* c) {
            for (size_t i = 0; i < v.size(); i++)
                if (v[i] == c) {
                    v[i] = v.back();
                    v.pop_back();
                    return;
                }
        }
    } active_;
    std::vector<MultiExecState*> multi_deferred_;
    std::deque<MultiExecState*> pending_multi_cleanups_;
    // Cold live-config cache; keep this tail placement to preserve hot member offsets.
    uint64_t notify_config_version_ = UINT64_MAX;
    bool notify_armed_ = false;
    bool notify_config_armed_ = false;  // keyspace-notification half of notify_armed_
    bool save_config_armed_ = false;
    bool strict_order_ = false;  // existing padding before proto_max_bulk_len_
    uint64_t proto_max_bulk_len_ = 512ull * 1024 * 1024;
    // Boot-latched read-local enable for the fused parser (all frames), plus the slow-log arm
    // for connection-local commands. Cold-tail placement preserves earlier member offsets.
    uint64_t read_local_plan_constructions_ = 0;  // owner-local debug witness, no off-path writes
    bool read_local_bookkeeping_ = false;  // boot-latched; runtime timing never disables ordering
    bool slowlog_armed_ = false;
    SlowlogArm slowlog_arm_{};
    // Notification publications are sequenced through one coordinator IO. Cold-tail
    // placement keeps earlier IoLoop member offsets fixed.
    std::deque<std::shared_ptr<PubSubNotificationChain>> pubsub_notification_chains_;
    // Retired connection-fence telemetry slots preserve all following member offsets.
    [[maybe_unused]] const Client* reserved_order_client_ = nullptr;
    [[maybe_unused]] uint64_t reserved_order_id_ = 0;
    // Allocated only when tls-port is non-zero. Slots are released at the same deferred-free fence
    // as Client because in-flight recv/send CQEs point into the BIO pair owned by TlsConn.
    const TlsContext* tls_context_ = nullptr;
    std::vector<std::unique_ptr<TlsConn>> tls_slots_;
    std::vector<uint32_t> tls_free_slots_;
#include "../cmd/climon.inc"
    // Source-IO forwarding receipt, erased by client_routing_cleanup_pass only after
    // destination installation is acknowledged and srv_->pubsub_inflight() is zero, so
    // stale MONITOR/tracking events addressed to this source can still be forwarded.
    // Contains feature flags, never a Client pointer; stale events resolve the live owner.
    // The routing mailbox/ownership commit supplies ordering, not atomics in this record.
    struct ClientForwardRoute {
        bool installed = false;
        bool monitor = false;
        bool tracking = false;
    };

    // Heap-allocated, non-copyable, non-movable catalog payload. A raw pointer owns it from
    // source-IO preparation through ClientMigration::routing -> ClientTransfer::routing
    // until destination-IO installation or discard.
    // Owns extracted map nodes and unposted rebind/installation events; posted events must
    // be removed/nullified so destruction frees only untransferred objects. Client IDs are
    // values. Ownership publication and transfer-queue ordering bracket the install;
    // preparation may fail while rollback still owns the source catalogs.
    struct ClientRoutingMigration {
        using PubSubNode = std::unordered_map<uint64_t, PubSubLocalConn>::node_type;
        using ClimonNode = std::unordered_map<uint64_t, ClimonConn>::node_type;
        using ForwardNode = std::unordered_map<uint64_t, ClientForwardRoute>::node_type;

        PubSubNode pubsub;
        ClimonNode climon;
        ForwardNode forward;
        std::vector<std::string> tracking_keys;
        // Allocated during reversible preparation, but counted and posted only after commit.
        std::vector<PubSubEvent*> rebind_events;
        PubSubEvent* installed_event = nullptr;
        uint64_t client_id = 0;
        uint32_t source = 0;
        uint32_t destination = 0;
        bool monitor = false;
        bool tracking = false;

        ~ClientRoutingMigration() {
            for (PubSubEvent* event : rebind_events) delete event;
            delete installed_event;
        }
    };
    std::unordered_map<uint64_t, ClientForwardRoute> routing_forward_;
    // Borrowed boot-selected fused executor; keep this cold-tail placement for member offsets.
    FusedExLoop* fused_executor_ = nullptr;
    // Cold safety views into run-loop locals. Streams may retain the IFID view across its one
    // bounded residual rotation; teardown and migration defer while either context owns a Client.
    // Cold teardown/migration state; leave all established hot member offsets intact.
    mutable std::unordered_map<Client*, ClientWorkFence> client_work_fences_;

public:
    // R7 bodies are isolated from the FIFO translation units.
    class r7_ReadLocalDemotionPlan;
    // clang-format off
// BEGIN R7 GENERATED ENVELOPES
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
        void  r7_run_loop();
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
        uint32_t  r7_sweep();
    template <bool HasTls, bool kEp, bool Fused>
        __attribute__((noinline)) uint32_t r7_visit_active_rotating();
    template <bool HasTls, bool kEp, bool Fused = false, bool HasUnix = false,
                  bool SweepPass = false>
        uint32_t  r7_flush_ready();
    template <bool kEp, bool Fused = false>
        void  r7_admit_fd(int fd, UrKind kind);
    template <bool kEp, bool Fused = false>
        __attribute__((always_inline)) void  r7_admit_retained_fd(
            int fd, UrKind kind, const NapiIncoming* retained = nullptr);
    template <bool kEp, bool Fused = false>
        void  r7_adopt_client(Client* c, bool unix_socket,
                                                            bool tls_socket = false);
    template <bool kEp, bool Fused = false>
        void  r7_arm_tls_recv(Client* c);
    template <bool kEp, bool Fused = false>
        bool  r7_drive_tls(Client* c);
    template <bool kEp, bool Fused = false>
        uint32_t  r7_epoll_accept(UrKind kind);
    template <bool HasUnix, bool HasTls, bool Fused = false>
        uint32_t  r7_epoll_pass(int timeout_ms);
    template <bool kEp, bool Fused = false>
        void  r7_on_accept(io_uring_cqe* cqe, UrKind kind);
    template <bool HasTls, bool kEp, bool Fused = false>
        void  r7_on_cqe(io_uring_cqe* cqe);
    template <bool HasTls, bool kEp, bool Fused = false>
        void  r7_on_recv(Client* c, int res);
    template <bool Fused = false>
        void  r7_on_recv_multishot(io_uring_cqe* cqe);
    template <bool kEp, bool Fused = false>
        void  r7_on_tls_recv(Client* c, int res);
    template <bool kEp, bool Fused = false>
        void  r7_on_tls_socket_poll(Client* c, int res,
                                                                        TlsOp wanted);
    template <bool NoBorrow, uint32_t BatchOps = 0, bool Strict = false>
        DispatchResult  r7_parse_and_dispatch(Client* c);
    bool  r7_fused_demote_local_read_batch(
            Client* client, const uint64_t* probed, const ReadLocalFallbackReason* fallbacks,
            uint32_t probed_count, uint32_t& demoted);
// END R7 GENERATED ENVELOPES
    // clang-format on
    void run_fused_reordered();

    // Listener lifecycle: accepted-fd retention, borrowed listeners and CONFIG port/bind rebinds
    // (both builds); definitions stay out of hot translation units (fliplisten.cc).
    void fliplisten_shutdown();
    void fliplisten_release_files();
    void fliplisten_retain(int fd, UrKind kind);
    void fliplisten_stale(io_uring_cqe*, UrKind);
    void fliplisten_cqe(io_uring_cqe*);
    uint32_t fliplisten_epoll(uint64_t);
    bool script_busy_listener_epoll(uint64_t);
    bool script_busy_listener_cqe(io_uring_cqe*);
    void fliplisten_quiesce();
    void fliplisten_install();
    void fliplisten_retry_accept(UrKind);
#if TOMO_SPLIT_BUILD
    // FLIP-stage listener hand-off (tomokv-split only).
    bool fliplisten_quiet() const;
    bool fliplisten_plan();
    bool fliplisten_prepare();
    bool fliplisten_prepare_activation();
    void fliplisten_cancel_activation();
    void fliplisten_commit();
    bool fliplisten_finish(bool rollback);
    void fliplisten_resume();
#endif

    // Cold config cache at the tail: established IO members retain their offsets.
    uint64_t client_query_buffer_limit_ = 1024ull * 1024 * 1024;
    IdleBuffers idle_buffers_;
    // Cold deferred-serve queue. serve_pending supplies both its lifetime pin and its
    // deduplication state, shared with ordinary command/send paths.
#if TOMO_SPLIT_BUILD
    std::vector<Client*> flip_held_output_;
    std::vector<Client*> flip_stayers_;
    std::vector<BorrowRelease> flip_borrow_releases_;
    uint64_t flip_stay_epoch_ = UINT64_MAX;
    bool flip_borrow_held_ = false;
    uint64_t flip_skip_epoch_ = UINT64_MAX;
    uint32_t flip_skipped_local_ = 0;
#else
    alignas(8) unsigned char flip_hold_storage_[100];
#endif
    // Accept-only state appended so existing request-path offsets stay fixed.
    uint32_t accept_scan_ = 0;
    uint16_t accept_balance_ = 0;
    // Multishot receive (recv_multishot.inc), appended so existing offsets stay fixed.
    // msr_on_ is boot-latched on the issuer: the engine is io_uring, the probe passed and this
    // ring registered its provided buffers. msr_held_ counts buffers parked by its connections.
    bool msr_on_ = false;
    uint32_t msr_held_ = 0;
    RecvMultishotCounters* msr_stats_ = nullptr;
    RecvBufferRing msr_ring_;
#include "capacity_wait.inc"
};
// Emit strict parsers only in strict_order.cc. Their code must not compete
// with the default parsers for main/genthread/reorder inline budgets.
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 0, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 0, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<true, 32, true>(Client*);
// Emit capped walks outside the ordinary IO compilation units. The split
// emission links with main.cc; serverless units only need the fused emission.
extern template uint32_t IoLoop::visit_active_rotating<false, false, false>();
extern template uint32_t IoLoop::visit_active_rotating<true, false, false>();
extern template uint32_t IoLoop::visit_active_rotating<false, false, true>();
extern template uint32_t IoLoop::visit_active_rotating<true, false, true>();
// The restricted Lua pass has its own template emission site. Keeping its
// transport/serve instantiations out of main and genthread prevents this cold
// call graph from competing with ordinary dispatch for their inline budgets.
// Deletion-control fixtures rename this member and must instantiate that copy.
#ifndef SCRIPTBUSY_CONTROL_HEADER
extern template void IoLoop::script_busy_connections<false>(Op*, bool, uint64_t);
extern template void IoLoop::script_busy_connections<true>(Op*, bool, uint64_t);
#endif

}  // namespace tomo
