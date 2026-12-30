// Reuse the parser fixture. Keep the MGET case separate so it runs unchanged
// against the original 2f29ce8ebd test driver on the integration base.
#define main descriptor_fixture_main
#include "v13_d_w2_unit.cc"
#undef main

int main() {
    using namespace tomo;
    require(command_registry_init(false), "command registry");
    for (bool reorder : {false, true}) {
        for (bool overlap : {false, true}) {
            auto f = std::make_unique<CoreConcurrencyTest>(true, reorder);
            const auto& keys = f->keys;
            const auto label = std::string(reorder ? "R7 " : "") +
                               (overlap ? "MGET last-key overlap" : "MGET disjoint");
            f->parse(f->wide("MSET", 32) +
                     frame({"MGET", keys[32], keys[overlap ? 31 : 33]}));
            require(f->r.in_flight() == 2 && f->r.at(0).state.load() != OpState::Done,
                    "live 32-key MSET followed by MGET");
            expect(f->r.pending_read_local(1) == !overlap &&
                   f->r.local_mget_fence_pending() == !overlap, label + " placement");
            const std::string expected = overlap ? "+OK\r\n*2\r\n$-1\r\n$5\r\nvalue\r\n" :
                                                   "+OK\r\n*2\r\n$-1\r\n$-1\r\n";
            expect(f->finish() == expected && !f->r.local_mget_fence_pending(),
                   label + " wire and fence release");
        }
    }
    return failures != 0;
}
