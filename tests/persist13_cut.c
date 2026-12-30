// LD_PRELOAD shim for persist13_cut.py: what a crash finds at every step of a rewrite. While the file
// $PERSIST13_CUT/on exists, each call that makes files durable or changes names in the append-only
// directory ($PERSIST13_CUT_DIR) is one step: fsync, fdatasync, rename, unlink and an open that creates.
// Before and after each step the directory is copied to $PERSIST13_CUT/<step>.before and .after, and
// $PERSIST13_CUT/steps gets a line: number, time, call, name, second name or size at the begin. If
// $PERSIST13_CUT/fail holds the number of a step, that sync fails with EIO instead.
// One step at a time, so that the copies have an order. PERSIST13_CUT_MS makes every sync take that long.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
static int step;

static int raw_open(const char *path, int flags, int mode) { return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode); }

static void copy(const char *from, const char *to) {
    char bytes[65536];
    const int in = raw_open(from, O_RDONLY | O_CLOEXEC, 0), out = raw_open(to, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    ssize_t n;
    while (in >= 0 && out >= 0 && (n = syscall(SYS_read, in, bytes, sizeof(bytes))) > 0)
        if (syscall(SYS_write, out, bytes, (size_t)n) != n) break;
    if (in >= 0) syscall(SYS_close, in);
    if (out >= 0) syscall(SYS_close, out);
}

static void keep(const char *side) {
    const char *home = getenv("PERSIST13_CUT"), *from = getenv("PERSIST13_CUT_DIR");
    char to[1024], a[2048], b[2048];
    snprintf(to, sizeof(to), "%s/%d.%s", home, step, side);
    if (mkdir(to, 0700)) return;
    DIR *dir = opendir(from);
    for (struct dirent *e; dir && (e = readdir(dir));) {
        if (e->d_name[0] == '.' || strstr(e->d_name, ".base.tomo.tmp.")) continue;
        snprintf(a, sizeof(a), "%s/%s", from, e->d_name);
        snprintf(b, sizeof(b), "%s/%s", to, e->d_name);
        copy(a, b);
    }
    if (dir) closedir(dir);
}

static int armed(void) {
    const char *home = getenv("PERSIST13_CUT");
    char on[1024];
    if (!home) return 0;
    snprintf(on, sizeof(on), "%s/on", home);
    return !access(on, F_OK);
}

// The name within the append-only directory. Null: something else.
static const char *inside(const char *path) {
    const char *dir = getenv("PERSIST13_CUT_DIR");
    const size_t n = dir ? strlen(dir) : 0;
    if (!n || strncmp(path, dir, n) || (path[n] && path[n] != '/')) return NULL;
    return path[n] ? path + n + 1 : ".";
}

static void begin(const char *call, const char *name, const char *more) {
    char path[1024], line[2048];
    struct timespec now;
    pthread_mutex_lock(&one);
    ++step;
    keep("before");
    clock_gettime(CLOCK_MONOTONIC, &now);
    snprintf(path, sizeof(path), "%s/steps", getenv("PERSIST13_CUT"));
    const int n = snprintf(line, sizeof(line), "%d %ld.%09ld %s %s %s\n", step, (long)now.tv_sec, now.tv_nsec, call, name, more);
    const int fd = raw_open(path, O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (syscall(SYS_write, fd, line, (size_t)n) != n) abort();
        syscall(SYS_close, fd);
    }
}

static void end(void) {
    const int error = errno;
    keep("after");
    pthread_mutex_unlock(&one);
    errno = error;
}

static int fails(void) {
    char path[1024], text[16] = "";
    snprintf(path, sizeof(path), "%s/fail", getenv("PERSIST13_CUT"));
    const int fd = raw_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    const ssize_t n = syscall(SYS_read, fd, text, sizeof(text) - 1);
    syscall(SYS_close, fd);
    return n > 0 && atoi(text) == step;
}

static int make_durable(long call, const char *name_of_call, int fd) {
    char link[64], path[1024], size[32];
    struct stat st;
    const char *name = NULL;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    const ssize_t n = readlink(link, path, sizeof(path) - 1);
    if (n > 0) path[n] = 0;
    if (n > 0 && !fstat(fd, &st) && armed()) name = inside(path);
    if (!name) return (int)syscall(call, fd);
    snprintf(size, sizeof(size), "%ld", S_ISREG(st.st_mode) ? (long)st.st_size : 0);
    begin(name_of_call, name, size);
    const char *ms = getenv("PERSIST13_CUT_MS");
    if (ms) {
        struct timespec wait = {atol(ms) / 1000, atol(ms) % 1000 * 1000000};
        while (nanosleep(&wait, &wait)) {}
    }
    int result = -1;
    if (fails()) errno = EIO;
    else result = (int)syscall(call, fd);
    end();
    return result;
}
int fdatasync(int fd) { return make_durable(SYS_fdatasync, "fdatasync", fd); }
int fsync(int fd) { return make_durable(SYS_fsync, "fsync", fd); }

int rename(const char *from, const char *to) {
    const char *a = inside(from), *b = inside(to);
    if (!a || !b || !armed()) return (int)syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0);
    begin("rename", a, b);
    const int result = (int)syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0);
    end();
    return result;
}
int unlink(const char *path) {
    const char *name = inside(path);
    if (!name || !armed()) return (int)syscall(SYS_unlinkat, AT_FDCWD, path, 0);
    begin("unlink", name, "-");
    const int result = (int)syscall(SYS_unlinkat, AT_FDCWD, path, 0);
    end();
    return result;
}
static int create(const char *path, int flags, int mode) {
    const char *name = flags & O_CREAT ? inside(path) : NULL;
    if (!name || !armed()) return raw_open(path, flags, mode);
    begin("open", name, "-");
    const int result = raw_open(path, flags, mode);
    end();
    return result;
}
int open(const char *path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(more, int) : 0;
    va_end(more);
    return create(path, flags, mode);
}
int open64(const char *path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(more, int) : 0;
    va_end(more);
    return create(path, flags | O_LARGEFILE, mode);
}
