// How much memory the kernel would still give this process: what the machine has available, or what
// is left of a control group's limit if that is less. Page cache counts as left, because the kernel
// drops it before it refuses anything. A few small files are read for it, for rare questions only.
#pragma once
#include "hw_facts.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace tomo {
class MemoryLeft {
public:
    // The groups are found at boot. Their limits can change later and are read again each time.
    MemoryLeft() {
        tomokv_hw::Facts facts;
        facts.page_bytes = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
        tomokv_hw::detail::cgroups(facts, "");
        for (const auto& group : facts.groups) {
            const bool v2 = !tomokv_hw::line(group.path + "/memory.max").empty();
            if (v2 || !tomokv_hw::line(group.path + "/memory.limit_in_bytes").empty())
                groups_.emplace_back(group.path, v2);
        }
    }
    // UINT64_MAX if nothing can be read.
    uint64_t operator()() const {
        asked_.fetch_add(1, std::memory_order_relaxed);
        uint64_t left = field("/proc/meminfo", "MemAvailable:", 1024).value_or(UINT64_MAX);
        for (const auto& [path, v2] : groups_) {
            uint64_t limit, used;
            if (!tomokv_hw::number(tomokv_hw::line(path + (v2 ? "/memory.max" : "/memory.limit_in_bytes")), limit) ||
                !tomokv_hw::number(tomokv_hw::line(path + (v2 ? "/memory.current" : "/memory.usage_in_bytes")), used))
                continue;  // "max"
            const std::string stat = path + "/memory.stat";
            const uint64_t cache = field(stat, v2 ? "active_file" : "total_active_file").value_or(0) +
                                   field(stat, v2 ? "inactive_file" : "total_inactive_file").value_or(0);
            used -= std::min(used, cache);
            left = std::min(left, limit - std::min(limit, used));
        }
        const uint64_t limit = pretended_.load(std::memory_order_relaxed);
        return limit == UINT64_MAX ? left : std::min(left, limit - std::min(limit, resident()));
    }
    uint64_t asked() const { return asked_.load(std::memory_order_relaxed); }
    // For tests: as in a container whose limit leaves that many bytes from here on. UINT64_MAX ends it.
    void pretend(uint64_t bytes) {
        pretended_.store(bytes == UINT64_MAX ? bytes : resident() + bytes, std::memory_order_relaxed);
    }

private:
    static uint64_t resident() {
        const std::string row = tomokv_hw::line("/proc/self/statm");  // "size resident ...", in pages
        const uint64_t pages = std::strtoull(row.c_str() + std::min(row.find(' '), row.size()), nullptr, 10);
        return pages * static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
    }
    static std::optional<uint64_t> field(const std::string& path, std::string_view name, uint64_t unit = 1) {
        for (const std::string& row : tomokv_hw::lines(path)) {  // "name value"
            if (!row.starts_with(name) || row.find_first_of(" \t") != name.size()) continue;
            char* end = nullptr;
            const uint64_t value = std::strtoull(row.c_str() + name.size(), &end, 10);
            if (end != row.c_str() + name.size()) return value * unit;
        }
        return std::nullopt;
    }
    std::vector<std::pair<std::string, bool>> groups_;
    std::atomic<uint64_t> pretended_{UINT64_MAX};
    mutable std::atomic<uint64_t> asked_{0};
};
}  // namespace tomo
