// topology.h — owns affinity-filtered L3 domains and full sysfs SMT sibling lists.
// Server initialization and placement code include this header normally; no fixed include point.
//
// DOMAINS ARE SHARED-L3 CPU GROUPS, and this file discovers those boundaries without imposing a
// placement unit on them. Individual threads may be placed anywhere in the allowed affinity mask;
// the domain lookup says which cache each chosen cpu belongs to.
//
// Nothing here DECIDES placement (that is placement.h) and nothing here is consulted on the hot
// path. Its CPU/domain lookup supports placement and the LB controller's interpretation of:
//
//   - which L3 domain each CPU belongs to
//   - a worker's latched CPU/domain (ThreadCtx::latch_placement)
//   - a shard's residency and foreign-domain work (tracked outside Topology)
//
// Domains describe shared L3 caches, independently of NUMA node boundaries. This also represents
// cache locality on NPS1 systems, where multiple L3 domains share one NUMA node.
//
// WHY THIS MATTERS FOR MIGRATION, which is the part that is easy to miss: an L3 domain is not
// allocated into, it is filled by access. Moving a shard from a worker in domain A to a worker in
// domain B does not move its memory — it invalidates its residency. The new worker must re-pull the
// working set through the fabric. The store's resident_estimate() supplies a footprint for pricing
// that cost; Topology does not measure memory residency or bandwidth.
// An LB that treats migration as free can thrash between placements.
#pragma once
#include <sched.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

#if !defined(__x86_64__) || defined(__ILP32__)
#error "TomoKV requires x86-64 LP64"
#endif

#include <cerrno>
#include <climits>
#include <memory>
#include <pthread.h>

// The kernel can require a larger mask than libc's fixed cpu_set_t, even
// when sched_getcpu() happens to return a low ID. Use the same width for
// selection, readback and restoring the launcher's affinity.
namespace tomokv_hw {
class CpuMask {
    struct Free {
        void operator()(cpu_set_t* p) const { CPU_FREE(p); }
    };
    std::unique_ptr<cpu_set_t, Free> data_;
    size_t size_ = 0;

public:
    cpu_set_t* data() const { return data_.get(); }
    size_t size() const { return size_; }
    bool read() {
        for (size_t n = CPU_SETSIZE; n <= INT_MAX; n *= 2) {
            size_ = CPU_ALLOC_SIZE(n);
            data_.reset(CPU_ALLOC(n));
            if (!data_) {
                errno = ENOMEM;
                return false;
            }
            CPU_ZERO_S(size_, data());
            if (::sched_getaffinity(0, size_, data()) == 0) return true;
            if (errno != EINVAL) return false;
        }
        errno = EOVERFLOW;
        return false;
    }
    bool contains(int id) const { return id >= 0 && CPU_ISSET_S(id, size_, data()); }
    int pin(int id) const {
        if (!contains(id)) return EINVAL;
        std::unique_ptr<cpu_set_t, Free> one(CPU_ALLOC(size_ * CHAR_BIT));
        if (!one) return ENOMEM;
        CPU_ZERO_S(size_, one.get());
        CPU_SET_S(id, size_, one.get());
        int rc = ::pthread_setaffinity_np(pthread_self(), size_, one.get());
        if (rc) return rc;
        rc = ::pthread_getaffinity_np(pthread_self(), size_, one.get());
        if (rc) return rc;
        return CPU_COUNT_S(size_, one.get()) == 1 && CPU_ISSET_S(id, size_, one.get()) ? 0 : EINVAL;
    }
};

inline std::vector<int> affinity() {
    CpuMask mask;
    if (!mask.read()) return {};
    std::vector<int> cpus;
    for (size_t i = 0; i < mask.size() * CHAR_BIT; ++i)
        if (mask.contains(i)) cpus.push_back(i);
    return cpus;
}

struct CpuMap {
    std::vector<int> usable;
    std::vector<std::vector<int>> siblings, l3;
    // By CPU: cores of the same kind have the same small number. Empty: nothing tells them apart.
    std::vector<uint32_t> kind;
};
}  // namespace tomokv_hw

namespace tomo {
namespace hw = ::tomokv_hw;
inline constexpr uint32_t kNoDomain = UINT32_MAX;

// Boot takes one snapshot. A manual L3 declaration may reduce membership,
// but cannot add CPUs outside the effective mask or change their siblings.
class Topology {
public:
    bool declare(const char* spec, const hw::CpuMap& map = {hw::affinity(), {}, {}}) {
        if (!reset(map)) return false;
        if (!spec || !*spec) return false;
        const char* p = spec;
        while (*p) {
            std::vector<int> cpus;
            while (*p && *p != ',') {
                char* end = nullptr;
                long a = std::strtol(p, &end, 10);
                if (end == p) return false;
                long b = a;
                if (*end == '-') {
                    p = end + 1;
                    b = std::strtol(p, &end, 10);
                    if (end == p) return false;
                }
                if (a < 0 || b < a || b > map.usable.back() || (*end && *end != '+' && *end != ','))
                    return false;
                for (long c = a; c <= b; c++) {
                    if (domain_of_[c] != kNoDomain ||
                        std::find(cpus.begin(), cpus.end(), c) != cpus.end())
                        return false;
                    if (!std::binary_search(map.usable.begin(), map.usable.end(), c)) {
                        std::fprintf(
                            stderr, "topology: declared cpu %ld is outside the affinity mask\n", c);
                        return false;
                    }
                    cpus.push_back(static_cast<int>(c));
                }
                p = end;
                if (*p == '+') {
                    p++;
                    if (!*p || *p == ',') return false;
                }
            }
            if (cpus.empty()) return false;
            {
                const uint32_t id = static_cast<uint32_t>(domains_.size());
                for (int c : cpus) domain_of_[c] = id;
                domains_.push_back(std::move(cpus));
            }
            if (*p == ',') {
                p++;
                if (!*p || *p == ',') return false;
            }
        }
        return !domains_.empty();
    }

    bool discover(const hw::CpuMap& map) {
        if (!reset(map)) return false;
        for (int cpu : map.usable) {
            if (domain_of_[cpu] != kNoDomain) continue;
            const auto d = ndomains();
            // Unknown sharing gives no locality preference. The hardware facts intersect
            // known shared lists with usable and checks reciprocity.
            if (size_t(cpu) < map.l3.size() && !map.l3[cpu].empty())
                domains_.push_back(map.l3[cpu]);
            else
                domains_.push_back({cpu});
            for (int peer : domains_.back()) {
                if (peer < 0 || size_t(peer) >= domain_of_.size() || domain_of_[peer] != kNoDomain)
                    return false;
                domain_of_[peer] = d;
            }
        }
        return true;
    }

    uint32_t ndomains() const { return static_cast<uint32_t>(domains_.size()); }
    uint32_t domain_of(int cpu) const {
        return (cpu >= 0 && size_t(cpu) < domain_of_.size()) ? domain_of_[cpu] : kNoDomain;
    }
    const std::vector<int>& cpus_in(uint32_t d) const { return domains_[d]; }
    const std::vector<int>& thread_siblings(int cpu) const {
        static const std::vector<int> empty;
        return cpu >= 0 && size_t(cpu) < thread_siblings_.size() ? thread_siblings_[cpu] : empty;
    }

    // CPUs whose cores are built alike have the same number. 0 for all where the machine names no difference.
    uint32_t kind_of(int cpu) const {
        return cpu >= 0 && size_t(cpu) < kind_.size() ? kind_[cpu] : 0;
    }

    void dump(FILE* f) const {
        std::fprintf(f, "topology: %u L3 domain(s)\n", ndomains());
        for (uint32_t d = 0; d < ndomains(); d++) {
            std::fprintf(f, "  domain %2u: %zu cpus [", d, domains_[d].size());
            for (size_t i = 0; i < domains_[d].size(); i++)
                std::fprintf(f, "%s%d", i ? "," : "", domains_[d][i]);
            std::fprintf(f, "]\n");
        }
    }

private:
    bool reset(const hw::CpuMap& map) {
        if (map.usable.empty() || map.usable.front() < 0) return false;
        domain_of_.assign(size_t(map.usable.back()) + 1, kNoDomain);
        domains_.clear();
        thread_siblings_ = map.siblings;
        kind_ = map.kind;
        return true;
    }

    std::vector<uint32_t> domain_of_;
    std::vector<std::vector<int>> domains_;
    std::vector<std::vector<int>> thread_siblings_;
    std::vector<uint32_t> kind_;
};

}  // namespace tomo
