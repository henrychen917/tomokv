// `tomokv --check-aof <directory or manifest> [--fix [--yes] [--from-damage]]`: is this append-only log
// one that a boot accepts, and if not, what does a cut cost that makes it one?
//
// There is no second parser here. aof_read_recovery and aof_read_plan, the first pass of a boot, give the
// verdict, and with AofReadReport also the place: the last point at which every stream of the file is
// whole and every decided group has its fragments. The part before that point is then read once more as if
// the file ended there, so a cut is offered only after the reader has accepted what it leaves. Why such a
// prefix never holds half a transaction: docs/design/check-aof.md.
//
// A cut takes the end of the log and nothing else: from the point to the end of that file, and the
// increments behind it, which would no longer continue it. Everything it takes stays beside the file.
#include "boot_recovery.h"
#include "routing_compat.h"
#include "../core/config.h"
#include "../store/flatstore.h"
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace tomo {
namespace {

using std::printf;
using ull = unsigned long long;

enum Exit { kClean = 0, kDamaged = 1, kNotChecked = 2 };

struct Fd {
    const int fd;
    explicit Fd(int opened) : fd(opened) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() {
        if (fd >= 0) ::close(fd);
    }
};

struct Log {
    std::string parent, folder, basename;  // of <parent>/<folder>/<basename>.manifest
    std::string directory;
    Config config;
    void aim(const std::string& real, const std::string& name) {
        const size_t slash = real.rfind('/');
        parent = slash ? real.substr(0, slash) : "/";
        folder = real.substr(slash + 1);
        basename = name;
        directory = real;
        config.dir = parent.c_str();
        config.appenddirname = folder.c_str();
        config.appendfilename = basename.c_str();
        config.appendonly = true;
        // The checker reports a torn tail. A boot under `aof-load-truncated yes` cuts it silently.
        config.aof_load_truncated = false;
    }
    std::string path(const std::string& name) const { return directory + "/" + name; }
    std::string manifest() const { return path(basename + ".manifest"); }
};

// What one look at the log found, and the cut that would repair it.
struct Verdict {
    Exit exit = kClean;
    bool empty = false;   // there is no log
    bool cut = false;     // the fields below describe a cut that the reader accepts
    bool middle = false;  // readable data lie behind the damage
    bool listed = false;  // a manifest names the files
    size_t index = 0;     // the increment to cut, by its place in the manifest
    std::string name;
    uint64_t good = 0;
    struct stat before {};
    std::vector<uint8_t> header;       // with good == 0: what the emptied file begins with
    std::vector<std::string> dropped;  // the increments behind it
};

bool ends_with(const std::string& text, const char* end) {
    const size_t length = std::strlen(end);
    return text.size() > length && text.compare(text.size() - length, length, end) == 0;
}

// The names in a directory that end like this, without that end.
bool names_in(const std::string& directory, const char* end, std::vector<std::string>& names) {
    DIR* const dir = ::opendir(directory.c_str());
    if (!dir) return false;
    errno = 0;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name(entry->d_name);
        if (ends_with(name, end)) names.push_back(name.substr(0, name.size() - std::strlen(end)));
        errno = 0;
    }
    const int failed = errno;
    ::closedir(dir);
    errno = failed;
    return !failed;
}

// The argument is a manifest, the directory with the files, or the server's `dir` above it.
bool find_log(const char* argument, Log& log) {
    std::string directory(argument), name;
    struct stat st {};
    const bool there = ::stat(argument, &st) == 0;
    if (ends_with(directory, ".manifest") && !(there && S_ISDIR(st.st_mode))) {
        const size_t slash = directory.rfind('/');
        name = directory.substr(slash == std::string::npos ? 0 : slash + 1);
        name.resize(name.size() - std::strlen(".manifest"));
        directory = slash == std::string::npos ? "." : directory.substr(0, slash + 1);
        if (name.empty()) name = "appendonly.aof";
    } else if (there && !S_ISDIR(st.st_mode)) {
        printf("%s is neither a directory nor a manifest\n", argument);
        return false;
    }
    char real[PATH_MAX];
    for (bool below = false;; below = true) {
        std::vector<std::string> manifests, first;
        if (!::realpath(directory.c_str(), real) || !names_in(real, ".manifest", manifests) ||
            !names_in(real, ".1.incr.tomo", first)) {
            printf("could not read %s: %s\n", directory.c_str(), std::strerror(errno));
            return false;
        }
        if (name.empty() && manifests.empty() && first.empty() && !below) {
            const std::string inner = std::string(real) + "/appendonlydir";
            if (::stat(inner.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                directory = inner;
                continue;
            }
        }
        const auto& found = manifests.empty() ? first : manifests;
        if (name.empty() && found.size() > 1) {
            printf("%s holds more than one log; name the manifest of one:", real);
            for (const std::string& one : found) printf(" %s.manifest", one.c_str());
            printf("\n");
            return false;
        }
        if (name.empty()) name = found.empty() ? "appendonly.aof" : found.front();
        break;
    }
    if (!std::strcmp(real, "/")) {
        printf("the append-only directory cannot be /\n");
        return false;
    }
    log.aim(real, name);
    return true;
}

// Who has this file open? Only what /proc shows to this user, so nobody found proves nothing.
long holder(const struct stat& file) {
    DIR* const proc = ::opendir("/proc");
    if (!proc) return 0;
    long found = 0;
    while (const dirent* process = found ? nullptr : ::readdir(proc)) {
        const long pid = std::strtol(process->d_name, nullptr, 10);
        if (pid <= 0 || pid == ::getpid()) continue;
        const std::string path = std::string("/proc/") + process->d_name + "/fd";
        DIR* const fds = ::opendir(path.c_str());
        if (!fds) continue;
        while (const dirent* entry = ::readdir(fds)) {
            struct stat st {};
            if (::fstatat(::dirfd(fds), entry->d_name, &st, 0) == 0 && st.st_dev == file.st_dev &&
                st.st_ino == file.st_ino) {
                found = pid;
                break;
            }
        }
        ::closedir(fds);
    }
    ::closedir(proc);
    return found;
}

// A server with a log keeps the active increment open for writing from the end of its boot to its own.
// The kernel knows that for every process, whoever owns it and in whatever container it runs: it gives a
// read lease on a file only while nobody has it open for writing, and a write lease only while nobody
// else has it open at all. Where leases do not exist or the file is another user's, /proc has to do.
enum class Use { Free, Held, Unknown };
Use lease(int fd, int kind) {
    if (::fcntl(fd, F_SETLEASE, kind) == 0) return Use::Free;
    return errno == EAGAIN || errno == EWOULDBLOCK ? Use::Held : Use::Unknown;
}

bool in_use(const Log& log) {
    std::vector<std::string> increments;
    if (!names_in(log.directory, ".incr.tomo", increments)) return false;  // find_log could read it
    for (const std::string& name : increments) {
        if (name.compare(0, log.basename.size() + 1, log.basename + ".") != 0) continue;
        const Fd file(::open(log.path(name + ".incr.tomo").c_str(), O_RDONLY | O_CLOEXEC));
        struct stat st {};
        if (file.fd < 0 || ::fstat(file.fd, &st) != 0) continue;  // the reader will say so
        const Use use = lease(file.fd, F_RDLCK);
        if (use == Use::Free) (void)::fcntl(file.fd, F_SETLEASE, F_UNLCK);
        const long pid = use == Use::Free ? 0 : holder(st);
        if (use == Use::Free || (use == Use::Unknown && !pid)) continue;
        printf(
            "%s.incr.tomo is in use%s. Stop the server first: a log that grows cannot be checked\n",
            name.c_str(), pid ? (" by process " + std::to_string(pid)).c_str() : "");
        return true;
    }
    return false;
}

std::string counted(uint64_t n, const char* what) {
    return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
}

// "3 groups (tickets 5-6, 9)"
std::string groups_text(std::vector<uint64_t> tickets) {
    std::string text = counted(tickets.size(), "group");
    if (tickets.empty()) return text;
    std::sort(tickets.begin(), tickets.end());
    text += tickets.size() == 1 ? " (ticket " : " (tickets ";
    for (size_t i = 0; i < tickets.size();) {
        size_t end = i;
        while (end + 1 < tickets.size() && tickets[end + 1] <= tickets[end] + 1) ++end;
        if (i) text += ", ";
        text += std::to_string(tickets[i]);
        if (end != i) text += "-" + std::to_string(tickets[end]);
        i = end + 1;
    }
    return text + ")";
}

void print_loss(const AofLoss& loss) {
    printf("    it holds %s and the decisions of %s that can still be read, and %s that cannot\n",
           counted(loss.records, "record").c_str(), groups_text(loss.groups).c_str(),
           counted(loss.unreadable, "byte").c_str());
}

// Records that are in the file and take part in no boot: also not a loss of the cut.
void print_idle(const AofReplayPlan& plan, uint64_t skipped) {
    if (skipped)
        printf("    %s of groups whose decision is not in the file: no boot replays them\n",
               counted(skipped, "record").c_str());
    if (plan.order_cut_records)
        printf("    %s behind a gap in the commit order: no boot replays them\n",
               counted(plan.order_cut_records, "record").c_str());
}

void print_whole(const std::string& name, const AofReplayPlan& plan, uint64_t records,
                 uint64_t skipped, uint64_t size) {
    printf("%s: %s, last good offset %llu of %llu, whole\n", name.c_str(),
           counted(records, "record").c_str(), static_cast<ull>(size), static_cast<ull>(size));
    print_idle(plan, skipped);
}

uint64_t size_of(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
}

// A replay plan or a base's plan knows how the increment behind it routes keys.
template <typename Plan>
std::vector<uint8_t> header_like(const Plan& plan) {
    return aof_increment_header(plan.routing_version, plan.shard_count, plan.hash_kind,
                                plan.hash_seed, plan.sip_k0, plan.sip_k1);
}

struct Read {
    std::unique_ptr<AofReplayPlan> plan;
    AofReadReport report;
    std::string error;
    bool exists = false;
};

// Every database number that the format has is allowed: what --databases a server gets is not known here.
void any_database(BootRecovery& boot) { boot.databases = DatabaseMap::kPayloadBytes; }

Read read_increment(const std::string& path, uint32_t shards, const std::vector<uint32_t>* starts,
                    uint64_t limit = UINT64_MAX) {
    Read read;
    BootRecovery boot;
    any_database(boot);
    read.report.limit = limit;
    boot.report = &read.report;
    std::string warning;
    read.plan =
        aof_read_plan(path.c_str(), shards, false, read.exists, warning, read.error, starts, &boot);
    return read;
}

// The log is damaged: file by file, up to the first damage. What comes behind it is lost with it.
void examine(const Log& log, const AofManifestData& manifest, Verdict& verdict,
             const std::string& refusal) {
    std::unique_ptr<SnapshotLoadPlan> base;
    std::string error;
    if (!manifest.base_name.empty()) {
        BootRecovery boot;
        any_database(boot);
        const uint64_t size = size_of(log.path(manifest.base_name));
        base = snapshot_read_plan(log.path(manifest.base_name).c_str(), Config::kShardsAuto, error,
                                  &boot);
        if (!base) {
            printf("%s: DAMAGED base, last good offset %llu of %llu: %s\n",
                   manifest.base_name.c_str(), static_cast<ull>(boot.base_read),
                   static_cast<ull>(size), error.c_str());
            printf(
                "    a base is the state that the increments continue. No cut repairs it, and this tool "
                "never touches it: restore the file from a copy\n");
        } else {
            printf("%s: base, last good offset %llu of %llu, whole\n", manifest.base_name.c_str(),
                   static_cast<ull>(size), static_cast<ull>(size));
        }
    }
    const bool base_lost = !manifest.base_name.empty() && !base;
    std::vector<std::string> names;
    for (const auto& increment : manifest.increments) names.push_back(increment.second);
    if (!verdict.listed) names.push_back(log.basename + ".1.incr.tomo");

    uint32_t shards = base ? base->shard_count : Config::kShardsAuto;
    std::unique_ptr<AofReplayPlan> last;
    bool damaged = false;
    for (size_t index = 0; index < names.size(); ++index) {
        const std::string& name = names[index];
        const std::string path = log.path(name);
        const uint64_t size = size_of(path);
        const std::vector<uint32_t>* const starts =
            verdict.listed ? &manifest.increment_starts[index] : nullptr;
        if (damaged) {
            verdict.dropped.push_back(name);
            AofLoss loss;
            printf("%s: %llu bytes behind the damage: lost with a cut\n", name.c_str(),
                   static_cast<ull>(size));
            if (::access(path.c_str(), F_OK) != 0)
                printf("    the file is missing\n");
            else if (aof_survey(path.c_str(), aof_increment_header(0, 0, 0, 0, 0, 0).size(), 0,
                                loss, error))
                print_loss(loss);
            else
                printf("    %s\n", error.c_str());
            continue;
        }
        Read read;
        if (last && *starts != last->next_sequence) {
            read.exists = ::access(path.c_str(), F_OK) == 0;
            read.error = "AOF increment does not continue previous sequences";
        } else {
            read = read_increment(path, shards, starts);
        }
        if (read.plan) {
            print_whole(name, *read.plan, read.plan->replayed_records, read.plan->groups_skipped,
                        size);
            shards = read.plan->shard_count;
            last = std::move(read.plan);
            continue;
        }
        if (read.error.empty()) read.error = "the manifest names this file, and it is missing";
        damaged = true;
        if (!read.report.content) {
            // Nothing is wrong inside a file: one that should be there, or its end, is not. The files up
            // to the one before are a log of their own.
            printf("%s: DAMAGED: %s\n", name.c_str(), read.error.c_str());
            if (!last || (read.exists && *starts == last->next_sequence)) break;
            const std::string& kept = names[index - 1];
            verdict.cut = ::stat(log.path(kept).c_str(), &verdict.before) == 0;
            verdict.middle = true;
            verdict.index = index - 1;
            verdict.name = kept;
            verdict.good = static_cast<uint64_t>(verdict.before.st_size);
            printf("    the log is whole up to the end of %s\n", kept.c_str());
            --index;  // comes again, as what is lost
            continue;
        }
        const uint64_t at = read.report.at;
        uint64_t good = read.report.good;
        printf("%s: DAMAGED at byte %llu: %s\n", name.c_str(), static_cast<ull>(at),
               read.error.c_str());
        // The reader has to accept what is left. Each refusal names an earlier point.
        Read kept;
        while (good && !(kept = read_increment(path, shards, starts, good)).plan) {
            if (!kept.report.content || kept.report.good >= good) break;
            good = kept.report.good;
        }
        if (good && !kept.plan) {
            printf("    and the part before it cannot be used either: %s\n", kept.error.c_str());
            break;
        }
        printf("    last good offset %llu of %llu, %s before it\n", static_cast<ull>(good),
               static_cast<ull>(size),
               counted(kept.plan ? kept.plan->replayed_records : 0, "record").c_str());
        if (kept.plan) print_idle(*kept.plan, kept.plan->groups_skipped);
        AofLoss loss;
        const uint64_t header = aof_increment_header(0, 0, 0, 0, 0, 0).size();
        if (!aof_survey(path.c_str(), good ? good : header, at, loss, error)) {
            printf("    %s\n", error.c_str());
            break;
        }
        printf("    a cut there takes %llu bytes away\n", static_cast<ull>(size - good));
        print_loss(loss);
        const bool more = index + 1 < names.size();
        // Without a header the bytes may be anything. Only the beginning of one is the torn end of a file
        // that was just created.
        static constexpr char kMagic[] = "TOMOAOF";
        bool begun = good != 0;
        if (!good && size < header) {
            char bytes[sizeof(kMagic)] = {};
            const Fd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
            const size_t length = std::min<size_t>(size, sizeof(bytes));
            begun = file.fd >= 0 &&
                    ::pread(file.fd, bytes, length, 0) == static_cast<ssize_t>(length) &&
                    std::memcmp(bytes, kMagic, length) == 0;
        }
        const bool follows = loss.first_frame != UINT64_MAX;
        verdict.middle = follows || more || !begun;
        if (follows)
            printf(
                "    this is not the end of the file: whole frames follow, the first at byte %llu\n",
                static_cast<ull>(loss.first_frame));
        else if (more)
            printf(
                "    this is not the end of the log: %s\n",
                counted(names.size() - index - 1, "more increment").append(" behind it").c_str());
        else if (begun)
            printf("    nothing readable follows: this is the end of the log\n");
        else
            printf("    the file does not begin like an increment\n");
        verdict.cut = ::stat(path.c_str(), &verdict.before) == 0;
        verdict.index = index;
        verdict.name = name;
        verdict.good = good;
        if (!good) {
            // The emptied increment continues the files before it, and routes keys as they do.
            if (last)
                verdict.header = header_like(*last);
            else if (base)
                verdict.header = header_like(*base);
            else if (verdict.listed && !base_lost)
                verdict.header = aof_increment_header(
                    persistence_routing_version(static_cast<uint32_t>(starts->size())),
                    static_cast<uint32_t>(starts->size()), static_cast<uint32_t>(g_hash_kind),
                    g_hash_seed, g_sip_k0, g_sip_k1);
            else if (!base_lost && follows)
                verdict.cut = false;  // everything, and no word about the keys: that is no repair
        }
    }
    if (!damaged && !base_lost) printf("the files do not fit together: %s\n", refusal.c_str());
    if (base_lost) verdict.cut = false;
}

Verdict check(const Log& log) {
    Verdict verdict;
    AofManifestData manifest;
    std::string error, warning;
    {
        BootRecovery boot;
        any_database(boot);
        if (!aof_read_manifest(log.manifest(), verdict.listed, manifest, error, &boot)) {
            printf(
                "%s: DAMAGED: %s. Without it nobody can say which files make up the log: restore it "
                "from a copy\n",
                log.manifest().c_str(), error.c_str());
            verdict.exit = kDamaged;
            return verdict;
        }
    }
    BootRecovery boot;
    any_database(boot);
    if (aof_read_recovery(log.config, Config::kShardsAuto, boot.snapshot, boot.increments, warning,
                          error, &boot)) {
        if (!boot.snapshot && boot.increments.empty()) {
            printf("%s holds no append-only log named %s\n", log.directory.c_str(),
                   log.basename.c_str());
            verdict.empty = true;
            verdict.exit = kNotChecked;
            return verdict;
        }
        if (boot.snapshot) {
            const uint64_t size = size_of(log.path(manifest.base_name));
            printf("%s: base, last good offset %llu of %llu, whole\n", manifest.base_name.c_str(),
                   static_cast<ull>(size), static_cast<ull>(size));
        }
        uint64_t records = 0, skipped = 0;  // the last plan has the sums of all
        for (size_t i = 0; i < boot.increments.size(); ++i) {
            const AofReplayPlan& plan = *boot.increments[i];
            const bool sums = verdict.listed && i + 1 == boot.increments.size();
            const std::string name =
                verdict.listed ? manifest.increments[i].second : log.basename + ".1.incr.tomo";
            print_whole(name, plan, plan.replayed_records - (sums ? records : 0),
                        plan.groups_skipped - (sums ? skipped : 0), size_of(log.path(name)));
            records += plan.replayed_records;
            skipped += plan.groups_skipped;
        }
        return verdict;
    }
    verdict.exit = kDamaged;
    if (!verdict.listed && ::access(aof_file_path(log.config).c_str(), F_OK) != 0)
        printf("%s\n", error.c_str());  // files without a manifest: the reader names them
    else
        examine(log, manifest, verdict, error);
    return verdict;
}

// Repair. Every step leaves the directory in a state that a second run repairs.

bool failed(const std::string& what) {
    printf("%s: %s\n", what.c_str(), std::strerror(errno));
    return false;
}

bool sync_directory(const Log& log) {
    const Fd directory(::open(log.directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    return (directory.fd >= 0 && ::fsync(directory.fd) == 0) ||
           failed("could not sync " + log.directory);
}

bool write_all(int fd, const uint8_t* bytes, size_t length) {
    while (length) {
        const ssize_t n = ::write(fd, bytes, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return false;
        }
        bytes += n;
        length -= static_cast<size_t>(n);
    }
    return true;
}

// A name for what is cut from `name` at `offset` that no file has. The server knows no such name.
std::string aside(const Log& log, const std::string& name, uint64_t offset) {
    const std::string first = name + ".cut-" + std::to_string(offset);
    std::string candidate = first;
    struct stat st {};
    for (unsigned n = 2; ::lstat(log.path(candidate).c_str(), &st) == 0; ++n)
        candidate = first + "." + std::to_string(n);
    return candidate;
}

// The new file belongs to the owner of the old one, also when root runs the tool.
bool create_like(const std::string& path, const struct stat& like, int& fd) {
    fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (::geteuid() == 0 && ::fchown(fd, like.st_uid, like.st_gid) != 0) return false;
    return ::fchmod(fd, like.st_mode & 0777) == 0;
}

bool copy_end(int from, uint64_t at, uint64_t size, const std::string& path,
              const struct stat& like) {
    int out = -1;
    bool ok = create_like(path, like, out);
    const Fd target(out);
    std::vector<uint8_t> buffer(kSnapshotChunkBytes);
    while (ok && at < size) {
        const ssize_t n = ::pread(from, buffer.data(), std::min<uint64_t>(buffer.size(), size - at),
                                  static_cast<off_t>(at));
        if (n < 0 && errno == EINTR) continue;
        if (!n) errno = EIO;
        ok = n > 0 && write_all(target.fd, buffer.data(), static_cast<size_t>(n));
        if (ok) at += static_cast<uint64_t>(n);
    }
    if (ok) ok = ::fsync(target.fd) == 0;
    if (ok) return true;
    failed("could not keep a copy in " + path + ", nothing is cut");
    if (target.fd >= 0) (void)::unlink(path.c_str());
    return false;
}

// The manifest without the increments behind the cut. Its other lines stay as they are.
bool shorten_manifest(const Log& log, size_t kept) {
    const std::string path = log.manifest();
    std::string text, out;
    const Fd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    struct stat st {};
    if (file.fd < 0 || ::fstat(file.fd, &st) != 0) return failed("could not read " + path);
    text.resize(static_cast<size_t>(st.st_size));
    if (!RecoveryFile(::dup(file.fd)).read(0, reinterpret_cast<uint8_t*>(text.data()), text.size()))
        return failed("could not read " + path);
    size_t increments = 0;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size() - 1) + 1;
        const std::string line = text.substr(at, end - at);
        at = end;
        // The start vector is the last field, and only an increment has one.
        static constexpr char kStart[] = " type i start ";
        const size_t start = line.rfind(kStart);
        const bool increment =
            start != std::string::npos &&
            line.find_first_not_of("0123456789,\n", start + sizeof(kStart) - 1) == line.npos;
        if (!increment || increments++ <= kept) out += line;
    }
    const std::string temporary = path + ".tmp." + std::to_string(::getpid()) + ".0";
    int fd = -1;
    bool ok = create_like(temporary, st, fd);
    const Fd target(fd);
    ok = ok && write_all(fd, reinterpret_cast<const uint8_t*>(out.data()), out.size()) &&
         ::fsync(fd) == 0 && ::rename(temporary.c_str(), path.c_str()) == 0;
    if (ok) return sync_directory(log);
    failed("could not write " + path);
    if (fd >= 0) (void)::unlink(temporary.c_str());
    return false;
}

bool fix(const Log& log, const Verdict& verdict) {
    const std::string path = log.path(verdict.name);
    const Fd file(::open(path.c_str(), O_RDWR | O_CLOEXEC));
    struct stat now {};
    if (file.fd < 0 || ::fstat(file.fd, &now) != 0) return failed("could not open " + path);
    // Held until the end: a server that starts meanwhile waits in its open() until the kernel takes the
    // lease back, and a server that has the file already is seen here.
    const Use use = lease(file.fd, F_WRLCK);
    if (use == Use::Held || (use == Use::Unknown && holder(now))) {
        printf("%s is in use, nothing is cut\n", path.c_str());
        return false;
    }
    if (now.st_ino != verdict.before.st_ino || now.st_dev != verdict.before.st_dev ||
        now.st_size != verdict.before.st_size ||
        now.st_mtim.tv_sec != verdict.before.st_mtim.tv_sec ||
        now.st_mtim.tv_nsec != verdict.before.st_mtim.tv_nsec) {
        printf("%s has changed since it was checked, nothing is cut\n", path.c_str());
        return false;
    }
    const uint64_t size = static_cast<uint64_t>(now.st_size);
    if (verdict.good < size) {
        const std::string copy = aside(log, verdict.name, verdict.good);
        if (!copy_end(file.fd, verdict.good, size, log.path(copy), now) || !sync_directory(log))
            return false;
        printf("kept: %s (%llu bytes)\n", copy.c_str(), static_cast<ull>(size - verdict.good));
    }
    // From here on the shorter manifest names a damaged last file, which this tool repairs. The other
    // way round it would name files that continue what is gone.
    if (!verdict.dropped.empty() && !shorten_manifest(log, verdict.index)) return false;
    if (!verdict.good && verdict.header.empty()) {
        // The one increment of a log without a manifest, and it never began: a boot without the file
        // starts a new one.
        if (::unlink(path.c_str()) != 0) return failed("could not remove " + path);
        printf("removed: %s\n", verdict.name.c_str());
    } else if (verdict.good < size || !verdict.header.empty()) {
        if (::ftruncate(file.fd, static_cast<off_t>(verdict.good)) != 0 ||
            (!verdict.good && !write_all(file.fd, verdict.header.data(), verdict.header.size())) ||
            ::fsync(file.fd) != 0)
            return failed("could not cut " + path);
        printf("cut: %s at byte %llu\n", verdict.name.c_str(), static_cast<ull>(verdict.good));
    }
    for (const std::string& name : verdict.dropped) {
        const std::string to = aside(log, name, 0);
        if (::rename(log.path(name).c_str(), log.path(to).c_str()) == 0)
            printf("kept: %s, all of %s\n", to.c_str(), name.c_str());
        else if (errno != ENOENT)
            return failed("could not move " + name + " aside");
    }
    return sync_directory(log);
}

bool agreed() {
    printf("Cut the log there? What is cut is kept beside the file. Type yes: ");
    std::fflush(stdout);
    char answer[16] = {};
    return std::fgets(answer, sizeof(answer), stdin) &&
           (!std::strcmp(answer, "yes\n") || !std::strcmp(answer, "yes"));
}

int usage() {
    printf(
        "usage: tomokv --check-aof DIRECTORY|MANIFEST [--fix [--yes] [--from-damage]]\n"
        "  checks an append-only log with the reader of a boot; no server may be using it\n"
        "  --fix          cut a damaged end at the last point that leaves whole groups\n"
        "  --yes          with --fix: do not ask\n"
        "  --from-damage  with --fix: cut also when readable data follow the damage, and lose them\n"
        "exit: 0 clean, 1 damaged, 2 not checked\n");
    return kNotChecked;
}

}  // namespace

bool aof_check_requested(int argc, char** argv) {
    return argc > 1 && !std::strcmp(argv[1], "--check-aof");
}

int aof_check_main(int argc, char** argv) try {
    bool repair = false, yes = false, from_damage = false;
    const char* target = nullptr;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--fix"))
            repair = true;
        else if (!std::strcmp(argv[i], "--yes"))
            yes = true;
        else if (!std::strcmp(argv[i], "--from-damage"))
            from_damage = true;
        else if (!target && argv[i][0] != '-')
            target = argv[i];
        else
            return usage();
    }
    if (!target || ((yes || from_damage) && !repair)) return usage();
    std::signal(SIGIO, SIG_IGN);  // somebody opens a file on which there is a lease
    Log log;
    if (!find_log(target, log) || in_use(log)) return kNotChecked;
    printf("checking %s/%s.manifest\n", log.directory.c_str(), log.basename.c_str());
    const Verdict verdict = check(log);
    if (verdict.exit != kDamaged) {
        if (verdict.exit == kClean) printf("clean\n");
        return verdict.exit;
    }
    if (!verdict.cut) {
        printf("damaged, and no cut repairs it%s\n", repair ? ": nothing is changed" : "");
        return kDamaged;
    }
    if (!repair) {
        printf("damaged: --fix%s cuts %s at byte %llu\n", verdict.middle ? " --from-damage" : "",
               verdict.name.c_str(), static_cast<ull>(verdict.good));
        return kDamaged;
    }
    if (verdict.middle && !from_damage) {
        printf(
            "damaged in the middle: a cut also loses the data behind the damage. Nothing is changed; "
            "--fix --from-damage cuts there\n");
        return kDamaged;
    }
    if (!yes && !agreed()) {
        printf("nothing is changed\n");
        return kDamaged;
    }
    if (!fix(log, verdict)) return kDamaged;
    printf("checking again\n");
    const Verdict after = check(log);
    if (after.exit == kClean || after.empty) {
        printf("clean\n");
        return kClean;
    }
    printf("still damaged\n");
    return kDamaged;
} catch (const std::bad_alloc&) {
    printf("out of memory, not checked\n");
    return kNotChecked;
}

}  // namespace tomo
