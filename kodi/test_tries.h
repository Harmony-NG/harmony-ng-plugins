/* For the retry part of test_fake_kodi.py (gcc -include): each connection the plugin begins, with its time and its
 * port, goes to the file tries in its working directory. */
#ifndef KODI_TEST_TRIES_H
#define KODI_TEST_TRIES_H
#define _GNU_SOURCE
#include <stdio.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/socket.h>
static inline int test_connect(int fd, const struct sockaddr *to, socklen_t len) {
    struct timespec t;
    FILE *f = fopen("tries", "a");
    clock_gettime(CLOCK_REALTIME, &t);
    if (f) {
        fprintf(f, "%ld.%03ld %d\n", (long)t.tv_sec, t.tv_nsec / 1000000, ntohs(((const struct sockaddr_in *)(const void *)to)->sin_port));
        fclose(f);
    }
    return connect(fd, to, len);
}
#define connect test_connect
#endif
