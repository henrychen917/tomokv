// No worker, listener or server loop. Use the real active set, parser, ordered
// capacity line and task lanes. A negative result never advances the schedule.
#include "src/core/io_loop.h"
#include <cassert>
#include <cstdio>
#include <deque>
#include <string>

namespace tomo {
namespace {
const std::string ping = "*1\r\n$4\r\nPING\r\n";
constexpr unsigned workers = 8;
constexpr unsigned q = workers * std::numeric_limits<uint32_t>::digits;
std::string test;
bool reordered;
void expect(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s %s\n", test.c_str(), why);
        std::exit(1);
    }
}
void append(Client& c, const std::string& bytes, unsigned n = 1) {
    size_t avail;
    auto* p = c.read_space(bytes.size() * n, avail, c.rob().quiesced());
    assert(p && avail >= n * bytes.size());
    for (unsigned i = 0; i < n; ++i) std::memcpy(p + i * bytes.size(), bytes.data(), bytes.size());
    c.commit_read(n * bytes.size());
}
}

struct CoreConcurrencyTest {
    Server srv;
    IoLoop io;
    std::deque<Client> clients;
    CoreConcurrencyTest() {
        cpu_set_t mask;
        assert(!sched_getaffinity(0, sizeof(mask), &mask));
        std::string domain, placement;
        unsigned n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < workers; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            if (n++) { domain += '+'; placement += ','; }
            domain += std::to_string(cpu);
            placement += "ifid@" + std::to_string(cpu);
        }
        assert(n == workers && srv.topo_.declare(domain.c_str()) &&
               srv.placement_.build_fused(srv.topo_, placement.c_str()));
        Config cfg;
        cfg.shards = test == "native" ? 1 : 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.key_lb = cfg.client_lb = cfg.read_local = cfg.atomic = 0;
        if (test != "native") cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        if (test == "zero" || test == "explicit")
            expect(cfg_process_find(Slice("pass-requests")) < 0, "no retired pass setting");
        g_ring_epoll_mode = test != "native";
        assert(srv.init(cfg));
        for (unsigned i = 0; i < workers; ++i)
            assert(srv.thread(i).init_task_inbox_local_fused(task_lane_slots(workers, cfg.shards)));
        command_bind_server(&srv);
        std::string error;
        assert(acl_initialize(srv, cfg, error));
        if (test == "native") return;
        assert(io.init(&srv, &srv.thread(0), nullptr, 0));
        expect(pass_requests_local && pass_requests_local->allowance == q,
               "epoll installs the base allowance before first visit");
    }
    ~CoreConcurrencyTest() {
        // These clients belong to the fixture. Drop the IO's borrowed
        // references before its ordinary post-join ownership sweep.
        if (!io.self_) { acl_shutdown(); return; }
        io.active_.v.clear();
        io.turns_.clear();
        io.pending_serve_.clear();
        for (auto& c : clients) {
            io.self_->release_wb_slot(c.wb_slot());
            io.scatter_pool_.plain_hold_discard(srv, c.rob().plain_hold(), 0);
        }
        pass_requests_local = nullptr;
        acl_shutdown();
    }
    Client& add(unsigned frames = 0) {
        auto& c = clients.emplace_back(-1);
        c.set_id(clients.size());
        c.set_ifid_thread(0);
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        c.set_recv_armed(true); // socket quiet, only buffered input is runnable
        if (frames) append(c, ping, frames);
        io.mark_active(&c);
        return c;
    }
    // What the retirement of replies does: the finished commands leave, and the worker is told.
    template <class Sink> uint32_t retire(Client& c, Sink&& sink) {
        const uint32_t n = c.rob().drain(sink);
        pass_answered(c, n);
        return n;
    }
    void walk() {
        if (reordered) io.r7_visit_active_rotating<true, true, true>();
        else io.visit_active_rotating<true, true, true>();
    }
    void retry() {
        io.capacity_wait_retry([&](Client* c) {
            if (reordered) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(c);
            else io.parse_entry<false, kGenthreadIfidBatchOps>(c);
        });
    }
    void native() {
        SignalDoorbell stop;
        assert(stop.init() && srv.nshards() == 1);
        unsigned failed;
        const char* issuer;
        assert(ring_reserve_boot(workers, failed, issuer));
        std::vector<FusedExLoop> owners(workers);
        std::vector<IoLoop> loops(workers);
        unsigned wakes = 0;
        for (unsigned i = workers; i--;) {
            auto& ex = owners[i];
            auto& net = loops[i];
            ex.ring().bind_entry_counters(i, true);
            net.ring().bind_entry_counters(i, false);
            assert(net.init(&srv, &srv.thread(i), nullptr, 0) && ex.init(&srv, &srv.thread(i)));
            assert(g_boot_rings.rings.size() == 2 * i);
            const int db = srv.databases().wake_fd(i);
            if (!kSingleDatabase) assert(db >= 0 && !eventfd_write(db, 1));
            for (auto* r : {&ex.ring(), &net.ring()}) {
                auto* raw = r->raw();
                std::printf("worker=%u actual=%u/%u\n", i, raw->sq.ring_entries, raw->cq.ring_entries);
                expect(raw->sq.ring_entries == std::bit_ceil(2 * q + workers), "real worker geometry");
                if (kSingleDatabase) continue;
                assert(r->submit_and_wait(1) >= 0);
                assert(r->for_each_cqe([&](io_uring_cqe* cqe) {
                    assert(ur_kind(cqe->user_data) == UrKind::DatabaseWake && (cqe->res & POLLIN));
                    ++wakes;
                }) == 1);
            }
        }
        assert(wakes == (kSingleDatabase ? 0 : 2 * workers));
        // Do not consume any completions until at least one spills. Then
        // require every distinct submission once, including the overflow.
        auto& ring = loops.front().ring();
        auto* raw = ring.raw();
        std::vector<bool> seen(raw->cq.ring_entries + 1);
        for (size_t i = 0; i < seen.size(); ++i) {
            auto* sqe = ring.sqe();
            assert(sqe);
            io_uring_prep_nop(sqe);
            sqe->user_data = i;
            if (!io_uring_sq_space_left(raw) || i + 1 == seen.size()) ring.submit_and_reap();
        }
        expect(*raw->sq.kflags & IORING_SQ_CQ_OVERFLOW, "real CQ overflow armed");
        for (unsigned pass = 0; pass < seen.size() && ring.buffered_completion_ready(); ++pass) {
            ring.for_each_cqe([&](io_uring_cqe* cqe) {
                const auto id = cqe->user_data;
                assert(!cqe->res && id < seen.size() && !seen[id]);
                seen[id] = true;
            });
        }
        expect(std::count(seen.begin(), seen.end(), true) == int(seen.size()), "all overflow ids");
        std::printf("db wakes=%u unique CQEs=%zu\n", wakes, seen.size());
    }
    void run() {
        if (test == "native") return native();
        auto& p = *pass_requests_local;
        if (test == "zero" || test == "explicit") {
            for (unsigned i = 0; i < 9; ++i) add(32);
            { PassRequestWindow w; walk(); }
            expect(p.used == q && !clients.back().rob().dispatch_id(), "automatic pass enforced");
            { PassRequestWindow w; walk(); }
            expect(clients.back().rob().dispatch_id() == 32, "unserved peer led next pass");
            return;
        }
        if (test == "boot") {
            PassRequestWindow w;
            p.used = q - 1;
            expect(!p.full(), "last posting credit available");
            ++p.used;
            expect(p.full(), "and no more than the allowance");
            PassRequestSuspend nested;
            expect(pass_requests_local->allowance == q, "nested pass keeps the allowance");
            return;
        }
        if (test == "first" || test == "quiet" || test == "peers") {
            if (test != "first") {
                { PassRequestWindow w; p.used = 513; }
                if (test == "quiet") for (unsigned i = 0; i < 33; ++i) { PassRequestWindow w; }
            }
            for (unsigned i = 0; i < 256; ++i) add(32);
            for (unsigned pass = 0; pass < 64; ++pass) {
                PassRequestWindow w;
                walk();
                std::printf("pass=%u used=%llu line=%zu\n", pass, (unsigned long long)p.used, io.turns_.size());
                expect(p.used == q, "eight whole visits");
                for (unsigned i = 0; i < clients.size(); ++i) {
                    auto& c = clients[i];
                    const bool due = i / 8 == pass % 32;
                    expect(c.rob().in_flight() == (due ? 32u : 0u), "first unserved peer");
                    if (due) {
                        retire(c, [](Op& op) { assert(op.state.load() == OpState::Done); });
                        assert(c.rob().quiesced());
                        append(c, ping, 32);
                        io.mark_active(&c);  // as the receive does
                    }
                }
            }
        } else if (test == "visit") {
            auto& c = add(40);
            auto& next = add(1);
            PassRequestWindow w;
            p.used = q - 1;
            walk();
            std::printf("at Q first=%llu next=%llu\n", (unsigned long long)c.rob().dispatch_id(),
                        (unsigned long long)next.rob().dispatch_id());
            expect(c.rob().dispatch_id() == 40 && next.rob().dispatch_id() == 0,
                   "Q never splits the arrival gate");
        } else if (test == "tls") {
            for (unsigned i = 0; i < 9; ++i) add(32).set_tls_slot(i);
            PassRequestWindow w;
            walk();
            expect(p.used == q && clients[7].rob().dispatch_id() == 32 &&
                   !clients[8].rob().dispatch_id(), "TLS plaintext shares Q");
        } else if (test == "completions") {
            PassRequestWindow w;
            auto& c = add();
            for (unsigned i = 0; i < 9; ++i) {
                size_t n;
                char* dst = c.read_space(ping.size(), n, true);
                assert(dst && n >= ping.size());
                std::memcpy(dst, ping.data(), ping.size());
                if (reordered) io.r7_on_recv<false, false, true>(&c, ping.size());
                else io.on_recv<false, false, true>(&c, ping.size());
                c.set_recv_armed(true);
            }
            std::printf("before walk dispatched=%llu\n", (unsigned long long)c.rob().dispatch_id());
            expect(!c.rob().dispatch_id(), "completion may only append");
            walk();
            expect(c.rob().dispatch_id() == 9 && p.used == 9, "nine commands");
            for (unsigned i = 0; i < 9; ++i)
                expect(wblat::group_end(c.rob().at(i), i) == 9, "one group");
        } else if (test == "wait") {
            for (unsigned i = 0; i < 10; ++i) io.capacity_wait_join(&add(64));
            for (unsigned i = 0; i < 3; ++i) add(64);
            for (unsigned pass = 0; pass < 3; ++pass) {
                PassRequestWindow w;
                retry();
                walk();
                std::printf("pass=%u used=%llu wait=%zu fresh=%llu\n", pass,
                            (unsigned long long)p.used, io.capacity_waiters_.size(),
                            (unsigned long long)clients[10 + pass].rob().dispatch_id());
                expect(p.used <= q + 64 && clients[10 + pass].rob().dispatch_id() == 64,
                       "fresh turn after waiters spend Q");
                for (unsigned i = 0; i < 10; ++i)
                    expect(clients[i].rob().dispatch_id() == (i < (pass + 1)*4 ? 64u : 0u),
                           "unserved waiter keeps turn");
            }
        } else if (test == "turn") {
            // Re-refusal keeps all heads on the line. Model a callback
            // spending Q to isolate scheduling from the parser's own debit.
            for (unsigned i = 0; i < 9; ++i) io.capacity_wait_join(&add(1));
            add(32);
            add(32);
            for (unsigned pass = 0; pass < 18; ++pass) {
                PassRequestWindow w;
                unsigned attempts = 0;
                io.capacity_wait_retry([&](Client* c) {
                    expect(!attempts++ && c == &clients[pass % 9], "oldest unvisited waiter");
                    p.used += q;
                    io.capacity_wait_join(c);
                });
                walk();
                auto& fresh = clients[9 + pass % 2];
                expect(attempts == 1 && p.used == q + 32 && fresh.rob().in_flight() == 32,
                       "one turn per set under sustained refusal");
                retire(fresh, [](Op&) {});
                append(fresh, ping, 32);
                io.mark_active(&fresh);
            }
        } else if (test == "refusal") {
            if (kStrictBuild && !reordered) multi_bind_retry_lane(srv, 0);
            auto& c = add();
            auto& dst = srv.thread(srv.worker_of_shard(0));
            const auto free = dst.task_free_slots(0);
            for (unsigned i = 0; i < free; ++i)
                assert(dst.post_task_quiet(0, Task{nullptr, i, 0, nullptr}, io.self_->sig()));
            std::string keys = "MGET";
            for (int sid = 0; sid != 8; ++sid)
                for (int i = 0;; ++i) {
                    const std::string key = "gate" + std::to_string(i);
                    if (srv.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size()))) == sid) {
                        keys += " " + key;
                        break;
                    }
                }
            append(c, keys + "\r\n");
            {
                PassRequestWindow w;
                walk();
                assert(c.capacity_wait() && !c.rob().dispatch_id());
                std::printf("refused cost=%llu\n", (unsigned long long)p.used);
                expect(p.used == 8, "refused eight-shard demand");
            }
            append(c, ping);
            {
                PassRequestWindow w;
                retry();
                expect(!p.used && c.capacity_wait(), "unchanged wait consumes nothing");
            }
            assert(dst.drain_tasks_unmasked([](const Task& t) { assert(!t.client); }) == free);
            {
                PassRequestWindow w;
                retry();
                walk();
                expect(p.used == 9 && c.rob().dispatch_id() == 2 && !c.capacity_wait(),
                       "a PING that came meanwhile goes along with the resumed fanout");
            }
            unsigned posted = 0, done = 0;
            auto& op = c.rob().at(0);
            for (unsigned i = 0; i < workers; ++i) {
                auto& owner = srv.thread(i);
                posted += owner.drain_tasks_unmasked([&](const Task& t) {
                    assert(t.client == &c && t.scatter == op.scatter_state());
                    assert(xshard_execute(t, srv.shard(t.shard), op, i) == ScatterTaskResult::Complete);
                    auto finish = xshard_complete(srv, owner, io.ring_, t, op);
                    if (finish == ScatterFinish::Final) ++done;
                    else assert(finish == ScatterFinish::Waiting);
                });
            }
            assert(posted == 8);
            if (kStrictBuild && !reordered) {
                // Strict lean MGET dispatches its remote last completer's
                // validation to the coordinator. It owns the Done store.
                assert(!done && op.state.load() != OpState::Done);
                assert(multi_owner_pass_entry(io) == 1);
                assert(op.state.load() == OpState::Done);
            } else {
                assert(done == 1);
                op.state.store(OpState::Done);
            }
            assert(retire(c, [&](Op& finished) {
                if (finished.scatter_state())
                    xshard_retire(srv, *io.self_, io.ring_, c, finished, io.scatter_pool_, 0,
                                  nullptr, nullptr, nullptr);
            }) == 2);
            { PassRequestWindow w; walk(); expect(!p.used && c.rob().dispatch_id() == 2, "nothing is left"); }
        } else if (test == "busy") {
            for (unsigned i = 0; i < 9; ++i) add(32);
            std::atomic<uint64_t> busy{1};
            io.script_busy_global_ = &busy;
            PassRequestWindow w;
            walk();
            io.script_busy_global_ = srv.script_busy_global_word();
            expect(p.used == q && !clients.back().rob().dispatch_id(), "remote busy parser shares Q");
        } else if (test == "slots") {
            // On retry, the ROB is empty and 64 positions are available. The turn has
            // not begun, so it is not bound to the eight that were free before.
            auto& c = add(16);
            for (unsigned n = 0; n < kRobWindow - 8; ++n) {
                auto* op = c.rob().acquire<false>(c.op_route_flags());
                assert(op);
                op->state.store(OpState::Done);
                c.rob().publish();
            }
            io.capacity_wait_join(&c);
            retire(c, [](Op&) {});
            { PassRequestWindow w; retry(); walk(); expect(p.used == 16 && !c.capacity_wait() && c.rpos() == c.rlen(), "slots of the turn"); }
        } else if (test == "late") {
            auto& c = add();
            append(c, ping.substr(0, 9));
            { PassRequestWindow w; walk(); }
            assert(c.multibulk_pending());
            io.mark_active(&c);
            io.capacity_wait_join(&c);
            append(c, ping.substr(9));
            { PassRequestWindow w; retry(); walk(); expect(p.used == 1 && c.rob().dispatch_id() == 1 && !c.capacity_wait(), "a late suffix completes the frame"); }
            { PassRequestWindow w; walk(); expect(!p.used, "nothing is left"); }
        } else if (test == "holes") {
            for (unsigned i = 0; i < 15; ++i) add(i % 3 == 0 ? 0 : 32);
            { PassRequestWindow w; walk(); expect(p.used == q && p.looks == 15, "one round over all"); }
            expect(!io.active_.size() && io.turns_.size() == 2 && io.turns_.v[io.turns_.head] == &clients[13] &&
                   clients[14].turn_due() && !clients[14].in_active(), "the served need nothing, the refused are in line");
            for (auto& c : clients) retire(c, [](Op&) {});
            { PassRequestWindow w; walk(); expect(p.used == 64 && p.looks == 2 && !io.turns_.size(), "then the line"); }
            // Two that nobody would bring back: they stay, and move up where others leave.
            for (unsigned i : {0u, 3u, 6u, 9u, 12u}) io.mark_active(&clients[i]);
            for (unsigned i : {3u, 12u}) append(clients[i], ping), clients[i].set_boundary_backpressure(true);
            io.boundary_stage_snapshot_ = BoundaryStage::DatabaseIoDrain;
            { PassRequestWindow w; walk(); expect(p.looks == 5, "all to whom something has happened"); }
            io.boundary_stage_snapshot_ = BoundaryStage::Idle;
            expect(io.active_.size() == 2 && io.active_.at(0) == &clients[3] && io.active_.at(1) == &clients[12], "in order, no gap");
        } else if (test == "line") {
            // A thousand connections with a pipeline each. The first pass looks at all of them, because
            // something has happened to all. From then on a pass looks at those whose turn it is, and at
            // nobody else.
            constexpr unsigned n = 1000, turns = q / 32;
            for (unsigned i = 0; i < n; ++i) add(32);
            const auto serve = [&] {
                for (Client* c : io.pending_serve_) {
                    retire(*c, [](Op&) {});
                    c->set_serve_pending(false);
                }
                io.pending_serve_.clear();
            };
            { PassRequestWindow w; walk(); expect(p.looks == n && p.skipped == n - turns, "news of all"); }
            serve();
            const unsigned next = 900, stop = next / turns;
            for (unsigned pass = 1; pass < stop; ++pass) {
                // Something happens to three in line. They are looked at, and keep their places.
                if (pass == 5) {
                    for (unsigned i : {next, 60u, next + 1}) io.mark_active(&clients[i]);
                    append(clients[next], ping, 8);
                }
                PassRequestWindow w;
                walk();
                expect(p.used == q && p.looks == turns + (pass == 5 ? 3 : 0) && !p.skipped, "as many visits as turns");
                for (unsigned i = 0; i < n; ++i) {
                    const bool served = i / turns <= pass;
                    expect(clients[i].rob().dispatch_id() == (served ? 32u : 0u) && clients[i].turn_due() == !served,
                           "first refused, first served");
                }
                serve();
            }
            // One leaves the line, as at its close or move. Those behind it move up, and nobody else.
            io.turns_.leave(&clients[next + 1]);
            { PassRequestWindow w; walk(); }
            expect(clients[next].rob().dispatch_id() == 40, "what came while it waited goes along");
            expect(!clients[next + 1].rob().dispatch_id() && !clients[next + 1].turn_due() &&
                   clients[next + 2].rob().dispatch_id() == 32, "an empty place holds nobody up");
        } else if (test == "underway") {
            // The allowance bounds what is under way, in keys and values, and not only what a pass adds.
            constexpr unsigned n = 40, turns = q / 32;
            for (unsigned i = 0; i < n; ++i) add(32);
            const auto served = [&] {
                return std::count_if(clients.begin(), clients.end(), [](auto& c) { return c.rob().dispatch_id() != 0; });
            };
            // The clock of the passes. This worker has slept for half of the time, which is not a pass's length.
            uint64_t now = 1'000'000, slept = 500'000;
            bool disk = false;
            const auto pass = [&](unsigned ns) {
                PassRequestWindow w;
                now += ns, slept += ns / 2;
                p.at(now, slept, disk);
                walk();
            };
            const auto answer = [&](unsigned from, unsigned to) {
                for (unsigned i = from; i < to; ++i) retire(clients[i], [](Op&) {});
            };
            p.pace.learn(1000);
            pass(0);
            expect(p.used == q && served() == turns && p.under_way == q, "as much as the allowance");
            // Nothing has been answered. Nobody gets a turn, and the worker may sleep.
            for (unsigned i = 0; i < 3; ++i) {
                pass(500);
                expect(served() == turns && !p.used && p.under_way == q && p.capped, "no turn without room");
                expect(io.turns_.size() == n - turns && !io.turn_ready() && !io.receive_work_pending_, "nothing to stay awake for");
            }
            expect(p.standstill_ns() == now - 1500 + 2000, "until twice as long as a pass takes");
            // The answers to six connections leave room for six, and the worker has to see to that.
            answer(0, 6);
            expect(p.under_way == q - 32 * 6 && !clients[0].under_way() && io.turn_ready(), "answered");
            pass(500);
            expect(served() == turns + 6 && p.used == 32 * 6 && p.under_way == q, "room for six");
            expect(p.pace.most() == 1000, "a pass with answers took 250, and the longest counts");
            // No answer for as long as two passes: what is under way hangs, and is not counted any longer.
            pass(1999);
            expect(served() == turns + 6 && !p.standstills && !io.turn_ready(), "not yet");
            pass(1);
            expect(served() == turns * 2 + 6 && p.standstills == 1 && p.under_way == q, "as much again");
            expect(p.part(clients[6]) == 0 && p.part(clients[turns * 2 + 5]) == 32, "only the new ones count");
            // Its answers come later, and make no room: nothing was counted for them.
            answer(6, turns + 6);
            expect(p.under_way == q && !clients[6].under_way(), "a part from before a standstill is worth nothing");
            // They are answers all the same: the next standstill is as far away as after any other.
            pass(5000);
            expect(p.pace.most() == 2000, "a long pass counts twice what is known, no more");
            pass(3999);
            expect(p.standstills == 1, "counted from the answers");
            // One that waits for an event is not counted, however many wait.
            for (unsigned i = turns + 6; i < turns * 2 + 6; ++i) {
                clients[i].set_blocked(true);
                p.dispatched(clients[i], clients[i].rob().dispatch_id() - 1, clients[i].rob().dispatch_id());
            }
            expect(!p.under_way, "who waits for an event does not count");
            pass(1);
            expect(served() == turns * 3 + 6 && p.under_way == q && p.standstills == 1, "nor does it hold anybody up");
            // Every answer waits for the disk. What is done before its next write is answered with it, so nobody waits for room.
            disk = true;
            pass(1);
            expect(served() == turns * 4 + 6 && p.under_way == 2 * q && p.standstills == 1 && io.turn_ready(), "the disk answers");
            disk = false;
            // A command counts by what it names. Its answer takes that along, and nothing stays behind.
            for (auto& c : clients) retire(c, [](Op&) {});
            expect(!p.under_way, "all answered");
            for (auto& c : clients) c.set_blocked(false);
            io.turns_.clear();
            io.active_.v.clear();
            auto& big = add();
            append(big, "*3\r\n$4\r\nPING\r\n$1\r\na\r\n$1\r\nb\r\n*2\r\n$4\r\nECHO\r\n$1\r\nc\r\n");
            { PassRequestWindow w; walk(); expect(big.rob().in_flight() == 2 && big.under_way() == 3 && p.under_way == 3, "keys and values"); }
            retire(big, [](Op&) {});
            expect(!big.under_way() && !p.under_way, "nothing stays behind");
        } else if (test == "accounting") {
            add(9);
            { PassRequestWindow w; walk(); }
            auto live = pass_requests_report(0);
            auto joined = pass_requests_report(0, true, 3);
            expect(live.find("requests_per_pass=9.000000") != std::string::npos &&
                   live.find("enters_per_request") == std::string::npos &&
                   joined.find("\"enters_per_request\":0.333333") != std::string::npos &&
                   joined.find("\"arena_bytes\":" + std::to_string(workers * q * sizeof(Task))) !=
                       std::string::npos, "live and after-join units");
        } else if (test == "nested") {
            // The local interpreter hook must service its own bounded tour
            // even while the suspended parent has already spent Q.
            int peer[2];
            assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, peer));
            for (unsigned i = 0; i < 9; ++i) {
                auto& c = add(32);
                io.self_->add_client(&c);
                auto* op = c.rob().acquire<false>(c.op_route_flags());
                assert(op);
                if (i == 8) {
                    assert(c.replace_fd(peer[0]) == -1);
                    reply_simple(op->sink(), "early");
                    op->state.store(OpState::Done);
                } else op->state.store(OpState::Issued);
                c.rob().publish();
            }
            PassRequestWindow w;
            p.used = q;
            io.script_busy_connections<true>(nullptr, false, 1);
            char buf[64] = {};
            expect(!clients.back().rpos() && clients[7].rob().dispatch_id() == 33 &&
                   read(peer[1], buf, sizeof(buf)) == 8 && std::string(buf) == "+early\r\n",
                   "release output beyond Q");
            io.script_busy_connections<true>(nullptr, false, 1);
            expect(clients.back().rob().dispatch_id() == 33 && pass_requests_local == &p &&
                   p.used == q && !p.cursor, "nested cursor and parent restoration");
            for (auto& c : clients) {
                for (auto id = c.rob().flush_id(); id < c.rob().dispatch_id(); ++id)
                    c.rob().at(id).state.store(OpState::Done);
                retire(c, [](Op&) {});
            }
            io.self_->clients().clear();
            close(peer[0]); close(peer[1]);
        } else if (test == "partial") {
            auto& c = add();
            append(c, ping.substr(0, 9));
            { PassRequestWindow w; walk(); expect(!p.used && !c.rob().dispatch_id(), "partial"); }
            append(c, ping.substr(9));
            io.mark_active(&c);
            { PassRequestWindow w; walk(); expect(p.used == 1 && c.rob().dispatch_id() == 1, "resumed"); }
        } else std::abort();
    }
};
}
int main(int argc, char** argv) {
    assert((argc == 2 || argc == 3) && tomo::command_registry_init(false));
    tomo::reordered = argc == 3 && std::string(argv[2]) == "r7";
    tomo::test = argv[1];
    auto fixture = std::make_unique<tomo::CoreConcurrencyTest>();
    fixture->run();
    std::printf("PASS %s%s\n", argv[1], tomo::reordered ? " r7" : "");
}
