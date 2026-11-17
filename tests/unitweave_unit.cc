// Deterministic owner sweeps: real preparation, no worker, socket or server loop.
#include <cstdint>
static uint64_t unitrule_clock_reads;
#define TOMO_EX_WEAVE_CLOCK_WITNESS() (++unitrule_clock_reads)
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#define TOMO_EX_CHAIN_TEST
#include "owner_prefetch_unit.cc"

void tomo::CoreConcurrencyTest::chain_checks() {
    require(command_registry_init(false), "unitweave registry");
    for (auto mode : {ThreadMode::Fused, ThreadMode::Split})
    for (bool atomic : {false, true}) {
        Fixture f(mode, false);
        f.server.set_atomic_enabled(atomic);

        Client clients[4] = {Client(-1), Client(-1), Client(-1), Client(-1)};
        for (unsigned i = 0; i < 4; ++i) f.client(clients[i], 100 + i);
        const auto a = f.key(), b = f.key();
        const auto other_sid = f.server.thread(f.owner).shards().back()->id();
        std::string other;
        for (unsigned k = 0; other.empty() && k < 10000; ++k) {
            auto key = "unitweave-other-" + std::to_string(k);
            if (f.server.router().shard_of(FlatStore::hash_key(slice(key))) == other_sid) other = key;
        }
        require(!other.empty(), "second owner shard key");
        for (const auto& key : {a, b, other}) {
            auto& sh = f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(key))));
            auto& store = sh.store();
            require(store.insert(FlatStore::hash_key(slice(key)), store.make_set_string(slice(key), Slice("value"))) ==
                    FlatStore::InsertResult::Inserted, "seed sweep targets");
            sh.publish_size();
        }
        command_bind_server(&f.server);
        std::string error;
        Config acl_config;
        require(acl_initialize(f.server, acl_config, error), "unit ACL");
        MultiExecState* execs[2] = {};
        ScatterState* scripts[2] = {};
        ScatterArenaPool pool;
        Task tasks[7];
        for (unsigned i = 0; i < 2; ++i) {
            auto issue = [&](std::initializer_list<Slice> args) {
                Op op;
                for (auto arg : args) require(op.push_arg(arg), "EXEC argv");
                op.spec = command_lookup(op.arg(0));
                return multi_handle_io(f.server, clients[i], op, 0, execs[i]);
            };
            require(issue({Slice("MULTI")}) == MultiIoAction::LocalDone, "MULTI prepare");
            require(issue({Slice("GET"), slice(a)}) == MultiIoAction::LocalDone, "GET queued");
            require(issue({Slice("SET"), slice(b), Slice("replacement")}) == MultiIoAction::LocalDone, "SET queued");
            require(issue({Slice("EXEC")}) == MultiIoAction::Dispatch && execs[i], "EXEC prepare");
            auto carrier = f.prepare(clients[i], {Slice("EXEC"), slice(a)});
            tasks[i] = multi_make_task(&clients[i], carrier.op_id, f.sid(), execs[i]);
            auto& c = clients[i + 2];
            Op* carrier_op = c.rob().acquire<false>();
            require(carrier_op, "script ROB carrier");
            Op& op = *carrier_op;
            for (auto arg : {Slice("EVAL"), Slice("redis.call('SET',KEYS[2],'v'); return redis.call('GET',KEYS[1])"),
                             Slice("2"), slice(a), slice(other)})
                require(op.push_arg(arg), "script argv");
            op.spec = command_lookup(op.arg(0));
            Task script{&c, c.rob().dispatch_id(), f.sid(), nullptr};
            ScatterDispatch dispatch;
            const auto prepared = xshard_prepare(f.server, op, pool, 0, c.id(), dispatch, false, &c);
            if (prepared != ScatterPrepare::Ready)
                std::fprintf(stderr, "script prepare result=%u reply=%.*s\n", unsigned(prepared),
                             int(op.reply.size()), op.reply.data());
            require(prepared == ScatterPrepare::Ready, "script prepare");
            op.state.store(OpState::Issued);
            c.rob().publish();
            scripts[i] = dispatch.state;
            require(scripts[i]->script_phase == ScriptPhase::Place, "claim-first PLACE");
            tasks[2 + i * 2] = {&c, script.op_id, f.sid(), scripts[i]};
            tasks[3 + i * 2] = {&c, script.op_id, other_sid, scripts[i]};
        }
        tasks[6] = f.prepare(clients[0], {Slice("GET"), slice(a)});
        WeaveKey keys[32];
        // Populate each owned shard to the product floor; no study controls.
        auto fill = [&](unsigned size) {
            for (auto* sh : f.server.thread(f.owner).shards()) {
                auto& store = sh->store();
                for (unsigned k = 0; store.size() < size; ++k) {
                    auto key = "unit-floor-" + std::to_string(sh->id()) + "-" + std::to_string(k);
                    require(store.insert(FlatStore::hash_key(slice(key)), store.make_set_string(slice(key), Slice("v"))) ==
                            FlatStore::InsertResult::Inserted, "floor seed");
                }
                sh->publish_size();
            }
        };
        fill(1024);
        f.server.ex_weave_stats(f.owner).gate.mode = true;
        require(f.loop.weave_eligible(tasks, 7) == 9, "raw eligibility counts unit keys");
        const auto unit_before = f.server.ex_weave_total(11);
        const auto task_before = f.server.ex_weave_total(10), keys_before = f.server.ex_weave_total(9);
        f.loop.prefetch_weave_batch(tasks, 7);
        require(f.server.ex_weave_total(11) == unit_before + 8, "unit key counter");
        require(f.server.ex_weave_total(10) == task_before + 6, "unit task counter");
        require(f.server.ex_weave_total(9) == keys_before + 9, "mixed batch includes ordinary key");
        auto& learned = f.server.ex_weave_stats(f.owner).gate;
        ExWeaveGate ordinary;
        learned = {};
        for (unsigned i = 0; i < 512; ++i) {
            // Both streams see identical synthetic ordinary execution costs.
            auto ordinary_batch = [](ExWeaveGate& gate) {
                if (!gate.sample()) return;
                bool probe;
                bool on = gate.choose(probe);
                gate.observe_batch(on, probe, on ? 700 : 1000, 1);
            };
            ordinary_batch(ordinary);
            ordinary_batch(learned);
            if (!f.loop.weave_rule_batch(tasks, 6)) ordinary_batch(learned);
        }
        require(learned.mode == ordinary.mode && learned.samples == ordinary.samples &&
                learned.batches == ordinary.batches && learned.probes == ordinary.probes &&
                learned.cost[0] == ordinary.cost[0] && learned.cost[1] == ordinary.cost[1] &&
                learned.evidence == ordinary.evidence && learned.switches[1] == ordinary.switches[1],
                "unit interleaving preserves ordinary gate decisions");
        learned = {};
        // Gate OFF: mixed batch sweeps only units, without touching gate state.
        for (unsigned size : {1023u, 1024u}) {
            for (auto* sh : f.server.thread(f.owner).shards()) sh->store().clear();
            fill(size);
            const auto before_keys = f.server.ex_weave_total(11);
            const auto before_tasks = f.server.ex_weave_total(10);
            const auto all_keys = f.server.ex_weave_total(9);
            require(f.loop.weave_rule_batch(tasks, 7), "unit batch excluded from gate");
            const unsigned expected = size == 1024 ? 8 : 0;
            require(f.server.ex_weave_total(11) == before_keys + expected, "OFF rule hints unit keys above floor only");
            require(f.server.ex_weave_total(10) == before_tasks + (expected ? 6 : 0), "OFF rule unit tasks");
            require(f.server.ex_weave_total(9) == all_keys + expected, "OFF mixed batch leaves ordinary keys alone");
        }
        for (auto* script : scripts) script->script_phase = ScriptPhase::Apply;
        const auto apply_before = f.server.ex_weave_total(11);
        f.loop.prefetch_weave_batch(tasks, 7);
        require(f.server.ex_weave_total(11) == apply_before + 4, "claim-first APPLY is not swept");
        for (auto* script : scripts) script->script_phase = ScriptPhase::Place;
        require(xshard_weave_keys(tasks[0], clients[0].rob().at(tasks[0].op_id), f.sid(), keys, 32) == 2,
                "EXEC claims enumerate exact shard");
        for (unsigned i = 0; i < 2; ++i) require(keys[i].unit && !keys[i].write, "MVCC old data is read-only");
        // Owner-local continuation fields gate off all later visits.
        execs[0]->watch_shard_done[execs[0]->slot(f.sid())] = 1;
        require(!multi_weave_keys(tasks[0], f.sid(), keys, 32), "EXEC continuation not repeated");
        execs[0]->watch_shard_done[execs[0]->slot(f.sid())] = 0;
        // A wound leaves the old attempt pinned. Rebuild uses a fresh state with
        // independently owned metadata; discard old storage before sweeping again.
        execs[0]->decision.phase.store(TxnPhase::Wounded);
        execs[0]->decision.aborted.store(true);
        require(!multi_weave_keys(tasks[0], f.sid(), keys, 32), "wounded attempt hints no keys");
        auto* replacement = multi_rebuild_attempt(*execs[0]);
        require(replacement && replacement->attempt == 1, "production attempt rebuild");
        execs[0]->recycling.reset(); // really free old storage for the ASan witness
        destroy_multi_state(execs[0]); execs[0] = replacement;
        tasks[0] = multi_make_task(&clients[0], tasks[0].op_id, f.sid(), replacement);
        require(multi_weave_keys(tasks[0], f.sid(), keys, 32) == 2, "fresh attempt has live keys");
        f.loop.prefetch_weave_batch(tasks, 7);
        for (auto phase : {ScriptPhase::Pin, ScriptPhase::Read, ScriptPhase::Run,
                           ScriptPhase::Validate, ScriptPhase::Apply, ScriptPhase::Unpin}) {
            scripts[0]->script_phase = phase;
            const bool hinted = phase == ScriptPhase::Pin || phase == ScriptPhase::Validate;
            const auto n = xshard_weave_keys(tasks[2], clients[2].rob().at(tasks[2].op_id), f.sid(), keys, 32);
            require(n == unsigned(hinted), "script visit selection");
            if (n) require(!keys[0].write && keys[0].unit && keys[0].key.key_eq(slice(a)), "script shard and read intent");
        }
        scripts[0]->script_claim_first = false;
        scripts[0]->script_phase = ScriptPhase::Apply;
        require(xshard_weave_keys(tasks[2], clients[2].rob().at(tasks[2].op_id), f.sid(), keys, 32) == 1,
                "legacy APPLY remains hinted");
        scripts[0]->script_claim_first = true;
        // Rebuilt metadata must select the fresh shard on surviving hint waves.
        reset_groups(*scripts[0]);
        scripts[0]->hop2[0] = 1;
        build_groups(*scripts[0], scripts[0]->hop2, 1);
        scripts[0]->script_phase = ScriptPhase::Validate;
        require(!xshard_weave_keys(tasks[2], clients[2].rob().at(tasks[2].op_id), f.sid(), keys, 32),
                "old group excluded after rebuild");
        require(xshard_weave_keys(tasks[3], clients[2].rob().at(tasks[3].op_id), other_sid, keys, 32) == 1 &&
                keys[0].key.key_eq(slice(other)), "new group selects fresh shard keys");
        f.loop.prefetch_weave_batch(tasks, 7);
        // Cleanup is the unpublished path: the test never posted or executed a unit.
        for (auto* state : scripts) xshard_abandon_unpublished(state, pool, 0);
        for (unsigned i = 0; i < 2; ++i) multi_dispatch_started(clients[i], execs[i]);
        f.server.ex_weave_stats(f.owner).gate = {};
        const auto before = f.server.ex_weave_total(11);
        Task executable[2] = {tasks[0], tasks[1]};
        const auto clocks = unitrule_clock_reads;
        f.loop.exec_batch(executable, 2);
        require(unitrule_clock_reads == clocks && !f.server.ex_weave_stats(f.owner).gate.samples &&
                !f.server.ex_weave_stats(f.owner).gate.batches, "real unit batch neither timed nor sampled");
        require(f.server.ex_weave_total(11) == before + 4, "real automatic OFF batch sweeps EXEC keys");
        for (auto* state : execs) require(state->finalized.load(), "EXEC batch commits");
        for (unsigned pass = 0; pass < 8; ++pass) f.loop.atomic_cleanup_cycle(256);
        for (auto* state : execs) {
            require(!state->record_refs.load() && !state->watch_refs.load(), "EXEC storage unpinned");
            destroy_multi_state(state);
        }
        for (auto& c : clients) {
            if (c.multi_session()) c.multi_session()->pending = nullptr;
            c.rob().drain([](Op&) {});
        }
        command_bind_server(nullptr);
        std::printf("PASS unitweave %s atomic=%d\n", mode == ThreadMode::Fused ? "1s" : "2s", atomic);
    }
}
int main() { tomo::CoreConcurrencyTest::chain_checks(); std::fflush(stdout); }
