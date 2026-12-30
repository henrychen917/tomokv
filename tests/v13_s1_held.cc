// Exercise both hold sequences across actual visit boundaries. Reuse the
// existing fixture and command witnesses without changing its assertions.
#define main inherited_held_main
#include "reorder_held_unit.cc"
#undef main

namespace tomo {
static void held_turns(bool short_first, bool force_cut) {
    using T = CoreConcurrencyTest;
    T::F f(ThreadMode::Fused, 1);
    T::init(f);
    Client a(-1), b(-1), c(-1);
    f.client(a,1);
    f.client(b,2);
    f.client(c,3);
    auto slow = *command_lookup(Slice(short_first ? "LPOS" : "BITPOS"));
    auto get = *command_lookup(Slice("GET"));
    slow.handler = slow.handler_notify = get.handler = get.handler_notify =
        short_first ? T::record_lpos : T::record;
    auto& sweep = *f.server.fused_drain_budget(f.owner).sweep;
    if (force_cut) sweep.cost.seed(1, 0);  // minimum representable allowance
    if (short_first) {
        T::enqueue(f,T::task(f,c,get,3));
        T::enqueue(f,T::task(f,a,slow,1));
        T::enqueue(f,T::task(f,b,slow,2));
    } else {
        T::enqueue(f,T::task(f,a,slow,1));
        T::enqueue(f,T::task(f,a,get,2));
        T::enqueue(f,T::task(f,b,get,3));
    }
    uint32_t popped = 0;
    // Three inbox items plus at most one separately charged predecessor.
    bool forced_cut = false;
    for (unsigned i = 0; popped < 3 && i < 4; ++i) {
        const auto cuts = sweep.cuts;
        const auto excluded = sweep.excluded;
        const auto prior = T::state(f).size;
        // S1 yields to actual waiting work. Keep an IO completion pending through the cut.
        if (force_cut) f.server.thread(f.owner).ready().set(a.wb_slot());
        const auto done = f.visit();
        if (force_cut) f.server.thread(f.owner).ready().clear(a.wb_slot());
        popped += done;
        auto& visit = sweep.lanes[0];
        std::printf("short_first=%d floor=%d visit=%u popped=%u held=%u seen=%zu cuts=%llu charged=%llu grant=%llu\n",
                    short_first, force_cut, i, done, unsigned(T::state(f).size), T::seen.size(),
                    (unsigned long long)sweep.cuts, (unsigned long long)visit.charged,
                    (unsigned long long)visit.allowance);
        T::require(popped == 3 || sweep.cuts > cuts, "only a fresh cut can leave the suffix");
        if (!done) {
            T::require(!short_first && !forced_cut && popped == 1 && prior == 1 &&
                           !T::state(f).size && T::seen == std::vector<uint64_t>{1} &&
                           T::state(f).counts[r7::FollowerHolds] == 1 &&
                           sweep.excluded == excluded + 1 && visit.charged >= visit.allowance,
                       "charged predecessor alone leaves both GETs pending");
            forced_cut = true;
        }
    }
    T::require(!force_cut || (sweep.cuts && (short_first || forced_cut)),
               "minimum allowance produced the intended cut");
    T::require(popped == 3, "all three received across visits");
    if (short_first) {
        T::require(T::seen == std::vector<uint64_t>{3} && T::state(f).size == 2,
                   "short passes both independent long reads");
    } else {
        // S3 forces the earlier read before dequeuing its same-key follower.
        T::require(T::state(f).counts[r7::FollowerHolds] == 1 && !T::state(f).size &&
                       T::seen == std::vector<uint64_t>({1,2,3}), "same-key predecessor forced once");
    }
    T::finish(f);
    const auto expected = short_first ? std::vector<uint64_t>{3,1,2} : std::vector<uint64_t>{1,2,3};
    T::require(T::seen == expected, "exact receipt after forced admission");
}
static void held_samples() {
    using T = CoreConcurrencyTest;
    T::F f(ThreadMode::Fused, 1);
    T::init(f);
    Client a(-1);
    f.client(a,1);
    auto slow = *command_lookup(Slice("BITPOS"));
    slow.handler = slow.handler_notify = T::record;
    auto& sweep = *f.server.fused_drain_budget(f.owner).sweep;
    auto& worker = f.server.reorder_learning()->workers[f.owner];
    T::select_at(worker,0);
    T::enqueue(f,T::task(f,a,slow,1));
    T::require(f.drain() == 1 && !sweep.cost.eligible && !worker.starts && T::state(f).size == 1,
               "admission alone never trains");
    // Others wait, so the held read runs when its side is owed the time of a slice (LongYieldAccount).
    T::clock_ns = T::state(f).service_end;
    T::even(f), f.loop.held_owner_service([](void*){ return true; });
    T::require(T::seen == std::vector<uint64_t>{1} && !T::state(f).size,
               "the actual held singleton ran");
    T::require(sweep.cost.eligible == 1 && worker.starts == 1 &&
               worker.selected == 1 && worker.accepted == 1, "actual held service trains once");
    T::enqueue(f,T::task(f,a,slow,2));
    T::require(f.drain() == 1 && T::state(f).size == 1, "forced predecessor armed");
    T::finish(f);
    T::require(sweep.cost.eligible == 1 && worker.starts == 2 && T::seen == std::vector<uint64_t>({1,2}),
               "barrier admission excluded");
    std::puts("ok held singleton sampled once, barrier excluded");
}
} // namespace tomo
int main() {
    setbuf(stdout,nullptr);
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "command registry");
    tomo::held_samples();
    for (bool cut : {false,true})
        for (bool short_first : {false,true}) tomo::held_turns(short_first,cut);
}
