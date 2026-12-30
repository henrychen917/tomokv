#include "info_stats.h"
#include "info_compat.h"
#include "scripting.h"

#include "../core/server.h"
#include "../core/hw_facts.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/random.h>
#include <sys/resource.h>
#include <link.h>
#include <sched.h>
#include <unistd.h>

// Defined by the server's main; a test links without it.
namespace tomokv_hw {
const Facts& facts() __attribute__((weak));
}

namespace tomo {
namespace {

constexpr size_t kSampleWindow = 16;

struct InfoStatsState {
    std::mutex mu;
    uint64_t last_sample_ns = 0;
    std::array<uint64_t, 3> last{};
    std::array<std::array<uint64_t, kSampleWindow>, 3> samples{};
    std::array<uint64_t, 3> rates{};
    uint64_t memory = 0;  // as of the last tick
    uint64_t memory_peak = 0;
    size_t cursor = 0;
};

InfoStatsState g_info_stats;
std::array<char, 41> g_run_id{};
std::string g_executable;
std::string g_config_file;

uint64_t used_memory(const Server& server) {
    const auto totals = server.pressure_totals();
    const auto objects = totals.objects, keys = totals.keys;
    constexpr uint64_t overhead = FlatStore::kSlotOverheadPerKey;
    if (keys > (std::numeric_limits<uint64_t>::max() - objects) / overhead)
        return std::numeric_limits<uint64_t>::max();
    const auto base = objects + keys * overhead;
    return base + std::min(UINT64_MAX - base, totals.extra());
}

// Called with the cold mutex held. Startup/reset retain all sixteen zero slots,
// so the arithmetic mean has Redis's warm-up and decay, independent of INFO polls.
void sample(uint64_t sampled_ns, const std::array<uint64_t, 3>& totals, uint64_t memory) {
    const uint64_t elapsed = sampled_ns - g_info_stats.last_sample_ns;
    if (!elapsed) return;
    for (size_t metric = 0; metric < totals.size(); ++metric) {
        const uint64_t delta = totals[metric] >= g_info_stats.last[metric]
                                   ? totals[metric] - g_info_stats.last[metric]
                                   : 0;
        auto& samples = g_info_stats.samples[metric];
        samples[g_info_stats.cursor] = static_cast<uint64_t>(
            (static_cast<unsigned __int128>(delta) * 1000000000ull) / elapsed);
        unsigned __int128 sum = 0;
        for (uint64_t value : samples) sum += value;
        g_info_stats.rates[metric] = static_cast<uint64_t>(sum / kSampleWindow);
    }
    g_info_stats.cursor = (g_info_stats.cursor + 1) % kSampleWindow;
    g_info_stats.last_sample_ns = sampled_ns;
    g_info_stats.last = totals;
    g_info_stats.memory_peak = std::max(g_info_stats.memory_peak, memory);
}

}  // namespace

void info_stats_init(Server* server) {
    // command_bind_server runs once, before workers start. RESETSTAT must never
    // change identity, even when the server was booted without a configuration file.
    if (!g_run_id[0]) {
        std::array<unsigned char, 20> random{};
        size_t filled = 0;
        while (filled < random.size()) {
            const ssize_t count = ::getrandom(random.data() + filled, random.size() - filled, 0);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                std::perror("INFO run_id getrandom");
                std::abort();
            }
            filled += static_cast<size_t>(count);
        }
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < random.size(); ++i) {
            g_run_id[i * 2] = hex[random[i] >> 4];
            g_run_id[i * 2 + 1] = hex[random[i] & 15];
        }
        if (char* path = ::realpath("/proc/self/exe", nullptr)) {
            g_executable = path;
            std::free(path);
        } else {
            std::perror("INFO executable realpath");
            std::abort();
        }
        if (server && server->cfg().conf_path) {
            if (char* path = ::realpath(server->cfg().conf_path, nullptr)) {
                g_config_file = path;
                std::free(path);
            } else {
                std::perror("INFO config_file realpath");
                std::abort();
            }
        }
    }
    info_stats_reset(0, server ? used_memory(*server) : 0);
}

static std::array<uint64_t, 3> count_totals(Server& server) {
    std::array<uint64_t, 3> totals{};
    for (uint32_t t = 0; t < server.nthreads(); ++t) {
        ThreadCtx& thread = server.thread(t);
        totals[0] += thread.total_commands();
        totals[1] += thread.sig().net_input_bytes.load(std::memory_order_relaxed);
        totals[2] += thread.sig().net_output_bytes.load(std::memory_order_relaxed);
    }
    return totals;
}

bool /* TOMO_TOOL_BIND info_stats_tick */ info_stats_tick(Server& server) {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    const uint64_t sampled_ns = now_ns();
    const auto totals = count_totals(server);
    const uint64_t dataset = used_memory(server);
    const bool same = totals == g_info_stats.last && dataset == g_info_stats.memory;
    server.note_dataset_bytes(dataset);
    g_info_stats.memory = dataset;
    sample(sampled_ns, totals, dataset);
    return same && g_info_stats.samples == decltype(g_info_stats.samples){};
}

bool info_stats_quiet(Server& server) {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    return count_totals(server) == g_info_stats.last && used_memory(server) == g_info_stats.memory;
}

void info_stats_resume() {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    g_info_stats.last_sample_ns = now_ns();
}

std::array<uint64_t, 3> info_stats_rates() {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    return g_info_stats.rates;
}

uint64_t info_stats_observe_memory(uint64_t memory) {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    g_info_stats.memory_peak = std::max(g_info_stats.memory_peak, memory);
    return g_info_stats.memory_peak;
}

void info_stats_reset(uint64_t operations, uint64_t memory, uint64_t input, uint64_t output) {
    std::lock_guard<std::mutex> lock(g_info_stats.mu);
    g_info_stats.last_sample_ns = now_ns();
    g_info_stats.last = {operations, input, output};
    g_info_stats.samples = {};
    g_info_stats.rates = {};
    g_info_stats.memory_peak = memory;
    g_info_stats.cursor = 0;
}

Server::PressureTotals Server::pressure_totals() const {
    PressureTotals total;
    const auto limit = live_maxmemory_.load(std::memory_order_relaxed);
    total.ceiling = limit ? std::min(limit, view_ceiling_) : view_ceiling_;
    for (uint32_t i = 0; i < nshards(); ++i) {
        const auto& sh = shard(i);
        const auto& state = sh.store().embed_fit_stats();
        const auto cached = state.published_cached.load(std::memory_order_relaxed);
        const auto retained = state.published_retained.load(std::memory_order_relaxed);
        const auto objects = sh.published_dataset_bytes();
        const auto keys = sh.published_size();
        total.objects += objects;
        total.keys += keys;
        total.cached += cached;
        total.retained += retained;
        if (!read_local_enabled()) continue;
        const auto* cache = sh.store().hash_view_cache_stats();
        if (!cache) continue;
        const auto [physical, live, reserved] = cache->usage();
        total.physical += physical;
        total.directory += cache->directory;
        total.live += live;
        total.limit += cache->limit;
        total.reserved += reserved;
        total.shed += cache->shed.load(std::memory_order_relaxed);
        total.refused += cache->count(HashViewCounter::RefusedBudget);
        // A view may take what its shard's part of the view ceiling leaves, and under a memory
        // limit no more than the server's one budget has free (FlatStore::hash_view_reserve).
        const auto share = memory_share(total.ceiling, nshards(), i);
        const uint64_t used = objects + uint64_t(keys) * FlatStore::kSlotOverheadPerKey + cached +
                              retained + physical + reserved;
        if (used <= share)
            total.headroom += share - used;
        else
            total.debt += used - share;
    }
    if (limit) {
        total.headroom = std::min(total.headroom, memory_budget_.free_bytes());
        total.debt = std::max(total.debt, memory_budget_.debt());
    }
    return total;
}

MemoryLook Server::memory_look(uint32_t self, bool trusting) const {
    struct Shards {
        const Server& server;
        const uint32_t self;
        const FlatStore& store(uint32_t i) const {
            return server.shard(static_cast<int32_t>(i)).store();
        }
        bool counted(uint32_t i) const {
            const uint32_t owner = server.worker_of_shard(static_cast<int32_t>(i));
            return owner == self || server.asleep(owner);
        }
        uint64_t unused(uint32_t i) const { return store(i).published_unused(); }
        uint64_t leaving(uint32_t i) const { return store(i).published_leaving(); }
        uint64_t evictable(uint32_t i) const { return store(i).published_evictable(); }
    };
    return tomo::memory_look(memory_budget_, Shards{*this, self}, trusting);
}

uint64_t Server::script_crossshard_max_bytes() const {
    const uint64_t memory = physical_memory_ ? physical_memory_ : UINT64_MAX;
    const uint64_t held = dataset_bytes_.load(std::memory_order_relaxed) +
                          function_library_bytes() + script_source_bytes();
    return memory - std::min(memory, held);
}

// A tick's sample serves until it would refuse. Refusals go by the dataset as it is now.
bool Server::script_copy_reserve(uint64_t bytes) {
    const uint64_t copies = script_copy_bytes_.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (copies <= script_crossshard_max_bytes()) return true;
    note_dataset_bytes(used_memory(*this));
    if (copies <= script_crossshard_max_bytes()) return true;
    script_copy_release(bytes);
    return false;
}

uint64_t Server::script_crossshard_workbench_bytes(uint64_t wanted) {
    const uint64_t maxmemory = live_maxmemory_.load(std::memory_order_acquire);
    if (!maxmemory) return UINT64_MAX;
    if (wanted > std::max(maxmemory, dataset_bytes_.load(std::memory_order_relaxed)))
        note_dataset_bytes(used_memory(*this));
    return std::max(maxmemory, dataset_bytes_.load(std::memory_order_relaxed));
}

// Share the mount-root and ancestor parsing with serverless boots, which
// do not link main's process-wide hardware snapshot.
uint64_t Server::detect_physical_memory() {
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (pages <= 0 || page_size <= 0 || uint64_t(pages) > UINT64_MAX / page_size) return 0;
    tomokv_hw::Facts facts;
    facts.page_bytes = page_size;
    tomokv_hw::detail::cgroups(facts, "");
    return std::min(uint64_t(pages) * page_size, facts.memory_limit.value_or(UINT64_MAX));
}

// The processor caches that this process can use, together.
uint64_t Server::detect_cpu_cache(uint32_t workers) {
    uint64_t bytes = 0;
    if (tomokv_hw::facts) {
        bytes = tomokv_hw::outer_cache_bytes(tomokv_hw::facts().cpus, workers);
    } else {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        std::vector<tomokv_hw::Cpu> cpus;
        if (!::sched_getaffinity(0, sizeof(allowed), &allowed))
            for (int id = 0; id < CPU_SETSIZE; ++id)
                if (CPU_ISSET(id, &allowed)) cpus.push_back(tomokv_hw::read_cpu("", id));
        bytes = tomokv_hw::outer_cache_bytes(cpus, workers);
    }
    // A virtual machine can hide its caches in sysfs; the C library asks the processor itself.
    for (const int name : {_SC_LEVEL3_CACHE_SIZE, _SC_LEVEL2_CACHE_SIZE})
        if (!bytes) bytes = std::max(0L, ::sysconf(name));
    return bytes;
}

void info_stats_memory_fields(std::string& body, uint64_t allocated, uint64_t resident,
                              uint64_t physical_memory) {
    std::vector<std::pair<std::string, std::string>> config;
    command_config_snapshot(config);
    const char* maxmemory = "0";
    const char* policy = "noeviction";
    for (const auto& item : config) {
        if (item.first == "maxmemory") maxmemory = item.second.c_str();
        if (item.first == "maxmemory-policy") policy = item.second.c_str();
    }
    body += "maxmemory_human:" + info_memory_human(std::strtoull(maxmemory, nullptr, 10)) + "\r\n";
    body += "total_system_memory:" + std::to_string(physical_memory) + "\r\n";
    body += "total_system_memory_human:" + info_memory_human(physical_memory) + "\r\n";
    // Compare jemalloc resident/allocated on the same process-wide basis. The
    // dataset-only admission budget is not an allocator fragmentation denominator.
#if TOMO_SINGLE_DATABASE
    char fields[192];
    const int count = std::snprintf(
        fields, sizeof(fields),
        "maxmemory:%s\r\nmaxmemory_policy:%s\r\nmem_fragmentation_ratio:%.2f\r\n", maxmemory,
        policy, allocated && resident ? double(resident) / double(allocated) : 1.0);
#else
    const auto scripting = script_stats();
    const auto functions = function_stats();
    char fields[384];
    const int count =
        std::snprintf(fields, sizeof(fields),
                      "number_of_cached_scripts:%llu\r\nnumber_of_functions:%llu\r\n"
                      "number_of_libraries:%llu\r\n"
                      "maxmemory:%s\r\nmaxmemory_policy:%s\r\nmem_fragmentation_ratio:%.2f\r\n",
                      static_cast<unsigned long long>(scripting.cached_scripts),
                      static_cast<unsigned long long>(functions.functions),
                      static_cast<unsigned long long>(functions.libraries), maxmemory, policy,
                      allocated && resident ? double(resident) / double(allocated) : 1.0);
#endif
    if (count > 0 && static_cast<size_t>(count) < sizeof(fields)) body.append(fields, count);
}

// `maxmemory_leased` is what the stores (and nothing else) hold of the limit; free and debt are
// its distance from the limit on either side. The grants are summed over the stores, each of
// which counts on its own line: taking from the budget must not add a second shared write.
void info_stats_budget_fields(std::string& body, const Server& server) {
    const MemoryBudget& budget = server.memory_budget();
    const uint64_t leased = budget.leased.load(std::memory_order_relaxed);
    uint64_t grants = 0, loans = 0;
    for (uint32_t i = 0; i < server.nshards(); ++i) {
        const FlatStore& store = server.shard(static_cast<int32_t>(i)).store();
        grants += store.lease_grants();
        loans += store.lease_loans();
    }
    char fields[224];
    const int count = std::snprintf(
        fields, sizeof(fields),
        "maxmemory_leased:%llu\r\nmaxmemory_free:%llu\r\nmaxmemory_debt:%llu\r\n"
        "maxmemory_lease_grants:%llu\r\nmaxmemory_loans:%llu\r\n",
        static_cast<unsigned long long>(leased),
        static_cast<unsigned long long>(budget.free_bytes()),
        static_cast<unsigned long long>(budget.debt()), static_cast<unsigned long long>(grants),
        static_cast<unsigned long long>(loans));
    if (count > 0 && static_cast<size_t>(count) < sizeof(fields)) body.append(fields, count);
}

// The source texts and libraries that every worker shares, by the names Redis gives them.
void info_stats_script_memory(std::string& body) {
    const uint64_t scripts = script_source_bytes(), functions = function_library_bytes();
    body += "used_memory_scripts_eval:" + std::to_string(scripts) + "\r\n";
    body += "used_memory_functions:" + std::to_string(functions) + "\r\n";
    body += "used_memory_scripts:" + std::to_string(scripts + functions) + "\r\n";
    body += "used_memory_scripts_human:" + info_memory_human(scripts + functions) + "\r\n";
}

const char* info_run_id() { return g_run_id.data(); }
const char* info_executable() { return g_executable.c_str(); }
const char* info_config_file() { return g_config_file.c_str(); }

void info_stats_cpu_fields(std::string& body) {
    rusage self{}, children{};
    if (getrusage(RUSAGE_SELF, &self)) self = {};
    if (getrusage(RUSAGE_CHILDREN, &children)) children = {};
    const auto seconds = [](timeval t) { return double(t.tv_sec) + double(t.tv_usec) / 1000000; };
    // INFO runs on a connection owner. RUSAGE_THREAD here would report that
    // worker, not the process's main thread. Linux exposes the latter by TID.
    std::ifstream file("/proc/self/task/" + std::to_string(getpid()) + "/stat");
    std::string line, ignored;
    std::getline(file, line);
    const auto end = line.rfind(')');
    std::istringstream fields(end == std::string::npos ? std::string{} : line.substr(end + 2));
    for (unsigned i = 0; i < 11; ++i) fields >> ignored;
    uint64_t user = 0, system = 0;
    fields >> user >> system;
    long ticks = sysconf(_SC_CLK_TCK);
    if (!fields || ticks <= 0) {
        user = system = 0;
        ticks = 1;
    }
    char out[512];
    const int size =
        std::snprintf(out, sizeof(out),
                      "# CPU\r\nused_cpu_sys:%.6f\r\nused_cpu_user:%.6f\r\n"
                      "used_cpu_sys_children:%.6f\r\nused_cpu_user_children:%.6f\r\n"
                      "used_cpu_sys_main_thread:%.6f\r\nused_cpu_user_main_thread:%.6f\r\n",
                      seconds(self.ru_stime), seconds(self.ru_utime), seconds(children.ru_stime),
                      seconds(children.ru_utime), double(system) / ticks, double(user) / ticks);
    body.append(out, size);
}

void info_stats_build_fields(std::string& body) {
    // Redis's field names identify this executable, never the oracle's build.
#ifndef TOMO_INFO_GIT_SHA1
#define TOMO_INFO_GIT_SHA1 "00000000"
#define TOMO_INFO_GIT_DIRTY "0"
#endif
    body += "redis_git_sha1:" TOMO_INFO_GIT_SHA1 "\r\nredis_git_dirty:" TOMO_INFO_GIT_DIRTY
            "\r\nredis_build_id:";
    std::string id;
    dl_iterate_phdr(
        [](dl_phdr_info* image, size_t, void* context) {
            if (image->dlpi_name && *image->dlpi_name) return 0;
            auto& id = *static_cast<std::string*>(context);
            for (unsigned i = 0; i < image->dlpi_phnum; ++i) {
                const auto& segment = image->dlpi_phdr[i];
                if (segment.p_type != PT_NOTE) continue;
                const auto* p =
                    reinterpret_cast<const unsigned char*>(image->dlpi_addr + segment.p_vaddr);
                const auto* end = p + segment.p_memsz;
                while (size_t(end - p) >= sizeof(ElfW(Nhdr))) {
                    const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(p);
                    const size_t name = (size_t(note->n_namesz) + 3) & ~size_t{3};
                    const size_t data = (size_t(note->n_descsz) + 3) & ~size_t{3};
                    if (sizeof(*note) + name + data > size_t(end - p)) break;
                    if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4 &&
                        !std::memcmp(p + sizeof(*note), "GNU", 4)) {
                        // Redis exposes an unpadded 64-bit hexadecimal build identity.
                        // Use this executable's build-id prefix, never the oracle's ID.
                        const auto* bytes = p + sizeof(*note) + name;
                        uint64_t identity = 0;
                        for (unsigned j = 0; j < std::min(note->n_descsz, 8u); ++j)
                            identity = (identity << 8) | bytes[j];
                        char hex[17];
                        std::snprintf(hex, sizeof(hex), "%llx",
                                      static_cast<unsigned long long>(identity));
                        id = hex;
                        return 1;
                    }
                    p += sizeof(*note) + name + data;
                }
            }
            return 1;
        },
        &id);
    body += id.empty() ? "0" : id;
    body += "\r\n";
}

}  // namespace tomo
