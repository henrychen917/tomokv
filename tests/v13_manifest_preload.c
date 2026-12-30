// LD_PRELOAD shim for v13_manifest_live.py and v13_receipts_live.py. It fails one chosen call around
// the AOF manifest:
//   rename  the manifest rename itself
//   open    an open of the log directory
//   sync    the fsync of a directory in which this thread has just renamed a manifest
//   close   the close of that directory, after closing it
// $V13_FAULT/<name> arms a fault. The number in it says how many matching calls pass first. A fault
// that fired renames its file to <name>.fired, so a run in which nothing failed cannot pass.
// With the syscall engine it also holds one call on an increment, and then lets it pass or fail:
//   log-write             writev
//   log-sync, log-sync2   fdatasync, the second one after the first
//   image-write           writev, on a snapshot's temporary file
// The held call renames its file to <name>.fired and waits for <name>.pass or <name>.fail (ENOSPC).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static __thread int renamed;

static int fault(const char *name) {
    const char *directory = getenv("V13_FAULT");
    char path[512], fired[540], left[16] = "";
    if (!directory) return 0;
    snprintf(path, sizeof path, "%s/%s", directory, name);
    const int fd = syscall(SYS_openat, AT_FDCWD, path, O_RDWR);
    if (fd < 0) return 0;
    (void)!syscall(SYS_pread64, fd, left, sizeof left - 1, 0);
    const int skip = atoi(left);
    if (skip > 0) {
        const int n = snprintf(left, sizeof left, "%d ", skip - 1);
        (void)!syscall(SYS_pwrite64, fd, left, n, 0);
    }
    syscall(SYS_close, fd);
    if (skip > 0) return 0;
    snprintf(fired, sizeof fired, "%s.fired", path);
    syscall(SYS_rename, path, fired);
    errno = EIO;
    return 1;
}

static int ends(const char *text, const char *tail) {
    const size_t a = strlen(text), b = strlen(tail);
    return a >= b && !strcmp(text + a - b, tail);
}

static int is_directory(int fd) {
    struct stat st;
    return !fstat(fd, &st) && S_ISDIR(st.st_mode);
}

static int exists(const char *name, const char *suffix) {
    char path[540];
    snprintf(path, sizeof path, "%s/%s%s", getenv("V13_FAULT"), name, suffix);
    return !syscall(SYS_access, path, F_OK);
}

static int held(const char *name, int fd) {
    char link[64], path[512];
    if (!getenv("V13_FAULT") || !exists(name, "")) return 0;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t n = syscall(SYS_readlink, link, path, sizeof path - 1);
    if (n <= 0) return 0;
    path[n] = 0;
    if (!strstr(path, strcmp(name, "image-write") ? ".incr." : ".tmp.") || !fault(name)) return 0;
    for (;;) {
        if (exists(name, ".pass")) return 0;
        if (exists(name, ".fail")) break;
        usleep(1000);
    }
    errno = ENOSPC;
    return 1;
}

ssize_t writev(int fd, const struct iovec *vector, int count) {
    if (held("log-write", fd) || held("image-write", fd)) return -1;
    return syscall(SYS_writev, fd, vector, count);
}

int fdatasync(int fd) {
    if (getenv("V13_FAULT") && held(exists("log-sync", "") ? "log-sync" : "log-sync2", fd)) return -1;
    return syscall(SYS_fdatasync, fd);
}

int rename(const char *from, const char *to) {
    const int manifest = ends(to, ".manifest");
    if (manifest && fault("rename")) return -1;
    const int rc = syscall(SYS_rename, from, to);
    if (manifest && !rc) renamed = 1;
    return rc;
}

int fsync(int fd) {
    if (renamed && is_directory(fd) && fault("sync")) return -1;
    return syscall(SYS_fsync, fd);
}

int close(int fd) {
    const int last = renamed && is_directory(fd);
    int rc = syscall(SYS_close, fd);
    if (last) {
        renamed = 0;
        if (fault("close")) rc = -1;
    }
    return rc;
}

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    if ((flags & O_DIRECTORY) && ends(path, "appendonlydir") && fault("open")) return -1;
    return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

int __open_2(const char *path, int flags) { return open(path, flags); }
