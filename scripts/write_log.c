/* Preloaded into a plugin by scripts/fake_hub.py: every path that it (or a helper it starts) opens for
 * writing, creates or renames to goes as one line into the file $WRITE_LOG, also when the call fails.
 * It sees the calls to a shared C library: a static binary leaves no $WRITE_LOG at all. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define REAL(f) ((__typeof__(&f))dlsym(RTLD_NEXT, #f))
#define WRITES (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)

static void note(int dir, const char *path) {
    char base[PATH_MAX] = "", link[64], line[2 * PATH_MAX + 2];
    const char *log = getenv("WRITE_LOG");
    int saved = errno;
    if (!log) return;
    if (path[0] && path[0] != '/') { /* relative: to the working directory, or to an open one */
        snprintf(link, sizeof(link), dir == AT_FDCWD ? "/proc/self/cwd" : "/proc/self/fd/%d", dir);
        ssize_t n = readlink(link, base, sizeof(base) - 2);
        if (n > 0) strcpy(base + n, "/");
    }
    int len = snprintf(line, sizeof(line), "%s%s\n", base, path);
    int fd = (int)syscall(SYS_openat, AT_FDCWD, log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0 && write(fd, line, (size_t)len) < 0) perror("write_log");
    if (fd >= 0) close(fd);
    errno = saved;
}

__attribute__((constructor)) static void started(void) {
    note(AT_FDCWD, "");
}

#define OPEN(name, params, args, dir)                       \
    int name params {                                       \
        mode_t mode = 0;                                    \
        if (flags & (O_CREAT | O_TMPFILE)) {                \
            va_list ap;                                     \
            va_start(ap, flags);                            \
            mode = va_arg(ap, mode_t);                      \
            va_end(ap);                                     \
        }                                                   \
        if (flags & WRITES) note(dir, path);                \
        return REAL(name) args;                             \
    }
OPEN(open, (const char *path, int flags, ...), (path, flags, mode), AT_FDCWD)
OPEN(open64, (const char *path, int flags, ...), (path, flags, mode), AT_FDCWD)
OPEN(openat, (int dir, const char *path, int flags, ...), (dir, path, flags, mode), dir)
OPEN(openat64, (int dir, const char *path, int flags, ...), (dir, path, flags, mode), dir)

int creat(const char *path, mode_t mode) {
    return open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

FILE *fopen(const char *path, const char *mode) {
    if (strpbrk(mode, "wa+")) note(AT_FDCWD, path);
    return REAL(fopen)(path, mode);
}

FILE *fopen64(const char *path, const char *mode) {
    if (strpbrk(mode, "wa+")) note(AT_FDCWD, path);
    return REAL(fopen64)(path, mode);
}

int mkdir(const char *path, mode_t mode) {
    note(AT_FDCWD, path);
    return REAL(mkdir)(path, mode);
}

int rename(const char *from, const char *to) {
    note(AT_FDCWD, to);
    return REAL(rename)(from, to);
}
