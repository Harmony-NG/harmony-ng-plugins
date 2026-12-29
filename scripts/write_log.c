/* Preloaded into a plugin by scripts/fake_hub.py: every path that it (or a helper it starts) opens for
 * writing, creates, renames, links, truncates or removes goes as one line into the file $WRITE_LOG, also
 * when the call fails. It sees the calls to a shared C library: a static binary leaves no $WRITE_LOG at
 * all. Not seen: a direct syscall(), a helper that starts without LD_PRELOAD, a change of mode, owner or
 * times, the file that bind() makes for a socket. */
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
    if (!log || !path) return;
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

/* The other calls: what to note first, then the real one */
#define CALL(type, name, params, args, noted) \
    type name params {                        \
        noted;                                \
        return REAL(name) args;               \
    }
#define PATH(type, name, params, args) CALL(type, name, params, args, note(AT_FDCWD, path))
#define FOPEN(name) CALL(FILE *, name, (const char *path, const char *mode), (path, mode), \
                         if (strpbrk(mode, "wa+")) note(AT_FDCWD, path))
#define FREOPEN(name) CALL(FILE *, name, (const char *path, const char *mode, FILE *f), (path, mode, f), \
                           if (strpbrk(mode, "wa+")) note(AT_FDCWD, path))
#define TWO(name, noted) CALL(int, name, (const char *from, const char *to), (from, to), noted)

/* what open() becomes with _FORTIFY_SOURCE */
#define OPEN_2(name) CALL(int, name, (const char *path, int flags), (path, flags), \
                          if (flags & WRITES) note(AT_FDCWD, path))
int __open_2(const char *path, int flags);
int __open64_2(const char *path, int flags);
OPEN_2(__open_2)
OPEN_2(__open64_2)

FOPEN(fopen)
FOPEN(fopen64)
FREOPEN(freopen)
FREOPEN(freopen64)
PATH(int, creat, (const char *path, mode_t mode), (path, mode))
PATH(int, creat64, (const char *path, mode_t mode), (path, mode))
PATH(int, mkdir, (const char *path, mode_t mode), (path, mode))
PATH(int, mkfifo, (const char *path, mode_t mode), (path, mode))
PATH(int, truncate, (const char *path, off_t size), (path, size))
PATH(int, truncate64, (const char *path, off64_t size), (path, size))
PATH(int, mkstemp, (char *path), (path))
PATH(int, mkstemp64, (char *path), (path))
PATH(char *, mkdtemp, (char *path), (path))
PATH(int, mkostemp, (char *path, int flags), (path, flags))
PATH(int, mkostemp64, (char *path, int flags), (path, flags))
PATH(int, unlink, (const char *path), (path))
PATH(int, rmdir, (const char *path), (path))
PATH(int, remove, (const char *path), (path))
TWO(rename, (note(AT_FDCWD, from), note(AT_FDCWD, to)))
TWO(link, note(AT_FDCWD, to))
TWO(symlink, note(AT_FDCWD, to))
CALL(int, mkdirat, (int dir, const char *path, mode_t mode), (dir, path, mode), note(dir, path))
CALL(int, unlinkat, (int dir, const char *path, int flags), (dir, path, flags), note(dir, path))
CALL(int, symlinkat, (const char *to, int dir, const char *path), (to, dir, path), note(dir, path))
CALL(int, linkat, (int from, const char *old, int dir, const char *path, int flags), (from, old, dir, path, flags),
     note(dir, path))
CALL(int, renameat, (int from, const char *old, int dir, const char *path), (from, old, dir, path),
     (note(from, old), note(dir, path)))
CALL(int, renameat2, (int from, const char *old, int dir, const char *path, unsigned flags),
     (from, old, dir, path, flags), (note(from, old), note(dir, path)))
