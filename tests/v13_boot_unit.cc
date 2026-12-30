// Standalone audit assertions. No Server, threads, files for writing, or sockets.
// Adapted from b01542892e32:tests/v13_boot_unit.cc after split retirement. Pass the shipped tomokv.conf path as argv[1]
// (default: ./tomokv.conf). A FAIL line names a check that demonstrates an audit finding.
#include "src/core/hw_facts.h"
#include "src/cmd/notify.h"
#include "src/core/config.h"
#include "src/core/placement.h"
#include "src/core/worker_budget.h"
#include "src/core/scan_spread.h"

namespace {
using namespace tomo;
unsigned checks = 0, failures = 0;

void check(bool passed, const std::string& label) {
    ++checks;
    if (!passed) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", label.c_str());
    }
}

bool accepted(const std::vector<const char*>& tokens) {
    Config cfg;
    ConfigParseState state;
    return parse_config_args(tokens, cfg, state, 2, "fixture") == kConfigParsed &&
           validate_config(cfg) == kConfigParsed;
}

void check_defaults(const char* conf) {
    std::vector<std::string> storage;
    std::vector<size_t> ends;
    Config cfg;
    ConfigParseState state;
    check(load_conf_file(conf, storage, &ends) &&
              parse_config_file(storage, ends, cfg, state, "fixture") == kConfigParsed &&
              validate_config(cfg) == kConfigParsed && cfg.databases == 16 &&
              cfg.port == 6379 && cfg.key_lb == 1 && cfg.client_lb == 1,
          "shipped file and build defaults");
    for (size_t i = 0; i < kProcessConfigCount; ++i) {
        const auto& spec = process_configs[i];
        std::string result, error;
        const std::string name(spec.name);
        const char* input = name == "replicaof" || name == "slaveof" ? "no one" : spec.value;
        check(cfg_process_normalize(i, Slice(input), result, error) && result == spec.value,
              "normalize default " + name);
        if (spec.choices && std::strcmp(spec.choices, "integer") == 0) {
            for (const char* malformed : {"01", "+1", "1 "})
                check(!cfg_process_normalize(i, Slice(malformed), result, error),
                      "canonical integer " + name);
        }
    }
}

// The memory of the machines in docs/PORTABILITY.md, and of small containers on a large host.
void check_memory_budget() {
    constexpr uint64_t mb = 1 << 20, gb = 1 << 30;
    const struct { const char* name; uint64_t memory; uint32_t uring, epoll; } rows[] = {
        {"nothing named", UINT64_MAX, 128, 128}, {"M9, 768 GB", 768 * gb, 128, 128}, {"M1, 125 GB", 125 * gb, 128, 128},
        {"M2, 32 GB", 32 * gb, 128, 128}, {"M3, 16 GB", 16 * gb, 128, 128}, {"M6, 8 GB", 8 * gb, 102, 128},
        {"M8, 4 GB", 4 * gb, 63, 81}, {"1 GB", gb, 24, 27}, {"M7, 512 MB", 512 * mb, 13, 15}, {"256 MB", 256 * mb, 7, 8},
        {"64 MB", 64 * mb, 2, 2}, {"1 MB", mb, 1, 1}, {"none", 0, 1, 1}};
    for (const auto& row : rows)
        for (bool io_uring : {true, false}) {
            const uint32_t fed = workers_fed(row.memory, 10000, 4096, io_uring);
            check(fed == (io_uring ? row.uring : row.epoll), std::string("workers fed by ") + row.name);
            const auto bytes = [&](uint32_t workers) { return empty_server_bytes(workers, 10000, 4096, io_uring); };
            check(fed == 1 || bytes(fed) <= row.memory / rounds::share, "an empty server takes a small part");
            check(fed == kMaxThreads || bytes(fed + 1) > row.memory / rounds::share, "and no worker less than that");
        }
    // A publication filter belongs to a shard even when a recovered count
    // differs from the default. The retirement FIFO belongs to a worker.
    for (bool uring : {false, true}) {
        for (auto shards : {Config::kShardsAuto, 16u, kMaxShards}) {
            const ReadLocalFootprint local{384 * 1024, 64 * 1024, shards};
            uint64_t previous = 0;
            for (uint32_t w = 1; w <= kMaxThreads; ++w) {
                const auto bytes = empty_server_bytes(w, 10000, 4096, uring, local);
                const auto stores = shards == Config::kShardsAuto ? cfg_default_shards(w) : shards;
                check(bytes - empty_server_bytes(w, 10000, 4096, uring) == stores * local.store + w * local.owner,
                      "read-local boot state counted once per owner and store, zero when off");
                check(bytes > previous, "adding a worker always costs memory");
                previous = bytes;
                const auto limit = bytes * rounds::share;
                check(workers_fed(limit, 10000, 4096, uring, local) == w &&
                          workers_fed(limit - 1, 10000, 4096, uring, local) == std::max(1u, w - 1),
                      "the last eligible worker fits exactly, with at least one mandatory");
            }
        }
    }
    check(!shares_cpus({}, 128, 256) && !shares_cpus({}, 128, 16) && !shares_cpus({}, 13, 4), "a machine of its own");
    check(shares_cpus(1.5, 128, 256) && shares_cpus(1.0, 128, 2) && shares_cpus(128.0, 128, 256), "a quota for a part of the CPUs");
    check(!shares_cpus(1.5, 128, 2) && !shares_cpus(4.0, 128, 4), "a quota for all of them");
    check(shares_cpus({}, 13, 256) && shares_cpus(64.0, 13, 32), "memory for a part of them");
}

void check_placement() {
    cpu_set_t allowed{};
    if (sched_getaffinity(0, sizeof(allowed), &allowed) || CPU_COUNT(&allowed) < 8) {
        check(false, "fixture requires eight allowed CPUs");
        return;
    }
    std::vector<int> cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < 8; ++cpu)
        if (CPU_ISSET(cpu, &allowed)) cpus.push_back(cpu);
    for (unsigned n : {4u, 8u}) {
        for (bool uneven : {false, true}) {
            std::string spec;
            for (unsigned i = 0; i < n; ++i) {
                if (i) spec += uneven && i == 1 ? ',' : '+';
                spec += std::to_string(cpus[i]);
            }
            Topology topo;
            Placement p;
            if (!topo.declare(spec.c_str())) {
                check(false, "declare synthetic cache domains");
                continue;
            }
            check(p.build_fused(topo, nullptr) && p.total_threads() == n &&
                      p.ex_threads().size() == n && p.assign_shard_homes(8 * n),
                  "fused geometry " + spec);
        }
    }
}
void topology_trials();
}  // namespace

int main(int argc, char** argv) {
    check_defaults(argc > 1 ? argv[1] : "tomokv.conf");
    check_placement();
    check_memory_budget();

    check(accepted({"--port", "0", "--unixsocket", "test.sock"}), "Unix-only control");
    check(!accepted({"--port", "0"}), "boot with no listeners");
    const std::vector<std::string> file{"--dir","other","--dbfilename","custom.tomo",
        "--appendfilename","alternate.aof","--appenddirname","log"};
    for (const char* option : {"--dir", "--dbfilename", "--appendfilename", "--appenddirname",
                               "--hash", "--unixsocket", "--tls-protocols", "--tls-ciphers", "--aclfile",
                               "--tls-cert-file", "--tls-key-file", "--tls-ca-cert-file",
                               "--tls-ca-cert-dir", "--tls-ciphersuites"}) {
        Config cfg;
        ConfigParseState state;
        check(parse_config_file(file, {2,4,6,8}, cfg, state, "test") == kConfigParsed &&
              validate_config(cfg) == kConfigParsed, "custom file");
        check(parse_config_args({option}, cfg, state, 2, "test") == kConfigError,
              std::string("missing CLI value ") + option);
    }
    for (const char* ratio : {"6:2", "6:2:", "6:2extra", "6:2:ex", "-1:2", "4294967296:1"})
        check(!accepted({"--ratio", ratio}), std::string("retired ratio ") + ratio);
    check(accepted({"--unixsocket", "", "--tls-ciphers", "", "--aclfile", ""}),
          "explicit empty values");
    check(accepted({"--port", "0", "--tls-port", "24001", "--tls-cert-file", "cert",
                    "--tls-key-file", "key", "--tls-auth-clients", "no"}), "TLS-only control");
    topology_trials();
    std::printf("settings=%zu checks=%u failures=%u\n", tomo::kProcessConfigCount, checks, failures);
    return failures ? 1 : 0;
}

// Identical kernel inputs for the c1 reader and the K0 projection. No host pin or sysfs
// mutation. The fake kernel requires a large destination mask on a sparse machine.
namespace {
hw::CpuMap kernel;
std::string siblings;
}
extern "C" int __real_sched_getaffinity(pid_t, size_t, cpu_set_t*);
extern "C" int __wrap_sched_getaffinity(pid_t id, size_t bytes, cpu_set_t* out) {
    if (kernel.usable.empty()) return __real_sched_getaffinity(id, bytes, out);
    if (bytes < CPU_ALLOC_SIZE(kernel.usable.back() + 1)) {
        errno = EINVAL;
        return -1;
    }
    CPU_ZERO_S(bytes, out);
    for (int cpu : kernel.usable) CPU_SET_S(cpu, bytes, out);
    return 0;
}
extern "C" FILE* __real_fopen(const char*, const char*);
extern "C" FILE* __wrap_fopen(const char* path, const char* mode) {
    int id, n = 0;
    if (kernel.usable.empty() ||
        std::sscanf(path, "/sys/devices/system/cpu/cpu%d/%n", &id, &n) != 1 || !n)
        return __real_fopen(path, mode);
    if (std::strcmp(path + n, "topology/thread_siblings_list") ||
        kernel.siblings.at(id).empty()) return nullptr;
    siblings.clear();
    for (int cpu : kernel.siblings.at(id))
        siblings += (siblings.empty() ? "" : ",") + std::to_string(cpu);
    return fmemopen(siblings.data(), siblings.size(), "r");
}

namespace {
void topology_trials() {
    for (unsigned workers : {1u, 31u, 32u, 33u, 64u, 128u}) {
        const auto shards = cfg_default_shards(workers);
        check(shards == std::min(workers * 8, 256u), "fresh-store geometry control");
        for (bool spread : {false, true}) {
            ScanCursor c{shards - 1, spread ? shards - 1 : 0, ScanCursor::max_position, spread};
            auto decoded = ScanCursor::decode(c.encode());
            check(decoded.valid(shards) && decoded.shard == c.shard && decoded.start == c.start &&
                  decoded.position == c.position && decoded.spread == spread,
                  "last SCAN shard and maximum position");
        }
    }
    auto shape = [](const std::vector<std::vector<int>>& cores) {
        kernel = {};
        for (auto& group : cores) {
            for (int id : group) {
                kernel.usable.push_back(id);
                if (id >= int(kernel.siblings.size())) kernel.siblings.resize(id + 1);
                kernel.siblings[id] = group;
            }
        }
        kernel.l3.resize(kernel.siblings.size());
        std::sort(kernel.usable.begin(), kernel.usable.end());
    };
    auto trial = [](const char* name, unsigned count, const char* spec = nullptr, double quota = 0) {
        Topology t;
        Placement p;
        bool ok = t.discover(kernel) && p.build_fused(t, spec, quota);
        std::vector<int> ids;
        if (ok) {
            for (const auto& item : p.threads()) {
                check(item.id == ids.size() && t.domain_of(item.cpu) != kNoDomain &&
                      std::find(ids.begin(), ids.end(), item.cpu) == ids.end(), "dense unique ID");
                ids.push_back(item.cpu);
            }
            check(p.ex_threads() == p.ifid_threads() && p.assign_shard_homes(256) &&
                  p.shard_home(255) == 255 % ids.size(), "packed shard / last owner");
        }
        check(count ? ok && ids.size() == count : !ok, name);
        return ids;
    };
    shape({{0,128}, {1}, {2}});
    kernel.siblings[1] = {1,129};
    kernel.siblings[2] = {2,130};
    // One worker for each core first, the second threads after that, and no CPU is left out for its sibling's sake.
    check(trial("siblings outside the mask", 4) == std::vector<int>({0,1,2,128}), "every allowed CPU");
    trial("explicit half of a core", 1, "ifid@0");
    trial("valid explicit", 2, "ifid@0,ex@128");
    shape({{0,128}, {1,129}, {2,130}});
    check(trial("quota of three cores", 3, nullptr, 3) == std::vector<int>({0,1,2}), "a core for each");
    check(trial("quota of one and a half", 2, nullptr, 1.5) == std::vector<int>({0,1}), "two cores");
    check(trial("quota beyond the cores", 5, nullptr, 5) == std::vector<int>({0,1,2,128,129}),
          "cores first, then second threads");
    trial("explicit placement retains all pairs", 6,
          "ifid@0,ifid@1,ifid@2,ex@128,ex@129,ex@130", 4);
    shape({{1,2,3,4}});
    trial("SMT4", 4);
    trial("SMT4 explicit partial", 2, "ifid@1,ex@2");
    shape({{0,1,2,3,4,5,6,7}, {8,9,10,11,12,13,14,15}});
    check(trial("SMT8 beyond the cores", 12, nullptr, 12) ==
              std::vector<int>({0,1,2,3,4,5,8,9,10,11,12,13}), "one more on each core at a time");
    check(trial("SMT8 one for each core", 2, nullptr, 2) == std::vector<int>({0,8}), "two cores");
    shape({{1}, {7}});
    kernel.siblings[1].clear();
    trial("missing sibling and L3", 2);
    kernel.siblings[1] = {1};
    trial("duplicate explicit", 0, "ifid@7,ifid@7");
    shape({{3}, {CPU_SETSIZE + 17}});
    check(hw::affinity() == kernel.usable, "dynamic affinity");
    check(hw::cpu_list(std::to_string(kernel.usable.back())).size() == 1, "large sysfs ID");
    trial("sparse", 2);
    const auto spec = "ifid@" + std::to_string(kernel.usable.back());
    trial("explicit high CPU", 1, spec.c_str());
    for (unsigned n : {4u, 8u, 16u, 127u, 128u, 129u, 256u}) {
        std::vector<std::vector<int>> cores;
        std::string list;
        for (unsigned cpu = 0; cpu < n; ++cpu) {
            cores.push_back({int(cpu)});
            list += (cpu ? ",ifid@" : "ifid@") + std::to_string(cpu);
        }
        shape(cores);
        trial(("allowed " + std::to_string(n)).c_str(), std::min(n, kMaxThreads));
        trial("explicit ceiling", n > kMaxThreads ? 0 : n, list.c_str());
        trial("finite quota", 4, nullptr, 4);
    }
    // 128 cores of two threads each: the worker limit is no reason to leave half of the cores idle.
    std::vector<std::vector<int>> pairs;
    std::vector<int> first;
    for (int id = 0; id < 128; ++id) {
        pairs.push_back({id, id + 128});
        first.push_back(id);
    }
    shape(pairs);
    check(trial("256 CPUs on 128 cores", 128) == first, "a worker on every core");
    std::vector<std::vector<int>> oversized;
    for (int id = 0; id <= CPU_SETSIZE; ++id) oversized.push_back({id});
    shape(oversized);
    check(hw::affinity() == kernel.usable, "more than CPU_SETSIZE eligible CPUs");
    trial("large affinity bounded before worker allocation", kMaxThreads);
    NotifyMask mask;
    for (auto id : {63u,64u,kMaxThreads - 1}) check(mask.set(id), "non-aliasing worker bit");
    check(mask.take(0) == 1ull<<63 && mask.take(1) == (1ull<<63 | 1), "last mask word");
}
}
