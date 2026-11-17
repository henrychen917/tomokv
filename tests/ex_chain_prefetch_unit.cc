#include <cstdint>
#include <cstdlib>
#include <vector>
#include <utility>
static std::vector<std::pair<uint32_t, uint32_t>> chain_events;
template <class Batch> void chain_witness(const Batch* batch, uint32_t n,
                                          uint32_t level, uint32_t index) {
    for (uint32_t i = 0; i < n; ++i)
        if (batch[i].client && !batch[i].scatter &&
            static_cast<uint8_t>(batch[i].client->rob().at(batch[i].op_id).state.load()) != 1)
            std::abort();
    chain_events.emplace_back(level, index);
}
#define TOMO_EX_CHAIN_PREFETCH_WITNESS(level, index) chain_witness(batch, n, level, index)
#define TOMO_EX_CHAIN_TEST
#include "owner_prefetch_unit.cc"

void tomo::CoreConcurrencyTest::chain_checks() {
    using T = tomo::CoreConcurrencyTest;
    T::require(tomo::command_registry_init(false), "registry");
    for (auto mode : {tomo::ThreadMode::Split, tomo::ThreadMode::Fused}) {
        T::Fixture f(mode, false);
        {
            constexpr uint32_t minimum = 4, mask = 8;

            f.loop.refresh_live_config();
            for (uint32_t n : {3u, 4u, 8u}) {
                chain_events.clear();
                const auto before = f.server.ex_chain_total(false);
                T::ordered(f, n);
                std::vector<std::pair<uint32_t, uint32_t>> expected;
                if (mode == tomo::ThreadMode::Split && mask && n >= minimum)
                    for (uint32_t level = 1; level <= 3; ++level)
                        if (mask & (1u << level))
                            for (uint32_t i = 0; i < n; ++i) expected.emplace_back(level, i);
                T::require(chain_events == expected, "complete level sweeps before ordered execution");
                T::require(f.server.ex_chain_total(false) == before + !expected.empty(), "batch counter");
            }
        }

        f.loop.refresh_live_config();
        tomo::Client c(-1);
        f.client(c, 9);
        const auto key = f.key();
        tomo::Task batch[4];
        for (auto& task : batch) task = f.prepare(c, {tomo::Slice("GET"), T::slice(key)});
        batch[1].scatter = reinterpret_cast<tomo::ScatterState*>(uintptr_t{1});
        chain_events.clear();
        const auto before = f.server.ex_chain_total(true);
        if (mode == tomo::ThreadMode::Split) f.loop.prefetch_chain_batch(batch, 4);
        const bool split = mode == tomo::ThreadMode::Split;
        T::require(chain_events.size() == (split ? 3u : 0u), "scatter excluded at every level");
        for (auto [level, index] : chain_events) {
            T::require(index != 1, "no scatter hint");
            T::require(c.rob().at(batch[index].op_id).state.load() == tomo::OpState::Issued,
                       "sweep does not execute tasks");
        }
        T::require(f.server.ex_chain_total(true) == before + (split ? 3 : 0), "task counter");
        // Only the final sweep can classify Op metadata; it must not touch a foreign table.
        c.rob().at(batch[2].op_id).spec = tomo::command_lookup(tomo::Slice("SCAN"));
        T::require(c.rob().at(batch[2].op_id).spec->flags & tomo::CmdFlags::CursorShard,
                   "real special command");
        for (uint32_t shard = 0; shard < f.server.nshards(); ++shard)
            if (f.server.worker_of_shard(shard) != f.owner) {
                batch[3].shard = shard;
                break;
            }

        f.loop.refresh_live_config();
        chain_events.clear();
        if (mode == tomo::ThreadMode::Split) f.loop.prefetch_chain_batch(batch, 4);
        T::require(chain_events.size() == (split ? 1u : 0u),
                   "key and table hints exclude special commands and stale owners");
        if (split) T::require(chain_events[0] == std::make_pair(3u, 0u), "only owned point key");
    }
    std::puts("PASS ex chain prefetch");
}

int main() { tomo::CoreConcurrencyTest::chain_checks(); }
