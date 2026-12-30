// Observe the real CONFIG and CLIENT handlers, the IO cron and the Close fences.
// Every case runs in a fresh process. No socket, listener, sleeps or worker loops.
#include "v13_b6_fixture.inc"

// Refuse just the cleanup queue's next block, after WATCH has handed its
// lists to the closing attempt. A refusal during preparation is a different edge.
namespace {
tomo::Client* refuse_push = nullptr;
}
extern "C" void* real_new(size_t) asm("__real__Znwm");
extern "C" void* fault_new(size_t) asm("__wrap__Znwm");
extern "C" void* fault_new(size_t n) {
    using Entry = tomo::MultiExecState*;
    if (refuse_push && n == std::__deque_buf_size(sizeof(Entry)) * sizeof(Entry) &&
        !tomo::multi_session_watch_size(*refuse_push)) {
        refuse_push = nullptr;
        throw std::bad_alloc();
    }
    return real_new(n);
}

namespace tomo {
struct LbPlannerTest {
    using T = CoreConcurrencyTest;
    T::Fixture<> f{true, 8, 16, kSingleDatabase ? 1u : 16u};
    Server& server = f.server;
    IoLoop& io = f.io;
    Client a{-1}, b{-1}, c{-1};
    static void check(bool ok, const char* why) { T::require(ok, why); }

    LbPlannerTest() {
        command_bind_server(&server);
        io.cached_now_s_ = 1;
        io.cached_now_ms_ = 1000;
        uint64_t id = 0;
        for (Client* client : {&a, &b, &c}) {
            client->set_id(++id);
            client->set_ifid_thread(f.io_id);
            client->set_wb_slot(io.self_->assign_wb_slot(client));
            client->set_recv_armed(true); // keep stack objects behind the kernel fence on close
            io.self_->add_client(client);
            server.client_accepted();
            command_client_connected(client, "unit", "unit", false, 1);
            io.climon_track_client(client);
        }
    }
    ~LbPlannerTest() {
        for (Client* client : {&a, &b, &c}) {
            command_client_directory_remove(client->id());
            command_client_disconnected(client);
        }
        command_bind_server(nullptr);
    }
    static void args(Op& op, std::initializer_list<std::string_view> words) {
        for (auto w : words) check(op.push_arg(Slice(w)), "push argument");
        op.spec = command_lookup(op.arg(0));
        check(op.spec, "registered");
    }
    std::string run(std::initializer_list<std::string_view> words) {
        Op op;
        args(op, words);
        command_set_local_context(&a, io.self_);
        op.spec->handler(server.shard(0), op);
        command_set_local_context(nullptr, nullptr);
        return {op.reply.data(), op.reply.size()};
    }
    void set(std::string_view limit) {
        // A successful owner fragment emits nothing. The coordinator assembles +OK.
        check(run({"CONFIG", "SET", "maxmemory-clients", limit}).empty(), "CONFIG SET");
        const std::string expected = limit == "5kb" ? "5120" : std::string(limit);
        check(run({"CONFIG", "GET", "maxmemory-clients"}).ends_with("\r\n" + expected + "\r\n"),
              "published canonical limit");
    }
    static size_t field(const std::string& text, const std::string& key) {
        auto i = text.find(key);
        check(i != text.npos, key.c_str());
        return std::stoull(text.substr(i + key.size()));
    }
    static size_t bytes(Client& client) {
        return field(command_client_info_line(client, 1000), " tot-mem=");
    }
    size_t total() {
        return field(run({"INFO", "MEMORY"}), "mem_clients_normal:");
    }
    void tick() { io.client_cron_pass(1); }
    void active_turn() {
        Client d{-1}, e{-1}, last{-1};
        uint64_t id = 3;
        for (auto* client : {&d, &e, &last}) {
            client->set_id(++id);
            client->set_ifid_thread(f.io_id);
            client->set_wb_slot(io.self_->assign_wb_slot(client));
            io.self_->add_client(client);
            command_client_connected(client, "unit", "unit", false, 1);
        }
        set("1073741824");
        tick();
        const auto n = io.self_->clients().size();
        check(n == 6, "six live balances");
        bool paid = true;
        std::string block(8192, 'x');
        for (unsigned turn = 0; turn < 2; ++turn) {
            const auto before = server.client_budget.bytes();
            for (auto* client : io.self_->clients()) client->append_fill(block.data(), block.size());
            io.client_budget_pass(n);
            const auto published = server.client_budget.bytes();
            uint64_t actual = 0;
            for (auto* client : io.self_->clients()) actual += bytes(*client);
            check(actual > before, "input balances grew");
            std::printf("turn=%u published=%lu actual=%lu\n", turn, published, actual);
            paid &= published == actual;
            block += block;
        }
        for (auto* client : {&d, &e, &last}) {
            command_client_directory_remove(client->id());
            command_client_disconnected(client);
            io.self_->release_wb_slot(client->wb_slot());
            check(io.self_->remove_client(client), "remove fixture client");
        }
        check(paid, "refresh one changed balance per unit of work");
    }
    void grammar() {
        set("5kb");
        check(run({"CONFIG", "GET", "maxmemory-clients"}).find("5120") != std::string::npos,
              "byte grammar");
        set("100%");
        for (const char* bad : {"101%", "-1", "+1", "01%", "1.5", " 1", "1 "}) {
            Op op;
            args(op, {"CONFIG", "SET", "maxmemory-clients", bad});
            check(!command_validate_config_set(op), "invalid value refused");
        }
        check(run({"CONFIG", "GET", "maxmemory-clients"}).find("100%") != std::string::npos,
              "failed SET preserves percent");
        check(!field(run({"INFO", "SERVER"}), "redis_ignored_config_options:"),
              "maxmemory-clients is active");
    }
    void growth(std::string_view mode) {
        const auto base = bytes(a);
        if (mode == "frontier") {
            size_t avail;
            check(a.read_space(3 * kRbufInitial, avail, true), "grow input");
            check(bytes(a) - base == malloc_usable_size(a.rbuf()) - good_size(kRbufInitial),
                  "whole input allocation");
            auto& front = a.multibulk_frontier();
            const size_t before = bytes(a);
            for (unsigned i = 0; i < 513; ++i) check(front.push(i, 1), "grow frontier");
            check(bytes(a) == before + malloc_usable_size(front.args), "offset capacity");
            front.finish();
            check(bytes(a) == before, "release burst frontier");
        } else if (mode == "chunks") {
            for (unsigned i = 0; i < kRobWindow; ++i) {
                Op* op = a.rob().acquire();
                check(op, "materialize slot");
                a.rob().publish();
                op->state.store(OpState::Done);
                check(a.rob().drain([](Op&) {}) == 1, "retire");
            }
            check(bytes(a) - base == (kRobWindow / 8) * good_size(8 * sizeof(Op) + alignof(Op)),
                  "all eight aligned Op arrays including cookie");
        } else if (mode == "argv" || mode == "spill") {
            Op* op = a.rob().acquire();
            check(op, "slot");
            const auto before = bytes(a);
            if (mode == "argv") {
                for (unsigned i = 0; i <= kInlineArgv; ++i) check(op->push_arg(Slice("abc")), "argv");
                check(bytes(a) - before == good_size(kInlineArgv * 2 * sizeof(Slice)),
                      "unpublished argv charge");
            } else {
                op->state.store(OpState::Issued);
                a.rob().publish();
                std::string value(kRbufInitial, 'x');
                op->sink().append(value.data(), value.size());
                check(bytes(a) - before == output_limit::allocated(op->reply.data()), "issued spill");
                op->state.store(OpState::Done);
                check(bytes(a) - before == output_limit::allocated(op->reply.data()), "published spill once");
                a.rob().drain([](Op&) {});
                check(bytes(a) == before, "burst spill retired");
            }
        } else if (mode == "output") {
            std::string value(kRbufInitial, 'x');
            a.append_fill(value.data(), value.size());
            check(bytes(a) - base == malloc_usable_size(a.fill_buf().data()), "output capacity");
            check(a.rob().acquire(), "hole");
            a.rob().publish();
            const auto before = bytes(a);
            check(io.wb_.defer_oob(a, value.data(), value.size()), "held");
            tick();
            check(bytes(a) - before > value.size(), "deferred frame and queue");
        } else if (mode == "multi" || mode == "watch") {
            MultiExecState* state = nullptr;
            const std::string value(kRbufInitial, 'v');
            Op op;
            if (mode == "multi") {
                args(op, {"MULTI"});
                check(multi_handle_io(server, a, op, f.io_id, state) == MultiIoAction::LocalDone,
                      "MULTI");
                Op child;
                args(child, {"SET", "k", value});
                check(multi_handle_io(server, a, child, f.io_id, state) == MultiIoAction::LocalDone &&
                      multi_session_queue_size(a) == 1, "queued");
                check(bytes(a) > base + multi_session_memory(a), "queue, arena and ranges");
            } else {
                args(op, {"WATCH", value});
                check(multi_handle_io(server, a, op, f.io_id, state) == MultiIoAction::Dispatch &&
                      state && multi_session_watch_size(a) == 1, "WATCH prepared");
                check(bytes(a) > base + value.size(), "WATCH alias and registration storage");
            }
        } else if (mode == "scatter") {
            Op op;
            auto x = f.key(0), y = f.key(1);
            args(op, {"MGET", x, y});
            ScatterDispatch d{};
            check(xshard_prepare(server, op, io.scatter_pool_, f.io_id, a.id(), d, false, &a) ==
                      ScatterPrepare::Ready && d.state, "scatter prepared");
            check(bytes(a) - base == malloc_usable_size(d.state), "whole checked-out arena");
            xshard_abandon_unpublished(d.state, io.scatter_pool_, f.io_id);
            check(bytes(a) == base, "pool owns returned arena");
        } else {
            std::string value(kRbufInitial, 'x');
            if (mode == "pubsub")
                io.pubsub_account_local_change(io.pubsub_local_[a.id()], false, false, true, value);
            else if (mode == "tracking") {
                io.climon_conn_get(&a);
                io.tracking_register_key(a.id(), value, {1, 0});
            } else if (mode == "monitor")
                io.climon_conn_[a.id()].monitor_pending.push_back({1, 0, false, 0, value});
            else check(false, "unknown case");
            tick();
            check(bytes(a) > base + value.size(), "feature allocations and nodes");
        }
        tick();
        check(total() == bytes(a) + bytes(b) + bytes(c), "aggregate reconciles to CLIENT");
    }
    template <class S>
    void split(S& s, uint64_t source, uint64_t destination) {
        if constexpr (requires { s.client_budget; })
            check(s.client_budget.owner_bytes(f.io_id) == source &&
                  s.client_budget.owner_bytes(f.destination) == destination, "IO subtotals");
    }
    void move(bool tracking) {
        const std::string name(kRbufInitial, 't');
        if (tracking) {
            auto& state = io.climon_conn_get(&c);
            state.tracking_on = true;
            ++io.climon_local_trackers_;
            server.climon_tracking_added();
            server.climon_set_tracking_io(f.io_id, true);
            io.tracking_register_key(c.id(), name, {tracking_clock_commit(), 0});
            check(state.tracking_enrolled.contains(name), "enrolled before move");
        }
        c.set_recv_armed(false);
        size_t avail;
        check(c.read_space(3 * kRbufInitial, avail, true), "retained buffer to migrate");
        check(c.rob().acquire(), "materialize a retained ROB chunk");
        IoLoop target;
        target.srv_ = &server;
        target.self_ = &server.thread(f.destination);
        target.cached_now_ms_ = io.cached_now_ms_;
        target.cached_now_s_ = io.cached_now_s_;
        check(target.prepare_client_transfer_capacity(1), "destination space");
        tick();
        const size_t before = bytes(a) + bytes(b) + bytes(c);
        const size_t moved = bytes(c);
        split(server, before, 0);
        io.client_migrations_.push_back({&c, f.destination});
        io.client_migrations_.back().catalog = command_client_migration_extract(&c);
        check(io.client_migrations_.back().catalog, "source catalog extracted");
        c.set_recv_armed(true);
        io.cancel_client_transfer<false>(&c);
        c.set_recv_armed(false);
        check(io.client_transfer_failures() && c.ifid_thread() == f.io_id, "rollback fired");
        check(total() == before, "no transfer debit on rollback");
        split(server, before, 0);
        std::string reason;
        check(io.request_client_transfer(&c, f.destination, reason) &&
              c.ifid_thread() == f.destination && total() == before, "move owns once in transit");
        split(server, before - moved, moved);
        check(target.self_->drain_client_transfers_unmasked([&](const ClientTransfer& t) {
            check(command_client_migration_install(t.catalog), "install catalog");
            target.self_->add_client(&c);
            c.set_wb_slot(target.self_->assign_wb_slot(&c));
            check(target.client_routing_install(t.routing, t.client, t.source), "install routing");
        }) == 1 && total() == before, "one install without growth");
        if (tracking) {
            check(target.climon_conn_get(&c).tracking_enrolled.contains(name) &&
                  !io.climon_track_keys_.contains(name), "enrollment installed on destination");
            target.client_cron_pass(1);
            check(bytes(c) == moved && total() == before, "re-enrollment charged exactly once");
            split(server, before - moved, moved);
        }
        command_client_disconnected(&c);
        check(total() == bytes(a) + bytes(b), "destination close releases its balance");
        split(server, before - moved, 0);
    }
    // Stage and retire the real command. Every physical alias belongs to
    // the same list. Neither the owner pins nor a repeated logical key
    // should add another payload.
    void watch_alias(bool refuse) {
        set("1099511627776");  // a posted attempt is priced while there is a limit
        const std::string name(kRbufInitial, 'w');
        const auto watch = [&](Client& client) {
            auto* op = client.rob().acquire();
            check(op, "WATCH slot");
            args(*op, {"WATCH", name, name});
            const auto before = bytes(client);
            MultiExecState* state = nullptr;
            check(multi_handle_io(server, client, *op, f.io_id, state) == MultiIoAction::Dispatch &&
                  state && multi_session_watch_size(client) == 1, "one logical key");
            const auto staged = bytes(client);
            // Collect IDs first. The last owner frees a detached close attempt.
            const auto owners = [&](MultiExecState* unit, Client* target, uint64_t id) {
                std::vector<int32_t> shards;
                for (uint32_t i = 0; i < multi_dispatch_count(unit); ++i)
                    shards.push_back(multi_dispatch_shard(unit, i));
                check(!shards.empty(), "WATCH dispatch has owners");
                for (unsigned pass = 0; pass < kRobWindow && !shards.empty(); ++pass)
                    std::erase_if(shards, [&](int32_t sid) {
                        return !multi_task_retry(multi_execute_task(
                            server, multi_make_task(target, id, sid, unit), server.shard(sid),
                            server.worker_of_shard(sid), 0, nullptr));
                    });
                check(shards.empty(), "WATCH owners completed");
            };
            const auto run = [&](MultiExecState* unit, Op& frame, bool unwatch) {
                const auto id = client.rob().dispatch_id();
                frame.attach_multi_state(unit);
                client.atomic_group_started();
                client.rob().publish();
                multi_dispatch_started(client, unit);
                if (unwatch) {
                    const auto posted = bytes(client);
                    client.release_watch_list(); // IO drops its reference after a successful post
                    const auto owned = bytes(client);
                    check(owned < posted && posted - owned < name.size() &&
                          !multi_session_watch_size(client), "posted UNWATCH keeps the list");
                }
                owners(unit, &client, id);
                std::vector<MultiExecState*> deferred;
                multi_retire(client, frame, deferred);
                check(deferred.empty() &&
                      std::string_view(frame.reply.data(), frame.reply.size()) == "+OK\r\n",
                      "WATCH reply");
                frame.state.store(OpState::Done);
                check(client.rob().drain([](Op&) {}) == 1, "retire WATCH carrier");
            };
            run(state, *op, false);
            const auto held = bytes(client);
            check(staged > held && held >= before + multi_session_memory(client) &&
                  held > before + name.size(), "list, key and physical registrations charged");
            Op repeated;
            args(repeated, {"WATCH", name});
            check(multi_handle_io(server, client, repeated, f.io_id, state) == MultiIoAction::LocalDone &&
                  !state && bytes(client) == held, "duplicate leaves storage unchanged");
            tick();
            check(total() == bytes(a) + bytes(b) + bytes(c), "installed registrations balance");
            if (refuse) {
                auto& pending = io.pending_multi_cleanups_;
                const auto block = std::__deque_buf_size(sizeof(MultiExecState*));
                pending.resize(block - 1);
                refuse_push = &client;
                multi_close_entry(io, client);
                check(!refuse_push && pending.size() == block - 1, "cleanup queue insertion refused");
                const auto restored = bytes(client);
                check(restored > before + name.size() && multi_session_memory(client) >= name.size(),
                      "refused cleanup returns the list charge");
                multi_close_entry(io, client);
                check(pending.size() == block, "cleanup retry published to queue");
                auto* cleanup = pending.back();
                pending.clear();
                multi_internal_dispatch_started(cleanup);
                owners(cleanup, nullptr, UINT64_MAX);
                check(bytes(client) < restored - name.size() && !multi_session_memory(client),
                      "successful retry relinquishes list");
                return restored - bytes(client);
            }
            auto* clear = client.rob().acquire();
            check(clear, "UNWATCH slot");
            args(*clear, {"UNWATCH"});
            check(multi_handle_io(server, client, *clear, f.io_id, state) == MultiIoAction::Dispatch &&
                  state, "UNWATCH prepared");
            run(state, *clear, true);
            check(bytes(client) < held - name.size() && !multi_session_watch_size(client),
                  "UNWATCH releases storage");
            return held - bytes(client);
        };
        if (refuse) watch(a);
        else check(watch(a) == watch(b), "same allocation per connection");
        tick();
        check(total() == bytes(a) + bytes(b) + bytes(c), "no stale watcher charge");
    }
    // A lowered RENAME has its own scatter arena. Keep its installed
    // records alive after EXEC replies, then release them in a separate pass.
    // Without a limit publication must not walk the attempt: its price stays 0, but the
    // session still owns it.
    void deferred_child(bool limited) {
        if (limited) set("1099511627776");
        std::string error;
        check(acl_initialize(server, server.cfg(), error), "default ACL");
        auto* carrier = a.rob().acquire();
        check(carrier, "EXEC slot");
        const auto fixed = bytes(a);
        MultiExecState* state = nullptr;
        const auto local = [&](std::initializer_list<std::string_view> words) {
            Op op;
            args(op, words);
            check(multi_handle_io(server, a, op, f.io_id, state) == MultiIoAction::LocalDone,
                  "queue command");
        };
        const auto x = f.key(0), y = f.key(1);
        local({"MULTI"});
        local({"SET", x, "value"});
        local({"RENAME", x, y});
        args(*carrier, {"EXEC"});
        const auto action = multi_handle_io(server, a, *carrier, f.io_id, state);
        check(action == MultiIoAction::Dispatch && state && multi_dispatch_count(state) == 2,
              "two EXEC shards");
        const auto prepared = bytes(a);
        check(prepared > fixed, "EXEC child storage visible");
        carrier->attach_multi_state(state);
        a.atomic_group_started();
        a.rob().publish();
        multi_dispatch_started(a, state);
        if (limited) check(bytes(a) == prepared, "publication preserves the allocation");
        else check(bytes(a) < prepared, "no limit, no walk over the posted attempt");
        check(!a.migration_session_idle(), "the session still owns the posted attempt");
        std::array<bool, 2> done{};
        for (unsigned pass = 0; pass < kRobWindow && !(done[0] && done[1]); ++pass) {
            for (unsigned i = 0; i < done.size(); ++i) {
                if (done[i]) continue;
                const auto sid = multi_dispatch_shard(state, i);
                done[i] = !multi_task_retry(multi_execute_task(
                    server, multi_make_task(&a, 0, sid, state), server.shard(sid),
                    server.worker_of_shard(sid), 0, nullptr));
            }
        }
        check(done[0] && done[1], "both participants finished");
        std::vector<MultiExecState*> deferred;
        multi_retire(a, *carrier, deferred);
        check(std::string_view(carrier->reply.data(), carrier->reply.size()) ==
              "*2\r\n+OK\r\n+OK\r\n" && deferred.size() == 1, "EXEC waiting on retained records");
        // Fill the one cached state with a different attempt. Reaping the
        // old state can no longer return any storage to the connection.
        local({"MULTI"});
        local({"PING"});
        Op next;
        args(next, {"EXEC"});
        check(multi_handle_io(server, a, next, f.io_id, state) == MultiIoAction::Dispatch &&
              state && state != deferred.front(), "new attempt while records retained");
        check(!multi_prepare_close(server, a, f.io_id) && multi_recycled_bytes(a.multi_session()),
              "abandon prepared attempt into idle cache");
        const auto retained = bytes(a);
        for (unsigned sid = 0; sid < server.nshards(); ++sid)
            server.shard(sid).store().atomic_shutdown_release_records();
        check(multi_reap_deferred(deferred) == 1 && deferred.empty(), "reap retained EXEC");
        check(bytes(a) == retained, "deferred child belongs to MVCC after EXEC retirement");
        carrier->state.store(OpState::Done);
        check(a.rob().drain([](Op&) {}) == 1, "retire carrier");
        tick();
        check(total() == bytes(a) + bytes(b) + bytes(c), "aggregate after deferred EXEC");
    }
    void cross_io() {
        IoLoop other;
        other.srv_ = &server;
        other.self_ = &server.thread(f.destination);
        other.cached_now_ms_ = io.cached_now_ms_;
        other.cached_now_s_ = io.cached_now_s_;
        check(io.self_->remove_client(&b), "detach for peer setup");
        io.self_->release_wb_slot(b.wb_slot());
        command_client_disconnected(&b);
        b.set_ifid_thread(f.destination);
        b.set_wb_slot(other.self_->assign_wb_slot(&b));
        other.self_->add_client(&b);
        command_client_connected(&b, "unit", "unit", false, 1);
        command_client_directory_move(b.id(), f.destination);
        std::string block(256 * 1024, 'x');
        b.append_fill(block.data(), block.size());
        c.append_fill(block.data(), block.size() / 2);
        tick();
        other.client_cron_pass(1);
        set(std::to_string(bytes(a) + bytes(b) + bytes(c) - 1));
        tick();
        check(!a.closing() && !c.closing(), "smaller owner spared");
        other.client_cron_pass(1);
        tick();
        check(!a.closing() && b.closing() && !c.closing(), "global largest on its own IO");
    }
    void deficit() {
        std::string block(8192, 'x');
        b.append_fill(block.data(), block.size());
        c.append_fill(block.data(), block.size());
        tick();
        const auto retained = bytes(a);
        check(bytes(b) > retained && bytes(c) > retained, "two eligible larger balances");
        set(std::to_string(retained));
        tick();
        check(!a.closing() && b.closing() && c.closing() && !server.client_budget.over(),
              "one owner visit covers the full projected deficit");
        tick();
        check(!a.closing() && server.client_budget.evicted() == 2,
              "pending kernel references do not cause another claim");
    }
    void policy(std::string_view mode) {
        std::string block(256 * 1024, 'x');
        b.append_fill(block.data(), block.size());
        c.append_fill(block.data(), block.size() / 2);
        tick();
        const auto sum = bytes(a) + bytes(b) + bytes(c);
        if (mode == "percent") {
            set("50%");
            tick();
            check(!b.closing(), "no base for percentage");
            server.set_maxmemory_config(2 * sum, MaxmemoryPolicy::NoEviction, 1);
        } else set(std::to_string(sum));
        tick();
        check(!a.closing() && !b.closing() && !c.closing(), "equality");
        if (mode == "exempt" || mode == "reset") command_client_set_no_evict(&b, true);
        if (mode == "reset") command_client_reset_meta(&b);
        if (mode == "shutdown") server.shutting_down().store(true);
        if (mode == "pending") {
            server.request_saving_shutdown(ShutdownSaveFlag);
            check(server.signal_shutdown_pending(), "saving shutdown armed");
        }
        if (mode == "percent") server.set_maxmemory_config(2 * (sum - 1), MaxmemoryPolicy::NoEviction, 1);
        else set(std::to_string(sum - 1));
        if (mode == "off") set("0");
        tick();
        const bool enabled = mode != "shutdown" && mode != "pending" && mode != "off";
        check(!a.closing() && b.closing() == (enabled && mode != "exempt") &&
              c.closing() == (enabled && mode == "exempt"), "exact largest eligible close");
        tick();
        check(!a.closing() && !(b.closing() && c.closing()), "no redundant close behind kernel fence");
        check(field(run({"INFO", "STATS"}), "evicted_clients:") == enabled, "one policy counter");
    }
};
} // namespace tomo

int main(int argc, char** argv) {
    using namespace tomo;
    CoreConcurrencyTest::require(argc == 2 && command_registry_init(false), "registry");
    auto t = std::make_unique<LbPlannerTest>();
    const std::string_view mode(argv[1]);
    if (mode == "grammar") t->grammar();
    else if (mode == "deficit") t->deficit();
    else if (mode == "active") t->active_turn();
    else if (mode == "move" || mode == "move-tracker") t->move(mode == "move-tracker");
    else if (mode == "cross-io") t->cross_io();
    else if (mode == "watch-alias" || mode == "watch-recovery")
        t->watch_alias(mode == "watch-recovery");
    else if (mode == "deferred-child") t->deferred_child(true);
    else if (mode == "no-limit") t->deferred_child(false);
    else if (mode == "largest" || mode == "percent" || mode == "exempt" || mode == "reset" ||
             mode == "shutdown" || mode == "pending" || mode == "off") t->policy(mode);
    else t->growth(mode);
    std::printf("PASS %s\n", argv[1]);
}
