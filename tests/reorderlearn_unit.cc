// S2 measures complete owner starts. Parser hints can be lost at any time.
// These observations use synthetic durations and the production sampler,
// completion, publication and parser paths. No wall clock is involved.
#include "src/core/reorder.h"
#include <unistd.h>
#include <memory>
#include <cstdio>
#include <cstdlib>

namespace tomo {
// The standalone binary has two ordinary verbs and a special. The production
// registry and its reserved ordinal are exercised by v13_s2_owner.inc.
uint32_t command_registry_size() { return 3; }
void multi_session_destroy(MultiSession* s) { if (s) std::abort(); }
}
namespace {
using namespace tomo;
using namespace tomo::r7;
void require(bool yes, const char* what) {
    if (!yes) { std::fprintf(stderr, "FAIL reorderlearn: %s\n", what); std::exit(1); }
}
void handler(Shard&, Op&) { std::abort(); }
CommandSpec spec(const char* name, unsigned id) {
    CommandSpec s(name, 2, 2, CmdFlags::Readonly, handler, 1, 1, 1, handler);
    s.id = id;
    return s;
}
Task publish(Client& c, const CommandSpec& s, bool hazard = false) {
    auto id = c.rob().dispatch_id();
    auto* op = c.rob().acquire<false>();
    require(op && op->push_arg(Slice(s.name)) && op->push_arg(Slice("key")), "live arguments");
    op->spec = &s;
    op->shard = 7;
    if (hazard) op->mark_atomic_hazard();
    op->state.store(OpState::Issued);
    c.rob().publish();
    return {&c,id,-1,nullptr};
}
void shapes() {
    auto a = spec("GET", 1), b = spec("BITCOUNT", 2);
    std::string data(1<<20,'x');
    for (unsigned n = 0; n <= 65; ++n) {
        Op op;
        require(op.push_arg(Slice("GET")) && op.push_arg(Slice(data.data(),n)), "shape args");
        op.spec = &a;
        const unsigned width = !n ? 0 : n == 1 ? 1 : n < 4 ? 2 : n < 8 ? 3 :
                               n < 16 ? 4 : n < 32 ? 5 : n < 64 ? 6 : 7;
        require(cost::shape(op) == cost::widths + width, "byte bucket edges");
        op.spec = &b;
        require(cost::shape(op) == 2*cost::widths + width, "distinct ordinals");
        require(op.push_arg(Slice(data)), "large optional argument");
        require(cost::shape(op) == 2*cost::widths+21, "all non-verb bytes count");
        op.cost_width = width+1;
        require(cost::shape(op) == 2*cost::widths+width, "captured shape survives rewriting");
    }
}
void sampling(unsigned control) {
    cost::Worker worker;
    worker.init(1,4);
    worker.sampler = cost::Sampler(42);
    std::mt19937_64 draws(42);
    for (unsigned block=0; block<128; ++block) {
        const unsigned offset = draws() & (cost::B-1);
        for (unsigned i=0; i<cost::B; ++i) {
            const auto before = worker.snapshot.cells[1].load();
            const bool selected = worker.select();
            require(selected == (i==offset), "independent draw for every block");
            if (selected || control==2)
                worker.complete({32,1,1,1,0,0},1,1);
            if (!selected) require(worker.snapshot.cells[1].load()==before,
                                   "unsampled tasks touch no cells");
        }
        require(worker.starts==(block+1)*cost::B && worker.selected==block+1 &&
                worker.accepted==block+1 && (worker.snapshot.cells[1].load()>>8)==block+1,
                "one accepted sample per block");
    }
}
void stream(unsigned control) {
    ReorderLearn costs(2);
    auto& w = costs.workers[1];
    auto& hints = costs.workers[0].hints;
    auto get = spec("GET",1), bits = spec("BITCOUNT",2), admin = spec("DEBUG",3);
    admin.flags |= CmdFlags::Admin;
    Client c(-1);
    const Task slow = publish(c,bits), fast = publish(c,get);
    const auto a = cost::shape(c.rob().at(fast.op_id)), b = cost::shape(c.rob().at(slow.op_id));
    const auto epoch = costs.generation();
    auto observe = [&](unsigned cell, uint64_t ns) {
        cost::Ticket ticket{32,epoch,0,cell,0,7};
        ticket.add(ns/2);
        ticket.add(ns-ns/2);
        const bool promoted = costs.complete(1,ticket,1);
#ifndef TOMO_REORDER_LEARN_NO_FOLD
        hints.collect(epoch);
#endif
        return promoted;
    };
    require(w.table.late(a) && hints.late(1,a), "cold shapes protected");
    observe(a,16);
    require(w.table.late(a), "half of threshold remains cold");
    observe(a,control==3 ? 16 : 15);
    require(!w.table.late(a), "strictly below half moves cold to ordinary");
    w.hints.collect(epoch);  // not the worker that sent it
    require(!w.hints.late(1,a) && w.hints.brief(1,a), "everyone hears of a shape once it is known");
    observe(b,32);
    observe(b,32);
    observe(b,32*cost::recovery);
    require(w.table.open(b), "one long service can be an interrupt");
    observe(b,32*cost::recovery);
    const auto stamped = [&](Task t, unsigned owner) {
        const auto& op = c.rob().at(t.op_id);
        parser_stamp(t, *op.spec, op, hints.late(owner, cost::shape(op)));
        return t;
    };
    require(stamped(fast,1).shard == ~int32_t{1} && stamped(slow,1).shard == ~int32_t{2},
            "learned slow shape picked after short");
    require(stamped(fast,0).shard == ~int32_t{2} &&
            stamped(publish(c,get,true),1).shard == ~int32_t{2} &&
            stamped(publish(c,admin),1).shard == -1,
            "owner isolation, hazard and special route");
    observe(a,32);
    if (control==1) for (unsigned i=0;i<3;++i) observe(a,32*cost::recovery);
    require(!w.table.late(a) && !hints.late(1,a), "rare outlier must not flip point rank");
    require(!observe(a,32) && !w.table.late(a) && w.table.open(a) && !hints.late(1,a),
            "two threshold hits raise a suspicion, of which nobody hears");
    for (unsigned i=1;i<=cost::recovery/2;++i) observe(a,32);
    require(!w.table.late(a), "what is left could still outweigh them");
    require(!observe(a,32) && w.table.late(a) && w.table.cells[a].check == cost::recovery && w.table.brief(a),
            "long once it cannot");
#ifndef TOMO_REORDER_LEARN_NO_FOLD
    require(hints.late(1,a) && hints.brief(1,a), "protected, but no reply goes out alone for it");
#endif
    {
        // Where owners set long commands aside, its answer can come late all the same.
        ReorderLearn aside(2, true);
        auto& told = aside.workers[0].hints;
        for (unsigned i=0;i<4;++i) aside.complete(1,{32,1,i<2 ? 32u : 32*cost::recovery,b,0,-1},1);
        for (unsigned i=0;i<2;++i) aside.complete(1,{32,1,40,b,0,-1},1);
        told.collect(1);
        require(aside.workers[1].table.brief(b) && told.late(1,b) && !told.brief(1,b),
                "no reply waits for a command that may be set aside");
        aside.complete(1,{32,1,1,a,0,-1},1);
        told.collect(1);
        require(!told.late(1,a) && told.brief(1,a), "ordinary shapes stay brief there");
    }
    {
        // A medium read, longer than four cheap commands and shorter than a gather, is long by one border and not by
        // the other. The owner goes by either, and knows both all the time.
        ReorderLearn aside(2, true);
        auto& table = aside.workers[1].table;
        auto& told = aside.workers[0].hints;
        const auto serve = [&](unsigned cell, uint64_t ns, bool both) {
            aside.complete(1,{both ? 32u/cost::medium : 32u,1,ns,cell,0,-1,false,both},1);
            told.collect(1);
        };
        for (unsigned i=0;i<2*cost::recovery;++i) serve(a,6,false), serve(b,12,true);
        require(table.counts_as_long(b) && !table.longer_than_gather(b) && table.late(b) && !table.along(b) &&
                told.late(1,b), "a medium read is set aside");
        require(!table.late(a) && !table.counts_as_long(a), "a command that does not grow needs a gather for it");
        table.apart(false);
        serve(b,12,true);
        require(!table.late(b) && table.along(b) && table.counts_as_long(b) && !told.late(1,b) && told.brief(1,b),
                "or runs with the others, and replies wait for it as for them");
        for (unsigned i=0;i<2*cost::recovery;++i) serve(b,40,true);
        require(table.longer_than_gather(b) && table.late(b) && !table.along(b) && told.late(1,b),
                "a longer one is set aside either way");
        table.apart(true);
        require(table.late(b) && !table.late(a), "back again");
        w.table.apart(false);
        require(!w.table.gathers && w.table.judge == w.table.cells.get() && !w.table.along(b), "without reordering there is one border");
        w.table.apart(true);
    }
    require(!observe(a,64) && w.table.brief(a), "one service as long as a send");
    require(observe(a,64) && !w.table.brief(a) && !hints.brief(1,a) && hints.late(1,a),
            "two services as long as a send cut batches");
    while (w.table.cells[a].check > 1) observe(a,1);
    require(w.table.late(a), "no early recovery");
    observe(a,1);
    require(!w.table.late(a) && w.table.brief(a) && w.exits==1 && w.entries==2 &&
            w.snapshot.reference==1 && w.snapshot.threshold==32, "exact recovery and diagnostics");

    // Two interrupted services raise a suspicion, and the next ones refute it. No one was told.
    observe(a,32);
    observe(a,32);
    require(w.table.open(a) && !w.table.late(a), "suspect");
    const auto changes = w.changes;
    for (unsigned i=1;i<cost::recovery;++i) observe(a,i%2 ? 1 : 9);
    require(w.table.open(a), "the examination runs to its end");
    observe(a,1);
    require(!w.table.open(a) && !w.table.late(a) && !hints.late(1,a) && w.changes==changes,
            "nothing changed");

    // A shape whose members differ: every n-th takes 30 thresholds, the others 1/32 of one.
    for (unsigned every : {10u,30u,40u}) {
        cost::History h;
        unsigned told = 0;
        for (unsigned i=1;i<=8*cost::recovery && !told;++i) {
            h.observe(i%every ? 100 : 30*3200,3200);
            if (h.state == cost::State::Protected) told = i;
        }
        std::printf("one dear in %u: long after %u services\n", every, told);
        // Beyond one in B no two of them fall into one window, and nothing raises the suspicion.
        require(every > cost::B ? !told : told && told < 3*cost::recovery, "dear members that take most of the time");
    }
    {
        // Three interrupts in a row are taken for a long shape. The mistake is over with the next examination.
        cost::History h;
        h.observe(1,3200);
        for (unsigned i=0;i<4;++i) h.observe(1000000,3200);
        require(h.state == cost::State::Protected, "taken for long");
        unsigned lasts = 0;
        while (h.state == cost::State::Protected) h.observe(100,3200), ++lasts;
        std::printf("a mistake lasts %u services\n",lasts);
        require(lasts <= cost::recovery && h.plain(), "a mistake lasts one examination");
        // One dear member in thirty, which takes nearly all of the time, stays long while it comes.
        for (unsigned i=0;i<4;++i) h.observe(1000000,3200);
        for (unsigned i=1;i<=20*cost::recovery;++i) {
            h.observe(i%30 ? 100 : 30*3200,3200);
            require(h.state == cost::State::Protected, "long while dear members take most of the time");
        }
    }
    {
        // Under examination nothing cheap ends it early once something dear was seen, but one dear service
        // alone, however long, is an interrupt.
        cost::History h;
        h.observe(1,3200);
        for (unsigned i=0;i<2;++i) h.observe(5000,3200);
        require(h.open() && !h.plain() && h.state == cost::State::Ordinary, "suspect, and timed wherever it runs");
        h.observe(1000000,3200);
        for (unsigned i=0;i<2*cost::B;++i) h.observe(100,3200);
        require(h.open(), "a run of cheap ones proves nothing after a dear one");
        for (unsigned i=0;i<cost::recovery;++i) h.observe(100,3200);
        require(!h.open() && h.plain(), "a third interrupt, of a millisecond, makes nothing long");
    }

    costs.complete(1,{32,epoch,1,a,0,7},1);
    costs.complete(1,{32,epoch,1,b+1,0,7},1);
    hints.collect(epoch);
    require(!hints.late(1,a) && !hints.late(1,b+1), "lost positive preserves earlier predictions");
    hints.publish(1,a,epoch,false);
    hints.publish(1,b,epoch,true);
    hints.publish(1,b+1,epoch,true);
    hints.collect(epoch);
    require(hints.late(1,a) && !hints.late(1,b+1) && !w.table.late(a),
            "overwritten prediction invalidates earlier owner hints only");
    costs.moved();
    hints.collect(costs.generation());
    const auto accepted = w.accepted;
    costs.complete(1,{32,epoch,32,a,0,7},1);
    require(hints.late(1,b+1) && w.discarded==1 && w.accepted==accepted && !w.table.late(a),
            "handoff clears parser hints and rejects stale tickets");
}
// Memory follows the shapes in use, not the square of the workers (ORDER.8). 128 workers know the shapes of
// a registry of 256 commands from each other.
size_t resident() {
    unsigned long total = 0, pages = 0;
    auto* f = std::fopen("/proc/self/statm","r");
    require(f && std::fscanf(f,"%lu %lu",&total,&pages) == 2, "statm");
    std::fclose(f);
    return size_t(pages) * size_t(sysconf(_SC_PAGESIZE));
}
void footprint() {
    constexpr unsigned N = 128;
    const auto before = resident();
    auto workers = std::make_unique<cost::Hints[]>(N);
    for (unsigned i=0;i<N;++i) workers[i].init(N,246*cost::widths);
    const auto boot = resident() - before;
    // Ten commands with keys and values of a few lengths each, reported by every owner to everybody.
    for (unsigned command=0;command<10;++command)
        for (unsigned width : {4u,5u,9u})
            for (unsigned io=0;io<N;++io) {
                for (unsigned owner=0;owner<N;++owner)
                    workers[io].publish(owner,(20*command+3)*cost::widths+width,1,true);
                workers[io].collect(1);
            }
    const auto used = resident() - before;
    std::printf("hints of %u workers: %zu KiB at boot, %zu KiB with 30 shapes from every owner\n",N,boot>>10,used>>10);
    require(boot < 2u<<20 && used < 12u<<20, "hints take memory by the shapes in use");
    bool all = true;
    for (unsigned owner=0;owner<N;++owner)
        all &= !workers[7].late(owner,3*cost::widths+4) && workers[7].brief(owner,3*cost::widths+4) &&
               workers[7].late(owner,3*cost::widths+6);
    require(all && workers[7].shapes() == 30, "every owner's answer is in the row of its shape");
    workers[7].collect(2);
    for (unsigned owner=0;owner<N;++owner) all &= workers[7].late(owner,3*cost::widths+4);
    require(all, "a shard move forgets them");
}
}
int main(int argc, char** argv) {
    unsigned control = argc>1 ? std::strtoul(argv[1],nullptr,10) : 0;
    shapes();
    sampling(control);
    stream(control);
    footprint();
    std::puts("PASS reorderlearn shapes, samples, owner histories, hint delivery and move");
}
