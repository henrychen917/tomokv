// LD_PRELOAD shim for persist13_room.py and persist13_late.py: a device that takes $PERSIST13_RATE bytes a
// second. A writev to a regular file returns when that device would have had its bytes. With
// $PERSIST13_LATE the kernel gets them only then: a kill during the write loses them all, as it would
// lose what a throttled writev has not copied yet. Only the syscall storage engine writes in this way
// (--net-io epoll). With $PERSIST13_CREATE_MS every engine waits that long for each new file and
// for each change of the manifest's name. Say which thread made the call so a missed hook is visible.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static void device(double bytes, const char *rate) {
    const double seconds = bytes / atof(rate);
    struct timespec wait = {(time_t)seconds, (long)((seconds - (time_t)seconds) * 1e9)};
    while (nanosleep(&wait, &wait)) {}
}

ssize_t writev(int fd, const struct iovec *iov, int count) {
    struct stat st;
    const char *rate = getenv("PERSIST13_RATE");
    if (!rate || fstat(fd, &st) || !S_ISREG(st.st_mode)) return syscall(SYS_writev, fd, iov, count);
    const int late = getenv("PERSIST13_LATE") != NULL;
    if (late) {
        double bytes = 0;
        for (int i = 0; i < count; ++i) bytes += (double)iov[i].iov_len;
        device(bytes, rate);
    }
    const ssize_t done = syscall(SYS_writev, fd, iov, count);
    if (done > 0 && !late) device((double)done, rate);
    return done;
}

static void metadata(const char *operation, const char *path, const char *ms) {
    char name[16] = {};  // Linux PR_GET_NAME includes the terminating zero.
    prctl(PR_GET_NAME, name);
    fprintf(stderr, "slowdisk %s %s %s\n", operation, name, path);
    device(atof(ms), "1e3");
}

int rename(const char *from, const char *to) {
    const char *ms = getenv("PERSIST13_CREATE_MS");
    if (ms && strstr(from, ".manifest.tmp.")) metadata("rename", to, ms);
    return syscall(SYS_renameat, AT_FDCWD, from, AT_FDCWD, to);
}

static int make(const char *path, int flags, va_list more) {
    const mode_t mode = flags & O_CREAT ? va_arg(more, mode_t) : 0;
    const char *ms = getenv("PERSIST13_CREATE_MS");
    if (ms && (flags & O_CREAT) && ((flags & O_EXCL) || strstr(path, ".manifest.tmp.")))
        metadata("create", path, ms);
    return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}
int open(const char *path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    const int fd = make(path, flags, more);
    va_end(more);
    return fd;
}
int open64(const char *path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    const int fd = make(path, flags | O_LARGEFILE, more);
    va_end(more);
    return fd;
}
