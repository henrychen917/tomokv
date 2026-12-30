struct Gates {
    bool* opened;
    bool* waiting_io;
    unsigned* local;
    unsigned* cuts;
    bool open() const { return *opened; }
    unsigned capture(unsigned n) const { return n; }
    bool single(const Lanes::Lane*) const { return false; }
    bool boundary() { ++*local; return false; }
    uint64_t reference() const { return 300; }
    bool waiting(bool peer) { return peer || *waiting_io; }
    bool cut() { ++*cuts; return *waiting_io; }
};

void gates() {
    bool open = true, io = true;
    unsigned local = 0, cuts = 0;
    Gates hooks{&open, &io, &local, &cuts};
    {
        struct Classes : Gates {
            const Lanes* q;
            unsigned* refreshes;
            auto classifier() const {
                ++*refreshes;
                // The first batch promoted the next head. Its own
                // completion makes the remaining two short again.
                return [late = q->batches.size() == 1](const Lanes::Lane*) { return late; };
            }
        };
        Lanes batch;
        unsigned refreshes = 0, boundaries = 0, stops = 0;
        bool waiting = false;
        batch.post(0, B + 3);
        batch.visit([](unsigned) {}, false, Classes{{&open, &waiting, &boundaries, &stops},
                                                  &batch, &refreshes});
        check(refreshes == 3 && batch.batches == std::vector<unsigned>{B, 1, 2},
              "refresh the gather classifier after every dispatch");
    }
    Lanes q;
    q.owner.sweep->cost.seed(1,B);
    q.post(0, 2*B); q.post(127,1);
    q.visit([&](unsigned) { q.now += 2*B*B; }, false, hooks);
    check(q.ids.size() == B && cuts == 1 && q.depth(0) == B && q.depth(127) == 1,
          "stretch yields to IO at unit end");
    q.post(0,B); io = false;
    q.visit([](unsigned) {}, false, hooks);
    check(q.ids.back() == 127*kInboxSlots && q.depth(0) == 2*B,
          "owed high lane before low refills");
    q.visit([&](unsigned) { open = false; q.now += B; }, false, hooks);
    check(q.depth(0) == B && local == 2, "closed inbox bars local at exact boundary");
    q.post(0,1); open = true;
    q.visit([](unsigned) {}, true, hooks);
    check(q.depth(0) == 1 && local == 3 && cuts == 1, "resume only the frozen suffix");
    Lanes nested;
    nested.owner.sweep->cost.seed(1,B);
    nested.post(1, 2*B); nested.post(2,1);
    nested.visit([&](unsigned) {
        if (nested.batches.size() != 1) return;
        nested.post(1,B);
        nested.visit([](unsigned) {}, true, hooks);
        if (nested.lanes[1].retired != B) std::abort();
    }, false, hooks);
    check(nested.lanes[1].retired == 2*B && nested.depth(1) == B &&
          nested.lanes[2].retired == 1 && nested.owner.sweep->generation == 1,
          "recursive service shares endpoints and cannot acknowledge outer gather");
    Lanes idle;
    idle.owner.sweep->cost.seed(1,B);
    idle.post(1,B);
    io = true;
    idle.visit([&](unsigned) { idle.now += B*B; }, false, hooks);
    check(cuts == 2 && !idle.owner.sweep->active, "IO probe at an exhausted gate");
}

// The executor's readings of the clock serve the drain, and the drain's serve the executor.
void stamps() {
    struct Start : Gates {
        std::vector<uint64_t>* starts;
        void unit_start(uint64_t ns) const { starts->push_back(ns); }
    };
    bool open = true, io = false;
    unsigned local = 0, cuts = 0;
    std::vector<uint64_t> starts;
    Start hooks{{&open, &io, &local, &cuts}, &starts};
    Lanes q;
    q.owner.sweep->cost.seed(1, B);
    q.now = 100;
    q.post(0, 2*B); q.post(1, 1);
    unsigned clocks = 0;
    auto receive = [&](unsigned p, unsigned) {
        if (!q.depth(p)) return false;
        ++q.lanes[p].head;
        return true;
    };
    // The first two units report where their last command was done. The third does not.
    auto execute = [&](unsigned n) {
        q.batches.push_back(n);
        q.now += 10 * n;
        FusedDrainBudget::Service service{};
        if (q.batches.size() < 3) service.end = q.now;
        q.now += 7;  // notices and room after the last command
        return service;
    };
    auto clock = [&] { ++clocks; return q.now; };
    const auto taken = q.owner.drain(q, q, q.lanes.size(), false, receive, execute, clock, hooks);
    const auto& lanes = q.owner.sweep->lanes;
    // One reading before the first unit and one after the last, which had no end of its own. The
    // seven units of time after the first unit are in the charge of the second, those after the
    // second in the charge of the third.
    check(taken == 2*B+1 && q.batches == std::vector<unsigned>{B, B, 1} && clocks == 2,
          "the executor's end of a unit is the drain's");
    check(lanes[0].charged == 10*B + (7 + 10*B) && lanes[1].charged == 7 + 10 + 7,
          "what follows the last command is charged with the next unit");
    check(starts == std::vector<uint64_t>{100, 0, 0},
          "only a reading made for this unit is offered as its start");

    // One captured task is warmed in one step, a gather in three.
    struct Warm : Gates {
        std::vector<unsigned>* steps;
        void warm(const unsigned& task, unsigned step) const { steps->push_back(task * 4 + step); }
        bool single(const unsigned*) const { return false; }
    };
    struct Peeked : Lanes {
        mutable unsigned slots[kWords * 64][4]{};
        mutable unsigned peeks = 0, fronts = 0;
        const unsigned* front(unsigned p) const {
            ++fronts;
            return depth(p) ? &peek(p, 0) : nullptr;
        }
        const unsigned& peek(unsigned p, unsigned ahead) const {
            ++peeks;
            auto i = lanes[p].head + ahead;
            return slots[p][i] = (p << 4) + i;
        }
    };
    std::vector<unsigned> steps;
    Warm warm{{&open, &io, &local, &cuts}, &steps};
    auto run = [&](Peeked& inbox) {
        uint64_t now = 0;
        steps.clear();
        return inbox.owner.drain(inbox, inbox, inbox.lanes.size(), false,
            [&](unsigned p, unsigned) { return inbox.depth(p) && ++inbox.lanes[p].head; },
            [&](unsigned) { return FusedDrainBudget::Service{}; }, [&] { return now; }, warm);
    };
    Peeked one;
    one.post(3, 1);
    check(run(one) == 1 && steps == std::vector<unsigned>{(3u << 4) * 4 + 2},
          "a lone task is asked for in one step");
    Peeked two;
    constexpr unsigned a = (3u << 4) * 4, b = (70u << 4) * 4;
    two.post(3, 1); two.post(70, 1);
    check(run(two) == 2 && two.peeks == 4 &&
          steps == std::vector<unsigned>{a, b, a+1, b+1, a+2, b+2},
          "one lookup per warm slot across mask words and one at classification");
    Peeked pair;
    pair.post(3, 2);
    check(run(pair) == 2 && pair.peeks == 4 &&
          steps == std::vector<unsigned>{a, a+4, a+1, a+5, a+2, a+6},
          "two tasks in one lane keep the same stage order");
    struct Forced : Warm {
        Peeked& inbox;
        decltype(run)& nested;
        unsigned taken = 0;
        bool dependency(const unsigned* head) const { return !taken && *head == (3u << 4); }
        void force(const unsigned*) {
            taken = nested(inbox);
            inbox.post(3, 1);
        }
    };
    Peeked again;
    again.post(3, 1);
    Forced forced{warm, again, run};
    auto outer = again.owner.drain(again, again, again.lanes.size(), false,
        [&](unsigned p, unsigned) { return again.depth(p) && ++again.lanes[p].head; },
        [&](unsigned) { return FusedDrainBudget::Service{}; }, clock, forced);
    check(!outer && forced.taken == 1 && again.depth(3) == 1 && !again.fronts &&
          run(again) == 1 && steps == std::vector<unsigned>{a+6},
          "force uses the captured head and never carries it across nested dispatch");
}

void round_checks() {
    gates();
    stamps();
    using namespace tomo::rounds;
    for (uint64_t seed : {40, 80, 250, 400, 550}) {
        Cost cost;
        cost.seed(1, seed*B);
        const auto target = seed < 100 ? 1000u : seed < 500 ? 5000u : 10000u;
        unsigned rounds = 0;
        uint64_t want = seed;
        while (want < target) {
            cost.begin();
            for (unsigned i = 0; i != B; ++i)
                if (cost.complete(B, B*target)) cost.refresh(300);
            cost.finish();
            want = std::min<uint64_t>(target, 2*want);
            if (cost.current != want || cost.threshold() != B*std::min<uint64_t>(300,want))
                std::abort();
            ++rounds;
        }
        check(seed != 550 || rounds == 5, "one rise per sampled round and fresh reference");
    }
    Cost c;
    c.seed(1,400*B);
    c.begin(); c.complete(B-1, 0); c.finish();
    check(c.current == 400 && c.cohorts == 0, "partial holds across empty and excluded rounds");
    c.begin(); c.complete(0, UINT64_MAX); c.finish();
    c.begin(); c.complete(B, 0);
    check(c.current == 1 && c.count == 0 && c.cohorts == 1, "whole straddler and tick floor");
    c.finish();
    for (unsigned i = 0; i < 3; ++i) {
        c.begin(); c.complete(B,B*8); c.finish();
    }
    check(c.current == 8, "three samples sustain eightfold rise");
    for (auto count : {B,B*2-1}) {
        Cost fresh;
        fresh.seed(1,400*B);
        for (unsigned j = 1; j <= B*B; ++j) {
            fresh.begin();
            if (count > B) fresh.complete(B-1,10000*(B-1));
            bool refresh = fresh.complete(B,10000*B);
            if (refresh != (j%B == 0)) std::abort();
            if (refresh) fresh.refresh(300);
            fresh.finish();
            if (j == B-1 && fresh.reference != 400) std::abort();
            if (j == B && (fresh.threshold() != 9600 || fresh.eligible != count*B)) std::abort();
        }
        check(fresh.eligible == count*B*B && fresh.filled == B && fresh.next == 0,
              "first refresh drops bootstrap, full fresh turnover");
    }
    Visit v;
    v.head = UINT64_MAX-3; v.capture(4); v.start(UINT64_MAX);
    check(v.end == 4 && v.allowance == UINT64_MAX &&
          multiply<uint8_t>(128,2) == 255 && add<uint8_t>(254,2) == 255, "saturated clock and rebase");
    check(multiply<uint8_t>(15,17) == 255 && multiply<uint8_t>(16,15) == 240 && add<uint8_t>(254,1) == 255 &&
          multiply<uint64_t>(0,UINT64_MAX) == 0 && multiply<uint64_t>(UINT64_MAX,0) == 0 &&
          multiply<uint64_t>(1ull << 32, 1ull << 32) == UINT64_MAX &&
          multiply<uint64_t>(1ull << 32, (1ull << 32) - 1) == ((1ull << 32) - 1) << 32 &&
          add<uint64_t>(UINT64_MAX - 1, 1) == UINT64_MAX && add<uint64_t>(UINT64_MAX - 1, 2) == UINT64_MAX &&
          add<uint32_t>(UINT32_MAX - 2, 2) == UINT32_MAX && add<uint32_t>(1, 2) == 3,
          "saturating sum and product at their edges");
    std::array<Visit,3> lanes{};
    Shares parts;
    parts.append(0,2); parts.append(1,3); parts.append(2,1);
    parts.charge(lanes,101);
    check(lanes[0].charged == 33 && lanes[1].charged == 50 && lanes[2].charged == 18,
          "mixed lane conservation");
    bool exact = true;
    for (uint32_t n = 1; n <= width; ++n) {
        Shares singles;
        for (uint32_t i = 0; i < n; ++i) singles.append(n-1-i, 1);
        for (uint64_t ns : {uint64_t{0}, uint64_t{1}, uint64_t{101}, UINT64_MAX}) {
            std::array<Visit, width> charges{};
            charges[0].charged = 1;
            singles.charge(charges, ns);
            for (uint32_t i = 1; i < n; ++i) exact &= charges[i].charged == ns/n;
            exact &= charges[0].charged == add<uint64_t>(1, ns/n + ns%n);
        }
    }
    check(exact, "one task per lane keeps the final residue and saturating sum at every width");
    {
        // Every two- and three-way split, including the ends of both arithmetic paths.
        constexpr uint64_t bound = UINT32_MAX / width;
        bool conserved = true;
        for (uint32_t total = 2; total <= width; ++total)
            for (uint32_t a = 1; a < total; ++a)
                for (uint32_t b = 1; a + b <= total; ++b) {
                    Shares split;
                    split.append(2, a);
                    split.append(0, b);
                    if (a + b < total) split.append(1, total - a - b);
                    for (uint64_t ns : {uint64_t{0}, bound - 1, bound, bound + 1,
                                        uint64_t{UINT32_MAX}, UINT64_MAX}) {
                        std::array<Visit, 3> charge{};
                        charge[2].charged = UINT64_MAX - bound;
                        split.charge(charge, ns);
                        const auto x = uint64_t(Cost::Wide(ns) * a / total);
                        const auto y = a + b == total ? ns - x
                                                     : uint64_t(Cost::Wide(ns) * b / total);
                        conserved &= charge[2].charged == add<uint64_t>(UINT64_MAX - bound, x) &&
                                     charge[0].charged == y && charge[1].charged == ns - x - y;
                    }
                }
        check(conserved, "every lane charge equals wide division, including the last residue");
    }
    {
        // A turn without a front is the same as begin() with none, whatever the turn before left.
        Actions<6> some, empty;
        some.begin({1,2,3,4,5,6},0);
        empty.begin({1,2,3,4,5,6},0);
        some.cursor = empty.cursor = 4;
        some.begin({},B);
        empty.none();
        check(some.due == empty.due && some.remaining == empty.remaining && !empty.remaining &&
              some.cursor == empty.cursor && !empty.one([](unsigned) { return true; }, [](unsigned) {}),
              "a turn with no front grants nothing");
    }
    for (unsigned grant : {1u,3u,B}) {
        Actions<6> actions;
        std::array<unsigned,6> seen{};
        for (unsigned i = 0; i < 6*B; ++i) {
            actions.begin({B,B,B,B,B,B},0);
            actions.remaining = grant;
            auto ready = [](unsigned k) { return k != 2; };
            auto step = [&](unsigned k) { ++seen[k]; };
            actions.one(ready,[&](unsigned k) { step(k); actions.one(ready,step); });
            while (actions.one(ready,step)) {}
        }
        unsigned total = 0;
        for (unsigned k = 0; k < seen.size(); ++k) {
            if (k != 2 && seen[k] < 6*B*grant/5) std::abort();
            total += seen[k];
        }
        check(!seen[2] && total == 6*B*grant, "one rotating maintenance allowance across reentry");
    }
}
