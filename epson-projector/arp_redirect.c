/* LD_PRELOAD for the host tests: fopen("/proc/net/arp") reads the file named by FAKE_ARP, so that the MAC learned
 * from the ARP table can be tested with a projector on the loopback address. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

FILE *fopen(const char *path, const char *mode) {
    static FILE *(*real)(const char *, const char *);
    const char *fake = getenv("FAKE_ARP");
    if (!real) real = (FILE * (*)(const char *, const char *)) dlsym(RTLD_NEXT, "fopen");
    if (fake && path && strcmp(path, "/proc/net/arp") == 0) path = fake;
    return real(path, mode);
}
