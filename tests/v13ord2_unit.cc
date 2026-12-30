// ORD2: a participant that loses the Placing -> Wounded race must finish the observed wound, not run
// post-placement steps on a shard where it placed nothing (cmd/multi.inc, the Crossing
// branch of execute_watch_phase). Serverless: every owner step is a direct call of the production task
// body, in the arrival order both thread images use. The single split point is inside the wounding
// participant's own Crossing branch: its phase CAS and its multi_cancel_decision, whose aborted store
// closes the window, run as two calls and the losing participant's whole poll runs between them.
//
// Strict rows (the live shape: 473 of 473 increments of atomic_txn_order_violations in H13's 48 boots,
// tests/claimlive_ord2.py). T is a strict MGET's claimed fallback, F a blind MSET of another connection:
//   race             split after the winner's phase CAS and epoch CAS (phase 2, epoch UINT64_MAX)
//   race-phase-only  split after the winner's phase CAS only
//   winner-first     the winner's whole branch, then the loser
//   forbidden-grant  placement ignores F (existing test hook 3): a real violation must be counted
// Rows of both engines. T is an EXEC with a WATCHed key on the loser's shard:
//   watch-loser      the loser leaves no reservation on the shard where it placed nothing
//   watch-exec       the same beside another EXEC's executing claim, whose write it must not refuse
//   older-wound      the wound in flight is an older unit's txn_wound, not a sibling's
//   clear-shard      a participant on a Clear shard places a dead claim inside the window
// Test hook 7 restores the old fall-through; every row but winner-first and forbidden-grant then fails.
//
//   taskset -c <cpus> make -f tests/v13ord2_fixture.mk -j24 [ENGINE=default]
#include <sys/wait.h>
#include <unistd.h>
static int ord2_hook = 0;  // 0: the shipped code. See TOMO_EXECONEWAVE_TEST in cmd/multi.inc.
#define TOMO_EXECONEWAVE_TEST(n) (ord2_hook == (n))
#define main v13ord2_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace v13ord2 {
uint64_t ov(Server& s) { return s.txn_counter(TxnCounter::OrderViolations); }
uint64_t blind_restarts(Server& s) { return s.txn_counter(TxnCounter::BlindRestarts); }

#if TOMO_STRICT_BUILD
// T: the claimed fallback of a strict lean MGET (strict_lean_fallback, multi.inc:4338-4381): a
// synthetic read-only EXEC for the same frame, dispatched under read claims at once
// (attempt = kReadCollectAttempts). Built as strict4mk::Reader builds its reader; retry() is the
// IO retry lane's rebuild (multi.inc:5015-5053) without the IO-only dispatch.
struct Fallback {
    Server& server;
    Client client{-1};
    Request request;
    Op* carrier = nullptr;
    MultiExecState* state = nullptr;
    ScatterArenaPool cuts;
    Fallback(Server& s, std::vector<std::string> args) : server(s), request(std::move(args)) {
        client.set_id(4401);
        client.set_ifid_thread(0);
        carrier = client.rob().acquire();
        require(carrier, "fallback carrier");
        carrier->spec = request.op.spec;
        state = allocate_state(server, client, 0, MultiStateKind::Execute);
        require(state, "fallback state");
        state->strict_single_reply = true;
        state->strict_lean_fallback = true;
        MultiQueuedCommand queued;
        require(queued_copy(request.op, queued), "queued MGET");
        std::vector<MultiQueuedCommand> queue;
        queue.push_back(std::move(queued));
        require(prepare_commands(server, *state, queue), "prepare MGET");
        state->attempt = order::kReadCollectAttempts;  // read claims at once (multi.inc:4381)
        bind();
    }
    void bind() {
        state->snapshot = server.atomic_snapshot();
        state->now_cut_ms = now_realtime_ms();
        require(cuts.register_snapshot(server, state, 0), "read GC floor registered");
        const auto n = state->shards.size();
        state->watch_pending.store(n);
        state->lists_pending.store(n);
        state->tasks_pending.store(n);
        initialize_multi_owner_record_refs(*state);
        carrier->attach_multi_state(state);
    }
    unsigned finals = 0;  // MultiTaskResult::Final: the only result after which the IO replies
    MultiTaskResult run(unsigned sid) {
        auto& shard = server.shard(sid);
        shard.set_cached_now_ms(now_realtime_ms());
        const auto r = multi_execute_task(server, multi_make_task(&client, 0, sid, state), shard,
                                          server.worker_of_shard(sid), 0, nullptr);
        if (r == MultiTaskResult::Final) ++finals;
        return r;
    }
    uint32_t slot(unsigned sid) const { return state->slot(sid); }
    unsigned noted(unsigned sid) const { return state->execution_noted[state->slot(sid)]; }
    bool shard_done(unsigned sid) const { return state->watch_shard_done[state->slot(sid)]; }
    unsigned wait_reason(unsigned sid) const {
        return state->owner_retries[state->slot(sid)].wait_reason;
    }
    // Poll every unfinished participant in `order` until none retries (bounded).
    bool drain(const std::vector<unsigned>& order) {
        std::vector<bool> done(order.size(), false);
        for (unsigned pass = 0; pass < 64; ++pass) {
            bool all = true;
            for (size_t i = 0; i < order.size(); ++i) {
                if (!done[i]) done[i] = !multi_task_retry(run(order[i]));
                all = all && done[i];
            }
            if (all) return true;
        }
        return false;
    }
    void retry() {
        auto* node = server.multi_retry_lane(0).head.exchange(nullptr);
        require(node == &state->retry && !node->next, "exactly one retry handoff of the doomed attempt");
        cuts.unregister_snapshot(server, state, 0);
        MultiExecState* next = multi_rebuild_attempt(*state);
        require(next && next->attempt == state->attempt + 1 &&
                    next->decision.age_ns == state->decision.age_ns && strict_read_fallback(*next),
                "the rebuilt attempt keeps its age and stays a claimed fallback");
        next->admitted = state->admitted;
        next->admission_generation = state->admission_generation;
        state->admitted = false;
        carrier->detach_scatter_state();
        destroy_multi_state(state);
        state = next;
        bind();
    }
    ~Fallback() {
        carrier->detach_scatter_state();
        cuts.unregister_snapshot(server, state, 0);
        release_records(server);
        destroy_multi_state(state);
    }
};

#endif

// F: an atomic-1 MSET group with no TO-B attempt (a blind group: txn_blind_scan arbitrates it,
// multi.inc:2100-2122). Fragments install and complete as in tests/execonewave_unit.cc's blind().
struct Blind {
    ScatterRun run;
    int last_owner = -1;
    explicit Blind(Server& s, std::vector<std::string> args) : run(s, std::move(args), false) {
        auto* carrier = run.client.rob().acquire();
        require(carrier, "blind public carrier");
        carrier->reset();
        for (const auto& arg : run.request.args)
            require(carrier->push_arg(slice(arg)), "blind carrier arguments");
        carrier->spec = run.request.op.spec;
        carrier->attach_scatter_state(run.state);
        run.client.rob().publish();
    }
    ScatterState& g() { return *run.state; }
    void fragment(unsigned sid) {
        Server& s = run.server;
        Task task{&run.client, 0, int32_t(sid), run.state};
        require(xshard_execute(task, s.shard(sid), run.request.op, s.worker_of_shard(sid)) ==
                    ScatterTaskResult::Complete,
                "blind fragment installs");
        Ring ring;
        const auto r = xshard_complete_impl<false>(s, s.thread(s.worker_of_shard(sid)), ring, task,
                                                   run.request.op);
        if (r == ScatterFinish::CommitQueued) {
            xshard_queue_commit(s, s.thread(s.worker_of_shard(sid)), task);
            last_owner = int(s.worker_of_shard(sid));
        } else {
            require(r == ScatterFinish::Waiting, "blind group waits for its other fragments");
        }
    }
    void decide() {
        require(last_owner >= 0, "blind commit queued");
        Ring ring;
        xshard_flush_commits(run.server, run.server.thread(unsigned(last_owner)), ring, nullptr,
                             [](void*, Client*) {});
    }
    ~Blind() {
#if TOMO_STRICT_BUILD
        mkopt::scatter_run_quiesce(run);
#endif
    }
};

struct Geometry {
    unsigned sa = 0, sb = 0, sc = 0, sd = 0;
    std::string a, b, c, d;
};
// Three participant shards of T on three different owners, and a fourth shard that only F writes.
Geometry pick(Server& s, const std::string& prefix) {
    Geometry g;
    std::vector<unsigned> picked;
    std::vector<unsigned> owners;
    for (unsigned sid = 0; sid < s.nshards() && picked.size() < 3; ++sid) {
        const unsigned w = s.worker_of_shard(sid);
        if (std::find(owners.begin(), owners.end(), w) != owners.end()) continue;
        picked.push_back(sid);
        owners.push_back(w);
    }
    require(picked.size() == 3, "three participant owners");
    g.sa = picked[0];
    g.sb = picked[1];
    g.sc = picked[2];
    for (unsigned sid = 0; sid < s.nshards(); ++sid)
        if (sid != g.sa && sid != g.sb && sid != g.sc) {
            g.sd = sid;
            break;
        }
    g.a = key_on(s, int(g.sa), (prefix + "a-").c_str());
    g.b = key_on(s, int(g.sb), (prefix + "b-").c_str());
    g.c = key_on(s, int(g.sc), (prefix + "c-").c_str());
    g.d = key_on(s, int(g.sd), (prefix + "d-").c_str());
    return g;
}

// A real, unauthorized wait: every row requires the count to stay where the row put it.
void require_ov(Server& s, uint64_t want, const char* why) {
    if (ov(s) != want)
        std::printf("atomic_txn_order_violations %llu, expected %llu\n", (unsigned long long)ov(s),
                    (unsigned long long)want);
    require(ov(s) == want, why);
}
void reap(Server& s) {
    for (unsigned sid = 0; sid < s.nshards(); ++sid)
        xshard_cleanup_shard_at(s.shard(sid), UINT64_MAX, UINT64_MAX, 256);
}
void seed(Server& s, const std::vector<std::string>& keys) {
    for (const auto& key : keys) require(local(s, {"SET", key, "0"}) == "+OK\r\n", "seed");
    // M must already be positive: a unit decided at prefix 0 would read as undecided.
    const uint64_t ticket = s.atomic_commit_reserve();
#if TOMO_STRICT_BUILD
    s.atomic_commit_publish(ticket);
#else
    (void)ticket;
    s.atomic_commit_publish();
#endif
}
void win_phase(MultiExecState& state) {
    TxnPhase placing = TxnPhase::Placing;
    require(state.decision.phase.compare_exchange_strong(placing, TxnPhase::Wounded),
            "the wounder wins the phase CAS and is suspended there");
    state.backoff.store(true, std::memory_order_relaxed);
}

#if TOMO_STRICT_BUILD
// The fields H13's ORDER event recorded (quickab13 runs/order/order-events.jsonl), read from F's
// record on the loser's key. Printed when a violation appears, to compare with the live evidence.
void print_h13_view(Server& s, Fallback& t, Blind& f, const Geometry& g) {
    s.shard(g.sb).store().atomic_visit_unit_records(
        FlatStore::hash_key(slice(g.b)), slice(g.b), false, [&](AtomicEntry& e) {
            if (e.group != f.run.state) return;
            std::printf("H13VIEW phase=%u epoch=%llu aborted=%u claim_bits=%u pending=%u "
                        "participants=%zu other_attempt=%s other_epoch=%llu installed=%u wait=%s\n",
                        unsigned(t.state->decision.phase.load()),
                        (unsigned long long)t.state->decision.epoch.load(),
                        unsigned(t.state->decision.aborted.load()), t.noted(g.sb),
                        unsigned(t.state->watch_pending.load()), t.state->shards.size(),
                        f.g().group_attempt() ? "yes" : "none",
                        (unsigned long long)e.group->epoch.load(), e.count,
                        exec_poll_wait_names[t.wait_reason(g.sb)]);
        });
}

enum class Split { Epoch, Phase, None };
void race(Server& s, Split split) {
    const auto g = pick(s, "ord2-");
    seed(s, {g.a, g.b, g.c, g.d});
    Fallback t(s, {"MGET", g.a, g.b, g.c});
    require(t.state->read_only && strict_read_fallback(*t.state) && t.state->shards.size() == 3,
            "T is a claimed strict fallback reader over three owners");
    Blind f(s, {"MSET", g.a, "G", g.b, "G", g.d, "G"});
    require(!f.g().group_attempt(), "F is a blind group (no TO-B attempt)");
    const uint64_t ov0 = ov(s), br0 = blind_restarts(s), drawn0 = s.atomic_commit_drawn();

    // 1. Two participants of T pass program order and the arrival blind scan, and park.
    require(multi_task_retry(t.run(g.sa)) && t.noted(g.sa) == 5u, "P_a arrived (1|4) and parks");
    require(multi_task_retry(t.run(g.sb)) && t.noted(g.sb) == 5u, "P_b arrived (1|4) and parks");
    // 2. F installs on a and b. Its fragment on d is outstanding: Crossing for any scan of a or b.
    f.fragment(g.sa);
    f.fragment(g.sb);
    // 3. The last arrival places at once (F has no key on its shard) and rings the others.
    require(multi_task_retry(t.run(g.sc)) && (t.noted(g.sc) & 16u) && t.shard_done(g.sc),
            "P_c arrives last and places");
    require(txn_blind_scan(s.shard(g.sb), t.state->claims[t.slot(g.sb)], t.state) ==
                TxnBlind::Crossing, "P_b's placement scan: Crossing");
    if (split == Split::None) {
        (void)t.run(g.sa);
        require(t.state->decision.aborted.load() && blind_restarts(s) == br0 + 1,
                "P_a wounds T and publishes the cancellation in one poll");
        (void)t.run(g.sb);
        require_ov(s, ov0, "P_b sees aborted and touches nothing");
    } else {
        win_phase(*t.state);
        if (split == Split::Epoch) {
            uint64_t zero = 0;
            require(t.state->decision.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch),
                    "P_a cancels the epoch and is suspended before its aborted store");
        }
        // 4. P_b's whole poll inside P_a's window. Its CAS fails: the phase is already Wounded.
        require(multi_task_retry(t.run(g.sb)), "P_b's poll retries");
        if (ov(s) != ov0) print_h13_view(s, t, f, g);
        require_ov(s, ov0, "the loser touched a shard where it placed nothing");
        require(t.state->decision.aborted.load() &&
                    t.state->decision.epoch.load() == kAtomicCancelledEpoch,
                "the loser finishes the observed wound");
        require(t.noted(g.sb) == 5u && t.shard_done(g.sb) &&
                    t.wait_reason(g.sb) == unsigned(ExecPollWait::Placement),
                "the loser closes its watch phase without placing or touching");
        require(blind_restarts(s) == br0, "the loser counts no restart");
        require(!f.g().epoch.load() && f.g().pending.load() > 0, "F is still undecided");
        require(multi_cancel_decision(t.state->decision, g.sa, TxnCounter::BlindRestarts) ==
                        kAtomicCancelledEpoch && blind_restarts(s) == br0 + 1,
                "P_a's cancellation completes and counts the one restart");
    }
    // 5. The doomed attempt drains: no ticket, no reply, one retry handoff.
    require(t.drain({g.sa, g.sb, g.sc}), "the wounded attempt drains (bounded)");
    require(t.state->doomed && s.atomic_commit_drawn() == drawn0 && t.finals == 0,
            "doomed: no ticket drawn, no participant returned Final");
    // 6. F decides. The rebuilt attempt keeps T's age and reads F all or nothing.
    f.fragment(g.sd);
    f.decide();
    t.retry();
    require(t.drain({g.sa, g.sb, g.sc}), "the retried attempt completes");
    require(!t.state->doomed && t.finals == 1, "the retry hands its reply to the IO");
    set_state_reply(*t.state, t.request.op);
    const auto reply = t.request.reply();
    require(reply == "*3\r\n$1\r\nG\r\n$1\r\nG\r\n$1\r\n0\r\n" ||
                reply == "*3\r\n$1\r\n0\r\n$1\r\n0\r\n$1\r\n0\r\n",
            "the retry reads F all or nothing");
    require_ov(s, ov0, "no increment in either attempt");
    require(blind_restarts(s) == br0 + 1, "one restart in all");
}

// The oracle must still see a real forbidden grant: hook 3 lets a participant place although F is
// undecided on its key, and the claimed fallback's touch then meets F on a shard where T placed.
void forbidden_grant(Server& s) {
    const auto g = pick(s, "ord2-forbidden-");
    seed(s, {g.a, g.b, g.c, g.d});
    Fallback t(s, {"MGET", g.a, g.b, g.c});
    Blind f(s, {"MSET", g.a, "G", g.b, "G", g.d, "G"});
    const uint64_t ov0 = ov(s);
    require(multi_task_retry(t.run(g.sa)) && multi_task_retry(t.run(g.sb)), "two arrivals");
    f.fragment(g.sa);
    f.fragment(g.sb);
    require(multi_task_retry(t.run(g.sc)), "last arrival");
    ord2_hook = 3;
    require(multi_task_retry(t.run(g.sb)) && (t.noted(g.sb) & 16u), "P_b places over undecided F");
    ord2_hook = 0;
    require_ov(s, ov0 + 1, "the forbidden grant is counted once");
    f.fragment(g.sd);
    f.decide();
    require(t.drain({g.sa, g.sb, g.sc}) && !t.state->doomed && t.finals == 1,
            "T waits for F's decision and completes");
}
#endif

// An EXEC prepared by the production IO path and stepped by hand.
struct Exec {
    Server& server;
    Client client{-1};
    Op* carrier = nullptr;
    MultiExecState* state = nullptr;
    unsigned finals = 0;
    Exec(Server& s, uint64_t id, const std::vector<std::vector<std::string>>& commands,
         const std::string& watch = {}) : server(s) {
        client.set_id(id);
        client.set_ifid_thread(0);
        carrier = client.rob().acquire();
        require(carrier, "carrier");
        if (!watch.empty()) {
            prepare({"WATCH", watch});
            std::vector<unsigned> order(state->shards.begin(), state->shards.end());
            require(drain(order), "WATCH registers");
            reap(s);
            destroy_multi_state(state);
            carrier->detach_scatter_state();
        }
        MultiExecState* none = nullptr;
        Request multi({"MULTI"});
        require(multi_handle_io(s, client, multi.op, 0, none) == MultiIoAction::LocalDone, "MULTI");
        for (const auto& command : commands) {
            Request queued(command);
            require(multi_handle_io(s, client, queued.op, 0, none) == MultiIoAction::LocalDone &&
                        queued.reply() == "+QUEUED\r\n", "QUEUED");
        }
        prepare({"EXEC"});
        finals = 0;
    }
    void prepare(const std::vector<std::string>& args) {
        Request request(args);
        require(multi_handle_io(server, client, request.op, 0, state) == MultiIoAction::Dispatch &&
                    state, "owner work prepared");
        carrier->spec = request.op.spec;
        bind();
    }
    void bind() {
        state->now_cut_ms = now_realtime_ms();
        state->exec_op_id = 0;
        carrier->attach_multi_state(state);
        multi_dispatch_started(client, state);
        server.atomic_apply_open(0, state->apply_open);
    }
    MultiTaskResult run(unsigned sid) {
        auto& shard = server.shard(sid);
        shard.set_cached_now_ms(now_realtime_ms());
        const auto r = multi_execute_task(server, multi_make_task(&client, 0, sid, state), shard,
                                          server.worker_of_shard(sid), 0, nullptr);
        if (r == MultiTaskResult::Final) ++finals;
        return r;
    }
    unsigned noted(unsigned sid) const { return state->execution_noted[state->slot(sid)]; }
    bool drain(const std::vector<unsigned>& order) {
        std::vector<bool> done(order.size(), false);
        for (unsigned pass = 0; pass < 64; ++pass) {
            bool all = true;
            for (size_t i = 0; i < order.size(); ++i) {
                if (!done[i]) done[i] = !multi_task_retry(run(order[i]));
                all = all && done[i];
            }
            if (all) return true;
        }
        return false;
    }
    std::string reply() {
        Request result({"EXEC"});
        set_state_reply(*state, result.op);
        return result.reply();
    }
    void retry() {
        auto* node = server.multi_retry_lane(0).head.exchange(nullptr);
        require(node == &state->retry && !node->next, "exactly one retry handoff of the doomed attempt");
        MultiExecState* next = multi_rebuild_attempt(*state);
        require(next && next->attempt == state->attempt + 1 &&
                    next->decision.age_ns == state->decision.age_ns, "the retry keeps its age");
        next->admitted = state->admitted;
        next->admission_generation = state->admission_generation;
        state->admitted = false;
        carrier->detach_scatter_state();
        reap(server);
        destroy_multi_state(state);
        state = next;
        bind();
    }
    ~Exec() {
        carrier->detach_scatter_state();
        reap(server);
        destroy_multi_state(state);
    }
};

// Both engines. T watches w, on the shard of its key b. F crosses T on a and b.
struct WatchRace {
    Server& s;
    Geometry g;
    std::string w;
    std::unique_ptr<Exec> t;
    std::unique_ptr<Blind> f;
    uint64_t ov0 = 0, br0 = 0;
    std::vector<unsigned> order;
    WatchRace(Server& server, const std::string& extra = {}, int extra_shard = -1) : s(server) {
        g = pick(s, "ord2-watch-");
        w = key_on(s, int(g.sb), "ord2-watch-w-");
        std::vector<std::string> keys{g.a, g.b, g.c, g.d, w};
        std::vector<std::vector<std::string>> writes{
            {"SET", g.a, "T"}, {"SET", g.b, "T"}, {"SET", g.c, "T"}};
        if (!extra.empty()) {
            keys.push_back(extra);
            writes.push_back({"SET", extra, "T"});
        }
        seed(s, keys);
        t = std::make_unique<Exec>(s, 4501, writes, w);
        f = std::make_unique<Blind>(s, std::vector<std::string>{"MSET", g.a, "F", g.b, "F", g.d, "F"});
        ov0 = ov(s);
        br0 = blind_restarts(s);
        for (const unsigned sid : {g.sa, g.sb})
            require(multi_task_retry(t->run(sid)) && (t->noted(sid) & 4u), "two arrivals");
        if (extra_shard >= 0)
            require(multi_task_retry(t->run(unsigned(extra_shard))), "a third, on a clear shard");
        f->fragment(g.sa);
        f->fragment(g.sb);
        require(multi_task_retry(t->run(g.sc)) && (t->noted(g.sc) & 16u), "last arrival places");
        order = {g.sa, g.sb, g.sc};
        if (extra_shard >= 0) order.push_back(unsigned(extra_shard));
    }
    // Would another unit's write of `key` pass? Any live claim or validation refuses it.
    bool writable(unsigned sid, const std::string& key) {
        return s.shard(sid).watch_group_write_ready(slice(key), nullptr);
    }
    void loser_poll() {
        require(multi_task_retry(t->run(g.sb)) && !(t->noted(g.sb) & 16u),
                "the loser's poll: it places nothing");
    }
    void finish(const std::string& reply, bool sibling = true) {
        if (sibling)
            multi_cancel_decision(t->state->decision, g.sa, TxnCounter::BlindRestarts);
        else {  // the rest of an older unit's txn_wound
            uint64_t zero = 0;
            t->state->decision.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch);
            t->state->decision.aborted.store(true);
        }
        require(blind_restarts(s) == br0 + sibling, "the wounder alone counts");
        require(t->drain(order) && t->state->doomed && !t->finals, "the attempt drains without a reply");
        f->fragment(g.sd);
        f->decide();
        t->retry();
        require(t->drain(order) && !t->state->doomed && t->finals == 1, "the retry decides");
        require(t->reply() == reply, "the retry's reply");
        require_ov(s, ov0, "no order violation");
        reap(s);
        for (const unsigned sid : order)
            require(!s.shard(sid).has_watches(), "no claim, reservation or WATCH entry survives");
    }
};
const char* const kThreeOk = "*3\r\n+OK\r\n+OK\r\n+OK\r\n";

void watch_loser(Server& s) {
    WatchRace r(s);
    win_phase(*r.t->state);
    r.loser_poll();
    require(r.writable(r.g.sb, r.w), "the loser reserved its WATCHed key where it placed nothing");
    r.finish(kThreeOk);
}
void older_wound(Server& s) {
    WatchRace r(s);
    win_phase(*r.t->state);  // the same transition, made by txn_wound on an older unit's owner
    r.loser_poll();
    require(r.writable(r.g.sb, r.w), "the loser reserved its WATCHed key where it placed nothing");
    r.finish(kThreeOk, false);
}
void watch_exec(Server& s) {
    WatchRace r(s);
    const auto e = key_on(s, int(r.g.sd), "ord2-watch-e-");
    Exec x(s, 4502, {{"SET", r.w, "X"}, {"SET", e, "X"}});
    require(multi_task_retry(x.run(r.g.sd)) && multi_task_retry(x.run(r.g.sb)) &&
                multi_task_retry(x.run(r.g.sd)) &&
                x.state->decision.phase.load() == TxnPhase::Executing,
            "X holds both claims and executes; its write of w is still to come");
    win_phase(*r.t->state);
    r.loser_poll();
    const bool wrote = !multi_task_retry(x.run(r.g.sb));
    require_ov(s, r.ov0, "T's loser refused the write of an executing EXEC");
    require(x.drain(wrote ? std::vector<unsigned>{r.g.sd} : std::vector<unsigned>{r.g.sb, r.g.sd}) &&
                x.reply() == "*2\r\n+OK\r\n+OK\r\n", "X commits");
    r.finish("*-1\r\n");  // X changed the watched key
}
void clear_shard(Server& s) {
    unsigned sid = 0;
    const auto g = pick(s, "ord2-watch-");
    for (; sid < s.nshards(); ++sid)
        if (sid != g.sa && sid != g.sb && sid != g.sc && sid != g.sd) break;
    const auto e = key_on(s, int(sid), "ord2-clear-");
    WatchRace r(s, e, int(sid));
    win_phase(*r.t->state);
    require(multi_task_retry(r.t->run(sid)) && (r.t->noted(sid) & 16u),
            "a Clear shard places a claim for the already wounded unit");
    require(!r.writable(sid, e), "the dead claim still blocks: nobody has cancelled T");
    r.loser_poll();
    require(r.writable(sid, e), "the loser's cancellation kills the dead claim too");
    r.finish("*4\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n");
}

struct RowSpec {
    const char* name;
    void (*run)(Server&);
    bool control;  // must fail with hook 7, the old fall-through
};
const RowSpec rows[] = {
#if TOMO_STRICT_BUILD
    {"race", [](Server& s) { race(s, Split::Epoch); }, true},
    {"race-phase-only", [](Server& s) { race(s, Split::Phase); }, true},
    {"winner-first", [](Server& s) { race(s, Split::None); }, false},
    {"forbidden-grant", forbidden_grant, false},
#endif
    {"watch-loser", watch_loser, true},
    {"watch-exec", watch_exec, true},
    {"older-wound", older_wound, true},
    {"clear-shard", clear_shard, true},
};

// One row on a fresh serverless Server, which the process owns for exactly that row.
int run_one(const RowSpec& row, int hook) {
    require(command_registry_init(false), "command registry");
    Config cfg;
    cfg.databases = 1;
    cfg.thread_mode = ThreadMode::Fused;
    cfg.atomic = 1;
    cfg.strict_order = kStrictBuild;
    cfg.shards = 16;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "16-shard fused geometry initialized");
    command_bind_server(&server);
    std::string acl_error;
    require(acl_initialize(server, cfg, acl_error), "default ACL initialized");
    require(!kExecFusedOnewave, "fused EXEC keeps the arrival barrier");
    ord2_hook = hook;
    row.run(server);
    std::printf("PASS v13ord2-%s\n", row.name);
    std::fflush(stdout);
    std::_Exit(0);
}
}  // namespace v13ord2

// No argument: every row must pass, and every control row must fail with hook 7.
int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    using v13ord2::rows;
    if (argc > 1) {
        for (const auto& row : rows)
            if (std::string(argv[1]) == row.name)
                return v13ord2::run_one(row, argc > 2 ? std::atoi(argv[2]) : 0);
        require(false, "known row");
    }
    unsigned failed = 0;
    const auto child = [](const v13ord2::RowSpec& row, int hook) {
        std::fflush(stdout);
        const pid_t pid = fork();
        require(pid >= 0, "fork");
        if (pid == 0) return v13ord2::run_one(row, hook), 0;
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "waitpid");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    };
    for (const auto& row : rows) {
        if (child(row, 0)) std::printf("FAIL v13ord2-%s\n", row.name), ++failed;
        if (!row.control) continue;
        const int status = child(row, 7);
        if (status != 1) std::printf("FAIL v13ord2-%s: the control exited %d\n", row.name, status), ++failed;
        else std::printf("PASS v13ord2-%s: fails with the old fall-through\n", row.name);
    }
    std::printf("%s v13ord2 %s rows=%zu failed=%u\n", failed ? "FAIL" : "PASS",
                tomo::kStrictBuild ? "strict" : "default", std::size(rows), failed);
    return failed ? 1 : 0;
}
