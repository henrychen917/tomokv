// Serverless SCAN routing and split-drain progress. No sockets or worker loops.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <sched.h>
#include "src/core/io_loop.h"
#include "src/core/scan_spread.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "FAIL scanspread split: %s\n", message);
            std::_Exit(1);
        }
    }
    static Slice slice(const std::string& text) {
        return {text.data(), static_cast<uint32_t>(text.size())};
    }

    struct Fixture {
        Server server;
        std::unique_ptr<ExLoop[]> loops = std::make_unique<ExLoop[]>(8);
        IoLoop io;
        Fixture() {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity unavailable");
            std::string domain;
            unsigned count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; ++cpu) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            require(count == 8, "eight allowed CPUs required (no skip)");
            require(server.topo_.declare(domain.c_str()), "topology");
            require(server.placement_.build_even(server.topo_, 6, 2), "split placement");
            require(server.placement_.reserve_runtime_roles(8), "runtime roles");
            Config config;
            config.wb_policy = 1;  // State-only fixture: no kernel ring for policy-2 wakes.
            config.atomic = 1;
            config.enable_debug_command = DebugCommandMode::Yes;
            config.shards = 16;
            config.slowlog_log_slower_than = -1;
            config.thread_mode = ThreadMode::Split;
            config.flip_auto = config.key_lb = config.client_lb = 0;
            config.save.clear();
            require(server.init(config), "in-memory server");
            for (auto tid : server.placement().ex_threads()) {
                ThreadCtx& thread = server.thread(tid);
                require(thread.init_task_inbox_local(server.placement().ifid_threads(),
                                                    server.placement().ex_threads()), "task lanes");
                auto& loop = loops[tid];
                loop.srv_ = &server; loop.self_ = &thread;
                loop.cached_now_ms_ = 1000;
                loop.refresh_live_config();
            }
            io.srv_ = &server;
        }
        std::string key(int32_t shard) {
            for (uint32_t i = 0; i < 100000; i++) {
                std::string name = "core-regression-" + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard)
                    return name;
            }
            require(false, "could not synthesize shard key");
            return {};
        }
    };

    inline static Server* executing_server = nullptr;
    inline static uint32_t executing_owner = 0;
    inline static unsigned executed_scans = 0;
    inline static CmdHandler scan_handler = nullptr;
    static void checked_scan(Shard& shard, Op& op) {
        require(shard.id() == int32_t(ScanCursor::decode(op.hash).shard), "handler cursor shard");
        require(executing_server->worker_of_shard(shard.id()) == executing_owner, "handler runs on cursor owner");
        ++executed_scans;
        scan_handler(shard, op);
    }
    static void scan_split(bool unmasked) {
        executed_scans = 0;
        Fixture f;
        command_bind_server(&f.server);

        executing_server = &f.server;
        CommandSpec scan_spec = *command_lookup(Slice("SCAN"));
        scan_handler = scan_spec.handler; scan_spec.handler = checked_scan;
        struct Walker { Client c{-1}; uint64_t cursor = 0; unsigned laps = 0; };
        std::vector<std::unique_ptr<Walker>> walks;
        for (unsigned i = 0; i < 64; ++i) {
            auto w = std::make_unique<Walker>();
            w->c.set_id(i+1); w->c.set_ifid_thread(i%6);
            w->c.set_wb_slot(f.server.thread(i%6).assign_wb_slot(&w->c));
            walks.push_back(std::move(w));
        }
        for (unsigned sh = 0; sh < 16; ++sh) {
            auto key = f.key(sh);
            auto& store = f.server.shard(sh).store();
            require(store.insert(FlatStore::hash_key(slice(key)), store.make_set_string(slice(key), Slice("v"))) == FlatStore::InsertResult::Inserted, "seed");
        }
        unsigned scans = 0, gets = 0;
        std::vector<std::unique_ptr<Client>> points;
        std::vector<std::string> keys;
        // Keep the original load at cap 32; larger caps must still leave a real
        // suffix. Each producer receives at least two caps, below inbox capacity
        // for all study arms (32/64/128/256), with room for its SCAN tasks.
        const unsigned point_count = std::max(768u, 12 * kSplitDrainCap);
        for (unsigned i = 0; i < point_count; ++i) {
            keys.push_back(f.key(i%16));
            auto c = std::make_unique<Client>(-1); c->set_ifid_thread(i%6);
            c->set_wb_slot(f.server.thread(i%6).assign_wb_slot(c.get()));
            points.push_back(std::move(c));
        }
        auto post = [&](Client& c, const std::string& request, bool scan) {
            require(c.rob().quiesced(), "previous reply retired");
            c.reset_rbuf_at_quiescence();
            size_t available = 0;
            char* buf = c.read_space(request.size(), available, true);
            require(buf && available >= request.size(), "request space");
            std::memcpy(buf, request.data(), request.size()); c.commit_read(request.size());
            auto& io = f.io; io.self_ = &f.server.thread(c.ifid_thread());
            command_set_local_context(&c, io.self_);
            const uint64_t id = c.rob().dispatch_id();
            io.parse_and_dispatch<false>(&c);
            require(c.rob().dispatch_id() == id+1, "parser published command");
            auto& op = c.rob().at(id);
            op.direct = nullptr; op.direct_cap = 0; // Inspect RESP without socket writeback.
            if (scan) {
                op.spec = &scan_spec;
                require(op.shard == int32_t(ScanCursor::decode(op.hash).shard), "decoded route");
                require(!f.loops[f.server.worker_of_shard(op.shard)].forward_stale_task(Task{&c,id,-1,nullptr}), "zero forwards");
            }
        };
        for (unsigned turn = 0; turn < 64; ++turn) {
            for (auto& w : walks) if (w->laps < 2)
                post(w->c, "SCAN " + std::to_string(w->cursor) + " COUNT 1000\r\n", true);
            for (unsigned i = 0; i < points.size(); ++i)
                post(*points[i], "GET " + keys[i] + "\r\n", false);
            for (auto owner : f.server.placement().ex_threads()) {
                command_set_local_context(nullptr, &f.server.thread(owner));
                executing_owner = owner;
                const auto n = f.loops[owner].drain_tasks(unmasked);
                require(n <= 6 * kSplitDrainCap, "split drain returns to wake submission within one cap per producer");
                require(f.loops[owner].stale_tasks_.empty(), "no forwarded tasks");
            }
            unsigned pending = 0;
            for (auto& c : points)
                pending += c->rob().at(c->rob().flush_id()).state.load() != OpState::Done;
            require(pending != 0, "busy producer suffix retained for the next pass");
            // No producer posts or sends a new notify here. Masked drains must
            // find the suffix using the capped helper's restored bit alone.
            for (unsigned pass = 0; pass < 8; ++pass)
                for (auto owner : f.server.placement().ex_threads()) {
                    executing_owner = owner;
                    f.loops[owner].drain_tasks(unmasked);
                }
            for (auto& c : points) require(c->rob().drain([&](Op& op) {
                require(std::string(op.reply.data(),op.reply.size()) == "$1\r\nv\r\n", "GET value");
                ++gets; }) == 1, "bounded GET completion");
            for (auto& w : walks) if (w->laps < 2) {
                require(w->c.rob().drain([&](Op& op) {
                    std::string reply(op.reply.data(), op.reply.size());
                    require(reply.starts_with("*2\r\n$"), "successful SCAN");
                    auto p = reply.find("\r\n", 4);
                    w->cursor = std::stoull(reply.substr(p+2));
                    if (!w->cursor) ++w->laps;
                    ++scans;
                }) == 1, "bounded SCAN completion");
                // Direct ROB retirement skips the IO loop's quiescence backstop.
                // Release the completed SCAN's broad barrier before its next cursor.
                require(w->c.rob().quiesced() && w->c.barrier_held_by(BarrierOwner::Broad),
                        "SCAN retired with its parse barrier armed");
                w->c.barrier_release_quiesced();
            }
            bool done = true; for (auto& w : walks) done &= w->laps == 2;
            if (done) break;
        }
        for (auto& w : walks) require(w->laps == 2, "all walks finish");
        require(executed_scans == scans, "every SCAN executed exactly once");
        uint64_t drains = 0;
        for (auto owner : f.server.placement().ex_threads())
            drains += f.server.scan_spread_stats(owner).split_drains.load();
        require(drains > 0, "bounded drain firing evidence");
        Op debug;
        for (const auto arg : {Slice("DEBUG"), Slice("SCAN-SPREAD-DRAINS")}) require(debug.push_arg(arg), "debug argv");
        // DEBUG must be enabled explicitly in the fixture.
        debug.spec = command_lookup(debug.arg(0));
        debug.spec->handler(f.server.shard(0), debug);
        require(std::string(debug.reply.data(), debug.reply.size()) == ":" + std::to_string(drains) + "\r\n", "debug drain total");
        command_set_local_context(nullptr,nullptr); command_bind_server(nullptr);
        std::printf("PASS split unmasked=%u scans=%u gets=%u zero forwards\n", unmasked, scans, gets);
    }
};
}
#ifndef TOMO_SCANSPREAD_FIXTURE_ONLY
int main() {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "registry");
    for (bool unmasked : {false, true}) tomo::CoreConcurrencyTest::scan_split(unmasked);
}

#endif
