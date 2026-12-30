// Finite cold-path checks. No listeners, workers, or kernel io_uring.
#include "src/core/server.h"
#include "src/net/uring_boot.h"
#include "src/cmd/server_tail.cc"
#include <fstream>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
using namespace tomo;
static void need(bool b, const char* why) {
    if (!b) { std::fprintf(stderr, "FAIL fixpack: %s\n", why); std::exit(1); }
}
static int advice_error;
extern "C" int __wrap_madvise(void*, size_t, int advice) {
    need(advice == MADV_NOHUGEPAGE, "advice seam");
    errno = advice_error;
    return advice_error ? -1 : 0;
}
static int run() {
    need(lazy_mapping_advice_refused.load() == 0, "advice diagnostic initially clear");
    { auto normal = make_lazy_array<uint64_t>(512); normal[0] = 7;
      need(normal[0] == 7, "ordinary mapping usable"); }
    for (int error : {EINVAL, ENOSYS}) {
        advice_error = error;
        auto array = make_lazy_array<uint64_t>(512);
        array[511] = 42;
        need(array[511] == 42 && lazy_mapping_advice_refused.load() == 1,
             "refused advice retains usable mapping and diagnostic");
    }
    for (int error : {EPERM, ENOMEM}) {
        advice_error = error;
        need(!lazy_mapping(4096), "other advice errors remain fatal");
    }
    advice_error = 0;
    Config bind;
    ConfigParseState bind_state;
    bind_state.quiet_compatibility_warnings = true;
    need(parse_config_args({"--bind", "*", "-::*"}, bind, bind_state, 1, "fixpack") == kConfigParsed,
         "optional IPv6 wildcard skipped with IPv4 wildcard retained");
    need(bind.process_config_id && process_config_values.at(bind.process_config_id - 1).skipped_ipv6_binds == 1,
         "IPv6 wildcard skip counted");
    Config cfg;
    cfg.shards = 1;

    cfg.key_lb = cfg.client_lb = 0;
    char path[] = "build/fixpack-config-XXXXXX";
    int fd = mkstemp(path); need(fd >= 0, "temporary config"); close(fd);
    for (const char* directive : {"rename-command CONFIG \"\"\n", "loadmodule /missing/module.so arg\n"}) {
        { std::ofstream file(path); file << directive; }
        std::vector<std::string> args;
        need(load_conf_file(path, args), "unsupported directive reaches argument parser");
        std::vector<const char*> argv;
        for (const auto& arg : args) argv.push_back(arg.c_str());
        Config refused;
        ConfigParseState state;
        FILE* diagnostics = tmpfile();
        need(diagnostics != nullptr, "refusal diagnostics");
        need(parse_config_args(argv, refused, state, 1, "fixpack", nullptr, diagnostics) == kConfigError,
             "unsupported directive refused");
        rewind(diagnostics);
        char message[512]{};
        need(fread(message, 1, sizeof(message) - 1, diagnostics) > 0 &&
             std::string(message).find("is unsupported:") != std::string::npos,
             "specific unsupported directive diagnostic");
        fclose(diagnostics);
    }
    { std::ofstream file(path); }
    cfg.conf_path = path;
    cfg_process_sidecar(cfg).configured_uring_fallback = true;
    cfg.net_io = NetIoEngine::Epoll; // effective engine after the real reservation failure below
    const int oom = cfg_process_find(Slice("oom-score-adj-values"));
    std::string normalized, error;
    need(cfg_process_normalize(oom, Slice("0\n200\n800"), normalized, error), "runtime LF accepted");
    cfg_process_store(cfg, oom, normalized);
    need(command_registry_init(false), "command registry");
    Server server;
    need(server.prepare_boot(cfg) && server.init(cfg), "private server state");
    command_bind_server(&server);
    g_ring_test_fail = -1;
    unsigned worker; const char* role;
    need(!ring_reserve_boot(1, worker, role), "forced ring fallback");
    need(config_rewrite(error), "rewrite after fallback");
#ifndef TOMO_FIXPACK_REWRITE_CONTROL
    need(config_rewrite_normalized_values() > 0, "rewrite normalization counted");
#endif
    std::ifstream input(path);
    std::string body((std::istreambuf_iterator<char>(input)), {});
    need(body.find("net-io uring\n") != std::string::npos, "configured engine survives fallback rewrite");
    std::vector<std::string> loaded;
    need(load_conf_file(path, loaded), "LF rewrite reloads");
    auto pos = std::find(loaded.begin(), loaded.end(), "--oom-score-adj-values");
    need(pos != loaded.end() && *(pos + 1) == "0" && *(pos + 2) == "200" && *(pos + 3) == "800",
         "multi-token round trip");
    unlink(path);
    // Exercise the serializer used by all single-token options and each multi-token word.
    for (const std::string value : {"a b", "a\"b", "#hash", "a\tb", "a\nb"}) {
        // Process options with three arguments may contain arbitrary quoted tokens.
        std::string encoded = "\"";
        for (unsigned char c : value) {
            if (c == '"' || c == '\\') encoded += '\\';
            encoded += c;
        }
        encoded += "\" 200 800";
        need(cfg_process_normalize(oom, Slice(encoded), normalized, error), "quoted process tokens");
        Config round = cfg;
        cfg_process_store(round, oom, normalized);
        command_bind_server(&server);
        // cfg sidecar is deliberately shared by Config copies, like the production snapshot.
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600); need(fd >= 0, "round source"); close(fd);
        need(config_rewrite(error), "special token rewrite");
        loaded.clear(); need(load_conf_file(path, loaded), "special token reload");
        pos = std::find(loaded.begin(), loaded.end(), "--oom-score-adj-values");
        need(pos != loaded.end() && *(pos + 1) == value, "special token bytes preserved");
        unlink(path);
    }
    cfg_process_sidecar(cfg).configured_uring_fallback = false;
    command_bind_server(&server);
    std::vector<std::pair<std::string, std::string>> options;
    command_config_snapshot(options);
    need(std::find(options.begin(), options.end(), std::pair<std::string, std::string>{"net-io", "epoll"}) != options.end(),
         "explicit epoll remains configured epoll");
    auto& store = server.shard(0).store();
    const Slice key("s:embed256");
    const auto hash = FlatStore::hash_key(key);
    for (bool pressure : {false, true})
        for (uint32_t n : {1u, 200u, 256u, 512u, 1024u, 1025u}) {
            store.clear();
            store.configure_maxmemory(pressure, 0, MaxmemoryPolicy::NoEviction, 5);
            // Match embedfit: retain pressure for representation selection while
            // lifting admission, so this test measures construction rather than eviction.
            if (pressure) store.script_exchange_memory_limit(UINT64_MAX);
            const std::string bytes(n, 'v');
            auto* direct = store.make_set_string(key, Slice(bytes));
            need(direct && store.insert(hash, direct) == FlatStore::InsertResult::Inserted, "direct SET");
            const auto encoding = direct->encoding();
            if (n <= 1024) need(encoding == Enc::Raw, "inline replay control armed");
            if (n > 1024) need(encoding == Enc::Extern, "external replay control armed");
            const auto accounted = store.accounted_bytes();
            store.clear();
            AofReplayPlan plan;
            plan.shard_count = 1; plan.sections.resize(1);
            auto& record = plan.sections[0]; record.resize(40 + key.n + n);
            snapshot_put_u32(record.data(), 0x43524f41);
            record[4] = static_cast<uint8_t>(AofRecordKind::Put);
            record[5] = static_cast<uint8_t>(Type::String);
            record[6] = static_cast<uint8_t>(Enc::Extern); record[7] = 1;
            snapshot_put_u32(record.data() + 8, key.n);
            snapshot_put_u32(record.data() + 12, 40);
            snapshot_put_u64(record.data() + 16, n);
            snapshot_put_u64(record.data() + 24, uint64_t(-1));
            memcpy(record.data() + 40, key.p, key.n);
            memcpy(record.data() + 40 + key.n, bytes.data(), n);
            const auto& stats = store.embed_fit_stats();
            const auto embedded = stats.embed_free.load(), external = stats.extern_built.load();
            need(aof_load_shard(plan, server, server.shard(0), error), "replay record");
            auto* replayed = store.find(hash, key);
            need(replayed && replayed->encoding() == encoding && replayed->str_value() == Slice(bytes),
                 "replay encoding matches direct SET");
            need(store.accounted_bytes() == accounted, "replay accounting matches direct SET");
            // E8 also calibrates the generic decoder. Only owner construction
            // accounts the replayed allocation in this store.
            need(stats.embed_free.load() == embedded + (encoding == Enc::Raw) &&
                 stats.extern_built.load() == external + (encoding == Enc::Extern),
                 "one owner string build on replay");
        }
    command_bind_server(nullptr);
    std::puts("fixpack: PASS");
    return 0;
}
int main() {
    try { return run(); }
    catch (const std::bad_alloc&) { need(false, "refused advice threw bad_alloc"); }
    return 1;
}
