// The server's own counters in INFO, a block per mechanism. Included in cmd_info (t_server.cc).
        body += ring_boot_info;
// Read the stable physical sink only while the lane is armed. Each relaxed
// gauge is independent. Age covers the current continuously nonempty period.
if (g_server && g_server->read_local_enabled()) {
    const uint64_t sample = now_ns();
    for (uint32_t tid = 0; tid < g_server->nthreads(); ++tid) {
        const auto* sink = g_server->thread(tid).read_local_retire_sink_or_null();
        const auto* cache = sink ? sink->block_cache : nullptr;
        if (!cache) continue;
        const auto since = cache->pending_since_ns.load(std::memory_order_relaxed);
        appendf(body, "rl_retire_%u:capacity=%u,pending_bytes=%zu,resize_bytes=%zu,"
                      "cache_bytes=%zu,busy_ns=%llu,denied_growth=%llu\r\n", tid,
                cache->capacity.load(std::memory_order_relaxed),
                cache->pending_bytes.load(std::memory_order_relaxed),
                cache->resize_bytes.load(std::memory_order_relaxed),
                cache->bytes.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(since && since <= sample ? sample - since : 0),
                static_cast<unsigned long long>(cache->denied_growth.load(std::memory_order_relaxed)));
    }
}
        // What the byte bound of one logical root (client-output-buffer-limit pubsub, hard) or
        // memory pressure cost: keyspace events lost with their size, and single invalidations
        // replaced by whole-cache ones. notify_events_dropped counts the events.
        if (g_server)
            appendf(body, "notify_events_dropped_bytes:%llu\r\ntracking_flush_fallbacks:%llu\r\n",
                    static_cast<unsigned long long>(g_server->notify_events_dropped_bytes()),
                    static_cast<unsigned long long>(g_server->tracking_flushes()));
        // Identify only the active routing material, including after recovery.
        // Do not expose seed words or change any hash inputs. Join DEBUG
        // LBSIGNALS and the workload census by this ID outside the timed run.
        if (g_server) {
            const uint64_t sip[] = {g_sip_k0, g_sip_k1};
            const bool keyed = g_hash_kind == HashKind::SipHash12;
            const auto id = auth_password_digest(Slice(
                reinterpret_cast<const char*>(keyed ? sip : &g_hash_seed),
                keyed ? sizeof(sip) : sizeof(g_hash_seed)));
            appendf(body, "placement_seed_id:%s-%016llx\r\nplacement_shards:%u\r\n",
                    keyed ? "siphash" : "mix64", static_cast<unsigned long long>(id[0]),
                    g_server->nshards());
        }
        {
            const auto& z = zc::boot;
            appendf(body, "zc_boot_request:%lld\r\nzc_boot_effective:%u\r\n"
                          "zc_boot_generation:%llu\r\nzc_boot_status:%s\r\n"
                          "zc_boot_tested:%u\r\nzc_boot_upper:%u\r\n"
                          "zc_boot_trials:%llu\r\nzc_boot_ns:%llu\r\n"
                          "zc_boot_scratch:%llu\r\nzc_boot_peak:%llu\r\nzc_boot_null_ns:%llu\r\n",
                    static_cast<long long>(z.request), z.effective,
                    static_cast<unsigned long long>(zc::boot_generation),
                    z.status(), z.tested, z.upper,
                    static_cast<unsigned long long>(z.trials),
                    static_cast<unsigned long long>(z.elapsed),
                    static_cast<unsigned long long>(z.scratch),
                    static_cast<unsigned long long>(z.peak),
                    static_cast<unsigned long long>(z.null_error));
        }
#ifndef TOMO_B5_MERIT
        appendf(body, "zc_effective:%u\r\nzc_generation:%llu\r\nzc_draining:%u\r\n"
                      "zc_status:%s\r\nzc_upper:%u\r\nzc_tested:%u\r\nzc_probe_ns:%llu\r\n"
                      "zc_trials:%llu\r\nzc_scratch:%llu\r\nzc_peak:%llu\r\nzc_null_ns:%llu\r\n",
                loans.active.effective, static_cast<unsigned long long>(loans.generation),
                unsigned(loans.drain != nullptr || loans.kept), loans.active.status(), loans.active.upper,
                loans.active.tested, static_cast<unsigned long long>(loans.active.elapsed),
                static_cast<unsigned long long>(loans.active.trials),
                static_cast<unsigned long long>(loans.active.scratch),
                static_cast<unsigned long long>(loans.active.peak),
                static_cast<unsigned long long>(loans.active.null_error));
#endif
// Each INFO specialization sees the complete Config type. The strict boot
// bridge reads these fields via uint32_t at the offsets exported by main.
static_assert(std::is_same_v<decltype(Config::strict_order), uint32_t>);
static_assert(std::is_same_v<decltype(Config::atomic), uint32_t>);
// Kernel ceiling at boot. A failed somaxconn query leaves the effective value unknown.
if (g_server)
    appendf(body, "tcp_backlog_requested:%u\r\ntcp_backlog_effective:%d\r\n",
            g_server->cfg().tcp_backlog, g_server->effective_tcp_backlog());
if (g_server) {
    const auto& p = pressure;
    auto bytes = [&](const char* name, uint64_t value) {
        appendf(body, "%s:%llu\r\n", name, static_cast<unsigned long long>(value));
    };
    bytes("atomic_cached_bytes", p.cached);
    bytes("atomic_metadata_and_loan_bytes", p.retained);
    if (g_server->read_local_enabled()) {
        bytes("hash_view_boot_ceiling", g_server->view_ceiling());
        bytes("hash_view_ceiling", p.ceiling);
        bytes("hash_view_limit", p.limit);
        bytes("hash_view_headroom", p.headroom);
        bytes("hash_view_debt", p.debt);
        bytes("hash_view_directory_bytes", p.directory);
        bytes("hash_view_physical_bytes", p.physical);
        bytes("hash_view_live_bytes", p.live);
        bytes("hash_view_reserved_bytes", p.reserved);
        const auto arrays = p.physical - p.directory;
        bytes("hash_view_retired_bytes", arrays - p.live);
        bytes("hash_view_shed_bytes", p.shed);
        bytes("hash_view_refusals", p.refused);
    }
}
        if (g_server && g_server->nthreads()) {
            const auto slots = g_server->thread(0).task_capacity(0);
            appendf(body, "task_lane_slots:%u\r\ntask_lane_mask:%u\r\n"
                          "task_lane_stride_bytes:%zu\r\nread_local_lane_slots:%u\r\n",
                    slots, slots ? slots - 1 : 0, std::max<size_t>(kCacheLine, sizeof(Task) * slots),
                    g_server->read_local_enabled() ? slots : 0);
        }
// Per-reader, cumulative since boot. Count actual copied bytes including
// direct output. Code-only replies occupy no private byte buffer.
if (g_server && g_server->read_local_enabled()) {
    for (uint32_t tid = 0; tid < g_server->nthreads(); ++tid) {
        const auto& stats = g_server->thread(tid).read_local_capture_stats();
        const auto result = [&](const char* name, const ReadLocalCaptureStats::Result& value) {
            appendf(body, "rl_capture_%u_%s:commands=%llu,bytes=%llu\r\n", tid, name,
                    static_cast<unsigned long long>(value.commands.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(value.bytes.load(std::memory_order_relaxed)));
        };
        result("validated", stats.accepted);
        result("pending", stats.pending);
        result("generation", stats.generation);
        result("topology", stats.topology);
        result("expired", stats.expired);
        result("typed", stats.typed);
        result("view", stats.view);
        result("scratch", stats.scratch);
        result("keymiss", stats.keymiss);
        appendf(body, "rl_capture_%u_scratch_bytes:live=%zu,peak=%zu\r\n", tid,
                stats.live_bytes.load(std::memory_order_relaxed),
                stats.peak_bytes.load(std::memory_order_relaxed));
    }
}
if (g_server) {
    uint64_t missing = 0, unannounced = 0, timers = 0;
    for (uint32_t tid = 0; tid < g_server->nthreads(); ++tid) {
        const auto& idle = g_server->idle_stats(tid);
        missing += idle.wakes_missing.load(std::memory_order_relaxed);
        unannounced += idle.work_unannounced.load(std::memory_order_relaxed);
        timers += idle.timer_returns.load(std::memory_order_relaxed);
#ifdef TOMO_PARK_NET_MS
        if (auto* ring = g_server->thread(tid).ring()) {
            const auto& s = ring->sample();
            appendf(body, "park_sample_%u:selected=%lu,matched=%lu,missing=%lu,ambiguous=%lu,"
                    "previous_ns=%lu,latest_ns=%lu,raw_max_ns=%lu,episode_max_ns=%lu\r\n",
                    tid, s.selected.load(), s.matched.load(), s.missing.load(), s.ambiguous.load(),
                    s.previous_ns.load(), s.latest_ns.load(), s.raw_max_ns.load(), s.episode_max_ns.load());
        }
#endif
    }
    appendf(body, "park_wakes_missing:%llu\r\npark_work_unannounced:%llu\r\n"
            "park_timer_returns:%llu\r\n", static_cast<unsigned long long>(missing),
            static_cast<unsigned long long>(unannounced), static_cast<unsigned long long>(timers));
    appendf(body, "atomic_version_waits:%llu\r\n",
            static_cast<unsigned long long>(g_server->version_waits()));
}
if (g_server)
    appendf(body, "maxmemory_clients_limit:%llu\r\n",
            static_cast<unsigned long long>(g_server->client_budget.limit()));
appendf(body, "function_library_bytes:%llu\r\n",
        static_cast<unsigned long long>(function_library_bytes()));
// c1p INFO fields. Nothing is printed until DEBUG HANDOFF has been used.
if (g_server && g_server->nthreads()) {
    const auto& stats = g_server->handoff_board().stats;
    auto read = [](const std::atomic<uint64_t>& cell) {
        return static_cast<unsigned long long>(cell.load(std::memory_order_relaxed));
    };
    auto lifted = [&](shard_seal::Lift why) { return read(stats.lifted[static_cast<size_t>(why)]); };
    if (read(stats.installed) || read(stats.refused))
        appendf(body,
                "handoff_started:%llu\r\nhandoff_refused:%llu\r\nhandoff_moved:%llu\r\n"
                "handoff_lifted_deadline:%llu\r\nhandoff_lifted_withdrawn:%llu\r\n"
                "handoff_lifted_log:%llu\r\nhandoff_lifted_room:%llu\r\n"
                "handoff_latch_last_ns:%llu\r\nhandoff_latch_max_ns:%llu\r\n"
                "handoff_claim_last_ns:%llu\r\nhandoff_claim_max_ns:%llu\r\n"
                "handoff_allowance_ns:%llu\r\nhandoff_retire_waits:%llu\r\n"
                "handoff_retire_entries:%llu\r\nhandoff_log_waits:%llu\r\n"
                "handoff_reader_wakes:%llu\r\nhandoff_log_wakes:%llu\r\n"
                "handoff_frames_held:%llu\r\nhandoff_starts_held:%llu\r\n"
                "handoff_debts_held:%llu\r\nhandoff_stale_answers:%llu\r\n"
                "handoff_held_ns:%llu\r\n",
                read(stats.installed), read(stats.refused), read(stats.moved),
                lifted(shard_seal::Lift::Deadline), lifted(shard_seal::Lift::Withdrawn),
                lifted(shard_seal::Lift::Log), lifted(shard_seal::Lift::Room), read(stats.latch_ns),
                read(stats.latch_max_ns), read(stats.claim_ns), read(stats.claim_max_ns),
                static_cast<unsigned long long>(g_server->handoff_board().allowance()),
                read(stats.retire_waits), read(stats.retire_entries), read(stats.log_waits),
                read(stats.reader_wakes), read(stats.log_wakes), read(stats.frames_held),
                read(stats.starts_held), read(stats.debts_held), read(stats.stale_answers),
                read(stats.held_ns));
}
// The owner publishes totals, the observer never walks either index.
if (g_server) {
    uint64_t bytes = 0, visits = 0, deficit = 0, actions = 0;
    uint64_t key = 0, field = 0, action = 0, service = 0;
    for (uint32_t sid = 0; sid < g_server->nshards(); ++sid) {
        const auto& stats = g_server->shard(sid).store().calendar_stats();
        bytes += stats.expiry_bytes.load(std::memory_order_relaxed);
        visits += stats.victim_slots.load(std::memory_order_relaxed);
        actions += stats.actions.load(std::memory_order_relaxed);
        deficit = std::max(deficit, stats.peak_deficit.load(std::memory_order_relaxed));
        key = std::max(key, stats.key_overdue_ms.load(std::memory_order_relaxed));
        field = std::max(field, stats.field_overdue_ms.load(std::memory_order_relaxed));
        action = std::max(action, stats.action_ns.load(std::memory_order_relaxed));
        service = std::max(service, stats.service_ns.load(std::memory_order_relaxed));
    }
    appendf(body, "expiry_calendar_bytes:%lu\r\nexpiry_maintenance_actions:%lu\r\n"
                  "expiry_key_overdue_ms_max:%lu\r\nexpiry_field_overdue_ms_max:%lu\r\n"
                  "expiry_action_ns_max:%lu\r\nexpiry_service_ns_max:%lu\r\n"
                  "eviction_examined_slots:%lu\r\neviction_deficit_bytes_max:%lu\r\n",
            bytes, actions, key, field, action, service, visits, deficit);
}
        if (g_server && g_server->scatter_memory()) {
            const auto& rows = g_server->scatter_memory();
            uint64_t deferred = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t)
                deferred += rows[t].deferred_bytes.load(std::memory_order_relaxed);
            appendf(body, "scatter_deferred_bytes:%llu\r\n", (unsigned long long)deferred);
            auto classes = [&](const char* name, auto member) {
                uint64_t total = 0;
                for (unsigned i = 0; i < std::size(rows[0].*member); ++i) {
                    uint64_t blocks = 0, allocations = 0;
                    for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                        const auto& entry = (rows[t].*member)[i];
                        blocks += entry.blocks.load(std::memory_order_relaxed);
                        allocations += entry.allocations.load(std::memory_order_relaxed);
                    }
                    if (!allocations && !blocks) continue;
                    total += blocks << i;
                    appendf(body, "scatter_%s_%zu_bytes:%llu\r\nscatter_%s_%zu_allocations:%llu\r\n",
                            name, size_t{1} << i, (unsigned long long)(blocks << i),
                            name, size_t{1} << i, (unsigned long long)allocations);
                }
                appendf(body, "scatter_%s_bytes:%llu\r\n", name, (unsigned long long)total);
            };
            classes("arena", &ScatterMemory::arena);
            classes("gather", &ScatterMemory::gather);
        }
// Count unlinked collection wrappers, including partially drained ones.
if (g_server) {
    uint64_t pending = 0;
    for (uint32_t sid = 0; sid < g_server->nshards(); ++sid)
        pending += g_server->shard(sid).store().pending_destruction();
    appendf(body, "reclaim_pending_objects:%lu\r\n", pending);
}
// Counters are per physical worker. Never request a watch or wake an owner
// to satisfy an INFO query.
if (auto* pulls = g_server ? g_server->shard_pulls() : nullptr) {
    for (unsigned i=0; i<g_server->nthreads(); ++i) {
        const auto& c = pulls->counts(i);
        auto read = [](const auto& v) {
            return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
        };
        appendf(body,
                "shard_pull_%u:probes=%llu,notices=%llu,wakes=%llu,timers=%llu,visits=%llu,"
                "empty=%llu,candidates=%llu,attempts=%llu,refusals=%llu,moves=%llu,"
                "remote_writes=%llu,control_ns=%llu,cost_ns=%llu,matches=%llu,"
                "last_price_ns=%llu,last_gain_ns=%llu,levels=%llu,"
                "unsure=%llu,unpaid=%llu,to_busy=%llu,to_idle=%llu,clients=%llu,undone=%llu,"
                "price_cost_ns=%llu,price_failed_ns=%llu,price_unearned_ns=%llu\r\n",
                i,read(c.probes),read(c.notices),read(c.wakes),read(c.timers),read(c.visits),
                read(c.empty),read(c.candidates),read(c.attempts),read(c.refusals),read(c.moves),
                read(c.writes),read(c.control_ns),read(c.cost_ns),read(c.matches),
                read(c.last_price),read(c.last_gain),read(c.levels),
                read(c.unsure),read(c.unpaid),read(c.to_busy),read(c.to_idle),read(c.clients),
                read(c.useless),read(c.price_cost),read(c.price_failed),read(c.price_unearned));
    }
}
