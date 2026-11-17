// Real configuration, command, snapshot capture/load and AOF replay; no workers/listeners.
#include "src/core/server.h"
#include "src/cmd/server_tail.cc"
#include <fstream>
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
    for (auto mode : {ThreadMode::Split, ThreadMode::Fused}) {
        Config cfg;
        ConfigParseState parse;
        need(parse_config_args({"--embed-budget", "0"}, cfg, parse, 2, "unit") == kConfigParsed &&
             cfg.embed_budget == 0, "boot parser");
        for (const char* bad : {"-1", "101", "1x", "", "4294967296"}) {
            Config invalid;
            ConfigParseState st;
            need(parse_config_args({"--embed-budget", bad}, invalid, st, 2, "invalid") == kConfigError,
                 "invalid boot budget");
        }
        cfg.thread_mode = mode;
        cfg.shards = 4;
        if (mode == ThreadMode::Split) cfg.even_ifid = cfg.even_ex = 1;
        cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.enable_debug_command = DebugCommandMode::Yes;
        char path[] = "build/embedbudget-config-XXXXXX";
        int fd = mkstemp(path); need(fd >= 0, "temporary config"); close(fd);
        cfg.conf_path = path;
        Server server;
        need(server.prepare_boot(cfg) && server.init(cfg), "private state");
        command_bind_server(&server);
        const std::string value(512, 'v');
        for (unsigned sid = 0; sid < server.nshards(); ++sid) {
            auto& sh = server.shard(sid);
            need(sh.store().embed_budget_percent() == 0, "boot budget on every shard");
            need(command(sh, {"SET", "0123456789abcdef", value}) == "+OK\r\n", "initial SET");
            auto* old = sh.store().find(FlatStore::hash_key(Slice("0123456789abcdef")), Slice("0123456789abcdef"));
            need(old && old->encoding() == Enc::Extern, "boot encoding");
            need(command(sh, {"CONFIG", "SET", "embed-budget", "50"}).empty(), "owner live config");
            need(old->encoding() == Enc::Extern, "existing object unchanged");
            // A different length/class forces construction through the real SET handler.
            need(command(sh, {"SET", "0123456789abcdef", std::string(640, 'x')}) == "+OK\r\n", "live SET");
            auto* next = sh.store().find(FlatStore::hash_key(Slice("0123456789abcdef")), Slice("0123456789abcdef"));
            need(next && next->encoding() == Enc::Raw, "live encoding");
        }
        for (const char* bad : {"-1", "101", "junk"}) {
            need(command(server.shard(0), {"CONFIG", "SET", "embed-budget", bad}).starts_with("-ERR"),
                 "invalid live budget rejected");
            need(server.shard(0).store().embed_budget_percent() == 50, "invalid update retains budget");
        }
        need(command(server.shard(0), {"CONFIG", "GET", "embed-budget"}).find("$2\r\n50\r\n") != std::string::npos,
             "CONFIG GET live budget");
        need(command(server.shard(0), {"INFO", "SERVER"}).find("embed_budget_shard_3:50") != std::string::npos,
             "INFO effective budget");
        need(command(server.shard(0), {"DEBUG", "EMBED-FIT", "STATE"}).find("budget_percent 50") != std::string::npos,
             "DEBUG effective budget");
        std::string error;
        need(config_rewrite(error), "rewrite");
        std::vector<std::string> loaded;
        std::vector<size_t> ends;
        need(load_conf_file(path, loaded, &ends), "load rewritten file");
        Config reparsed;
        ConfigParseState st;
        need(parse_config_file(loaded, ends, reparsed, st, "rewrite") == kConfigParsed && reparsed.embed_budget == 50,
             "rewrite budget round trip");
        unlink(path);
        for (unsigned percent : {0u, 50u}) {
            for (unsigned sid = 0; sid < server.nshards(); ++sid) {
                auto& sh = server.shard(sid);
                sh.store().clear();
                need(command(sh, {"CONFIG", "SET", "embed-budget", std::to_string(percent)}).empty(), "roundtrip budget");
            }
            for (unsigned sid = 0; sid < server.nshards(); ++sid) {
                auto& sh = server.shard(sid);
                const Slice append_key("append-key-00000");
                need(command(sh, {"SET", "append-key-00000", std::string(192, 'a')}) == "+OK\r\n", "APPEND fixture");
                need(command(sh, {"APPEND", "append-key-00000", std::string(320, 'b')}) == ":512\r\n", "APPEND rebuild");
                auto* appended = sh.store().find(FlatStore::hash_key(append_key), append_key);
                need(appended && (appended->encoding() == Enc::Raw) == (percent == 50), "APPEND budget");
                const Slice range_key("range-key-000000");
                need(command(sh, {"SETRANGE", "range-key-000000", "0", value}) == ":512\r\n", "SETRANGE rebuild");
                auto* ranged = sh.store().find(FlatStore::hash_key(range_key), range_key);
                need(ranged && (ranged->encoding() == Enc::Raw) == (percent == 50), "SETRANGE budget");
                sh.store().clear();
            }
            // One key routed into its real shard; native snapshot capture retains encoding.
            const Slice key("0123456789abcdef");
            const auto hash = FlatStore::hash_key(key);
            const auto sid = server.router().shard_of(hash);
            auto& store = server.shard(sid).store();
            need(command(server.shard(sid), {"SET", std::string(key.p, key.n), value}) == "+OK\r\n", "roundtrip SET");
            const auto encoding = store.find(hash, key)->encoding();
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
            // Under a memory limit, as each owner applies it to its stores (refresh_live_config),
            // the real handlers and the load paths build the v1.0 layout whatever the budget and
            // whatever encoding the snapshot or the AOF record carries (Raw at budget 50).
            for (unsigned s = 0; s < server.nshards(); ++s)
                need(server.shard(s).configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5),
                     "owner applies the limit");
            store.clear();
            need(snapshot_load_shard(snapshot, server, server.shard(sid), error), "limited snapshot load");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == Enc::Extern &&
                 store.find(hash, key)->str_value() == Slice(value), "maxmemory snapshot load is external");
            store.clear();
            need(aof_load_shard(aof, server, server.shard(sid), error), "limited AOF replay");
            need(store.find(hash, key) && store.find(hash, key)->encoding() == Enc::Extern &&
                 store.find(hash, key)->str_value() == Slice(value), "maxmemory AOF replay is external");
            store.clear();
            for (unsigned s = 0; s < server.nshards(); ++s) {
                auto& sh = server.shard(s);
                const Slice set_key("0123456789abcdef"), append_key("append-key-00000"),
                    range_key("range-key-000000");
                need(command(sh, {"SET", "0123456789abcdef", value}) == "+OK\r\n", "limited SET");
                auto* set = sh.store().find(FlatStore::hash_key(set_key), set_key);
                need(set && set->encoding() == Enc::Extern, "maxmemory SET is external");
                need(command(sh, {"SET", "append-key-00000", std::string(192, 'a')}) == "+OK\r\n",
                     "limited APPEND fixture");
                need(command(sh, {"APPEND", "append-key-00000", std::string(320, 'b')}) == ":512\r\n",
                     "limited APPEND");
                auto* appended = sh.store().find(FlatStore::hash_key(append_key), append_key);
                need(appended && appended->encoding() == Enc::Extern, "maxmemory APPEND is external");
                need(command(sh, {"SETRANGE", "range-key-000000", "0", value}) == ":512\r\n",
                     "limited SETRANGE");
                auto* ranged = sh.store().find(FlatStore::hash_key(range_key), range_key);
                need(ranged && ranged->encoding() == Enc::Extern, "maxmemory SETRANGE is external");
                sh.store().clear();
                need(server.shard(s).configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5),
                     "owner removes the limit");
            }
        }
        command_bind_server(nullptr);
    }
    std::puts("embedbudget-config: PASS");
}
