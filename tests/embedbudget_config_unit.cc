// Real configuration, command, snapshot capture/load and AOF replay; no workers/listeners.
#include "src/core/server.h"
#include "src/cmd/server_tail.cc"
using namespace tomo;
static void need(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL embedbudget-config: %s\n", why); std::exit(1); }
}
static std::string command(Shard& shard, std::initializer_list<std::string> values) {
    Op op;
    for (const auto& v : values) need(op.push_arg(Slice(v)), "arguments");
    op.spec = command_lookup(op.cmd_name());
    need(op.spec, "command exists");
    if (op.spec->first_key > 0) op.hash = FlatStore::hash_key(op.arg(op.spec->first_key));
    op.shard = shard.id();
    op.spec->handler(shard, op);
    return {op.reply.data(), op.reply.size()};
}
int main() {
    need(command_registry_init(false), "registry");
    for (const char* bad : {"0", "25", "50", "100", "-1", "101", "1x", "", "4294967296"}) {
        Config invalid;
        ConfigParseState st;
        need(parse_config_args({"--embed-budget", bad}, invalid, st, 2, "invalid") == kConfigError,
             "retired boot override");
    }
    for (bool small : {false, true}) {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.enable_debug_command = DebugCommandMode::Yes;
        cfg.save.clear();
        char path[] = "build/embedbudget-config-XXXXXX";
        int fd = mkstemp(path);
        need(fd >= 0, "temporary config");
        close(fd);
        cfg.conf_path = path;
        Server server;
        need(server.prepare_boot(cfg) && server.init(cfg), "private state");
        command_bind_server(&server);
        auto& first = server.shard(0);
        need(command(first, {"CONFIG", "GET", "embed-budget"}) == "*0\r\n", "no live override");
        for (const char* bad : {"0", "25", "50", "100", "-1", "101", "junk"})
            need(command(first, {"CONFIG", "SET", "embed-budget", bad}).starts_with("-ERR"),
                 "retired live override rejected");
        const auto info = command(first, {"INFO", "SERVER"});
        const auto expected = small ? Enc::Raw : Enc::Extern;
        need(info.find("inline_boot_") == std::string::npos &&
             info.find("inline_header_") == std::string::npos &&
             info.find("embed_budget_") == std::string::npos, "no stale probe telemetry");
        const auto debug = command(first, {"DEBUG", "EMBED-FIT", "STATE"});
        need(debug.find("shard 15 external ") != std::string::npos &&
                 debug.find("budget_percent") == std::string::npos, "DEBUG physical counters");
        std::string error;
        need(config_rewrite(error), "rewrite");
        std::vector<std::string> loaded;
        std::vector<size_t> ends;
        need(load_conf_file(path, loaded, &ends), "load rewritten file");
        Config reparsed;
        ConfigParseState st;
        need(parse_config_file(loaded, ends, reparsed, st, "rewrite") == kConfigParsed &&
                 std::find(loaded.begin(), loaded.end(), "--embed-budget") == loaded.end(),
             "rewrite omits removed directive");
        unlink(path);

        const std::string value(small ? 64 : 1025, 'v');
        const auto length = ":" + std::to_string(value.size()) + "\r\n";
        for (bool limited : {false, true}) {
            for (unsigned sid = 0; sid < server.nshards(); ++sid) {
                auto& sh = server.shard(sid);
                auto& s = sh.store();
                s.clear();
                need(sh.configure_maxmemory(limited, limited ? 1u << 30 : 0,
                                             MaxmemoryPolicy::AllKeysLru, 5), "owner applies limit");
                const auto check = [&](Slice key, Enc want) {
                    auto* object = s.find(FlatStore::hash_key(key), key);
                    need(object && object->encoding() == want && object->str_value() == Slice(value),
                         "handler bytes and physical encoding on each owner");
                };
                need(command(sh, {"SET", "0123456789abcdef", value}) == "+OK\r\n", "owner SET");
                check(Slice("0123456789abcdef"), expected);
                need(command(sh, {"SET", "append-key-00000", std::string(16, 'v')}) == "+OK\r\n",
                     "APPEND seed");
                need(command(sh, {"APPEND", "append-key-00000", std::string(value.size() - 16, 'v')}) == length,
                     "APPEND rebuild");
                check(Slice("append-key-00000"), Enc::Extern);
                need(command(sh, {"SETRANGE", "range-key-000000", "0", value}) == length,
                     "SETRANGE rebuild");
                check(Slice("range-key-000000"), Enc::Extern);
                s.clear();
            }
            // One key routed into its real shard, then captured and replayed through both loaders.
            const Slice key("0123456789abcdef");
            const auto hash = FlatStore::hash_key(key);
            const auto sid = server.router().shard_of(hash);
            auto& store = server.shard(sid).store();
            need(command(server.shard(sid), {"SET", std::string(key.p, key.n), value}) == "+OK\r\n", "roundtrip SET");
            const auto encoding = store.find(hash, key)->encoding();
            need(encoding == expected, "roundtrip source encoding");
            SnapshotLoadPlan snapshot;
            snapshot.shard_count = server.nshards();
            snapshot.sections.resize(server.nshards());
            snapshot.database_map = server.databases().capture();
            const auto cut = now_realtime_ms();
            auto prepared = store.snapshot_prepare(1, cut);
            for (unsigned pass = 0; prepared == FlatStore::SnapshotWriteResult::Pending && pass < 10000; ++pass) prepared = store.snapshot_prepare(1, cut);
            need(prepared == FlatStore::SnapshotWriteResult::Ready && store.snapshot_mark(sid, cut), "snapshot prepare");
            for (unsigned pass = 0; store.snapshot_active() && pass < 10000; ++pass) {
                store.snapshot_progress(65536, 65536);
                if (auto chunk = store.snapshot_take_chunk()) {
                    snapshot.sections[sid].insert(snapshot.sections[sid].end(), chunk->bytes.begin(), chunk->bytes.end());
                    store.snapshot_handoff_complete();
                }
            }
            need(!store.snapshot_active() && !store.snapshot_failed() && !snapshot.sections[sid].empty(), "snapshot capture");
            store.clear();
            need(snapshot_load_shard(snapshot, server, server.shard(sid), error), "snapshot load");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == encoding &&
                 store.find(hash, key)->str_value() == Slice(value), "snapshot encoding and bytes");
            AofReplayPlan aof;
            aof.shard_count = server.nshards();
            aof.sections.resize(server.nshards());
            auto& record = aof.sections[sid];
            record.resize(40 + key.n + value.size());
            snapshot_put_u32(record.data(), 0x43524f41);
            record[4] = static_cast<uint8_t>(AofRecordKind::Put);
            record[5] = static_cast<uint8_t>(Type::String);
            record[6] = static_cast<uint8_t>(encoding); record[7] = 1;
            snapshot_put_u32(record.data() + 8, key.n);
            snapshot_put_u32(record.data() + 12, 40);
            snapshot_put_u64(record.data() + 16, value.size());
            snapshot_put_u64(record.data() + 24, uint64_t(-1));
            memcpy(record.data() + 40, key.p, key.n);
            memcpy(record.data() + 40 + key.n, value.data(), value.size());
            store.clear();
            need(aof_load_shard(aof, server, server.shard(sid), error), "AOF replay");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == encoding &&
                 store.find(hash, key)->str_value() == Slice(value), "AOF encoding and bytes");
            // Old files can carry a different representation for the
            // same bytes. Both loaders must apply the current rule.
            store.clear();
            const auto old = small ? Enc::Extern : Enc::Raw;
            auto& image = snapshot.sections[sid];
            need(image.size() == 32 + key.n + value.size(), "one snapshot record");
            image[5] = static_cast<uint8_t>(old);
            record[6] = static_cast<uint8_t>(old);
            need(snapshot_load_shard(snapshot, server, server.shard(sid), error), "older snapshot layout");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == expected &&
                 store.find(hash, key)->str_value() == Slice(value), "snapshot repriced");
            store.clear();
            need(aof_load_shard(aof, server, server.shard(sid), error), "older AOF layout");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == expected &&
                 store.find(hash, key)->str_value() == Slice(value), "AOF repriced");
            store.clear();
        }
        command_bind_server(nullptr);
    }
    std::puts("embedbudget-config: PASS");
}
