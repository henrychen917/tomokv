// Placement member definitions, included by placement.h immediately after the class inside tomo.
// Bodies retain declaration order and inline linkage. The interface states exclusive-access,
#pragma once

// FUSED PLACEMENT. Every selected CPU owns clients and may own shards. The two dense views
// intentionally contain the same tids: connection fanout consumes ifid_threads(),
// while shard/snapshot fanout consumes ex_threads(). Explicit role labels remain accepted as
// CPU selectors, but have no runtime meaning in this mode.
inline bool Placement::build_fused(const Topology& topo, const char* spec, double quota) {
    clear();
    // A fractional quota still has service for its final worker. A quota
    // limits auto sizing only, never the CPU IDs of an explicit request.
    const auto limit =
        quota > 0 && quota < kMaxThreads ? static_cast<uint32_t>(std::ceil(quota)) : kMaxThreads;
    if (spec) {
        if (!build_explicit(topo, spec)) return false;
    } else {
        // One worker for each core first. A second hardware thread adds far less than another core does, and the two
        // slow each other down, so these are taken only when every core has a worker, and then one more on each core
        // at a time. A CPU of which the kernel names no siblings counts as a core of its own. The workers are then
        // numbered in the order of the caches.
        std::vector<int> selected;
        const auto taken = [&](int cpu) {
            return std::find(selected.begin(), selected.end(), cpu) != selected.end();
        };
        size_t cpus = 0;
        for (uint32_t d = 0; d < topo.ndomains(); ++d) cpus += topo.cpus_in(d).size();
        const size_t wanted = std::min<size_t>(limit, cpus);
        for (ptrdiff_t on_core = 0; selected.size() < wanted; ++on_core)
            for (uint32_t d = 0; d < topo.ndomains(); ++d)
                for (int cpu : topo.cpus_in(d)) {
                    const auto& core = topo.thread_siblings(cpu);
                    if (selected.size() < wanted && !taken(cpu) &&
                        std::count_if(core.begin(), core.end(), taken) <= on_core)
                        selected.push_back(cpu);
                }
        if (selected.size() < cpus)
            std::fprintf(stderr, "placement: %zu workers for %zu CPUs (worker budget)\n",
                         selected.size(), cpus);
        for (uint32_t d = 0; d < topo.ndomains(); ++d)
            for (int cpu : topo.cpus_in(d))
                if (taken(cpu)) append(Role::Ifid, cpu, d);
    }
    if (threads_.empty()) {
        std::fprintf(stderr, "1s placement needs at least one thread\n");
        return false;
    }
    if (threads_.size() > kMaxThreads) {
        std::fprintf(stderr,
                     "1s placement has %zu threads, exceeding the %u-thread channel limit\n",
                     threads_.size(), kMaxThreads);
        return false;
    }
    ifid_.clear();
    ex_.clear();
    for (uint32_t tid = 0; tid < threads_.size(); tid++) {
        threads_[tid].role = Role::Ifid;
        ifid_.push_back(tid);
        ex_.push_back(tid);
    }
    return true;
}

// --place is intentionally a small, strict language. Boot configuration should fail at the
// first typo instead of accepting a partial placement and letting unpinned threads float.
// Contract: Boot parsing with exclusive Placement access. Clear prior state and parse the
// complete role@cpu list against the allowed topology. Syntax, CPU or channel-limit failures
// return false with diagnostics and can leave a parsed prefix; callers must reject the failed
// placement. Vector allocation can throw, and this method does not publish runtime roles.
inline bool Placement::build_explicit(const Topology& topo, const char* spec) {
    clear();
    if (!spec || !*spec) {
        std::fprintf(stderr, "--place must contain role@cpu entries\n");
        return false;
    }
    const char* p = spec;
    while (*p) {
        if (!std::strncmp(p, "ifid@", 5)) {
            p += 5;
        } else if (!std::strncmp(p, "ex@", 3)) {
            p += 3;
        } else {
            std::fprintf(stderr, "--place: expected ifid@cpu or ex@cpu near '%s'\n", p);
            return false;
        }
        if (*p < '0' || *p > '9') {
            std::fprintf(stderr, "--place: expected a non-negative cpu near '%s'\n", p);
            return false;
        }
        char* end = nullptr;
        const long cpu = std::strtol(p, &end, 10);
        if (cpu < 0 || cpu > INT_MAX || (*end != ',' && *end != '\0')) {
            std::fprintf(stderr, "--place: invalid cpu near '%s'\n", p);
            return false;
        }
        const uint32_t domain = topo.domain_of(static_cast<int>(cpu));
        if (domain == kNoDomain) {
            std::fprintf(stderr, "--place: cpu %ld is outside the affinity mask\n", cpu);
            return false;
        }
        if (std::any_of(threads_.begin(), threads_.end(),
                        [cpu](auto& t) { return t.cpu == cpu; })) {
            std::fprintf(stderr, "--place: duplicate cpu %ld\n", cpu);
            return false;
        }
        if (threads_.size() == kMaxThreads) {
            std::fprintf(stderr, "--place exceeds the %u-thread channel limit\n", kMaxThreads);
            return false;
        }
        append(Role::Ifid, static_cast<int>(cpu), domain);
        if (*end == '\0') break;
        p = end + 1;
        if (!*p) {
            std::fprintf(stderr, "--place: trailing comma\n");
            return false;
        }
    }
    return true;
}

// A manual topology map is complete: shard IDs name dense executor thread IDs, not CPUs.
// Executors omitted from the map remain valid empty fillers. Runtime migration still uses
// the ordinary ownership transaction; this map selects only initial ownership.
// Contract: Boot callers provide the completed executor view and exclusive access. Produce a
// full shard-id to dense-thread-id map, defaulting to round-robin. Reject missing/duplicate/out
// of-range entries or non-executor targets; failed explicit parsing can leave partial state.
// Allocation can throw; runtime shard ownership is installed separately.
inline bool Placement::assign_shard_homes(uint32_t nshards, const char* spec) {
    if (ex_.empty()) return false;
    shard_home_.assign(nshards, kNoThread);
    if (!spec) {
        for (uint32_t sid = 0; sid < nshards; sid++) shard_home_[sid] = ex_[sid % ex_.size()];
        return true;
    }
    if (!*spec) {
        std::fprintf(stderr, "--shard-home must contain shard:thread pairs\n");
        return false;
    }
    std::vector<bool> seen(nshards, false);
    const char* p = spec;
    while (*p) {
        uint32_t sid = 0, tid = 0;
        if (!parse_pair(p, sid, tid)) {
            std::fprintf(stderr, "--shard-home: expected shard:thread pairs near '%s'\n", p);
            return false;
        }
        if (sid >= nshards) {
            std::fprintf(stderr, "--shard-home: shard %u is outside 0..%u\n", sid, nshards - 1);
            return false;
        }
        if (tid >= threads_.size() || !is_executor(tid)) {
            std::fprintf(stderr, "--shard-home: thread %u is not an ex thread\n", tid);
            return false;
        }
        if (seen[sid]) {
            std::fprintf(stderr, "--shard-home: shard %u is assigned more than once\n", sid);
            return false;
        }
        seen[sid] = true;
        shard_home_[sid] = tid;
        if (*p == '\0') break;
        p++;
        if (!*p) {
            std::fprintf(stderr, "--shard-home: trailing comma\n");
            return false;
        }
    }
    for (uint32_t sid = 0; sid < nshards; sid++) {
        if (!seen[sid]) {
            std::fprintf(stderr,
                         "--shard-home: shard %u has no owner (manual maps must be complete)\n",
                         sid);
            return false;
        }
    }
    return true;
}

inline uint32_t Placement::total_threads() const { return static_cast<uint32_t>(threads_.size()); }

inline ThreadPlacement& Placement::thread(uint32_t tid) { return threads_[tid]; }

inline const ThreadPlacement& Placement::thread(uint32_t tid) const { return threads_[tid]; }

inline const std::vector<ThreadPlacement>& Placement::threads() const { return threads_; }

inline const std::vector<uint32_t>& Placement::ifid_threads() const { return ifid_; }

inline const std::vector<uint32_t>& Placement::ex_threads() const { return ex_; }

inline bool Placement::is_executor(uint32_t tid) const {
    return std::find(ex_.begin(), ex_.end(), tid) != ex_.end();
}

inline Role Placement::role_of(uint32_t tid) const { return threads_[tid].role; }

inline int Placement::cpu_of_thread(uint32_t tid) const { return threads_[tid].cpu; }

inline uint32_t Placement::domain_of_thread(uint32_t tid) const { return threads_[tid].domain; }

inline uint32_t Placement::shard_home(uint32_t sid) const { return shard_home_[sid]; }

inline void Placement::clear() {
    threads_.clear();
    ifid_.clear();
    ex_.clear();
    shard_home_.clear();
}

inline void Placement::append(Role role, int cpu, uint32_t domain) {
    const uint32_t tid = static_cast<uint32_t>(threads_.size());
    threads_.push_back(ThreadPlacement{tid, role, cpu, domain});
    (role == Role::Ifid ? ifid_ : ex_).push_back(tid);
}

inline bool Placement::parse_u32(const char*& p, uint32_t& out) {
    if (*p < '0' || *p > '9') return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(p, &end, 10);
    if (value > UINT32_MAX) return false;
    out = static_cast<uint32_t>(value);
    p = end;
    return true;
}

inline bool Placement::parse_pair(const char*& p, uint32_t& left, uint32_t& right) {
    if (!parse_u32(p, left) || *p != ':') return false;
    p++;
    return parse_u32(p, right) && (*p == ',' || *p == '\0');
}
