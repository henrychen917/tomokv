#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

#include "src/core/config.h"
#include "src/core/placement.h"
#include "src/core/weighted_lb.h"
#include "boot_support_checks.inc"

static_assert(tomo::cfg_default_shards(1) == 8);
static_assert(tomo::cfg_default_shards(2) == 16);
static_assert(tomo::cfg_default_shards(16) == 128);
static_assert(tomo::cfg_default_shards(32) == 256);
static_assert(tomo::cfg_default_shards(UINT32_MAX) == 256);
static_assert(tomo::flip_fingerprint_window(false) == 0);
static_assert(tomo::flip_fingerprint_window(true) == 100);

namespace {

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "config parser test: %s\n", message);
    std::exit(1);
}

// Negative probes deliberately trip the parser's own error messages; those belong to the parser,
// not to the gate log, so the probes run with stderr parked on /dev/null.
struct StderrSilencer {
    int saved = -1;
    StderrSilencer() {
        std::fflush(stderr);
        saved = ::dup(STDERR_FILENO);
        const int null_fd = ::open("/dev/null", O_WRONLY);
        if (saved < 0 || null_fd < 0 || ::dup2(null_fd, STDERR_FILENO) < 0)
            fail("silencing stderr failed");
        ::close(null_fd);
    }
    ~StderrSilencer() {
        std::fflush(stderr);
        ::dup2(saved, STDERR_FILENO);
        ::close(saved);
    }
};

std::string rejection_text(std::initializer_list<const char*> values, bool validate = false, bool file = false) {
    std::FILE* capture = std::tmpfile();
    if (!capture) fail("tmpfile for stderr capture failed");
    const int saved_stderr = ::dup(STDERR_FILENO);
    if (saved_stderr < 0) fail("dup stderr failed");
    std::fflush(stderr);
    if (::dup2(::fileno(capture), STDERR_FILENO) < 0) fail("redirect stderr failed");

    tomo::Config cfg;
    tomo::ConfigParseState state;
    const std::vector<const char*> args(values);
    int result;
    if (file) {
        std::vector<std::string> storage;
        std::vector<size_t> ends;
        for (size_t i = 0; i < args.size(); ++i) {
            storage.emplace_back(args[i]);
            if (i % 2) ends.push_back(i + 1);
        }
        result = tomo::parse_config_file(storage, ends, cfg, state, "test");
    } else {
        result = tomo::parse_config_args(args, cfg, state, 2, "test");
    }
    if (validate && result == tomo::kConfigParsed) result = tomo::validate_config(cfg);

    std::fflush(stderr);
    if (::dup2(saved_stderr, STDERR_FILENO) < 0) fail("restore stderr failed");
    ::close(saved_stderr);
    if (result != tomo::kConfigError) fail("rejection-text probe was not rejected");

    std::rewind(capture);
    std::string output;
    char block[256];
    while (std::fgets(block, sizeof(block), capture)) output += block;
    std::fclose(capture);
    return output;
}

// Exercise the operator's actual example, so a valid parser plus a stale example
// cannot produce a green row. This resolves placement but creates no server or socket.
void documented_example() {
    std::ifstream document("docs/configuration.md");
    if (!document) fail("cannot read documented config example");
    const std::string markdown((std::istreambuf_iterator<char>(document)), {});
    const std::string marker = "```conf\n";
    const size_t begin = markdown.find(marker);
    if (begin == std::string::npos ||
        markdown.find(marker, begin + marker.size()) != std::string::npos)
        fail("expected exactly one documented config example");
    const size_t end = markdown.find("\n```", begin + marker.size());
    if (end == std::string::npos) fail("unterminated documented config example");
    const std::string example = markdown.substr(begin + marker.size(), end - begin - marker.size());
    char path[] = "/tmp/tomokv-docs-example.XXXXXX";
    const int fd = ::mkstemp(path);
    if (fd < 0) fail("mkstemp for documented config example failed");
    std::FILE* file = ::fdopen(fd, "w");
    if (!file) fail("fdopen for documented config example failed");
    if (std::fwrite(example.data(), 1, example.size(), file) != example.size())
        fail("writing documented config example failed");
    if (std::fclose(file)) fail("closing documented config example failed");
    std::vector<std::string> storage;
    std::vector<size_t> line_ends;
    const bool loaded = tomo::load_conf_file(path, storage, &line_ends);
    ::unlink(path);
    if (!loaded) fail("documented config example did not tokenize");
    tomo::Config config;
    tomo::ConfigParseState state;
    if (tomo::parse_config_file(storage, line_ends, config, state, "docs-example") !=
            tomo::kConfigParsed ||
        tomo::parse_config_args({"--ratio", "6:2", "--dir", "/tmp"}, config, state, 2,
                                "docs-example") != tomo::kConfigParsed ||
        tomo::validate_config(config) != tomo::kConfigParsed)
        fail("documented config example must parse and validate");
    if (config.thread_mode != tomo::ThreadMode::Split || config.port != 6399 ||
        config.shards != 16 || config.read_local || config.reorder || config.key_lb != 1 ||
        config.client_lb != 0 || config.slowlog_log_slower_than != 10000 ||
        tomo::cfg_save_schedule_string(config.save) != "3600 1 300 100 60 10000")
        fail("documented config example posture differs");
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed)) fail("example affinity unavailable");
    std::string cpus;
    unsigned count = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        if (count++) cpus += ',';
        cpus += std::to_string(cpu);
    }
    if (count != 8) fail("example needs eight permitted fixture CPUs");
    tomo::Topology topology;
    tomo::Placement placement;
    if (!topology.declare(cpus.c_str()) ||
        !placement.build_even(topology, config.even_ifid, config.even_ex) ||
        !placement.assign_shard_homes(config.shards, config.shard_home))
        fail("documented config example placement must resolve");
    std::puts("PASS documented config example: parser, defaults, 6:2 placement, 16 shards");
}

}  // namespace

void authfix_parser() {
    char path[] = "/tmp/tomokv-authfix-parser.XXXXXX";
    const int fd = ::mkstemp(path);
    if (fd < 0) fail("authfix mkstemp failed");
    ::close(fd);
    auto load = [&](const std::string& text, std::vector<std::string>& storage,
                    std::vector<size_t>& ends) {
        std::ofstream file(path);
        file << text;
        file.close();
        storage.clear();
        ends.clear();
        return tomo::load_conf_file(path, storage, &ends);
    };
    for (const std::string escaped : {"cg4\\x00tail", "\\x00tail"}) {
        std::vector<std::string> storage;
        std::vector<size_t> ends;
        if (!load("requirepass \"" + escaped + "\"\nsave 30 2\nsave 60 3\n", storage, ends))
            fail("binary password config rejected");
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_file(storage, ends, cfg, state, "authfix") != tomo::kConfigParsed)
            fail("binary password config parse failed");
        std::string expected = escaped;
        expected.replace(expected.find("\\x00"), 4, 1, '\0');
        if (tomo::cfg_requirepass(cfg).sv() != expected || cfg.save.size() != 2)
            fail("config lost password bytes or repeated save lines");
        if (tomo::parse_config_args({"--requirepass", "override"}, cfg, state, 2, "authfix") !=
                tomo::kConfigParsed ||
            tomo::cfg_requirepass(cfg).sv() != "override")
            fail("CLI password override retained file length");
        if (tomo::parse_config_args({"--requirepass", ""}, cfg, state, 2, "authfix") !=
                tomo::kConfigParsed ||
            !tomo::cfg_requirepass(cfg).empty())
            fail("explicit empty password rejected");
    }
    for (const char* words : {"nosave now", "save force", "default now", "nosave now force"}) {
        std::vector<std::string> storage;
        std::vector<size_t> ends;
        if (!load(std::string("shutdown-on-sigterm ") + words + "\nshutdown-on-sigint " + words +
                      "\n",
                  storage, ends))
            fail("multiword shutdown policy rejected by config file loader");
        tomo::Config cfg;
        tomo::ConfigParseState state;
        uint8_t expected = 0;
        const char* error = nullptr;
        if (!tomo::cfg_shutdown_flags(tomo::Slice(words, std::strlen(words)), expected, error) ||
            tomo::parse_config_file(storage, ends, cfg, state, "cfgfix") != tomo::kConfigParsed ||
            cfg.shutdown_on_sigint != expected || cfg.shutdown_on_sigterm != expected)
            fail("file and CLI shutdown policy grammar differ");
    }
    {
        StderrSilencer silence;
        for (const char* name : {"requirepass",
                                 "aclfile",
                                 "unixsocket",
                                 "tls-cert-file",
                                 "tls-key-file",
                                 "tls-ca-cert-file",
                                 "tls-ca-cert-dir",
                                 "tls-protocols",
                                 "tls-ciphers",
                                 "tls-ciphersuites",
                                 "latency-monitor-threshold",
                                 "ratio",
                                 "shard-home",
                                 "place",
                                 "port",
                                 "dir",
                                 "dbfilename",
                                 "appendfilename",
                                 "appenddirname",
                                 "save",
                                 "user",
                                 "client-output-buffer-limit"}) {
            for (const char* tail : {"", "bind 127.0.0.1\n"}) {
                std::vector<std::string> storage;
                std::vector<size_t> ends;
                if (load(std::string("requirepass earlier\n") + name + "\n" + tail, storage, ends))
                    fail("missing config value accepted or consumed the next line");
            }
        }
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({"--requirepass"}, cfg, state, 2, "authfix") !=
            tomo::kConfigError)
            fail("value-less CLI requirepass accepted");
    }
    ::unlink(path);
}

static void writeback_time_grammar() {
    using namespace tomo;
    if (Config{}.wb_policy != 2) fail("default writeback policy is not IF/ID groups");
    for (const char* value : {"0", "1", "2"}) {
        Config cfg; ConfigParseState state;
        if (parse_config_args({"--wb-policy", value}, cfg, state, 2, "test") != kConfigParsed ||
            cfg.wb_policy != std::atoi(value)) fail("writeback policy grammar");
    }
    (void)rejection_text({"--wb-throughput-budget-pct", "1"}); // retired policy-2 estimator knob
    for (const char* value : {"-1", "3", "02", "+2", ""}) (void)rejection_text({"--wb-policy", value});
    if (Config{}.wb_small_pipe != 64 || Config{}.wb_complete_wait_us != -1 || sizeof(Config) != 624)
        fail("writeback defaults/layout");
    for (const char* retired : {"--read-local-order", "--read-local-hash"})
        for (const char* value : {"-1", "0", "1", "2", "256"})
            for (bool file : {false, true})
                (void)rejection_text({retired, value}, false, file);
    for (const char* value : {"-1", "0", "1", "200", "2147483647"}) {
        Config cfg; ConfigParseState state;
        std::vector<std::string> storage = {"--wb-complete-wait-us", value};
        if (parse_config_file(storage, {2}, cfg, state, "wb-time") != kConfigParsed ||
            cfg.wb_complete_wait_us != std::stoll(value)) fail("writeback wait file grammar");
        if (parse_config_args({"--wb-complete-wait-us", "17"}, cfg, state, 2, "test") != kConfigParsed ||
            cfg.wb_complete_wait_us != 17) fail("writeback wait CLI override");
    }
    for (const char* value : {"-2", "-0", "+1", "01", "00", "1.0", "1us", "auto", "", " 1", "1 ",
                             "2147483648", "18446744073709551616"})
        (void)rejection_text({"--wb-complete-wait-us", value});
    (void)rejection_text({"--wb-complete-wait-us"});
    for (const char* legacy : {"0", "1", "3", "255"}) {
        for (bool new_first : {false, true}) {
            Config cfg; ConfigParseState state;
            const std::vector<const char*> args = new_first
                ? std::vector<const char*>{"--wb-complete-wait-us", "19", "--wb-complete-visits", legacy}
                : std::vector<const char*>{"--wb-complete-visits", legacy, "--wb-complete-wait-us", "19"};
            if (parse_config_args(args, cfg, state, 1, "file") != kConfigParsed ||
                cfg.wb_complete_wait_us != 19) fail("explicit time overrides legacy in either order");
            if (parse_config_args({"--wb-complete-visits", legacy}, cfg, state, 2, "CLI") != kConfigParsed ||
                cfg.wb_complete_wait_us != (std::string(legacy) == "0" ? 0 : -1))
                fail("CLI legacy overrides file time");
            if (parse_config_args({"--wb-complete-wait-us", "-1", "--wb-complete-visits", "0"},
                                  cfg, state, 2, "CLI") != kConfigParsed || cfg.wb_complete_wait_us != -1)
                fail("explicit auto supersedes legacy zero");
        }
    }
}

int main(int argc, char** argv) {
    writeback_time_grammar();
    if (argc == 2 && std::string_view(argv[1]) == "writeback") {
        std::puts("PASS writeback config grammar, defaults and retired budget rejection");
        return 0;
    }
    authfix_parser();
    documented_example();
    boot_support_checks::run();
    char path[] = "/tmp/tomokv-config-parser.XXXXXX";
    const int fd = ::mkstemp(path);
    if (fd < 0) fail("mkstemp failed");
    std::FILE* file = ::fdopen(fd, "w");
    if (!file) fail("fdopen failed");

    std::fputs("  # leading comments are skipped after trimming\n", file);
    std::fputs(
        "user alice on #0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef >\"pass phrase\" ~*\n",
        file);
    std::fputs("requirepass 'single quoted value'\n", file);
    std::fputs("reorder 1\n", file);
    if (std::fclose(file) != 0) fail("fclose failed");

    std::vector<std::string> tokens;
    const bool loaded = tomo::load_conf_file(path, tokens);
    ::unlink(path);
    if (!loaded) fail("load_conf_file rejected valid Redis quoting");

    const std::vector<std::string> expected = {
        "--user",
        "alice",
        "on",
        "#0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        ">pass phrase",
        "~*",
        "--requirepass",
        "single quoted value",
        "--reorder",
        "1",
    };
    if (tokens != expected) fail("mid-value '#' or quoted token did not survive exactly");
    tomo::Config reorder_file;
    tomo::ConfigParseState reorder_file_state;
    if (tomo::parse_config_args({tokens[tokens.size() - 2].c_str(), tokens.back().c_str()},
                                reorder_file, reorder_file_state, 1,
                                "conf") != tomo::kConfigParsed ||
        reorder_file.reorder != 1 ||
        tomo::parse_config_args({"--reorder", "0"}, reorder_file, reorder_file_state, 2, "cli") !=
            tomo::kConfigParsed ||
        reorder_file.reorder != 0)
        fail("reorder conf-file grammar or CLI override differs");

    std::vector<std::string> inline_hash;
    if (!tomo::cfg_split_args("port 7953 #not-an-inline-comment", inline_hash) ||
        inline_hash.size() != 3 || inline_hash[2] != "#not-an-inline-comment")
        fail("inline '#' was treated as a comment");

    std::vector<std::string> escaped;
    if (!tomo::cfg_split_args("requirepass \"a\\n\\x23b\"", escaped) || escaped.size() != 2 ||
        escaped[1] != "a\n#b")
        fail("double-quoted Redis escapes were not decoded");

    std::vector<std::string> malformed;
    if (tomo::cfg_split_args("requirepass \"unterminated", malformed) ||
        tomo::cfg_split_args("requirepass \"closed\"suffix", malformed))
        fail("malformed Redis quoting was accepted");

    tomo::Config tls;
    tomo::ConfigParseState tls_state;
    const std::vector<const char*> tls_args = {
        "--port",
        "0",
        "--tls-port",
        "7953",
        "--tls-cert-file",
        "/cert.pem",
        "--tls-key-file",
        "/key.pem",
        "--tls-ca-cert-file",
        "/ca.pem",
        "--tls-ca-cert-dir",
        "/ca-dir",
        "--tls-auth-clients",
        "OpTiOnAl",
        "--tls-protocols",
        "TLSv1.2 TLSv1.3",
        "--tls-ciphers",
        "DEFAULT",
        "--tls-ciphersuites",
        "TLS_AES_256_GCM_SHA384",
        "--tls-prefer-server-ciphers",
        "YeS",
    };
    if (tomo::parse_config_args(tls_args, tls, tls_state, 2, "test") != tomo::kConfigParsed ||
        tomo::validate_config(tls) != tomo::kConfigParsed)
        fail("valid TLS Redis grammar was rejected");
    if (tls.port != 0 || tls.tls_port != 7953 ||
        tls.tls_auth_clients != tomo::TlsAuthClients::Optional || !tls.tls_prefer_server_ciphers ||
        std::strcmp(tls.tls_protocols, "TLSv1.2 TLSv1.3") ||
        std::strcmp(tls.tls_ciphers, "DEFAULT") ||
        std::strcmp(tls.tls_ciphersuites, "TLS_AES_256_GCM_SHA384"))
        fail("TLS knob values were not preserved byte-exactly");

    auto rejects = [](std::initializer_list<const char*> values) {
        StderrSilencer quiet;
        tomo::Config cfg;
        tomo::ConfigParseState state;
        const std::vector<const char*> args(values);
        return tomo::parse_config_args(args, cfg, state, 2, "test") == tomo::kConfigError;
    };
    if (!rejects({"--tls-port", "65536"}) || !rejects({"--tls-port", "-1"}) ||
        !rejects({"--tls-auth-clients", "true"}) || !rejects({"--tls-prefer-server-ciphers", "1"}))
        fail("invalid TLS grammar was accepted");

    for (const char* flag :
         {"--latency-monitor-threshold", "--stream-node-max-entries", "--stream-node-max-bytes"}) {
        if (rejection_text({flag, "4294967296"}) !=
            std::string(flag) + ": argument must be between 0 and 4294967295 inclusive\n")
            fail("uint32 config overflow has no precise range diagnostic");
        for (const char* value : {"0", "4294967295"}) {
            tomo::Config cfg;
            tomo::ConfigParseState state;
            if (tomo::parse_config_args({flag, value}, cfg, state, 2, "test") !=
                tomo::kConfigParsed)
                fail("uint32 config endpoint rejected at boot");
        }
    }
    for (const char* flag :
         {"--script-crossshard-cut-slots", "--script-crossshard-conflict-retries"})
        if (!rejects({flag, "4294967296"}))
            fail("retired script flag accepted an overflowing value");

    // Redisgap boot knobs use the same parser for files and CLI. Set non-default values,
    // override them, and reject malformed/range inputs rather than silently keeping defaults.
    tomo::Config redisgap;
    tomo::ConfigParseState redisgap_state;
    if (tomo::parse_config_args({"--unixsocketperm", "0600", "--aof-load-truncated", "No",
                                 "--hll-sparse-max-bytes", "1kB"},
                                redisgap, redisgap_state, 1, "conf") != tomo::kConfigParsed ||
        redisgap.unixsocketperm != 0600 || redisgap.aof_load_truncated ||
        redisgap.hll_sparse_max_bytes != 1024 ||
        tomo::parse_config_args(
            {"--unixsocketperm", "0", "--aof-load-truncated", "YES", "--hll-sparse-max-bytes", "0"},
            redisgap, redisgap_state, 2, "cli") != tomo::kConfigParsed ||
        redisgap.unixsocketperm != 0 || !redisgap.aof_load_truncated ||
        redisgap.hll_sparse_max_bytes != 0)
        fail("Redisgap file values or CLI overrides were not applied");
    for (const auto& [flag, bad] : {std::pair{"--unixsocketperm", "888"},
                                    {"--unixsocketperm", "1000"},
                                    {"--unixsocketperm", "-1"},
                                    {"--unixsocketperm", "600x"},
                                    {"--aof-load-truncated", "1"},
                                    {"--aof-load-truncated", "true"},
                                    {"--aof-load-truncated", ""},
                                    {"--hll-sparse-max-bytes", "-1"},
                                    {"--hll-sparse-max-bytes", "4294967296"},
                                    {"--hll-sparse-max-bytes", "1xb"}})
        if (!rejects({flag, bad})) fail("invalid Redisgap boot grammar accepted");
    for (const char* flag : {"--unixsocketperm", "--aof-load-truncated", "--hll-sparse-max-bytes"})
        if (!rejects({flag})) fail("missing Redisgap boot argument accepted");

    // Restored reference controls: default translation, every alias, signed list modes,
    // full reference ranges, and the surprising INTEGER vs MEMORY distinction for set values.
    tomo::Config encodings;
    tomo::ConfigParseState encoding_state;
    const tomo::TypeLimits fixed;
    const auto defaults = encodings.encodings.type_limits();
    if (std::memcmp(&fixed, &defaults, sizeof(fixed)))
        fail("restored encoding defaults changed the fixed behavior");
    if (defaults.hash.max_entries != 512 || defaults.set_intset_max_entries != 512)
        fail("hash/intset defaults differ from the pinned Redis 7.4.10 oracle");
    if (tomo::parse_config_args(
            {"--hash-max-ziplist-entries", "4", "--hash-max-ziplist-value", "1kb",
             "--list-max-ziplist-size", "-3", "--set-max-listpack-entries", "6",
             "--set-max-listpack-value", "20", "--set-max-intset-entries", "9",
             "--zset-max-ziplist-entries", "7", "--zset-max-ziplist-value", "2k"},
            encodings, encoding_state, 1, "conf") != tomo::kConfigParsed)
        fail("reference encoding aliases or memory grammar rejected");
    auto limits = encodings.encodings.type_limits();
    if (limits.hash.max_entries != 4 || limits.hash.max_value != 1024 ||
        limits.list.max_entries != UINT32_MAX || limits.list.max_value != 16384 ||
        limits.set.max_entries != 6 || limits.set.max_value != 20 ||
        limits.set_intset_max_entries != 9 || limits.zset.max_entries != 7 ||
        limits.zset.max_value != 2000)
        fail("reference encoding limits were not applied");
    if (tomo::parse_config_args(
            {"--hash-max-listpack-entries", "512", "--list-max-listpack-size", "4"}, encodings,
            encoding_state, 2, "cli") != tomo::kConfigParsed ||
        encodings.encodings.values[tomo::EncodingConfig::HashEntries] != 512 ||
        encodings.encodings.type_limits().list.max_entries != 4)
        fail("canonical CLI encoding settings did not override file aliases");
    for (const auto& setting : tomo::EncodingConfig::settings) {
        const std::string flag = std::string("--") + setting.name;
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({flag.c_str(), "0"}, cfg, state, 2, "test") !=
                tomo::kConfigParsed ||
            !rejects({flag.c_str(), "1x"}) || !rejects({flag.c_str(), "+1"}) ||
            !rejects({flag.c_str(), "-0"}) || !rejects({flag.c_str(), "9223372036854775808"}))
            fail("encoding zero/range/decimal grammar differs");
        // Every encoding spelling sets one shared value and round-trips through canonical
        // output. Live SET/GET, owner limits and rewrite are exercised by netcmd's knob_matrix.
        for (const char* spelling : {setting.name, setting.alias, setting.tomo_alias}) {
            if (!spelling) continue;
            const std::string alias_flag = std::string("--") + spelling;
            const bool legacy = spelling == setting.tomo_alias;
            const char* input = legacy ? "007" : setting.memory ? "1kb" : "7";
            const int64_t expected_value = !legacy && setting.memory ? 1024 : 7;
            if (tomo::parse_config_args({alias_flag.c_str(), input}, cfg, state, 1, "conf") !=
                tomo::kConfigParsed)
                fail("encoding alias rejected its grammar");
            const int key =
                tomo::EncodingConfig::find(tomo::Slice(spelling, std::strlen(spelling)));
            if (key < 0 || cfg.encodings.values[key] != expected_value)
                fail("encoding alias did not set its canonical value");
            const std::string output = std::to_string(cfg.encodings.values[key]);
            tomo::Config roundtrip;
            tomo::ConfigParseState roundtrip_state;
            if (tomo::parse_config_args({flag.c_str(), output.c_str()}, roundtrip, roundtrip_state,
                                        2, "cli") != tomo::kConfigParsed ||
                roundtrip.encodings.values[key] != expected_value)
                fail("encoding alias did not round-trip through canonical output");
            if (legacy && (!rejects({alias_flag.c_str(), "1kb"}) ||
                           !rejects({alias_flag.c_str(), "4294967296"})))
                fail("legacy encoding alias lost its uint32 grammar");
        }
    }
    for (const auto& probe : {std::pair{"-1", 4096u},
                              {"-2", 8192u},
                              {"-3", 16384u},
                              {"-4", 32768u},
                              {"-5", 65536u},
                              {"-6", 65536u},
                              {"-2147483648", 65536u}}) {
        if (tomo::parse_config_args({"--list-max-listpack-size", probe.first}, encodings,
                                    encoding_state, 2, "test") != tomo::kConfigParsed ||
            encodings.encodings.type_limits().list.max_value != probe.second)
            fail("negative list mode did not select/clamp its byte budget");
    }
    if (tomo::parse_config_args({"--list-max-listpack-size", "0", "--hash-max-listpack-entries",
                                 "9223372036854775807", "--hash-max-listpack-value", "4294967296"},
                                encodings, encoding_state, 2, "test") != tomo::kConfigParsed ||
        encodings.encodings.type_limits().list.max_entries != 1 ||
        encodings.encodings.type_limits().hash.max_entries != UINT32_MAX ||
        encodings.encodings.type_limits().hash.max_value != UINT32_MAX ||
        encodings.encodings.values[tomo::EncodingConfig::HashEntries] != INT64_MAX ||
        !rejects({"--list-max-listpack-size", "-2147483649"}) ||
        !rejects({"--list-max-listpack-size", "2147483648"}) ||
        !rejects({"--list-max-listpack-size", "1kb"}) ||
        !rejects({"--set-max-listpack-value", "1kb"}) ||
        !rejects({"--set-max-listpack-value", "01"}))
        fail("reference range, integer grammar or list zero semantics differ");

    // --shards follows the same numeric grammar as every other knob: the range is enforced at
    // parse time and garbage is rejected rather than atoi'd into a misleading range message.
    tomo::Config shards;
    tomo::ConfigParseState shards_state;
    const std::vector<const char*> shards_args = {"--shards", "256"};
    if (tomo::parse_config_args(shards_args, shards, shards_state, 2, "test") !=
            tomo::kConfigParsed ||
        shards.shards != 256 || !rejects({"--shards", "0"}) || !rejects({"--shards", "257"}) ||
        !rejects({"--shards", "abc"}) || !rejects({"--shards", "-5"}) ||
        !rejects({"--shards", "16x"}) || !rejects({"--shards", ""}))
        fail("shards boot grammar differs");
    if (rejection_text({"--shards", "16x"}) != "--shards wants -1 (auto) or 1..256\n")
        fail("shards rejection text is not canonical");
    tomo::Config shards_default;
    if (shards_default.shards != tomo::Config::kShardsAuto) fail("shards default is not auto");
    if (tomo::parse_config_args({"--shards", "-1"}, shards, shards_state, 2, "test") !=
            tomo::kConfigParsed ||
        shards.shards != tomo::Config::kShardsAuto)
        fail("explicit auto shards rejected");

    // The retained network engine also determines persistence; there is no separate selector.
    tomo::Config network;
    tomo::ConfigParseState network_state;
    const std::vector<const char*> network_args = {"--net-io", "EpOlL"};
    if (tomo::parse_config_args(network_args, network, network_state, 2, "test") !=
            tomo::kConfigParsed ||
        network.net_io != tomo::NetIoEngine::Epoll || !rejects({"--net-io", "kqueue"}) ||
        !rejects({"--net-io", ""}))
        fail("net-io boot grammar differs");
    tomo::Config network_default;
    if (network_default.net_io != tomo::NetIoEngine::Uring) fail("net-io default is not uring");
    for (const char* name : {"uring-recv-ring", "pass-requests"}) {
        const int index = tomo::cfg_process_find(tomo::Slice(name));
        if (index < 0 || std::strcmp(tomo::cfg_process_value(network_default, index), "-1"))
            fail("receive control default is not auto");
        tomo::Config disabled;
        tomo::ConfigParseState state;
        const std::string flag = std::string("--") + name;
        if (tomo::parse_config_args({flag.c_str(), "0"}, disabled, state, 2, "test") !=
                tomo::kConfigParsed || std::strcmp(tomo::cfg_process_value(disabled, index), "0"))
            fail("explicit zero did not disable the receive control");
    }

    tomo::Config thread_default;
    if (thread_default.thread_mode != tomo::ThreadMode::Split) fail("thread default is not 2s");
    auto parses_threads = [](std::initializer_list<const char*> values, tomo::ThreadMode mode) {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        const std::vector<const char*> args(values);
        return tomo::parse_config_args(args, cfg, state, 2, "test") == tomo::kConfigParsed &&
               tomo::validate_config(cfg) == tomo::kConfigParsed && cfg.thread_mode == mode;
    };
    if (!parses_threads({"--thread-mode", "2s"}, tomo::ThreadMode::Split) ||
        !parses_threads({"--thread-mode", "1s"}, tomo::ThreadMode::Fused) ||
        !parses_threads({"--thread-mode", "split"}, tomo::ThreadMode::Split) ||
        !parses_threads({"--thread-mode", "fused"}, tomo::ThreadMode::Fused))
        fail("thread-mode grammar/aliases differ");
    if (!rejects({"--thread-mode", "two-stage"}) || !rejects({"--genthread-schedule", "streams0"}))
        fail("invalid thread grammar was accepted");
    for (const char* name : {"--overlap", "--x-overlap", "--thread-pipeline"}) {
        const std::string expected = std::string("unknown argument '") + name + "' (see --help)\n";
        for (const char* value : {"0", "1", "2", "-1", "yes", ""})
            for (const char* mode : {"1s", "2s"})
                if (rejection_text({"--thread-mode", mode, name, value}) != expected ||
                    rejection_text({name, value, "--thread-mode", mode}) != expected)
                    fail("removed scheduling knob did not use ordinary unknown-option rejection");
        if (rejection_text({name}) != expected)
            fail("removed scheduling knob without argument was accepted");
    }
    if (!parses_threads({"--thread-mode", "1s", "--net-io", "epoll"}, tomo::ThreadMode::Fused))
        fail("owner prefetch rejected the ordinary fused engine");
    tomo::Config read_local;
    tomo::ConfigParseState read_local_state;
    const std::vector<const char*> read_local_args = {
        "--thread-mode",
        "1s",
        "--read-local",
        "1",
    };
    if (tomo::parse_config_args(read_local_args, read_local, read_local_state, 2, "test") !=
            tomo::kConfigParsed ||
        tomo::validate_config(read_local) != tomo::kConfigParsed ||
        read_local.thread_mode != tomo::ThreadMode::Fused || read_local.read_local != 1 ||
        !rejects({"--read-local", "2"}) || !rejects({"--read-local", "yes"}) ||
        !rejects({"--read-local", "-1"}) || !rejects({"--read-local", ""}))
        fail("read-local boot grammar differs");
    tomo::Config read_local_default;
    if (read_local_default.read_local != 0) fail("read-local default differs");
    auto parses_read_local_cell = [](const char* mode, const char* lane, const char* reorder,
                                     const char* engine) {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        const std::vector<const char*> args = {
            "--thread-mode", mode, "--read-local", lane, "--reorder", reorder, "--net-io", engine,
        };
        return tomo::parse_config_args(args, cfg, state, 2, "test") == tomo::kConfigParsed &&
               tomo::validate_config(cfg) == tomo::kConfigParsed &&
               cfg.thread_mode == ((!std::strcmp(mode, "1s") || !std::strcmp(mode, "fused"))
                                       ? tomo::ThreadMode::Fused
                                       : tomo::ThreadMode::Split) &&
               cfg.reorder == static_cast<uint32_t>(std::atoi(reorder)) &&
               cfg.read_local == static_cast<uint32_t>(*lane - '0');
    };
    for (const char* mode : {"1s", "2s", "fused", "split"})
        for (const char* lane : {"0", "1"})
            for (const char* reorder : {"0", "1"}) {
                if ((!std::strcmp(mode, "2s") || !std::strcmp(mode, "split")) && (*lane == '1' || *reorder == '1'))
                    continue;
                if (!parses_read_local_cell(mode, lane, reorder, "uring"))
                    fail("read-local/reorder boot cell was rejected");
                StderrSilencer quiet;
                if (!parses_read_local_cell(mode, lane, reorder, "epoll"))
                    fail("epoll read-local/reorder validation differs");
            }

    static_assert(sizeof(tomo::Config) == 624);
    static_assert(offsetof(tomo::Config, strict_order) == 292);
    static_assert(offsetof(tomo::Config, auto_aof_rewrite_min_size) == 296);
    if (tomo::Config{}.strict_order != 0) fail("strict-order default differs");
    for (const char* bad : {"-1", "2", "yes", "1x", ""})
        if (!rejects({"--strict-order", bad})) fail("invalid strict-order accepted");
    if (!rejects({"--strict-order"})) fail("missing strict-order accepted");
    for (const char* strict : {"0", "1"})
        for (const char* mode : {"1s", "2s"})
            for (const char* lane : {"0", "1"})
                for (const char* ro : {"0", "1"})
                    for (const char* atomic : {"0", "1"})
                        for (const char* engine : {"uring", "epoll"}) {
                            if (*mode == '2' && (*lane == '1' || *ro == '1')) continue;
                            tomo::Config cfg;
                            tomo::ConfigParseState state;
                            const std::vector<const char*> args = {
                                "--strict-order", strict, "--thread-mode", mode,
                                "--read-local", lane, "--reorder", ro,
                                "--atomic", atomic, "--net-io", engine};
                            StderrSilencer quiet;
                            if (tomo::parse_config_args(args, cfg, state, 2, "strict") != tomo::kConfigParsed ||
                                tomo::validate_config(cfg) != tomo::kConfigParsed ||
                                cfg.strict_order != static_cast<unsigned>(*strict - '0'))
                                fail("strict-order supported configuration rejected");
                        }
    {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        std::vector<std::string> args{"--strict-order", "1"};
        std::vector<size_t> ends{2};
        if (tomo::parse_config_file(args, ends, cfg, state, "test") != tomo::kConfigParsed ||
            cfg.strict_order != 1) fail("strict-order config-file key rejected");
        cfg.strict_order = 2;
        StderrSilencer quiet;
        if (tomo::validate_config(cfg) != tomo::kConfigError)
            fail("programmatic strict-order 2 accepted");
    }

    tomo::Config reorder;
    tomo::ConfigParseState reorder_state;
    const std::vector<const char*> reorder_args = {"--reorder", "1"};
    if (tomo::parse_config_args(reorder_args, reorder, reorder_state, 2, "test") !=
            tomo::kConfigParsed ||
        reorder.reorder != 1 || !rejects({"--reorder", "-1"}) || !rejects({"--reorder", "2"}) ||
        !rejects({"--reorder", "yes"}) || !rejects({"--reorder", "-2"}) ||
        !rejects({"--reorder", "1x"}) || !rejects({"--reorder", ""}) || !rejects({"--reorder"}))
        fail("reorder boot grammar differs");
    if (rejection_text({"--reorder", "3"}) != "--reorder wants 0 or 1\n")
        fail("reorder parser rejection text is not canonical");
    tomo::Config reorder_default;
    if (reorder_default.reorder != 0) fail("reorder default is not FIFO");
    reorder.reorder = 2;
    {
        StderrSilencer quiet;
        if (tomo::validate_config(reorder) != tomo::kConfigError)
            fail("programmatic reorder 2 was accepted");
    }

    // A longer observation interval with proportionally more traffic must preserve the
    // samples-per-decision target; transfer pacing must respond to measured cost.
    for (uint32_t owners : {2u, 4u, 8u, 16u, 32u, 64u}) {
        tomo::LbAutotune sampled_lb;
        sampled_lb.last_fold_ns = 1;
        sampled_lb.observe_visits(4096 * owners, 1000000001, owners);
        const uint32_t sampled_rate = sampled_lb.sample_rate.load();
        sampled_lb.observe_visits(8192 * owners, 3000000001, owners);
        if (sampled_rate != 3 || sampled_lb.sample_rate.load() != sampled_rate)
            fail("LB per-owner sampling resolution depends on owner count or interval");
    }
    if (tomo::LbAutotune::sample_every(4096, 1000, 3000) != 3)
        fail("FLIP no longer uses its existing global decision budget");
    tomo::LbAutotune slow_lb, fast_lb;
    if (slow_lb.move_cap(16) != 1 || slow_lb.cooldown_ms() == 0)
        fail("LB bootstrap cannot move or has no observation cooldown");
    slow_lb.note_transfer(1200000000, 1);
    fast_lb.note_transfer(1000000, 1);
    if (slow_lb.move_cap(16) >= fast_lb.move_cap(16) ||
        slow_lb.cooldown_ms() <= fast_lb.cooldown_ms())
        fail("LB pacing does not track completed transfer cost");
    tomo::LbAutotune::QuietJitter noise;
    for (double sample : {10.0, 11.0, 10.0, 11.0}) noise.observe(sample);
    if (noise.band() != std::max(2.0, tomo::LbAutotune::sampling_floor(2)))
        fail("LB band is not floored measured quiet jitter");
    noise.observe(40.0);
    if (noise.band() != std::max(2.0, tomo::LbAutotune::sampling_floor(2)))
        fail("an excursion widened its own LB band");

    tomo::Config lb_defaults;
    if (lb_defaults.key_lb_damping != -1) fail("key damping default is not auto");
    for (const char* value : {"-1", "0", "1", "3", "2147483647"}) {
        tomo::Config lb;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({"--key-lb-damping", value}, lb, state, 1, "conf") !=
                tomo::kConfigParsed ||
            std::to_string(lb.key_lb_damping) != value)
            fail("key damping canonical integer grammar");
        if (tomo::parse_config_args({"--key-lb-damping", "0"}, lb, state, 2, "cli") !=
                tomo::kConfigParsed ||
            lb.key_lb_damping != 0)
            fail("key damping CLI override");
    }
    for (const char* value : {"-2", "2147483648", "1x", "yes", "", "+1", "01", "-0", " 1"})
        if (!rejects({"--key-lb-damping", value})) fail("invalid key damping grammar accepted");
    if (!rejects({"--key-lb-damping"})) fail("missing key damping level accepted");
    if (lb_defaults.key_lb != 1 || lb_defaults.client_lb != 0)
        fail("LB defaults must enable keys and disable clients");
    for (const char* mode : {"1s", "2s"})
        for (const char* key : {"0", "1"})
            for (const char* client : {"0", "1"}) {
                tomo::Config lb;
                tomo::ConfigParseState state;
                if (tomo::parse_config_args(
                        {"--thread-mode", mode, "--key-lb", key, "--client-lb", client}, lb, state,
                        1, "conf") != tomo::kConfigParsed ||
                    tomo::validate_config(lb) != tomo::kConfigParsed ||
                    lb.key_lb != static_cast<uint32_t>(*key - '0') ||
                    lb.client_lb != static_cast<uint32_t>(*client - '0'))
                    fail("independent LB configuration cell differs");
                // CLI overrides one feature without changing the other feature from the file.
                if (tomo::parse_config_args({"--key-lb", "1"}, lb, state, 2, "cli") !=
                        tomo::kConfigParsed ||
                    lb.key_lb != 1 || lb.client_lb != static_cast<uint32_t>(*client - '0'))
                    fail("key-lb override changed client-lb");
                if (tomo::parse_config_args({"--client-lb", "0"}, lb, state, 2, "cli") !=
                        tomo::kConfigParsed ||
                    lb.key_lb != 1 || lb.client_lb != 0)
                    fail("client-lb override changed key-lb");
            }
    for (const char* flag : {"--key-lb", "--client-lb"}) {
        for (const char* value : {"2", "-1", "yes", "1x", "", "4294967296"})
            if (!rejects({flag, value})) fail("invalid independent LB grammar accepted");
        if (!rejects({flag})) fail("missing independent LB argument accepted");
    }

    // No server or worker threads: exercise the real topology mapper against four allowed CPUs.
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
        fail("could not read allowed CPUs for placement fixture");
    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < 4; cpu++)
        if (CPU_ISSET(cpu, &allowed)) cpus.push_back(cpu);
    if (cpus.size() != 4) fail("placement fixture needs four allowed CPUs");
    std::string domain;
    for (int cpu : cpus) domain += (domain.empty() ? "" : "+") + std::to_string(cpu);
    tomo::Topology topology;
    if (!topology.declare(domain.c_str())) fail("could not declare placement fixture");
    tomo::Placement placement;
    if (!placement.build_even(topology, 1, 3) || !placement.assign_shard_homes(4))
        fail("default shard homes rejected");
    for (uint32_t sid = 0; sid < 4; sid++)
        if (placement.shard_home(sid) != 1 + sid % 3)
            fail("default shard homes are not round-robin over executors");
    if (!placement.assign_shard_homes(4, "0:1,1:1,2:2,3:2") || placement.ex_threads().size() != 3)
        fail("manual shard homes rejected an empty filler executor");
    for (uint32_t sid = 0; sid < 4; sid++)
        if (placement.shard_home(sid) != 1 + sid / 2)
            fail("manual shard homes were silently replaced by default ownership");
    {
        StderrSilencer quiet;
        for (const char* map :
             {"", "0:1", "0:1,1:1,2:2,2:2", "0:0,1:1,2:2,3:2", "0:4,1:1,2:2,3:2", "0:1,1:1,2:2,4:2",
              "0:1,1:1,2:2,3:2,", "0:1,1:1,2:2,3:2x", "0:1,1:1,2:2,3:4294967296"})
            if (placement.assign_shard_homes(4, map)) fail("invalid shard-home map accepted");
    }
    if (!placement.build_fused(topology, nullptr) ||
        !placement.assign_shard_homes(4, "0:0,1:0,2:1,3:1"))
        fail("fused shard homes did not accept fused executor IDs");
    tomo::Config homes;
    tomo::ConfigParseState homes_state;
    if (homes.shard_home ||
        tomo::parse_config_args({"--shard-home", "0:1,1:1"}, homes, homes_state, 1, "conf") !=
            tomo::kConfigParsed ||
        std::strcmp(homes.shard_home, "0:1,1:1") ||
        tomo::parse_config_args({"--shard-home", "0:2,1:2"}, homes, homes_state, 2, "cli") !=
            tomo::kConfigParsed ||
        std::strcmp(homes.shard_home, "0:2,1:2"))
        fail("shard-home conf grammar or CLI precedence differs");
    if (rejection_text({"--shard-home", ""}, true) !=
        "--shard-home must contain shard:thread pairs\n")
        fail("empty shard-home accepted at validation");

    // Each retired spelling must fail even with its formerly valid default. The same parser
    // consumes conf-file tokens, so this also prevents CONFIG REWRITE from reviving old knobs.
    const std::pair<const char*, const char*> retired[] = {
        {"--read-local-prefetch-capture", "1"},
        {"--read-local-atomic-filter", "1"},
        {"--read-local-interleave", "1"},
        {"--flip-auto-band", "-1"},
        {"--l3-domains", "0-7"},
        {"--smt-mode", "0"},
        {"--genthread-schedule", "coarse"},
        {"--atomic-window", "-1"},
        {"--persist-io", "uring"},
        {"--lru-clock-shift", "8"},
        {"--script-crossshard-max-bytes", "-1"},
        {"--script-crossshard-workbench-bytes", "-1"},
        {"--script-crossshard-conflict-retries", "-1"},
        {"--script-crossshard-cut-slots", "-1"},
        {"--tls-ktls", "yes"},
        {"--lb", "1"},
        {"--flip-work-window", "100"},
        {"--script-instruction-limit", "100000"},
        {"--lb-sample-rate", "64"},
        {"--load", "dump.tomo"},
        {"--conf", "tomokv.conf"},
        {"--list-max-compact-entries", "4294967295"},
        {"--list-max-compact-value", "8192"},
        {"--set-max-compact-entries", "128"},
        {"--set-max-compact-value", "64"},
        {"--lb-age-sample-rate", "0"},
        {"--lb-tick-ms", "1000"},
        {"--lb-imbalance-pct", "25"},
        {"--lb-move-cap", "1"},
        {"--lb-cooldown-ms", "5000"},
        {"--ex-sched", "0"},
        {"--x-ex-sched", "0"},
        {"--x-overlap", "0"},
        {"--thread-pipeline", "0"},
    };
    for (const auto& [flag, value] : retired) {
        if (!rejects({flag, value})) fail("retired knob was accepted");
    }
    if (tomo::persistence_engine(network_default) != tomo::PersistIoEngine::Uring ||
        tomo::persistence_engine(network) != tomo::PersistIoEngine::Normal)
        fail("persistence does not follow the network engine");

    tomo::Config flipctl;
    tomo::ConfigParseState flipctl_state;
    const std::vector<const char*> flipctl_args = {
        "--flip-auto",
        "1",
    };
    if (tomo::parse_config_args(flipctl_args, flipctl, flipctl_state, 2, "test") !=
            tomo::kConfigParsed ||
        flipctl.flip_auto != 1)
        fail("flip controller knob grammar or zero off posture differs");
    tomo::Config flipctl_default;
    if (flipctl_default.flip_auto != 0) fail("flip controller defaults differ");
    if (!rejects({"--flip-auto", "2"}) || !rejects({"--flip-auto", "yes"}))
        fail("invalid flip controller knob grammar was accepted");

    tomo::Config missing_ca;
    tomo::ConfigParseState missing_ca_state;
    const std::vector<const char*> missing_ca_args = {
        "--tls-port",     "7953",     "--tls-cert-file",    "/cert.pem",
        "--tls-key-file", "/key.pem", "--tls-auth-clients", "yes",
    };
    {
        StderrSilencer quiet;
        if (tomo::parse_config_args(missing_ca_args, missing_ca, missing_ca_state, 2, "test") !=
                tomo::kConfigParsed ||
            tomo::validate_config(missing_ca) != tomo::kConfigError)
            fail("client-auth TLS boot without a CA was accepted");
    }

    const std::string refusal = "--read-local 1 requires --thread-mode 1s\n";
    if (rejection_text({"--read-local", "1"}, true) != refusal ||
        rejection_text({"--read-local", "1", "--thread-mode", "2s"}, true) != refusal)
        fail("split local-read refusal differs");
    for (const char* mode : {"1s", "fused"}) {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({"--read-local", "1", "--thread-mode", mode},
                                   cfg, state, 2, "test") != tomo::kConfigParsed ||
            tomo::validate_config(cfg) != tomo::kConfigParsed)
            fail("fused local reads refused");
    }
    {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        std::vector<std::string> storage = {"--read-local", "1", "--thread-mode", "split"};
        std::vector<size_t> ends = {2, 4};
        StderrSilencer quiet;
        if (tomo::parse_config_file(storage, ends, cfg, state, "droprl2s") != tomo::kConfigParsed ||
            tomo::validate_config(cfg) != tomo::kConfigError)
            fail("conf-file split local reads accepted");
        if (tomo::parse_config_args({"--thread-mode", "1s"}, cfg, state, 2, "test") !=
                tomo::kConfigParsed || tomo::validate_config(cfg) != tomo::kConfigParsed)
            fail("CLI fused override of conf-file refused");
    }
    const std::string reorder_refusal = "--reorder 1 requires --thread-mode 1s\n";
    if (rejection_text({"--reorder", "1"}, true) != reorder_refusal ||
        rejection_text({"--reorder", "1", "--thread-mode", "2s"}, true) != reorder_refusal)
        fail("split reorder refusal differs");
    if (rejection_text({"--thread-mode", "2s", "--reorder", "1"}, true) != reorder_refusal)
        fail("reverse-order split reorder refusal differs");
    if (rejection_text({"--reorder", "1", "--thread-mode", "2s"}, true, true) != reorder_refusal ||
        rejection_text({"--thread-mode", "2s", "--reorder", "1"}, true, true) != reorder_refusal ||
        rejection_text({"--reorder", "1"}, true, true) != reorder_refusal)
        fail("conf-file reorder refusal text differs");
    for (const char* mode : {"1s", "2s", "split"}) {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({"--thread-mode", mode, "--reorder", "0"},
                                   cfg, state, 2, "test") != tomo::kConfigParsed ||
            tomo::validate_config(cfg) != tomo::kConfigParsed)
            fail("reorder zero refused");
    }
    for (const char* mode : {"1s", "fused"}) {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        if (tomo::parse_config_args({"--reorder", "1", "--thread-mode", mode},
                                   cfg, state, 2, "test") != tomo::kConfigParsed ||
            tomo::validate_config(cfg) != tomo::kConfigParsed)
            fail("fused reorder refused");
    }
    {
        tomo::Config cfg;
        tomo::ConfigParseState state;
        std::vector<std::string> storage = {"--reorder", "1", "--thread-mode", "split"};
        std::vector<size_t> ends = {2, 4};
        StderrSilencer quiet;
        if (tomo::parse_config_file(storage, ends, cfg, state, "reordersplit") != tomo::kConfigParsed ||
            tomo::validate_config(cfg) != tomo::kConfigError)
            fail("conf-file split reorder accepted");
        if (tomo::parse_config_args({"--thread-mode", "1s"}, cfg, state, 2, "test") !=
                tomo::kConfigParsed || tomo::validate_config(cfg) != tomo::kConfigParsed)
            fail("CLI fused override of conf-file refused");
    }
    return 0;
}
