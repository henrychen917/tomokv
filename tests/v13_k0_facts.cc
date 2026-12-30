// Feed real Linux file formats to the boot reader. No server, sockets or workers.
#define TOMO_HW_FACTS_IMPLEMENTATION
#include "src/core/hw_facts.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace tomo;
namespace fs = std::filesystem;

static void put(const fs::path& root, const std::string& name, const std::string& value) {
    const auto path = root / name;
    fs::create_directories(path.parent_path());
    assert(std::ofstream(path) << value << '\n');
}

// Which cores are of one kind: a command takes the same time on them, but for swings.
static void kinds(const fs::path& root) {
    // A laptop: 6 fast cores with two threads each, 8 slow ones in groups of four that share a cache.
    const auto cpu = [&](int id, const std::string& siblings, const std::string& l1, const std::string& l2,
                         const std::string& l2_shared, const std::string& capacity) {
        const auto base = "sys/devices/system/cpu/cpu" + std::to_string(id) + "/";
        put(root, base + "topology/thread_siblings_list", siblings);
        if (!capacity.empty()) put(root, base + "cpu_capacity", capacity);
        const std::string rows[3][3] = {{"1", l1, siblings}, {"2", l2, l2_shared}, {"3", "24M", "0-19"}};
        for (int i = 0; i < 3; ++i) {
            const auto cache = base + "cache/index" + std::to_string(i) + "/";
            put(root, cache + "level", rows[i][0]);
            put(root, cache + "type", i ? "Unified" : "Data");
            put(root, cache + "size", rows[i][1]);
            put(root, cache + "coherency_line_size", "64");
            put(root, cache + "shared_cpu_list", rows[i][2]);
        }
    };
    std::vector<int> all;
    for (int id = 0; id < 20; ++id) {
        all.push_back(id);
        const auto pair = std::to_string(id/2*2) + "-" + std::to_string(id/2*2 + 1);
        const auto four = id < 16 ? "12-15" : "16-19";
        if (id < 12) cpu(id, pair, "48K", "2M", pair, "1024");
        else cpu(id, std::to_string(id), "32K", "4M", four, "620");
    }
    const auto facts = hw::read_facts(root.string(), all, 4096, 1000000, 1024);
    const auto& kind = facts.placement.kind;
    assert(kind.size() == 20 && facts.cpus.front().capacity == 1024 && facts.cpus.back().capacity == 620);
    for (int id = 0; id < 20; ++id) assert(kind[id] == (id < 12 ? 0u : 1u));
    // The same without the kernel's rating: the caches still tell them apart. And with nothing at all: one kind.
    auto silent = facts.cpus;
    for (auto& c : silent) c.capacity = 0;
    assert(hw::core_kinds(silent) == kind);
    for (auto& c : silent) c.caches.clear();
    assert(hw::core_kinds(silent) == std::vector<uint32_t>(20));
    // Cores that differ only in the cache behind them (one group has more of it) are of two kinds as well.
    auto stacked = facts.cpus;
    stacked.resize(12);
    for (auto& c : stacked)
        if (c.id >= 6) c.caches.back().bytes *= 3;
    const auto two = hw::core_kinds(stacked);
    assert(two[0] == two[5] && two[6] == two[11] && two[0] != two[6]);
    assert(hw::core_kinds({}).empty());
    std::puts("PASS kinds of cores: by rating, by caches alone, by the cache behind them, and one kind if nothing is named");
}

int main(int argc, char** argv) {
    assert(argc == 2);
    fs::path root = argv[1];
    kinds(root / "kinds");
    for (bool large : {false, true}) {
        const auto dir = root / (large ? "48K" : "32K");
        auto write = [&](const std::string& name, const std::string& value) { put(dir, name, value); };
        write("proc/self/cgroup", "0::/parent/test");
        write("proc/self/mountinfo", "24 21 0:21 / /sys/fs/cgroup rw - cgroup2 cgroup rw");
        const std::string cg = "sys/fs/cgroup/parent/";
        write(cg + "test/cpuset.cpus.effective", large ? "1,3-4,8" : "1-2,7");
        write(cg + "cpu.max", "150000 100000");
        write(cg + "test/cpu.max", large ? "max 100000" : "25000 50000");
        write(cg + "memory.max", "5000000000");
        write(cg + "memory.current", "1234");
        write(cg + "test/memory.max", large ? "max" : "4000000000");
        write(cg + "test/memory.current", "1024");
        const std::string sys = "sys/devices/system/";
        for (int cpu : {1, 2, 3, 4}) {
            auto base = sys + "cpu/cpu" + std::to_string(cpu) + "/";
            write(base + "topology/thread_siblings_list", large ? std::to_string(cpu) : "1-2");
            for (int level : {1, 2, 3}) {
                auto cache = base + "cache/index" + std::to_string(3 * level) + "/";
                write(cache + "level", std::to_string(level));
                write(cache + "type", level == 1 ? "Data" : "Unified");
                write(cache + "size", level == 1 ? (large ? "48K" : "32K") : (level == 2 ? "1M" : "16M"));
                write(cache + "coherency_line_size", "64");
                write(cache + "shared_cpu_list", level == 3 ? "1-4,7" : std::to_string(cpu));
            }
        }
        write(sys + "node/node0/cpulist", large ? "1-2" : "1-4");
        write(sys + "node/node0/distance", large ? "10 21" : "10");
        if (large) {
            write(sys + "node/node2/cpulist", "3-4");
            write(sys + "node/node2/distance", "21 10");
        }
        write("sys/class/net/ethX/queues/rx-0/rps_cpus", "00000000,00000006");
        if (large) write("sys/class/net/ethX/queues/tx-7/xps_cpus", "00000008");
        write("sys/class/net/ethX/device/msi_irqs/399", "msi");
        write("proc/irq/399/effective_affinity_list", large ? "3-4" : "1");
        const size_t page = large ? 65536 : 4096;
        auto facts = hw::read_facts(dir.string(), {0,1,2,3,4}, page, 10000000, 1024);
        assert(facts.usable == (large ? std::vector<int>{1,3,4} : std::vector<int>{1,2}));
        assert(facts.page_bytes == page && facts.ram_bytes == 10000000 * page);
        assert(facts.iov_max == 1024 && facts.max_rw_bytes == (INT_MAX & ~(page-1)));
        assert(facts.cpus.size() == facts.usable.size());
        assert(facts.cpus.front().siblings.size() == (large ? 1 : 2));
        for (auto& cpu : facts.cpus) {
            assert(cpu.caches.size() == 3);
            assert(cpu.caches[0].bytes == (large ? 48 : 32) * 1024);
            assert(cpu.caches[1].line_bytes == 64 && cpu.caches[1].bytes == 1024 * 1024);
            assert(cpu.caches[2].shared == std::vector<int>({1,2,3,4,7}));
        }
        assert(facts.memory_limit == (large ? 5000000000 : 4000000000));
        assert(facts.groups.front().current == 1024 && facts.groups.at(1).current == 1234);
        assert(facts.cpu_quota == (large ? 1.5 : 0.5));
        assert(facts.nodes.size() == (large ? 2 : 1));
        if (large) assert(facts.nodes.back().id == 2 && facts.nodes.back().distances.front() == 21);
        assert(facts.queues.size() == (large ? 2 : 1));
        assert(facts.queues[0].cpus == std::vector<int>({1,2}));
        assert(facts.irqs.size() == 1 && facts.irqs[0].number == 399);
        assert(facts.irqs[0].cpus == (large ? std::vector<int>{3,4} : std::vector<int>{1}));
        assert(facts.valid_alignment() && facts.locality_known());
        assert(facts.memory_ceiling == facts.memory_limit);
        assert(facts.placement.usable == facts.usable);
        for (auto& cpu : facts.cpus) {
            assert(facts.placement.l3.at(cpu.id) == facts.usable);
            assert(facts.placement.siblings.at(cpu.id) == cpu.siblings);
        }
        std::cout << (large ? "48" : "32") << " KiB, page " << page << " OK\n";
    }
    auto absent = hw::read_facts((root/"absent").string(), {1,4}, 0, 0, 0);
    assert(absent.usable == std::vector<int>({1,4}) && !absent.locality_known());
    assert(!absent.cpus[0].siblings.size() && absent.cpus[0].caches.empty());
    assert(!absent.page_bytes && !absent.ram_bytes && !absent.iov_max && !absent.memory_limit);
    assert(!absent.cpu_quota && absent.nodes.empty() && absent.queues.empty());
    assert(!hw::read_facts("", {}, 4095, 1, 1).valid_alignment());
    assert(!absent.memory_ceiling && !absent.unavailable.empty());
    for (int cpu : absent.usable) {
        assert(absent.placement.l3.at(cpu).empty());
        assert(absent.placement.siblings.at(cpu).empty());
    }
    assert(hw::cpu_list("4-2").empty() && hw::cpu_list("3,3").empty());
    assert(hw::bytes("18446744073709551615K") == 0);
    assert(!hw::read_facts((root/"bad").string(), {-1}, 4096, UINT64_MAX, 1).ram_bytes);
    std::cout << "missing topology, malformed lists, overflow and invalid alignment OK\n";

    const auto v1 = root/"legacy";
    put(v1, "proc/self/mountinfo", "10 3 0:27 /slice /controller rw - cgroup cgroup rw,memory,cpu,cpuset");
    put(v1, "proc/self/cgroup", "1:memory,cpu,cpuset:/slice/task");
    put(v1, "controller/task/cpu.cfs_quota_us", "25000");
    put(v1, "controller/task/cpu.cfs_period_us", "10000");
    put(v1, "controller/task/cpuset.effective_cpus", "2-3");
    put(v1, "controller/task/memory.limit_in_bytes", "0");
    put(v1, "controller/task/memory.usage_in_bytes", "123");
    auto legacy = hw::read_facts(v1.string(), {1,2}, 4096, 1024, 1024);
    assert(legacy.memory_limit == 0 && legacy.groups.at(0).current == 123);
    assert(legacy.groups.size() == 2 && legacy.cpu_quota == 2.5);
    assert(legacy.usable == std::vector<int>{2});
    std::cout << "delegated v1 controllers and finite zero limit OK\n";

    assert(hw::detect());
    const auto& host = hw::facts();
    assert(host.affinity == hw::affinity() && !host.usable.empty());
    assert(host.page_bytes == static_cast<uint64_t>(sysconf(_SC_PAGESIZE)));
    assert(host.iov_max == static_cast<uint64_t>(sysconf(_SC_IOV_MAX)));
    assert(host.monotonic_ns && host.realtime_ns);
#ifdef TOMO_JEMALLOC
    assert(!host.allocator_classes.empty() && host.allocator_classes.front() == nallocx(1, 0));
#endif
    hw::record_workers(3);
    assert(host.workers == 3);
    hw::read_ring(nullptr, -1, false, ENOSYS);
    assert(host.rings.empty() && host.ring_error == ENOSYS);
    std::cout << "host affinity, sysconf, clock, allocator and absent ring OK\n";
}
