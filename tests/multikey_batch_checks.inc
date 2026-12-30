// Replay the rel122mk6 schedules (10b752831d) with S1's frozen rounds,
// measured service and read-sensitive admission.
// Included in the default-engine replay fixture. Count tasks where the
// executor gathers them and independently where the weave receives them.
// Force the feedback gate on to take clock noise and training out of the
// comparison. No assertion depends on the duration of a real operation.
struct Counts {
    unsigned tasks = 0, batches = 0, cuts = 0;
    bool operator==(const Counts&) const = default;
    void report(unsigned workers, unsigned pipe, unsigned commands, bool reference) const {
        std::printf("multikey db0=%d owners=%u depth=%u reference=%d drain=%u/%u "
                    "fanout=%u/%u\n", kSingleDatabase, workers, pipe, reference,
                    tasks, batches, cuts, commands);
        std::fflush(stdout);
    }
};

// One key on each of eight shards for the narrow pipeline. In the wide
// pipeline use four shards on each of the eight workers. Seed real tables.
std::string frame(bool write, unsigned keys, unsigned group = 0) {
    std::string wire = "*" + std::to_string(1 + keys * (1 + write)) + "\r\n$4\r\n" +
                       (write ? "MSET" : "MGET") + "\r\n";
    for (unsigned k = 0; k < keys; ++k) {
        auto* shard = server.thread(k % 8).shards()[k / 8];
        auto& store = shard->store();
        for (unsigned i = 0; store.size() < 1024; ++i) {
            auto key = "seed-" + std::to_string(i);
            const auto hash = FlatStore::hash_key(Slice(key));
            if (server.router().shard_of(hash) != shard->id()) continue;
            require(store.insert(hash, store.make_set_string(Slice(key), Slice("v"))) ==
                        FlatStore::InsertResult::Inserted, "weave floor");
        }
        shard->publish_size();
        std::string key;
        for (unsigned i = 0; i < 16384; ++i) {
            key = (write ? "w-" : "r-") + std::to_string(group) + "-" + std::to_string(i);
            if (server.router().shard_of(FlatStore::hash_key(Slice(key))) == shard->id()) break;
            key.clear();
        }
        require(!key.empty(), "key on selected shard");
        wire += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        if (write) wire += "$256\r\n" + std::string(256, 'x') + "\r\n";
    }
    return wire;
}

void buffer(Client& c, unsigned id, const std::string& wire) {
    record_writes(c);
    c.set_id(id);
    c.set_ifid_thread(0);
    c.set_wb_slot(io.self_->assign_wb_slot(&c));
    size_t avail;
    auto* dst = c.read_space(wire.size(), avail, true);
    require(dst && avail >= wire.size(), "complete pipeline fits");
    std::memcpy(dst, wire.data(), wire.size());
    c.commit_read(wire.size());
}

template<class After>
void count_drain(unsigned owner, Counts& counts, bool reference, After after, bool cut = false) {
    auto& ctx = server.thread(owner);
    auto& loop = loops[owner];
    auto& budget = server.fused_drain_budget(owner);
    const auto before = budget.batches.load();
    const unsigned prior = counts.batches;
    uint64_t now = 0;
    auto execute = [&](auto& batch, unsigned n) {
        ++counts.batches;
        counts.tasks += n;
        loop.exec_batch(batch, n);
        now += n * 3125ull;
        after(counts.tasks);
        return FusedDrainBudget::Service{};
    };
    if (reference) {
        Task batch[kGenthreadExBatchOps];
        unsigned n = 0;
        ctx.drain_tasks_unmasked([&](const Task& task) {
            batch[n++] = task;
            if (n == kGenthreadExBatchOps) { execute(batch, n); n = 0; }
        });
        if (n) execute(batch, n);
    } else {
        // Seed a 3 ns cost only for the forced full-lane visit. One
        // 100 us unit crosses its lane grant with actual IO pending.
        budget.sweep->cost.seed(1, 32 * (cut ? 3 : 3125));
        const auto capped = budget.capped_batches.load();
        if (cut)
            require(post_from<Door::Client>(ctx, 0, nullptr, loop.ring_, ctx.sig()) && ctx.any_io_inbound(),
                    "real IO wake for the second visit");
        ExLoop::RoundHooks hooks{loop, *budget.sweep, false};
        ctx.drain_tasks_budgeted(budget, execute, true, [&] { return now + 900'000; }, hooks);
        require(budget.batches.load() - before == counts.batches - prior &&
                    budget.capped_batches.load() == capped + cut && hooks.interrupted == cut,
                "production batch count and only the forced cut");
        if (cut)
            require(ctx.drain_clients([](Client* c) { require(!c, "only the IO hint"); }) == 1,
                    "forced IO wake consumed once");
    }
    loop.flush_xshard_commits();
    counts.cuts = server.atomic_fanout_cuts();
}

Counts narrow(unsigned pipe, bool reference, bool warm = false) {
    wblat::Binding binding(wb);
    const auto read = frame(false, 8);
    Counts counts;
    unsigned visits = 0;
    for (unsigned i = 0; i < 5; ++i) {
        // This separate positive control supplies a qualifying sample even
        // before the first pair. The cold schedule uses real completions only.
        if (warm)
            for (unsigned n = 0; n < 32; ++n) server.note_atomic_snapshot_complete(0);
        Client c(-1);
        std::string wire;
        for (unsigned j = 0; j < pipe; ++j) {
            const auto pos = (i * pipe + j) % 20;
            // These writes must be independent to enter the same admission.
            wire += pos == 2 || pos == 3 ? frame(true, 8, j) : read;
        }
        buffer(c, i + 1, wire);
        for (unsigned turn = 0; c.has_input() && turn < pipe; ++turn) {
            const auto begin = c.rob().dispatch_id();
            if (c.capacity_wait()) retry();
            else visit(c);
            if (!i && !turn)
                // What arrived together is admitted together, however many groups it opens.
                require(c.rob().dispatch_id() == pipe, "initial pair stays together");
            visits += c.rob().dispatch_id() > begin;
            for (unsigned t = 0; t < owners; ++t)
                count_drain(t, counts, reference, [](unsigned) {});
            release(held);
            retire(c);
        }
        require(c.rob().flush_id() == pipe && !c.has_input(), "whole 9:1 pipeline retired");
        finish(c);
    }
    counts.report(owners, pipe, 5 * pipe, reference);
    require(counts.batches == visits * 8,
            "one owner batch per serving turn on each of eight lanes");
    require(!server.atomic_window_stalls() && counts.tasks == 5 * pipe * 8 &&
            !counts.cuts, "every fragment runs with room");
    for (unsigned i = 0; i < owners; ++i)
        require(!server.fused_drain_budget(i).hits, "no narrow drain cut");
    return counts;
}

// Each 32-key operation sends a single task per owner. Replace one pipeline
// per completed batch. On the next visit leave eight free slots for the
// final producer, so its ninth frame must be refused. Owner 7
// reaches its captured frontier while the other seven keep up. This is
// an interleaving of single-owner turns, with no concurrent worker threads.
Counts wide(bool reference) {
    wblat::Binding binding(wb);
    constexpr unsigned pipe = 32, last = 7;
    const unsigned slots = server.thread(last).task_capacity(0);
    constexpr unsigned prefix = 8, partial = pipe - prefix;
    const unsigned population = slots / pipe, pipelines = 2 * population + 2;
    const unsigned commands = 2 * slots + partial + pipe;
    require(population && slots == population * pipe, "whole pipelines fill the lane");
    // The lane must be the first thing to fill. Atomic is off, so only the
    // MGET half of this backlog takes room, until finish retires the clients.
    fixed_window(server, commands / 2 * 32);
    const auto pair = frame(false, 32) + frame(true, 32);
    std::string wire;
    for (unsigned j = 0; j < pipe / 2; ++j) wire += pair;
    std::vector<std::unique_ptr<Client>> clients;
    Counts counts, peers;
    full_attempts = 0;
    auto add = [&] {
        auto& c = *clients.emplace_back(std::make_unique<Client>(-1));
        const bool short_pipe = clients.size() == pipelines - 1;
        buffer(c, clients.size(), short_pipe ? wire.substr(0, pair.size() * (partial / 2)) : wire);
        visit(c);
        require(c.rob().dispatch_id() == (clients.size() == pipelines ? prefix : short_pipe ? partial : pipe),
                "producer exhausts exactly one lane");
        for (unsigned i = 0; i < last; ++i)
            count_drain(i, peers, reference, [](unsigned) {});
    };
    for (unsigned i = 0; i < population; ++i) add();
    auto& lane = server.thread(last);
    require(!lane.task_free_slots(0), "full before first visit");
    auto refill = [&](unsigned n) {
        if (n <= slots && n % pipe == 0) add();
        if (n == slots + pipe) { add(); add(); }
    };
    count_drain(last, counts, reference, refill);
    if (!reference) {
        require(counts.tasks == slots && clients.size() == 2 * population && !lane.task_free_slots(0) &&
                    !server.fused_drain_budget(last).hits, "refills wait for a fresh S1 capture");
        count_drain(last, counts, false, refill, true);
    }
    auto& c = *clients.back();
    require(clients.size() == pipelines && c.capacity_wait() && c.rob().dispatch_id() == prefix &&
            server.io_capacity_waits() == 1 && full_attempts == 1 && c.has_parked_head(),
            "ninth frame refused after a full prefix");
    require(reference ? counts.tasks == 2 * slots + pipe :
                counts.tasks == slots + pipe && !lane.task_free_slots(0) &&
                server.fused_drain_budget(last).hits == 1, "bounded visit despite refill");
    const auto before = server.atomic_fanout_cuts();
    if (!reference) {
        for (unsigned turn = 0; turn < 8; ++turn) {
            retry();
            require(full_attempts == 1 && server.atomic_fanout_cuts() == before,
                    "demand guard excludes a known full lane");
            visit(c);
            require(full_attempts == 1 && c.has_parked_head() &&
                    !lane.task_free_slots(0) && c.capacity_wait() && c.rob().dispatch_id() == prefix &&
                    io.capacity_waiters_.size() == 1, "FIFO and active visits under sustained refusal");
        }
        count_drain(last, counts, false, [](unsigned) {});
    }
    require(server.atomic_fanout_cuts() == before && full_attempts == 1,
            "every full-lane refusal precedes snapshot registration");
    retry();
    require(!c.capacity_wait() && !c.has_parked_head() && c.rob().dispatch_id() == pipe,
            "first retry with room succeeds");
    for (unsigned i = 0; i < owners; ++i)
        count_drain(i, i == last ? counts : peers, reference, [](unsigned) {});
    counts.tasks += peers.tasks;
    counts.batches += peers.batches;
    counts.report(owners, pipe, commands, reference);
    require(counts.tasks == commands * owners && counts.cuts == commands / 2,
            "all tasks and every admitted fan-out accounted for");
    for (auto& client : clients) {
        finish(*client);
        require(client->rob().flush_id() == (client == clients[pipelines - 2] ? partial : pipe),
                "each wide reply retired once");
    }
    require(server.atomic_read_floor() == UINT64_MAX && !server.atomic_inflight() && !keys(),
            "no retained snapshot or credit");
    return counts;
}

// One available key admits the entire visit, including its second MSET.
void pair_boundary(unsigned room) {
    wblat::Binding binding(wb);
    Client c(-1);
    fill();
    release(room);
    receive(c, 30, 2);
    require(!c.capacity_wait() && c.rob().dispatch_id() == 2 && keys() == held + 16,
            "pair crosses share together");
    release(held);
    finish(c);
}

void current_room() {
    wblat::Binding binding(wb);
    Client a(-1), b(-1);
    const auto read = frame(false, 32);
    buffer(a, 20, read);
    visit(a);
    require(server.thread(7).task_free_slots(0) == server.thread(7).task_capacity(0) - 1, "partially occupied lane");
    buffer(b, 21, read);
    io.capacity_wait_join(&b);
    const auto cuts = server.atomic_fanout_cuts();
    retry();
    require(!b.capacity_wait() && b.rob().dispatch_id() == 1 &&
                server.atomic_fanout_cuts() == cuts + 1, "first visit computes actual room");
    finish(a);
    finish(b);
    io.capacity_wait_join(&b);
    io.capacity_wait_forget(&b);
    require(!b.capacity_wait() && io.capacity_waiters_.empty(), "close or migration unlinks waiter");
}

// A task now carries every shard of a request at one owner. Put the
// misalignment between connections instead: the next connection starts
// in the preceding one's last batch, and the final batch has a short tail.
void continuation_checks(bool slow) {
    wblat::Binding binding(wb);
    constexpr unsigned turns = 4, width = kGenthreadExBatchOps;
    constexpr unsigned count = width + (turns - 1) * (width - 1);
    constexpr uint64_t slow_ns = 1'000'000 / width, fast_ns = 4'000;
    // Each connection starts with a plain write. Hold every scatter read
    // until the last owner has consumed the whole captured suffix.
    constexpr unsigned reads = width / 2 + (turns - 1) * ((width - 1) / 2);
    fixed_window(server, reads * 32);
    const auto read = frame(false, 32), write = frame(true, 32);
    std::vector<std::unique_ptr<Client>> clients;
    for (unsigned t = 0; t < turns; ++t) {
        auto& c = *clients.emplace_back(std::make_unique<Client>(-1));
        const unsigned n = width - (t + 1 != turns);
        std::string wire;
        for (unsigned i = 0; i < n; ++i) wire += i % 2 ? read : write;
        buffer(c, 22 + t, wire);
        visit(c);
        require(c.rob().dispatch_id() == n, "admit the misaligned pipeline");
    }
    require(keys() == reads * 32, "only the reads took room with atomic off");
    constexpr unsigned last = 0;  // local completions drive the clock
    uint64_t now = 0;
    batch_clock = &now;
    for (unsigned i = 1; i < owners; ++i)
        require(loops[i].drain_tasks(true) == count, "other owners completed");
    auto& budget = server.fused_drain_budget(last);
    auto& ctx = server.thread(last);
    require(post_from<Door::Client>(ctx, 0, nullptr, loops[last].ring_, ctx.sig()) && ctx.any_io_inbound(),
            "pending IO on both sides of the grant");
    // A slow batch uses the entire grant. In the fast case, setup and a
    // batch together exceed it, but setup must not debit the owner's time.
    budget.sweep->cost.seed(1, rounds::width * (slow_ns / count));
    if (slow) {
        loops[last].bind_fused_completion(&now, [](void* p, Client*) {
            *static_cast<uint64_t*>(p) += slow_ns;
        });
    } else {
        now = 900'000;
        loops[last].bind_fused_completion(&now, [](void* p, Client*) {
            *static_cast<uint64_t*>(p) += fast_ns;
        });
    }
    progress_calls = 0;
    const auto tasks = loops[last].drain_tasks(true);
    const auto first_now = now;
    unsigned total = tasks;
    const auto& lane = budget.sweep->lanes[0];
    require(lane.length == count && lane.allowance == slow_ns * width &&
                lane.charged == (slow ? width * slow_ns : count * fast_ns), "only dispatch debits the initial grant");
    for (unsigned turn = 1; slow && turn < turns; ++turn) {
        budget.sweep->cost.seed(1, rounds::width * (slow_ns / count));
        const auto n = loops[last].drain_tasks(false);
        require(n == std::min(width, count - total) && lane.length == count - total &&
                    lane.charged == n * slow_ns && lane.allowance == width * lane.length * (slow_ns / count) &&
                    budget.hits == turn + 1, "every cut reflags exactly the unexecuted suffix");
        total += n;
    }
    batch_clock = nullptr;
    loops[last].bind_fused_completion(nullptr, [](void*, Client*) {});
    require(ctx.drain_clients([](Client* c) { require(!c, "only the IO hint"); }) == 1,
            "one pending wake serviced after the owner turns");
    std::printf("continuation db0=%d tasks=%u checked=%u elapsed_ns=%llu\n",
                kSingleDatabase, tasks, progress_calls, (unsigned long long)now);
    require(total == count && budget.batches == turns && budget.capped_batches == (slow ? turns : 0u) &&
                budget.sweep->units == turns && !budget.sweep->active,
            "complete or partial batches with every actual cut counted");
    if (slow)
        require(tasks == width && first_now == width * slow_ns && now == count * slow_ns &&
                    budget.hits == turns && !progress_calls, "depleted service never continues");
    else
        require(tasks == count && now == 900'000 + count * fast_ns && !budget.hits && !progress_calls &&
                    budget.sweep->generation == 1 && lane.head == lane.end,
                "all trailing tasks complete in the original capture without legacy probes");
    for (unsigned t = 0; t < turns; ++t) {
        finish(*clients[t]);
        require(clients[t]->rob().flush_id() == width - (t + 1 != turns),
                "each misaligned reply retired once");
    }
}

static void batch_checks() {
    for (bool slow : {false, true})
        CoreConcurrencyTest(false, false, 8, false, 64).continuation_checks(slow);
    for (bool reorder : {false, true}) {
        CoreConcurrencyTest(reorder, false, 8, false, 64).current_room();
        for (auto room : {1u, 8u, 16u, 32u})
            CoreConcurrencyTest(reorder, false).pair_boundary(room);
    }
    const auto unbounded = CoreConcurrencyTest(false, false, 8, false, 64).wide(true);
    const auto bounded = CoreConcurrencyTest(false, false, 8, false, 64).wide(false);
    require(bounded.cuts == unbounded.cuts && bounded.batches == unbounded.batches,
            "16 blocked visits leave the admitted fan-out and unit counts identical");
    for (unsigned pipe : {8u, 32u}) {
        const auto expected = CoreConcurrencyTest(false, false, 16, true, 128).narrow(pipe, true);
        const auto actual = CoreConcurrencyTest(false, false, 16, true, 128).narrow(pipe, false);
        const auto warm = CoreConcurrencyTest(false, false, 16, true, 128).narrow(pipe, false, true);
        require(warm == expected, "a read-heavy sample preserves the original batch");
        require(actual == expected, "cold and warm visits preserve identical batches");
    }
}
