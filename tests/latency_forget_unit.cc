// Serverless teardown regression: instrument the actual latency-tracking implementation.
#ifndef PERF15_LATENCY_SOURCE
#define PERF15_LATENCY_SOURCE "src/cmd/latency_tracking.cc"
#endif
#include PERF15_LATENCY_SOURCE
#include <cstdio>
#include <cstdlib>

namespace tomo {
struct CoreConcurrencyTest {
    static unsigned chunks(Client& client) {
        unsigned n = 0;
        for (auto* chunk : client.rob().chunks_) n += chunk != nullptr;
        return n;
    }
    static void before_wrap(Client& client) {
        if (chunks(client) != 8 || !client.rob().quiesced()) std::abort();
        client.rob().dispatch_.store(UINT64_MAX, std::memory_order_relaxed);
        client.rob().flush_.store(UINT64_MAX, std::memory_order_relaxed);
    }
};
}

int main() {
    using namespace tomo;
    auto* server = new Server;
    command_bind_server(server);
    server->set_latency_tracking(true);
    auto need = [](bool ok) { if (!ok) std::abort(); };
    auto& local = store(0);
    for (unsigned published : {0u, 1u, 7u, 8u, 9u, 32u, 63u, 64u, 65u, 129u, 1000u, 1001u, 1002u}) {
        Client client(-1), other(-1);
        Op* other_op = other.rob().acquire<false>();
        other.rob().publish();
        local.pending[other_op] = 71;
        local.script_children[other_op] = {{2, 19}};
        const unsigned count = published < 1000 ? published : published == 1002 ? 64 : 0;
        for (unsigned i = 0; i < count; ++i) {
            Op* op = client.rob().acquire<false>();
            need(op != nullptr);
            client.rob().publish();
            local.pending[op] = i + 1;
            local.script_children[op] = {{1, i + 1}};
            op->state.store(OpState::Done, std::memory_order_release);
            need(client.rob().drain([](Op&) {}) == 1);
        }
        if (published >= 1000) {
            if (published == 1002) CoreConcurrencyTest::before_wrap(client);
            Op* op = client.rob().acquire<false>();
            need(op != nullptr);
            if (published == 1001) { client.rob().publish(); client.rob().unpublish(); }
            if (published == 1002) {
                client.rob().publish();
                op->state.store(OpState::Done, std::memory_order_release);
                need(client.rob().drain([](Op&) {}) == 1);
            }
            local.pending[op] = 23;
            local.script_children[op] = {{3, 29}};
            need(client.rob().dispatch_id() == 0);
        }
        need(client.rob().quiesced());
        need(local.pending.size() == 1 + (published >= 1000 ? (published == 1002 ? 64u : 1u)
                                                                          : std::min(count, kRobWindow)));
        const auto chunks = CoreConcurrencyTest::chunks(client);
        latency_tracking_forget_client(client);
        need(CoreConcurrencyTest::chunks(client) == chunks);
        need(local.pending.size() == 1 && local.pending.at(other_op) == 71);
        need(local.script_children.size() == 1 && local.script_children.at(other_op)[0].second == 19);
        latency_tracking_forget_client(client); // idempotent
        latency_tracking_forget_client(other);
        need(local.pending.empty() && local.script_children.empty());
        std::printf("PASS teardown case=%u, other client preserved, no chunks allocated\n", published);
    }
    // No enabled store may be needed for the disabled path.
    server->set_latency_tracking(false);
    Client empty(-1);
    latency_tracking_forget_client(empty);
    command_bind_server(nullptr);
    delete server;
    std::puts("PASS latency teardown, sparse ROB and wrapped window");
}
