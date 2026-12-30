#pragma once
// Serverless, adapted from the au13err A01-A04 schedules. A fault that never reaches the selected
// call is a fixture error, even if another assertion fails.
#include "src/core/server.h"
#include "src/cmd/command.h"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sched.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
unsigned failures;
void require(bool ok, const char* reason) {
    if (ok) return;
    std::fprintf(stderr, "UNARMED %s\n", reason);
    std::exit(2);
}
void check(bool ok, const char* reason) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", reason);
    failures += !ok;
}
thread_local unsigned fail_new;
}
extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t bytes) {
    if (fail_new && !--fail_new) throw std::bad_alloc();
    return __real__Znwm(bytes);
}

namespace tomo {
// The records of one stream of a file, as a loader gets them.
[[maybe_unused]] static std::vector<uint8_t> stream_bytes(const RecoveryStreams& plan, uint32_t sid) {
    std::vector<uint8_t> out;
    std::string error;
    require(plan.feed({sid}, [&](size_t, const uint8_t* bytes, uint64_t length) {
        out.insert(out.end(), bytes, bytes + length);
        return true;
    }, error), "stream read");
    return out;
}
struct PersistFixTest {
    Server server;
    AofManager& aof = server.aof();
    ThreadCtx owner;
    Ring ring;
    char file[sizeof("build/v13-log-XXXXXX")] = "build/v13-log-XXXXXX";

    // The two participants are always distinct. Select both inside the
    // process mask so a pinned run keeps exactly the original owner IDs.
    static void place_owners(Topology& topology, Placement& placement) {
        cpu_set_t allowed;
        require(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "owner affinity");
        std::string domain, roles;
        unsigned count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < 2; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) continue;
            domain += (count ? "+" : "") + std::to_string(cpu);
            roles += (count ? ",ifid@" : "ifid@") + std::to_string(cpu);
            ++count;
        }
        require(count == 2 && topology.declare(domain.c_str()) &&
                    placement.build_fused(topology, roles.c_str()) && placement.total_threads() == 2,
                "two fused owners");
    }

    PersistFixTest() {
        aof.server_ = &server;
        aof.configured_ = true;
        aof.engine_ = PersistIoEngine::Normal;
        aof.nthreads_ = aof.nshards_ = 2;
        aof.writer_tid_ = 0;
        aof.next_sequence_ = {0, 0};
        aof.chunk_in_ = std::make_unique<AofManager::ChunkChan[]>(aof.nthreads_);
        aof.recording_.store(true);
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);
        aof.set_auto_rewrite_config(0, 0);
    }
#ifdef V13_LOG_CASES
#include V13_LOG_CASES
#endif
    ~PersistFixTest() { ::unlink(file); }

    uint64_t open_log() {
        aof.fd_ = ::mkstemp(file);
        require(aof.fd_ >= 0 && !::fcntl(aof.fd_, F_SETFL, O_APPEND) &&
                    aof.write_header_normal(), "open private AOF");
        return aof.last_good_offset_ = aof.file_offset_;
    }
    uint64_t size() const {
        struct stat st{};
        require(!::stat(file, &st), "stat private AOF");
        return st.st_size;
    }
    std::unique_ptr<AofReplayPlan> replay(const char* path = nullptr,
                                          const std::vector<uint32_t>* starts = nullptr) {
        std::string warning, error;
        bool exists = false;
        auto plan = aof_read_plan(path ? path : file, aof.nshards_, false, exists, warning, error,
                                  starts);
        if (!plan) std::fprintf(stderr, "replay: %s %s\n", warning.c_str(), error.c_str());
        return plan;
    }
};
}  // namespace tomo
