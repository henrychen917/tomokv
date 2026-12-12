// Production accumulators, mailboxes, folder, task encoding and owner queues.
// No server, sockets, elapsed-time oracle, or alternate scheduling implementation.
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>
#define TOMO_REORDER_LEARN_TEST
#include "src/core/reorder.h"
namespace tomo { void multi_session_destroy(MultiSession* s) { if (s) std::abort(); } }
namespace {
using namespace tomo;
using namespace tomo::r7;
void require(bool yes, const char* what) {
    if (!yes) { std::fprintf(stderr, "FAIL reorderlearn: %s\n", what); std::exit(1); }
}
void handler(Shard&, Op&) { std::abort(); }
CommandSpec spec(const char* name, unsigned id, unsigned length) {
    CommandSpec out(name, 1, -1, CmdFlags::Readonly, handler, 1, -1, 1, handler);
    out.id = id; out.set_length_class(length); return out;
}
Task publish(Client& c, const CommandSpec& s, bool hazard = false) {
    const auto id = c.rob().dispatch_id(); auto* op = c.rob().acquire();
    require(op != nullptr, "ROB space"); op->spec = &s; op->shard = 7;
    op->push_arg(Slice(s.name)); op->push_arg(Slice("key"));
    if (hazard) op->mark_atomic_hazard();
    op->state.store(OpState::Issued, std::memory_order_release); c.rob().publish();
    return Task{&c, id, -1, nullptr};
}
void add(LearnWorker& w, unsigned cell, unsigned count, uint64_t ns) {
    // Fixed fake durations, not sleeps. Each iteration is one execute.
    for (unsigned i = 0; i < count; ++i) {
        w.countdown = 0;
        LearnTicket t; uint64_t clock = 100;
        t.start(w, cell, [&] { return clock; }); clock += ns;
        t.finish(true, [&] { return clock; });
    }
}
void fold(ReorderLearn& l, uint64_t second) { l.workers[0].publish(second); l.fold(second); }
void shapes() {
    auto mset = spec("MSET", 1, 1); auto range = spec("LRANGE", 2, 2);
    auto bytes = spec("GETRANGE", 3, 2); auto set = spec("SET", 4, 0);
    for (unsigned size = 1; size <= 65; ++size) {
        unsigned expected = size == 1 ? 0 : size == 2 ? 1 : size <= 4 ? 2 :
            size <= 8 ? 3 : size <= 16 ? 4 : size <= 32 ? 5 : 6;
        require(learn_bucket(size) == expected, "shape boundaries");
    }
    Op op; op.push_arg(Slice("MSET")); op.push_arg(Slice("k")); op.push_arg(Slice("v"));
    require(learn_shape(learn_descriptor(mset), op) == 0, "MSET pairs");
    op.push_arg(Slice("k")); require(learn_shape(learn_descriptor(mset), op) == 7, "invalid pairs");
    Op r; for (const auto* arg : {"LRANGE", "k", "0", "9"}) r.push_arg(Slice(arg));
    require(learn_shape(learn_descriptor(range), r) == 4, "inclusive width");
    r.replace_arg(3, Slice("-1")); require(learn_shape(learn_descriptor(range), r) == 7, "tail relative");
    r.replace_arg(3, Slice("9223372036854775808")); require(learn_shape(learn_descriptor(range), r) == 7, "overflow");
    r.replace_arg(3, Slice("64")); require(learn_shape(learn_descriptor(bytes), r) == 1, "byte units");
    std::string huge(1 << 20, 'x'); r.replace_arg(3, Slice(huge.data(), huge.size()));
    require(learn_shape(learn_descriptor(set), r) == 0, "SET ignores payload bytes");
}
void encoding() {
    auto get = spec("GET", 1, 0); auto bitcount = spec("BITCOUNT", 2, 2);
    auto learn = std::make_unique<ReorderLearn>(1); learn->register_command(get); learn->register_command(bitcount);
    learn->table[8].store(kLearnValid | 2); learn->rank_by_command[1].store(2);
    auto c = std::make_unique<Client>(-1);
    (void)publish(*c, bitcount);
    for (unsigned distance = 1; distance < 64; ++distance) {
        auto task = publish(*c, get);
        learn_stamp(task, learn.get());
        uint8_t length;
        require(candidate(task, length) && length == 2, "latched rank decoded");
        learn->table[8].store(kLearnValid | 0); learn->rank_by_command[1].store(1);
        require(candidate(task, length) && length == 2, "publication cannot change queued rank");
        learn->table[8].store(kLearnValid | 2); learn->rank_by_command[1].store(2);
    }
    auto hazard_client = std::make_unique<Client>(-1);
    auto hazard = publish(*hazard_client, get, true);
    learn->table[8].store(kLearnValid); learn_stamp(hazard, learn.get());
    uint8_t length; require(candidate(hazard, length) && length == 2, "atomic hazard stays long");
}
void static_stamp() {
    auto get = spec("GET", 1, 0), bitmap = spec("BITCOUNT", 2, 2);
    auto c = std::make_unique<Client>(-1);
    Task short_task = publish(*c, get), long_task = publish(*c, bitmap);
    auto learn = std::make_unique<ReorderLearn>(1);
    learn->register_command(get); learn->register_command(bitmap);
    learn_stamp(short_task, learn.get()); learn_stamp(long_task, learn.get());
    require(learned_length(short_task, 2) == 0, "static fallback stamps immutable short rank");
    require(learned_length(long_task, 0) == 2, "static fallback stamps immutable long rank");
    Task hazard = publish(*c, get, true); learn_stamp(hazard, learn.get());
    require(learned_length(hazard, 0) == 2, "static fallback stamps atomic hazard long");
    auto write = spec("SETRANGE",4,2); write.flags = CmdFlags::Write;
    learn->register_command(write);
    auto wtask=publish(*c,write); learn_stamp(wtask,learn.get());
    require(learned_length(wtask,2)==0,"long writes stamp short");
    Task positive = short_task; positive.shard = 7; learn_stamp(positive, learn.get());
    require(positive.shard == 7, "positive special shard unchanged");
    auto admin = spec("DEBUG", 3, 0); admin.flags |= CmdFlags::Admin;
    Task special = publish(*c, admin); learn_stamp(special, learn.get());
    require(special.shard == -1, "negative special task unchanged");
}
void histogram_tests() {
    auto get=spec("GET",1,0), range=spec("LRANGE",2,2), point=spec("PING",3,0);
    auto l=std::make_unique<ReorderLearn>(1);
    for (auto* s : {&get,&range,&point}) l->register_command(*s);
    auto& w=l->workers[0];
    add(w,8,24,100); add(w,16,23,100); fold(*l,1);
    require(!(l->table[16]&kLearnValid),"minimum histogram evidence");
    add(w,16,1,100); fold(*l,2);
    require(l->rank(16,2)==0,"sixteenth threshold publishes short");
    // 24 cheap + 8 expensive = exactly a quarter. Point reference stays cheap.
    add(w,16,8,65536); fold(*l,3);
    require(l->rank(16,0)==2,"quarter threshold publishes long");
    add(w,16,8,100); fold(*l,4);
    require(l->rank(16,0)==2,"middle band retains long");
    require(l->reference==128 && l->threshold==8192,"point weighted median reference");
    // Rare outliers would dominate a mean, but are below a sixteenth by count.
    add(w,24,31,100); add(w,24,1,10000000); fold(*l,5);
    require(l->rank(24,2)==0,"rare outlier must not flip point rank");
    fold(*l,40);
    require(l->table[16]==0 && l->rank(16,2)==2,"stale history returns to static");
    auto m=std::make_unique<ReorderLearn>(1); m->register_command(get); m->register_command(point);
    add(m->workers[0],8,24,100); add(m->workers[0],24,72,300); fold(*m,1);
    require(m->reference==512,"reference is sample-weighted median not minimum");
    auto edge=std::make_unique<ReorderLearn>(1); edge->register_command(get); edge->register_command(range);
    add(edge->workers[0],8,64,100);
    add(edge->workers[0],16,30,100); add(edge->workers[0],16,2,65536); fold(*edge,1);
    require(edge->rank(16,2)==0,"exact sixteenth is short");
    add(edge->workers[0],16,4,65536); fold(*edge,2);
    require(edge->rank(16,2)==0,"middle band retains short");
    add(edge->workers[0],16,8,65536); fold(*edge,3);
    require(edge->rank(16,0)==2,"tail over quarter changes rank");
    auto& hist=edge->history[16]; const auto before=hist.samples;
    fold(*edge,8); require(hist.samples < before,"history decays on eight second beat");
    require(!l->debug(false).empty(),"stats readout");
}
void floor_tests() {
    auto get=spec("GET",1,0), range=spec("LRANGE",2,2);
    auto l=std::make_unique<ReorderLearn>(1);
    l->register_command(get); l->register_command(range);
    require(l->rank(16,2)==2,"unlearned static Long stays Long");
    add(l->workers[0],8,64,100); add(l->workers[0],16,24,2000); fold(*l,1);
    require(l->rank(16,2)==0,"2 us above eight times reference is short");
    require(l->threshold==8192,"8000 ns floor rounds up to 8192 ns");
    require(l->debug(false).find(" T 8192 ")!=std::string::npos,"stats expose rounded floor");
    add(l->workers[0],16,24,12000); fold(*l,2);
    require(l->rank(16,0)==2,"12 us command is Long");
    // A high reference still disables opinions when T reaches the top bucket.
    auto top=std::make_unique<ReorderLearn>(1);
    top->register_command(get); top->register_command(range);
    add(top->workers[0],8,24,32768); add(top->workers[0],16,24,12000); fold(*top,1);
    require(top->threshold==524288 && top->table[16]==0 && top->rank(16,2)==2,
            "top bucket threshold returns to static rank");
}
void sampler_tests() {
    LearnWorker w; w.countdown=100;
    for(unsigned i=0;i<100;++i) {
        LearnTicket t{&w,8}; learn_invoke(t,[]{return true;},[]{std::abort(); return uint64_t(0);});
    }
    require(w.touches==0 && !w.pending_size,"unsampled tasks touch no cells");
    unsigned clocks=0; LearnTicket t{&w,8};
    learn_invoke(t,[]{return true;},[&]{return uint64_t(++clocks);});
    require(clocks==2 && w.touches==1,"selected task alone touches a cell");
    for(unsigned c=0;c<kLearnTouched+1;++c) w.observe(c,100);
    w.publish(1);
    require(w.mailbox_size==kLearnTouched && w.pending_size==1 && w.overflows==1,
            "touched overflow retains remaining cells");
    auto l=std::make_unique<ReorderLearn>(1);
    for(unsigned c=0;c<kLearnTouched+1;++c) l->workers[0].observe(c,100);
    fold(*l,1); fold(*l,2);
    require(l->history[kLearnTouched].samples==1 && !l->workers[0].pending_size,
            "overflow cell delivered next beat");
    auto cmd=spec("LRANGE",1,2); l->register_command(cmd);
    for(unsigned c=8;c<16;++c) add(l->workers[0],c,24,100);
    fold(*l,3);
    require(l->rank_by_command[1]==1,"agreeing shapes use short command byte");
    add(l->workers[0],15,24,8192); fold(*l,4);
    require(l->rank_by_command[1]==3,"disagreeing shapes use shape lookup");
    Op op; op.spec=&cmd;
    for(auto arg : {"LRANGE","key","0","-1"}) op.push_arg(Slice(arg));
    require(l->parser_rank(op)==2,"different shape selects long cell");
    op.replace_arg(3,Slice("0")); require(l->parser_rank(op)==0,"different shape selects short cell");
}
// Same production sample path, fixed stream and fake clock, then the actual
// production scheduler. The no-fold build is the publication deletion control.
void stream() {
    auto get = spec("GET", 1, 0); auto slow = spec("MGET", 2, 1);
    auto learn = std::make_unique<ReorderLearn>(1); learn->register_command(get); learn->register_command(slow);
    auto a = std::make_unique<Client>(-1); auto b = std::make_unique<Client>(-1);
    const Task point = publish(*a, get), costly = publish(*b, slow);
    uint64_t clock = 1; unsigned clocks = 0;
    for (unsigned beat = 1; beat <= 4; ++beat) {
        for (unsigned round = 0; round < 16384; ++round) {
            const auto& t = round & 1 ? costly : point;
            auto& w = learn->workers[0];
            const LearnTicket ticket{&w, learn->cell(t.client->rob().at(t.op_id))};
            const auto execute = [&] { clock += round & 1 ? 16384 : 128; return true; };
            const auto fake_clock = [&] { ++clocks; return clock; };
            // Alternating executions must not alias the sampling phase.
            learn_invoke(ticket, execute, fake_clock);
        }
        fold(*learn, beat);
    }
    Task tasks[]{costly, point};
    for (auto& t : tasks) learn_stamp(t, learn.get());
    require(learned_length(tasks[0], 0) == 2 && learned_length(tasks[1], 2) == 0,
            "learned slow shape picked after short");
    require(clocks > 0, "learning stream takes samples");
}
}
int main(int argc, char** argv) {
    if (argc==2) {
        learn_test_control=std::strtoul(argv[1],nullptr,10);
        if (learn_test_control==1) histogram_tests(); else if (learn_test_control==3) floor_tests(); else sampler_tests();
        return 2;
    }
    shapes(); encoding(); stream(); static_stamp(); floor_tests(); histogram_tests(); sampler_tests();
    std::puts("PASS reorderlearn: histogram thresholds/hysteresis/reference/decay/outlier, countdown, parser byte, overflow, stream");
}
