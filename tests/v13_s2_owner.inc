// Included inside FusedDrainTest. The only synthetic samples here establish
// starting conditions and transitions, never an execution result.
cost::Worker& worker(unsigned id = 0) { return srv->reorder_learning()->workers[id]; }
uint64_t generation() { return srv->reorder_learning()->generation(); }
void train(unsigned id, const Op& op, bool dear) {
    const auto t = sweep().cost.threshold();
    const auto cell = cost::shape(op);
    // Dear: the second one makes the shape suspect. The longest of the examination does not count, so
    // the fourth settles it, because it takes longer than all others can. Finished replies do not wait for it.
    cost::Ticket sample{t,generation(),dear ? cost::recovery*t : 0,cell,0,op.shard};
    if (id) srv->reorder_learning()->complete(id,sample,t/B);
    else loop.complete_sample(sample);
    worker().hints.collect(generation());
}
void prove(unsigned id, const Op& op) {
    for (unsigned i = 0; i < 4; ++i) train(id,op,true);
}
void fresh_key() {
    const auto previous = key;
    for (unsigned i = 0; i < kInboxSlots; ++i) {
        key = previous + ":" + std::to_string(i);
        if (!srv->worker_of_shard(shard())) return;
    }
    require(false,"another local key");
}
void registry() {
    std::vector<bool> seen(command_ordinal_extent());
    for (unsigned j = 0; j < command_registry_size(); ++j) {
        const auto* spec = command_registry_at(j);
        require(spec && spec->id < seen.size() && !seen[spec->id], "live ordinal");
        seen[spec->id] = true;
        Op op;
        op.spec = spec;
        require(cost::shape(op) == spec->id*cost::widths &&
                cost::shape(op)+cost::widths <= worker().table.size, "ordinal extent");
    }
    check(!seen[kReservedCommandId] && !worker().table.complete(
          {1,generation(),0,kReservedCommandId*cost::widths},generation()),
          "live registry covered and reserved ordinal excluded");
    std::printf("registry=%u extent=%u owner cells=%u worker=%zu\n",
                unsigned(command_registry_size()),unsigned(seen.size()),worker().table.size,sizeof(cost::Worker));
}
void diluted() {
    fresh_key();
    Op lpos, get;
    init(get,"GET");
    init(lpos,"LPOS");
    require(lpos.push_arg(Slice("needle")),"LPOS value");
    train(0,get,false);
    prove(0,lpos);
    const auto before = sweep().units;
    const auto starts = worker().starts;
    const auto eligible = sweep().cost.eligible;
    const auto selected = worker().selected;
    for (unsigned i = 0; i < B; ++i) {
        const bool expensive = i == B/2;
        const auto task = expensive ? post("LPOS","needle") : post("GET");
        require(ExLoop::RoundHooks{loop,sweep(),false}.single(&task) == expensive,
                "owner gather ignores the IO stamp");
    }
    visit(B);
    // The ordered engine sets the LPOS aside, and the first GET of its key behind it makes it begin. Time that is
    // forced counts for neither side (docs/design/long-reads.md): there the LPOS is a unit and no member of the gather.
    const unsigned forced = srv->cfg().reorder;
    check(sweep().units-before == 3+forced && worker().starts-starts == B &&
          sweep().cost.eligible-eligible == B-forced && worker().selected-selected <= 2,
          "LPOS among 31 GETs splits the gather, all completions count");
    prove(1,get);
    const auto cell = cost::shape(get);
    const auto& hints = worker().hints;
    check(!loop.owner_late(get) && worker(1).table.late(cell) &&
          !hints.late(0,cell) && hints.late(1,cell), "one shape short here and protected on peer");
    auto* row = srv->wb_group_thread(0);
    wblat::Binding binding(row);
    wblat::prepare(get);
    wblat::command(get,*get.spec);
    wblat::route_first(get,0);
    require(get.wb_class == wblat::Read,"short local prediction");
    wblat::route(client,get,0,1,true);
    wblat::route(client,get,0,0,true);
    check(get.wb_class == wblat::Heavy,"one late fragment latches across the scatter");
    auto stale = cost::Ticket{sweep().cost.threshold(),generation(),0,cell,0};
    const auto observations = worker().accepted;
    srv->reorder_learning()->moved();
    worker().hints.collect(generation());
    loop.complete_sample(stale);
    check(worker().accepted == observations && hints.late(0,cell) && !loop.owner_late(get),
          "handoff invalidates hints and old tickets, preserving physical history");
}
void wake_on_change() {
    auto& row = *srv->wb_group_thread(0);
    wblat::Binding bind(&row);
    Client c(-1);
    c.set_wb_slot(0);
    row.attach(c,1);
    row.notify = [](void*,Client* who) { wblat::local->wake(*who); };
    Op get;
    init(get,"GET");
    train(0,get,false);
    {
        wblat::GroupScope group(c,true);
        for (unsigned i = 0; i < 2; ++i) {
            auto* op = c.rob().acquire<false>();
            require(op,"held slot");
            init(*op,"GET");
            wblat::prepare(*op);
            wblat::command(*op,*op->spec);
            wblat::route_first(*op,0);
            c.rob().publish();
            op->state.store(i ? OpState::Issued : OpState::Done);
        }
    }
    row.pass(1);
    row.begin_visit(c);
    require(wb_rule::defer(c),"known ordinary group held");
    row.end_visit(c);
    row.hold(c);
    require(c.wb_dormant() && row.watched[0] == 1 && !row.busy_changed(),"armed subscription");
    train(0,get,true);
    require(!row.busy_changed() && !loop.owner_late(get),"single outlier leaves ordinary");
    train(0,get,true);
    require(!row.busy_changed() && !loop.owner_late(get) && worker().table.open(cost::shape(get)),
            "nobody hears of a suspicion");
    train(0,get,true);
    require(!row.busy_changed() && !loop.owner_late(get), "nor of one long service in the examination");
    train(0,get,true);
    require(loop.owner_late(get) && !row.slow.running.load() && row.busy_changed(),
            "promotion survives an entire owner step between polls");
    row.poll();
    require(!c.wb_dormant() && !row.watched[0],"subscriber awakened and unlinked");
    row.begin_visit(c);
    check(!wb_rule::defer(c) && wblat::send_end == 1,
          "release the ready prefix alone after the classification changes");
    row.end_visit(c);
    row.detach(c);
    row.notify = nullptr;
}
void barriers() {
    for (const char* name : {"EVAL","BLPOP","EXEC"}) {
        Op op;
        init(op,name);
        train(0,op,false);
        require(!worker().table.late(cost::shape(op)), "cheap history installed");
        wblat::prepare(op);
        wblat::command(op,*op.spec);
        // Alone in its gather, whatever it took so far. But a finished reply need not leave ahead of
        // a transaction or a script that is known to be short.
        const bool unit = cost::unit(*op.spec);
        check(loop.owner_late(op) && op.wb_class == (unit ? wblat::Unit : wblat::Heavy) &&
              loop.owner_long(op) != unit,name);
    }
}
void slices() {
    slices::targets[slices::Bits] = {};
    fresh_key();
    // Align a selection by consuming actual starts. A countdown does not
    // promise an opportunity within B from an arbitrary point in a block.
    for (unsigned i = 0; i < 2*B; ++i) {
        auto next = worker().sampler;
        if (next.select()) break;
        post("GET");
        visit(1);
    }
    Op set;
    init(set,"SET");
    std::string payload(8*loop.long_yield_limit_+1,'x');
    require(set.push_arg(Slice(payload)), "long BITCOUNT input");
    set.spec->handler(srv->shard(shard()),set);
    // With --reorder 1 a read that grows with its key is judged by the time of a few cheap commands and by that of a gather.
    const uint64_t t = loop.long_from(sweep().cost, srv->cfg().reorder);
    const auto starts = worker().starts;
    const auto selected = worker().selected, accepted = worker().accepted;
    const auto eligible = sweep().cost.eligible, slices = worker().slices;
    const auto task = post("BITCOUNT");
    loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
    const auto took = srv->cfg().reorder ? loop.r7_drain_tasks<>() : loop.drain_tasks<>();
    begin_held();
    require(took == 1 && !done && loop.long_yield_pending_ && loop.long_yield_pending_->size() == 1,
            "BITCOUNT armed a real continuation");
    auto& entry = loop.long_yield_pending_->front();
    require(entry.ticket.threshold == t && entry.ticket.both == bool(srv->cfg().reorder) && worker().selected == selected+1,"original selection");
    const auto prologue = entry.ticket.elapsed;
    sweep().cost.reference *= 8;
    sweep().cost.current *= 8;
    size_t position = 0, turns = 0;  // it took its place among the paused ones and has not begun
    auto elapsed = prologue;
    while (position < payload.size()) {
        require(!done && loop.long_yield_pending_ && loop.long_yield_pending_->size()==1,
                "one live continuation");
        const auto& pending = loop.long_yield_pending_->front();
        require(pending.task.op_id == task.op_id && pending.pos == position &&
                pending.ticket.elapsed >= elapsed && pending.ticket.threshold == t &&
                worker().slices == slices+turns && worker().accepted == accepted,
                "same sample at exact intermediate position");
        elapsed = pending.ticket.elapsed;
        position += std::min(payload.size()-position, size_t(loop.long_yield_limit_)*slices::targets[slices::Bits].units);
        require(loop.long_yield_rotation(false,true)==1 && done==unsigned(position==payload.size()),
                "only the terminal slice completes");
        ++turns;
    }
    require(client.rob().drain([&](Op& op) {
        const auto expected = ":" + std::to_string(payload.size()*4) + "\r\n";
        require(std::string_view(op.reply.data(),op.reply.size()) == expected,"exact population");
    }) == 1,"retire BITCOUNT");
    done = 0;
    check(worker().starts == starts+1 && worker().selected == selected+1 &&
          worker().accepted == accepted+1 && worker().snapshot.threshold.load() == t &&
          worker().slices == slices+turns && sweep().cost.eligible == eligible,
          "one selected start through prologue and all resumptions with x8 clock change");
    loop.long_yield_rotation(true);
}
void additional() {
    // One draw in B. What nobody has timed is timed at once, without a draw: GET, when it comes first.
    require(worker().starts == B*B+1 && worker().accepted == worker().selected+1 &&
            worker().selected >= B && worker().selected <= B+1, "first-start accounting");
    registry();
    diluted();
    wake_on_change();
    barriers();
    slices();
}
