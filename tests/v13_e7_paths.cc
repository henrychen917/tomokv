// M.M13 and M.M04. Exercise real reaping, owner dispatch, MULTI queue and
// EXEC admission. A private owner has no listener, worker loop or peers.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include "src/core/ex_loop.h"
#include "v13_local_fixture.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void dispatch(Server& server, const Task& task) {
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &server.thread(0);
        loop.cached_now_ms_ = 1000;
        loop.maxmemory_enabled_ = true;
        Client* seen = nullptr;
        loop.bind_fused_completion(&seen, [](void* context, Client* client) {
            auto& result = *static_cast<Client**>(context);
            data_test::require(!result, "single completion");
            result = client;
        });
        data_test::require(loop.execute(task) && seen == task.client, "owner completion");
    }
};
}  // namespace tomo
using namespace data_test;
namespace {
void recreate(Results& out, bool cut, bool partial) {
    Fixture f;
    const Slice key("k");
    const std::string large(4096, 'v');
    require(f.call({"HSET", "k", "f", large}) == ":1\r\n", "hash");
    if (partial) require(f.call({"HSET", "k", "g", large}) == ":1\r\n", "survivor");
    require(f.call({"HPEXPIRE", "k", "1", "FIELDS", "1", "f"}) == "*1\r\n:1\r\n", "expiry");
    if (cut) f.capture();
    const auto original = f.store.object_bytes();
    f.sh.set_cached_now_ms(1002);
    if (cut) {
        require(f.call({"HGET", "k", "f"}) == "$-1\r\n" && f.store.snapshot_active() &&
                    f.store.object_bytes() == original && f.store.field_expired() == 0,
                "preimage untouched by read");
        f.preimage(key);
    }
    require(f.call({"HSET", "k", "f", "v"}) == ":1\r\n" && f.store.field_expired() == 1,
            "reap and recreate");
    require(f.store.snapshot_active() == cut, "capture state");
    if (cut) f.store.snapshot_cancel();
    require(f.call({"HGET", "k", "f"}) == "$1\r\nv\r\n", "recreated bytes");
    if (partial)
        require(f.call({"HGET", "k", "g"}) == "$4096\r\n" + large + "\r\n", "live field");
    const bool exact = f.store.object_bytes() == kvobj_size(f.lookup(key));
    require(f.call({"DEL", "k"}) == ":1\r\n", "DEL");
    out.check(exact && !f.store.object_bytes(), std::string("M.M13 ") +
              (partial ? "partial" : "last") + " + recreate" + (cut ? " capture" : ""));
}

void gates(Results& out) {
    Server server;
    Config cfg;
    cfg.shards = 1;
    cfg.databases = kSingleDatabase ? 1 : 16;
    cfg.key_lb = cfg.client_lb = cfg.atomic = 0;
    cfg.maxmemory = 1;
    cpu_set_t cpus;
    require(sched_getaffinity(0, sizeof cpus, &cpus) == 0, "affinity");
    int cpu = 0;
    while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &cpus)) ++cpu;
    require(cpu < CPU_SETSIZE, "owner cpu");
    std::string placement = "ifid@" + std::to_string(cpu);
    cfg.place = placement.c_str();
    require(server.prepare_boot(cfg) && server.init(cfg), "private owner");
    command_bind_server(&server);
    command_set_local_context(nullptr, &server.thread(0));
    auto& sh = server.shard(0);
    sh.set_cached_now_ms(1000);
    auto raw = [&](const Args& args) {
        Request r(args);
        r.run(sh);
        return r.reply();
    };
    auto& store = sh.store();
    require(store.configure_maxmemory(true, SIZE_MAX, cfg.maxmemory_policy, 1), "seed budget");
    require(raw({"XADD", "k", "1-0", "f", "v"}) == "$3\r\n1-0\r\n", "stream");
    require(raw({"XGROUP", "CREATE", "k", "g", "0"}) == "+OK\r\n", "group");
    require(raw({"XGROUP", "CREATECONSUMER", "k", "g", "c"}) == ":1\r\n", "consumer");
    require(store.configure_maxmemory(true, cfg.maxmemory, cfg.maxmemory_policy, 1) &&
                !store.budget_admit(Slice("k")), "over budget");
    auto test = [&](const Args& args, bool growth) {
        sh.publish_size();
        Client client{-1};
        client.set_id(1);
        client.set_ifid_thread(0);
        client.set_wb_slot(0);
        Op* op = client.rob().acquire<false>();
        require(op, "ROB");
        for (auto& arg : args) require(op->push_arg(Slice(arg)), "argv");
        op->spec = command_lookup(op->cmd_name());
        require(op->spec && op->arg(op->spec->first_key) == Slice("k"), "key");
        op->hash = FlatStore::hash_key(Slice("k"));
        op->shard = 0;
        MultiSession session;
        auto& queued = session.queue.emplace_back();
        require(queued_copy(*op, queued), "queue copy");
        const bool queue = multi_queue_oom(server, session, *op, 0);
        bool admitted;
        const bool exec = multi_exec_oom(server, session, 0, admitted);
        const auto before = raw({"DUMP", "k"});
        require(before.starts_with("$") && !before.starts_with("$-"), "DUMP");
        const auto charge = store.accounted_bytes();
        Task task{&client, client.rob().dispatch_id(), 0, nullptr};
        client.rob().publish();
        CoreConcurrencyTest::dispatch(server, task);
        const std::string result(op->reply.data(), op->reply.size());
        const bool same = store.accounted_bytes() == charge && raw({"DUMP", "k"}) == before;
        const auto label = args[0] == "XGROUP" ? args[1] : args[0];
        std::printf("  queue-denied=%d exec-denied=%d same=%d reply=%s", queue, exec, same,
                    result.c_str());
        out.check(queue == growth && exec == growth &&
                      (growth ? result.starts_with("-OOM") && same : result[0] == ':' && !same),
                  "M.M04 " + label);
    };
    test({"XGROUP", "CREATE", "k", "extra", "0"}, true);
    test({"XGROUP", "CREATECONSUMER", "k", "g", "other"}, true);
    test({"XSETID", "k", "2-0"}, true);
    test({"XGROUP", "DELCONSUMER", "k", "g", "c"}, false);
    test({"XGROUP", "DESTROY", "k", "g"}, false);
    command_set_local_context(nullptr, nullptr);
    command_bind_server(nullptr);
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Results out;
    for (bool cut : {false, true})
        for (bool partial : {false, true}) recreate(out, cut, partial);
    gates(out);
    return out.finish();
}
