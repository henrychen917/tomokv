// O.M02. Run the grouped service walk during the gap between waves. Leave
// nsub at zero until the second sample finishes, with the owner rebuilding
// the table concurrently with the first. Both samples must retain the owner.
#include "src/cmd/xshard.cc"
#include <barrier>
#include <cassert>
#include <thread>
using namespace tomo;

int main() {
    wblat::Thread io;
    wblat::Binding here(&io);
    io.scatter_queued = xshard_wb_queued;
    io.busy[0] = 2;
    for (auto kind : {Kind::Smove, Kind::Lmove, Kind::Rpoplpush, Kind::Sort, Kind::Rename,
                      Kind::RandomKey, Kind::Mget}) {
        const bool rebuild = kind != Kind::Mget;
        Client c(-1);
        ScatterState state;
        state.kind = kind;
        ShardGroup replacement;
        {
            wblat::GroupScope group(c, true);
            for (unsigned i = 0; i < 2; ++i) {
                auto* op = c.rob().acquire<false>();
                assert(op);
                wblat::prepare(*op);
                op->wb_class = wblat::Read;
                if (i) {
                    op->attach_scatter_state(&state);
                    op->wb_route_shard = wblat::kScatter;
                    op->wb_owners_lo = 2;
                }
                c.rob().publish();
                op->state.store(i ? OpState::Issued : OpState::Done);
            }
        }
        auto sample = [&] {
            const bool busy = wblat::decide(c,0) == wblat::Decision::OwnerBusy;
            assert(wblat::send_end == unsigned(rebuild) && busy == rebuild);
        };
        if (!rebuild) sample();  // immutable, one completed wave
        else {
            state.nsub = 1;
            std::barrier phase(2);
            std::thread owner([&] {
                phase.arrive_and_wait();
                state.nsub = 0;
                state.groups = &replacement;
                replacement.shard = 0;
                phase.arrive_and_wait();
            });
            phase.arrive_and_wait();
            sample();
            phase.arrive_and_wait();
            assert(!state.nsub && state.groups == &replacement);
            sample();
            owner.join();
        }
        c.rob().at(1).detach_scatter_state();
        c.rob().at(1).state.store(OpState::Done);
        assert(wblat::decide(c,0) == wblat::Decision::Complete && wblat::send_end == 2);
    }
    puts("PASS grouped busy owner during and after 6 wave rebuilds, 1 one-wave control");
}
