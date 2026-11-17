// Included inside CoreConcurrencyTest: serverless idle close scheduling.
    template <bool Fused>
    static void closefence(bool kernel_hold) {
        using T = CoreConcurrencyTest;
        T::Fixture<Fused> f(false);
        unsigned empty_cq = 0;
        if constexpr (Fused) {
            f.io.fused_executor_ = &f.loops[f.io_id];
            auto& cq = f.loops[f.io_id].ring_.raw()->cq;
            cq.khead = cq.ktail = &empty_cq;
        }
        T::require(f.io.idle_timeout_ms() > 1, "ordinary idle park unchanged");
        auto* client = new Client(-1);
        f.client(*client);
        f.server.client_accepted();
        client->mark_closing();
        client->set_recv_armed(kernel_hold); // model an owed kernel completion
        std::optional<Server::ClientWorkScope> executor(std::in_place, f.server, f.source);
        T::require(f.server.client_work_epoch(f.source) & 1, "executor inside work scope");
        f.io.close_client(client);
        T::require(!client->dead() && f.server.live_clients() == 1,
                   "live executor or kernel buffer retains slot");
        auto sweep = [&] {
            if (kernel_hold)
                f.io.template sweep<false, false, false, Fused>();
            else
                f.io.template sweep<false, false, true, Fused>();
        };
        // End a real mask-independent pre-park sweep with no activity. A close whose
        // fence is false contributes no work; the bounded wait must carry its retry.
        sweep();
        T::require(!client->dead() && client->in_active(), "pending close stays reachable");
        T::require(f.server.close_fence_waits() == 1, "one waited close, not one per audit");
        // Deterministically age the owner-only timestamp; no wall-clock sleep/tolerance.
        f.io.client_work_fences_.at(client).close_started_ns -= 10000;
        const auto wait = f.io.idle_timeout_ms();
        T::require(wait <= 1, "park leaves slot held beyond the 1ms audit bound");
        // No client event: the executor finishes its pass and goes idle. Its normal
        // scope destructor publishes even BEFORE parking, in both production images.
        executor.reset();
        T::require(!(f.server.client_work_epoch(f.source) & 1), "idle executor epoch is even");
        if (kernel_hold) {
            sweep();
            T::require(!client->dead() && f.server.live_clients() == 1,
                       "epoch progress cannot waive kernel completion");
            client->set_recv_armed(false);
        }
        // Model the timeout's next pass, without sleeping or a retry loop. Keep an
        // IO work scope active to check that its own synchronous epoch is excluded.
        {
            Server::ClientWorkScope io_work(f.server, f.io_id);
            sweep();
        }
        T::require(client->dead() && f.server.live_clients() == 0,
                   "one post-timeout sweep releases slot without further activity");
        T::require(f.server.close_fence_waits() == 1 && f.server.close_fence_wait_max_us() >= 10 &&
                       f.io.client_work_fences_.empty(),
                   "wait accounting and lifetime sidecar finish once");
        T::require(f.io.idle_timeout_ms() > 1, "last close restores ordinary park");
        command_bind_server(&f.server);
        Op info;
        info.push_arg(Slice("INFO")); info.push_arg(Slice("STATS"));
        command_lookup(Slice("INFO"))->handler(f.server.shard(0), info);
        const std::string body(info.reply.data(), info.reply.size());
        const std::string count_row = "client_close_fence_waits:1\r\n";
        const std::string max_row = "client_close_fence_wait_max_us:" +
            std::to_string(f.server.close_fence_wait_max_us()) + "\r\n";
        T::require(body.find(count_row) != std::string::npos &&
                       body.find(count_row, body.find(count_row) + 1) == std::string::npos &&
                       body.find(max_row) != std::string::npos,
                   "INFO STATS exposes the count and longest wait");
        command_bind_server(nullptr);
        f.io.reap_dead(); f.io.reap_dead();
        T::require(f.io.dead_next_.empty() && f.io.dead_ready_.empty(), "deferred free unchanged");

        // A close already at quiescence must not increment wait statistics.
        client = new Client(-1);
        f.client(*client); f.server.client_accepted(); client->mark_closing();
        f.io.close_client(client);
        T::require(client->dead() && f.server.close_fence_waits() == 1,
                   "quiescent close is not a waited close");
        f.io.reap_dead(); f.io.reap_dead();
        std::printf("PASS closefence db0=%u fused=%u kernel_hold=%u bound=1ms/one-sweep\n",
                    unsigned(kSingleDatabase), unsigned(Fused), unsigned(kernel_hold));
    }
