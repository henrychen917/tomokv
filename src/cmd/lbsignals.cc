// lbsignals.cc — capture + derive + render for the LB signal read side. See src/core/lbsignals.h
// for the contract; this file is the one place cross-thread counter reads happen.
#include "../core/lbsignals.h"

#include <cinttypes>
#include <cstdarg>
#include <cstdio>

#include "../core/server.h"
#include "../core/shard.h"

namespace tomo {

// The wall-time sinks use the raw binding API. All other loop and
// placement counters publish directly from their single owner.
static inline uint64_t rd(const OwnerCounter& f) { return f.load(); }
static inline uint64_t rd(const uint64_t& f) { return owner_load(f); }
static inline uint64_t clamp_age(uint64_t value) { return std::min(value, kLbAgeSaneMaxUs); }
static inline double clamp_age(double value) {
    return std::min(value, static_cast<double>(kLbAgeSaneMaxUs));
}
static LbSnapshot capture(Server& srv, bool watch) {
    LbSnapshot snap;
    snap.stamp_ns = now_ns();
    const uint32_t nt = srv.nthreads();
    snap.threads.reserve(nt);
    for (uint32_t tid = 0; tid < nt; tid++) {
        if (watch) {
            if (auto* a = srv.fused_drain_budget(tid).load_account()) {
                pull::Snapshot snapshot;
                if (a->take(snapshot)) snap.accounts.emplace_back(tid, std::move(snapshot));
                a->request();
            }
        }
        ThreadCtx& t = srv.thread(tid);
        const Role role = t.role();
        if (role == Role::Idle) continue;
        const LoopSignals& s = t.sig();
        LbThreadRow r;
        r.tid = tid;
        r.role = role;
        r.domain = t.domain();
        // The owner maintains an atomic publication beside its private client vector. Capture must
        // never inspect the vector cross-thread: even a size-only read would race reallocation.
        const bool serves_clients = srv.serves_clients(role);
        const bool owns_shards = srv.owns_shards(role);
        r.clients = serves_clients ? t.client_count() : 0;
        r.accept_inflight = serves_clients ? srv.accept_inflight(tid) : 0;
        snap.client_threads += serves_clients;
        r.iterations = rd(s.iterations);
        r.ops = rd(s.ops);
        r.busy_ns = rd(s.busy_ns);
        r.idle_ns = rd(s.idle_ns);
        r.cpu_ns = rd(s.cpu_ns);
        r.depth_sum = rd(s.depth_sum);
        r.depth_samples = rd(s.depth_samples);
        r.queue_delay_samples = rd(s.queue_delay_samples);
        r.queue_delay_ewma_us = clamp_age(static_cast<double>(rd(s.queue_delay_ewma_x256)) / 256.0);
        r.oldest_age_us = clamp_age(rd(s.oldest_age_us));
        r.oldest_age_samples = rd(s.oldest_age_samples);
        r.oldest_age_ewma_us = clamp_age(static_cast<double>(rd(s.oldest_age_ewma_x256)) / 256.0);
        r.oldest_age_min_us = clamp_age(rd(s.oldest_age_min_us));
        r.oldest_age_max_us = clamp_age(rd(s.oldest_age_max_us));
        r.full_events = rd(s.full_events);
        const MaskedQueueDiagnostics masked = t.task_inbox_diagnostics();
        r.masked_lane_high_water = masked.lane_high_water;
        r.masked_lane_full_events = masked.lane_full_events;
        r.masked_arena_occupancy_at_lane_full_sum = masked.arena_occupancy_at_lane_full_sum;
        r.masked_arena_capacity_at_lane_full_sum = masked.arena_capacity_at_lane_full_sum;
        r.wakes_sent = rd(s.wakes_sent);
        r.wakes_recv = rd(s.wakes_recv);
        r.spins = rd(s.spins);
        // In fused mode both capabilities are true and the one physical loop owns both bodies of
        // work. Never manufacture separate io/ex service costs from that combined counter set.
        LbRoleRollup& roll = snap.fused;
        roll.threads++;
        roll.ops += r.ops;
        roll.busy_ns += r.busy_ns;
        roll.idle_ns += r.idle_ns;
        roll.cpu_ns += r.cpu_ns;
        roll.depth_sum += r.depth_sum;
        roll.depth_samples += r.depth_samples;
        roll.queue_delay_samples += r.queue_delay_samples;
        roll.queue_delay_ewma_weighted +=
            r.queue_delay_ewma_us * static_cast<double>(r.queue_delay_samples);
        roll.oldest_age_samples += r.oldest_age_samples;
        roll.oldest_age_ewma_weighted +=
            r.oldest_age_ewma_us * static_cast<double>(r.oldest_age_samples);
        if (r.oldest_age_samples) {
            if (roll.oldest_age_first) {
                roll.oldest_age_min_us = r.oldest_age_min_us;
                roll.oldest_age_max_us = r.oldest_age_max_us;
                roll.oldest_age_first = false;
            } else {
                roll.oldest_age_min_us = std::min(roll.oldest_age_min_us, r.oldest_age_min_us);
                roll.oldest_age_max_us = std::max(roll.oldest_age_max_us, r.oldest_age_max_us);
            }
        }
        roll.full_events += r.full_events;
        roll.masked_lane_high_water =
            std::max(roll.masked_lane_high_water, r.masked_lane_high_water);
        roll.masked_lane_full_events += r.masked_lane_full_events;
        roll.masked_arena_occupancy_at_lane_full_sum += r.masked_arena_occupancy_at_lane_full_sum;
        roll.masked_arena_capacity_at_lane_full_sum += r.masked_arena_capacity_at_lane_full_sum;
        snap.threads.push_back(r);
    }
    const uint32_t ns = srv.nshards();
    snap.shards.reserve(ns);
    bool owner_seen[kMaxThreads] = {};
    for (uint32_t sid = 0; sid < ns; sid++) {
        Shard& sh = srv.shard(static_cast<int32_t>(sid));
        const Shard::Stats& st = sh.stats();
        LbShardRow r;
        r.sid = sid;
        r.owner_tid = srv.worker_of_shard(static_cast<int32_t>(sid));
        if (r.owner_tid < nt && !owner_seen[r.owner_tid]) {
            owner_seen[r.owner_tid] = true;
            snap.owner_threads++;
        }
        // Thread domains are boot-latched. Derive the current owner's domain from the same atomic
        // owner row instead of racing the shard owner's mutable residency gauge.
        r.owner_domain = r.owner_tid < nt ? srv.thread(r.owner_tid).domain() : kNoDomain;
        // The acquire of the subset precedes the load of its superset.
        r.foreign_ops = rd(st.foreign_ops);
        r.ops = rd(st.ops);
        r.migrations = rd(st.migrations);
        r.size = sh.published_size();
        r.obj_bytes = sh.published_obj_bytes();
        snap.shards.push_back(r);
    }
    return snap;
}

LbSnapshot lbsignals_capture(Server& srv) { return capture(srv, true); }

static void appendf_lb(std::string& out, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        out.append(buf,
                   static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n) : sizeof(buf) - 1);
}

static void format_rollup(std::string& out, const char* name, const LbRoleRollup& r) {
    appendf_lb(out,
               "rollup %s %u %" PRIu64
               " %s %s %s"
               " %.6f %.1f %.3f %" PRIu64 " %" PRIu64 " %.3f %" PRIu64 " %" PRIu64
               " %.3f"
               " masked_lane_high_water %u masked_lane_full_events %" PRIu64
               " masked_arena_occupancy_at_lane_full %.6f\n",
               name, r.threads, r.ops, count_string(r.busy_ns).c_str(),
               count_string(r.idle_ns).c_str(), count_string(r.cpu_ns).c_str(), r.busy_frac(),
               r.ns_per_op(), r.avg_depth(), r.full_events, r.queue_delay_samples,
               r.queue_delay_ewma_us(), r.oldest_age_min_us, r.oldest_age_max_us,
               r.oldest_age_ewma_us(), r.masked_lane_high_water, r.masked_lane_full_events,
               r.masked_arena_occupancy_at_lane_full());
}

// Each row is a completed physical-worker boundary. Absence means no completed
// request yet. Do not join rows of different generations into a watch.
static void format_account(std::string& out, uint32_t tid, const pull::Snapshot& s) {
    appendf_lb(out,
               "account %u stamp_ns=%" PRIu64 " valid=%u generation=%" PRIu64 " route=%" PRIu64
               " busy_ns=%" PRIu64 " idle_ns=%" PRIu64 " park_ns=%" PRIu64 " owner_ns=%" PRIu64
               " io_ns=%" PRIu64 " control_ns=%" PRIu64 " idle=%u longest_ns=%" PRIu64
               " previous_longest_ns=%" PRIu64 " passes=%" PRIu64 "\n",
               tid, s.stamp, unsigned(s.valid), s.generation, s.route, s.busy(), s.idle_ns,
               s.park_ns, s.owner_ns, s.io_ns, s.control_ns, unsigned(s.idle), s.longest,
               s.previous_longest, s.passes);
    appendf_lb(out,
               "owner_service %u exact_ns=%" PRIu64 " mixed_ns=%" PRIu64 " sampled_ns=%" PRIu64
               " unknown_ns=%" PRIu64 " starts=%" PRIu64 " tickets=%" PRIu64 " censored=%" PRIu64
               " partial=%u clocks=%" PRIu64 " turn_clocks=%" PRIu64 " service_clocks=%" PRIu64
               " publications=%" PRIu64 "\n",
               tid, s.owner_exact, s.owner_mixed, s.owner_sample, s.unknown(), s.starts,
               s.owner_tickets, s.censored, s.owner_missing, s.member_clocks, s.owner_clocks,
               s.service_clocks, s.publications);
    // Preserve the DEBUG LBSIGNALS wire format for older readers.
    appendf_lb(out, "io_service %u sampled_ns=0 visits=0 tickets=0 censored=0 partial=0 clocks=0\n",
               tid);
    appendf_lb(out,
               "handoff %u parse_paused_ns=%" PRIu64 " plans=%" PRIu64 " moves=%" PRIu64
               " pause_ns=%" PRIu64 " pause_ns_max=%" PRIu64 " refusals=%" PRIu64
               " refusal_ns=%" PRIu64 " refusal_ns_max=%" PRIu64 "\n",
               tid, s.parse_paused_ns, s.plans, s.moves, s.pause_ns, s.pause_ns_max, s.refusals,
               s.refusal_ns, s.refusal_ns_max);
    for (size_t sid = 0; sid < s.shards.size(); ++sid) {
        const auto& row = s.shards[sid];
        appendf_lb(out, "shard_service %u %zu %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", tid, sid,
                   row.exact, row.sample, row.hits);
    }
}

void lbsignals_format(const LbSnapshot& snap, std::string& out) {
    appendf_lb(out, "lbver 1 stamp_ns %" PRIu64 "\n", snap.stamp_ns);
    for (const auto& r : snap.threads) {
        const char* role = "fused";
        appendf_lb(out,
                   "thread %u %s %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64
                   " %" PRIu64 " %.3f %" PRIu64 " %" PRIu64 " %.3f %" PRIu64 " %" PRIu64
                   " masked_lane_high_water %u masked_lane_full_events %" PRIu64
                   " masked_arena_occupancy_at_lane_full %.6f",
                   r.tid, role, r.domain, r.clients, r.iterations, r.ops, r.busy_ns, r.idle_ns,
                   r.cpu_ns, r.depth_sum, r.depth_samples, r.full_events, r.wakes_sent,
                   r.wakes_recv, r.spins, r.queue_delay_samples, r.queue_delay_ewma_us,
                   r.oldest_age_us, r.oldest_age_samples, r.oldest_age_ewma_us, r.oldest_age_min_us,
                   r.oldest_age_max_us, r.masked_lane_high_water, r.masked_lane_full_events,
                   r.masked_arena_occupancy_at_lane_full());
        appendf_lb(out, " accept_inflight=%u\n", r.accept_inflight);
    }
    for (const auto& [tid, times] : snap.accounts) format_account(out, tid, times);
    for (const auto& r : snap.shards)
        appendf_lb(out, "shard %u %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %u %" PRIu64 "\n",
                   r.sid, r.owner_tid, r.owner_domain, r.ops, r.foreign_ops, r.migrations, r.size,
                   r.obj_bytes);
    { format_rollup(out, "fused", snap.fused); }
    uint64_t sh_ops = 0, sh_foreign = 0;
    for (const auto& r : snap.shards) {
        sh_ops += r.ops;
        sh_foreign += r.foreign_ops;
    }
    const double foreign_frac =
        sh_ops ? static_cast<double>(sh_foreign) / static_cast<double>(sh_ops) : 0.0;
    {
        appendf_lb(out,
                   "derived thread_mode 1s fused_threads %u client_threads %u "
                   "owner_threads %u foreign_frac %.6f\n",
                   snap.fused.threads, snap.client_threads, snap.owner_threads, foreign_frac);
        return;
    }
}

void lbsignals_info_section(Server& srv, std::string& out) {
    const LbSnapshot snap = capture(srv, false);
    {
        double occupancy_min = 0, occupancy_max = 0;
        bool occupancy_first = true;
        for (const LbThreadRow& row : snap.threads) {
            const double booked =
                static_cast<double>(row.busy_ns) + static_cast<double>(row.idle_ns);
            const double occupancy = booked > 0 ? static_cast<double>(row.busy_ns) / booked : 0.0;
            if (occupancy_first)
                occupancy_min = occupancy_max = occupancy;
            else {
                occupancy_min = std::min(occupancy_min, occupancy);
                occupancy_max = std::max(occupancy_max, occupancy);
            }
            occupancy_first = false;
        }
        appendf_lb(out,
                   "# LB\r\n"
                   "lb_fused_threads:%u\r\nlb_client_threads:%u\r\nlb_owner_threads:%u\r\n"
                   "lb_fused_busy_frac:%.4f\r\nlb_fused_ns_per_op:%.1f\r\n"
                   "lb_fused_avg_depth:%.3f\r\nlb_fused_full_events:%" PRIu64
                   "\r\n"
                   "lb_total_threads:%u\r\n",
                   snap.fused.threads, snap.client_threads, snap.owner_threads,
                   snap.fused.busy_frac(), snap.fused.ns_per_op(), snap.fused.avg_depth(),
                   snap.fused.full_events, snap.fused.threads);
        appendf_lb(out,
                   "lb_fused_masked_lane_high_water:%u\r\n"
                   "lb_fused_masked_lane_full_events:%" PRIu64
                   "\r\n"
                   "lb_fused_masked_arena_occupancy_at_lane_full:%.6f\r\n",
                   snap.fused.masked_lane_high_water, snap.fused.masked_lane_full_events,
                   snap.fused.masked_arena_occupancy_at_lane_full());
        appendf_lb(out,
                   "lb_fused_queue_delay_samples:%" PRIu64
                   "\r\n"
                   "lb_fused_queue_delay_ewma_us:%.3f\r\n"
                   "lb_fused_oldest_age_samples:%" PRIu64
                   "\r\n"
                   "lb_fused_oldest_age_min_us:%" PRIu64
                   "\r\n"
                   "lb_fused_oldest_age_max_us:%" PRIu64
                   "\r\n"
                   "lb_fused_oldest_age_ewma_us:%.3f\r\n",
                   snap.fused.queue_delay_samples, snap.fused.queue_delay_ewma_us(),
                   snap.fused.oldest_age_samples, snap.fused.oldest_age_min_us,
                   snap.fused.oldest_age_max_us, snap.fused.oldest_age_ewma_us());
        appendf_lb(out, "lb_fused_occupancy_min:%.4f\r\nlb_fused_occupancy_max:%.4f\r\n",
                   occupancy_min, occupancy_max);
    }
    appendf_lb(out,
               "tomokv_keylb_enabled:%u\r\n"
               "tomokv_clientlb_enabled:%u\r\n"
               "tomokv_keylb_stage:%u\r\n"
               "tomokv_keylb_ticks:%" PRIu64
               "\r\n"
               "tomokv_keylb_bucket_moves:%" PRIu64
               "\r\n"
               "tomokv_clientlb_moves:%" PRIu64
               "\r\n"
               "tomokv_keylb_bucket_cross_domain_moves:%" PRIu64
               "\r\n"
               "tomokv_clientlb_cross_domain_moves:%" PRIu64 "\r\n",
               srv.key_lb_signals_enabled() ? 1u : 0u, srv.client_lb_signals_enabled() ? 1u : 0u,
               static_cast<unsigned>(srv.lb_stage()), srv.lb_count(&pull::Counts::probes),
               srv.lb_bucket_moves(), srv.lb_client_moves(), srv.lb_bucket_cross_domain_moves(),
               srv.lb_client_cross_domain_moves());
    // One rule moves shards and connections (pull.h). A comparison of a worker with a peer is begun
    // (levelling_offers), and ends unsure (an interval disagreed, or no unit could help), unpaid (the gather
    // agreed, but the wait saved never reached twice the price) or with a unit that paid (bucket_gathers).
    const uint64_t unsure = srv.lb_count(&pull::Counts::unsure);
    const uint64_t unpaid = srv.lb_count(&pull::Counts::unpaid);
    appendf_lb(out,
               "tomokv_keylb_levelling_offers:%" PRIu64
               "\r\n"
               "tomokv_keylb_bucket_gathers:%" PRIu64
               "\r\n"
               "tomokv_keylb_no_candidate:%" PRIu64
               "\r\n"
               "tomokv_clientlb_refused:%" PRIu64 "\r\n",
               srv.lb_count(&pull::Counts::levels), srv.lb_count(&pull::Counts::candidates),
               unsure + unpaid, srv.lb_client_refused());
    // Why shards moved, and why not: the taker was at work (its passes were the shorter ones) or had no pass at
    // all; a move was undone before it had paid for itself; what the last price was made of.
    appendf_lb(out,
               "tomokv_keylb_unsure:%" PRIu64
               "\r\n"
               "tomokv_keylb_unpaid:%" PRIu64
               "\r\n"
               "tomokv_keylb_moves_to_busy:%" PRIu64
               "\r\n"
               "tomokv_keylb_moves_to_idle:%" PRIu64
               "\r\n"
               "tomokv_keylb_moves_given_up:%" PRIu64
               "\r\n"
               "tomokv_keylb_moves_undone:%" PRIu64
               "\r\n"
               "tomokv_clientlb_decided:%" PRIu64
               "\r\n"
               "tomokv_clientlb_not_begun:%" PRIu64
               "\r\n"
               "tomokv_clientlb_connections:%" PRIu64 "\r\n",
               unsure, unpaid, srv.lb_count(&pull::Counts::to_busy),
               srv.lb_count(&pull::Counts::to_idle), srv.lb_count(&pull::Counts::refusals),
               srv.lb_count(&pull::Counts::useless), srv.lb_count(&pull::Counts::notices),
               srv.lb_count(&pull::Counts::empty), srv.lb_count(&pull::Counts::clients));
    srv.lb_stall_info(out);
    out += "\r\n";
}

}  // namespace tomo
