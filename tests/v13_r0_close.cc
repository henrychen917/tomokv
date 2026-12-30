// State only. Exercise the release object's close retry without initializing
// a worker, issuer, socket, listener, server, or persistence subsystem.
#include "src/core/io_loop.h"
#include <cstdio>
#include <cstdlib>

namespace tomo {
namespace {
void check(bool ok, const char* failure) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", failure);
        std::exit(1);
    }
}
}  // namespace

struct CoreConcurrencyTest {
    static void check_close(unsigned depth) {
        auto server = std::make_unique<Server>();
        auto loop = std::make_unique<IoLoop>();
        ThreadCtx self;
        Client client(-1);
        check(server->thread_mode() == ThreadMode::Fused && !server->nthreads(), "unexpected mode");
        self.init(0, Role::Ifid, 8, 0);
        loop->srv_ = server.get();
        loop->self_ = &self;
        Client& c = client;
        auto& rob = c.rob();
        for (unsigned i = 0; i < depth; ++i) {
            Op* op = rob.acquire<true>();
            check(op != nullptr, "missing slot");
            op->spec = command_lookup_registry(Slice("GET"));
            check(op->spec && !(op->spec->flags & CmdFlags::ScriptRoute), "not an ordinary GET");
            rob.publish();
        }
        c.mark_closing();
        check(rob.flush_id() == 0 && rob.dispatch_id() == depth, "unarmed close");
        const bool ready = loop->closing_client_ready(&c);
        check(ready == (depth == 0), "premature or stalled close");
        check(rob.flush_id() == 0 && rob.dispatch_id() == depth, "close changed the ROB");
        for (unsigned i = 0; i < depth; ++i)
            rob.at(i).state.store(OpState::Done, std::memory_order_release);
        check(rob.drain([](Op&) {}) == depth, "did not retire all slots");
        check(loop->closing_client_ready(&c), "still closing after retirement");
        loop->self_ = nullptr;
        loop->srv_ = nullptr;
        std::printf("PASS depth=%u ready=%u drained=%u ready_after=1\n", depth, ready, depth);
    }
};
}  // namespace tomo

int main() {
    if (!tomo::command_registry_init(false, true, false)) return 1;
    for (unsigned depth : {0u, 1u, 3u, unsigned(tomo::kRobWindow)})
        tomo::CoreConcurrencyTest::check_close(depth);
}
