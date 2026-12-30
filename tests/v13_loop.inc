// Included inside NetcmdRegression by the v13w1wait units (v13_loop.h).
    using T = CoreConcurrencyTest;
    inline static unsigned failures = 0;
    static void require(bool ok, const char* what) {  // the case could not be set up
        if (ok) return;
        std::printf("  UNARMED %s\n", what);
        std::fflush(stdout);
        ::_exit(2);
    }
    static void check(bool ok, const std::string& what) {
        if (!ok) std::printf("  FAIL %s\n", what.c_str());
        failures += !ok;
    }

    static std::string wire(std::initializer_list<std::string> words) {
        std::string out = "*" + std::to_string(words.size()) + "\r\n";
        for (const auto& word : words) out += "$" + std::to_string(word.size()) + "\r\n" + word + "\r\n";
        return out;
    }
    static std::string bulk(const std::string& value) {
        return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    }
    static Slice slice(const std::string& value) {
        return Slice(value.data(), static_cast<uint32_t>(value.size()));
    }

    template <bool kEp>
    struct Loop {
        T::Fixture<true> f;
        IoLoop& io = f.io;
        unsigned empty_cq = 0;
        uint64_t next_id = 100;
        struct Conn {
            int peer = -1;
            Client* client = nullptr;
            uint64_t id = 0;
        };

        explicit Loop(uint32_t databases = 1) : f(false, 8, 16, databases) {
            const_cast<Config&>(f.server.cfg()).net_io = kEp ? NetIoEngine::Epoll : NetIoEngine::Uring;
            g_ring_epoll_mode = kEp;
            command_bind_server(&f.server);
            std::string error;
            require(acl_initialize(f.server, f.server.cfg(), error), "default ACL");
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                TxnChainTest::quiet_ring(f.loops[tid], empty_cq);
            auto& executor = f.loops[f.io_id];
            io.bind_fused_executor(&executor);
            executor.bind_fused_completion(&io, [](void* loop, Client* client) {
                static_cast<IoLoop*>(loop)->fused_executor_completion(client);
            });
            require(io.init(&f.server, io.self_, "", 0), "the real IO loop");
            io.self_->set_ring(&io.ring_);
            io.self_->set_wb_engine(&io.wb_);
            multi_bind_retry_lane(f.server, f.io_id);
        }

        Conn connect(bool plain_tcp_rules = false) {
            int fds[2];
            require(!::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), "socket pair");
            auto* client = new Client(fds[0]);
            client->set_authenticated(true);
            client->set_acl_user_idx(kAclDefaultUser);
            client->set_id(++next_id);
            f.server.client_accepted();
            io.template adopt_client<kEp, true>(client, !plain_tcp_rules);
            return {fds[1], client, next_id};
        }
        static void send(const Conn& conn, const std::string& bytes) {
            require(::send(conn.peer, bytes.data(), bytes.size(), MSG_DONTWAIT) ==
                        static_cast<ssize_t>(bytes.size()), "peer input");
        }
        // One turn of the IO thread, in run_loop's order.
        void pass() {
            as_thread(f.io_id);
            Server::DatabaseWorkScope work(f.server, f.io_id);
            io.lb_pass_begin();
            io.boundary_pass_begin();
            io.refresh_notify_config();
            if (f.server.climon_armed() != io.climon_armed_cached_) io.climon_refresh_armed();
            io.reap_dead();
            io.cached_now_ms_ = now_ns() / 1000000;
            io.cached_now_s_ = static_cast<uint32_t>(io.cached_now_ms_ / 1000);
            io.ring_.submit_and_reap();
            io.ring_.for_each_cqe([&](io_uring_cqe* cqe) { io.template on_cqe<false, kEp, true>(cqe); });
            if constexpr (kEp)
                (void)io.template epoll_pass<false, false, true>(0);
            else
                io.msr_publish();
            (void)multi_owner_pass_entry(io);
            if (!io.deferred_timers_.empty()) (void)io.deferred_timer_pass(io.cached_now_ms_);
            (void)io.flush_borrow_releases();
            (void)io.template flush_ready<false, kEp, true, false, false>();
            (void)io.template boundary_control_pass<kEp>();
            (void)io.pubsub_drain_events();
            io.pubsub_pass_flush();
            io.ring_.submit_and_reap();
        }
        // One turn of every other thread. They have owners and no connections.
        void owners() {
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                if (tid == f.io_id) continue;  // pass() runs the IO's own owner
                owner(tid);
                answer_fence(tid);
                answer_tracking(tid);
            }
            (void)io.scatter_pool_.refresh_snapshot_floor(f.server, f.io_id);
        }
        // An ACL change or a CLIENT PAUSE asks every IO for the end of what it had accepted
        // (climon_fence_begin). A thread without connections answers at once.
        void answer_fence(uint32_t tid) {
            std::deque<PubSubEvent*> events;
            (void)f.server.thread(tid).take_pubsub_events(events);
            for (PubSubEvent* event : events) {
                if (event->kind == PubSubEventKind::ClientFenceRequest) {
                    f.server.client_scatter_io_replied();
                    f.server.client_scan_end();
                    PubSubEvent* result = io.pubsub_new_event(PubSubEventKind::ClientFenceResult);
                    result->conn_id = event->conn_id;
                    result->op_id = event->op_id;
                    io.pubsub_post(event->origin_io, result);
                }
                io.pubsub_delete_event(event);
            }
        }
        // The first client with tracking waits for the writes that every worker has under way
        // (Server::tracking_fence). One without connections has none.
        void answer_tracking(uint32_t tid) {
            const uint64_t since = f.server.tracking_since();
            if (since && f.server.tracking_fence() >= since) f.server.tracking_none_left(tid, since);
        }
        // What each worker binds once, when it starts.
        void as_thread(uint32_t tid) {
            blocking_bind_executor(&f.server, &f.server.thread(tid), &f.loops[tid].ring());
        }
        void owner(uint32_t tid) {
            as_thread(tid);
            Server::DatabaseWorkScope work(f.server, tid);
            TxnChainTest::run(f.loops[tid]);
            // Its part in a database boundary, as in database_control_pass.
            const auto stage = f.server.boundary_stage();
            if (stage == BoundaryStage::Idle || stage == BoundaryStage::DatabaseRun ||
                !f.server.boundary_stage_owed(tid, stage) ||
                (stage == BoundaryStage::DatabaseExDrain && !TxnChainTest::idle(f.loops[tid])))
                return;
            if (stage > BoundaryStage::DatabaseRun) {
                if (at_swap_step) at_swap_step(tid, stage);
                swap_step(f.server, tid, f.loops[tid].ring(), stage);
            }
            f.server.boundary_ack(tid, stage);
        }
        std::function<void(uint32_t, BoundaryStage)> at_swap_step;
        // The base has no such step.
        static void swap_step(auto& server, uint32_t tid, Ring& ring, BoundaryStage stage) {
            if constexpr (requires { blocking_swap_step(server, server.thread(tid), ring, stage); })
                blocking_swap_step(server, server.thread(tid), ring, stage);
        }
        void turns(unsigned n) {
            while (n--) {
                pass();
                owners();
            }
        }
        // Everything the peer can read now. The flag: the stream has ended.
        static std::string read(const Conn& conn, bool& ended) {
            std::string out;
            char block[65536];
            ssize_t n;
            while ((n = ::recv(conn.peer, block, sizeof(block), MSG_DONTWAIT)) > 0) out.append(block, n);
            ended = n == 0 || (n < 0 && errno != EAGAIN);
            return out;
        }
        static std::string read(const Conn& conn) {
            bool ended = false;
            return read(conn, ended);
        }
        struct Result {
            std::string bytes;
            bool ended = false;
        };
        // Turns until the stream has ended and the server has let go of the connection.
        Result finish(const Conn& conn) {
            Result result;
            const uint64_t limit = now_ns() + 2'000'000'000;
            while (now_ns() < limit && !(result.ended && released(conn))) {
                pass();
                owners();
                result.bytes += read(conn, result.ended);
            }
            return result;
        }
        // Turns until this much has arrived. An empty request only waits.
        std::string ask(const Conn& conn, const std::string& request, size_t want = 1) {
            if (!request.empty()) send(conn, request);
            std::string out;
            bool ended = false;
            for (unsigned i = 0; i < 3000 && out.size() < want && !ended; ++i) {
                pass();
                owners();
                out += read(conn, ended);
            }
            return out;
        }
        // A key of this owner's first shard, in this physical database.
        std::string key(unsigned owner, const char* tag, uint8_t db = 0) {
            const int32_t shard = f.server.thread(owner).shards().front()->id();
            for (unsigned i = 0;; ++i) {
                std::string name = tag + std::to_string(i);
                if (shard_of(name, db) == shard) return name;
            }
        }
        int32_t shard_of(const std::string& name, uint8_t db) {
            return f.server.router().shard_of(
                FlatStore::hash_key(Slice(name.data(), static_cast<uint32_t>(name.size()), db)));
        }
        uint32_t owner_of(const std::string& name, uint8_t db) {
            return f.server.worker_of_shard(shard_of(name, db));
        }
        bool released(const Conn& conn) {
            for (const Client* client : io.self_->clients())
                if (client->id() == conn.id) return false;
            for (const Client* client : io.active_.v)
                if (client->id() == conn.id) return false;
            return true;
        }
    };
