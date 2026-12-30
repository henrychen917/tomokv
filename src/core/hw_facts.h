// Process boot facts. Only main populates the snapshot, before any worker
// starts. Nothing here chooses a policy, sizes a queue or creates a ring.
#ifndef TOMOKV_HW_FACTS_H
#define TOMOKV_HW_FACTS_H
#include <charconv>
#include <cstddef>
#include <dirent.h>
#include <string_view>
#include "../base/topology.h"
#include <bit>
#include <climits>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <time.h>
#include <unistd.h>
#include <liburing.h>
#ifdef TOMO_JEMALLOC
#include <jemalloc/jemalloc.h>
#endif

static_assert(std::endian::native == std::endian::little && sizeof(long) == 8 && sizeof(void*) == 8);

namespace tomokv_hw {

struct Cache {
    unsigned level = 0;
    std::string type;
    uint64_t bytes = 0, line_bytes = 0;
    std::vector<int> shared;
};
struct Cpu {
    int id;
    std::vector<int> siblings;
    std::vector<Cache> caches;
    uint64_t capacity = 0;  // how fast the kernel rates the core against the others, 0: it does not say

    const Cache* data_cache(unsigned level) const {
        for (const auto& cache : caches)
            if (cache.level == level && (cache.type == "Unified" || cache.type == "Data"))
                return &cache;
        return nullptr;
    }
    const Cache* l3() const { return data_cache(3); }
};

// Linux virtual files have no useful st_size. Read the full line, including
// long, sparse lists. An unavailable field remains empty.
inline std::string line(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "re");
    if (!file) return {};
    char* buf = nullptr;
    size_t size = 0;
    const auto n = ::getline(&buf, &size, file);
    std::fclose(file);
    std::string value;
    if (n > 0) value.assign(buf, n - (buf[n-1] == '\n'));
    std::free(buf);
    return value;
}
// All lines of such a file. With the C library too: how much of a C++ stream's constructor the compiler puts
// here depends on what else is in the file, and the server's engines have to need the same library symbols
// (tools/strict_engine_layout.py).
inline std::vector<std::string> lines(const std::string& path) {
    std::vector<std::string> rows;
    FILE* file = std::fopen(path.c_str(), "re");
    if (!file) return rows;
    char* buf = nullptr;
    size_t size = 0;
    for (ssize_t n; (n = ::getline(&buf, &size, file)) > 0;) rows.emplace_back(buf, n - (buf[n-1] == '\n'));
    std::fclose(file);
    std::free(buf);
    return rows;
}

inline std::vector<std::string> entries(const std::string& path) {
    std::vector<std::string> result;
    if (DIR* dir = opendir(path.c_str())) {
        while (auto* item = readdir(dir))
            if (item->d_name[0] != '.') result.emplace_back(item->d_name);
        closedir(dir);
        std::sort(result.begin(), result.end());
    }
    return result;
}

template <typename T>
inline bool number(std::string_view text, T& value, int base = 10) {
    if (text.empty()) return false;
    T result{};
    const auto end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, result, base);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return false;
    value = result;
    return true;
}

inline uint64_t bytes(std::string_view text) {
    if (text.empty()) return 0;
    uint64_t scale = 1;
    const auto suffix = std::string_view("KMGT").find(text.back());
    if (suffix != std::string_view::npos) {
        scale <<= 10 * (suffix + 1);
        text.remove_suffix(1);
    }
    uint64_t size;
    return number(text, size) && size <= UINT64_MAX / scale ? size * scale : 0;
}

// Parse kernel cpulists, including siblings that are outside the affinity
// mask. Kernel CPU IDs are signed ints throughout the placement interface.
inline std::vector<int> cpu_list(std::string_view text) {
    std::vector<int> result;
    while (!text.empty()) {
        const auto comma = text.find(',');
        const auto part = text.substr(0, comma);
        const auto dash = part.find('-');
        unsigned first, last;
        if (!number(part.substr(0, dash), first)) return {};
        last = first;
        if (dash != part.npos && !number(part.substr(dash + 1), last)) return {};
        if (last < first || last > INT_MAX) return {};
        for (unsigned cpu = first; cpu <= last; ++cpu) result.push_back(cpu);
        if (comma == text.npos) break;
        text.remove_prefix(comma + 1);
        if (text.empty()) return {};
    }
    std::sort(result.begin(), result.end());
    if (std::adjacent_find(result.begin(), result.end()) != result.end()) return {};
    return result;
}

inline Cpu read_cpu(const std::string& root, int id) {
    const auto path = root + "/sys/devices/system/cpu/cpu" + std::to_string(id);
    Cpu cpu{id, cpu_list(line(path + "/topology/thread_siblings_list")), {}};
    number(line(path + "/cpu_capacity"), cpu.capacity);
    if (!std::binary_search(cpu.siblings.begin(), cpu.siblings.end(), id))
        cpu.siblings.clear();
    for (const auto& index : entries(path + "/cache")) {
        if (!index.starts_with("index")) continue;
        const auto base = path + "/cache/" + index + "/";
        Cache cache;
        if (!number(line(base + "level"), cache.level)) continue;
        cache.type = line(base + "type");
        cache.bytes = bytes(line(base + "size"));
        number(line(base + "coherency_line_size"), cache.line_bytes);
        cache.shared = cpu_list(line(base + "shared_cpu_list"));
        cpu.caches.push_back(std::move(cache));
    }
    std::stable_sort(cpu.caches.begin(), cpu.caches.end(),
                     [](const auto& a, const auto& b) { return a.level < b.level; });
    return cpu;
}

// All the memory that several CPUs can reach without going to RAM: of every CPU its outermost named
// data cache, each cache counted once. So few workers cannot fill every cache of a large machine:
// no more caches count than there are workers, the largest first. 0 if no CPU names one.
inline uint64_t outer_cache_bytes(const std::vector<Cpu>& cpus, size_t workers) {
    std::vector<const Cache*> seen;
    for (const auto& cpu : cpus) {
        const Cache* outer = nullptr;
        for (const auto& cache : cpu.caches)
            if (cache.bytes && cache.type != "Instruction" && (!outer || cache.level > outer->level))
                outer = &cache;
        if (!outer) continue;
        if (!outer->shared.empty() &&
            std::any_of(seen.begin(), seen.end(), [&](const Cache* other) {
                return other->level == outer->level && other->shared == outer->shared;
            })) continue;
        seen.push_back(outer);
    }
    std::stable_sort(seen.begin(), seen.end(),
                     [](const Cache* a, const Cache* b) { return a->bytes > b->bytes; });
    uint64_t total = 0;
    for (size_t i = 0; i < std::min(seen.size(), workers); ++i) total += seen[i]->bytes;
    return total;
}

inline bool shared_l3_known(const std::vector<Cpu>& cpus) {
    if (cpus.empty()) return false;
    for (const auto& cpu : cpus) {
        const auto* cache = cpu.l3();
        if (!cache || !std::binary_search(cache->shared.begin(), cache->shared.end(), cpu.id))
            return false;
        for (const auto& other : cpus)
            if (std::binary_search(cache->shared.begin(), cache->shared.end(), other.id) &&
                (!other.l3() || other.l3()->shared != cache->shared)) return false;
    }
    return true;
}
// Machines are built from cores of several kinds (fast and slow ones in a laptop, groups of cores with more shared cache
// than others): a command takes a different time on each kind, for good. Alike are cores with the same rating
// and with caches of the same sizes, each shared by as many CPUs. A core of which nothing is known is like every
// other of which nothing is known.
inline std::vector<uint32_t> core_kinds(const std::vector<Cpu>& cpus) {
    std::vector<uint32_t> kinds;
    std::vector<std::vector<uint64_t>> seen;
    for (const auto& cpu : cpus) {
        std::vector<uint64_t> what{cpu.capacity};
        for (const auto& cache : cpu.caches)
            what.insert(what.end(), {cache.level, uint64_t(cache.type == "Instruction"), cache.bytes, cache.shared.size()});
        const auto at = std::find(seen.begin(), seen.end(), what);
        if (cpu.id < 0) continue;
        if (kinds.size() <= size_t(cpu.id)) kinds.resize(size_t(cpu.id) + 1);
        kinds[cpu.id] = uint32_t(at - seen.begin());
        if (at == seen.end()) seen.push_back(std::move(what));
    }
    return kinds;
}
struct Group {
    std::string path;
    std::vector<int> cpuset;
    std::optional<uint64_t> limit, current, quota, period;
    bool unlimited_memory = false, unlimited_cpu = false;
};
struct Node {
    int id;
    std::vector<int> cpus;
    std::vector<unsigned> distances;  // in online node order, including holes in node ids
};
struct Queue {
    std::string device, name, affinity_file;
    std::vector<int> cpus;
    bool affinity_read = false;       // an all-zero RPS/XPS mask is a valid result
};
struct Irq {
    std::string device, source;
    unsigned number;
    std::vector<int> cpus;
};
struct RingFacts {
    int cpu;
    unsigned sq, cq, flags, features;
    bool deferred;
};
struct Facts {
    std::vector<int> affinity, usable;
    CpuMap placement;
    std::vector<Cpu> cpus;
    std::vector<Group> groups;         // leaf to mount root per hierarchy
    std::optional<uint64_t> memory_limit;
    std::optional<double> cpu_quota;    // logical CPUs, including fractions
    uint64_t page_bytes = 0, ram_bytes = 0, iov_max = 0, max_rw_bytes = 0;
    std::vector<Node> nodes;
    std::vector<Queue> queues;
    std::vector<Irq> irqs;
    std::vector<size_t> allocator_classes;
    uint64_t monotonic_ns = 0, realtime_ns = 0;
    std::vector<RingFacts> rings;
    std::vector<unsigned> opcodes;
    unsigned workers = 0;
    std::optional<uint64_t> memory_ceiling;
    int ring_error = 0;
    std::vector<std::string> unavailable;

    bool locality_known() const { return shared_l3_known(cpus); }
    // The smallest data cache of this level among the usable CPUs. 0 if one of them names none.
    uint64_t cache_bytes(unsigned level) const {
        uint64_t least = 0;
        for (const auto& cpu : cpus) {
            const auto* cache = cpu.data_cache(level);
            if (!cache || !cache->bytes) return 0;
            least = least ? std::min(least, cache->bytes) : cache->bytes;
        }
        return least;
    }
    bool valid_alignment() const {
        if (!std::has_single_bit(page_bytes) || page_bytes > INT_MAX ||
            page_bytes < alignof(std::max_align_t)) return false;
        for (const auto& cpu : cpus)
            for (const auto& cache : cpu.caches)
                if (cache.line_bytes && (!std::has_single_bit(cache.line_bytes) ||
                                         page_bytes % cache.line_bytes)) return false;
        return true;
    }
};

namespace detail {
inline std::string unescape(std::string path) {
    for (size_t i = 0; i + 3 < path.size(); ++i) {
        if (path[i] != '\\') continue;
        unsigned c;
        if (number(std::string_view(path).substr(i + 1, 3), c, 8) && c <= UCHAR_MAX)
            path.replace(i, 4, 1, static_cast<char>(c));
    }
    return path;
}

inline bool contains(const std::string& list, const std::string& item) {
    return ("," + list + ",").find("," + item + ",") != std::string::npos;
}

inline void read_group(Facts& f, const std::string& base, bool v2, bool cpu, bool mem, bool set) {
    Group g;
    g.path = base;
    auto read = [&](const char* file) { return line(base + "/" + file); };
    if (set) {
        auto cpus = read(v2 ? "cpuset.cpus.effective" : "cpuset.effective_cpus");
        if (cpus.empty()) cpus = read("cpuset.cpus");
        g.cpuset = cpu_list(cpus);
        if (!cpus.empty()) {
            std::vector<int> allowed;
            std::set_intersection(f.usable.begin(), f.usable.end(), g.cpuset.begin(), g.cpuset.end(),
                                  std::back_inserter(allowed));
            f.usable.swap(allowed);
        }
    }
    uint64_t value;
    if (mem) {
        auto limit = read(v2 ? "memory.max" : "memory.limit_in_bytes");
        g.unlimited_memory = limit == "max";
        if (number(limit, value)) {
            // cgroup v1 exports PAGE_COUNTER_MAX in bytes for an unlimited group.
            if (!v2 && f.page_bytes && value == (LONG_MAX / f.page_bytes) * f.page_bytes)
                g.unlimited_memory = true;
            else {
                g.limit = value;
                if (!f.memory_limit || value < *f.memory_limit) f.memory_limit = value;
            }
        }
        if (number(read(v2 ? "memory.current" : "memory.usage_in_bytes"), value))
            g.current = value;
    }
    if (cpu) {
        std::string quota, period;
        if (v2) {
            std::istringstream input(read("cpu.max"));
            input >> quota >> period;
        } else {
            quota = read("cpu.cfs_quota_us");
            period = read("cpu.cfs_period_us");
        }
        g.unlimited_cpu = quota == (v2 ? "max" : "-1");
        if (number(period, value) && value) g.period = value;
        if (number(quota, value) && g.period) {
            g.quota = value;
            const double bound = static_cast<double>(value) / *g.period;
            if (!f.cpu_quota || bound < *f.cpu_quota) f.cpu_quota = bound;
        }
    }
    f.groups.push_back(std::move(g));
}

// Resolve membership against the mount root, including delegated subtrees.
// A mount may expose only some ancestors. Never walk above that mount.
inline void cgroups(Facts& f, const std::string& root) {
    for (const std::string& row : lines(root + "/proc/self/mountinfo")) {
        auto sep = row.find(" - ");
        if (sep == row.npos) continue;
        std::istringstream left(row.substr(0, sep)), right(row.substr(sep + 3));
        std::string unused, subtree, mount, type, options;
        if (!(left >> unused >> unused >> unused >> subtree >> mount) ||
            !(right >> type >> unused >> options)) continue;
        bool v2 = type == "cgroup2";
        if (!v2 && type != "cgroup") continue;
        subtree = unescape(subtree);
        mount = unescape(mount);
        for (const std::string& entry : lines(root + "/proc/self/cgroup")) {
            auto start = entry.find(':');
            if (start == entry.npos) continue;
            auto end = entry.find(':', start + 1);
            if (end == entry.npos) continue;
            const auto controllers = entry.substr(start + 1, end - start - 1);
            if (v2 != controllers.empty()) continue;
            auto has = [&](const char* name) {
                return v2 || (contains(controllers, name) && contains(options, name));
            };
            if (!has("memory") && !has("cpu") && !has("cpuset")) continue;
            std::string relative = entry.substr(end + 1);
            if (!relative.starts_with('/') || (relative + "/").find("/../") != relative.npos)
                continue;
            if (subtree != "/") {
                if (relative == subtree) relative = "/";
                else if (relative.starts_with(subtree + "/")) relative.erase(0, subtree.size());
                else if (relative != "/") continue;
            }
            if (relative == "/") relative.clear();
            for (;;) {
                read_group(f, root + mount + relative, v2, has("cpu"), has("memory"), has("cpuset"));
                if (relative.empty()) break;
                relative.resize(relative.rfind('/'));
            }
        }
    }
}

inline bool mask(std::string_view text, std::vector<int>& out) {
    // sysfs bitmap words are comma-separated, most significant word first.
    size_t offset = 0;
    for (;;) {
        auto comma = text.rfind(',');
        auto word = comma == text.npos ? text : text.substr(comma + 1);
        uint32_t bits;
        if (!number(word, bits, 16)) return false;
        while (bits) {
            size_t cpu = offset + std::countr_zero(bits);
            if (cpu > INT_MAX) return false;
            out.push_back(static_cast<int>(cpu));
            bits &= bits - 1;
        }
        if (comma == text.npos) return true;
        offset += std::numeric_limits<uint32_t>::digits;
        text = text.substr(0, comma);
    }
}

inline void network(Facts& f, const std::string& root) {
    const auto dir = root + "/sys/class/net";
    for (const auto& device : entries(dir)) {
        const auto path = dir + "/" + device;
        for (const auto& name : entries(path + "/queues")) {
            if (!name.starts_with("rx-") && !name.starts_with("tx-")) continue;
            auto file = path + "/queues/" + name + (name.starts_with("rx-") ? "/rps_cpus" : "/xps_cpus");
            Queue q{device, name, file, {}};
            q.affinity_read = mask(line(file), q.cpus);
            if (!q.affinity_read) {
                q.cpus.clear();
                f.unavailable.push_back(file);
            }
            f.queues.push_back(std::move(q));
        }
        // MSI routing and RPS/XPS describe different layers. Do not infer a
        // per-queue interrupt mapping from the directory enumeration order.
        auto irqs = entries(path + "/device/msi_irqs");
        if (irqs.empty()) irqs.push_back(line(path + "/device/irq"));
        for (const auto& name : irqs) {
            unsigned irq;
            if (!number(name, irq) || !irq) continue;
            auto base = root + "/proc/irq/" + name + "/";
            auto source = base + "effective_affinity_list";
            auto text = line(source);
            if (text.empty()) text = line(source = base + "smp_affinity_list");
            f.irqs.push_back({device, source, irq, cpu_list(text)});
            if (f.irqs.back().cpus.empty()) f.unavailable.push_back(source);
        }
    }
}

inline void numa(Facts& f, const std::string& root) {
    const auto dir = root + "/sys/devices/system/node";
    for (const auto& name : entries(dir)) {
        unsigned id;
        if (!name.starts_with("node") || !number(std::string_view(name).substr(4), id) ||
            id > INT_MAX) continue;
        const auto base = dir + "/" + name;
        Node node{static_cast<int>(id), cpu_list(line(base + "/cpulist")), {}};
        std::istringstream input(line(base + "/distance"));
        for (unsigned n; input >> n;) node.distances.push_back(n);
        f.nodes.push_back(std::move(node));
    }
    std::sort(f.nodes.begin(), f.nodes.end(), [](auto& a, auto& b) { return a.id < b.id; });
    for (auto& node : f.nodes) {
        if (node.distances.size() == f.nodes.size()) continue;
        node.distances.clear();
        f.unavailable.push_back("node" + std::to_string(node.id) + "/distance");
    }
}

inline uint64_t resolution(clockid_t clock) {
    timespec t{};
    if (clock_getres(clock, &t) != 0) return 0;
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

inline bool classes(std::vector<size_t>& sizes) {
#ifdef TOMO_JEMALLOC
    for (const std::string family : {"bin", "lextent"}) {
        unsigned count;
        size_t len = sizeof(count);
        if (mallctl(("arenas.n" + family + "s").c_str(), &count, &len, nullptr, 0)) return false;
        for (unsigned i = 0; i < count; ++i) {
            size_t size;
            len = sizeof(size);
            auto name = "arenas." + family + "." + std::to_string(i) + ".size";
            if (mallctl(name.c_str(), &size, &len, nullptr, 0)) return false;
            sizes.push_back(size);
        }
    }
    return !sizes.empty();
#else
    (void)sizes;
    return false;
#endif
}
}  // namespace detail

// Inject the kernel root and sysconf inputs together, so a replay never
// substitutes host values for missing fixture data. Zero means unavailable
// for strictly positive dimensions. Finite cgroup limits can be zero.
inline Facts read_facts(const std::string& root, std::vector<int> allowed, uint64_t page,
                        uint64_t pages, uint64_t iov_max) {
    Facts f;
    std::sort(allowed.begin(), allowed.end());
    if (!allowed.empty() && allowed.front() < 0)
        allowed.clear();
    allowed.erase(std::unique(allowed.begin(), allowed.end()), allowed.end());
    f.affinity = f.usable = std::move(allowed);
    f.page_bytes = page;
    if (page && pages <= UINT64_MAX / page) f.ram_bytes = pages * page;
    if (std::has_single_bit(page) && page <= INT_MAX) f.max_rw_bytes = INT_MAX & ~(page - 1);
    f.iov_max = iov_max;
    detail::cgroups(f, root);
    if (f.ram_bytes) f.memory_ceiling = f.ram_bytes;
    if (f.memory_limit && (!f.memory_ceiling || *f.memory_limit < *f.memory_ceiling))
        f.memory_ceiling = f.memory_limit;
    for (int id : f.usable) {
        auto cpu = read_cpu(root, id);
        auto label = "cpu" + std::to_string(id) + "/";
        if (cpu.siblings.empty()) f.unavailable.push_back(label + "topology/thread_siblings_list");
        if (cpu.caches.empty()) f.unavailable.push_back(label + "cache");
        for (auto& cache : cpu.caches)
            if (!cache.bytes || !cache.line_bytes || cache.shared.empty() || cache.type.empty())
                f.unavailable.push_back(label + "cache L" + std::to_string(cache.level));
        f.cpus.push_back(std::move(cpu));
    }
    auto& map = f.placement;
    map.usable = f.usable;
    if (!map.usable.empty()) {
        auto count = static_cast<size_t>(map.usable.back()) + 1;
        map.l3.resize(count);
        map.siblings.resize(count);
    }
    map.kind = core_kinds(f.cpus);
    const bool known = f.locality_known();
    for (const auto& cpu : f.cpus) {
        map.siblings[cpu.id] = cpu.siblings;
        if (known) {
            const auto& shared = cpu.l3()->shared;
            std::set_intersection(shared.begin(), shared.end(), map.usable.begin(), map.usable.end(),
                                  std::back_inserter(map.l3[cpu.id]));
        }
    }
    detail::numa(f, root);
    detail::network(f, root);
    if (f.usable.empty()) f.unavailable.emplace_back("sched_getaffinity/cpuset");
    if (!f.ram_bytes) f.unavailable.emplace_back("_SC_PHYS_PAGES");
    if (!f.page_bytes) f.unavailable.emplace_back("_SC_PAGESIZE");
    if (!f.iov_max) f.unavailable.emplace_back("_SC_IOV_MAX");
    if (!f.locality_known()) f.unavailable.emplace_back("L3 shared_cpu_list");
    if (f.groups.empty()) f.unavailable.emplace_back("/proc/self/cgroup");
    if (f.nodes.empty()) f.unavailable.emplace_back("/sys/devices/system/node");
    if (f.queues.empty()) f.unavailable.emplace_back("/sys/class/net/*/queues");
    if (f.irqs.empty()) f.unavailable.emplace_back("/proc/irq/*/effective_affinity_list");
    return f;
}

inline bool vector_isa_supported() {
    __builtin_cpu_init();
#ifdef __AVX512F__
    if (!__builtin_cpu_supports("avx512f")) return false;
#endif
#ifdef __AVX512BW__
    if (!__builtin_cpu_supports("avx512bw")) return false;
#endif
#ifdef __AVX512VL__
    if (!__builtin_cpu_supports("avx512vl")) return false;
#endif
#ifdef __AVX2__
    if (!__builtin_cpu_supports("avx2")) return false;
#endif
#ifdef __AVX__
    if (!__builtin_cpu_supports("avx")) return false;
#endif
    return __builtin_cpu_supports("sse2");
}

// Only this implementation includes the filesystem and allocator readers.
// The four entry points share a single snapshot, published before workers.
#ifdef TOMO_HW_FACTS_IMPLEMENTATION
namespace {
Facts snapshot;
}
const Facts& facts() { return snapshot; }
void record_workers(unsigned count) { snapshot.workers = count; }

bool detect() {
    if (!vector_isa_supported()) return false;
    auto sys = [](int field) -> uint64_t {
        long value = sysconf(field);
        return value > 0 ? static_cast<uint64_t>(value) : 0;
    };
    auto& f = snapshot;
    f = read_facts("", affinity(), sys(_SC_PAGESIZE), sys(_SC_PHYS_PAGES), sys(_SC_IOV_MAX));
    f.monotonic_ns = detail::resolution(CLOCK_MONOTONIC);
    f.realtime_ns = detail::resolution(CLOCK_REALTIME);
    if (!f.monotonic_ns || !f.realtime_ns) f.unavailable.emplace_back("clock_getres");
    if (!detail::classes(f.allocator_classes)) {
        f.allocator_classes.clear();
        f.unavailable.emplace_back("mallctl arenas");
    }
    if (!f.valid_alignment() || f.usable.empty()) return false;
    return true;
}

void read_ring(io_uring* ring, int cpu, bool deferred, int error) {
    auto& f = snapshot;
    f.ring_error = error;
    if (!ring) {
        f.unavailable.emplace_back("io_uring reservations");
        return;
    }
    f.rings.push_back({cpu, ring->sq.ring_entries, ring->cq.ring_entries,
                       ring->flags, ring->features, deferred});
    if (f.rings.size() != 1) return;
    if (auto* probe = io_uring_get_probe_ring(ring)) {
        for (unsigned i = 0; i < probe->ops_len; ++i)
            if (probe->ops[i].flags & IO_URING_OP_SUPPORTED)
                f.opcodes.push_back(probe->ops[i].op);
        io_uring_free_probe(probe);
    }
    if (f.opcodes.empty()) f.unavailable.emplace_back("IORING_REGISTER_PROBE");
}
#else
const Facts& facts();
void record_workers(unsigned count);
bool detect();
void read_ring(io_uring*, int, bool, int);
#endif
}  // namespace tomokv_hw
#endif
