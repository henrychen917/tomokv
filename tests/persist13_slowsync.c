// LD_PRELOAD shim for persist13_sync.py: a device whose syncs take $PERSIST13_SYNC_MS milliseconds. If the
// file named by $PERSIST13_SYNC_FAIL exists, it is removed and the sync fails with EIO. Only regular files.
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int slow(long call, int fd) {
    struct stat st;
    const char *ms = getenv("PERSIST13_SYNC_MS"), *fail = getenv("PERSIST13_SYNC_FAIL");
    if (ms && !fstat(fd, &st) && S_ISREG(st.st_mode)) {
        struct timespec wait = {atol(ms) / 1000, atol(ms) % 1000 * 1000000};
        while (nanosleep(&wait, &wait)) {}
        if (fail && !unlink(fail)) {
            errno = EIO;
            return -1;
        }
    }
    return (int)syscall(call, fd);
}
int fdatasync(int fd) { return slow(SYS_fdatasync, fd); }
int fsync(int fd) { return slow(SYS_fsync, fd); }
