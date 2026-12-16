// Included inside the existing friend fixture. No listener or worker is started.
    static std::string held_info_reply(F& f, const char* section = nullptr) {
        Op op;
        require(op.push_arg(Slice("INFO")), "INFO argument");
        if (section) require(op.push_arg(Slice(section)), "INFO section argument");
        op.spec = command_lookup(Slice("INFO"));
        op.spec->handler(f.server.shard(f.sid()), op);
        return {op.reply.data(), op.reply.size()};
    }
    static void held_info_value(const std::string& body, const std::string& name, uint64_t value) {
        const auto needle = "\r\n" + name + ":" + std::to_string(value) + "\r\n";
        const auto at = body.find(needle);
        require(at != std::string::npos, ("INFO value " + name).c_str());
        require(body.find("\r\n" + name + ":", at + 2) == std::string::npos,
                "INFO field occurs exactly once");
    }
    static void held_info_checks() {
        for (int armed : {0, 1}) {
            F f(ThreadMode::Fused, armed);
            command_bind_server(&f.server);
            require((f.server.held_owners() != nullptr) == (armed != 0),
                    "disabled reorder allocates no held or diagnostic sidecar");
            for (const char* selection : std::array<const char*, 5>{nullptr, "DEFAULT", "ALL", "EVERYTHING", "hElD"}) {
                const auto body = held_info_reply(f, selection);
#if TOMO_HELD_INFO
                require(body.find("# Held\r\n") != std::string::npos, "INFO selects Held");
                held_info_value(body, "held_info_enabled", 1);
                held_info_value(body, "held_info_armed", armed);
                held_info_value(body, "held_info_threads", 8);
                for (unsigned tid = 0; tid < 8; ++tid) {
                    const auto prefix = "held_thread_" + std::to_string(tid) + "_";
                    for (auto name : r7::held_fields) held_info_value(body, prefix + name, 0);
                    for (auto name : r7::HeldInfo::names) held_info_value(body, prefix + name, 0);
                }
                held_info_value(body, "held_learn_publications", 0);
                held_info_value(body, "held_learn_rank_changes", 0);
                held_info_value(body, "held_learn_value_demotions", 0);
                held_info_value(body, "held_learn_threshold_ns", armed ? 8192 : 0);
                held_info_value(body, "held_learn_reference_ns", armed ? 128 : 0);
                held_info_value(body, "held_learn_get_rank", armed ? 1 : 0);
                held_info_value(body, "held_learn_lpos_rank", armed ? 2 : 0);
                for (auto name : {"get_samples", "get_tail_ppm", "lpos_samples", "lpos_tail_ppm"})
                    held_info_value(body, std::string("held_learn_") + name, 0);
#else
                require(body.find("# Held") == std::string::npos &&
                        body.find("held_info_") == std::string::npos, "disabled build has no Held section");
#endif
                if (selection && std::string(selection) == "hElD")
                    require(body.find("# Server") == std::string::npos, "Held selection excludes Server");
            }
            for (auto selection : {"SERVER", "STATS", "not-a-section"})
                require(held_info_reply(f, selection).find("# Held") == std::string::npos,
                        "unselected Held section stays absent");
            command_bind_server(nullptr);
        }
#if TOMO_HELD_INFO
        held_info_workload();
        held_info_deep();
#endif
        std::puts("PASS held INFO: selection, schema, snapshots, allocation, workload");
    }
#if TOMO_HELD_INFO
    static void held_info_workload() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1), b(-1), c(-1); f.client(a, 1); f.client(b, 2); f.client(c, 3);
        auto slow = *command_lookup(Slice("LPOS")), get = *command_lookup(Slice("GET"));
        slow.handler = slow.handler_notify = record19;
        get.handler = get.handler_notify = record19;
        enqueue(f, task(f, a, slow, 0));
        for (unsigned i = 1; i <= 3; ++i) enqueue(f, task(f, a, get, i));
        enqueue(f, task(f, b, get, 4));
        f.drain();
        require(state(f).size == 4 && seen == std::vector<uint64_t>{4},
                "LPOS and followers held while independent GET passes");
        const std::string prefix = "held_thread_0_";
        auto expect = [&](const char* name, uint64_t value) {
            held_info_value(held_info_reply(f, "HELD"), prefix + name, value);
        };
        expect("held_now", 4); expect("held_peak", 4); expect("follower_holds", 3);
        expect("short_pass_held", 1); expect("protection_holds", 1);
        expect("long_holds", 1); expect("short_follower_holds", 3);
        expect("oldest_since_ns", 1000); expect("protected_now", 1);
        // INFO must not read owner-private counters even when they are newer.
        const auto peak = state(f).counts[r7::HeldPeak];
        state(f).counts[r7::HeldPeak] = 123;
        expect("held_peak", peak);
        state(f).counts[r7::HeldPeak] = peak;
        clock_ns = state(f).service_end;
        f.loop.held_owner_service([](void*) { return true; });
        expect("held_now", 3); expect("held_admissions", 1); expect("service_gave_way", 1);
        clock_ns = state(f).service_end;
        f.loop.held_owner_service();
        expect("held_now", 0); expect("held_admissions", 4);
        expect("follower_batches", 1); expect("follower_batch_tasks", 3);
        expect("follower_batch_max", 3); expect("follower_batch_2_3", 1);
        expect("service_units", 2); expect("service_calls", 2); expect("shallow_services", 2);
        expect("service_elapsed_ns", 13000); expect("service_max_ns", 10000);
        expect("service_drained", 1); expect("unit_max_ns", 10000); expect("held_wait_max_ns", 10000);
        expect("oldest_since_ns", 0);
        state(f).rotation_ns = state(f).last_short_ns + r7::kHeldProtectNs + 1;
        clock_ns = state(f).rotation_ns;
        enqueue(f, task(f, a, slow, 5)); f.drain();
        require(!state(f).size && seen.back() == 5, "expired protection runs lone LPOS immediately");
        f.loop.held_owner_service(); // idle publication, using the existing rotation clock
        expect("unprotected_runs", 1); expect("protected_now", 0);
        state(f).last_short_ns = state(f).rotation_ns;
        enqueue(f, task(f, a, slow, 6)); f.drain();
        state(f).rotation_ns += r7::kHeldProtectNs + 1; clock_ns = state(f).rotation_ns;
        enqueue(f, task(f, c, slow, 7)); f.drain();
        expect("protection_holds", 2); expect("backlog_holds", 1);
        f.loop.snapshot_owner_state_ = FusedExLoop::SnapshotOwnerState::Frozen;
        f.loop.held_owner_service();
        expect("service_frozen", 1); expect("held_now", 2);
        f.loop.snapshot_owner_state_ = FusedExLoop::SnapshotOwnerState::None;
        finish(f);
        command_bind_server(&f.server);
        // Unique sentinels catch omitted, swapped or accidentally aggregated fields/owners.
        for (unsigned tid = 0; tid < 8; ++tid) {
            auto& held = *f.server.held_owner(tid);
            for (unsigned i = 0; i < r7::HeldCounters; ++i) held.snapshot[i].store(1000 * tid + i);
            for (unsigned i = 0; i < r7::HeldInfo::Fields; ++i) held.info.snapshot[i].store(10000 + 1000 * tid + i);
        }
        f.server.held_owner(7)->snapshot[r7::HeldPeak].store(UINT64_MAX);
        const auto body = held_info_reply(f, "HELD");
        for (unsigned tid = 0; tid < 8; ++tid) {
            const auto p = "held_thread_" + std::to_string(tid) + "_";
            for (unsigned i = 0; i < r7::HeldCounters; ++i)
                held_info_value(body, p + r7::held_fields[i], tid == 7 && i == r7::HeldPeak ? UINT64_MAX : 1000 * tid + i);
            for (unsigned i = 0; i < r7::HeldInfo::Fields; ++i)
                held_info_value(body, p + r7::HeldInfo::names[i], 10000 + 1000 * tid + i);
        }
        command_bind_server(nullptr);
    }
    static void held_info_deep() {
        F f(ThreadMode::Fused, 1); init(f);
        auto slow = *command_lookup(Slice("LPOS"));
        slow.handler = slow.handler_notify = record19;
        std::vector<std::unique_ptr<Client>> clients;
        for (unsigned i = 0; i < 128; ++i) {
            clients.push_back(std::make_unique<Client>(-1)); f.client(*clients.back(), i + 1);
            enqueue(f, task(f, *clients.back(), slow, i));
            if ((i + 1) % kExecBatch == 0) f.drain();
        }
        require(state(f).size == 128, "deep workload must arm all four depth tiers");
        const auto base = clock_ns;
        for (unsigned i = 0; i < 4; ++i) {
            clock_ns = base + i * r7::kHeldDeepStepNs;
            require(state(f).deep_multiplier(clock_ns) == i + 1, "deep ramp crosses each level");
        }
        f.loop.held_owner_service([](void*) { return true; });
        require(state(f).size == 108, "deep rule A spends four full quanta despite ready work");
        auto expect = [&](const char* name, uint64_t value) {
            held_info_value(held_info_reply(f, "HELD"), std::string("held_thread_0_") + name, value);
        };
        expect("deep_level", 4); expect("deep_active", 1); expect("deep_steps_up", 3);
        expect("deep_episodes", 1); expect("deep_time_limited_peak", 128);
        expect("deep_services", 1); expect("deep_units", 20);
        expect("service_timed", 1); expect("service_gave_way", 0); expect("budget_last_ns", 200000);
        for (auto name : {"deep_level_1_ns", "deep_level_2_ns", "deep_level_3_ns"})
            expect(name, r7::kHeldDeepStepNs);
        for (auto name : {"deep_multiplier_1", "deep_multiplier_2", "deep_multiplier_3"}) expect(name, 1);
        expect("deep_multiplier_4", 2);
        f.loop.held_admit_all(r7::BarrierAdmissions);
        state(f).end_deep(clock_ns);
        clock_ns += 3 * r7::kHeldDeepStepNs;
        state(f).deep_multiplier(clock_ns); state(f).publish();
        expect("deep_level", 1); expect("deep_active", 0); expect("deep_steps_down", 3);
        expect("deep_up_ns", 0); expect("deep_since_ns", 0); expect("held_now", 0);
        uint64_t residence = 0;
        for (unsigned i = 0; i < 4; ++i) residence += state(f).counts[r7::DeepLevel1Ns + i];
        require(residence == clock_ns - base, "deep residence accounts for all observed elapsed time");
        finish(f);
    }
#endif
