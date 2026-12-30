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
#include "../base/test_point.h"
#include "../net/query_limit_stats.h"
#include "../net/idle_buffers.h"
#include <array>
#include <deque>
#include <list>
#include <map>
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
#include <span>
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
#include "walk.h"
#include "broad_order.h"
#include "../net/epoll.h"
#include "../net/napi.h"
#include "../net/wb.h"
#include "../net/tls.h"
#include "../cmd/command.h"
#include "../cmd/pinned_read.h"
#include "../cmd/scripting.h"
#include "../cmd/debug_sleep.h"
#include "../cmd/slowlog.h"
#include "../cmd/blocking.h"
#include "../cmd/auth.h"
#include "../cmd/acl.h"
#include "../cmd/multi.h"
#include "../cmd/notify.h"
#include "../cmd/prefix_table.h"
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
// The worker vector stores these side by side. Keep each worker's first and last lines private.
class alignas(ThreadCtx) /* TOMO_TOOL_BIND IoLoop */ IoLoop {
    friend struct ListenerState;
    friend bool cfgfix_rebind(Server&, uint32_t, uint16_t, const std::string&, std::string&, int,
                              std::optional<AppendFsyncPolicy>, bool cut);
    friend bool listener_reserve(Server&, std::string&);
    friend struct CoreConcurrencyTest;
    friend struct LbPlannerTest;
    friend struct Server::PullHost;
    friend struct ScriptBusyTest;
    friend struct Adapt1Test;
#ifdef TOMO_CORE_CONCURRENCY_TEST
    inline static void (*test_after_lb_observe_)(IoLoop&) = nullptr;
    // Fixture observes successful ordinary-owner dispatch, after publication and before retirement.
    // No observer storage, branch or call exists in release builds.
    inline static void (*test_owner_publication_)(const Task&) = nullptr;
    inline static void (*test_strict_before_inline_)(Op&) = nullptr;
    inline static void (*test_strict_after_cut_)() = nullptr;
    inline static void (*test_after_stage_sample_)(uint32_t, BoundaryStage) = nullptr;
    inline static bool test_live_epoch_ack_test_ = false;
#endif
    friend struct wb_rule::Phase2;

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
    // borrowed objects alive through teardown; listeners remain inactive until activate().
    // Returns false on ring, wake registration, epoll, or activation failure; partial resources
    // remain attached for teardown. Runs on self_'s worker thread. activate() release-
    // publishes ring_/wb_ through ThreadCtx::set_ring/set_wb_engine.
    // Each IO has its own SO_REUSEPORT listener so kernel hashing distributes connections.
    // Boot must exclude another server process on the port: reuseport also permits that process
    // to receive connections, so successful bind alone cannot establish exclusive server ownership.
    bool init(Server* srv, ThreadCtx* self, const char* addr, uint16_t port,
              int unix_listen_fd = -1, const TlsContext* tls_context = nullptr) {
        srv_ = srv;
        self_ = self;
#ifdef TOMO_MDBQSBR_TEST
        strict_order_ = srv_->cfg().strict_order != 0;
#endif
        script_busy_global_ = srv_->script_busy_global_word();
        (void)addr;
        configured_port_ = port;
        tls_context_ = tls_context;
        unix_listen_fd_ = unix_listen_fd;
        epoll_ = srv_->cfg().net_io == NetIoEngine::Epoll;
        // Leave a retry slot for each listener even if the next allocation fails.
        try {
            deferred_timers_.reserve(kListenerKinds);
        } catch (const std::bad_alloc&) {
            return false;
        }
        lb_controller_armed_ = srv_->lb_controller_enabled();
        const auto entries = g_boot_rings.io_entries;
        if (!ring_.init(entries ? entries
                                : worker_ring_entries(srv_->nthreads(), srv_->maxclients())))
            return false;
        ring_.bind_entry_counters(self_->id(), false);
        auto& budget = pass_request_states[self_->id()];
        budget = std::make_unique<PassRequests>();
        budget->allowance = task_pass_allowance(srv_->nthreads());
        budget->bound = under_way_allowance(srv_->nthreads(), own_cache_bytes());
        const auto& place = srv_->placement();
        uint32_t near = 0;
        for (uint32_t tid = 0; tid < srv_->nthreads(); ++tid)
            near += place.domain_of_thread(tid) == place.domain_of_thread(self_->id());
        budget->price = handover_price(srv_->nthreads(), near);
        budget->arena_bytes =
            uint64_t(srv_->nthreads()) *
            std::max<uint32_t>(kMaskedQueueCacheLine,
                               sizeof(Task) * task_lane_slots(srv_->nthreads(), srv_->nshards()));
        pass_requests_local = budget.get();
        msr_init();  // multishot receive: provided-buffer ring, registered on this issuer
        if (!srv_->databases().watch_wake(self_->id(), ring_)) return false;
        if (epoll_ && !init_epoll()) return false;
        napi_init_io(self_->id(), self_->cpu());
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
                if (op.has_prebuilt_set()) {
                    l4prebuild_discard_set(op);
                } else if (op.has_scatter_state()) {
                    loop->climon_flush_completed(client, op);
                    notifications = notify_take_shown(*loop->srv_, client, op);
                    latency_xshard_retire(
                        *loop->srv_, *loop->self_, loop->ring_, client, op, loop->scatter_pool_,
                        loop->self_->id(), loop,
                        [](void* release_ctx, int32_t shard, const char* ptr) {
                            static_cast<IoLoop*>(release_ctx)->wb_.release(shard, ptr);
                        },
                        [](void* release_ctx) {
                            static_cast<IoLoop*>(release_ctx)->wb_.note_zc_suppressed_tls();
                        });
                } else if (op.has_blocking_state()) {
                    notifications = notify_take_shown(*loop->srv_, client, op);
                    latency_blocking_retire(*loop->srv_, client, op, *loop->self_);
                } else if (op.has_multi_state()) {
                    auto wb_slow = loop->wb_slow_scope(true);
                    notifications = notify_take_shown(*loop->srv_, client, op);
                    loop->tracking_finish_multi(
                        client, *static_cast<MultiExecState*>(op.multi_state()), notifications);
                    loop->climon_flush_completed(client, op);
                    latency_multi_retire(*loop, client, op);
                } else if (__builtin_expect(op.has_notify_state(), false)) {
                    notifications = notify_take_shown(*loop->srv_, client, op);
                }
                if (__builtin_expect(notifications != nullptr, false))
                    notify_retire_batch_entry(*loop, notifications, client.id(), &client);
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
                auto* loop = static_cast<IoLoop*>(ctx);
                if (client.output_failed()) {
                    if (client.output_account().refused.load(std::memory_order_acquire) &&
                        loop->client_obuf_check(&client, true))
                        return true;
                    // QUIT and KILL can mark closing while still awaiting a final reply.
                    // No further output can make progress, even on a half-open socket.
                    if (client.closing() && !client.dead()) {
                        if (loop->epoll_) {
                            client.set_recv_armed(false);
                            client.set_send_inflight(false);
                        }
                        ::shutdown(client.fd(), SHUT_RDWR);
                    }
                    loop->note_reply_memory_close(client);
                    loop->force_close_client(&client);
                    return true;
                }
                return loop->client_obuf_check(&client, true);
            },
            &cached_now_s_, &self_->sig());
        wb_.bind_send_turn(
            [](void* ctx, Client& client) { static_cast<IoLoop*>(ctx)->enqueue_serve(&client); });
        wb_.bind_limit_refresh([](void* ctx, Client& client) {
            static_cast<IoLoop*>(ctx)->refresh_output_limit(client);
        });
        wb_.bind_plain_hold([](void* ctx, Client& client) {
            auto* loop = static_cast<IoLoop*>(ctx);
            auto& rob = client.rob();
#if TOMO_STRICT_BUILD
            if (rob.plain_hold().live())
#endif
                loop->scatter_pool_.plain_hold_retire(
                    *loop->srv_, rob.plain_hold(), rob.flush_id(),
                    rob.quiesced() || loop->read_points_passed(client), loop->self_->id());
#if TOMO_STRICT_BUILD
            order::wake_retired(loop->srv_->strict_iop(), client, loop->self_->id());
#endif
        });
        wb_.set_cold_send_classification(
            false);  // replies are submitted at the ordinary IO boundary
        initialized_ = true;
        return true;
    }

    ~IoLoop() {
        if (self_) pubsub_shutdown_events();
        listener_shutdown();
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
            const int code = EINVAL;
            ::close(fd);
            errno = code;
            return -1;
        }
        if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
            const int code = errno;
            ::close(fd);
            errno = code;
            return -1;
        }
        if ((incoming_cpu < 0 ? ::listen(fd, static_cast<int>(backlog))
                              : napi_listen(fd, static_cast<int>(backlog), incoming_cpu)) != 0) {
            const int code = errno;
            ::close(fd);
            errno = code;
            return -1;
        }
        return fd;
    }

    void close_listener(int fd) {
        if (srv_ && srv_->cfg().pin_threads)
            napi_close_listener(fd);
        else
            ::close(fd);
    }

    Ring& ring() { return ring_; }

    // Boot-only listener transfer. Persistence loading and IoLoop allocation/init can therefore
    // complete before the AF_UNIX pathname starts accepting. The caller retains fd ownership on
    // failure and releases it only after this method succeeds.
    bool attach_listener(int fd) {
        if (fd < 0 || !initialized_ || unix_listen_fd_ >= 0) return false;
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
        if (!prepare_activation()) return false;
        accept_quiescing_ = false;
        accept_cancel_submitted_ = tls_accept_cancel_submitted_ = false;
        self_->set_ring(&ring_);
        self_->set_wb_engine(&wb_);
        return true;
    }

    bool prepare_activation() {
        if (!initialized_) return false;
        auto fail = [&]() {
            const int code = errno;
            if (listen_fd_ >= 0) {
                close_listener(listen_fd_);
                listen_fd_ = -1;
            }
            if (tls_listen_fd_ >= 0) {
                close_listener(tls_listen_fd_);
                tls_listen_fd_ = -1;
            }
            errno = code;
            return false;
        };
        accept_generation_++;
        tls_accept_generation_++;
        if (configured_port_ && listen_fd_ < 0) {
            listen_fd_ = make_reuseport_listener(srv_->cfg().bind_addr, configured_port_,
                                                 srv_->cfg().tcp_backlog, false,
                                                 srv_->cfg().pin_threads ? self_->cpu() : -1);
            if (listen_fd_ < 0) return fail();
        }
        if (tls_context_ && tls_listen_fd_ < 0) {
            tls_listen_fd_ = make_reuseport_listener(srv_->cfg().bind_addr, srv_->cfg().tls_port,
                                                     srv_->cfg().tcp_backlog, true,
                                                     srv_->cfg().pin_threads ? self_->cpu() : -1);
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
        return true;
    }

    bool client_transfer_ready(Client* client, uint32_t destination, std::string& error) const {
        if (!client || destination >= srv_->nthreads() || destination == self_->id()) {
            error = "invalid client transfer owner";
            return false;
        }
        if (client->ifid_thread() != self_->id() || client->dead() || client->closing()) {
            error = "connection is not live on the source IO thread";
            return false;
        }
        if (const auto* pass = pass_requests_local) {
            const auto it = pass->paused.find(client);
            if (pass->queued(client) || (it != pass->paused.end() &&
                                         (it->second.client_id != client->id() ||
                                          it->second.dispatch != client->rob().dispatch_id() ||
                                          it->second.end <= it->second.dispatch ||
                                          it->second.bytes > client->rlen() - client->rpos()))) {
                error = "connection has an unsettled input reservation";
                return false;
            }
        }
#if TOMO_STRICT_BUILD
        if (client->strict_order_parked() ||
            client->strict_sleepers(0).load(std::memory_order_acquire) ||
            client->strict_sleepers(1).load(std::memory_order_acquire)) {
            error = "connection has an outstanding order registration";
            return false;
        }
#endif
        if (client->rob().plain_hold().live() || client->capacity_wait() ||
            (client->events_ahead() && client->events_ahead()->held) || client->output_failed() ||
            client->receive_failed()) {
            error = "connection has a registration, capacity wait or transport failure";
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
        const auto protocol_idle = [&] { return client->migration_protocol_idle(); };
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
            routing_arrived_.reserve(routing_arrived_.size() + incoming);
            if (auto* pass = pass_requests_local)
                pass->paused.reserve(pass->paused.size() + incoming);
        } catch (const std::bad_alloc&) {
            return false;
        }
        return self_->reserve_wb_slots(incoming) && command_client_migration_reserve(incoming);
    }

    bool request_client_transfer(Client* client, uint32_t destination, std::string& error) {
        return epoll_ ? request_client_transfer_impl<true>(client, destination, error)
                      : request_client_transfer_impl<false>(client, destination, error);
    }

    bool client_transfers_idle() const { return client_migrations_.empty(); }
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
            return ep_.add(fd, EPOLLIN, accept_tag(kind));
        };
        if (!add_listener(listen_fd_, UrKind::Accept)) return false;
        if (!add_listener(tls_listen_fd_, UrKind::TlsAccept)) return false;
        if (!add_listener(unix_listen_fd_, UrKind::UnixAccept)) return false;
        return true;
    }

    void bind_fused_executor(FusedExLoop* executor) { fused_executor_ = executor; }

    // Even with empty inboxes and no new CQEs, IO may owe a buffered
    // parse, reply or ring entry. New socket input of an epoll worker takes a poll to
    // see: long work goes on for as long as the last passes took, then the worker looks.
    bool r7_held_io_busy() const {
        return receive_work_pending_ || turn_ready() || !pending_serve_.empty() ||
               ring_.buffered_completion_ready() || ring_.sq_ready();
    }
    // Somebody stands in line and can have a turn. With no room nobody can: then an answer wakes this
    // worker, or the time from which on it is a standstill (idle_deadline_ns).
    bool turn_ready() const {
        return turns_.size() && (!pass_requests_local || pass_requests_local->room());
    }

    void fused_executor_completion(Client* client) {
        if (!client || client->dead()) return;
        // A completion notice also drives blocked/scatter continuations. WB's
        // prefix filter must never suppress that scheduling edge.
        completed(client);
        if (wblat::local && !wblat::local->news(*client, wblat::CompletionNews)) return;
        enqueue_serve(client);
    }

    void run_fused();

private:
    friend struct NetcmdRegression;
    enum class DispatchResult : uint8_t {
        Progress,
        NeedInput,
        Held,   // CLIENT PAUSE or a full queue holds the next frame, and the end of that lets the
                // connection go on (held_at_gate, climon_release_held)
        Waits,  // the next frame waits for older commands of its own connection; each of them
                // announces its end, so the connection need not be looked at until then
        WaitsInWalk,  // the same, but the last thing it waits for rings the worker only, not the
                      // connection: the worker may sleep, the connection stays in the walk
        Error,
        Closed,
    };

    // Its own events come back to it, as its older commands do. At a gate for all it keeps its turn.
    // False: there is no memory for a place, so it stays in the walk.
    bool held_at_gate(Client* c) {
        return (c->events_ahead() && c->events_ahead()->held) || turns_.hold(c);
    }

    // The pass took no frame, and looking again changes nothing before something arrives.
    static bool parse_waits(DispatchResult r) {
        return r >= DispatchResult::NeedInput && r <= DispatchResult::WaitsInWalk;
    }
    static bool waits_for_older(DispatchResult r) {
        return r == DispatchResult::Waits || r == DispatchResult::WaitsInWalk;
    }

    // Cold owner-managed re-entry state; IoLoop has no locked layout. These vectors
    // retain readiness/EOF events without running control or teardown in a Lua hook.
    uint64_t script_busy_generation_ = 0;
    std::unordered_map<Client*, uint64_t> script_busy_first_;
    bool script_busy_active_ = false;
    // The Server's process-wide busy word (a static zero until init binds it, so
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
        bool rolling_back = false, shutdown_sent = false, retry_sent = false;
        uint64_t cancel_token = 0;
        uint64_t retry_ns = 0, allowance_ns = 0;
        bool destination_registered = false;
        int source_backup_fd = -1;
        void* catalog = nullptr;
        void* routing = nullptr;
    };

    friend bool multi_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
#if TOMO_STRICT_BUILD
    friend bool strict_read_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
    TOMO_STRICT_LEAN_FRIENDS
#endif
    template <bool IofusedPrivateQueue>
    friend bool multi_dispatch_entry_impl(IoLoop&, Client&, Op&, uint32_t);
    friend bool auth_dispatch_entry(IoLoop&, Client&, Op&, uint32_t);
    friend bool acl_dispatch_entry(IoLoop&, Client&, Op&, uint32_t, uint8_t);
    friend bool acl_finish_dispatch_denial(IoLoop&, Client&, Op&, uint32_t, AclDeniedReason,
                                           uint32_t);
    friend void acl_command_entry(IoLoop&, Client&, Op&);
    friend void acl_command_run(IoLoop&, Client&, Op&);
    friend void acl_broadcast_user_change(IoLoop&, uint32_t, const AclPerm*, bool);
    friend void multi_retire_entry(IoLoop&, Client&, Op&);
    friend bool multi_exec_io_commands(IoLoop&, MultiExecState&);
    friend uint32_t multi_owner_pass_entry(IoLoop&);
    friend uint32_t xshard_flush_snapshot_progress(Server&, ThreadCtx&);
    template <bool IofusedPrivateQueue>
    friend uint32_t multi_owner_pass_entry_impl(IoLoop&);
    friend uint32_t multi_owner_reap_entry(IoLoop&);
    friend void multi_release_cut(IoLoop&, SnapshotCut&);
    friend void multi_release_idle_reads(IoLoop&);
    friend void multi_barrier_pass(IoLoop&);
    friend void multi_close_entry(IoLoop&, Client&);
    friend void multi_shutdown_entry(IoLoop&);
    friend void notify_retire_batch_entry(IoLoop&, NotifyBatch*, uint64_t, Client*);
    friend class NotifyTurn;
#include "pubsub.inc"

    // Run an IO tenure on self_'s physical worker until stop or a role change. HasUnix/HasTls
    // select listener support; kEp selects socket readiness; Fused permits local owner work;
    // Requires initialized transport and the matching fused executor when that path is enabled.
    // Owns client queues during the tenure. Publish read-local epochs before foreign probes and
    // park the publication before waiting; arm_blocked plus inbound rechecks prevents lost wakes.
    // Queue/SQE pressure is retried on later passes. A sleep ends with a message, a completion or a
    // time of idle_deadline_ns; there is no other timer. Exit parks read-local
    // state and drains deferred closes, while the shutdown guards own final issuer/join teardown.
    /* TOMO_TOOL_FUNCTION run_loop */
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND run_loop */ run_loop() {
        static_assert(Fused);
#if TOMO_STRICT_BUILD
        order::ExecutionScope ord_loop_scope(self_->id(), nullptr);
#endif
        struct BusyBinding {
            BusyBinding(IoLoop* loop) {
                script_bind_busy_pass(loop,
                                      [](void* raw, Op* op, bool function, uint64_t generation) {
                                          static_cast<IoLoop*>(raw)->script_busy_connections<kEp>(
                                              op, function, generation);
                                      });
            }
            ~BusyBinding() { script_bind_busy_pass(nullptr, nullptr); }
        } busy_binding(this);
        // Phase 1: bind tenure state, read-local publication, and listener receives.
        LoopSignals& sig = self_->sig();
        /* TOMO_TOOL_R7 bind */ IoTenure tenure(sig); /* TOMO_TOOL_END bind */
        Ring::RegisteredFd registered_io(Fused ? &ring_ : nullptr);
        Ring::RegisteredFd registered_ex(Fused && fused_executor_ ? &fused_executor_->ring()
                                                                  : nullptr);
        // Thread identity is fixed for this run. Hoist hint addressing out of
        // both boundaries rather than rediscovering it through the executor.
        const auto* const owner_bell = &fused_owner_bells[self_->id()];
        auto* account = srv_->fused_drain_budget(self_->id()).load_account();
        pull::Binding account_binding(account);
        pull::Period account_period(sig);
        auto* const wb_groups = srv_->wb_group_thread(self_->id());
        wblat::Binding wb_binding(wb_groups);
        wb_group_bind();
        Server::DebugSleepWorker sleep_worker(srv_->debug_sleep_coordinator(), self_->id());
        if constexpr (Fused) {
            if (srv_->read_local_enabled()) {
                // Resume BEFORE sampling the epoch, as at the network-wait boundary.
                self_->publish_read_local_quiescent(srv_->read_local_epoch());
                self_->set_read_local_lane_active(true);
            }
        }
        if constexpr (!kEp) {
            if (listen_fd_ >= 0) arm_accept(UrKind::Accept);
            if constexpr (HasTls) arm_accept(UrKind::TlsAccept);
            if constexpr (HasUnix)
                if (unix_listen_fd_ >= 0) arm_accept(UrKind::UnixAccept);
        }
        auto& idle_stats = srv_->idle_stats(self_->id());
        arena_decay_.bind();
        while (!self_->stop_flag().load(std::memory_order_relaxed)) {
            // A pass begins with its number, and what it sends has left before the next one begins.
            // The check of a timer return builds on that (idle_audit_pass).
            sig.iterations++;
            PassRequestWindow request_window;
            // Phase 2: snapshot pass controls and reclaim clients past their grace steps.
            srv_->debug_sleep_poll(self_->id());
            const uint64_t pass_ns = tenure.pass();
            if (request_window.state)
                request_window.state->at(pass_ns, sig.idle_ns, srv_->aof().syncs_replies());
            if (wb_groups) wb_groups->pass(pass_ns);
            if (__builtin_expect(
                    pass_ns >= srv_->window_climb().due_ns.load(std::memory_order_relaxed), false))
                srv_->window_turn(pass_ns, self_->id());
            Server::DatabaseWorkScope database_work(*srv_, self_->id());
#ifdef TOMO_MDBQSBR_TEST
            if (DatabaseMapTestHooks::loop_pass) {
                /* TOMO_TOOL_R7 db_hook */ DatabaseMapTestHooks::loop_pass(
                    *srv_, *self_, 0); /* TOMO_TOOL_END db_hook */
                continue;
            }
#endif
            /* TOMO_TOOL_BIND lb_pass_begin */
            lb_pass_begin();  // one shared pause snapshot before any connection parsing
            if (account) {
                account_period.beat(pass_ns, account->route());
                account->parse_gate(lb_pause_id_ != 0);
            }
            boundary_pass_begin();  // one acquire before any parser or cron in this IO pass
            refresh_notify_config();
            // One relaxed (unordered) load of the shared feature mask per IO batch;
            // per-operation hooks use the cached armed decision.
            if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_, false))
                climon_pass_begin();
            const bool pause_armed = climon_pause_armed();
            // The elected IO checks periodic saves on the one-second beat and signal stops
            // every pass, so a signal request does not wait for the next save-cron deadline.
            // Election is private: never read Placement's mutable vectors on a hot pass.
            const bool save_cron_armed = save_cron_writer_;
            // A service pause changes scheduling only. Both clocks travel
            // with the Client, including across a cancelled transfer.
            /* TOMO_TOOL_R7 begin */ if constexpr (Fused)
                fused_executor_->long_yield_begin_rotation(); /* TOMO_TOOL_END begin */
            reap_dead();  // free clients dead for a full iteration -- see close_client
            // The beat (two divisions) is asked for when the pool will use it.
            scatter_pool_.reap_deferred(cached_now_ms_,
                                        scatter_pool_.busy_since_pass() ? 1000 / worker_hz() : 0);

            uint32_t did = srv_->idle_deadlines(self_->id()).service(pass_ns);
            uint32_t wb_completions = 0;
            {
                // The pass-boundary clock is already sampled. Reuse that same cut for
                // every monotonic millisecond consumer instead of issuing separate clock_gettime
                // reads for pause, cron and WAIT. A pass is microseconds; their public granularity
                // is milliseconds or seconds.
                cached_now_ms_ = pass_ns / 1000000ull;
                cached_now_s_ = static_cast<uint32_t>(cached_now_ms_ / 1000);
                if (__builtin_expect(pause_armed && cached_now_ms_ >= climon_pause_deadline_ms_,
                                     false))
                    climon_release_pause();
                if (!client_cron_started_) {
                    client_cron_started_ = true;
                    client_cron_beat_ms_ = cached_now_ms_;
                }
                if (self_->sample_depth(pass_ns / 1000)) {
                    // CLOCK_THREAD_CPUTIME_ID can require a real syscall. cpu_ns is diagnostic
                    // only (model demand uses wall-idle; physical placement uses busy/idle), so sample it
                    // on the 100us signal beat instead of every hot pass.
                    sig.cpu_ns = thread_cpu_ns();
                }
                // Phase 3: drain transport, migrations, owner work, and reply retirement.
                // A dropped accept re-arm means the server stops taking connections entirely, so it
                // is retried every pass until it lands.
                if constexpr (!kEp) {
                    if (accept_pending_) listener_retry_accept(UrKind::Accept);
                    if constexpr (HasTls)
                        if (tls_accept_pending_) arm_accept(UrKind::TlsAccept);
                    if constexpr (HasUnix)
                        if (unix_accept_pending_) arm_accept(UrKind::UnixAccept);
                }
                {
                    // In epoll mode this drains the doorbell mailbox instead of a CQ ring; the tag
                    // stream, and therefore this switch, is identical. See uring.h.
                    did += ring_.for_each_cqe(
                        [&](io_uring_cqe* cqe) { on_cqe<HasTls, kEp, Fused>(cqe); });
                    if constexpr (!kEp) {
                        msr_publish();  // returned provided buffers, one store
                    }
                    if constexpr (kEp) did += epoll_pass<HasUnix, HasTls, Fused>(0);
                }
                // Take the level before retry. A racing release survives the park audit.
                if (self_->take_task_room()) {
                    // A channel that had refused something has room. What waits for it is tried again
                    // in this pass or, for the executor's part, in the next one: so one must follow.
                    ++did;
                    if (delivery_markers_) pubsub_pass_pending_ = true;
                    if constexpr (Fused) fused_executor_->channel_room_came();
                    if (wb_groups && !wb_groups->room.empty()) wb_groups->room.invalidate(now_ns());
                }
                // CQ intake only appends bytes. Changed waiters take the first
                // turn, before any fresh parse in flush_ready.
                if (__builtin_expect(!capacity_waiters_.empty(), false))
                    did += capacity_wait_retry([this](Client* c) {
                        if constexpr (HasTls)
                            if (c->is_tls())
                                return parse_entry < true, Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        return parse_entry < false, Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    });
                did += service_client_migrations<kEp>();
                did += drain_client_transfers<kEp>();
                did += scatter_pool_.refresh_snapshot_floor(*srv_, self_->id());
                if constexpr (HasUnix) did += flush_handoffs();
                if constexpr (Fused) {
                    /* TOMO_TOOL_R7 bell_before */
                    if (owner_bell->runnable.load(
                            std::memory_order_relaxed)) /* TOMO_TOOL_END bell_before */
                        did += /* TOMO_TOOL_R7 turn_before */ fused_executor_
                                   ->fused_owner_turn() /* TOMO_TOOL_END turn_before */;
                }
                did += multi_owner_pass_entry(*this);
                if (aof_writer_bound()) did += srv_->aof().writer_pass(*self_, ring_);
                if (snapshot_writer_bound()) did += srv_->snapshot().writer_pass(*self_, ring_);
                if (__builtin_expect(!deferred_timers_.empty(), false)) {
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
                // Count the CQ arrivals and the direct bridges they
                // caused together, once all the arms of this pass exist.
                if constexpr (!kEp)
                    if (recv_ring_controls[self_->id()]) msr_ring_pass(pass_ns);
                if constexpr (Fused)
                    /* TOMO_TOOL_R7 service */ did += fused_executor_->long_yield_owner_service(
                        /* TOMO_TOOL_END service */
                        [](void* context) {
                            auto& loop = *static_cast<IoLoop*>(context);
                            return loop.self_->long_yield_inbound_ready(true) ||
                                   loop.ring_.long_yield_completion_ready();
                        },
                        this, &ring_
#ifdef TOMO_SIGNALACCT_WITNESS
                        ,
                        [](void* witness) { static_cast<IoTenure<>*>(witness)->did_submit(); },
                        &tenure
#endif
                    );
                if constexpr (Fused) {
                    /* TOMO_TOOL_R7 bell_after */
                    if (owner_bell->runnable.load(
                            std::memory_order_relaxed)) /* TOMO_TOOL_END bell_after */
                        did += /* TOMO_TOOL_R7 turn_after */ fused_executor_
                                   ->fused_owner_turn() /* TOMO_TOOL_END turn_after */;
                }
                // Phase 4: advance role/load control and deadline-driven maintenance.
                did += boundary_control_pass<kEp>();
                did += /* TOMO_TOOL_BIND lb_control_pass */ lb_control_pass();
                did += lb_wake_all_pass();
                did += handoff_pass();
                if (__builtin_expect(did && srv_->client_budget.limit(), false))
                    did += client_budget_pass(did);
                if (__builtin_expect(client_shortage_due(), false)) did += client_shortage_pass();
                if (__builtin_expect(cached_now_ms_ >= client_cron_beat_ms_, false)) {
                    const uint32_t hz = worker_hz();
                    const uint32_t cron = client_cron_pass(hz, did != 0);
                    did += cron;
                    idle_stats.upkeep += cron;
                    client_cron_beat_ms_ = cached_now_ms_ + 1000 / hz;
                }
                if (__builtin_expect(save_cron_armed && (srv_->signal_shutdown_pending() ||
                                                         cached_now_ms_ >= save_cron_beat_ms_),
                                     false)) {
                    const uint32_t cron = srv_->save_cron_pass(*self_, ring_, &save_look_);
                    did += cron;
                    idle_stats.upkeep += cron;
                    if (cron) cron_began();
                    save_cron_beat_ms_ = cached_now_ms_ + 1000;
                }
            }
#if TOMO_STRICT_BUILD
            srv_->ord_poll(self_->id());
#endif
            if (__builtin_expect(idle_stats.audit_state() != IdleStats::Off, false))
                idle_audit_pass(idle_stats, did, false);
            // Phase 5: submit useful work, or sweep all clients before considering a park.
            // Flush prepared SQEs before looping. Recv re-arms and cross-ring wakes are
            // PREPARED during the work section but only reach the kernel on submit; taking
            // the busy path without submitting strands them in the SQ forever, and the peer
            // that is waiting on that wake never runs.
            if (did) {
                awake_.worked(pass_ns);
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
            IdleStats::note(idle_stats.empty_passes);
            // Commands wait here for a step of another worker, and the look at everything found nothing
            // else: go on with short looks for a while. The time counts as idle, as in a sleep.
            if (awake_.until && idle_stats.audit_state() == IdleStats::Off) {
                if (const uint64_t now = now_ns(); awake_.on(now)) {
                    IdleStats::note(idle_stats.spin_passes);
                    sig.idle_ns += now - pass_ns;
                    account_period.audit(now);
                    if (ring_.sq_ready() || ring_.buffered_completion_ready())
                        ring_.submit_and_reap();
                    else
                        __builtin_ia32_pause();
                    continue;
                }
            }
            // The sweep recomputes whether a frame is still waiting for atomic credit.
            self_->atomic_admission_state().credit_wait = false;
            // Before that look: tasks here can wait for a step of another worker.
            StepSleep step_sleep(srv_->step_sleepers(), idle_stats, self_->id(),
                                 fused_executor_->waits_for_steps());
            const uint32_t swept = sweep<HasUnix, HasTls, kEp, Fused>();
            if (idle_stats.audit_state() != IdleStats::Off)
                idle_audit_pass(idle_stats, swept, true);
            if (swept) {
                awake_.worked(pass_ns);
                ring_.submit_and_reap();
#ifdef TOMO_SIGNALACCT_WITNESS
                tenure.sweep_submit();
#endif
                continue;
            }

            Span idle(sig.idle_ns);
            account_period.audit(idle.start_ns());
            // The unmasked sweep has just found nothing. Look for a shard to take before the decision
            // to sleep, even if the check after arming then cancels the sleep.
            if (account && srv_->shard_pulls()) srv_->pull_idle(self_->id(), account->data());
            // Release control messages before advertising sleep. The enter
            // can make local receive, task-run or overflow work visible.
            if constexpr (!kEp)
                if (ring_.sq_ready()) ring_.submit_and_reap();
            if (idle_stats.audit_state() == IdleStats::Off &&
                awake_.begin(idle.start_ns(), waiting_here(), waits_ended()))
                continue;
            if constexpr (Fused) {
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->publish_read_local_parked(srv_->read_local_epoch());
                fused_executor_->note_sleep();
            }
            self_->arm_blocked();
#if TOMO_STRICT_BUILD
            const bool order_pending = srv_->ord_prepare_park(self_->id());
#endif
            wblat::SlowWait slow_wait(wb_groups, idle_stats, self_->id());
            // Fresh credit waiters and a private replacement held by the snapshot bit.
            const bool credit_room = capacity_credit_ready();
            // Offered shards are due at once. This acquire follows arm_blocked().
            const bool offered =
                account && srv_->shard_pulls() && srv_->shard_pulls()->ready(self_->id());
            uint64_t timer_due;
            uint64_t deadline = std::min(idle_deadline_ns(idle.start_ns(), &timer_due),
                                         offered ? idle.start_ns() : UINT64_MAX);
            auto ready = [&] {
                return credit_room || idle_work_pending(wb_groups) || client_shortage_due() ||
                       ring_.buffered_completion_ready() || ring_.sq_ready();
            };
            // The wait looks for ready events before it sleeps, so nobody has to ask ahead of it.
            const bool sleep =
                !ready() &&
                /* TOMO_TOOL_R7 park_before */
                !fused_executor_->long_yield_park_pending() /* TOMO_TOOL_END park_before */
#if TOMO_STRICT_BUILD
                && !order_pending
#endif
                ;
            int events = 0;
            if (sleep) {
                if (wb_groups) wb_groups->awake = 0;
                // Releasing a burst can consume the remainder of this deadline, and leave the rest of
                // the work to the cron.
                if (receive_quiet()) {
                    receive_idle<kEp>();
                    deadline = std::min(deadline, cron_deadline_ns());
                }
                const uint64_t stamp = now_ns();
                if (deadline > stamp) {
                    // Only a blocking wait leaves the map scope and counts as a park.
                    database_work.park();
                    pull::Period::park();
#ifdef TOMO_SIGNALACCT_WITNESS
                    tenure.park();
#endif
                    IdleStats::note(idle_stats.parks);
#ifdef TOMO_PARK_NET_MS
                    const bool selected = ring_.sample().begin(stamp);
#endif
                    const uint64_t left =
                        deadline == UINT64_MAX ? Ring::kNoTimeout : deadline - stamp;
                    idle_stats.waits.store(true, std::memory_order_release);
                    if constexpr (kEp)
                        events = ep_.wait_ns(left);
                    else
                        events = ring_.submit_and_wait_ns(1, left);
                    idle_stats.waits.store(false, std::memory_order_relaxed);
#ifdef TOMO_PARK_NET_MS
                    if (selected)
                        ring_.finish_sample(
                            events,
                            kEp && events == 1 && ur_kind(ep_.event(0).data.u64) == UrKind::Wake);
#endif
                    database_work.resume();
                    if (const uint32_t took = self_->since_rung()) {
                        awake_.woken(took);
                        idle_stats.wake_ns.store(awake_.cost, std::memory_order_relaxed);
                    }
                    if (events == (kEp ? 0 : -ETIME)) idle_timer_return(wb_groups, timer_due);
                }
            } else if constexpr (!kEp) {
                // A task-run or overflow indication requires an enter
                // even if the issuer prepared no SQEs on this pass.
                ring_.submit_and_reap();
            }
            if constexpr (Fused) {
                // Wake itself acquires no foreign pointers. The first capture
                // performs the SC resume and sampling sequence, even in strict v1.
                if (__builtin_expect(srv_->read_local_enabled(), false))
                    self_->require_read_local_quiescent();
            }
            if (idle_stats.audit_state() == IdleStats::Off) self_->clear_blocked();
            // Consume each ET batch once, after reacquiring the map and
            // leaving the read-local parked state.
            if constexpr (kEp)
                if (events > 0) epoll_pass<HasUnix, HasTls, Fused>(events);
        }
        if constexpr (Fused) {
            if (fused_executor_) fused_executor_->long_yield_rotation(true);
        }
        idle_audit_end(idle_stats);  // a stopped worker is not asleep
        // Phase 7: end the tenure, park read-local state, and finish deferred reclamation.
        const auto io_tenure =
            tenure.finish(false, self_->stop_flag().load(std::memory_order_relaxed));
        if (account) account_period.beat(io_tenure.end_ns, account->route());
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
    }

    // ---- submission -----------------------------------------------------------------------------
    static constexpr unsigned kListenerKinds = 3;
    static constexpr unsigned accept_bit(UrKind kind) {
        return kind == UrKind::Accept ? 1 : kind == UrKind::TlsAccept ? 2 : 4;
    }
    uint64_t accept_generation(UrKind kind) const {
        // Unix is installed once, never replaced by CONFIG.
        return kind == UrKind::UnixAccept  ? 0
               : kind == UrKind::TlsAccept ? tls_accept_generation_
                                           : accept_generation_;
    }
    uint64_t accept_tag(UrKind kind, bool next = false) const {
        return ur_tag(kind, reinterpret_cast<void*>(accept_generation(kind) + next));
    }
    void advance_accept(UrKind kind) {
        auto& generation = kind == UrKind::Accept ? accept_generation_ : tls_accept_generation_;
        generation = reinterpret_cast<uintptr_t>(ur_ptr<void>(accept_tag(kind, true)));
    }
    int listener_fd(UrKind kind) const {
        return kind == UrKind::UnixAccept  ? unix_listen_fd_
               : kind == UrKind::TlsAccept ? tls_listen_fd_
                                           : listen_fd_;
    }
    void arm_accept(UrKind kind) {
        if (accept_quiescing_ || accept_armed_ref(kind) || listener_fd(kind) < 0) return;
        if (accept_syscall_ & accept_bit(kind)) {
            backoff_accept(kind);
            return;
        }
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
        if (accept_single_ & accept_bit(kind))
            io_uring_prep_accept(s, listener_fd(kind), nullptr, nullptr, 0);
        else
            io_uring_prep_multishot_accept(s, listener_fd(kind), nullptr, nullptr, 0);
        s->user_data = accept_tag(kind);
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
               (__builtin_expect(c.multi_open(), false) ? multi_session_query_bytes(c) : 0);
    }
    bool query_buffer_exceeded(const Client& c) const {
        return c.query_buffer_exceeded(query_buffer_limit(c), queued_query_bytes(c)) &&
               query_limit_reached(c) && note_query_limit_disconnect_once(c);
    }
    // The limit is for one command, as in Redis, which parses before it reads on and so never
    // holds complete commands that wait. Here bytes can arrive faster than their connection is
    // parsed, and what the read buffer did not take waits in line (parked, by the multishot
    // receive). Those bytes count once the parser has found the command before them incomplete:
    // then they are its continuation. Behind input that the parser has not looked at they may be
    // commands of their own, which the receive window bounds and nothing closes.
    [[gnu::noinline, gnu::cold]] bool query_limit_reached(const Client& c) const {
        const auto* pass = pass_request_states[self_->id()].get();
        const uint64_t parked = pass ? pass->queued(&c) : 0;
        return c.receive_partial() ||
               c.query_buffer_exceeded(query_buffer_limit(c), queued_query_bytes(c) - parked);
    }
    [[gnu::noinline, gnu::cold]] bool note_query_limit_disconnect_once(const Client& c) const {
        // epoll defers teardown until its active-set walk ends; the same client can be
        // checked again by the parser before that close. Count the first close request only.
        if (c.closing() || c.dead()) return true;
        for (const Client* queued : epoll_closes_)
            if (queued == &c) return true;
        std::fprintf(stderr, "Closing client id=%llu that reached max query buffer length\n",
                     static_cast<unsigned long long>(c.id()));
        return note_query_limit_disconnect();
    }

    // "POST" or "Host:" came where a command belongs. As Redis: one line in the log per minute, and
    // the connection ends with nothing more sent, also no reply of the same burst.
    [[gnu::noinline, gnu::cold]] void close_cross_protocol(Client* c) {
        static std::atomic<int64_t> logged_s{-61};
        sockaddr_storage local{};
        socklen_t length = sizeof(local);
        const bool unix_socket =
            ::getsockname(c->fd(), reinterpret_cast<sockaddr*>(&local), &length) == 0 &&
            local.ss_family == AF_UNIX;
        int64_t last = logged_s.load(std::memory_order_relaxed);
        const int64_t now = now_ns() / 1000000000;
        if (now - last > 60 &&
            logged_s.compare_exchange_strong(last, now, std::memory_order_relaxed))
            std::fprintf(
                stderr,
                "Possible SECURITY ATTACK detected. It looks like somebody is sending POST or "
                "Host: commands to TomoKV. This is likely due to an attacker attempting to use "
                "Cross Protocol Scripting to compromise your instance. Connection from %s "
                "aborted.\n",
                socket_address(c->fd(), unix_socket, true).c_str());
        force_close_client(c);
    }

    // A nap is not idleness. Under a moderate load a worker sleeps between any two requests, and
    // giving its receive memory back each time cost a cancel and a new receive for nearly every
    // request. It goes back when a whole background beat (hz) has brought no input.
    bool receive_quiet() {
        const auto input = self_->sig().net_input_bytes.load(std::memory_order_relaxed);
        if (input == quiet_input_ && cached_now_ms_ < quiet_beat_ms_) return false;
        const bool quiet = input == std::exchange(quiet_input_, input);
        quiet_beat_ms_ = cached_now_ms_ + 1000 / worker_hz();
        receive_rests_ = quiet;
        return quiet;
    }

    // Runs only after the idle path has armed and rechecked all readiness sources.
    // An armed raw pointer is cancelled, never relocated here. The
    // original terminal CQE retries the trim before any new arm.
    template <bool kEp>
    void receive_idle() {
        release_packed_rows();
        if constexpr (!kEp) msr_idle();
        for (Client* c : self_->clients()) {
            if (c->closing() || c->dead() || c->has_input() || c->msr_held() ||
                c->capacity_wait() || c->parse_backpressure() || find_client_migration(c))
                continue;
            TlsConn* tls = tls_engine(c);
            if (tls && tls->input_pending()) continue;
            c->receive_drain();
            if (c->rcap() <= kRbufInitial) continue;
            const bool pinned = !kEp && c->recv_armed() && !c->msr_armed() &&
                                (!tls || tls->ktls()) && !receive_eof_pending(c);
            if (!idle_buffers_.trim_input(*c, pinned)) continue;
            if (auto* sqe = ring_.sqe()) {
                io_uring_prep_cancel64(sqe, ur_tag(UrKind::Recv, c), 0);
                sqe->user_data = ur_tag(UrKind::MigrateCancel, nullptr);
            }
        }
    }

    // Apply the demand limit to new reads only. The crossing frame can
    // extend once per actual parser observation, never once per recv().
    char* receive_space(Client* c, size_t& avail) {
        const size_t room = c->receive_room();
        if (!room) {
            avail = 0;
            return nullptr;
        }
        // A tail too short for what the last window brought would cut the next batch in two, and
        // its replies with it. Better a new block; the old one stays with the commands that read it.
        const size_t tail = std::max<size_t>({1, c->rlen() - c->rpos(), c->receive_brought()});
        const size_t want = std::min(room, c->rlen() == c->rcap() ? 2 * c->rcap() : tail);
        auto* p = c->read_space(want, avail, true, proto_max_bulk_len_, query_buffer_limit(*c),
                                queued_query_bytes(*c));
        avail = std::min(avail, room);
        return p;
    }

    // A window ends when all that came is parsed, even while a reply still pins its block.
    // Whether the peer has more in the socket does not matter to it, so nobody asks the kernel.
    template <bool kEp>
    void receive_frontier(Client* c, TlsConn* tls) {
        if (c->has_input()) {
            c->receive_left();  // what the visit took, for a parser that does not keep up
            // The visit has left more than the credit allows. If more arrives now, the request
            // ends and the socket keeps the rest (msr_place). Ending it here already cost a
            // cancellation and a new request for every batch that only waited for its turn.
            c->receive_over(c->msr_armed() && !c->receive_room());
            return;
        }
        if (c->msr_held() || c->closing() || c->dead() || c->capacity_wait() ||
            c->parse_backpressure())
            return;
        const auto& credit = c->receive_credit();
        if (!credit.used && !credit.exhausted && credit.allowance == kRbufInitial) return;
        if (tls && tls->input_pending()) {
            c->receive_queued();
            return;
        }
        c->receive_next();
    }

    template <bool kEp>
    void arm_recv(Client* c) {
        if (__builtin_expect(script_busy_active_, false) &&
            (!script_busy_eligible(c) || c->rob().full()))
            return;
        if (c->recv_armed() || c->closing() || find_client_migration(c)) return;
        if constexpr (kEp) {
            epoll_recv(c);
            return;
        }
        if (!c->receive_room() && !(c->msr_flags() & Client::kMsrEof)) return;
        // Multishot receive: one request stays armed across completions (recv_multishot.inc).
        // msr_arm returns true only for a connection in its single-shot state, which takes the
        // plain recv below.
        if (__builtin_expect(msr_on_, false) && c->msr_eligible() && !msr_arm(c)) return;
        size_t avail = 0;
        char* dst = receive_space(c, avail);
        if (!dst) {
            if (c->receive_failed()) force_close_client(c);
            return;  // otherwise wait for the parser
        }
        io_uring_sqe* s = ring_.sqe();
        if (!s) {
            self_->sig().sqe_starved++;
            receive_work_pending_ = true;
            return;
        }  // retried from flush_ready next pass
        io_uring_prep_recv(s, c->fd(), dst, avail, 0);
        s->user_data = ur_tag(UrKind::Recv, c);
        if (c->msr_single()) {
            c->set_receive_offer(static_cast<uint32_t>(avail));
            if (recv_bridge(c->msr_streak()))
                if (auto* state = recv_ring_controls[self_->id()].get())
                    state->post(c->bridge_epoch());
        }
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
            char* dst = receive_space(c, avail);
            if (!dst) {
                if (c->receive_failed()) epoll_request_close(c);
                return;  // credit exhausted: stay unarmed so a later pass retries
            }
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
                if (c->is_tls())
                    receive_tls_end(c);
                else
                    receive_fin(c, true);
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->set_recv_armed(true);
                return;
            }
            if (c->is_tls() && errno == EIO)
                receive_tls_end(c);
            else
                epoll_request_close(c);
            return;
        }
    }

    /* TOMO_TOOL_FUNCTION arm_tls_recv */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND arm_tls_recv */ arm_tls_recv(Client* c) {
        ScriptBusyTransportGuard busy_failure{*this, c};
        if (__builtin_expect(script_busy_active_, false) &&
            (!script_busy_eligible(c) || c->rob().full()))
            return;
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
        const int avail = tls->reserve_input(dst, SSL3_RT_MAX_PLAIN_LENGTH);
        if (avail <= 0) return;
        if constexpr (kEp) {
            const ssize_t n = retry_interrupted(
                [&] { return ::recv(c->fd(), dst, static_cast<size_t>(avail), MSG_DONTWAIT); });
            if (n > 0) {
                self_->sig().epoll_recvs++;
                on_tls_recv<kEp, Fused>(c, static_cast<int>(n));
                return;
            }
            tls->abandon_input();
            if (n == 0) {
                if (!tls->handshaking())
                    receive_tls_end(c);
                else
                    epoll_request_close(c);
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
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
        if (c->transport_lost()) return;  // an orderly close still waits to write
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
    uint32_t /* TOMO_TOOL_BIND epoll_pass */ epoll_pass(int received) {
        std::vector<epoll_event> deferred;
        deferred.swap(script_busy_epoll_);
        const int n = received > 0 ? received : ep_.wait(0);
        if (n <= 0 && deferred.empty()) return 0;
        pull::Period::epoll_ready();
        self_->sig().epoll_events += static_cast<uint64_t>(n);
        uint32_t work = 0;
        for (size_t i = 0; i < size_t(n) + deferred.size(); i++) {
            const epoll_event& ev =
                i < deferred.size() ? deferred[i] : ep_.event(i - deferred.size());
            switch (ur_kind(ev.data.u64)) {
                case UrKind::Accept:
                    if (ev.data.u64 != accept_tag(UrKind::Accept)) break;
                    work += epoll_accept<true, Fused>(UrKind::Accept);
                    break;
                case UrKind::TlsAccept:
                    if (ev.data.u64 != accept_tag(UrKind::TlsAccept)) break;
                    if constexpr (HasTls) work += epoll_accept<true, Fused>(UrKind::TlsAccept);
                    break;
                case UrKind::UnixAccept:
                    if (ev.data.u64 != accept_tag(UrKind::UnixAccept)) break;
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
                    self_->sig().wakes_recv++;
                    work++;
                    break;
                case UrKind::Shutdown:
                    signal_shutdown_wake();
                    work++;
                    break;
                case UrKind::Recv: {
                    Client* c = ur_ptr<Client>(ev.data.u64);
                    // ownership is still live. Do not touch even a flag until the owner edge.
                    if (!c || c->ifid_thread() != self_->id() || c->dead() ||
                        c->wb_slot() == Client::kWbMigrationInstalling || find_client_migration(c))
                        break;
                    // EPOLLERR/EPOLLHUP are folded into the read side on purpose: the recv that
                    // follows returns 0 or the real errno, and close_client is then reached through
                    // the one path that already knows how to tear a connection down.
                    if ((ev.events & EPOLLRDHUP) && (!c->is_tls() || !tls_engine(c)))
                        receive_fin(c, false);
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
                    self_->sig()
                        .wakes_recv++;  // a message like any other, on a descriptor of its own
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
                    migration_cancel_result(cqe->user_data, cqe->res);
                    break;
                case UrKind::TlsReadPoll:
                    break;
                case UrKind::TlsWritePoll:
                    break;
                default:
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
                    self_->sig()
                        .wakes_recv++;  // a message like any other, on a descriptor of its own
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
                    migration_cancel_result(cqe->user_data, cqe->res);
                    break;
                default:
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

    /* TOMO_TOOL_FUNCTION on_accept */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND on_accept */ on_accept(io_uring_cqe* cqe, UrKind kind) {
        io_uring_cqe saved = *cqe;
        cqe = &saved;
        if (cqe->user_data != accept_tag(kind)) {
            listener_stale(cqe, kind);
            return;
        }
        if (cqe->res < 0) {
            // Report failed accepts: without the error a resource limit can look like a hung listener.
            self_->sig().accept_err++;
            if (cqe->flags & IORING_CQE_F_MORE) return;
            accept_armed_ref(kind) = false;
            const int error = -cqe->res;
            if (error == EINVAL || error == ENOSYS || error == EOPNOTSUPP) {
                if (!(accept_single_ & accept_bit(kind))) {
                    accept_single_ |= accept_bit(kind);
                    arm_accept(kind);
                    return;
                }
                // A kernel without ACCEPT can still serve the listener via
                // a nonblocking syscall from the owner timer.
                accept_syscall_ |= accept_bit(kind);
            }
            backoff_accept(kind);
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
        const int listener = kind == UrKind::UnixAccept  ? unix_listen_fd_
                             : kind == UrKind::TlsAccept ? tls_listen_fd_
                                                         : listen_fd_;
        if (listener < 0) return 0;
        uint32_t taken = 0;
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    self_->sig().accept_err++;
                    backoff_accept(kind);
                }
                return taken;
            }
            taken++;
            admit_fd<kEp, Fused>(fd, kind);
            if (taken >= kRobWindow) return taken;
        }
    }

    // Everything an accepted fd goes through before it becomes a served connection. Shared by both
    // engines verbatim: maxclients, protected mode, Client allocation, TLS attachment, unix
    // round-robin handoff. Only the way the fd ARRIVED differs, which is the whole engine boundary.
    /* TOMO_TOOL_FUNCTION admit_fd */
    template <bool kEp, bool Fused = false>
    void /* TOMO_TOOL_BIND admit_fd */ admit_fd(int fd, UrKind kind) {
        admit_retained_fd<kEp, Fused>(fd, kind);
    }

    // Reserve a global slot and choose a destination before attaching TLS.
    // A full channel leaves the fd and its reservation on pending_handoffs_.
    /* TOMO_TOOL_FUNCTION admit_retained_fd */
    template <bool kEp, bool Fused = false>
    __attribute__((always_inline)) void /* TOMO_TOOL_BIND admit_retained_fd */ admit_retained_fd(
        int fd, UrKind kind, const NapiIncoming* retained = nullptr) {
        const bool unix_socket = kind == UrKind::UnixAccept;
        const bool tls_socket = kind == UrKind::TlsAccept;
        NapiAccept placement(fd, self_->id(), !unix_socket, retained);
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
        // Redis counts a connection once both refusals above are behind it.
        self_->sig().accepts++;
        if (tls_socket)
            self_->sig().tls_accepts++;
        else
            self_->sig().plain_accepts++;
        auto* c = new (std::nothrow) Client(fd);
        if (!c || !c->rbuf()) {
            delete c;
            ::close(fd);
            self_->sig().accept_err++;
            srv_->client_reserve_cancel();
            return;
        }
        c->set_authenticated(!srv_->requirepass_enabled());
        c->set_acl_user_idx(kAclDefaultUser);
        c->set_id(srv_->next_client_id().fetch_add(1, std::memory_order_relaxed));
        const auto own = self_->id();
        const auto accept_balance_target = [&]() -> uint32_t {
            std::lock_guard guard(AcceptBook::mutex);
            const int cpu = srv_->cfg().pin_threads ? placement.cpu() : -1;
            const auto [chosen, homed] = this->accept_balance_target(cpu);
            if (chosen == own) reserve_accept(own);
            c->set_homed(homed);
            return chosen;
        };
        const uint32_t target = accept_balance_target();
        placement.owner(target);
        c->set_ifid_thread(target);
        if (target != own) {
            // Only fresh accepts use the unclaimed client inbox. This marker
            // names no TLS engine. Consume it before adoption or joined cleanup.
            if (tls_socket) c->set_tls_slot(kPendingAcceptTls);
            if (srv_->thread(target).post<Door::Client>(*self_, ring_, c) == Posted::Kept) {
                try {
                    pending_handoffs_[target].push_back(c);
                } catch (const std::bad_alloc&) {
                    srv_->accept_handoff_landed(target);
                    reject_uninstalled(c);
                }
            }
            return;
        }
        AcceptBook::Landing landing(srv_, target);
        if (!tls_socket || (tls_context_ && attach_tls(c)))
            adopt_client<kEp, Fused>(c, unix_socket, tls_socket);
        else
            reject_uninstalled(c);
    }

    using AcceptBook = accept_place::Book<Server, kMaxThreads>;
    static constexpr uint32_t kPendingAcceptTls = Client::kNoTlsSlot - 1;

    void reject_uninstalled(Client* c) {
        ::close(c->fd());
        delete c;
        self_->sig().accept_err++;
        srv_->client_reserve_cancel();
    }

    void reserve_accept(uint32_t tid) {
        // The already reserved maxclients slot bounds this increment.
        srv_->accept_inflight_[tid].fetch_add(1, std::memory_order_release);
    }

    // What the workers have more to do than their connections say, in connections. Without a balancer nobody
    // knows, and it is nothing. Asked once per pass at most.
    const auto& accept_burdens() {
        const auto pass = self_->sig().iterations;
        if (auto* pulls = srv_->shard_pulls(); pulls && accept_burdens_pass_ != pass) {
            accept_burdens_pass_ = pass;
            Server::PullHost host{*srv_, self_->id()};
            pulls->burdens(host, self_->id(), now_ns(), accept_burdens_);
        }
        return accept_burdens_;
    }
    // Caller holds the decision lock through the local reservation too. The worker with the least work,
    // unless the one whose core gets the packets may keep it (accept_place.h). Keep an
    // equally local accept on the accepting worker to avoid a post. The second value: there is such a one.
    [[gnu::cold, gnu::noinline]] std::pair<uint32_t, bool> accept_balance_target(int cpu = -1) {
        const uint32_t own = self_->id();
        const auto& ios = srv_->placement().ifid_threads();
        uint32_t best = own;
        const auto& more = accept_burdens();
        const auto work = [&](uint32_t tid) {
            return double(AcceptBook::load(*srv_, tid)) + more[tid];
        };
        const auto own_load = work(own);
        auto load = own_load;
        auto locality = napi_locality(own, cpu);
        uint32_t home = locality == NapiLocality::Exact ? own : UINT32_MAX;
        const uint32_t start = accept_scan_++ % ios.size();
        for (uint32_t i = 0; i < ios.size(); ++i) {
            const uint32_t tid = ios[(start + i) % ios.size()];
            if (tid == own) continue;
            const auto candidate = work(tid);
            const auto distance = napi_locality(tid, cpu);
            if (distance == NapiLocality::Exact) home = tid;
            if (candidate > load) continue;
            if (candidate < load || distance > locality) {
                best = tid;
                load = candidate;
                locality = distance;
            }
        }
        if (home != UINT32_MAX && accept_place::stays_home(work(home), load)) best = home;
        if (best != own) reserve_accept(best);
        return {best, home != UINT32_MAX};
    }

    template <bool kEp>
    [[gnu::cold, gnu::noinline]] void adopt_accept_handoff(Client* c) {
        AcceptBook::Landing landing(srv_, c->ifid_thread());
        if (c->tls_slot() == kPendingAcceptTls) {
            c->set_tls_slot(Client::kNoTlsSlot);
            if (!tls_context_ || !attach_tls(c)) return reject_uninstalled(c);
            adopt_client<kEp>(c, false, true);
            return;
        }
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        const bool unix_socket =
            ::getsockname(c->fd(), reinterpret_cast<sockaddr*>(&address), &length) == 0 &&
            address.ss_family == AF_UNIX;
        adopt_client<kEp>(c, unix_socket);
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

    // Only this IO can admit a frame. The cached parse gate seals the
    // prefix before the next visit. Wake a dormant reply group on that edge
    // and latch release for the remainder of the old, finite ROB interval.
    uint32_t drain_client_request(Client& c, const LbClientMove& move, uint64_t epoch) {
        if (srv_->lb_epoch() != epoch) return 1;
        auto& watch = srv_->lb_plan_->sources[self_->id()];
        if (watch.epoch != epoch || watch.client != move.id) watch = {epoch, move.id};
        auto refuse = [&](LbStallReason why) {
            if (srv_->lb_refuse_stalled(epoch, why)) {
                if (pubsub_sealed_ == c.id()) pubsub_unseal();
                lb_pause_id_ = 0;
                mark_active(&c);
                lb_schedule_wake_all();
            }
            return 1u;
        };
        if (srv_->lb_timed_out()) return refuse(LbStallReason::PassLimit);
        if (find_client_migration(&c) || c.closing() || c.dead() || !c.migration_admissible() ||
            script_busy_pending(&c))
            return refuse(LbStallReason::ClientState);
        // A connection can lose the fresh visit altogether. Preserve
        // bytes already waiting then too, ahead of a racing receive.
        if (!watch.draining && pass_requests_local && c.has_input()) {
            auto& pass = *pass_requests_local;
            if (pass.queued(&c)) return refuse(LbStallReason::Protocol);
            const auto dispatch = c.rob().dispatch_id();
            try {
                auto [it, inserted] = pass.paused.try_emplace(
                    &c, PassRequests::Gate{c.id(), dispatch, dispatch + kRobWindow,
                                           c.rlen() - c.rpos(), c.last_interaction_s()});
                // The cut ends the old group on both terminal paths.
                it->second.group_begin = dispatch;
                it->second.room = {};
            } catch (const std::bad_alloc&) {
                return refuse(LbStallReason::ClientState);
            }
        }
        // A busy connection is what an overloaded worker has to give, and at any moment it has commands or a reply under
        // way. Nothing new is read from it, so both end by themselves: wait for them, up to the deadline.
        if (!watch.draining && (!c.rob().quiesced() || c.send_inflight())) {
            watch.draining = true;
            if (c.wb_dormant()) enqueue_serve(&c);
            if (c.wb_wait_active()) wb_group_release(c, true);
            for (auto id = c.rob().flush_id(); id < c.rob().dispatch_id(); ++id) {
                auto& op = c.rob().at(id);
                if (op.wb_group_valid && wblat::group_end(op, id) == id + 1)
                    op.wb_group.slow = UINT64_MAX;
            }
        }
        if (watch.draining && (!c.rob().quiesced() || c.serve_pending() || c.send_inflight() ||
                               !c.nothing_to_write()))
            return 1;
        const bool sealed = pubsub_sealed_ == move.id;
        if (sealed && !pubsub_seal_complete(c)) return 1;
        std::string error;
        if (!client_transfer_ready(&c, move.destination, error)) {
            const auto why = lb_stall_reason(error);
            if (why == LbStallReason::Executor ||
                (sealed &&
                 (why == LbStallReason::DeferredOutput || why == LbStallReason::Protocol)))
                return 1;
            return refuse(why);
        }
        if (!srv_->lb_acked(move.destination) || !pubsub_seal(c)) return 1;
        if (!srv_->lb_client_move_started(move.id)) return 1;
        if (!request_client_transfer(&c, move.destination, error))
            srv_->lb_client_move_cancelled(move.id);
        lb_pause_id_ = 0;
        lb_schedule_wake_all();
        return 1;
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
        const bool lifted = migration->rolling_back;
        erase_client_migration(client);
        if (pubsub_sealed_ == client_id) pubsub_unseal();
        client_budget_refresh(*client);
        if (!lifted) srv_->lb_client_move_cancelled(client_id);
        client_transfer_failures_++;
        mark_active(client);
        arm_recv<kEp>(client);
    }

    // Begin migration on the source IO worker while it still owns client. Require protocol,
    template <bool kEp>
    bool request_client_transfer_impl(Client* client, uint32_t destination, std::string& error) {
        if (!client_transfer_ready(client, destination, error)) return false;
        if (srv_->client_lb_signals_enabled() && !srv_->client_detach_guard()) {
            error = "client census in progress";
            return false;
        }
        if (!pubsub_seal_complete(*client)) {
            error = "subscriber has deliveries on their way";
            return false;
        }
        if (find_client_migration(client)) {
            error = "connection transfer is already active";
            return false;
        }
        if (!srv_->client_lb_signals_enabled()) {
            error = "client load balancing is disabled";
            return false;
        }
        if (!srv_->thread(destination).client_transfer_free_slots(self_->id())) {
            error = "destination connection-transfer inbox is full";
            return false;
        }
        try {
            auto& move = client_migrations_.emplace_back();
            move.client = client;
            move.destination = destination;
            const auto now = now_ns();
            const auto deadline = srv_->client_move_deadline(client->id());
            // At the deadline the move is given up and everybody else goes on. If the kernel has not given the receive
            // back by then, the connection alone still waits for its buffer. That wait holds up nobody, and it ends
            // with a shut socket: so it has the long limit, however short the deadline of the move was.
            move.allowance_ns =
                std::max(LbAutotune::kMoveTimeoutNs, deadline > now ? deadline - now : 0);
            move.retry_ns = deadline ? deadline : rounds::add(now, move.allowance_ns);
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

        walk_forget(client);
        // Enrolled waiters were refused above. capacity_wait_forget also
        // erases an unframed arrival gate, which must survive either exit.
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
        const auto deadline = srv_->client_move_deadline(client->id());
        if (migration->rolling_back || (deadline && now_ns() >= deadline)) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        // Parked multishot buffers belong to this ring: copy them into the read buffer first.
        if constexpr (!kEp)
            if (__builtin_expect(client->msr_held(), false) && !msr_settle_transfer(client))
                return false;
        const uint32_t destination = migration->destination;
        ThreadCtx& target = srv_->thread(destination);
        if (!target.client_transfer_room(*self_, ring_)) return false;

        std::string error;
        if (!client_transfer_ready(client, destination, error) || !pubsub_seal_complete(*client)) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        if (!client_routing_prepare(*migration, error)) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        client_budget_refresh(*client);
        migration->catalog = command_client_migration_extract(client);
        if (!migration->catalog) {
            cancel_client_transfer<kEp>(client);
            return false;
        }
        return commit_client_transfer<kEp>(client);
    }

    template <bool kEp>
    bool commit_client_transfer(Client* client) {
        ClientMigration* migration = find_client_migration(client);
        if (!migration || !migration->catalog || client->recv_armed()) return false;
        // An earlier census pins membership until its last owner has walked.
        // A later one must see the inbox post before it can send its first
        // event. pubsub_drain_events waits for installation before that walk.
        auto census = srv_->client_detach_guard();
        const auto deadline = srv_->client_move_deadline(client->id());
        if (!census || (deadline && now_ns() >= deadline)) {
            if (census) census.unlock();
            cancel_client_transfer<kEp>(client);
            return false;
        }
        if (client->rob().plain_hold().live()) std::abort();
        if (client->msr_held()) std::abort();  // provided buffers never cross rings
        const uint32_t destination = migration->destination;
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
        client_routing_commit_extract(*migration);

        // Everything below was reserved or validated above. The owner store is deliberately last
        // among source touches. A failed transport push after the capacity check is an invariant
        // failure: attempting rollback would make ownership ambiguous.
        wb_group_detach(*client);
        self_->release_wb_slot(client->wb_slot());
        // Destination epoll readiness may arrive as soon as the owner store publishes. This
        // sentinel keeps those events inert until the pre-reserved client/catalog/WB install.
        client->set_wb_slot(Client::kWbMigrationInstalling);
        scatter_pool_.trim();
        idle_buffers_.forget(client->id());
        if (!self_->remove_client(client)) std::abort();

        // Since the move was asked for, something may have happened here that every connection of a worker is
        // told of, as the end of a pause. From now on only the destination visits this one.
        walk_forget(client);

        const ClientTransfer transfer{client, catalog, routing, self_->id()};
        // Last source-side touch before the owner store, so the moved connection's cold arm
        // counters land on the thread that will actually be doing the arming from here on.
        client->rob().set_read_local_arm_stats(target.read_local_arm_stats_or_null());
        client_work_fences_.erase(client);
        tracking_older_forget(client);
        command_client_budget_move(catalog, *client, destination);
        if (!target.post_client_transfer(self_->id(), transfer, ring_, self_->sig())) std::abort();
        // The directory and the channel homes still name this IO. The destination changes both
        // once it has installed the connection. What arrives here until then, and until every IO
        // has answered its fence, goes on behind the transfer (ClientForwardRoute).
        census.unlock();
        erase_client_migration(client);  // pointer comparison only; source never dereferences
        lb_pause_id_ = 0;                // it was for this connection
        // Installation publishes Idle. Until then no following placement
        // or snapshot can observe a connection between its two owners.
        return true;
    }

    // The cancel ACK carries an issuer-local attempt number, never a
    // pointer that could have been freed or re-used. Other cancellation
    // paths use the zero payload. Only Recv / terminal RecvMulti ends a pin.
    void migration_cancel_result(uint64_t token, int result) {
        if (!(token & kUrAddressMask) || result >= 0) return;
        for (auto& move : client_migrations_) {
            if (move.cancel_token != token) continue;
            // One immediate retry per interval. ENOENT can simply mean
            // the original CQE is waiting for us. Do not spin on it.
            if (!move.retry_sent) {
                move.cancel_token = 0;
                move.retry_sent = true;
            }
            return;
        }
    }

    void expire_client_receive(ClientMigration& move, uint64_t now) {
        auto* c = move.client;
        if (!move.rolling_back) {
            // Reopen the unchanged source gate and release global exclusion.
            // The old receive still owns its buffer. Keep the private record
            // reachable through close and prohibit rearm until terminal CQ.
            move.rolling_back = true;
            if (pubsub_sealed_ == c->id()) pubsub_unseal();
            srv_->lb_client_move_cancelled(c->id());
            lb_pause_id_ = 0;
            mark_active(c);
        } else if (!move.shutdown_sent) {
            // A checked retry has itself had a full service interval.
            // Shutdown forces an outstanding socket read to return. It
            // does not grant permission to recycle the fd or buffer.
            move.shutdown_sent = ::shutdown(c->fd(), SHUT_RDWR) == 0 || errno == ENOTCONN;
        }
        move.cancel_token = 0;
        move.retry_sent = false;
        move.retry_ns = rounds::add(now, move.allowance_ns);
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
                const auto now = now_ns();
                const auto deadline = srv_->client_move_deadline(client->id());
                if (now >= migration.retry_ns ||
                    (!migration.rolling_back && deadline && now >= deadline))
                    expire_client_receive(migration, now);
                if (!migration.cancel_token) {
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
                    if (++next_cancel_token_ > kUrAddressMask) std::abort();
                    migration.cancel_token =
                        ur_tag(UrKind::MigrateCancel, nullptr) | next_cancel_token_;
                    sqe->user_data = migration.cancel_token;
                    if (multishot) client->msr_set(Client::kMsrCancel);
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
            try {
                self_->add_client(client);
            } catch (...) {
                std::abort();
            }
            client->set_wb_slot(self_->assign_wb_slot(client));
            srv_->reorder_learning()->moved();  // invalidate pending hints as well as cached ones
            wb_group_attach(*client);
            if (!client_routing_install(transfer.routing, client, transfer.source)) std::abort();
            client_budget_refresh(*client);
            // Epoll's actual registration was installed during reversible preflight. io_uring
            // needs no registration; arm_recv below retries harmless SQ starvation.
            mark_active(client);
            arm_recv<kEp>(client);
        };
        return unmasked ? self_->drain_client_transfers_unmasked(take)
                        : self_->drain_client_transfers(take);
    }

    bool closing_client_ready(Client* client);

    // Once per pass, however many steps of the drain have asked for it.
    void lb_schedule_wake_all() { lb_wake_all_ = true; }

    uint32_t lb_wake_all_pass() {
        if (!lb_wake_all_) return 0;
        lb_wake_all_ = false;
        srv_->wake_peers_from(self_->id(), false);
        return 1;
    }

    // Included from io_loop.h. One worker's part in a shard handoff (core/handoff.h).
    shard_seal::Desk& handoff_desk() const { return srv_->handoff_board().desks[self_->id()]; }

    // Once per pass, behind the last owner turn: all owner work of the pass is over, and what
    // this IO parsed is posted. With no handoff it costs the word and this worker's own desk.
    uint32_t handoff_pass() {
        const auto word = srv_->handoff_word();
        if (__builtin_expect(!word.live() && !handoff_desk().seen.live(), true)) return 0;
        auto* pulls = srv_->shard_pulls();
        if (!pulls || !pulls->paid(word.epoch())) return handoff_control(word);
        const auto start = now_ns();
        const auto progress = handoff_control(word);
        pulls->charged(self_->id(), now_ns() - start);
        return progress;
    }

    [[gnu::cold, gnu::noinline]] uint32_t handoff_control(shard_seal::Word word) {
        auto& desk = handoff_desk();
        uint32_t work = 0;
        // The epoch served last has ended, with a move or without. An IO can miss the moment and
        // find the next round already open: the route is current either way.
        if (desk.seen.live() && (!word.live() || word.epoch() != desk.seen.epoch())) {
            handoff_close(desk);
            work = 1;  // pass again: held frames, resumed commands and debts have a way on now
        }
        switch (word.stage()) {
            case shard_seal::Stage::Idle:
                break;
            case shard_seal::Stage::Round:
                work += handoff_round(desk, word);
                break;
            case shard_seal::Stage::Seal:
                work += handoff_seal(desk, word);
                break;
            case shard_seal::Stage::Surrender:
                break;  // the giver passes through inside one call of its own
            case shard_seal::Stage::Adopt:
                if (word.to() != self_->id()) break;
                srv_->handoff_adopt(word);
                handoff_close(desk);
                work = 1;
                break;
        }
        return work;
    }

    void handoff_close(shard_seal::Desk& desk) {
        const uint32_t tid = self_->id();
        if (desk.seen.from() == tid) fused_executor_->handoff_prefer(-1);
        desk.latched = desk.held = -1;
        desk.answered = false;
        desk.frozen = nullptr;
        desk.check = 0;
        desk.pending.clear();
        desk.seen = {};
    }

    // This worker's longest pass of late, as far as its account knows.
    uint64_t handoff_longest() const {
        if (!pull::local) return 0;
        const auto& s = pull::local->data();
        return std::max({s.longest, s.previous_longest, s.last_pass});
    }
    // How much this worker has yet to work off up to these positions. It can only get less.
    uint64_t handoff_left(const uint32_t* posted) const {
        uint64_t left = 0;
        for (uint32_t from = 0; from < srv_->nthreads(); ++from)
            left += self_->inbound_left(from, posted[from]);
        return left;
    }

    // Nobody waits here and nothing is refused. It prices the seal that follows: how long a wake
    // and a pass take on every worker, and on the giver also its log writer and the readers.
    uint32_t handoff_round(shard_seal::Desk& desk, shard_seal::Word round) {
        const uint32_t tid = self_->id();
        auto& board = srv_->handoff_board();
        const uint64_t now = now_ns();
        if (desk.seen != round) {
            desk.seen = round;
            desk.check = now + board.round_allowance();
            board.longest_pass(tid, handoff_longest());
            if (round.from() != tid) {
                srv_->handoff_answer(tid, round, now);
                return 0;
            }
            const uint64_t began = board.began_ns.load(std::memory_order_relaxed);
            desk.since = now > began ? now - began : 0;
        }
        // Somebody has not answered (it is inside a long command), or the giver's own log or readers are not
        // through. Whoever gets here first after the last progress plus the allowance gives the round up, as with
        // a seal: no other move can be decided while it is open.
        auto late = [&]() -> uint32_t {
            if (now < desk.check) return 0;
            desk.check = board.round_deadline(round, srv_->nthreads());
            return now >= desk.check && srv_->handoff_lift(round, shard_seal::Lift::Deadline, now);
        };
        if (round.from() != tid || !board.all_arrived(round, srv_->nthreads())) return late();
        // Everyone else has read the round, so whoever ends this wait knows that there is one.
        auto& drain = board.drain;
        if (!desk.answered) {
            desk.answered = true;
            handoff_frontier(drain);
            drain.since = now;
            board.milestone(tid, round, now);  // progress like every answer
        }
        if (!handoff_frontier_passed(drain)) return late();
        const uint64_t passed = now_ns();
        srv_->handoff_seal(round, std::max(desk.since, passed - drain.since), passed);
        return 1 + handoff_control(srv_->handoff_word());
    }

    uint32_t handoff_seal(shard_seal::Desk& desk, shard_seal::Word seal) {
        const uint32_t tid = self_->id();
        const int32_t sid = static_cast<int32_t>(seal.shard());
        const bool giver = seal.from() == tid;
        auto& board = srv_->handoff_board();
        const uint64_t now = now_ns();
        if (desk.seen != seal) {
            // Latch first, then look at what has already started. The set can only shrink.
            desk.seen = seal;
            desk.latched = sid;
            desk.answered = false;
            desk.since = now;
            desk.check = now + board.allowance();
            if (giver) {
                fused_executor_->handoff_prefer(sid);
                uint64_t releases;
                for (uint32_t from = 0; from < srv_->nthreads(); ++from)
                    self_->inbound_posted(from, desk.posted[from], releases);
                desk.left = handoff_left(desk.posted);
                board.milestone(tid, seal, now);
            }
            if (!handoff_collect(desk, sid)) {
                srv_->handoff_lift(seal, shard_seal::Lift::Room, now);
                return 1;
            }
        }
        uint32_t work = 0;
        if (!desk.answered && handoff_finished(desk, sid)) {
            if (handoff_debts_posted(sid)) {
                desk.answered = true;
                desk.held = sid;  // from here this worker posts nothing that names the shard
                if (giver)
                    board.milestone(tid, seal, now);
                else
                    srv_->handoff_answer(tid, seal, now);
            } else {
                work = 1;  // a full lane drains by itself, and nobody rings for it
            }
        }
        if (giver && desk.answered && board.all_arrived(seal, srv_->nthreads())) {
            work += handoff_drain(desk, seal);
            if (srv_->handoff_word() != seal) return work;
        } else if (giver && desk.left) {
            // What the others had started for the shard waits in this queue, and they answer when it has run. So
            // every task worked off is progress. What was posted later is not counted, so this ends.
            if (const auto left = handoff_left(desk.posted); left < desk.left) {
                desk.left = left;
                board.milestone(tid, seal, now);
            }
        }
        // The giver may sit in a long command. Whoever gets here first enforces the deadline.
        if (now >= desk.check) {
            const uint64_t deadline = board.deadline(desk.since, seal, srv_->nthreads());
            desk.check = deadline;
            if (now >= deadline) work += srv_->handoff_lift(seal, shard_seal::Lift::Deadline, now);
        }
        return work;
    }

    // The giver, with every answer in. No post that names the shard is on its way any more.
    uint32_t handoff_drain(shard_seal::Desk& desk, shard_seal::Word seal) {
        const uint32_t tid = self_->id(), workers = srv_->nthreads();
        const int32_t sid = static_cast<int32_t>(seal.shard());
        auto& board = srv_->handoff_board();
        auto& drain = board.drain;
        auto& owner = *fused_executor_;
        Shard& shard = srv_->shard(sid);
        using Step = shard_seal::Drain::Step;
        if (!desk.frozen) {
            desk.frozen = &shard;
            drain.step = Step::Lanes;
            drain.lane = 0;
            for (uint32_t from = 0; from < workers; ++from)
                self_->inbound_posted(from, drain.tasks[from], drain.releases[from]);
            desk.left = handoff_left(drain.tasks);
            board.milestone(tid, seal, now_ns());
        }
        if (srv_->aof().failed()) {
            // The shard's last records may be missing from the file. Leave the failure as it is
            // and the shard where it is.
            srv_->handoff_lift(seal, shard_seal::Lift::Log, now_ns());
            return 1;
        }
        if (drain.step == Step::Lanes) {
            const auto was = drain.lane;
            while (drain.lane < workers &&
                   self_->inbound_finished(drain.lane, drain.tasks[drain.lane],
                                           drain.releases[drain.lane]))
                ++drain.lane;
            // Tasks worked off are progress like every other step, and renew the deadline.
            const auto left = handoff_left(drain.tasks);
            if (drain.lane != was || left < desk.left) board.milestone(tid, seal, now_ns());
            desk.left = left;
            if (drain.lane < workers) return 1;
            drain.step = Step::Effects;
        }
        if (drain.step == Step::Effects) {
            if (owner.handoff_residue(sid) || !owner.handoff_effects(shard)) return 1;
            handoff_frontier(drain);
            shard_seal::Stats::note(board.stats.retire_entries, owner.handoff_retired_waiting());
            drain.step = Step::Frontier;
            board.milestone(tid, seal, now_ns());
        }
        const bool logged = drain.logged, graced = drain.graced;
        const bool passed = handoff_frontier_passed(drain);
        if (logged != drain.logged || graced != drain.graced) board.milestone(tid, seal, now_ns());
        if (!passed) return 0;
        if (!CommandClock::settled()) return 1;
        // Nothing has touched the shard since its positions were taken. Look once more.
        if (owner.handoff_residue(sid)) {
            drain.step = Step::Effects;
            return 1;
        }
        srv_->handoff_surrender(seal, now_ns());
        return 1;
    }

    // Two positions behind everything the giver has done so far: in its channel to the log
    // writer, and in its queue of entries that wait for the readers.
    void handoff_frontier(shard_seal::Drain& drain) {
        drain.logged = drain.graced = false;
        drain.waited_log = drain.waited_readers = false;
        drain.log = srv_->aof().posted_position(self_->id());
        drain.retired = fused_executor_->handoff_retired_total();
    }

    bool handoff_frontier_passed(shard_seal::Drain& drain) {
        const uint32_t tid = self_->id();
        auto& board = srv_->handoff_board();
        if (!drain.logged) {
            drain.logged = srv_->aof().consumed_through(tid, drain.log);
            if (!drain.logged) {
                if (!std::exchange(drain.waited_log, true))
                    shard_seal::Stats::note(board.stats.log_waits);
                // Consumption rings by itself. A log that closes instead rings its gate waiters.
                srv_->aof().register_send_gate_wait(tid);
                drain.logged = srv_->aof().consumed_through(tid, drain.log);
            }
        }
        if (!drain.graced) {
            board.reader_wait.store(true, std::memory_order_seq_cst);
            drain.graced = fused_executor_->handoff_reclaimed(drain.retired);
            if (drain.graced)
                board.reader_wait.store(false, std::memory_order_relaxed);
            else if (!std::exchange(drain.waited_readers, true))
                shard_seal::Stats::note(board.stats.retire_waits);
        }
        return drain.logged && drain.graced;
    }

    // Everything already started here that can still reach the shard. False: no memory for the
    // list, and an answer without it would be a guess.
    bool handoff_collect(shard_seal::Desk& desk, int32_t sid) {
        desk.pending.clear();
        auto add = [&](Client* c) {
            const auto& rob = c->rob();
            for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id)
                if (handoff_may_reach(*c, id, sid)) desk.pending.emplace_back(c, id);
        };
        try {
            for (Client* c : self_->clients()) add(c);
            // close_client can already have taken a connection out of clients().
            for (Client* c : active_.v)
                if (c->closing()) add(c);
        } catch (const std::bad_alloc&) {
            desk.pending.clear();
            return false;
        }
        return true;
    }

    bool handoff_finished(shard_seal::Desk& desk, int32_t sid) const {
        while (!desk.pending.empty()) {
            const auto [c, id] = desk.pending.back();
            if (c->rob().flush_id() <= id && handoff_may_reach(*c, id, sid)) return false;
            desk.pending.pop_back();
        }
        return true;
    }

    // An operation this IO has published. A set that only its execution knows can hold any shard.
    // Read nothing that an owner still writes: the command and the routed shard are final.
    bool handoff_may_reach(const Client& c, uint64_t id, int32_t sid) const {
        const Op& op = c.rob().at(id);
        const OpState state = op.state.load(std::memory_order_acquire);
        // An operation that waits for the log has made its last access.
        if (state == OpState::Done || state == OpState::AofWait) return false;
        if (c.blocked() && blocking_registry_only(op)) return false;
        const CommandSpec* spec = op.spec;
        if (!spec) return true;
        // These wait for time, for the log or for other connections.
        if (spec->flags & CmdFlags::PubSub) return false;
        if ((spec->flags & CmdFlags::ConnLocal) && !(spec->flags & CmdFlags::Transaction))
            return false;
        if ((spec->flags & CmdFlags::DebugSleep) && c.barrier_held_by(BarrierOwner::Sleep))
            return false;
        return !command_point_route(op) || op.shard < 0 || op.shard == sid;
    }

    static bool handoff_names(const MultiExecState* state, int32_t sid) {
        if (sid < 0) return false;
        for (uint32_t i = 0; i < multi_dispatch_count(state); ++i)
            if (multi_dispatch_shard(state, i) == sid) return true;
        return false;
    }

    // Borrows to give back, WATCHes to remove and forwarded work, posted to the shard's owner.
    bool handoff_debts_posted(int32_t sid) {
        flush_borrow_releases();
        if (pending_releases_.names(sid)) return false;
        for (const MultiExecState* state : pending_multi_cleanups_)
            if (handoff_names(state, sid)) return false;
        return !fused_executor_->handoff_forwards(sid);
    }

    // The connection is gone, and with it the last operation that the list could name.
    void handoff_forget(Client* client) {
        if (__builtin_expect(!srv_->handoff_word().live(), true)) return;
        std::erase_if(handoff_desk().pending,
                      [client](const auto& entry) { return entry.first == client; });
    }

    // A complete frame, stamped and unread, on an IO that has latched. It may start only if it
    // cannot touch the shard. Declared keys decide; whatever only execution can tell, waits.
    [[gnu::cold, gnu::noinline]] bool handoff_admits(const Client& c, Op& op) {
        const int32_t sid = handoff_desk().latched;
        if (sid < 0 || handoff_avoids(c, op, sid)) return true;
        shard_seal::Stats::note(srv_->handoff_board().stats.frames_held);
        srv_->handoff_held_wait();
        return false;
    }
    bool handoff_avoids(const Client& c, Op& op, int32_t sid) const {
        const uint32_t flags = op.spec->flags;
        if (flags & CmdFlags::Transaction) return op.cmd_name().eq_icase("multi");
        if (multi_session_active(c)) return true;  // queued, not run
        if (flags & CmdFlags::PubSub) return true;
        if (flags & CmdFlags::ConfigRoute) {
            if (command_config_routes_all_shards(op)) return false;
            // Other DEBUG forms look into tables that an owner may be changing.
            return !op.cmd_name().eq_icase("debug") ||
                   (op.argc() > 1 &&
                    (op.arg(1).eq_icase("handoff") || op.arg(1).eq_icase("sleep")));
        }
        if (flags & CmdFlags::ConnLocal) return true;
        const XshardKeyPlan keys = command_keys(op);
        for (uint32_t i = 0; i < keys.key_count; ++i)
            if (srv_->router().shard_of(FlatStore::hash_key(command_key(op, keys, i))) == sid)
                return false;
        return keys.key_count != 0;
    }

    // The last look before sleep, behind arm_blocked()'s fence. Everything that handoff_pass
    // could do now, and nothing that merely waits.
    bool handoff_due() {
        const auto word = srv_->handoff_word();
        const auto& desk = handoff_desk();
        if (!word.live()) return desk.seen.live();
        return handoff_live_due(word, desk);
    }
    [[gnu::cold, gnu::noinline]] bool handoff_live_due(shard_seal::Word word,
                                                       const shard_seal::Desk& desk) {
        const uint32_t tid = self_->id();
        if (word.stage() == shard_seal::Stage::Adopt) return word.to() == tid;
        if (!word.open()) return false;
        if (desk.seen != word) return true;
        const auto& board = srv_->handoff_board();
        if (word.stage() == shard_seal::Stage::Seal && !desk.answered)
            return desk.pending.empty() ||
                   desk.pending.back().first->rob().flush_id() > desk.pending.back().second ||
                   !handoff_may_reach(*desk.pending.back().first, desk.pending.back().second,
                                      desk.latched);
        if (word.from() != tid || !board.all_arrived(word, srv_->nthreads())) return false;
        const auto& drain = board.drain;
        if (!desk.answered) return true;  // a round whose positions are not taken yet
        if (word.stage() == shard_seal::Stage::Seal &&
            (!desk.frozen || drain.step != shard_seal::Drain::Step::Frontier))
            return true;
        return srv_->aof().failed() ||
               (!drain.logged && srv_->aof().consumed_through(tid, drain.log)) ||
               (!drain.graced && fused_executor_->handoff_reclaim_ready());
    }
    // 0: this worker holds no deadline. A round has one like a seal.
    uint64_t handoff_deadline_ns() const {
        const auto word = srv_->handoff_word();
        return word.open() && handoff_desk().seen == word ? handoff_desk().check : 0;
    }

    template <class Id>
    __attribute__((always_inline)) bool lb_parse_paused(Id id) const {
        const uint64_t pause = lb_pause_id_;
        return pause && (pause == UINT64_MAX || pause == id());
    }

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
        if (stage == LbStage::ClientMoving)
            for (const auto& move : client_migrations_)
                if (!move.rolling_back) pause = move.client->id();
        lb_pause_id_ = pause;
    }

#if TOMO_STRICT_BUILD
    // Strict readers can post another wave after the IO retry pass, even
    // with no credit, apply window, or snapshot slot outstanding. Once an
    // executor acknowledges ExDrain it cannot service that wave. Check the
    // IO-owned ROB interval only while this IO owes its publication fence.
    [[gnu::cold, gnu::noinline]] bool lb_reader_pending() {
        auto pending = [](Client* c) {
            const auto& rob = c->rob();
            for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
                const Op& op = rob.at(id);
                // The command stays fixed through the synthetic EXEC
                // fallback. Its scatter pointer and marker do not.
                const auto* spec = op.spec;
                if (spec && spec->id < 256 && strict_lean_shapes[spec->id] == 1 &&
                    strict_reader_classes[spec->id] == StrictReaderClass::Keyed &&
                    op.state.load(std::memory_order_acquire) != OpState::Done)
                    return true;
            }
            return false;
        };
        for (Client* c : self_->clients())
            if (pending(c)) return true;
        // close_client can already have removed a client from clients().
        for (size_t i = 0; i < active_.size(); ++i)
            if (active_.at(i)->closing() && pending(active_.at(i))) return true;
        return false;
    }
#endif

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
        // A drain that ended without the move must not keep a subscriber's deliveries back.
        // A private receive fence from a previous lift must not hold
        // another subscriber's deliveries behind an abandoned seal.
        if (__builtin_expect(pubsub_sealed_ != 0, false) && stage != LbStage::ClientDrain &&
            std::none_of(client_migrations_.begin(), client_migrations_.end(), [&](const auto& m) {
                return !m.rolling_back && m.client->id() == pubsub_sealed_;
            })) {
            pubsub_unseal();
            return 1;
        }
        if (stage == LbStage::Idle || stage == LbStage::PlanReady ||
            stage == LbStage::ClientMoving || stage == LbStage::Handoff)
            return 0;
        // The coordinator itself can be inside a long command (a held reorder command, an EVAL,
        // KEYS, a large DEL) while both shard drains pause every IO's parse. Let the first
        // available IO tail enforce the deadline: the shared reorder allowance, otherwise 5 s.
        if ((stage == LbStage::IoDrain || stage == LbStage::ExDrain) && srv_->lb_timed_out()) {
            srv_->lb_stage_timed_out();
            lb_schedule_wake_all();
            return 1;
        }
        if (stage == LbStage::IoDrain) {
            // This control tail is outside dispatch: all owner samples taken by this IO
            // have either been posted (including quiet batches) or abandoned for reparse.
            // Withhold only the acknowledgement. Keep the coordinator's
            // timeout check and the ordinary owner and retry passes live.
            if (
#if TOMO_STRICT_BUILD
                observed.ack != observed.tag() && !lb_reader_pending() &&
#endif
                srv_->lb_ack_observed(self_->id(), observed)) {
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
        if (pubsub_sealed_ && pubsub_sealed_ != move.id) pubsub_unseal();
        if (move.source != self_->id() && move.destination != self_->id()) return 0;
        uint32_t work = 0;
        if (move.destination == self_->id() && observed.ack != observed.tag()) {
            if (!prepare_client_transfer_capacity(1)) {
                srv_->lb_refuse_client_request();
                lb_pause_id_ = 0;
                lb_schedule_wake_all();
                return 1;
            }
            if (!srv_->lb_ack_observed(self_->id(), observed)) return 1;
            srv_->thread(move.source).knock(*self_, ring_);
            ++work;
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
            return drain_client_request(*selected, move, observed.epoch);
        }
        if (self_->id() == srv_->lb_coordinator() && srv_->lb_timed_out()) {
            srv_->lb_stage_timed_out();
            lb_schedule_wake_all();
            return 1;
        }
        return work + 1;
    }

    // Advance a database-map boundary on this IO worker after dispatch. Acquire Done states
    // before acknowledging IO drain. The elected owner advances DatabaseIoDrain ->
    // DatabaseExDrain -> DatabaseRun after the required acknowledgements. It ends the boundary
    // (Idle + wake) when the initiating op is Done or retired, or immediately if its client
    // closes while that op is still unpublished. With blocked clients, three steps on every
    // worker come first (blocking_swap_step). Ordinary dispatch stays fenced until the
    // boundary ends. Closing clients in active_ participate in the drain;
    // unready work retains the boundary and reports progress for another control pass.
    __attribute__((noinline)) uint32_t database_control_pass() {
        auto& map = srv_->databases();
        const auto stage = srv_->boundary_stage();
        const bool coordinator = self_->id() == map.boundary_owner.load();
        const auto advance = [&](BoundaryStage next) {
            srv_->boundary_set_stage(next);
            map.wake_workers();
        };
        if (stage >= BoundaryStage::DatabaseMove) {
            if (boundary_owed(stage)) {
                if (fused_executor_)
                    blocking_swap_step(*srv_, *self_, fused_executor_->ring(), stage);
                srv_->boundary_ack(self_->id(), stage);
            }
            if (!coordinator || !srv_->boundary_all_acked(stage)) return 1;
            if (stage == BoundaryStage::DatabaseServe)
                srv_->database_boundary_end(*map.boundary_client.load(), map.boundary_op.load());
            else
                advance(stage == BoundaryStage::DatabaseMove ? BoundaryStage::DatabasePlace
                                                             : BoundaryStage::DatabaseServe);
            return 1;
        }
        if (coordinator) {
            Client* client = map.boundary_client.load();
            const uint64_t id = map.boundary_op.load();
            const bool abandoned = client && client->closing() && client->rob().dispatch_id() == id;
            if (abandoned ||
                (client &&
                 (client->rob().flush_id() > id ||
                  (client->rob().dispatch_id() > id &&
                   client->rob().at(id).state.load(std::memory_order_acquire) == OpState::Done)))) {
                // An abandoned swap renamed nothing, and the shards whose waiters it held are
                // still marked. After a swap that ran, nobody can register any more.
                if (!abandoned && srv_->blocking_waiters())
                    advance(BoundaryStage::DatabaseMove);
                else
                    srv_->database_boundary_end(*client, id);
                return 1;
            }
        }
        if (stage == BoundaryStage::DatabaseIoDrain) {
            // Judge the drain only for a live boundary epoch this IO still owes (boundary_stage_owed:
            // the sample may belong to a boundary that has already ended).
            if (boundary_owed(stage)) {
                // This tail follows publication of every local parse/post batch.
                // Done proves execution; socket output need not drain. Parked blocking
                // commands retain their deadlines and are remapped after publication.
                // The fence: an owner that claims one after this look sees the boundary.
                std::atomic_thread_fence(std::memory_order_seq_cst);
                bool drained = multidb_io_drained(*self_);
                // Closing clients can already have left ThreadCtx::clients(), but
                // remain in the IO active set until their executor references drain.
                for (size_t i = 0; drained && i < active_.size(); ++i)
                    drained = multidb_client_drained(*active_.at(i));
                if (drained) srv_->boundary_ack(self_->id(), stage);
            }
            if (coordinator && srv_->boundary_all_acked(stage))
                advance(BoundaryStage::DatabaseExDrain);
        } else if (stage == BoundaryStage::DatabaseExDrain) {
            if (fused_executor_ && boundary_owed(stage) && fused_executor_->owner_quiesced())
                srv_->boundary_ack(self_->id(), stage);
            if (coordinator) {
                bool drained = true;
                for (uint32_t tid = 0; tid < srv_->nthreads(); ++tid)
                    if (srv_->live_executor(tid) && !srv_->boundary_acked(tid, stage))
                        drained = false;
                if (drained) advance(BoundaryStage::DatabaseRun);
            }
        }
        // Keep the control transaction progressing even if all network peers sleep.
        // Ordinary dispatch remains fenced until the boundary ends, including abandonment.
        return 1;
    }

    bool boundary_owed(BoundaryStage stage) const {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        // Negative control: use the current epoch's acknowledgement without revalidating
        // that the sampled stage is still live.
        if (test_live_epoch_ack_test_) return !srv_->boundary_acked(self_->id(), stage);
#endif
        return srv_->boundary_stage_owed(self_->id(), stage);
    }

    // Each acknowledgement must belong to the sampled epoch; an Idle snapshot cannot ACK
    // a drain that later parsing might cross. Prepare resources and quiesce owners before
    // publishing client/role changes. This IO owns its local migration/pin state; only the
    // coordinator advances global stages. Before ClientCommit, refusal/timeout rolls back;
    // after ownership commit, complete installation without exposing ambiguous ownership.
    template <bool kEp>
    uint32_t boundary_control_pass() {
        // An Idle pass may finish publishing work before acknowledging a newly opened drain.
        // Defer that acknowledgement to the next pass: sweep/epoll can still parse after this
        // tail, and they must never dispatch through an Idle snapshot AFTER a drain ACK.
        // Phase 1: reconcile the pass snapshot with the live epoch and resume held resources.
        if (__builtin_expect(boundary_stage_snapshot_ == BoundaryStage::Idle, true)) return 0;
        // Keep the live acquire on the armed control path. A previous stage may have finished
        // and a new epoch started during this pass; its stage/ACK must not use the old sample.
        const BoundaryStage stage = srv_->boundary_stage();
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_after_stage_sample_) test_after_stage_sample_(self_->id(), stage);
#endif
        if (boundary_stage_snapshot_ != kNoBoundarySnapshot) boundary_stage_snapshot_ = stage;
        if (stage == BoundaryStage::Idle) {
            return 0;
        }
        // Every image runs this: DB0 has no SWAPDB, but DEBUG RELOAD/LOADAOF use the same boundary.
        if (stage <= BoundaryStage::DatabaseServe) return database_control_pass();
        return 0;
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
        // removes the interest at final close. Migration pre-registers destination + rollback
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
        for (auto it = pending_handoffs_.begin(); it != pending_handoffs_.end();) {
            auto& [tid, waiting] = *it;
            ThreadCtx& target = srv_->thread(tid);
            // A full channel holds back the connections of its own worker only.
            while (!waiting.empty() &&
                   target.post<Door::Client>(*self_, ring_, waiting.front()) != Posted::Kept) {
                waiting.pop_front();
                sent++;
            }
            it = waiting.empty() ? pending_handoffs_.erase(it) : std::next(it);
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
        if (c->bridge_epoch())
            recv_ring_controls[self_->id()]->settle(
                c->bridge_epoch(), res > 0 && static_cast<size_t>(res) < kRbufInitial);
        if (res == -ECANCELED && c->trim_pending() && !c->closing() && !c->dead())
            idle_buffers_.trim_input(*c, false);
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
            } else if (res == -ECANCELED || retryable_socket_completion(res)) {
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
        if (__builtin_expect(c->closing(), false)) {
            // A completion that was already on its way when the close began, or the end of input
            // that the close asked for. It released the buffer; its bytes admit nothing.
            mark_active(c);
            return;
        }
        if (res <= 0) {
            // Only the original Recv CQE releases the kernel's raw buffer pointer. A cancel
            // acknowledgement is insufficient. Migration already consumed its own cancels above.
            if (res == -ECANCELED || retryable_socket_completion(res)) {
                if (res == -ECANCELED) client_buffer_cron(c);
                mark_active(c);
                return;
            }
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), res == 0 ? "recv_eof" : "recv_error",
                            std::source_location::current(), res);
#endif
            if (c->is_tls() && (res == 0 || res == -EIO))
                receive_tls_end(c);
            else if (res == 0)
                receive_fin(c, true);
            else
                close_client(c);
            return;
        }
        c->commit_read(static_cast<size_t>(res));
        // Adaptive receive: count this receive toward the connection's switch back to multishot.
        if constexpr (!kEp)
            if (__builtin_expect(msr_on_, false)) msr_single_recv(c, res);
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        c->set_last_interaction_s(cached_now_s_);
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
        mark_active(c);
    }

    // Advance this IO-owned client's TLS handshake, pending output, and plaintext parsing.
    // Requires no pinned inbound BIO frontier during SSL read/handshake. flush_ready's
    // io_uring path skips this call while recv_armed(); on_tls_recv commits the BIO first,
    // and adopt_client runs before receive arming. Socket-poll and epoll callers may have
    // recv_armed() set: poll arming and epoll's owed-edge flag pin no BIO frontier.
    // Borrow the TLS slot, flush output before further reads,
    // and use the same plaintext credit and frame pins. WANT_READ/WRITE arms retry readiness;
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
            if (tls->failed()) {  // the peer is gone; accepted commands still run
                receive_tls_end(c);
                return false;
            }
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

        while (tls->connected()) {
            size_t avail = 0;
            char* dst = receive_space(c, avail);
            if (!dst) {
                if (c->receive_failed()) {
                    force_close_client(c);
                    return false;
                }
                break;
            }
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
                mark_active(c);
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
        return !c->dead() && !tls->failed();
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
        if (c->closing()) {
            mark_active(c);  // the active walk sends the rest of an orderly close's output
            return;
        }
        if (retryable_socket_completion(res)) {
            arm_tls_socket_poll<kEp>(c, wanted);
            if (!tls->poll_armed(wanted)) mark_active(c);
            return;
        }
        if (res < 0) {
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
        if (c->dead() || c->closing()) {  // as in on_recv
            tls->abandon_input();
            mark_active(c);
            return;
        }
        if (res <= 0) {
            tls->abandon_input();
            if (retryable_socket_completion(res))
                mark_active(c);
            else if (res == 0 && !tls->handshaking())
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
    [[gnu::cold, gnu::noinline]] void note_read_local_key_kept(Rob<kRobWindow>& rob,
                                                               const bool* selected = nullptr,
                                                               uint32_t pending = 0) {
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
                     uint32_t fallback_count = 0, bool intersect_keyset = false,
                     bool intersect_filter_miss = false) {
            // Phase 1: validate the request before early exits.
            if (loop_ || !client) std::abort();
            if (reason == ReadLocalFallbackReason::None) std::abort();
            if ((fallback_ids == nullptr) != (fallback_reasons == nullptr) ||
                (fallback_count != 0) != (fallback_ids != nullptr) ||
                (fallback_count && intersect_keyset) ||
                (intersect_filter_miss && !intersect_keyset))
                std::abort();
            auto& line = loop.self_->task_line();
            if (fallback_count) line.demotion = {};
            Rob<kRobWindow>& rob = client->rob();
            const bool reserve_current = reserve_current_without_reads && reserve_shard >= 0;
            // A caller that already walked a complete precise keyset may pass its authoritative
            // pending-filter miss. Consume it before reloading the same filter; hit/unknown remains
            // false and takes the exact-selection path below.
            if (!reserve_current && !fallback_count && intersect_filter_miss) return true;
            // Current intersect callers also passed a known hit when they reach the exact path.
            // Unknown remains safe without this shortcut: collecting an empty set returns below.
            if (!intersect_keyset && !rob.has_pending_read_local() && !reserve_current) return true;
            // Superset pre-check (ReadLocalPendingFilter, rob.h): the filter holds every key hash
            // any still-pending local read of this connection can touch, so a miss PROVES that no
            // pending read shares the point hash / any declared key of the exact command. The
            // ordinary disjoint write returns here without allocating or walking anything; a hit
            // runs the exact plan below. EX seeds are selected by id, and a reserved
            // current op needs the plan regardless of reads, so neither consults the filter.
            if (!reserve_current && !fallback_count && !intersect_keyset && require_hash_match &&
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
            // Until the last MGET leaves, take only prefixes. Selecting by
            // overlap could move that last MGET past a disjoint one, releasing
            // the fence while the older read can still take a newer view.
            const bool local_run = !kStrictBuild && fallback_count && rob.local_mget_fence_pending();
            if (pending && fallback_count) {
                selective = !local_run;
                if (local_run)
                    std::fill_n(reasons, pending, ReadLocalFallbackReason::ContextRoute);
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
            } else if (pending && intersect_keyset) {
                selective = true;
                exact_known = true;
                for (uint32_t i = 0; i < pending; i++) {
                    selected[i] = read_local_collect(rob.at(ids[i]), exact, [&](uint64_t key) {
                        return rob.staged_keyset_touches(key);
                    });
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
            // Selective waves leave disjoint reads local. A queued MGET
            // instead needs a prefix, even across disjoint keys.
            if (selective && (any_selected || (!fallback_count &&
                                               reason != ReadLocalFallbackReason::InflightWrite)))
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
            // H bounds the whole vector even with every shard on the same owner.
            // The suffix stays armed. Never split a single MGET across waves.
            const auto limit = loop.srv_->nshards();
            uint32_t tasks = 0;
            auto cut_at = [&](uint32_t i) {
                if (!i) std::abort();
                // The published prefix can include the last MGET. A later
                // parser demotion of a remaining point must cover it too.
                if (local_run) {
                    const auto cut = loop.srv_->atomic_snapshot();
                    for (uint32_t j = i; j < count_; ++j)
                        rob.at(storage_->ids[j]).set_read_cut(cut);
                }
                partial_begin_ = i;
                partial_count_ = count_ - i;
                count_ = i;
                partial_ = true;
            };
            for (uint32_t i = 0; i < count_; i++) {
                if (tasks == limit) {
                    cut_at(i);
                    break;
                }
                Op& op = rob.at(storage_->ids[i]);
                // A preceding scatter may have confirmed a newer cut during
                // preparation. Point and single-shard reads use the Op stamp.
                if (local_run) op.set_read_cut(loop.srv_->atomic_snapshot());
                if (read_local_mget(op)) {
                    read_local_clear_reply(op);
                    ScatterDispatch dispatch;
                    dispatch.by_worker = true;
                    const ScatterPrepare prepared =
                        xshard_prepare(*loop.srv_, op, loop.scatter_pool_, loop.self_->id(),
                                       client->id(), dispatch, false, client);
                    if (prepared == ScatterPrepare::Backpressure) {
                        // A local run can contain more cross-shard reads than the
                        // snapshot window admits concurrently. Publish the already prepared ROB
                        // prefix as one ordered wave and leave this op plus the exact selected
                        // remainder tagged in the local lane. The next EX pass continues that
                        // handoff in order. Parser callers reparse their
                        // unconsumed current frame after the same prefix commit.
                        if (i) {
                            cut_at(i);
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
                        if (dispatch.nshards > limit - tasks) {
                            xshard_abandon_unpublished(dispatch.state, loop.scatter_pool_,
                                                       loop.self_->id());
                            read_local_clear_reply(op);
                            cut_at(i);
                            break;
                        }
                        tasks += dispatch.nshards;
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
                ++tasks;
                add_owner(loop.srv_->worker_of_shard(op.shard));
            }
            // Read-local fallback waves are published holders. Only a
            // parser-driven prefix adds physical posts to the fresh visit.
            if (!fallback_count && pass_requests_local) pass_requests_local->used += tasks;
            if (!partial_ && reserve_shard >= 0) {
                const uint32_t tid = loop.srv_->worker_of_shard(reserve_shard);
                uint32_t older = 0;
                for (uint32_t i = 0; i < nowners_; ++i)
                    if (storage_->owners[i] == tid) older = storage_->remaining[i];
                if (tasks == limit ||
                    loop.self_->fresh_task_slots(loop.srv_->thread(tid)) <= older) {
                    if (!count_) {
                        line.refused.set(tid, 1);
                        loop.capacity_wait_join(client);
                        cancel();
                        return false;
                    }
                    cut_at(count_);  // only the unconsumed current frame remains
                } else {
                    reserved_current_worker_ = static_cast<int32_t>(tid);
                    add_owner(tid);
                }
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
                auto& dst = loop.srv_->thread(storage_->owners[reserved]);
                if (fallback_count) {
                    for (uint32_t i = 0; i < nowners_; ++i)
                        line.demotion.set(storage_->owners[i], storage_->remaining[i]);
                }
                if (loop.self_->await_task_room(dst, storage_->remaining[reserved]))
                    loop.self_->signal_task_room(nullptr);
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
                        if (loop_->wb_group_policy())
                            wblat::route(*client_, op, storage_->ids[i], worker, true);
                        loop_->srv_->thread(worker).post_task_reserved_quiet(
                            loop_->self_->id(), Task{client_, storage_->ids[i], shard, state},
                            loop_->self_->sig());
                        consume(worker);
                        loop_->touch_worker(worker);
                    }
                } else {
                    const uint32_t worker = loop_->srv_->worker_of_shard(op.shard);
                    if (loop_->wb_group_policy())
                        wblat::route(*client_, op, storage_->ids[i], worker);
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
                // ordinary completion wake in both modes of submission.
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
                wblat::route(*client_, client_->rob().at(task.op_id), task.op_id, worker,
                             task.scatter != nullptr);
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

    [[gnu::always_inline]] void touch_worker(uint32_t worker) {
        if (touched_[worker]) return;
        touched_[worker] = true;
        touched_list_[ntouched_++] = worker;
    }

    // Before a write is published, for the reads over several keys that come behind it: they wait for it if
    // they touch one of its keys (own_writes_open). With local reads the parser has it on record already
    // (read_local_parse.inc). In strict order a reply waits for what it shows.
    [[gnu::always_inline]] void note_write(const Client& client, const Op& op) {
#if TOMO_STRICT_BUILD
        (void)client, (void)op;
#else
        if (OpenWrites* open = client.rob().open_writes(); __builtin_expect(open != nullptr, false))
            xshard_note_write(*open, *srv_, client, op);
#endif
    }

    // Dispatch a prepared atomic write on its connection's IO worker. Requires nonempty
    // valid shard routing, an unpublished current ROB slot, and zero dispatch_needed_ entries.
    // Check every owner inbox before attaching state and publishing the group/ROB entry;
    // then release-post one ordered bundle per owner and defer their wakes to the parse tail.
    // Capacity refusal abandons unpublished scatter state and restores scratch to zero.
    // After publication a refused post or inconsistent shard total is an invariant abort.
    /* TOMO_TOOL_FUNCTION dispatch_atomic_scatter */
    __attribute__((noinline)) bool /* TOMO_TOOL_BIND dispatch_atomic_scatter */
    dispatch_atomic_scatter(Client* c, Op& op, const ScatterDispatch& dispatch,
                            const ScatterRoom& room) {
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
            // This producer has neither posted nor changed reservations or
            // older demand since prepare. Recheck a new lane or larger bundle.
            if (!room.covers(tid, needed[tid]) &&
                self_->fresh_task_slots(srv_->thread(tid)) < needed[tid]) {
                self_->task_line().refused.assign(needed, srv_->nthreads());
                // The only retry exit: no ROB publication or group count yet. Clear every
                // touched owner before abandoning, including those after the refusing owner.
                for (uint32_t q = 0; q < nparticipants; ++q) needed[participants[q]] = 0;
                xshard_abandon_unpublished(dispatch.state, scatter_pool_, self_id);
                return false;
            }
        }
        const uint64_t op_id = c->rob().dispatch_id();
        op.attach_scatter_state(dispatch.state);
        note_write(*c, op);
        if (wb_group_policy())
            for (uint32_t p = 0; p < nparticipants; ++p)
                wblat::route(*c, op, op_id, participants[p], true);
#if TOMO_STRICT_BUILD
        order::publish_nb(*c, op, dispatch.barrier, srv_->atomic_snapshot());
#endif
        c->atomic_group_started();
        c->rob().publish();
        // Equal counts mean each route was the first for its owner. The route
        // array is already the ordered bundle list, with one task per bundle.
        // Keep the same preflight, publication, age sample and folded wake.
        if (nparticipants == nshards) {
            for (uint32_t p = 0; p < nparticipants; ++p) needed[participants[p]] = 0;
            for (uint32_t i = 0; i < nshards; ++i) {
                const auto [tid, sid] = routes[i];
                const Task task{c, op_id, sid, dispatch.state};
                if (!srv_->thread(tid).post_task_quiet(self_id, task, self_->sig())) std::abort();
                touch_worker(tid);
            }
            return true;
        }
        // Only repeated owners need a permutation and a separate array of tasks.
        static_assert(std::is_trivially_destructible_v<Task>);
        auto* posts = static_cast<Task*>(__builtin_alloca(sizeof(Task) * nshards));
        auto* participant_begin =
            static_cast<uint32_t*>(__builtin_alloca(sizeof(uint32_t) * nparticipants));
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
        if ((op->argc() == 2 || op->argc() == 3) && op->arg(1).eq_icase("long-yield-diagnostics")) {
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
    // For a frame that needs its older commands executed, not finished. A finished one announces
    // itself. One that has run and waits for the log (OpState::AofWait) does so only for a
    // connection that asked, and the request must be visible before the look that relies on it:
    // the first refusal asks and looks once more, the next one waits.
    [[gnu::cold, gnu::noinline]] DispatchResult wait_executed(Client& c) {
        if (!srv_->aof().configured() || c.wants_executed()) return DispatchResult::Waits;
        c.want_executed();
        return DispatchResult::Progress;
    }
#if TOMO_STRICT_BUILD
    // The last of these waits is for other connections' writes, and it rings the worker only.
    [[gnu::cold, gnu::noinline]] DispatchResult wait_performed(Client& c) {
        const auto result = wait_executed(c);
        return result == DispatchResult::Waits ? DispatchResult::WaitsInWalk : result;
    }
#endif
    template <bool HasTls, bool kEp, bool Fused>
    [[gnu::noinline]] uint32_t strict_serve();
    // Serve what the log covers (AofManager::hold_replies): the cut through this pass's finished
    // replies, then strict_serve up to each client's limit.
    template <bool HasTls, bool kEp, bool Fused>
    [[gnu::noinline]] uint32_t aof_serve();
    uint32_t aof_gate_replies();
    uint64_t aof_reply_limit(const Client& client) const;
    bool aof_shows_uncovered(Client& client) const;  // for the serve inside a busy script
    void aof_reopen_replies();                       // AOF is being turned off
    [[gnu::cold, gnu::noinline]] DispatchResult strict_script_busy_parse(Client* c);
    [[gnu::always_inline]] DispatchResult script_busy_parse_entry(Client* c) {
        if (strict_order_ && !kStrictBuild) return strict_script_busy_parse(c);
        return script_busy_parse(c);
    }
    [[gnu::noinline]] PubSubStartResult pubsub_start_publish_chained(Client* client, Op& op);
    void strict_tracking_send(const std::shared_ptr<PubSubNotificationChain>& chain);
    void strict_tracking_flush(ClimonIoMask targets,
                               const std::shared_ptr<PubSubNotificationChain>& chain,
                               bool forwarded = false);
    void strict_tracking_done(const std::shared_ptr<PubSubNotificationChain>& chain);

    template <bool NoBorrow, uint32_t BatchOps>
    [[gnu::noinline]] DispatchResult strict_dispatch(Client* c);
    template <bool NoBorrow, uint32_t BatchOps>
    [[gnu::noinline]] DispatchResult r7_strict_dispatch(Client* c);

    template <bool NoBorrow, uint32_t BatchOps = 0>
    [[gnu::always_inline]] DispatchResult parse_entry(Client* c) {
        if (strict_order_) return strict_dispatch<NoBorrow, BatchOps>(c);
        return parse_and_dispatch<NoBorrow, BatchOps>(c);
    }
    template <bool NoBorrow, uint32_t BatchOps = 0>
    [[gnu::always_inline]] DispatchResult r7_parse_entry(Client* c) {
        if (strict_order_) return r7_strict_dispatch<NoBorrow, BatchOps>(c);
        return r7_parse_and_dispatch<NoBorrow, BatchOps>(c);
    }

    /* TOMO_TOOL_FUNCTION parse_and_dispatch */
    template <bool NoBorrow, uint32_t BatchOps = 0, bool Strict = false>
    DispatchResult /* TOMO_TOOL_BIND parse_and_dispatch */ parse_and_dispatch(Client* c) {
        if (__builtin_expect(c->capacity_wait(), false) &&
            (!capacity_turn_ || capacity_turn_->client != c))
            return DispatchResult::NeedInput;
        Server::DispatchPass admission(*srv_, self_->id());
        const auto& controls = admission.controls();
        // While any thread's script is past busy-reply-threshold every thread
        // answers through the restricted busy parser (BUSY / allow-busy commands only).
        if (__builtin_expect(script_busy_active_, false) ||
            __builtin_expect(script_busy_global_->load(std::memory_order_relaxed) != 0, false)) {
            c->discard_parked_head();
            if constexpr (Strict && !kStrictBuild)
                return strict_script_busy_parse(c);
            else
                return script_busy_parse(c);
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
        }
        Rob<kRobWindow>& rob = c->rob();
        wblat::GroupScope wb_group(*c, wb_group_policy());
        LoopSignals& sig = self_->sig();
        const uint32_t pass_rpos = conn.rpos();
        const char* const pass_rbuf = conn.rbuf();
        PassVisit visit(*c, kRobWindow - rob.in_flight());
        limit_wait_visit(c, visit);
        const uint32_t pass_rlen = visit.limit;
        const uint32_t self_id = self_->id();
        auto& costs = *srv_->reorder_learning();
        auto& cost_hints = costs.workers[self_id].hints;
        auto task_free_slots = [&](ThreadCtx& owner) { return self_->fresh_task_slots(owner); };
        auto post_task_quiet = [&](ThreadCtx& owner, const Task& task) {
            if (wb_group_policy())
                wblat::route(*c, rob.at(task.op_id), task.op_id, owner.id(),
                             task.scatter != nullptr);
            return owner.post_task_quiet(self_id, task, sig);
        };
        DispatchResult result = DispatchResult::Progress;
        // Every wait for the connection's own older commands ends the pass through here. After a
        // frame was taken the pass is progress, and the next one gives this answer.
        const auto wait_older = [&](DispatchResult why) {
            if (conn.rpos() == pass_rpos) result = why;
        };
        const bool bounded_output = refresh_output_limit(conn).hard_bytes != 0;
        const uint64_t output_begin = bounded_output ? rob.dispatch_id() : 0;
        bool rotated = false;
        bool head_candidate = !bounded_output;  // only the first unbounded dispatch can be direct
        // Rotate after a request at a window of staged inline buffers. A peer
        // that writes its entire request stream before reading must still be
        // able to feed the oldest command. Shared notifications belong to
        // this IO's scheduler, never to an individual subscriber's omem.
        const bool output_pressure = conn.staged_output_bytes() >= kRobWindow * kWbufInline ||
                                     (controls.live.notify_events && notify_backlog_full());
        // CQ intake and parsing may straddle a completed control command.
        // Refresh before choosing either the clean or observing handlers.
        refresh_notify_config();
        if (__builtin_expect(srv_->climon_armed() != climon_armed_cached_ || climon_pause_armed(),
                             false))
            climon_refresh_armed();
        if (__builtin_expect(notify_config_version_ != controls.live.version ||
                                 (climon_armed_cached_ & ~kClimonRefreshPending) != controls.armed,
                             false))
            return DispatchResult::Progress;
        const uint8_t security_flags = controls.security;
        const bool auth_required = (security_flags & Server::kSecurityAuth) != 0;
        const bool acl_active = (security_flags & Server::kSecurityAcl) != 0;
        const bool notify_armed =
            controls.live.notify_events || controls.live.save_armed || controls.armed;
        const uint64_t pass_max_bulk_len = controls.live.proto_max_bulk_len;
        const bool default_bulk_limit = pass_max_bulk_len == 512ull * 1024 * 1024;
        // IoDrain waits for this whole parse/post pass before opening ExDrain. A task whose
        // owner was sampled here therefore reaches that owner before it can acknowledge.
        const bool lb_pause_this_pass = lb_parse_paused([&] { return c->id(); });
        if (__builtin_expect(lb_pause_this_pass, false)) {
#ifdef TOMO_LB_STALL_DEBUG
            srv_->lb_debug_park(self_id, pass_rlen - pass_rpos);
#endif
            return result;
        }
        // Idle can become a drain while parsing, but that drain cannot commit until this IO's
        // later ACK. A paused sample remains conservative through completion. All per-frame
        // map stamping, demotion and dispatch gates use this same decision; no mixed-stage
        // stamp can escape. The coordinator connection below retains its immediate live gate.
        const bool boundary_pause_this_pass = boundary_dispatch_paused();
        // This IO's own latch on a sealed shard. It cannot change inside a pass, and it shares the
        // one test below that every frame already takes before its first effect.
        const bool sealed_this_pass = srv_->handoff_sealed(self_id);
        const bool gated_this_pass = boundary_pause_this_pass | sealed_this_pass;
        // ONE epoch for the whole parse pass, not one per op. Monotonicity needs the stamps to be
        // non-decreasing along the connection, not distinct: every op this pass parses may share
        // the pass's cut, and the next pass's cut is >= this one because the sequence only moves
        // forward. The freshness floor survives the fold -- the pass starts after the bytes it
        // parses arrived, so no read is ever older than its own arrival, which is what keeps the
        // disjoint-window case (a writer's reply fully precedes the reader's send) correct.
        // EXEC and scripts remain atomic at --atomic 0, including groups admitted after this
        // pass begins. Their future versions must be excluded even if tracking is idle now.
        uint64_t pass_read_cut = srv_->atomic_snapshot();
        // A command that looks at the newest state can have found more than the watermark covers. Then the
        // first read of this pass takes it there.
        bool read_cut_behind = !kStrictBuild && c->seen() > pass_read_cut;
        const auto cover_seen = [&] {
            srv_->atomic_commit_reach(c->seen());
            pass_read_cut = srv_->atomic_snapshot();
            read_cut_behind = false;
        };
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if constexpr (Strict && !kStrictBuild)
            if (test_strict_after_cut_) test_strict_after_cut_();
#endif
        bool pass_hold = false;
        uint8_t pass_hold_bucket = 0;
        uint64_t pass_hold_end = 0;
        uint64_t pass_hold_begun = UINT64_MAX;  // where a hold that this pass took begins
        [[maybe_unused]] bool read_local_batch = false;
        auto begin_hold = [&](uint64_t id) {
            auto& hold = rob.plain_hold();
            if (hold.b_slot == PlainReadHold::kNone) pass_hold_begun = id;
            pass_read_cut = scatter_pool_.plain_hold_begin(
                *srv_, hold, pass_read_cut, static_cast<uint16_t>(id), pass_hold_bucket, self_id);
            pass_hold_end = pass_hold_begun != UINT64_MAX ? pass_hold_begun : hold.b_end;
            pass_hold = true;
        };
        auto prepare_direct = [&](Op& op) {
            head_candidate = false;
            if (rob.in_flight() == 0 && c->nothing_to_write()) {
                auto& fb = c->fill_buf();
                op.arm_direct(fb.data(), fb.cap());
            }
        };
        // One exclusive IO visit. Only its owner can change the connection
        // flags, receive block, ROB frontiers or producer credits. No callback
        // or local command may intervene between opening and posting a lane.
        // The first non-point (including partial input) goes to the normal
        // decoder continuation below, with the actual parser result intact.
        struct Decoded {
            Op* op = nullptr;
            const char* err = nullptr;
            uint32_t pos;
            ParseResult result;
            const CommandSpec* spec = nullptr;
        } tail;
        bool stopped = false;
#if !TOMO_STRICT_BUILD && !defined(TOMO_TORNREG_OFF) && !defined(TOMO_TORNREG_PER_READ)
        if constexpr (!NoBorrow && !Strict) {
            if (!read_local_enabled && !gated_this_pass && !notify_armed && !security_flags &&
                default_bulk_limit && !bounded_output && !output_pressure &&
                !conn.inline_scanned() && !conn.multi_open() && !conn.subscriber_mode() &&
                !conn.blocked() && !conn.has_atomic_group_io() && !conn.scatter_barrier() &&
                !conn.barrier_held_by(BarrierOwner::Publish) && !conn.parse_backpressure() &&
                !conn.capacity_wait() && !capacity_turn_ && !sig.age_sample_rate &&
#ifdef TOMO_CORE_CONCURRENCY_TEST
                !test_owner_publication_ &&
#endif
                pass_rpos < pass_rlen && id_before(visit.begin, visit.end)) {
                using Lane = decltype(self_->task_line().fresh_run(self_id, 0, 0));
                Lane lanes[kMaxThreads];
                bool open[kMaxThreads]{};
                uint32_t owners[kRobWindow], count = 0;
                const auto flags = conn.op_route_flags();
                const bool group = wb_group_policy();
                const auto flush = rob.flush_id();
                OpenWrites* const writes = rob.open_writes();
                if (read_cut_behind) [[unlikely]]
                    cover_seen();
                uint64_t id = visit.begin;
                uint32_t pos = pass_rpos;
                while (pos < pass_rlen && id_before(id, visit.end) && pass_rbuf[pos] == '*') {
                    if (TOMO_TEST_BLOCKED(parser, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    Op* op = rob.prepare_slot<Fused>(id, flags);
                    if (!op) [[unlikely]] {
                        result = DispatchResult::Error;
                        stopped = true;
                        break;
                    }
                    wblat::prepare(*op);
                    const auto pr =
                        resp_parse_t<false, true>(pass_rbuf, pass_rlen, pos, *op, &tail.err, 0, 0,
                                                  &conn.multibulk_frontier());
                    if (pr != ParseResult::Ok) {
                        tail = {op, tail.err, pos, pr};
                        break;
                    }
                    const auto* spec = TOMO_TEST_BEFORE(parser, command_lookup(op->cmd_name()));
                    if (!plain_point(spec, op->argc()) || !command_arity_ok(*spec, op->argc())) {
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    if (TOMO_TEST_BLOCKED(selection, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    op->spec = spec;
                    op->cost_width = cost::stamped(cost::parsed_width(*op));
                    if (group) wblat::command(*op, *spec);
                    if constexpr (!kSingleDatabase)
                        multidb_stamp(*srv_, *op, conn.session().db_index);
                    if (TOMO_TEST_BLOCKED(hooks, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    if (srv_->aof().failed()) {
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    op->hash = FlatStore::hash_key(op->arg(1));
                    op->shard = srv_->router().shard_of(op->hash);
                    if (TOMO_TEST_BLOCKED(point_commit, !admission.current())) {
                        stopped = true;
                        break;
                    }
                    const auto dst = srv_->worker_of_shard(op->shard);
                    if (!open[dst]) {
                        auto& inbox = srv_->thread(dst).task_line();
                        lanes[dst] = inbox.fresh_run(self_id, self_->task_line().floor(dst),
                                                     uint32_t(visit.end - id));
                        if (lanes[dst].remaining) {
                            open[dst] = true;
                            owners[count++] = dst;
                        }
                    }
                    if (!lanes[dst].append(c, id, -1, nullptr)) [[unlikely]] {
                        // The consumer may have added room. Retry this decoded
                        // frame with the normal fresh check and subscription.
                        tail = {op, tail.err, pos, pr, spec};
                        break;
                    }
                    if (!(spec->flags & CmdFlags::Write)) {
                        if (!pass_hold && id != flush) begin_hold(id);
                        op->set_read_cut(pass_read_cut);
                    } else if (writes) [[unlikely]] {
                        writes->add(
                            flush, id, 1, [&](uint32_t) { return op->hash; },
                            [&] { srv_->atomic_commit_reach(writes->ticket()); });
                    }
                    if constexpr (Fused)
                        if (spec == g_hot_command_specs.set && dst != self_id &&
                            !prebuild::routes.empty())
                            l4prebuild_prepare_set(*op, self_id, dst);
                    if (head_candidate) prepare_direct(*op);
                    wblat::route_first(*op, dst);
                    conn.advance_parse(pos - conn.rpos());
                    ++id;
                }
                if (id != visit.begin) {
                    conn.pin_points(id - 1);
                    rob.publish_points(id);
                    pass_hold_end = id;
                    const auto issued = id - visit.begin;
                    if (visit.pass) visit.pass->used += issued;
                    sig.ops += issued;
                    for (uint32_t i = 0; i < count; ++i) {
                        const auto dst = owners[i];
                        lanes[dst].publish();
                        touch_worker(dst);
                    }
                    mark_active(c);
                }
                if (stopped && result == DispatchResult::Error) force_close_client(c);
                if (stopped && result != DispatchResult::Error && pos != conn.rpos()) {
                    conn.frame_at(pos);
                    if (visit.pass) ++visit.pass->used;
                }
            }
        }
#endif
        // Q gates a visit. Once admitted, the captured bytes and free ROB
        // slots bound this group, including on a resumed capacity turn.
        while (!stopped) {
            if (output_pressure && (conn.rpos() != pass_rpos || rob.dispatch_id() != visit.begin)) {
                rotated = true;
                break;
            }
            if (!conn.has_input(pass_rlen) || !id_before(rob.dispatch_id(), visit.end) ||
                (c->capacity_wait() && !capacity_turn_))
                break;
            // below so live-vs-target remains observable while the dispatch barrier is active.
            // unfinished head must still stop reparsing immediately. Test the private pointer
            // first: all other connections avoid this shared load entirely.
            if (!tail.op &&
                (TOMO_TEST_BLOCKED(parser, !admission.current() || c->scatter_barrier() ||
                                               c->parse_backpressure())))
                break;
            const auto behind_local_mget = [&] {
                return read_local_enabled && rob.local_mget_fence_pending();
            };
            if constexpr (Strict || kStrictBuild)
                if (behind_local_mget()) break;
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
            const bool decoded = tail.op != nullptr;
            Op* op = tail.op;
            bool immediate_stream = false;
            if (!op) {
                if constexpr (Fused) {
                    op = read_local_enabled ? rob.acquire_read_local(conn.op_route_flags())
                                            : rob.acquire<true>(conn.op_route_flags());
                } else {
                    // Unbatched callbacks still use byte replies, including strict dispatch.
                    op = rob.acquire<false>(conn.op_route_flags());
                }
                if (!op) [[unlikely]] {
                    // A full window has a retirement wake. A failed chunk has none.
                    // Still run phase 8 for every older post and its plain read hold.
                    if (!rob.full() && c->has_input()) {
                        force_close_client(c);
                        result = DispatchResult::Error;
                    }
                    break;
                }
                if (bounded_output) op->bind_output(conn.output_account());
                wblat::prepare(*op);
            }
            using DemotionPlan =
                std::conditional_t<Fused, ReadLocalDemotionPlan, EmptyReadLocalDemotionPlan>;
            [[maybe_unused]] std::optional<DemotionPlan> read_local_demotion;
            // A point write can stage its hash without moving any reads.
            // Roll back on every refused attempt, including a partial drain.
            struct StagedWrite {
                Rob<kRobWindow>* target = nullptr;
                ~StagedWrite() {
                    if (target) target->cancel_current_write();
                }
            } staged_write;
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
            // A point needs one lookup. Count every key copied by MGET, including duplicates.
            [[maybe_unused]] uint32_t read_local_lane_demand = 1;
            uint32_t pos = conn.rpos();
            const char* err = nullptr;
            // The authenticated path uses constant-folded parser limits. Pre-AUTH connections
            // use the smaller explicit limits; a nondefault bulk limit selects the bounded parser.
            bool security_check = auth_required && !conn.authenticated();
            ParseResult pr;
            if (tail.op) {
                pos = tail.pos;
                err = tail.err;
                pr = tail.result;
                tail.op = nullptr;
            } else if (__builtin_expect(conn.has_parked_head(), false) &&
                       xshard_restore_head(*srv_, conn, self_id, *op, pos,
                                           security_check ? 0 : pass_max_bulk_len, &err)) {
                pr = err ? ParseResult::Error : ParseResult::Ok;
            } else if (__builtin_expect(conn.has_frame(), false)) {
                pr = conn.rebuild_frame(*op, &err, security_check ? 10 : 1024 * 1024,
                                        security_check ? 16384 : pass_max_bulk_len);
            } else if (__builtin_expect(conn.multibulk_pending(), false)) {
                pr = conn.resume_multibulk(pos, *op, &err, security_check ? 10 : 1024 * 1024,
                                           security_check ? 16384 : pass_max_bulk_len, pass_rlen);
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
                if (behind_local_mget()) break;
                conn.advance_parse(pos - conn.rpos());
                continue;
            }
            if (pr == ParseResult::Incomplete) [[unlikely]] {
                if (pos < pass_rlen && pass_rbuf[pos] == '*') conn.suspend_multibulk();
                conn.note_partial(pass_rlen);
                visit.incomplete = true;
                if (pass_rlen == UINT32_MAX) {
                    if (visit.pass) ++visit.pass->used;
                    finish_locally(c, *op, "ERR command exceeds receive buffer limit");
                    conn.advance_parse(pass_rlen - conn.rpos());
                    c->mark_closing();
                    result = DispatchResult::Error;
                    break;
                }
                // No complete frame was consumed in this pass. The buffered tail is deliberately
                // left in place; only a new recv/readability completion may make it actionable.
                if (conn.rpos() == pass_rpos && pass_rlen == conn.rlen())
                    result = DispatchResult::NeedInput;
                break;
            }
            if (visit.pass) ++visit.pass->used;
            if (pr == ParseResult::Error) [[unlikely]] {
                if (behind_local_mget()) break;
                if (op->reply.size())
                    finish_prebuilt(c, *op);
                else {
                    if (auth_required && !conn.authenticated())
                        err = conn.has_frame()
                                  ? resp_preauth_error(conn.frame_data(), conn.frame_size(), 0,
                                                       pass_max_bulk_len, err)
                                  : resp_preauth_error(pass_rbuf, pass_rlen, conn.rpos(),
                                                       pass_max_bulk_len, err);
                    finish_locally(c, *op, err ? err : "ERR protocol error");
                }
                conn.advance_parse(pass_rlen - conn.rpos());
                c->mark_closing();
                result = DispatchResult::Error;
                break;
            }
            // A refusal keeps this exact range ahead of the unparsed suffix.
            const uint32_t consumed = conn.frame_at(pos);

            // Phase 3: validate command grammar, choose handlers, and stamp the database map.
            const CommandSpec* spec =
                decoded ? tail.spec : TOMO_TEST_BEFORE(parser, command_lookup(op->cmd_name()));
            if (TOMO_TEST_BLOCKED(selection, !admission.current())) break;
            if (!spec) [[unlikely]] {
                if (behind_local_mget()) break;
                conn.advance_parse(consumed);
                if (command_is_cross_protocol(*op)) {
                    close_cross_protocol(c);
                    result = DispatchResult::Error;
                    break;
                }
                command_reply_unknown(*op);
                finish_prebuilt(c, *op);
                continue;
            }
            if (!command_arity_ok(*spec, op->argc())) {
                if (behind_local_mget()) break;
                // Routed containers and SLOWLOG keep a broad container bound in the registry so
                // malformed requests are rejected before ACL and MULTI. On this already-taken
                // cold error path, recover Redis's more specific subcommand name/grammar.
                const bool container_reply = command_reply_container_outer_arity(
                    *op, *spec, auth_required && !conn.authenticated());
                // EXEC ends its transaction also when it is refused for its arguments.
                if (__builtin_expect(conn.multi_session() != nullptr, false))
                    multi_exec_refused_entry(*this, conn, spec);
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
            // frame_at keeps these exact bytes for reparse. Only a local
            // candidate can proceed to the classifier behind a queued MGET.
            if (!(spec->flags & (CmdFlags::ReadLocalEligible | CmdFlags::ReadLocalHash)) &&
                behind_local_mget())
                break;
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
                                              !conn.multi_open() &&
                                              (!Strict || !conn.multi_session()) &&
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
            op->cost_width = cost::stamped(cost::parsed_width(*op));
            if (wb_group_policy()) wblat::command(*op, *spec);
            auto arm_broad = [this](Client* client) { barrier_arm(client, BarrierOwner::Broad); };
            BroadOrderPublication<!Strict || kStrictBuild, decltype(arm_broad)> broad_order(
                arm_broad);
            if constexpr (!Strict || kStrictBuild) {
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
                // One predictable test of the already-hot barrier field. The
                // keyed path never scans the ROB, including while publications wait.
                if (__builtin_expect(c->barrier_held_by(BarrierOwner::Publish), false) &&
                    !command_is_publish(*op)) {
                    wait_older(DispatchResult::Waits);
                    break;
                }
                if (__builtin_expect(command_is_broad_admission(*op), false)) {
#if TOMO_STRICT_BUILD
                    if (!strict_older_writes_performed(*c)) {
                        wait_older(wait_performed(*c));
                        break;
                    }
#endif
                    // A broad route conflicts with the entire older prefix, including
                    // local reads and unbarriered scatters. Wait before hooks, snapshot
                    // capture or demotion; owner queue order alone is insufficient.
                    // Completion is enough: replies need not have been flushed.
                    if (command_is_publish(*op)) {
                        // Only older non-publishes order this channel-home FIFO.
                        if (!broad_all_finished<true>(rob)) {
                            wait_older(wait_executed(*c));
                            break;
                        }
                    } else {
                        if (!broad_all_finished(rob)) {
                            wait_older(wait_executed(*c));
                            break;
                        }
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
                if (boundary_pause_this_pass && !multidb_dispatch_allowed(*srv_, *c)) {
                    c->set_boundary_backpressure(true);
                    break;
                }
                multidb_stamp(*srv_, *op, conn.session().db_index);
            }
            // Phase 4: plan local-read admission/demotion before any stateful command hooks.
            if constexpr (Fused)
                if (read_local_enabled && TOMO_TEST_BLOCKED(local_read, !admission.current()))
                    break;
#include "read_local_parse.inc"
            if constexpr (Fused) {
                if (read_local_demotion && read_local_demotion->active() &&
                    read_local_demotion->partial()) {
                    if (__builtin_expect(boundary_pause_this_pass, false) &&
                        !multidb_dispatch_allowed(*srv_, *c)) {
                        c->set_boundary_backpressure(true);
                        break;
                    }
                    // Only older, already-admitted reads are published here. The current frame is
                    // crossed MONITOR/tracking or ACL, so it can be reparsed after the bounded wave
                    // without replaying stateful hooks.
                    read_local_demotion->commit_reads();
                    break;
                }
            }
            if (__builtin_expect(gated_this_pass, false) &&
                ((boundary_pause_this_pass && !multidb_dispatch_allowed(*srv_, *c)) ||
                 (sealed_this_pass && !handoff_admits(*c, *op)))) {
                // No ordinary request may create IO-local fanout or executor work after the first
                // drain acknowledgement, and none that could touch a sealed shard after the latch.
                // Keep the framed head unpublished. Its pin keeps younger frames behind it without
                // a ROB barrier.
                c->set_boundary_backpressure(true);
                break;
            }
            if (TOMO_TEST_BLOCKED(hooks, !admission.current())) break;
            // Phase 5: apply security/persistence gates and lower transactions and IO commands.
            // reparse this frame; the armed gate keys its receipt by ROB number.
            if (__builtin_expect(notify_armed, false)) {
                if (__builtin_expect(climon_armed_gate(c, *op), false)) {
                    if (rob.dispatch_id() == visit.begin && held_at_gate(c)) result = DispatchResult::Held;
                    break;
                }
                // A tracked read is on record now, so whoever changes its keys finds it. What was
                // announced before is shown (notify_shown_first), and this cut covers it.
                if (climon_local_trackers_ != 0) pass_read_cut = srv_->atomic_snapshot();
            }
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
                // Tasks. Non-point routes may touch any key, so move every unresolved local read
                // before any of their lowering paths can publish.
                if (read_local_enabled && read_local_commit_before_lowering) {
                    if (read_local_demotion->active() && !read_local_write_hazard) {
                        rob.extend_current_read_local_owner();
                    }
                    read_local_demotion->commit_reads();
                }
            }
            // A RESP2 subscriber may open no transaction: the subscriber check below refuses it.
            if ((__builtin_expect((spec->flags & CmdFlags::Transaction) != 0, false) &&
                 (!conn.subscriber_mode() || op->resp3() || conn.multi_open())) ||
                __builtin_expect(conn.multi_open(), false)) {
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
                    if (spec->verb() == CommandVerb::Exec && !rob.quiesced() &&
                        (notify_config_armed_ ||
                         (srv_->climon_armed() & Server::kClimonTracking))) {
                        note_strict_wait(StrictOrderEvent::Publish);
                        wait_older(DispatchResult::Waits);
                        break;
                    }
                }
#if TOMO_STRICT_BUILD
#ifndef TOMO_STRICT3_EXEC_NO_WAIT
                if (spec->verb() == CommandVerb::Exec && multi_session_writes(conn) &&
                    !strict_older_writes_performed(conn)) {
                    wait_older(wait_performed(conn));
                    break;
                }
#endif
#endif
                const bool adding_watch = spec->verb() == CommandVerb::Watch;
                if (multi_dispatch_entry(*this, conn, *op, consumed)) {
                    // The Exec barrier is acquired only on a successful post.
                    // WatchAdd keeps the session list until a later reset.
                    if (conn.barrier_held_by(BarrierOwner::Exec) && !adding_watch)
                        conn.release_watch_list();
                    continue;
                }
            }
            const bool config_scatter =
                (spec->flags & CmdFlags::ConfigRoute) && command_config_routes_all_shards(*op);

            // RESP2 enters subscribed mode after its first subscription acknowledgement. Only the
            // Redis subscriber command set is legal until the last subscription is removed.
            const bool subscriber_mode = __builtin_expect(c->subscriber_mode(), false);
            if (subscriber_mode) {
                if (spec->verb() == CommandVerb::Reset) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    climon_reset_client(c, *op);
                    pubsub_start_reset(c, *op);
                    sig.ops++;
                    mark_active(c);
                    break;
                }
                if (op->resp3()) goto subscriber_checks_done;
                const bool subscription_control = spec->verb() >= CommandVerb::Subscribe &&
                                                  spec->verb() <= CommandVerb::Sunsubscribe;
                if (spec->verb() == CommandVerb::Ping) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    pubsub_reply_ping(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
                if (!subscription_control && spec->verb() != CommandVerb::Quit) {
                    conn.advance_parse(consumed);
                    self_->note_command(spec->id);
                    pubsub_reply_restricted(*op);
                    finish_prebuilt(c, *op);
                    continue;
                }
            }
        subscriber_checks_done:
#if TOMO_STRICT_BUILD
            /* TOMO_TOOL_R7 reader */ if (strict_read_dispatch_entry(*this, conn, *op, consumed))
                continue; /* TOMO_TOOL_END reader */
#endif
            if (spec->flags & CmdFlags::PubSub) {
                if constexpr (Strict) {
#ifndef TOMO_STRICT_NC_PUBLISH
                    const bool publish = (spec->flags & CmdFlags::Publish) != 0;
                    if (publish && (notify_config_armed_ ||
                                    (srv_->climon_armed() & Server::kClimonTracking))) {
                        if (!rob.quiesced()) {
                            note_strict_wait(StrictOrderEvent::Publish);
                            wait_older(DispatchResult::Waits);
                            break;  // Retirement runs in this IO's serve phase.
                        }
                        conn.advance_parse(consumed);
                        self_->note_command(spec->id);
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
                // A FUNCTION form that logs also waits while the log has no room, as an owner's
                // commands do.
                if (__builtin_expect((spec->flags & CmdFlags::OrderedLocal) != 0, false)) {
                    if (rob.in_flight() != 0) {
                        wait_older(DispatchResult::Waits);
                        break;
                    }
                    // Nobody announces to a connection that the log has room again: it stays in
                    // the walk and asks once more in the next pass.
                    if (srv_->aof().configured() && function_logs(*op) &&
                        srv_->aof().holds_command())
                        break;
                }
                // SAVE and a saving SHUTDOWN wait out a client move that can no longer be withdrawn.
                if (__builtin_expect((spec->flags & CmdFlags::Admin) != 0, false) &&
                    server_tail_capture_waits(*srv_, *op))
                    break;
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
                    if (op->argc() == 3 && op->arg(1).eq_icase("sleep") && !rob.quiesced()) {
                        wait_older(DispatchResult::Waits);
                        break;
                    }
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
                // An ACL change that waits for the commands under way has armed its barrier;
                // the last result finishes the slot (climon_fence_begin).
                if (!(acl_command && c->barrier_held_by(BarrierOwner::Climon)))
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
                               (spec->flags & CmdFlags::StreamRoute) &&
                               !blocking_wants_dispatch(*op);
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
                        (__builtin_expect(!(spec->flags & CmdFlags::Blocking) || immediate_stream,
                                          true))) {
                        if (read_cut_behind) [[unlikely]]
                            cover_seen();
                        if (__builtin_expect(
#ifdef TOMO_TORNREG_PER_READ
                                true,
#else
                            !pass_hold,
#endif
                                false) &&
                            (rob.in_flight() != 0 || (spec->flags & CmdFlags::YieldEligible)))
                            [[unlikely]] {
                            begin_hold(rob.dispatch_id());
                        }
                        op->set_read_cut(pass_read_cut);
                        if (immediate_stream) srv_->s1a_note(self_id, 0);
                    }
            }

            if (spec->flags & CmdFlags::Blocking) [[unlikely]] {
                // Only forms that may park need blocking lowering and its connection barrier.
                if (immediate_stream) goto nonblocking_dispatch;
                // A blocking command is a connection barrier, including against older frames.
                // Waiting to issue it until the ROB head preserves same-connection program order
                // without teaching the owner registry about younger operations.
                if (rob.in_flight() != 0) {
                    wait_older(DispatchResult::Waits);
                    break;
                }
                if (read_cut_behind) [[unlikely]]
                    cover_seen();  // XREAD takes the watermark for its cut
                BlockingDispatch dispatch;
                const BlockingPrepare prepared =
                    blocking_prepare(*srv_, *c, *op, rob.dispatch_id(), dispatch);
                if (prepared == BlockingPrepare::Error) {
                    conn.advance_parse(consumed);
                    finish_prebuilt(c, *op);
                    continue;
                }
                pass_fanout(dispatch.nshards);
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
                    self_->task_line().refused.assign(needed, srv_->nthreads());
                    blocking_destroy_unpublished(dispatch.state);
                    capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                    break;
                }
                if (TOMO_TEST_BLOCKED(registration, !admission.current())) {
                    blocking_destroy_unpublished(dispatch.state);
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
                // A unit has no tasks of its own (BlockingState::unit). Refused, it is tried again in every pass.
                if (!dispatch.nshards) (void)capacity_resume_move(c);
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
                                op->arm_direct(fb.data(), fb.cap());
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
                scatter_dispatch.by_worker = true;
                ScatterRoom preflight;
                auto scatter_prepared =
                    xshard_prepare_head(*srv_, conn, *op, scatter_pool_, self_id, scatter_dispatch,
                                        consumed, preflight);
                if (TOMO_TEST_BLOCKED(scatter_commit, !admission.current())) {
                    if (scatter_prepared == ScatterPrepare::Ready)
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                    if (preflight.full) self_->task_line().refused = {};
                    c->discard_parked_head();
                    break;
                }
                if (preflight.full) {
                    capacity_wait_join(c);
                    break;
                }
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
                if (scatter_prepared == ScatterPrepare::PrefixWait) [[unlikely]] {
                    wait_older(wait_executed(
                        *c));  // a read of several keys needs no more (own_writes_open)
                    break;
                }
                if (scatter_prepared == ScatterPrepare::Backpressure) [[unlikely]] {
                    // Keep this frame pinned and retry it when a window slot retires. TCP framing
                    // naturally keeps younger frames behind it; no ROB-quiescence barrier is needed.
#if !TOMO_STRICT_BUILD
                    // The line alone pins a refused read. The active walk's script and
                    // group backpressure check would also hold it for a group barrier.
                    if (scatter_dispatch.read_admission) {
                        capacity_wait_join(c, false, false, atomic_window::Wait::Read);
                        break;
                    }
#endif
                    c->set_atomic_backpressure(true);
                    if (!srv_->atomic_can_admit(self_id, scatter_dispatch.force_admission))
                        capacity_wait_join(c);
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
                    // Wait for the ROB head before starting the scatter, keep its frame pinned while
                    // waiting, and arm the barrier against younger frames after publication. Plain
                    // single-wave scatters such as MGET, MSET/DEL groups and direct RENAME post every
                    // task from this IO and do not need this barrier.
                    if (scatter_dispatch.barrier && rob.in_flight() != 0) [[unlikely]] {
                        xshard_abandon_unpublished(scatter_dispatch.state, scatter_pool_, self_id);
                        wait_older(DispatchResult::Waits);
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
                            // The same uninterrupted producer as dispatch_atomic_scatter.
                            if (!preflight.covers(tid, needed[tid]) &&
                                task_free_slots(srv_->thread(tid)) < needed[tid]) {
                                room = false;
                                break;
                            }
                        }
                        if (!room) self_->task_line().refused.assign(needed, srv_->nthreads());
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
                        if (spec->flags & CmdFlags::Write) note_write(*c, *op);
#if TOMO_STRICT_BUILD
                        if constexpr (Fused)
                            if (scatter_dispatch.barrier) order::mark_barrier(*op);
                        // PFCOUNT's SnapshotWrite is a cache refresh, not an order write.
                        /* TOMO_TOOL_R7 salt */ TOMO_ASSERT(
                            scatter_dispatch.barrier ||
                            !(spec->flags & CmdFlags::Write)); /* TOMO_TOOL_END salt */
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

                    if (!dispatch_atomic_scatter(c, *op, scatter_dispatch, preflight)) {
                        capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                        break;
                    }
                    self_->note_command(
                        spec->id);  // one public command, not one count per shard task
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
                if (!command_prepare_scan_route(*srv_, *op, self_->id(), c->id(), c)) {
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
            if (TOMO_TEST_BLOCKED(point_commit, !admission.current())) break;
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
                                auto& fb = c->fill_buf();
                                op->arm_direct(fb.data(), fb.cap());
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
                            // Room was proved by local_read_lane_has_room()
                            // above for this very op (run extension at the top of the frame, run head
                            // in the gate chain); nothing between there and here consumes lane room.
                            fused_executor_->enqueue_local_read(c, op_id, read_local_lane_demand);
                            conn.advance_parse(consumed);
                            sig.ops++;
                            mark_active(c);
                            read_local_batch = !read_local_mget_candidate;
                            if constexpr (Strict || kStrictBuild)
                                if (read_local_mget_candidate) break;
                            continue;
                        }
                    }
                }
            }

            // Phase 7. Reserve before assigning a direct region, prebuilding
            // an owner value, stamping a strict ticket or publishing the ROB.
            const uint32_t worker_id = srv_->worker_of_shard(op->shard);
            ThreadCtx& worker = srv_->thread(worker_id);
            bool demotion_reserved = false;
            if constexpr (Fused)
                demotion_reserved = read_local_demotion && read_local_demotion->current_reserved();
            if (!demotion_reserved && !self_->reserve_fresh_task(worker)) {
                self_->task_line().refused.set(worker_id, 1);
                op->disarm_direct();
                if ((pos == pass_rlen || rob.dispatch_id() + 1 == visit.end) &&
                    worker_id != self_id && !self_->task_line().floor(worker_id) &&
                    !worker.task_free_slots(self_id) && op->wb_class != wblat::Heavy) {
                    const auto& slow = srv_->wb_group_thread(worker_id)->slow;
                    const auto starts = slow.starts.load(std::memory_order_acquire);
                    const auto cell = cost::shape(*op);
                    if (!slow.running.load(std::memory_order_acquire) &&
                        !cost_hints.late(worker_id, cell))
                        wb_group.room = {worker_id, unsigned(op->shard), cell,
                                         starts,    srv_->lb_epoch(),    srv_->dispatch_version()};
                }
                capacity_wait_join(c);  // BUGS9: ordered retry (capacity_wait.inc)
                break;
            }
            if constexpr (Fused) {
                if (spec->id == g_hot_command_specs.set->id && !prebuild::routes.empty() &&
                    worker_id != self_id && !read_local_enabled)
                    l4prebuild_prepare_set(*op, self_id, worker_id);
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
                prepare_direct(*op);
            }
            if (!demotion_reserved) wblat::route_first(*op, worker_id);
            if (spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) note_write(*c, *op);
            Task t{c, rob.dispatch_id(), -1, nullptr};
#if TOMO_STRICT_BUILD
            if constexpr (Fused) order::publish_nb(*c, *op, false, srv_->atomic_snapshot());
#endif
            rob.publish();
            if (demotion_reserved) {
                if constexpr (Fused) read_local_demotion->post_current(t, worker_id);
            } else {
                worker.post_task_reserved_quiet(self_id, t, sig);
            }
            pass_hold_end = rob.dispatch_id();
#ifdef TOMO_CORE_CONCURRENCY_TEST
            if (test_owner_publication_) test_owner_publication_(t);
#endif
            if constexpr (Fused) {
                // A retry may still take the local lane. Charge only a committed post.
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
            touch_worker(worker_id);
            mark_active(c);
        }
        {
            // Phase 8: notify each touched owner once and finish the pass fingerprint.
            // A read is refused after it has taken its hold. If nothing was dispatched under a new
            // hold, the hold goes at once: only the retirement of a command would give it back
            // later. A FLUSH waits for every hold from before its ticket, and the refused read
            // may be waiting for that very FLUSH.
            if (pass_hold_end == pass_hold_begun)
                scatter_pool_.plain_hold_drop(*srv_, rob.plain_hold(), pass_hold_bucket, self_id);
            else if (pass_hold)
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
        if (bounded_output &&
            conn.output_turn(rob.dispatch_id() - output_begin, rotated && conn.rpos() < pass_rlen))
            enqueue_serve(c);
#if TOMO_STRICT_BUILD
        // A frame that waits until older commands of its connection are finished or retired. The walk
        // asks for that (strict_order_still_held), so the connection stays in it.
        if (conn.strict_order_parked()) wait_older(DispatchResult::WaitsInWalk);
#endif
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

    // work and no sampling state. The parse paths' calls are empty.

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
        if (__builtin_expect(c->scatter_barrier() || c->barrier_held_by(BarrierOwner::Publish),
                             false))
            srv_->note_barrier_overlap();
        c->barrier_acquire(who);
    }

    // Through the sink, like every handler: the Op of a connection with an output limit is bound to
    // its account, and bytes written past the sink were given back at the send without ever having
    // been charged (abort in output_limit::Account::give; SUBSCRIBE and one unknown command did it).
    void finish_locally(Client* c, Op& op, const char* err) {
        reply_err(op.sink(), err);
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
    // cancel, TLS shutdown, ::shutdown of the socket) runs once and would be skipped.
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

    // Nobody here visits this connection any more: it moves away or ends.
    void walk_forget(Client* c) {
        if (c->in_active()) {
            c->set_in_active(false);
            active_.erase(c);
        }
        turns_.leave(c);
    }

    // Commands of this connection have finished. The list of replies serves them. The walk has to look
    // only if something waits for that, as most connections have nothing that does. TLS has its own ways.
    void completed(Client* c) {
        if (c->held_up() || (tls_context_ && c->is_tls())) mark_active(c);
    }

    // ---- inbound: workers telling us a client has completed ops -----------------------------------
    // Inbound from workers: "ops are Done" -- the claimed-post fallback for a conn with no
    // ready-mask slot. Either way the answer is the same: it is served, and see completed().
    /* TOMO_TOOL_FUNCTION sweep */
    template <bool HasUnix, bool HasTls, bool kEp, bool Fused = false>
    uint32_t /* TOMO_TOOL_BIND sweep */ sweep() {
        uint32_t work = 0;
        if constexpr (HasUnix) work += flush_handoffs();
        if constexpr (Fused) {
            work += service_client_migrations<kEp>() + drain_client_transfers<kEp>(true) +
                    flush_borrow_releases() + flush_ready<HasTls, kEp, true, HasUnix, true>();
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
            // Answered a seal that names it: the borrow is owed here until the shard has settled.
            if (__builtin_expect(r.shard == srv_->handoff_held(self_->id()), false)) {
                shard_seal::Stats::note(srv_->handoff_board().stats.debts_held);
                break;
            }
            ThreadCtx& owner = srv_->thread(srv_->worker_of_shard(r.shard));
            if (owner.post<Door::Release>(*self_, ring_, r) == Posted::Kept) break;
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
            // Take the claim before probing the ROB. A producer that joined the
            // old claim publishes through this exchange. A later one owes a post.
            c->retire_queued().exchange(false, std::memory_order_acq_rel);
            if (c->dead()) return;
            completed(c);
            if (wblat::local && !wblat::local->news(*c, wblat::CompletionNews)) return;
            enqueue_serve(c);  // a posted client is a serve request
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
                    completed(c);
                    if (!wblat::local || wblat::local->news(*c, wblat::CompletionNews)) {
                        enqueue_serve(c);
                    }
                    n++;
                }
            }
        }
        return n + pubsub_work;
    }

    // The same question for a connection behind a barrier: a blocked command, an EXEC, a scatter
    // and so on. Its buffered input cannot run before the barrier goes, and what ends the wait
    // (an answer, the deadline, CLIENT UNBLOCK, a change of the phase, the end of the connection)
    // comes to this IO as a notice of this connection.
    [[gnu::cold, gnu::noinline]] static bool held_quietly(Client& c, bool tls) {
        // These two are released by the walk itself.
        if (c.barrier_held_by(BarrierOwner::Debug) || c.barrier_held_by(BarrierOwner::BusyEscape))
            return false;
        // A dormant reply group is served by the notice of the command it waits for.
        if (c.parse_backpressure() || (c.serve_pending() && !c.wb_dormant())) return false;
        // The receive must stay armed, or nobody sees the peer go. Without room it cannot be.
        if (!c.recv_armed() && (tls || c.receive_room())) return false;
#if TOMO_STRICT_BUILD
        if (c.strict_order_parked()) return false;
#endif
        if (!c.blocked()) return !c.rob().quiesced();
        // The next step of a blocked command can be refused (full lanes, for example). It is tried
        // again in every pass, because no owner will announce anything. A turn in line will.
        return c.capacity_wait() || !blocking_resume_owed(c);
    }

    // The walk has nothing to do for this connection until something arrives. A completion, input,
    // the end of a send, the turn of a frame that waits in line and the end of a pause each bring it
    // back, so it need not be looked at in every pass until then.
    [[gnu::always_inline]] static bool only_waits(Client& c, bool more_input, bool unread,
                                                  DispatchResult result, bool tls) {
        // Output goes on without the walk: the completion of a send, or the edge of a socket that has
        // room again, sends the rest. Through TLS some of it moves only with a visit.
        if (c.closing() || (tls && !c.nothing_to_write())) return false;
        if (c.blocked() || c.scatter_barrier()) return !unread && held_quietly(c, tls);
        // The rest of a full window cannot run before a completion, nor can a frame that waits for
        // the commands before it.
        const bool paused = result == DispatchResult::Held;
        const bool held = paused || result == DispatchResult::Waits || c.rob().full();
        // A pause can last. Its connections go on listening, or nobody sees their peer go.
        if (!c.recv_armed() && (paused ? c.receive_room() != 0 : !held)) return false;
        const bool parsed = (!more_input || held) && !c.parse_backpressure();
        if (c.wb_dormant()) return parsed;
        // A receive that is not armed can leave decrypted input behind, which only the walk takes. Input
        // that waits behind replies still to be served, here or in the socket, can go on once they are.
        // Nobody announces that: all commands of a full window can have finished already.
        if ((tls && !c.recv_armed()) ||
            (c.serve_pending() && (tls || c.has_input() || !c.recv_armed())))
            return false;
#if TOMO_STRICT_BUILD
        if (c.strict_order_parked()) return false;
#endif
        return c.capacity_wait() || (parsed && (paused || !c.rob().quiesced()));
    }

    // One round over the connections. A pass bounds what it parses, and whoever comes too late for that
    // stands in line (turns_): the next round begins there, first refused, first served. So a pass looks
    // only at those whose turn it is and at those to whom something has happened (active_), however many
    // are connected. The second kind gets everything but a turn: input, retirement and output go on
    // beyond the allowance. docs/design/worker-scheduling.md has the table of what a visit does, and what stands for it
    // while there is none.
    // A body of its own: its inlining must not change that of flush_ready.
    /* TOMO_TOOL_FUNCTION visit_active_rotating */
    template <bool HasTls, bool kEp, bool Fused>
    __attribute__((noinline)) uint32_t visit_active_rotating() {
        uint32_t work = 0;
        auto* pass = pass_requests_local;
        if (!active_.size() && !turns_.size()) return work;
        Server::DispatchPass controls(*srv_, self_->id());
        // Predictions need no more than one look per walk. Every owner writes into this mailbox.
        auto& costs = *srv_->reorder_learning();
        costs.workers[self_->id()].hints.collect(costs.generation());
        WalkRound<Client> round(active_, turns_);
        while (Client* c = round.step([pass] { return pass->offer_fresh(); })) {
            if (pass) ++pass->looks;
            controls.renew();
            const auto charged_before = pass ? pass->used : 0;
            const bool retried = pass && !pass->retried.empty() && pass->retried.contains(c);
            Client& conn = *c;
            DispatchResult dispatch_result = DispatchResult::Progress;
            TlsConn* tls = nullptr;
            if constexpr (HasTls) tls = tls_engine(c);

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
                if (c->blocked() && !retried && capacity_resume_move(c)) {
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
                if (!c->rob().quiesced()) stage_before_next<kEp>(c);
                if (c->rob().quiesced()) c->barrier_release_quiesced();
            }
            if (c->atomic_backpressure())
                script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
            // Success, pre-commit rollback, and synchronous validation refusal all end by publishing
            // Idle. The flag travels with a migrated Client, so this runs on whichever IO owns it
            if (c->boundary_backpressure() && !srv_->handoff_sealed(self_->id()) &&
                (!boundary_dispatch_paused() || multidb_dispatch_allowed(*srv_, *c)))
                c->set_boundary_backpressure(false);
            // An epoll edge and a provided-buffer request both leave
            // the private allocation movable. A direct kernel receive
            // needs its terminal CQE before even a quiescent compaction.
            if (c->rob().quiesced() && (kEp || !conn.recv_armed() ||
                                        (__builtin_expect(msr_on_, false) && conn.msr_armed())))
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

            // Only crossing the parser boundary spends a connection's turn.
            bool refused = pass && std::exchange(pass->deferred_move, false);
            if (!c->closing() && conn.has_input() && !c->scatter_barrier() &&
                !c->parse_backpressure() && !c->capacity_wait() && !retried && !c->rob().full()) {
                if (pass && !pass->offer_fresh())
                    refused = true;
                else {
                    if constexpr (HasTls) {
                        if (c->is_tls())
                            dispatch_result = parse_entry < true,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                        else
                            dispatch_result = parse_entry < false,
                            Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    } else {
                        dispatch_result = parse_entry < false,
                        Fused ? kGenthreadIfidBatchOps : 0 > (c);
                    }
                    work += !parse_waits(dispatch_result);
                }
            }
            const bool had_turn = pass && !refused && pass->used != charged_before;
            if (had_turn) {
                ++pass->fresh_visits;
                pass->fresh = true;
                if (dispatch_result != DispatchResult::Held) turns_.leave(c);
            }

            receive_frontier<kEp>(c, tls);
            if constexpr (!kEp) {
                if constexpr (HasTls) {
                    if (tls && !c->closing() && tls->memory_bio())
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
            const bool stuck =
                (conn.has_input() && c->rob().full()) || (!conn.recv_armed() && !c->closing());

            // NeedInput parks only the read side: the partial bytes stay buffered and a recv is
            // already armed. Unresolved local reads never hold parsing; conflicts reroute them.
            const bool unread =
                (!kEp && conn.msr_held() && conn.receive_room()) ||
                (tls && !conn.recv_armed() && tls->input_pending() && conn.receive_room());
            const bool older = waits_for_older(dispatch_result);
            const bool more_input = (conn.has_input() && !parse_waits(dispatch_result)) || unread;
            const bool tls_output = tls && !c->dead() && !c->output_failed() &&
                                    (tls->output_pending() || c->send_inflight());
            // Whoever stands in line for a turn is not a reason to stay awake by itself (turn_ready).
            receive_work_pending_ |= more_input && !refused && !c->capacity_wait() &&
                                     !c->closing() && !c->rob().full() && !c->scatter_barrier() &&
                                     !c->parse_backpressure() && !boundary_dispatch_paused();
            // A credit stop consumes no readiness edge. An incomplete
            // head has just earned another offer, even without a new CQE.
            // Not one that waits for its older commands: more bytes would not start it.
            if (!conn.recv_armed() && !c->closing() && !c->capacity_wait() && !older &&
                !c->rob().full() && !c->parse_backpressure() && !c->scatter_barrier() &&
                (conn.receive_partial() || (kEp && !tls && conn.receive_room())))
                receive_work_pending_ = true;
            const bool done = c->rob().quiesced() && !more_input && !stuck &&
                              (!tls || (c->nothing_to_write() && !c->serve_pending())) &&
                              !tls_output;
            const bool waits =
                !tls_output && only_waits(*c, more_input, unread, dispatch_result, tls != nullptr);
            if (!round.here(c)) continue;
            if (c->closing()) {
                if (!tls_output && closing_client_ready(c)) {
                    // Both teardown fences need other workers to finish their current passes.
                    // Defer in place: close_client's erase+reinsert retry would revisit this client
                    // forever while this pass holds its own DatabaseWorkScope/ClientWorkScope,
                    // so two closing IOs could each prevent the other's captured epoch from ending.
                    if (!pubsub_disconnect_ready(c) || !client_executor_quiesced(c)) {
                        note_close_fence_wait(c);
                    } else {
                        round.leave(c);
                        close_client(c);
                    }
                } else if (!tls_output) {
                    note_close_fence_wait(c);
                }
                continue;
            }
            // It stands in line. The visit at its turn finds whatever else is to be done, and what
            // happens before brings it back here. Only output through TLS cannot wait: some of it
            // moves on with these visits alone. Without memory for the line it stays here, too.
            if (refused) {
                if (!c->turn_due()) ++pass->skipped;
                if (!turns_.join(c))
                    receive_work_pending_ = true;
                else if (!tls || (c->nothing_to_write() && !tls_output))
                    round.leave(c);
            } else if (done || waits) {
                round.leave(c);
            } else if (had_turn) {
                round.last(c);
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

        // Phase 1: rearm and parse active connections before serving their replies.
        // Receive arming precedes send work so reply backlogs do not leave drained sockets
        // without a receive. Indexed traversal tolerates close/retry mutations of active_.
        work += visit_active_rotating<HasTls, kEp, Fused>();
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

        // Phase 5: serve the captured FIFO once.
        if (wblat::local) wb_group_poll();
        // Under appendfsync always, and in the strict engine under every policy, a reply that shows
        // data waits for the log of the workers that own the data. It is held by itself: whatever
        // shows none, or shows data that the log has, goes. Otherwise no reply waits for the log.
        if (__builtin_expect(srv_->aof().configured(), false) &&
            srv_->aof().holds_replies(self_->id()))
            return work + aof_serve<HasTls, kEp, Fused>();
        if (strict_order_) return work + strict_serve<HasTls, kEp, Fused>();
        return work + wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused>(*this);
    }

    // The command that kept the next one out is done, and the next one is here already. Its reply is
    // staged now, which ends the barrier, and leaves together with the replies of what follows. The
    // connection is in the serving queue, so the send comes in this pass.
    template <bool kEp>
    [[gnu::noinline]] void stage_before_next(Client* c) {
        if (strict_order_ || !c->serve_pending() || c->wb_dormant() || !c->has_input() ||
            c->blocked() || c->closing() || c->barrier_beyond_command() || c->is_tls() ||
            climon_armed_cached_ || srv_->aof().configured())
            return;
        auto& rob = c->rob();
        for (auto id = rob.flush_id(); id != rob.dispatch_id(); ++id)
            if (rob.at(id).state.load(std::memory_order_acquire) != OpState::Done) return;
        bool submit_allowed;
        (void)wb_.template prepare<kEp, true>(*c, submit_allowed);
        c->restart_slots();
    }

    // A read point is held for the commands that can still read at it. A paused read that owns
    // its data reads nothing else (Client::paused_reads). When the unfinished commands of the
    // connection that read at a plain cut are exactly those, the read point is of no use to
    // anybody. It goes back then, and not when the replies are sent, which can be seconds later:
    // until then every version made anywhere in the server would stay. A unit has registered its
    // own cut and a write has none (as in multi_release_idle_reads). The count is read after the
    // look at the commands: a command that it still counts had not published Done before.
    bool read_points_passed(Client& client) {
        auto& rob = client.rob();
        if (!client.paused_reads().load(std::memory_order_relaxed) || !rob.plain_hold().live())
            return false;
        uint32_t reading = 0;
        for (uint64_t id = rob.flush_id(), end = rob.dispatch_id(); id != end; ++id) {
            const Op& op = rob.at(id);
            const OpState state = op.state.load(std::memory_order_acquire);
            reading += state != OpState::Done && state != OpState::AofWait && op.has_read_cut() &&
                       !op.has_multi_state() && !op.has_scatter_state();
        }
        return reading && reading == client.paused_reads().load();
    }
    // A visit that has nothing to send (wb_rule::Phase2): the notice that brought the connection
    // here can be that of a read that has just paused.
    void settle_read_point(Client& client) {
        if (read_points_passed(client))
            scatter_pool_.plain_hold_retire(*srv_, client.rob().plain_hold(),
                                            client.rob().flush_id(), true, self_->id());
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

    enum class DeferredTimerKind : uint8_t {
        WaitZero,
        DebugSleepOk,
        TrackingOn,
        ReceiveFin,
        ReceiveEof,
        AcceptRetry,
        EventHeld  // no client: the first event that this home holds back has waited long enough
    };
    // IO-owned tagged continuation. Client/ROB references are borrowed until completion
    // or cancellation. Kind selects deadline/ticket and overloaded op_id/slow_started_ns;
    // the two EOF kinds use neither, and AcceptRetry carries a listener generation without a
    // Client. Vector removal owns no client deletion; completion publishes Done, and close
    // cancels client timers first.
    struct DeferredTimer {
        Client* client = nullptr;
        uint64_t op_id = 0;
        uint64_t deadline_ms =
            0;  // WAIT deadline (0 = forever), or a DEBUG SLEEP completion ticket
        uint64_t slow_started_ns = 0;
        SlowlogArm slowlog_arm{};
        DeferredTimerKind kind = DeferredTimerKind::WaitZero;
    };
    void append_client_timer(const DeferredTimer& timer) {
        if (deferred_timers_.capacity() - deferred_timers_.size() <= kListenerKinds)
            deferred_timers_.reserve((deferred_timers_.size() + kListenerKinds) * 2);
        deferred_timers_.push_back(timer);
        timers_due_ms_ = 0;
    }
    // When the list must be looked through again; UINT64_MAX: not before something changes in it.
    // A WAIT ends at its deadline only, and 10,000 of them must not be asked in every pass. The
    // other kinds are polled. Whoever changes an entry in place resets the time; a list of another
    // length than at the last look is looked through in any case.
    uint64_t timers_due_ms_ = 0;
    size_t timers_seen_ = 0;
    static uint64_t timer_due_ms(const DeferredTimer& timer) {
        if (timer.kind == DeferredTimerKind::AcceptRetry ||
            timer.kind == DeferredTimerKind::EventHeld)
            return timer.deadline_ms;
        // WAITAOF also waits for the log.
        if (timer.kind != DeferredTimerKind::WaitZero ||
            (timer.client && timer.client->rob().at(timer.op_id).argc() == 4))
            return 0;
        return timer.deadline_ms ? timer.deadline_ms : UINT64_MAX;
    }
    bool timers_due(uint64_t now_ms) const {
        return deferred_timers_.size() != timers_seen_ || now_ms >= timers_due_ms_;
    }

    // Cold EOF lifecycle. ReceiveFin keeps retrying an epoll short read until recv(0).
    // ReceiveEof holds recv_armed as an admission fence, with no kernel buffer pin.
    void receive_fin(Client* client, bool input_ended);
    void receive_tls_end(Client* client);
    bool receive_tls_draining(Client* client);
    bool receive_eof_pending(const Client* client) const;
    void receive_eof_forget(Client* client);
    bool receive_eof_pass(size_t index, uint64_t now_ms);

    // One idle subscription covers all three kinds. Consume a pending return
    // before adding a timer so an old notice cannot accelerate a new arm.
    void advance_accept_retries() {
        auto& returned = srv_->idle_stats(self_->id()).descriptor_return;
        if (returned.load(std::memory_order_relaxed) &&
            returned.exchange(false, std::memory_order_acquire))
            for (auto& timer : deferred_timers_)
                if (timer.kind == DeferredTimerKind::AcceptRetry) {
                    timer.deadline_ms = 0;
                    timers_due_ms_ = 0;
                }
    }

    [[gnu::cold, gnu::noinline]] void backoff_accept(UrKind kind,
                                                     uint64_t from_ms = now_ns() / 1000000ull) {
        advance_accept_retries();
        timers_due_ms_ = 0;
        const auto generation = accept_generation(kind);
        const DeferredTimer retry{nullptr,
                                  uint64_t(kind),
                                  next_cron_ms(from_ms),
                                  generation,
                                  {},
                                  DeferredTimerKind::AcceptRetry};
        auto slot = std::find_if(deferred_timers_.begin(), deferred_timers_.end(),
                                 [kind](const auto& timer) {
                                     return timer.kind == DeferredTimerKind::AcceptRetry &&
                                            timer.op_id == uint64_t(kind);
                                 });
        if (slot != deferred_timers_.end() && slot->slow_started_ns == generation) return;
        if (epoll_) (void)ep_.del(listener_fd(kind));
        try {
            if (slot == deferred_timers_.end())
                deferred_timers_.push_back(retry);
            else
                *slot = retry;  // reuse a retired role's slot
            srv_->accept_wait(self_->id());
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
            append_client_timer(DeferredTimer{client, op_id, 0, slow_started_ns, arm,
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
        timers_due_ms_ = 0;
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
            append_client_timer(
                DeferredTimer{client, op_id, deadline_ms, slow_started_ns, slowlog_arm, kind});
        } catch (const std::bad_alloc&) {
            return false;
        }
        srv_->blocking_client_parked();
        return true;
    }

    void finish_client_timer(size_t i, const DeferredTimer& timer) {
        Client* client = timer.client;
        Op& op = client->rob().at(timer.op_id);
        if (timer.kind == DeferredTimerKind::WaitZero) {
            const uint64_t started =
                __builtin_expect(srv_->latency_tracking(), false) ? latency_tracking_start() : 0;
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
                slowlog_recorder(self_->id(), client->id(), op, now_ns() - timer.slow_started_ns,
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
    }

    // Advance timers on their IO owner using the pass's monotonic millisecond sample.
    // Timer-held clients/ROB slots must remain live until completion/cancellation. Dispatch
    // EOF/accept continuations by kind; release-store completed command replies as Done,
    // remove the timer, and enqueue serving. Unready timers stay pending; stale listener
    // generations are discarded and failed accept registration schedules another retry.
    uint32_t deferred_timer_pass(uint64_t now_ms) {
        advance_accept_retries();
        if (!timers_due(now_ms)) return 0;
        uint32_t completed = 0;
        const auto settle = [&] {
            uint64_t due = UINT64_MAX;
            for (const auto& timer : deferred_timers_) due = std::min(due, timer_due_ms(timer));
            timers_due_ms_ = due;
            timers_seen_ = deferred_timers_.size();
        };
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
            if (timer.kind == DeferredTimerKind::EventHeld) {
                const uint64_t next =
                    now_ms < timer.deadline_ms ? timer.deadline_ms : pubsub_give_up(now_ms);
                deferred_timers_[i].deadline_ms = next;
                if ((pubsub_holds_due_ = next)) {
                    ++i;
                    continue;
                }
                deferred_timers_[i] = deferred_timers_.back();
                deferred_timers_.pop_back();
                continue;
            }
            if (timer.kind == DeferredTimerKind::AcceptRetry) {
                const UrKind kind = static_cast<UrKind>(timer.op_id);
                const bool current = timer.slow_started_ns == accept_generation(kind);
                if (current && now_ms < timer.deadline_ms) {
                    ++i;
                    continue;
                }
                deferred_timers_[i] = deferred_timers_.back();
                deferred_timers_.pop_back();
                const int fd = listener_fd(kind);
                if (!current || accept_quiescing_ || fd < 0) continue;
                if (epoll_) {
                    if (!ep_.add(fd, EPOLLIN, accept_tag(kind))) backoff_accept(kind, now_ms);
                } else if (accept_syscall_ & accept_bit(kind)) {
                    if (set_nonblocking(fd)) {
                        const int accepted = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                        if (accepted >= 0)
                            admit_fd<false, true>(accepted, kind);
                        else if (errno != EAGAIN && errno != EWOULDBLOCK)
                            self_->sig().accept_err++;
                    }
                    backoff_accept(kind, now_ms);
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
                    ? tracking_ready(timer.deadline_ms)
                    : (timer.deadline_ms && now_ms >= timer.deadline_ms) ||
                          server_tail_wait_ready(timer.client->rob().at(timer.op_id), timer.client);
            if (!ready) {
                i++;
                continue;
            }
            finish_client_timer(i, timer);
            completed++;
        }
        settle();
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

    ClientBufferLimit refresh_output_limit(Client& c) {
        if (!srv_->client_obuf_class_armed(c.subscriber_mode())) {
            c.stop_obuf_tracking();
            return {};
        }
        const auto limits = srv_->client_limits_snapshot(self_->id());
        auto limit = c.subscriber_mode() ? limits.pubsub : limits.normal;
        // Redis writes a connection's first replies into a buffer of its own that the limits do not
        // count. Without this a limit of a few bytes closed every connection at its first reply,
        // the one that could take the limit back included.
        for (uint64_t* bytes : {&limit.hard_bytes, &limit.soft_bytes})
            if (*bytes && *bytes < UINT64_MAX - output_limit::kUncounted)
                *bytes += output_limit::kUncounted;
        c.start_obuf_tracking();
        c.configure_output(limit.hard_bytes, limit.soft_bytes);
        return limit;
    }

    // A push can be raised during retirement. Latch failure and queue its
    // owner, never tear down the socket from inside a producer's callback.
    bool output_admit_push(Client* c, size_t n) {
        if (c->output_failed()) return false;
        const uint64_t hard = refresh_output_limit(*c).hard_bytes;
        if (!hard) return true;
        const uint64_t used =
            wb_.retiring(*c) ? c->staged_output_bytes() : c->pending_output_bytes();
        if (n < hard && used < hard - n) return true;
        c->output_account().refused.fetch_or(output_limit::Account::kLimit,
                                             std::memory_order_relaxed);
        c->fail_output();
        enqueue_serve(c);
        mark_active(c);
        return false;
    }

    // The policy can put a connection to sleep before normal WB runs.
    // Sample here so its soft deadline includes the entire hold.
    void observe_held_output(Client* c) {
        if (srv_->client_obuf_class_armed(c->subscriber_mode())) client_obuf_check(c, true);
    }

    // A reply could not be stored: neither limit of the client stopped it, the machine has no
    // memory to give (output_limit::follow). The command may have run, so no error can take the
    // place of its reply: the connection closes, and the log says why.
    [[gnu::cold, gnu::noinline]] void note_reply_memory_close(const Client& c) {
        if (c.transport_lost() || c.dead()) return;  // said already
        output_limit::storage.closes.fetch_add(1, std::memory_order_relaxed);
        const auto used = output_limit::storage.used.load(std::memory_order_relaxed);
        const auto limit = output_limit::storage.capacity.load(std::memory_order_relaxed);
        std::fprintf(
            stderr,
            "Client id=%llu closed: no memory for its reply. Unsent replies of all clients "
            "hold %llu bytes, and the system can give %llu more.\n",
            static_cast<unsigned long long>(c.id()), static_cast<unsigned long long>(used),
            static_cast<unsigned long long>(limit > used ? limit - used : 0));
    }

    bool client_obuf_check(Client* c, bool async) {
        if (c->transport_lost() || c->dead()) return false;  // an orderly close still owes output
        auto& account = c->output_account();
        if (account.reported) return true;
        const uint8_t refused = account.refused.load(std::memory_order_acquire);
        if (refused & output_limit::Account::kBroken) [[unlikely]] {
            // The line that names the count is above this one (tomokv_accounting::error).
            account.reported = true;
            c->fail_output();
            std::fprintf(stderr, "Client id=%llu closed: accounting error on this connection.\n",
                         static_cast<unsigned long long>(c->id()));
            force_close_client(c);
            return true;
        }
        bool over = refused;
        const auto limit = refresh_output_limit(*c);
        if (!over && !limit.hard_bytes && !limit.soft_bytes) return false;
        const uint64_t used = c->pending_output_bytes();
        over |= limit.hard_bytes && used >= limit.hard_bytes;
        if (!over && limit.soft_bytes && used >= limit.soft_bytes) {
            if (!account.timing)
                c->set_obuf_soft_since_s(cached_now_s_);
            else if (cached_now_s_ - c->obuf_soft_since_s() > limit.soft_seconds)
                over = true;
        } else if (!over) {
            c->reset_soft_clock();
        }
        if (!over) return false;

        account.reported = true;
        c->fail_output();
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
        if (!idle_buffers_.visit(*c, cached_now_ms_, pinned, tls && tls->has_pinned_plain(),
                                 c->rob().open_writes() ? srv_->atomic_snapshot() : 0))
            return;
        io_uring_sqe* sqe = ring_.sqe();
        if (!sqe) return;  // the next cron visit retries without touching the pinned allocation
        io_uring_prep_cancel64(sqe, ur_tag(UrKind::Recv, c), 0);
        // No Client pointer on the acknowledgement: it can outlive the original Recv CQE.
        sqe->user_data = ur_tag(UrKind::MigrateCancel, nullptr);
    }
    // This worker's cron visits its own clients, so the rule of dynamic-hz (at most 200 clients per
    // beat) counts those. The number for the whole server would raise every worker's rate as if
    // each of them had all the clients.
    uint32_t worker_hz() const { return srv_->client_hz(self_ ? self_->clients().size() : 0); }
    uint64_t next_cron_ms(uint64_t ms) const {
        const uint64_t interval = 1000 / (srv_ ? worker_hz() : ClientHz::kDefault);
        return ms - ms % interval + interval;
    }

    bool idle_owner_active() const {
        return fused_executor_ && !(lb_controller_armed_ && srv_->lb_stage() == LbStage::ExDrain);
    }

    bool idle_lb_pending() const {
        const auto observed = srv_->lb_observe_executor(self_->id());
        if (!observed.ready) return true;
        switch (observed.stage) {
            case LbStage::ClientDrain: {
                // A connection moves between two workers, and only they have something to do for it.
                const auto record = srv_->lb_client_read();
                if (!record) return lb_pause_id_ != 0;  // it has just been withdrawn
                const LbClientMove move = srv_->lb_client_move();
                return observed.ack != observed.tag() &&
                       (move.source == self_->id() || move.destination == self_->id());
            }
            case LbStage::ExDrain:
            case LbStage::IoDrain:
                return observed.ack != observed.tag();
            case LbStage::Idle:
                return lb_pause_id_ != 0;
            default:
                return false;
        }
    }

    // Poll, park and timeout accounting use the same non-timer inventory.
    // Timer-only actions (WAIT, cron, PAUSE, expiry, closes, etc.) are not in it.
    // Never touch the shard vector during an LB handoff.
    bool idle_work_pending(wblat::Thread* groups) {
        if (srv_->multi_retry_lane(self_->id()).head.load(std::memory_order_seq_cst)) {
            multi_retry_lane_note_pending();
            return true;
        }
        if (self_->stop_flag().load(std::memory_order_acquire) ||
            srv_->boundary_stage() != boundary_stage_snapshot_ ||
            srv_->dispatch_version() != notify_config_version_ || climon_refresh_owed() ||
            !client_cron_started_ || (save_cron_writer_ && srv_->signal_shutdown_pending()) ||
            receive_work_pending_ || turn_ready() || !script_busy_epoll_.empty() ||
            (!deferred_timers_.empty() &&
             srv_->idle_stats(self_->id()).descriptor_return.load(std::memory_order_seq_cst)) ||
            (lb_controller_armed_ && idle_lb_pending()) || handoff_due() ||
            (aof_writer_bound() && srv_->aof().writer_runnable()) ||
            (self_->snapshot_writer_bound() && srv_->snapshot().writer_runnable(self_->id())) ||
            (groups && groups->busy_changed()) ||
            // Tasks that an owner will not take while the log has no room are no reason to stay
            // awake. Asked only when something is inbound: an idle worker pays nothing for it.
            (self_->any_fused_inbound() &&
             (!fused_executor_->storage_holds_intake() || self_->any_fused_inbound(false))) ||
            fused_executor_->ring().buffered_completion_ready())
            return true;
        if (idle_owner_active() && fused_executor_->memory_turn_owed()) return true;
        return idle_owner_active() && srv_->blocking_waiters() &&
               !fused_executor_->shutdown_snapshot_blocks_tasks() &&
               blocking_owner_dirty_pending(*self_);
    }

    // What a message from another worker leaves behind. The acknowledgement of an own message is
    // counted as a received wake too (uring.h), so it is taken out again.
    uint64_t idle_messages(uint32_t sent) const {
        return self_->sig().wakes_recv - (epoll_ ? 0 : uint64_t(sent));
    }
    uint64_t idle_arrivals() const {
        return ring_.completions_taken() + self_->sig().epoll_events + self_->sig().wakes_recv;
    }

    void idle_timer_return(wblat::Thread* groups, uint64_t timer_due) {
        auto& stats = srv_->idle_stats(self_->id());
        IdleStats::note(stats.timer_returns);
        cron_round_.timer |= now_ns() >= timer_due;
        if (stats.audit_state() != IdleStats::Off) return;  // the last one is still being checked
        bool waiting = ring_.buffered_completion_ready();
        if (!waiting && ring_.wake_fd() >= 0) {
            pollfd bell{ring_.wake_fd(), POLLIN, 0};
            waiting = ::poll(&bell, 1, 0) != 0;
        }
        if (waiting) return;  // the message came together with the timer
        if (aof_writer_bound() && srv_->aof().writer_asks()) return;  // the timer was set for the answer
        const bool up = idle_work_pending(groups) ||
                        ((self_->atomic_admission_state().credit_wait ||
                          self_->atomic_admission_state().queued) &&
                         srv_->atomic_line_ready(self_->id())) ||
                        (multi_barrier_ && !srv_->txn_retry_held()) ||
                        fused_executor_->long_yield_park_pending()
#if TOMO_STRICT_BUILD
                        || srv_->ord_prepare_park(self_->id())
#endif
            ;
        stats.arrivals = idle_arrivals();
        stats.messages = idle_messages(self_->sig().wakes_sent);
        stats.timer_due = timer_due;
        stats.upkeep = 0;
        stats.rung = self_->any_door_up();
        NotifyMask::forget_restored();
        idle_audit_start(stats, up ? IdleStats::Door : IdleStats::Watch);
    }

    void idle_audit_start(IdleStats& stats, IdleStats::Audit state) {
        stats.audit.store(state, std::memory_order_release);
        if (state == IdleStats::Watch) return;
        // Whoever handed work over did so in a pass that has not ended yet, or its message is sent.
        // The fence: whose door was seen up is not seen in the wait that it had left before.
        std::atomic_thread_fence(std::memory_order_acquire);
        stats.settling = 0;
        stats.peer_passes.resize(srv_->nthreads());
        for (uint32_t tid = 0; tid < srv_->nthreads(); ++tid)
            stats.peer_passes[tid] = tid == self_->id() || idle_peer_waits(tid)
                                         ? IdleStats::kPassed
                                         : uint64_t(srv_->thread(tid).sig().iterations);
    }
    // A worker sends its messages before it waits.
    bool idle_peer_waits(uint32_t tid) const {
        return srv_->idle_stats(tid).waits.load(std::memory_order_acquire);
    }
    // `sleeping`: the look before a sleep ends the check, so the lines stay entered for that sleep.
    void idle_audit_end(IdleStats& stats, bool sleeping = false) {
        self_->clear_blocked();
        stats.audit.store(IdleStats::Off, std::memory_order_release);
        if (sleeping) return;
        StepSleep::leave(srv_->step_sleepers(), stats, self_->id());
        wblat::SlowWait::leave(wblat::local, stats, self_->id());
    }

    // Once per pass while a check runs, with the work of that pass. `last`: the sweep has run too.
    [[gnu::cold, gnu::noinline]] void idle_audit_pass(IdleStats& stats, uint32_t work, bool last) {
        const auto state = stats.audit_state();
        if (state == IdleStats::Watch) {
            const uint32_t upkeep = std::exchange(stats.upkeep, 0);
            if (idle_arrivals() != stats.arrivals || now_ns() >= stats.timer_due) {
                idle_audit_end(stats,
                               last);  // a completion, a message or a timer explains the work
            } else if (work > upkeep) {
                idle_audit_start(stats, IdleStats::Work);
            } else if (last) {
                idle_audit_end(stats, last);
            }
            return;
        }
        if (last) return;  // one step per pass
        for (uint32_t tid = 0; tid < stats.peer_passes.size(); ++tid) {
            auto& passes = stats.peer_passes[tid];
            if (passes == IdleStats::kPassed) continue;
            if (passes == srv_->thread(tid).sig().iterations && !idle_peer_waits(tid)) return;
            passes = IdleStats::kPassed;
        }
        // All messages have left. io_uring: fetch them, and the next pass counts them. epoll: that
        // pass may first see the event, and the one after it reads the message.
        if (!stats.settling) {
            stats.sent = self_->sig().wakes_sent;
            if (!epoll_) ring_.submit_and_reap();
        }
        if (++stats.settling <= (epoll_ ? 2 : 1)) return;
        // Tasks of a batch that had not rung yet: if we put its bit back after a cut visit, its ring
        // found the door up and had to send nothing.
        const bool silent =
            idle_messages(stats.sent) <= stats.messages && (stats.rung || !NotifyMask::restored());
        if (silent)
            IdleStats::note(state == IdleStats::Door ? stats.wakes_missing
                                                     : stats.work_unannounced);
        idle_audit_end(stats);
    }

    // What the cron still has to look after, on its beat: memory that goes back when others have moved
    // on, although nobody waits for it and nobody says when, and connections that the walk cannot let
    // go. Whoever ends their wait rings, but a frame that found no memory waits for nobody who could.
    bool upkeep_left() const {
        const auto* const ring = recv_ring_controls[self_->id()].get();
        return !active_.v.empty() || !dead_next_.empty() || !dead_ready_.empty() ||
               !routing_forward_.empty() || multi_upkeep_left(multi_deferred_) ||
               scatter_pool_.upkeep_left() || !receive_rests_ ||
               receive_stats[self_->id()].spare.load(std::memory_order_relaxed) ||
               arena_decay_.left() || (ring && ring->retiring >= 0) ||
               (idle_owner_active() && fused_executor_->upkeep_left());
    }
    // The next beat of the cron. At rest it is the time of the first client whose time runs out.
    uint64_t cron_deadline_ns() const {
        if (!client_cron_started_) return UINT64_MAX;
        const uint64_t at =
            cron_round_.rests && !upkeep_left() ? cron_round_.due_ms : client_cron_beat_ms_;
        return at > UINT64_MAX / 1000000 ? UINT64_MAX : at * 1000000;
    }

    // Every time that this worker sleeps for (docs/design/sleep-and-wakeup.md, "Times"). UINT64_MAX: none, and only a
    // completion or a message ends the sleep. `timer`: without the beat of the cron, for the check after a
    // timer return.
    uint64_t idle_deadline_ns(uint64_t stamp, uint64_t* timer = nullptr) const {
        constexpr uint64_t ms = 1000000;
        const uint64_t now = stamp / ms;
        uint64_t deadline = UINT64_MAX;
        if (timer) *timer = stamp;  // for the returns below that are due at once
        auto by = [&](uint64_t at) {
            if (at <= deadline / ms) deadline = std::min(deadline, at * ms);
        };
        for (const auto& move : client_migrations_) {
            if (move.retry_ns) deadline = std::min(deadline, move.retry_ns);
            if (!move.rolling_back)
                if (auto at = srv_->client_move_deadline(move.client->id()))
                    deadline = std::min(deadline, at);
        }
        if (climon_pause_armed()) by(climon_pause_deadline_ms_);
#ifndef TOMO_CLOSEFENCE_NEGATIVE
        // Epoch progress has no completion/wakeup producer. A fence-only close is deliberately
        // not sweep work (spinning here can pin a peer's epoch). Bound its next audit instead.
        // A close that waits for a started plain send has a producer: its completion or edge.
        for (const Client* client : active_.v)
            if (client->closing() &&
                (client->is_tls() || !client->output_owed() || !client->send_inflight())) {
                by(now + 1);
                break;
            }
#endif
        if (!timers_due(now) && timers_due_ms_ != UINT64_MAX) by(timers_due_ms_);
        if (timers_due(now))
            for (const auto& timer : deferred_timers_) {
                switch (timer.kind) {
                    case DeferredTimerKind::WaitZero:
                        // The frontier that WAITAOF waits for rings (AofManager::await_local_ack).
                        if (timer.deadline_ms) by(timer.deadline_ms);
                        break;
                    case DeferredTimerKind::AcceptRetry:
                    case DeferredTimerKind::EventHeld:
                        by(timer.deadline_ms);
                        break;
                    case DeferredTimerKind::ReceiveFin:
                    case DeferredTimerKind::TrackingOn:
                        by(now + 1);
                        break;
                    case DeferredTimerKind::ReceiveEof:
                        break;  // the peer may take as long as it needs to read the reply
                    case DeferredTimerKind::DebugSleepOk:
                        break;  // ticket, serviced by the debug rendezvous
                }
            }
        // An EXEC held for its tracking owners waits for a mailbox word, not an IO completion,
        // and once the word is there needs one more pass.
        if (tracking_exec_until_) {
            if (tracking_ready_soon(tracking_exec_until_)) {
                tracking_exec_until_ = 0;
                return stamp;
            }
            by(now + 1);
        }
        if (self_) {
            if (lb_controller_armed_ && srv_->lb_stage() != LbStage::Idle) {
                // It counts until a pass has begun after it, also when it has gone by since the last one.
                const auto cut = srv_->lb_deadline_ns();
                if (cut > cached_now_ms_ * ms) deadline = std::min(deadline, cut);
            }
            if (const uint64_t cut = handoff_deadline_ns()) deadline = std::min(deadline, cut);
            deadline = std::min(deadline, srv_->idle_deadlines(self_->id()).next());
            // Frames wait for room, and what fills the window can hang (atomic_admission.h, W4).
            if (srv_->window_waits_for_room(self_->id()))
                deadline = std::min(deadline, std::max(stamp, self_->window_patience().deadline()));
            // The same for those in line, when what is under way hangs (PassRequests::stands_still).
            if (turns_.size() && pass_requests_local)
                deadline =
                    std::min(deadline, std::max(stamp, pass_requests_local->standstill_ns()));
            if (aof_writer_bound()) by(srv_->aof().writer_deadline_ms(now));
            if (fused_executor_ && fused_executor_->held_by_log())
                by(now + storage::Window::noticeable / ms);
            if (self_->snapshot_writer_bound() && srv_->snapshot().publishing()) by(now + 1);
            // Strict order needs no time here. A reply or a write that has to wait enters this worker
            // among those whom the prefix M wakes, or a predecessor (Server::ord_prepare_park).
        }
        int64_t next = INT64_MAX;  // times of the wall clock, in ms
        int64_t kept = INT64_MAX;  // the same, but whatever is due then may have to wait longer
        if (idle_owner_active()) {
            // Sample owner-local fronts after arming.
            const auto& ex = *fused_executor_;
            if (ex.read_local_enabled()) {
                const auto& queue = ex.read_local_impl().deferred;
                if (!queue.empty() && queue.reclaim_ready(true)) return stamp;
            }
            if (srv_->active_expire_enabled() && !ex.snapshot_blocks_tasks()) {
                const Shard* const leaving = srv_->handoff_frozen(self_->id());
                for (auto* sh : self_->shards()) {
                    if (sh == leaving) continue;
                    next = std::min(next, sh->store().next_expiry_ms());
                    kept = std::min(kept, sh->store().kept_expiry_ms());
                }
            }
            if (srv_->blocking_waiters()) next = blocking_owner_deadline(*self_, next);
        }
        const bool save_soon = save_cron_writer_ && (save_look_.soon || srv_->save_look_wanted());
        const int64_t save_at =
            save_cron_writer_ && !save_soon && save_look_.at_s < INT64_MAX / 1000
                ? save_look_.at_s * 1000
                : INT64_MAX;
        if (std::min({next, kept, save_at}) != INT64_MAX) {
            // The wait is monotonic. Whoever sets the wall clock wakes this worker (Server::wake_for_clock).
            timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            const int64_t wall = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            if (next <= wall) return stamp;
            next = std::min(next, std::max(kept, wall + 1));
            if (save_at <= wall)
                by(save_cron_beat_ms_);  // one look a second
            else
                next = std::min(next, save_at);
            if (uint64_t(next - wall) < (UINT64_MAX - stamp) / ms)
                deadline = std::min(deadline, stamp + (next - wall) * ms - ts.tv_nsec % ms);
        }
        if (timer) *timer = deadline;
        // The beats may not deliver work of anybody else: see idle_audit_pass().
        if (save_soon) by(save_cron_beat_ms_);
        deadline = std::min(deadline, cron_deadline_ns());
        if constexpr (kParkNetMs != 0) deadline = std::min(deadline, stamp + kParkNetMs * ms);
        return std::max(stamp, deadline);
    }

    // Legacy inspection API. The two waits above consume nanoseconds directly.
    unsigned idle_timeout_ms(uint64_t now_us = now_ns() / 1000ull) const {
        const uint64_t stamp = now_us * 1000, left = idle_deadline_ns(stamp) - stamp;
        return static_cast<unsigned>(
            std::min<uint64_t>(UINT_MAX, left / 1000000 + (left % 1000000 != 0)));
    }

    // Like Redis, `timeout` counts a client's silence, never the server's: a command that still
    // runs, CLIENT PAUSE and MONITOR are exempt, beside blocked and subscribed clients. A slow
    // reader is not: its replies are ready, and only its own progress restarts the clock.
    [[gnu::cold, gnu::noinline]] bool waits_for_server(const Client* c) {
        if (!c->rob().quiesced()) return true;
        const ClimonConn* state = climon_conn_find(c->id());
        return state && (state->monitor || state->pause_blocked);
    }

    // The cron looks after clients whose time runs, and gives back what the last work has left behind. So
    // after the last work it goes once round all clients, and then it rests, unless something is left to
    // do (upkeep_left). Whatever wakes a resting worker starts a new round, in that same pass: the beat is
    // long due. A client's time (`timeout`, a soft limit of its output) is a deadline of the rest.
    struct CronRound {
        uint64_t arrivals = 0, parks = 0;  // of this worker, as the last beat found them
        uint64_t since_ms = 0;             // the first beat of this round
        uint64_t due_ms = UINT64_MAX;      // when the time of the first client in it runs out
        size_t settled = 0;   // clients in a row that no later visit can do anything for
        bool counts = false;  // not the first beat of the round: work may still have been under way
        bool timer = false;   // a timer of this worker has given it work since the last beat
        bool rests = false;
    };
    // Has anything happened since the last beat? Work begins with something that arrives or with a timer.
    // Once this worker has slept after it, it is over, and this beat sees what it has left.
    void cron_round_begin(bool worked) {
        const uint64_t arrivals =
            idle_arrivals() + (fused_executor_ ? fused_executor_->ring().completions_taken() : 0);
        const uint64_t parks = srv_->idle_stats(self_->id()).parks.load(std::memory_order_relaxed);
        auto& round = cron_round_;
        const bool fresh = worked || round.rests || round.timer || arrivals != round.arrivals ||
                           parks == round.parks;
        if (fresh) round = {.since_ms = cached_now_ms_};
        round.counts = !fresh;
        round.arrivals = arrivals;
        round.parks = parks;
    }
    void cron_visited(Client& c, uint32_t timeout) {
        auto& round = cron_round_;
        round.settled =
            round.counts && IdleBuffers::silent(c, cached_now_s_) ? round.settled + 1 : 0;
        const auto due = [&](uint64_t s) { round.due_ms = std::min(round.due_ms, (s + 1) * 1000); };
        if (timeout && !c.blocked() && !c.subscriber_mode() && !c.transport_lost() &&
            !waits_for_server(&c))
            due(uint64_t{c.last_interaction_s()} + timeout);
        if (c.output_account().timing)
            due(uint64_t{c.obuf_soft_since_s()} + refresh_output_limit(c).soft_seconds);
    }
    // A save or a close that a beat begins goes on in the next passes. This beat is their reason, so the
    // check behind park_work_unannounced ends here.
    void cron_began() { srv_->idle_stats(self_->id()).timer_due = 0; }
    // The longest period of what the cron does is a second (the sample of what is kept for reuse).
    uint32_t cron_round_end(uint32_t work) {
        auto& round = cron_round_;
        round.rests =
            round.settled >= self_->clients().size() && cached_now_ms_ - round.since_ms >= 1000;
        return work;
    }

    uint32_t client_cron_pass(uint32_t hz, bool worked = false) {
        const bool rested = cron_round_.rests;
        cron_round_begin(worked);
        srv_->ring_main();
        if (srv_->save_schedule_armed()) {
            uint64_t changes = 0;
            for (const auto* sh : self_->shards()) changes += sh->save_changes();
            if (changes != std::exchange(save_changes_seen_, changes))
                srv_->save_changed(*self_, ring_);
        }
        output_limit::beat(cached_now_ms_, 1000 / hz, srv_->live_clients());
        if (idle_owner_active())
            for (auto* sh : self_->shards()) sh->store().atomic_visit_spares();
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
            srv_->sample_retention(self_->id(), TxnCounter::RetentionExecReleases,
                                   exec_retention_releases);
            srv_->sample_retention(self_->id(), TxnCounter::RetentionReplyReleases,
                                   reply_retention_releases);
        }
        // The receive blocks at hand that no receive needed since the last beat.
        if (receive_stats[self_->id()].beat())
            idle_buffers_.purge_on_beat(cached_now_ms_, 1000 / hz);
        arena_decay_.beat(cached_now_ms_, 1000 / hz);
        const size_t initial = clients.size();
        if (!initial) {
            client_cron_cursor_ = 0;
            return cron_round_end(0);
        }
        size_t visits = initial / hz;
        if (visits < kClientCronMinVisits)
            visits = std::min(initial, static_cast<size_t>(kClientCronMinVisits));

        const uint32_t timeout = srv_->timeout();
        // A long command on this very thread kept it from hearing anyone, and the replies it
        // retired carry the time their pass began. Nobody was silent then: give that time back.
        if (timeout && !rested && client_cron_beat_ms_ &&
            cached_now_ms_ >= client_cron_beat_ms_ + 1000) {
            const uint64_t deaf_s = (cached_now_ms_ - client_cron_beat_ms_) / 1000 + 1;
            for (Client* c : clients)
                c->set_last_interaction_s(static_cast<uint32_t>(
                    std::min<uint64_t>(cached_now_s_, c->last_interaction_s() + deaf_s)));
        }
        uint32_t work = 0;
        for (size_t visited = 0; visited < visits && !clients.empty(); visited++) {
            if (client_cron_cursor_ >= clients.size()) client_cron_cursor_ = 0;
            Client* c = clients[client_cron_cursor_];
            const size_t before = clients.size();
            bool closed = false;
            if (timeout && !c->blocked() && !c->subscriber_mode() && !c->transport_lost() &&
                cached_now_s_ - c->last_interaction_s() > timeout && !waits_for_server(c)) {
                force_close_client(c);
                closed = true;
            } else if (client_obuf_check(c, false)) {
                closed = true;
            }
            if (!closed) {
                client_buffer_cron(c);
                client_budget_refresh(*c);
                cron_visited(*c, timeout);
            }
            work++;
            if (closed) cron_began();
            // close_client removes by swap-with-back. Revisit this index so the swapped-in client
            // is not skipped; if teardown is still pending, advance past the unchanged entry.
            if (!closed || clients.size() == before) client_cron_cursor_++;
        }
        const uint32_t evicted = client_budget_evict(true);
        if (evicted) cron_began();
        return cron_round_end(work + evicted);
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

    void boundary_pass_begin() { boundary_stage_snapshot_ = srv_->boundary_stage(); }

    __attribute__((noinline)) bool boundary_dispatch_paused() const {
        // Standalone/cold callers outside run_loop have no pass snapshot. Use their
        // live fence (including serverless witnesses); every production pass sets this byte.
        return (boundary_stage_snapshot_ == kNoBoundarySnapshot
                    ? srv_->boundary_stage()
                    : boundary_stage_snapshot_) != BoundaryStage::Idle;
    }

    void refresh_save_cron_writer() {
        const auto stage = srv_->boundary_stage();
        if (stage != BoundaryStage::Idle) return;
        const auto& owners = srv_->placement().ifid_threads();
        save_cron_writer_ = !owners.empty() && owners.front() == self_->id();
        if (save_cron_writer_) srv_->elect_save_cron(self_->id());
        // Keep the elected looker even with save "". A signal can set kSignalShutdown after
        // CONFIG captured its mailbox, without changing the config version. It rings the doorbell,
        // and save_cron_pass() rechecks the live policy.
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
            fused_executor_->set_read_local_keymiss_notify(
                (snapshot.notify_events & NOTIFY_KEY_MISS) != 0);
        }
        notify_config_version_ = snapshot.version;
        // The last client with tracking can go and another one come before this worker looks. The mask is the same
        // then, but it is a new period (Server::tracking_since).
        if (srv_->tracking_since() != tracking_none_left_since_) climon_armed_cached_ |= kClimonRefreshPending;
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

    // Give up the transport on the connection's IO owner; c must remain allocated and cannot be
    // migrated concurrently. An orderly close (Client::CloseCause) reaches this only from
    // closing_client_ready, once its output is gone, or from a failure of that output.
    // Cancel timers/blocking state and stop transport input, but retain TLS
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
        if (!c->transport_lost()) {
#ifdef TOMO_CONNRESET_TRACE
            connreset::note(*c, self_->id(), "close_begin", site);
#endif
            // An orderly close arrives here when nothing is owed any more, or when its last
            // output cannot be sent. Either way the socket carries nothing further.
            const bool orderly = c->closing();
            c->mark_closing(Client::CloseCause::Lost);
            if (deferred_timer_cancel(c)) enqueue_serve(c);
            if (c->blocked() && blocking_cancel_client(*srv_, *self_, ring_, *c)) enqueue_serve(c);
            TlsConn* slot_tls = tls_slot_conn(c);
            if (!orderly && slot_tls && slot_tls->ktls() && !c->send_inflight() &&
                !slot_tls->shutdown_started()) {
                // recv(EIO) is how kTLS reports peer close_notify. The first SSL_shutdown call
                // emits our close_notify through TLS_TX without entering the application path.
                (void)slot_tls->shutdown();
            }
            TlsConn* tls = tls_engine(c);
            if (!orderly && tls && tls->userspace() && !tls->shutdown_started()) {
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
            if (!(drain_tls_output && pending_tls_output) &&
                (!orderly || c->recv_armed() || c->send_inflight()))
                ::shutdown(c->fd(), SHUT_RDWR);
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
        walk_forget(c);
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
        handoff_forget(c);
        client_work_fences_.erase(c);
        tracking_older_forget(c);
        climon_untrack_client(c);
        command_client_disconnected(c);
        wb_group_detach(*c);
        self_->release_wb_slot(c->wb_slot());
        c->set_wb_slot(Client::kNoWbSlot);
        wb_.teardown(*c);
#ifdef TOMO_CONNRESET_TRACE
        connreset::note(*c, self_->id(), "fd_release", site);
#endif
        if (epoll_) (void)ep_.del(c->fd());  // an unsuccessful ADD has no matching interest
        ::close(c->fd());
        // At this fence the socket is gone and all recv/send/poll references
        // have drained. Count live TLS connections here, independently of the
        // extra iteration retaining Client for late executor inbox messages.
        // reap_dead's idempotent release remains the cleanup fallback.
        release_tls(c);
        srv_->client_released();
        // NOT delete. An ex-side claimed post may still sit un-consumed in our inbound channels
        // naming this client. Every such entry was pushed BEFORE this point, and channels are FIFO
        // with their mask bits set -- so ONE full
        // collect_retire_work pass consumes all of them. Park the corpse for one loop iteration and
        // free it at the top of the one after; the drain lambda skips dead clients.
        c->mark_dead();
        dead_next_.push_back(c);
    }

    // IO-owned timestamps live in the existing lifetime-fence sidecar. Telemetry allocation
    // failure cannot waive a lifetime check, and a closing connection has a time of its own.
    [[gnu::cold]] [[gnu::noinline]] void note_close_fence_wait(Client* client) {
        try {
            auto& fence = client_work_fences_[client];
            const uint64_t now = now_ns();
            if (!fence.close_started_ns) {
                fence.close_started_ns = now;
                srv_->note_close_fence_wait(self_->id());
            }
            srv_->note_close_fence_elapsed(self_->id(), (now - fence.close_started_ns) / 1000);
        } catch (const std::bad_alloc&) {
        }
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
    void tracking_older_forget(const Client* client) {
        std::erase_if(tracking_older_, [&](const auto& older) { return older.first == client; });
    }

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
            const uint64_t promised = shortage_victims_.empty() ? 0 : client_shortage_victim(c);
            delete c;
            if (promised) [[unlikely]]
                client_shortage_returned(promised);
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
                wblat::remap(
                    *c, self_->id(),
                    [&](Slice key) { return srv_->router().shard_of(FlatStore::hash_key(key)); },
                    [&](unsigned shard) { return srv_->worker_of_shard(shard); });
                if (c->wb_dormant()) row->news(*c, wblat::OtherNews);
            }
        row->seen_routes = version;
    }
    void wb_group_bind() {
        if (auto* row = srv_->wb_group_thread(self_->id())) {
            row->room.bind(
                srv_->idle_deadlines(self_->id()), this,
                [](void* context) {
                    auto& loop = *static_cast<IoLoop*>(context);
                    loop.srv_->interrupt_parked(loop.self_->id());
                },
                &row->counters[wblat::DeadlineLateNs]);
            row->notify_context = this;
            row->notify = [](void* context, Client* c) {
                auto& loop = *static_cast<IoLoop*>(context);
                loop.enqueue_serve(c);
                loop.completed(c);
            };
        }
    }
    void wb_group_attach(Client& c) {
        if (auto* row = srv_->wb_group_thread(self_->id())) row->attach(c, ReadyMask::kSlots);
    }
    // The connection closes or moves to another worker: this one counts it no more.
    void wb_group_detach(Client& c) {
        if (pass_requests_local) pass_requests_local->forget(c);
        if (auto* row = srv_->wb_group_thread(self_->id())) row->detach(c);
    }
    void wb_group_poll() {
        wb_group_routes();
        if (wblat::local) wblat::local->poll();
    }
    void wb_group_begin(Client& c) {
        if (wblat::local && !c.dead()) wblat::local->begin_visit(c);
    }
    void wb_group_end(Client& c) {
        if (wblat::local && !c.dead()) wblat::local->end_visit(c);
    }
    void wb_group_hold(Client& c) {
        if (wblat::local)
            wblat::local->hold(c);
        else
            pending_serve_.push_back(&c);
    }
    // Never wait on a previously released group or on an earlier whole
    // group. If any member has not reached Done the ordinary cut wins.
    [[gnu::cold, gnu::noinline]] bool wb_room_hold(Client& c, bool previous) {
        auto* pass = pass_requests_local;
        if (!pass || !wblat::local || !c.capacity_wait() || c.rob().full() || c.rob().quiesced() ||
            wblat::send_end != c.rob().dispatch_id() || c.dead() || c.closing() ||
            c.output_failed() || c.blocked() || c.scatter_barrier() || c.parse_backpressure() ||
            c.has_atomic_group_io() ||
#if TOMO_STRICT_BUILD
            c.strict_order_parked() ||
#endif
            c.send_inflight() || !c.nothing_to_write() || wb_.deferred_output_bytes(c) ||
            receive_eof_pending(&c) || (c.msr_flags() & Client::kMsrEof) || climon_pause_armed() ||
            srv_->placement_transition_active() || find_client_migration(&c) ||
            pubsub_sealed_ == c.id() || srv_->txn_retry_held() || self_->task_room_changed())
            return false;
        auto it = pass->paused.find(&c);
        if (it == pass->paused.end()) return false;
        const auto& gate = it->second;
        const auto& r = gate.room;
        if (gate.client_id != c.id() || gate.group_begin != c.rob().flush_id() ||
            gate.dispatch != c.rob().dispatch_id() || r.owner >= srv_->nthreads() ||
            r.shard >= srv_->nshards() || r.route != srv_->lb_epoch() ||
            r.controls != srv_->dispatch_version())
            return false;
        const auto& last = c.rob().at(gate.dispatch - 1);
        if (!last.wb_group_valid || last.wb_group.slow) return false;
        auto& q = wblat::local->room;
        if (previous && !q.contains(c)) return false;  // invalidation latched across retry
        const auto io = self_->id();
        const auto& slow = srv_->wb_group_thread(r.owner)->slow;
        const auto stamp = slow.visit.stamp();
        if (!stamp || slow.running.load(std::memory_order_acquire)) return false;
        // A hint can have been trained by another IO. Require an actual
        // ordinary owner observation as well as the cached prediction.
        auto& costs = *srv_->reorder_learning();
        auto& hints = costs.workers[io].hints;
        hints.collect(costs.generation());
        auto ordinary = [&] {
            return (costs.workers[r.owner].snapshot.cells[r.cell].load(std::memory_order_acquire) &
                    3) == unsigned(cost::State::Ordinary);
        };
        if (hints.late(r.owner, r.cell) || !ordinary()) return false;
        auto& dst = srv_->thread(r.owner);
        if (self_->await_task_room(dst, 1)) return false;
        if (!q.keep(c, r.owner, slow.visit, io, now_ns())) return false;
        // Publish, then recheck space, class and the frozen end. The park
        // protocol publishes the long-step mask and rechecks once more.
        if (dst.task_free_slots(io) || self_->task_room_changed() ||
            !dst.task_line().interests[io].wanted.load(std::memory_order_acquire) ||
            slow.starts.load(std::memory_order_acquire) != r.starts || q.changed() ||
            slow.visit.stamp() != stamp || !ordinary() || srv_->placement_transition_active() ||
            srv_->dispatch_version() != r.controls || now_ns() >= q.cutoff(c))
            return false;
        c.wb_wait_set(true);
        if (!previous) ++wblat::local->counters[wblat::Holds];
        wblat::local->held(c.rob().in_flight());
        return true;
    }
    void wb_group_release(Client& c, bool previous) {
        auto* row = wblat::local;
        if (!row) return;
        if (!row->room.empty() && row->room.contains(c)) row->room.cancel(c, now_ns());
        if (previous) ++row->counters[wblat::RoomReleases];
        c.wb_wait_clear();
    }
    void wb_submit_prefix() {
        if (ring_.sq_ready()) {
            if (wblat::local) ++wblat::local->counters[wblat::EarlySubmits];
            ring_.submit_and_reap();
        }
    }
    wblat::SlowScope wb_slow_scope(bool heavy) {
        return wblat::SlowScope(
            heavy && wb_group_policy() ? srv_->wb_group_thread(self_->id()) : nullptr, heavy, [&] {
                wblat::wake_slow_waiters(*srv_, *self_, ring_);
                if (ring_.sq_ready()) ring_.submit_and_reap();
            });
    }
    static constexpr bool wb_group_policy() { return true; }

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
    // IO-owned writeback FIFO. Each composite pass visits its captured entries once;
    // deferred entries retain serve_pending as a lifetime/deduplication pin.
    std::deque<Client*> pending_serve_;
    ReleaseBacklog pending_releases_;
    std::map<uint32_t, std::deque<Client*>> pending_handoffs_;  // by the worker they go to
    std::vector<ClientMigration> client_migrations_;  // source-owned until old-ring fence completes
    uint64_t client_transfer_failures_ = 0;
    // the same size keeps every other member's offset (I-2 compares IoLoop offsets too).
    alignas(8) unsigned char boundary_command_storage_[40];
    // One entry per DeferredTimerKind continuation: a parked WAIT, DEBUG SLEEP or CLIENT TRACKING
    // ON, a connection whose peer sent FIN, an accept retry. Ordinary commands never use it.
    std::vector<DeferredTimer> deferred_timers_;
    ScatterArenaPool scatter_pool_;  // touched only by this connection-owning IO thread
    uint32_t reserved_flush_tick_ = 0;
    bool receive_work_pending_ = false;
    alignas(int32_t) unsigned char reserved_writeback_[8]{};
    alignas(uint64_t) unsigned char reserved_pass_clock_[24]{};  // keep subsequent offsets
    static constexpr uint32_t kClientCronMinVisits = 5;
    uint64_t client_cron_beat_ms_ = 0;
    // Who waits here for another worker (AwakeSpell): the tasks in line at this owner, and commands of our
    // connections whose parts are elsewhere. Those come back one by one, so together they count once.
    uint64_t waiting_here() const {
        return fused_executor_->waiting_for_steps() +
               (scatter_pool_.under_way() ||
                self_->atomic_admission_state().active.load(std::memory_order_relaxed) != 0);
    }
    uint32_t waits_ended() const {
        return fused_executor_->waits_ended() + scatter_pool_.ended() + self_->window_patience().back;
    }
    AwakeSpell awake_;
    uint64_t next_cancel_token_ = 0;
    std::array<double, kMaxThreads> accept_burdens_{};  // see accept_burdens()
    uint64_t accept_burdens_pass_ = UINT64_MAX;
    uint64_t lb_pause_id_ =
        0;  // IO-private pass-start snapshot: 0=open, UINT64_MAX=all, else selected id
    uint64_t save_cron_beat_ms_ = 0;
    Server::SaveLook
        save_look_;  // of the elected worker: when it has to look at the schedule again
    uint64_t save_changes_seen_ = 0;  // of the shards here, as of the last beat
    CronRound cron_round_;
    size_t client_cron_cursor_ = 0;
    uint64_t cached_now_ms_ = 0;
    uint32_t cached_now_s_ = 0;
    bool client_cron_started_ = false;
    bool lb_controller_armed_ = false;
    bool lb_wake_all_ = false;       // a step of a drain has news for everybody (lb_wake_all_pass)
    bool save_cron_writer_ = false;  // elected owner, independent of live save/shutdown policy
    static constexpr BoundaryStage kNoBoundarySnapshot = static_cast<BoundaryStage>(UINT8_MAX);
    BoundaryStage boundary_stage_snapshot_ = kNoBoundarySnapshot;
    // planned Client* stay allocated, and no close reads Placement while roles are stored. A
    // converting IO releases it once its ClientPrepare is decided. Uses padding without shifting hot members.
    unsigned char boundary_close_pin_storage_;
    // Planned connections this source dropped (closing at ClientPrepare) in boundary_prepare_epoch_.
    // Owner-private.
    uint32_t boundary_dropped_local_storage_;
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
    uint64_t tls_accept_generation_ = 0;
    bool initialized_ = false;
    uint8_t accept_single_ = 0, accept_syscall_ = 0;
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
    uint64_t reserved_accept_cursor_ = 0;
    uint64_t random_state_ = 0x9e3779b97f4a7c15ULL;

    // Owner-private, borrowed until deferred reclamation; membership is guarded by Client::in_active.
    // A connection whose close has begun is always in here (close_client has taken it out of
    // clients()). Callbacks during the walk can add to it, close and move.
    WalkList<Client> active_;
    std::vector<MultiExecState*> multi_deferred_;
    std::deque<MultiExecState*> pending_multi_cleanups_;
    // Cold live-config cache; keep this tail placement to preserve hot member offsets.
    uint64_t notify_config_version_ = UINT64_MAX;
    bool notify_armed_ = false;
    bool notify_config_armed_ = false;  // keyspace-notification half of notify_armed_
    bool save_config_armed_ = false;
    // The boot wrapper dispatches to a separately compiled engine. Only the
    // instrumented schedule tests run both policies in the same engine.
#ifdef TOMO_MDBQSBR_TEST
    bool strict_order_ = false;
#else
    static constexpr bool strict_order_ = kStrictBuild;
#endif
    uint64_t proto_max_bulk_len_ = 512ull * 1024 * 1024;
    // Boot-latched read-local enable for the fused parser (all frames), plus the slow-log arm
    // for connection-local commands. Cold-tail placement preserves earlier member offsets.
    uint64_t read_local_plan_constructions_ = 0;  // owner-local debug witness, no off-path writes
    bool read_local_bookkeeping_ = false;  // boot-latched; runtime timing never disables ordering
    bool slowlog_armed_ = false;
    SlowlogArm slowlog_arm_{};
    // Chains of keyspace events that may look again whether they can go on. Cold-tail placement and the
    // spare bytes keep the member offsets around it fixed.
    PubSubChainList pubsub_chains_released_;
    std::vector<uint64_t> pubsub_passes_;  // of each worker, see pubsub_worker_stands
    [[maybe_unused]] char
        pubsub_chains_spare_[80 - sizeof(PubSubChainList) - sizeof(std::vector<uint64_t>)];
    // The input counter at the last look for quiet receives, and when the next look is due.
    uint64_t quiet_input_ = 0, quiet_beat_ms_ = 0;
    bool receive_rests_ = false;  // receive_idle has run since the last input
    // Retired connection-fence telemetry slots preserve all following member offsets.
    [[maybe_unused]] const Client* reserved_order_client_ = nullptr;
    [[maybe_unused]] uint64_t reserved_order_id_ = 0;
    // Allocated only when tls-port is non-zero. Slots are released at the same deferred-free fence
    // as Client because in-flight recv/send CQEs point into the BIO pair owned by TlsConn.
    const TlsContext* tls_context_ = nullptr;
    std::vector<std::unique_ptr<TlsConn>> tls_slots_;
    std::vector<uint32_t> tls_free_slots_;
#include "../cmd/climon.inc"
    // Where a connection that left this IO went. Another IO may have looked it up just before and
    // still post here for it. So the new owner installs it, publishes itself, and then asks every
    // IO for a fence. Each answers here, behind the last event it posted under the old address.
    // After the last answer this route is closed, whatever else is in flight.
    struct ClientForwardRoute {
        uint32_t destination = 0;
        uint32_t unanswered = 0;  // IOs that may still post here
        bool tracking = false;
        // Its tracked keys. This IO stays entered for them while the route is open, because the
        // new owner enters itself only when it installs the connection.
        std::vector<std::string> keys;
    };

    // Heap-allocated, non-copyable, non-movable catalog payload. A raw pointer owns it from
    // source-IO preparation through ClientMigration::routing -> ClientTransfer::routing
    // until destination-IO installation or discard. Owns extracted map nodes and unposted events.
    // Client IDs are values. Ownership publication and transfer-queue ordering bracket the
    // install; preparation may fail while rollback still owns the source catalogs.
    struct ClientRoutingMigration {
        using PubSubNode = std::unordered_map<uint64_t, PubSubLocalConn>::node_type;
        using ClimonNode = std::unordered_map<uint64_t, ClimonConn>::node_type;
        using ForwardNode = std::unordered_map<uint64_t, ClientForwardRoute>::node_type;

        PubSubNode pubsub;
        ClimonNode climon;
        ForwardNode forward;
        decltype(PassRequests::paused)::node_type gate;
        std::unordered_set<uint64_t>::node_type arrived;
        // Allocated during reversible preparation, but counted and posted by the destination:
        // the new address for each subscription, the end of the hold, then the fences.
        std::vector<PubSubEvent*> events;
        uint64_t client_id = 0;
        uint32_t source = 0;
        uint32_t destination = 0;

        ~ClientRoutingMigration() {
            for (PubSubEvent* event : events) delete event;
        }
    };
    std::unordered_map<uint64_t, ClientForwardRoute> routing_forward_;
    // Borrowed boot-selected fused executor; keep this cold-tail placement for member offsets.
    FusedExLoop* fused_executor_ = nullptr;
    // Cold safety views into run-loop locals. Streams may retain the IFID view across its one
    // bounded residual rotation; teardown and migration defer while either context owns a Client.
    // Cold teardown/migration state; leave all established hot member offsets intact.
    mutable std::unordered_map<Client*, ClientWorkFence> client_work_fences_;
    // For the first client with tracking (Server::tracking_fence): the connections that had a write under way,
    // with the end of what they had posted, the period, and what has to be shown besides.
    std::vector<std::pair<Client*, uint64_t>> tracking_older_;
    uint64_t tracking_older_since_ = 0;
    uint64_t tracking_older_ticket_ = 0;
    uint64_t tracking_none_left_since_ = 0;  // said for this period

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
        uint32_t  r7_epoll_pass(int received);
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

    // Native listeners and CONFIG rebinds in listener.cc.
    void listener_shutdown();
    void listener_admit(int fd, UrKind kind);
    void listener_stale(io_uring_cqe*, UrKind);
    void listener_install();
    void listener_retry_accept(UrKind);

    // Cold config cache at the tail: established IO members retain their offsets.
    uint64_t client_query_buffer_limit_ = 1024ull * 1024 * 1024;
    IdleBuffers idle_buffers_;
    ArenaDecay arena_decay_;
    // Cold deferred-serve queue. serve_pending supplies both its lifetime pin and its
    // deduplication state, shared with ordinary command/send paths.
    alignas(8) unsigned char boundary_hold_storage_[100];
    // Accept-only state appended so existing request-path offsets stay fixed.
    uint32_t accept_scan_ = 0;
    uint16_t reserved_accept_ = 0;
    // Multishot receive (recv_multishot.inc), appended so existing offsets stay fixed.
    // msr_on_ is boot-latched on the issuer: the engine is io_uring, the probe passed and this
    // ring registered its provided buffers. msr_held_ counts buffers parked by its connections.
    bool msr_on_ = false;
    uint32_t msr_held_ = 0;
    RecvMultishotCounters* msr_stats_ = nullptr;
    RecvBufferRing msr_ring_;
    // An admitted retry can wait on a deadline, barrier or room. Only this
    // IO touches the waiting list. Remote producers still use the MPSC head.
    MultiRetryNode* multi_wait_ = nullptr;
    bool multi_barrier_ = false;
#include "capacity_wait.inc"
    void limit_wait_visit(Client* c, PassVisit<Client>& visit) {
        visit.enter(self_->atomic_admission_state().visit);
        if (!c->capacity_wait() || !capacity_turn_ || capacity_turn_->client != c) return;
        auto& turn = *capacity_turn_;
        turn.bytes = std::min(turn.bytes, visit.limit - c->rpos());
        visit.limit = c->rpos() + turn.bytes;
        if (id_before(visit.end, turn.end))
            turn.end = visit.end;
        else
            visit.end = turn.end;
    }
    size_t client_budget_cursor_ = 0;
    uint64_t shortage_reported_ = 0;
    // Chosen for the shortage and not freed yet, with what their memory was counted for.
    std::vector<std::pair<const Client*, uint64_t>> shortage_victims_;
    TurnLine<Client> turns_;  // refused by the allowance of a pass (visit_active_rotating)
    void client_budget_refresh(Client& c);
    uint32_t client_budget_evict(bool beat = false);
    uint32_t client_budget_pass(uint32_t work);
    bool client_shortage_due() const {
        // Under a busy script nobody is disconnected; the worker takes its part once that is over.
        return output_limit::shortage.due(self_->id(), shortage_reported_) && !script_busy_active_;
    }
    uint32_t client_shortage_pass();
    uint64_t client_shortage_victim(const Client* c);
    void client_shortage_returned(uint64_t promised);
};
// strict_order.cc owns these parser instantiations.
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 0, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 0, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<false, 32, true>(Client*);
extern template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<true, 32, true>(Client*);
// Emit both transports outside the ordinary IO compilation units.
extern template uint32_t IoLoop::visit_active_rotating<false, true, true>();
extern template uint32_t IoLoop::visit_active_rotating<true, true, true>();
extern template uint32_t IoLoop::visit_active_rotating<false, false, true>();
extern template uint32_t IoLoop::visit_active_rotating<true, false, true>();
// The restricted Lua pass has its own template emission site.
// Deletion-control fixtures rename this member and must instantiate that copy.
#ifndef SCRIPTBUSY_CONTROL_HEADER
extern template void IoLoop::script_busy_connections<false>(Op*, bool, uint64_t);
extern template void IoLoop::script_busy_connections<true>(Op*, bool, uint64_t);
#endif

}  // namespace tomo
