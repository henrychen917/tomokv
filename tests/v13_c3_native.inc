// Only the service cuts are scripted. The C1p round, refusal and adoption,
// including the cross-worker wake and every owner binding, are genuine.
static void run() {
    auto& crew = *new Crew({.read_local = true});
    auto& server = crew.server;
    const unsigned sid = crew.shard_of(A);
    const auto key = crew.key(sid,"paid.");
    const auto peer = crew.connect(P);
    require(crew.ask(peer,wire({"SET",key,"before"})) == "+OK\r\n","setup write");
    auto account = [&](unsigned id) { return server.fused_drain_budget(id).load_account(); };
    auto& ctl = *server.shard_pulls();
    const auto& counters = ctl.counts(B);
    const auto tick = shard_seal::Board::kTickNs;
    // A works in both of its shards, half a pass in all, and nobody else has anything to do.
    int32_t second = -1;
    for (int32_t x=0; x<int32_t(server.nshards()); ++x)
        if (x!=int32_t(sid) && server.worker_of_shard(x)==A) second = x;
    require(second>=0,"the giver has two shards");
    // The synthetic passage of time may be advanced independently of the
    // production controller's install clock.
    uint64_t t = now_ns() + tick;
    for (unsigned i : {A,B}) account(i)->start(t,account(i)->route());
    unsigned passes = 0;
    auto work = [&] {
        t += tick;
        ++passes;
        crew.on(A,[&] {
            auto* a = account(A);
            a->owner(tick/2);
            for (const int32_t x : {int32_t(sid),second}) {
                a->slice(x,tick/4);
                for (unsigned i=0; i<rounds::width; ++i) a->direct_start(false);
                server.shard(x).stats().ops += rounds::width;
            }
            a->pass(t,pull::Pass::Demand,a->route());
        });
    };
    const auto rings = [&] { return crew.rung(B); };
    require(crew.lie_down(B),"taker sleeps");
    auto qualify = [&] {
        for (unsigned i=0; i<100000 && crew.stage()==Stage::Idle; ++i) work();
        const auto word = server.handoff_word();
        require(word.stage()==Stage::Round && word.from()==A && word.to()==B &&
                (word.shard()==sid || int32_t(word.shard())==second) && !server.lb_dispatch_paused(),"paid candidate");
        require(counters.last_gain >= 2*counters.last_price,"it earns its price twice");
        return word;
    };
    for (unsigned i=0; i<rounds::width; ++i) work();
    check(crew.stage()==Stage::Idle && !rings(),"no move before a gather agrees, and nobody is rung for comparing");
    const auto refused = qualify();
    const auto first_price = counters.last_price.load();
    crew.round({B,C,P,A});
    require(crew.stage()==Stage::Seal,"pre-claim lift");
    require(server.handoff_lift(server.handoff_word(),shard_seal::Lift::Withdrawn,now_ns()),
            "lift won");
    require(!server.handoff_lift(refused,shard_seal::Lift::Deadline,now_ns()),"no stale lift");
    crew.all();
    crew.check_custody("lifted");
    const auto refusal = counters.cost_ns.load();
    require(refusal && counters.refusals==1 && !counters.moves,"charged refusal once");
    const auto tried = passes;
    const auto accepted = qualify();
    require(accepted.epoch()!=refused.epoch() && ctl.counts(A).price_failed==refusal &&
            counters.last_price >= refusal && counters.last_price <= 2*first_price+refusal,
            "the failed attempt is paid for once");
    require(passes-tried >= rounds::width,"and not before another gather");
    const unsigned moving = accepted.shard();
    require(crew.settle(),"adoption completed");
    crew.check_custody("adopted");
    check(server.worker_of_shard(moving)==B && account(A)->route()==1 && account(B)->route()==1,
          "both clocks invalidated");
    check(crew.ask(peer,wire({"GET",key}))==bulk("before"),"value followed the route");
    check(crew.ask(peer,wire({"APPEND",key,"!"}))==":7\r\n","owner can mutate after adopt");
    check(counters.moves==1 && server.lb_bucket_moves()==1 && counters.attempts==2,
          "one lift and one adoption");
    check(counters.cost_ns > refusal && counters.to_idle==1 && !counters.to_busy && !ctl.counts(A).notices,
          "charged, to a taker without a pass of its own, and no offer was made");
    // The other shard is all that A has left: it stays, whatever the load.
    for (unsigned i=0; i<4096; ++i) {
        t += tick;
        const unsigned left = moving==sid ? unsigned(second) : sid;
        crew.on(A,[&] {
            auto* a = account(A);
            a->owner(tick/2);
            a->slice(left,tick/2);
            for (unsigned k=0; k<rounds::width; ++k) a->direct_start(false);
            server.shard(left).stats().ops += rounds::width;
            a->pass(t,pull::Pass::Demand,a->route());
        });
    }
    check(crew.stage()==Stage::Idle && counters.attempts==2,"a worker's one loaded shard stays");
    // A single receipt from the serverless schedule, with its baton overhead.
    // The simulation consumes these values verbatim, never calibrates a knob.
    printf("receipt %llu %llu %llu %llu\n",
           (unsigned long long)(counters.cost_ns.load()-refusal),
           (unsigned long long)refusal,(unsigned long long)crew.stats().latch_ns.load(),
           (unsigned long long)(ctl.counts(A).control_ns/std::max<uint64_t>(1,ctl.counts(A).probes)));
}
};
} // namespace tomo

int main() {
    using T = tomo::CoreConcurrencyTest;
    if (!tomo::command_registry_init(true)) return 2;
    T::run();
    fflush(stdout);
    std::_Exit(T::failures ? 1 : 0);
}
