/* For test_fake_kodi.py (gcc -include): the router and the echo requests are UDP servers of the test. There is
 * no router while the file no_router is in the plugin's working directory. */
#ifndef KODI_TEST_NET_H
#define KODI_TEST_NET_H
#define _GNU_SOURCE
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
static inline struct in_addr test_router(void) {
    return (struct in_addr){access("no_router", F_OK) == 0 ? 0 : inet_addr("127.0.0.9")};
}
#define GATEWAY test_router
#define PING_OPEN() socket(AF_INET, SOCK_DGRAM, 0)
#define PING_PORT 18292
#endif
