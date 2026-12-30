// Startup owns the decoded generation until every loader reaches Loaded.
// Nothing here is retained by the steady-state server.
#pragma once

#include "aof.h"
#include "syncer.h"
#include "../snapshot/snapshot.h"
#include <sys/stat.h>

namespace tomo {

struct AofManifestData {
    std::string base_name;
    uint64_t base_sequence = 0;
    uint64_t base_epoch = 0;
    uint64_t base_commit = 0;
    uint64_t base_size = 0;
    uint64_t rewrite_base_size = 0;
    std::vector<std::pair<uint64_t, std::string>> increments;
    std::vector<std::vector<uint32_t>> increment_starts;
};

// What `--check-aof` (aof_check.cc) wants to know about one increment beyond a boot's yes or no. The
// reader fills it in; no boot has one.
struct AofReadReport {
    uint64_t limit = UINT64_MAX;  // asked: read the file as if it ended here
    // Up to here every stream is whole and every decided group is there: a cut. When whole frames are
    // missing: where they are missing at the earliest, and the caller asks again with this as the limit.
    uint64_t good = 0;
    uint64_t at = 0;    // what the reader refused begins here
    bool content = false;  // it refused what the file says, not the device, the memory or the manifest
};

struct BootRecovery {
    BootRecovery() = default;
    BootRecovery(const BootRecovery&) = delete;
    BootRecovery& operator=(const BootRecovery&) = delete;
    ~BootRecovery();

    bool discover(Config& cfg, std::string& error);
    bool finish(AofManager& writer, const Config& cfg, std::string& error);

    std::unique_ptr<SnapshotLoadPlan> snapshot;
    std::vector<std::unique_ptr<AofReplayPlan>> increments;
    AofManifestData manifest;

    // Readers record the fd before reading it, including higher-priority
    // paths observed absent. Only the final increment can propose a repair.
    bool pin(const char* path, int fd, std::string& error);
    bool valid_map(const uint8_t* map) const;
    uint32_t databases = 0;
    off_t repair = -1;
    AofReadReport* report = nullptr;
    uint64_t base_read = 0;  // how far the frames of the last snapshot read were whole

private:
    struct File {
        std::string path;
        int fd = -1;
        struct stat before {};
        bool matches(const struct stat& now) const;
    };
    std::vector<File> files;
    std::string warning;
};

// For aof_check.cc, from the reader in aof.cc.
bool aof_read_manifest(const std::string& path, bool& exists, AofManifestData& manifest,
                       std::string& error, BootRecovery* boot);

// The readable frames of a stretch of an increment that a cut takes away.
struct AofLoss {
    uint64_t records = 0, unreadable = 0;  // records; bytes that belong to no whole frame
    std::vector<uint64_t> groups;          // tickets of the groups whose decision is in there
    uint64_t first_frame = UINT64_MAX;     // the first whole frame at or behind `behind`
};
bool aof_survey(const char* path, uint64_t from, uint64_t behind, AofLoss& loss, std::string& error);

// The header of an increment that continues files with this routing.
std::vector<uint8_t> aof_increment_header(uint32_t routing, uint32_t shards, uint32_t hash_kind,
                                          uint64_t hash_seed, uint64_t sip_k0, uint64_t sip_k1);

// `tomokv --check-aof <directory or manifest> [--fix [--yes] [--from-damage]]`. False: not asked for.
bool aof_check_requested(int argc, char** argv);
int aof_check_main(int argc, char** argv);

}  // namespace tomo
