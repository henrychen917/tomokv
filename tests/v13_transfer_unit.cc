// Real cold channel, owner, and catalog. No listener or worker loop.
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "core_concurrency_unit.cc"
#include "tests/post_from.h"
#undef TOMO_CORE_CONCURRENCY_EMBED

namespace {
size_t transfer_mapping, maps, transfers, allocations;
bool count, deny;
}
extern "C" void* __real_mmap(void*, size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* address, size_t bytes, int prot, int flags, int fd, off_t offset) {
    if (count) {
        ++maps;
        if (bytes == transfer_mapping) {
            ++transfers;
            if (deny) {
                errno = ENOMEM;
                return MAP_FAILED;
            }
        }
    }
    return __real_mmap(address, bytes, prot, flags, fd, offset);
}
extern "C" void* real_new(size_t) asm("__real__Znwm");
extern "C" void* trace_new(size_t) asm("__wrap__Znwm");
extern "C" void* trace_new(size_t bytes) {
    if (count) ++allocations;
    return real_new(bytes);
}

// Runs once, just before the watched mutex is taken.
namespace {
pthread_mutex_t* watched_lock;
std::function<void()> before_lock;
}
extern "C" int __real_pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    if (mutex == watched_lock) {
        watched_lock = nullptr;
        before_lock();
    }
    return __real_pthread_mutex_lock(mutex);
}

namespace tomo {
struct LbPlannerTest {
    using Core = CoreConcurrencyTest;
    static void check(bool ok, const char* message) { Core::require(ok, message); }

    static void mesh(bool explicit_zero) {
        Config cfg;
        if (explicit_zero) cfg.client_lb = 0;
        check(cfg.client_lb == uint32_t(!explicit_zero) && cfg.key_lb,
              "omission balances shards and connections, zero shards only");
        ThreadCtx ctx;
        constexpr uint32_t n = 8;
        const size_t required = mapping_bytes(n * sizeof(ClientChan)) +
                                mapping_bytes(n * sizeof(ReleaseChan));
        transfer_mapping = mapping_page_size() + mapping_bytes(n * sizeof(TransferChan));
        test_producer(0);  // its own memory is not part of the count
        count = true;
        ctx.init(1, Role::Ifid, n, 0);
        const auto reserved = ctx.mesh_reserved_bytes();
        const auto resident = ctx.mesh_touched_bytes();
        Ring ring;
        LoopSignals signals;
        check(ctx.client_transfers_quiesced() && ctx.io_inbound_quiesced(), "initial state");
        check(post_from<Door::Client>(ctx, 0, nullptr, ring, signals), "distribution still posts");
        unsigned deliveries = 0;
        ctx.drain_clients([&](Client* c) {
            check(!c, "delivery marker preserved");
            ++deliveries;
        });
        check(deliveries == 1, "mandatory lane still drained");
        check(!ctx.drain_client_transfers([](auto) {}) &&
              !ctx.drain_client_transfers_unmasked([](auto) {}), "empty transfer lane");
        count = false;
        std::printf("maps=%zu transfer=%zu new=%zu reserved=%zu resident=%zu mandatory=%zu\n",
                    maps, transfers, allocations, reserved, resident, required);
        std::fflush(stdout);
        check(!transfers && maps == 2 && reserved == required && resident <= required,
              "disabled transfer still maps or charges an inbox");
    }

    static void move(std::string_view test) {
        Core::Fixture<true> f(test != "disabled");
        Client client(-1);
        f.client(client);
        f.io.self_->add_client(&client);
        command_client_connected(&client, "unit", "unit", false, 1);
        f.io.climon_track_client(&client);
        IoLoop target;
        target.srv_ = &f.server;
        target.self_ = &f.server.thread(f.destination);
        check(target.prepare_client_transfer_capacity(1), "destination capacity");
        auto& inbox = *target.self_;
        const size_t start = inbox.mesh_reserved_bytes();
        const size_t payload = mapping_bytes(f.server.nthreads() * sizeof(TransferChan));
        transfer_mapping = mapping_page_size() + payload;
        // Its homes have not been asked to keep its deliveries back.
        if (test == "subscriber") f.io.pubsub_track(&client).channels.insert("c");
        if (test == "tracker" || test == "bcast" || test == "monitor") {
            auto& state = f.io.climon_conn_get(&client);
            state.monitor = test == "monitor";
            state.bcast = test == "bcast";
            state.tracking_on = !state.monitor;
            if (state.monitor) {
                ++f.io.climon_local_monitors_;
                f.server.climon_set_monitor_io(f.io_id, true);
            } else {
                ++f.io.climon_local_trackers_;
                f.server.climon_set_tracking_io(f.io_id, true);
                f.io.tracking_register_key(client.id(), "k", {tracking_clock_commit(), 0});
            }
        }
        deny = test == "oom";
        std::string error;
        count = true;
        const bool moved = f.io.request_client_transfer(&client, f.destination, error);
        count = false;
        uint32_t owner = UINT32_MAX;
        check(command_client_directory_find(client.id(), owner), "directory entry present");
        std::printf("moved=%u owner=%u maps=%zu transfer=%zu new=%zu added=%zu reason=%s\n",
                    moved, owner, maps, transfers, allocations,
                    inbox.mesh_reserved_bytes() - start, error.c_str());
        std::fflush(stdout);
        // The directory names the old owner until the new one has the connection installed.
        check(owner == f.io_id, "directory changed too early");
        if (test != "move" && test != "tracker") {
            check(!moved && client.ifid_thread() == f.io_id && f.io.client_transfers_idle() &&
                  inbox.client_transfers_quiesced() && inbox.mesh_reserved_bytes() == start &&
                  transfers == unsigned(deny),
                  "refusal must precede detach and keep ownership");
        } else {
            check(moved && client.ifid_thread() == f.destination &&
                      f.io.client_find(client.id(), owner) && owner == f.destination,
                  "real idle-client transfer committed");
            check(!inbox.client_transfers_quiesced(), "publication debt visible");
            check(inbox.drain_client_transfers([&](const ClientTransfer& t) {
                check(!inbox.client_transfers_quiesced(), "debt before installation");
                check(t.client == &client && t.source == f.io_id &&
                      command_client_migration_install(t.catalog) &&
                      target.client_routing_install(t.routing, t.client, t.source),
                      "destination installs catalog and route");
            }) == 1, "one transfer");
            check(inbox.client_transfers_quiesced() && transfers == 1 &&
                  inbox.mesh_reserved_bytes() == start + payload, "reserve one destination once");
            check(command_client_directory_find(client.id(), owner) && owner == f.destination,
                  "directory names the new owner");
            if (test == "tracker")
                check(!f.io.climon_track_keys_.contains("k") && f.io.tracking_holds("k") &&
                          target.climon_track_keys_.at("k") == std::vector<uint64_t>{client.id()} &&
                          target.climon_conn_get(&client).tracking_enrolled.contains("k"),
                      "the tracked key moves along and is looked up at both IOs meanwhile");
        }
        command_client_disconnected(&client);
    }

    // O.L07. A shard drain pauses every parser until each worker acknowledges it. A worker inside
    // one long command cannot, so no drain may start meanwhile and an open one must end.
    static void drain() {
        Core::LbFixture<true> f;
        const auto sid = f.sid();
        auto open = [&] {
            f.io.lb_pass_begin();
            return !f.io.lb_parse_paused([] { return uint64_t{1}; });
        };
        std::string error;
        std::optional<Server::ClientWorkScope> command(std::in_place, f.server, 3u);
        check(f.server.handoff_install(sid, f.destination, error), "round beside long command");
        const auto word = f.server.handoff_word();
        check(word.stage() == shard_seal::Stage::Round && open(), "no global pause");
        command.reset();
        check(open() && f.server.handoff_lift(word, shard_seal::Lift::Withdrawn, now_ns()) &&
              !f.server.handoff_word().live() && f.server.worker_of_shard(sid) == f.source &&
              !f.server.lb_deadline_ns() && open(), "withdrawal preserves custody and admission");
    }
};
}

int main(int argc, char** argv) {
    using T = tomo::LbPlannerTest;
    T::check(argc == 2 && tomo::command_registry_init(false), "select one transfer case");
    std::string_view test(argv[1]);
    if (test == "omitted" || test == "zero") T::mesh(test == "zero");
    else if (test == "disabled" || test == "oom" || test == "move" || test == "tracker" ||
             test == "bcast" || test == "monitor" || test == "subscriber") T::move(test);
    else if (test == "drain") T::drain();
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
