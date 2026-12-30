// Independent reduction by searching the retained costs, without the production
// bit mask, run counters or production bin arithmetic.
struct Oracle {
    struct Entry { uint64_t ns, t; };
    std::vector<Entry> trace;
    cost::State state = cost::State::Cold;
    unsigned suspect = 0, forgotten = 0;
    static unsigned bin(Entry e) {
        unsigned i = 0;
        while (i < B && __uint128_t(i+1)*e.t <= __uint128_t(e.ns)*B) ++i;
        return i;
    }
    void add(uint64_t ns, uint64_t t) {
        const unsigned i = trace.size();
        unsigned prev = 0;
        for (unsigned j = std::max(forgotten, i > B-1 ? i-B+1 : 0); j < i; ++j)
            prev += trace[j].ns >= trace[j].t;
        trace.push_back({ns,t});
        const bool pair = prev && ns >= t;
        bool same = i+1 >= B && ns < t;
        for (unsigned j = 0; same && j < B; ++j)
            same &= bin(trace[i-j]) == bin(trace[i]);
        if (suspect) {
            // The 256 services after the pair, or after the last verdict "long": dear ones, without the
            // longest, must outweigh the others, and those that are still to come cannot change it.
            double dear = 0, other = 0, longest = 0;
            for (unsigned j = suspect; j <= i; ++j) {
                (trace[j].ns >= trace[j].t ? dear : other) += trace[j].ns;
                if (trace[j].ns >= trace[j].t) longest = std::max(longest, double(trace[j].ns));
            }
            dear -= longest;
            const unsigned left = suspect+255-i;
            if (dear > other && dear-other >= double(left)*t) {
                state = cost::State::Protected;
                suspect = i+1;
            } else if (!left || (state != cost::State::Protected && same && !longest)) {
                state = cost::State::Ordinary;
                forgotten = i+1;
                suspect = 0;
            }
        } else if (pair) suspect = i+1;
        else if (i+1 >= B || (!prev && ns < t && ns < t-ns)) state = cost::State::Ordinary;
    }
};

void history() {
    using enum cost::State;
    constexpr uint64_t t = 3200;
    cost::History h;
    h.observe(t/2,t);
    check(h.state == Cold, "half T is intermediate");
    h.observe(t/2-1,t);
    check(h.state == Ordinary, "cheap without a dear admits early");
    h = {};
    h.observe(t,t);
    h.observe(0,t);
    check(h.state == Cold, "prior contrary evidence prevents early admission");
    for (unsigned i = 2; i < B; ++i) h.observe(t-1,t);
    check(h.state == Ordinary, "leave cold after 32 observations");
    h.observe(t,t);
    check(h.state == Ordinary, "dear exactly 32 apart do not pair");
    h.observe(t,t);
    check(h.state == Ordinary && h.open(), "two services of a full T raise a suspicion");
    const auto suspect = h;
    for (unsigned i = 1; i < 129; ++i) h.observe(t,t);
    const bool waits = h.state == Ordinary;
    h.observe(t,t);
    check(waits && h.state == Protected && h.check == 256,
          "settled when what is left cannot outweigh it, and examined again at once");
    const auto paired = h;
    h = suspect;
    h.observe(255*t,t);
    const bool one = h.state == Ordinary && h.open();
    h.observe(255*t,t);
    check(one && h.state == Protected, "two very long services are enough then, one can be an interrupt");
    for (bool stands : {false,true}) {
        h = suspect;
        unsigned at = 0;
        for (unsigned i = 1; i <= 256 && !at; ++i) {
            h.observe(i%(B-1) ? (i%2 ? 20 : 200) : stands ? 10*t : t,t);
            if (!h.open() || h.state == Protected) at = i;
        }
        check(stands ? h.state == Protected && at < 256 : h.state == Ordinary && at == 256,
              stands ? "long if the dear ones take most of the time"
                     : "a few interrupted services do not make a shape long");
        if (stands) continue;
        h.observe(t,t);
        check(!h.open(), "a refuted suspicion forgets its evidence");
    }
    h = suspect;
    for (unsigned i = 1; i < B; ++i) h.observe(20,t);
    const bool open = h.open();
    h.observe(20,t);
    check(open && !h.open() && h.state == Ordinary, "32 services of one size end it early");
    for (auto ns : {t/2, t-1, t/B-1}) {
        h = paired;
        for (unsigned i = 1; i < 256; ++i) h.observe(ns,t);
        const bool held = h.state == Protected;
        h.observe(ns,t);
        check(held && h.plain(), "a long shape goes back when a whole examination does not confirm it");
    }
    for (unsigned dear : {1u,2u}) {
        h = paired;
        for (unsigned i = 1; i <= 256; ++i) h.observe(i%100 == 50 && i/100 < dear ? 10*t : 20,t);
        check(dear == 2 ? h.state == Protected : h.plain(),
              dear == 2 ? "two long services among 256 short ones confirm it"
                        : "one long service does not, it may be an interrupt");
    }
    // Fault control. A rolling pair alone oscillates even though the underlying sequence never changes.
    // The verdict goes by time: one dear service in 31 of a shape whose others take half as long is no
    // reason, so the shape goes back once and stays there.
    unsigned switches = 0, turned = 0;
    uint32_t bits = 3;
    bool old = true;
    h = paired;
    for (unsigned i = 1; i <= B*B*4; ++i) {
        bool dear = i%(B-1) == 0;
        bits = (bits << 1) | dear;
        switches += old != (std::popcount(bits)>=2);
        old = std::popcount(bits)>=2;
        const auto before = h.state;
        h.observe(dear ? t : t/2,t);
        turned += h.state != before;
    }
    check(switches > B && turned == 1 && h.state == Ordinary, "a rolling pair oscillates, the verdict by time does not");
    h = {};
    h.observe(UINT64_MAX/2,UINT64_MAX);
    check(h.state == Ordinary && h.bin == B/2-1, "overflow-free half test and bin");
    for (unsigned seed : {40u,80u,250u,400u}) {
        Oracle oracle;
        h = {};
        std::mt19937 rng(seed);
        for (unsigned i = 0; i < 4096; ++i) {
            const auto scale = i < 1024 || i >= 3072 ? B*seed : B*seed*8;
            auto ns = rng()%(scale+scale/16);
            if (i%512 < 256) ns = (i%2+1)*scale/4;
            h.observe(ns,scale);
            oracle.add(ns,scale);
            if (h.state != oracle.state) std::abort();
        }
    }
    check(true, "independent decisions on both initial histories and x8 steps in both directions");
}

void coverage() {
    using namespace cost;
    bool differs = false;
    for (unsigned phase = 0; phase < B; ++phase) {
        Sampler a(phase), b(phase+B);
        unsigned picked = 0, other = 0;
        for (unsigned i = 0; i < B*B*B; ++i) {
            bool first = a.select(), second = b.select();
            differs |= first != second;
            picked += first;
            other += second;
            // Across every partial boundary a cut, idle turn or migration is a no-op.
            if (picked < (i+1)/B || picked > i/B+1 || other < (i+1)/B || other > i/B+1)
                std::abort();
        }
    }
    check(differs, "private independent phases and every partial-block bound");
    for (unsigned variant = 0; variant < 2; ++variant) {
        for (unsigned phase = 0; phase < B; ++phase) {
            Sampler draw(phase);
            History h;
            unsigned old_hits = 0, hits = 0, total = 0, selected = 0;
            for (unsigned i = 0; i < 8*B*B; ++i) {
                unsigned cursor = (i+phase)%2;
                unsigned fill = variant ? 2 : (cursor ? 1 : 2);
                for (unsigned j = 0; j < fill; ++j) {
                    bool dear = fill == 2 && j != cursor;
                    ++total;
                    old_hits += dear && j == cursor%fill;
                    if (!draw.select()) continue;
                    ++selected;
                    hits += dear;
                    h.observe(dear ? 4000 : 100,3200);
                }
            }
            if (old_hits || hits < 2 || selected != total/B || h.state != State::Protected)
                std::abort();
        }
        check(true, variant ? "fixed fill opposite cursor, old estimate misses every dear" :
                              "alternating multiplicity, old estimate misses every dear");
    }
    unsigned zero = 0;
    for (unsigned fill : {1u,2u,B/2,B}) {
        for (unsigned order = 0; order < 4; ++order) {
            Sampler sample(fill+order);
            unsigned hits[B]{}, selected[B]{}, offline[B]{};
            for (unsigned turn = 0; turn < B*B*B; ++turn) {
                const auto pos = turn%fill;
                const auto shape = (turn/fill)%B;
                bool dear = order == 0 ? !pos : order == 1 ? pos+1 == fill :
                            order == 2 ? pos == fill/2 : (turn&1);
                offline[shape] += dear;
                if (!sample.select()) continue;
                hits[shape] += dear;
                ++selected[shape];
            }
            for (unsigned j = 0; j < B; ++j) {
                zero += hits[j] == 0 && offline[j] > 0;
                if (!selected[j] || hits[j] > offline[j]) std::abort();
            }
        }
    }
    std::printf("observed zero-hit strata with heavy members=%u\n",zero);
    check(zero, "coverage retains missed strata across 32 shapes and fills");
}

void tickets() {
    using namespace cost;
    Table a,b;
    a.init(kReservedCommandId+2);
    b.init(kReservedCommandId+2);
    const auto key = (kReservedCommandId+1)*widths;
    Ticket first{3200,1,0,key}, second{3200,1,200,key};
    first.add(2000); first.add(1000);
    check(a.late(key) && b.late(key), "no training at prologue or partial tail");
    check(!a.complete(first,2) && !a.complete({},1) && !a.cells[key].seen,
          "stale generation and censor do not advance evidence");
    first.add(200);
    check(a.complete(second,1) && !a.late(key) && a.complete(first,1) && !a.late(key),
          "completion order, starting T and slice sum exclude residence");
    for (unsigned i = 0; i < cost::recovery && !a.late(key); ++i)
        if (!a.complete(first,1)) std::abort();
    check(a.late(key) && b.complete(second,1) && !b.late(key),
          "identical arguments admit different owner classes");
    check(!b.complete({3200,1,1,invalid},1) && b.late(b.size), "bad ordinal never indexes");
    first.add(UINT64_MAX);
    check(first.elapsed == UINT64_MAX, "slice sum saturates");
    std::printf("widths=%u history=%zu recovery=%u ticket=%zu\n",widths,sizeof(History),recovery,sizeof(Ticket));
}

// Replay a fixed, predeclared population on independent owner streams. Compare
// every decision by reducing retained input, including the first partial block
// of a leg. A stationary validation interval always includes B fresh updates.
void paired_replay() {
    using enum cost::State;
    unsigned checked = 0, rejected = 0;
    for (unsigned worker = 0; worker < 8; ++worker) {
        for (bool moving : {false,true}) for (bool reverse : {false,true}) {
            for (bool protected_start : {false,true}) {
                const unsigned seed = worker + B*(2*moving+reverse);
                cost::Sampler draw(seed);
                cost::History h;
                Oracle oracle;
                unsigned entries = 0, exits = 0;
                auto reduce = [&](uint64_t service, uint64_t t) {
                    auto prior = h.state;
                    h.observe(service,t);
                    oracle.add(service,t);
                    if (h.state != oracle.state) std::abort();
                    entries += h.state == Protected && prior != Protected;
                    exits += h.state != Protected && prior == Protected;
                    ++checked;
                };
                for (unsigned j = 0; j < B; ++j) reduce(protected_start ? 3200 : 1,3200);
                for (unsigned leg = 0; leg < 2; ++leg) {
                    const bool dear = reverse ^ bool(leg);
                    const unsigned t = moving && !dear ? 8*3200 : 3200;
                    const auto wanted = dear ? Protected : Ordinary;
                    unsigned valid = 0;
                    // Up to one examination that began in the last leg, and one of this leg.
                    for (unsigned i = 0; i < B*(2*cost::recovery+2*B); ++i) {
                        if (!draw.select()) continue;
                        // A phase change, idle gap, stale or censored member is
                        // never a reason to advance either exit counter.
                        if (i/B < B) { ++rejected; continue; }
                        const uint64_t service = moving ? 3200 : dear ? t : t/2;
                        reduce(service,t);
                        if (++valid >= 2*cost::recovery && h.state != wanted) std::abort();
                    }
                    if (valid != 2*cost::recovery+B) std::abort();
                    std::printf("worker=%u seed=%u initial=%u moving=%u leg=%u T=%u "
                                "class=%u entries=%u exits=%u run=%u check=%u\n",
                                worker,seed,protected_start,moving,leg,t,unsigned(h.state),
                                entries,exits,h.run,h.check);
                }
            }
        }
    }
    check(checked && rejected, "both histories and directions agree through a fresh validation window");

    // Two intentionally broken recovery policies get the wrong answer on
    // isolated dear samples, even though neither ever sees another pair.
    cost::History h;
    for (unsigned i = 0; i < cost::recovery; ++i) h.observe(32,32);
    unsigned old_clean = 0;
    bool stuck = h.state == Protected;
    for (unsigned i = 1; i <= 2*cost::recovery; ++i) {
        unsigned ns = i%B ? 1 : B;
        h.observe(ns,B);
        old_clean = ns < B ? old_clean+1 : 0;
    }
    check(stuck && old_clean < cost::recovery && h.state == Ordinary,
          "stuck protection and reset-on-every-dear controls fail the reverse step");
}

void parsed_widths() {
    Op op;
    bool exact = true;
    for (unsigned i = 0; i != 20; ++i) {
        exact &= op.push_arg(Slice("x", i ? UINT32_MAX : 1));
        exact &= cost::parsed_width(op) == cost::argument_width(op);
    }
    op.reset();
    exact &= op.push_arg(Slice("get")) && op.push_arg(Slice(""));
    check(exact && !cost::parsed_width(op), "argument width includes carry, spill and empty key");
}

void mailbox() {
    cost::Hints cache;
    cache.init(128,128);
    cache.publish(0,1,1,true);
    cache.publish(127,1,1,true);
    cache.collect(1);
    check(!cache.late(0,1) && !cache.late(127,1) && cache.late(64,1),
          "independent subscriptions in both words");
    cache.publish(127,2,1,true);
    cache.publish(127,3,1,true);
    cache.collect(1);
    check(!cache.late(127,1) && cache.late(127,2) && !cache.late(127,3),
          "losing a positive hint cannot erase other observed shapes or teach a new one");
    cache.publish(127,1,1,false);
    cache.publish(127,3,1,true);  // the lost negative must survive a second overwrite
    cache.publish(127,65,1,true);
    cache.collect(1);
    check(cache.late(127,1) && !cache.late(127,65) && !cache.late(0,1),
          "overwritten protection drops stale early bits on that owner");
    cache.publish(127,2,1,true);
    cache.collect(2);
    check(cache.late(127,2) && cache.late(0,1) && cache.late(127,65) &&
          cache.late(128,0) && cache.late(0,128), "stale or missing predictions stay late");

    cost::Worker owner;
    owner.init(1,1);
    auto& h = owner.table.cells[1];
    for (unsigned i = 0; i < 4; ++i) owner.complete({32,1,32*cost::recovery,1},1,1);
    while (h.check > 1) owner.complete({32,1,1,1},1,1);
    owner.censor();
    if (owner.complete({32,1,1,1},2,1)) std::abort();
    check(owner.discarded == 2 && h.check == 1 && h.state == cost::State::Protected,
          "censored or stale update cannot end an examination");
}
