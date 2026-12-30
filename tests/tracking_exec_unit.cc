// Serverless notification retirement through the real script, tracking and chain paths.
#include "netcmd_unit.h"
#include "src/core/io_loop.h"
#include "src/cmd/notify_batch.h"

static size_t comparisons;
static bool counting;
extern "C" int __real_memcmp(const void*, const void*, size_t);
extern "C" int __wrap_memcmp(const void* a, const void* b, size_t n) {
    if (counting) ++comparisons;
    return __real_memcmp(a, b, n);
}

// One-shot failures at the real keyless and remote allocation sites.
long netcmd_fail_after = -1;
size_t netcmd_fail_size = 0;
unsigned netcmd_allocations = 0, netcmd_failures = 0;
extern "C" void* real_new(size_t) asm("__real__Znwm");
extern "C" void* fault_new(size_t) asm("__wrap__Znwm");
extern "C" void* fault_new(size_t size) {
    if (netcmd_fail_after >= 0 && (!netcmd_fail_size || size == netcmd_fail_size) && !netcmd_fail_after--) {
        ++netcmd_failures;
        throw std::bad_alloc();
    }
    return real_new(size);
}

namespace tomo {
// Exercise the actual EXEC child assignment in both the packed and tuple builds.
static auto child_order(size_t index) {
    struct Command {
        // As in src/cmd/multi.inc:
        uint64_t notify_order_base = 0;
        // (tests/source_excerpts.py compares)
    } value;
    auto* command = &value;
    struct State { std::vector<bool> commands; } state;
    state.commands.resize(index);
    // As in src/cmd/multi.inc:
    command->notify_order_base = state.commands.size();
    // (tests/source_excerpts.py compares)
    return command->notify_order_base;
}

struct NetcmdRegression {
    Server server;
    ThreadCtx self;
    IoLoop loop;
    Client client{-1};
    Client target{-1};
    Client* receiver = &client;
    Shard& shard;
    IoLoop::ClimonConn& state;
    Op carrier;

    NetcmdRegression()
        : shard(*server.shards_.emplace_back(std::make_unique<Shard>())),
          state(loop.climon_conn_[1]) {
        shard.init_private(&server, 0, {}, {});
        server.router_.build_uniform(1);
        self.init(0, Role::Ifid, 1, 0);
        loop.srv_ = &server;
        loop.self_ = &self;
        client.set_id(1);
        client.set_resp3(true);
        client.set_ifid_thread(0);
        state.client = &client;
        state.tracking_on = true;
        server.climon_set_tracking_io(0, true);
        shard.set_notify_mask(NOTIFY_TRACKING);
        args(carrier, {"EXEC"});
    }
    void redirect() {
        client.set_resp3(false);
        target.set_id(3);
        target.set_ifid_thread(0);
        target.set_resp3(false);
        target.set_subscriber_mode(true);
        // What a subscriber may buffer is read from the live configuration of its IO.
        server.live_config_version_.store(2);
        server.live_config_mailboxes_ = std::make_unique<LiveConfigMailbox[]>(1);
        server.live_config_mailboxes_[0].init(server.capture_live_config(2));
        command_client_directory_add(&target, 0);
        loop.climon_conn_[target.id()].client = &target;
        state.redirect = target.id();
        receiver = &target;
    }
    ~NetcmdRegression() {
        if (state.redirect) command_client_directory_remove(target.id());
        notify_execute_leave(shard);
        notify_discard_batch(notify_take_batch(carrier));
    }
    void run_script(std::string_view which) {
        const bool fcall = which == "fcall";
        const bool later = which == "later";
        const bool first = which == "first";
        if (fcall) {
            const std::string reply = execute(shard, {"FUNCTION", "LOAD", "REPLACE",
                "#!lua name=t\nredis.register_function('replacekey', function(keys,args) "
                "redis.call('set',keys[1],'v') return redis.call('get',keys[1]) end)"});
            check(reply.find("t\r\n") != std::string::npos, "load function");
        }
        Op earlier, script;
        args(earlier, {"GET", "k"});
        if (fcall) args(script, {"FCALL", "replacekey", "1", "k"});
        else if (first)
            args(script, {"EVAL", "redis.call('get',KEYS[1]) redis.call('set',KEYS[1],'v') "
                                   "return redis.call('get',KEYS[1])", "1", "k"});
        else args(script, {"EVAL", "redis.call('set',KEYS[1],'v') return redis.call('get',KEYS[1])", "1", "k"});
        script.spec = command_notify_variant(script.spec);
        if (!first) loop.tracking_register_read(&client, state, earlier);
        loop.tracking_register_read(&client, state, script);
        const auto order = child_order(later ? 2 : 1);
        notify_execute_enter(shard, carrier, script, order);
        script.spec->handler(shard, script);
        const std::string reply(script.reply.data(), script.reply.size());
        if (reply != "$1\r\nv\r\n") std::fprintf(stderr, "script reply %s\n", reply.c_str());
        check(reply == "$1\r\nv\r\n", "real script executed both nested calls");
        const bool restored = shard.notify_order_base() == order && shard.notify_source() == &script;
        notify_execute_leave(shard);
        std::unique_ptr<NotifyBatch> batch(notify_take_batch(carrier));
        check(batch && batch->tracking_stamp && batch->total, "script wrote a tracked key");
        if (!first)
            loop.tracking_retire_exec_read(client, earlier, batch.get(), child_order(0), true);
        notify_tracking_multi_writes(loop, batch.get(), client.id(), order);
        loop.tracking_retire_exec_read(client, script, batch.get(), order, true);
        std::printf("restored=%u invalidation=%zu enrolled=%zu\n", restored,
                    receiver->fill_buf().size(), state.tracking_enrolled.size());
        check(receiver->fill_buf().size(), "later write must invalidate the intermediate read");
        check(restored, "nested script lost its parent position");
        check(state.tracking_enrolled.count("k") == !first, "first script read controls enrollment");
        if (!first) external();
    }

    void external() {
        receiver->fill_buf().clear();
        loop.tracking_broadcast_keys({"k"}, 2, tracking_clock_commit());
        check(receiver->fill_buf().size() && !state.tracking_enrolled.count("k"),
              "foreign write must still invalidate the final enrollment");
    }

    void wide(unsigned child, unsigned argument) {
        Op command;
        args(command, {"MSET", "x", "1"});
        while (command.argc() < argument) check(command.push_arg(Slice("x")), "wide argv");
        check(command.push_arg(Slice("k")), "last key");
        const auto order = child_order(child);
        notify_execute_enter(shard, carrier, command, order);
        check(notify_record(shard, command, NOTIFY_STRING, NotifyEventId::Set, command.arg(argument)),
              "wide write recorded");
        notify_execute_leave(shard);
        std::unique_ptr<NotifyBatch> batch(notify_take_batch(carrier));
        check(batch && batch->total == 1 && batch->tracking_stamp, "one wide write");
        const auto cert = notify_tracking_read_stamp(batch.get(), Slice("k"), order);
        const auto earlier = notify_tracking_read_stamp(batch.get(), Slice("k"), child_order(child - 1));
        auto chain = notify_tracking_multi_chain(batch.get(), client.id(), order);
        std::printf("child=%u arg=%u own=%lu preceding=%lu selected=%d\n",
                    child, argument, cert, earlier, !!chain);
        check(!earlier && cert == batch->tracking_stamp, "child interval or argument aliased");
        check(chain && chain->tracking_keys.size() == 1 && chain->tracking_keys[0].value == "k" &&
              !notify_tracking_multi_chain(batch.get(), client.id(), order), "strict selects exactly once");
        check(child_order(65536) != child_order(0), "ordinal 65536 aliases ordinal zero");
    }

    void ties() {
        auto& other = *server.shards_.emplace_back(std::make_unique<Shard>());
        other.init_private(&server, 1, {}, {});
        other.set_notify_mask(NOTIFY_TRACKING);
        Op command;
        args(command, {"SET", "x", "v"});
        // Emit in reverse fragment order. Neither key is in argv. The two
        // records on each fragment tie on every component before sequence.
        for (auto* owner : {&other, &shard}) {
            notify_execute_enter(*owner, carrier, command, child_order(1));
            for (auto* key : {"a", "b"}) {
                const auto name = std::to_string(owner->id()) + key;
                check(notify_record(*owner, command, NOTIFY_STRING, NotifyEventId::Set,
                                    Slice(name.data(), name.size())), "fragment key");
            }
            notify_execute_leave(*owner);
        }
        std::unique_ptr<NotifyBatch> batch(notify_take_batch(carrier));
        auto chain = notify_tracking_multi_chain(batch.get(), client.id(), child_order(1));
        check(chain && chain->tracking_keys.size() == 4, "four tied records");
        unsigned i = 0;
        for (auto* key : {"0a", "0b", "1a", "1b"})
            check(chain->tracking_keys[i++].value == key, "join depends on owner arrival order");
    }

    void expiry(const char* verb) {
        state.noloop = true;
        Op read;
        args(read, {verb, "k"});
        loop.tracking_register_read(&client, state, read);
        tracking_observe_read(shard, read);
        notify_execute_enter(shard, read, read);
        notify_flat_emit(&shard, NOTIFY_EXPIRED, NotifyEventId::Expired, read.arg(1));
        notify_execute_leave(shard);
        notify_tracking_commit(read);
        loop.tracking_retire_read(client, read);
        std::unique_ptr<NotifyBatch> batch(notify_take_batch(read));
        check(batch && batch->physical == 1, "one actual physical receipt");
        loop.tracking_broadcast_keys({"k"}, client.id(), batch->tracking_stamp);
        check(!receiver->fill_buf().size(), "NOLOOP suppresses own expiry push");
        check(state.tracking_enrolled.count("k"), "own expiry erased the fresh nil read");
        external();
    }

    size_t distinct(unsigned n) {
        std::vector<std::string> keys;
        keys.reserve(n);
        Op read;
        args(read, {"MGET", "first"});
        for (unsigned i = 0; i < n; ++i) {
            auto& name = keys.emplace_back(std::to_string(i));
            name.insert(0, std::numeric_limits<unsigned>::digits10 - name.size(), '0');
            check(read.push_arg(Slice(name.data(), name.size())), "wide MGET");
        }
        check(read.push_arg(read.arg(1)), "duplicate");
        comparisons = 0;
        counting = true;
        loop.tracking_register_read(&client, state, read);
        counting = false;
        const auto count = comparisons;
        const auto& receipt = *state.tracking_reads.at(&read);
        check(receipt.keys.size() == n + 1 && receipt.keys.front().name() == "first" &&
              receipt.keys.back().name() == keys.back(), "stable distinct registration");
        loop.tracking_retire_exec_read(client, read, nullptr, 0, false);
        check(state.tracking_pending.empty(), "pending obligations retracted");
        return count;
    }

    void scaling() {
        constexpr unsigned n = 256;
        const auto a = distinct(n);
        const auto b = distinct(n * 2);
        std::printf("registration comparisons %zu -> %zu\n", a, b);
        check(a && b && b < n * (n - 1) / 2, "2N registration visits even N all-pairs comparisons");
    }

    void retry() {
        const_cast<std::vector<uint32_t>&>(server.placement().ifid_threads()) = {0};
        auto& slot = shard.notify_state_slot();
        slot = std::make_unique<NotifyShardState>();
        auto& event = slot->keyless.emplace_back();
        event.routes = NOTIFY_KEYEVENT;
        event.key = "k";
        const auto dropped = server.notify_events_dropped();
        fault(0);  // the chain is the first thing it needs
        const auto work = notify_ex_pass_entry(server, shard, 0, self, loop.ring_, self.sig());
        check(netcmd_failures == 1 && !work && slot->keyless.size() == 1, "retained failed attempt");
        check(server.notify_events_dropped() == dropped && !server.pubsub_inflight(),
              "retained keyless event counted as lost");
    }

    void remote() {
        // The test owns this placement. No threads run until after construction.
        const_cast<std::vector<uint32_t>&>(server.placement().ifid_threads()) = {0, 1};
        server.climon_set_tracking_io(1, true);
        Op read;
        args(read, {"GET", "k"});
        loop.tracking_register_read(&client, state, read);
        fault(1, sizeof(PubSubEventItem)); // local vector succeeds, peer copy fails
        try {
            loop.tracking_broadcast_keys({"k"}, 2, tracking_clock_commit());
        } catch (const std::bad_alloc&) {}
        check(netcmd_failures == 1, "failed remote payload copy");
        std::printf("unposted event count %lu\n", server.pubsub_inflight());
        check(!server.pubsub_inflight(), "unposted tracking event leaked an inflight reference");
    }

    void monitor(unsigned n, bool nested) {
        for (unsigned i = 0; i < n; ++i)
            state.monitor_pending.push_back({0, 0, false, i, std::string(64, 'a')});
        state.monitor_pending.push_back({1, 0, false, 0, "tail"});
        auto* last = &state.monitor_pending.back();
        if (nested) {
            std::vector<MonitorScriptLine> lines{{0, "nested"}};
            loop.climon_monitor_script_deliver(client.id(), lines);
        } else loop.climon_monitor_flush(state, 0);
        check(state.monitor_pending.size() == 1 && state.monitor_pending.front().line == "tail",
              "drained exactly the captured prefix");
        check(last == &state.monitor_pending.front(), "MONITOR drain relocated the surviving tail");
    }
};
}

int main(int argc, char** argv) {
    check(tomo::command_registry_init(false), "registry");
    if (argc < 2) return 2;
    auto f = std::make_unique<tomo::NetcmdRegression>();
    if (std::string_view(argv[argc - 1]) == "resp2") {
        f->redirect();
        --argc;
    }
    std::string_view test(argv[1]);
    if (test == "wide" && argc == 4) f->wide(std::stoul(argv[2]), std::stoul(argv[3]));
    else if (test == "eval" || test == "fcall" || test == "later" || test == "first")
        f->run_script(test);
    else if (test == "expiry" && argc == 3) f->expiry(argv[2]);
    else if (test == "scaling") f->scaling();
    else if (test == "retry") f->retry();
    else if (test == "ties") f->ties();
    else if (test == "remote") f->remote();
    else if (test == "monitor" && argc == 4) f->monitor(std::stoul(argv[2]), std::string_view(argv[3]) == "nested");
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
