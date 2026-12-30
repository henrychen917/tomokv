// Another machine for a server that knows nothing of it (tests/machines.py, docs/PORTABILITY.md).
// Preloaded into the ordinary release image: every file under /proc and /sys that tells what the
// machine is comes from a tree of its own, and the CPUs are virtual ones that run on the real ones.
//   MACHINE_ROOT   the tree; a file that it does not have does not exist on that machine
//   MACHINE_CPUS   how many CPUs the machine has (ids from 0); without it the real ones
//   MACHINE_REAL   the real CPUs that carry them, "56,57,...": virtual CPU n runs on number n modulo as many
//   MACHINE_ONLINE the virtual CPUs that the process may use, "0,1,..." (all without it)
// What stays real: time, speed, the kernel's own work. So this tells what a server derives, whether it
// starts and works, and never how fast that machine would be.
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* const kinds[] = {"/sys/devices/system/cpu/", "/sys/devices/system/node", "/sys/fs/cgroup",
                                    "/sys/class/net", "/proc/irq", "/proc/self/cgroup", "/proc/self/mountinfo",
                                    "/proc/meminfo"};

#define REAL(name) \
    static __typeof__(&name) real; \
    if (!real) real = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

static const char* moved(const char* path, char* room) {
    const char* root = getenv("MACHINE_ROOT");
    if (!root || !path) return path;
    for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); ++i)
        if (!strncmp(path, kinds[i], strlen(kinds[i]))) {
            snprintf(room, PATH_MAX, "%s%s", root, path);
            return room;
        }
    return path;
}

FILE* fopen(const char* path, const char* mode) {
    char room[PATH_MAX];
    REAL(fopen);
    return real(moved(path, room), mode);
}
FILE* fopen64(const char* path, const char* mode) {
    char room[PATH_MAX];
    REAL(fopen64);
    return real(moved(path, room), mode);
}
#define OPEN(name) \
    int name(const char* path, int flags, ...) { \
        char room[PATH_MAX]; \
        va_list args; \
        va_start(args, flags); \
        const mode_t mode = ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) ? va_arg(args, mode_t) : 0; \
        va_end(args); \
        REAL(name); \
        return real(moved(path, room), flags, mode); \
    }
OPEN(open)
OPEN(open64)
DIR* opendir(const char* path) {
    char room[PATH_MAX];
    REAL(opendir);
    return real(moved(path, room));
}

long sysconf(int name) {
    REAL(sysconf);
    if (getenv("MACHINE_ROOT")) {
        if (name >= _SC_LEVEL1_ICACHE_SIZE && name <= _SC_LEVEL4_CACHE_LINESIZE) return 0;  // the processor is not asked either
        if (name == _SC_PHYS_PAGES || name == _SC_AVPHYS_PAGES) {
            // Without the heap: a worker asks this on the beat of its timer, and what it frees there keeps it awake.
            char text[4096] = "";
            const int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
            if (fd >= 0) (void)!read(fd, text, sizeof text - 1), close(fd);
            const char* const line = strstr(text, name == _SC_PHYS_PAGES ? "MemTotal:" : "MemAvailable:");
            const long kilobytes = line ? atol(strchr(line, ':') + 1) : -1;
            return kilobytes < 0 ? -1 : kilobytes / (real(_SC_PAGESIZE) / 1024);
        }
        if (getenv("MACHINE_CPUS") && (name == _SC_NPROCESSORS_CONF || name == _SC_NPROCESSORS_ONLN))
            return atol(getenv("MACHINE_CPUS"));
    }
    return real(name);
}

// ---- virtual CPUs ------------------------------------------------------------------------------
static __thread int pinned = -1;  // the virtual CPU of this thread, once it has only one
static int width;                 // virtual CPUs, 0: the real ones
static int real_cpu[1024], reals;
static char online[4096];

static int list(const char* text, void (*take)(int)) {
    int n = 0;
    while (text && *text) {
        char* end;
        const long id = strtol(text, &end, 10);
        if (end == text) break;
        take((int)id);
        ++n;
        text = *end == ',' ? end + 1 : end;
    }
    return n;
}
static void take_real(int id) { if (reals < 1024) real_cpu[reals++] = id; }
static void take_online(int id) { if (id >= 0 && id < 4096) online[id] = 1; }
__attribute__((constructor)) static void begin(void) {
    const char* cpus = getenv("MACHINE_CPUS");
    list(getenv("MACHINE_REAL"), take_real);
    if (!cpus || !reals) return;
    width = atoi(cpus);
    if (!list(getenv("MACHINE_ONLINE"), take_online))
        for (int i = 0; i < width && i < 4096; ++i) online[i] = 1;
}

static int read_mask(size_t size, cpu_set_t* set) {
    if (size * CHAR_BIT < (size_t)width) { errno = EINVAL; return -1; }
    CPU_ZERO_S(size, set);
    if (pinned >= 0) CPU_SET_S(pinned, size, set);
    else for (int i = 0; i < width; ++i) if (online[i]) CPU_SET_S(i, size, set);
    return 0;
}
// The virtual mask becomes the real CPUs that carry its members.
static int write_mask(size_t size, const cpu_set_t* set, cpu_set_t* out) {
    int first = -1, n = 0;
    CPU_ZERO(out);
    for (int i = 0; i < width && (size_t)i < size * CHAR_BIT; ++i)
        if (CPU_ISSET_S(i, size, set) && online[i]) {
            if (first < 0) first = i;
            ++n;
            CPU_SET(real_cpu[i % reals], out);
        }
    if (!n) return EINVAL;
    pinned = n == 1 ? first : -1;
    return 0;
}
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t* set) {
    REAL(sched_getaffinity);
    return width ? read_mask(size, set) : real(pid, size, set);
}
int pthread_getaffinity_np(pthread_t thread, size_t size, cpu_set_t* set) {
    REAL(pthread_getaffinity_np);
    return width ? (read_mask(size, set) ? errno : 0) : real(thread, size, set);
}
int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t* set) {
    REAL(sched_setaffinity);
    if (!width) return real(pid, size, set);
    cpu_set_t out;
    const int rc = write_mask(size, set, &out);
    if (rc) { errno = rc; return -1; }
    return real(pid, sizeof out, &out);
}
int pthread_setaffinity_np(pthread_t thread, size_t size, const cpu_set_t* set) {
    REAL(pthread_setaffinity_np);
    if (!width) return real(thread, size, set);
    cpu_set_t out;
    const int rc = write_mask(size, set, &out);
    return rc ? rc : real(thread, sizeof out, &out);
}
int sched_getcpu(void) {
    REAL(sched_getcpu);
    if (!width) return real();
    if (pinned >= 0) return pinned;
    const int here = real();
    for (int i = 0; i < width; ++i) if (online[i] && real_cpu[i % reals] == here) return i;
    return 0;
}
