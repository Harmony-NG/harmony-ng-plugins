/* OPPO / Magnetar Blu-ray IP Control plugin for Harmony-NG.
 *
 * Protocols:
 *   OPPO UDP-203 / UDP-205           TCP port 23     #<CODE>\r
 *   OPPO BDP-103 / BDP-105 / BDP-9x  TCP port 48360  REMOTE <CODE>  (no line end)
 *   OPPO BDP-83                      TCP port 19999  REMOTE <CODE>  (no line end)
 *   Magnetar UDP800 / UDP900         TCP port 8102   #<CODE>\r\n + Wake-on-LAN
 *
 * Two-way live power state:
 *   Reads configured devices via GET /api/inventory (common/hub_devices.h),
 *   probes offline/online players non-blockingly with exponential backoff,
 *   queries #QPW (power status), parses @QPW OK ON/OFF (and @OK ON/OFF when
 *   the last command sent was QPW/PON/POF/POW), and reports power/availability
 *   to the Hub for devices with "stateSource": "plugin".
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include "plugin.h"
#include "events.h"
#include "hub_devices.h"

#define ID "oppo-bluray"
#define DEFAULT_PORT 23
#define MAX_DEVS 8

#ifndef KEEPALIVE_INTERVAL_MS
#define KEEPALIVE_INTERVAL_MS 15000
#endif

#ifndef PROBE_RETRY_MS
#define PROBE_RETRY_MS 2000
#endif

#ifndef PROBE_RETRY_MAX_MS
#define PROBE_RETRY_MAX_MS 15000
#endif

#ifndef EVENT_ASK_MS
#define EVENT_ASK_MS 1000
#endif

#ifndef EVENT_REPORT_MS
#define EVENT_REPORT_MS 2500
#endif

#define RESPONSE_WAIT_MS 500
#define POWER_SETTLE_MS 1200
#define WOL_RETRY_INTERVAL_MS 1000
#define WOL_RETRY_WINDOW_MS 60000
#define OFFLINE_BACKOFF_MS 2000

static volatile sig_atomic_t s_running = 1;
static void on_sig(int sig) { (void)sig; s_running = 0; }

typedef struct {
    const char *name;
    const char *code;
    int repeatable;
} oppo_cmd_t;

static const oppo_cmd_t k_commands[] = {
    {"PowerOn",        "PON", 0},
    {"PowerOff",       "POF", 0},
    {"PowerToggle",    "POW", 0},
    {"Play",           "PLA", 0},
    {"Pause",          "PAU", 0},
    {"Stop",           "STP", 0},
    {"Next",           "NXT", 0},
    {"Previous",       "PRE", 0},
    {"FastForward",    "FWD", 0},
    {"Rewind",         "REV", 0},
    {"Eject",          "EJT", 0},
    {"Home",           "HOM", 0},
    {"TopMenu",        "TTL", 0},
    {"PopUpMenu",      "MNU", 0},
    {"Return",         "RET", 0},
    {"DirectionUp",    "NUP", 1},
    {"DirectionDown",  "NDN", 1},
    {"DirectionLeft",  "NLT", 1},
    {"DirectionRight", "NRT", 1},
    {"Select",         "SEL", 0},
    {"Info",           "OSD", 0},
    {"Audio",          "AUD", 0},
    {"Subtitle",       "SUB", 0},
    {"Setup",          "SET", 0},
    {"VolumeUp",       "VUP", 1},
    {"VolumeDown",     "VDN", 1},
    {"Mute",           "MUT", 0},
    {"Input",          "INP", 0},
    {"Resolution",     "HDM", 0},
    {"HDR",            "HDR", 0},
    {"Dimmer",         "DIM", 0},
    {"PureAudio",      "PUR", 0},
    {"Red",            "RED", 0},
    {"Green",          "GRN", 0},
    {"Yellow",         "YLW", 0},
    {"Blue",           "BLU", 0},
    {"Number0",        "NU0", 0},
    {"Number1",        "NU1", 0},
    {"Number2",        "NU2", 0},
    {"Number3",        "NU3", 0},
    {"Number4",        "NU4", 0},
    {"Number5",        "NU5", 0},
    {"Number6",        "NU6", 0},
    {"Number7",        "NU7", 0},
    {"Number8",        "NU8", 0},
    {"Number9",        "NU9", 0},
};

typedef struct {
    int in_use;
    int from_inv;
    int seen_inv;
    int state_plugin;
    char device_id[64];
    char host[128];
    int port;
    char mac[32];

    int tcp_fd;
    int conn_fd;
    uint64_t conn_deadline_ms;
    uint64_t fail_until_ms;

    int power; /* -1 unknown, 0 off, 1 on */
    int last_reported_avail;
    int last_reported_power;
    int state_dirty;

    char last_cmd[8];
    char rx_buf[512];
    size_t rx_len;

    uint64_t last_tx_ms;
    uint64_t next_probe_ms;
    uint64_t probe_backoff_ms;
    uint64_t event_ask_ms;
    uint64_t event_ask2_ms;
    uint64_t event_report_ms;

    int wol_pending;
    uint64_t wol_until_ms;
    uint64_t wol_next_ms;
} oppo_dev_t;

static oppo_dev_t s_devs[MAX_DEVS];
static inv_t s_inv = {.fd = -1};
static int s_inv_loaded = 0;

static int is_bdp_port(int port) {
    return port == 48360 || port == 19999;
}

static int is_magnetar_port(int port) {
    return port == 8102;
}

static int is_power_cmd(const char *code) {
    return strcmp(code, "QPW") == 0 || strcmp(code, "PON") == 0 ||
           strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0;
}

static const char *lookup_code(const char *cmd, char *code_out, size_t code_sz, int *repeatable) {
    *repeatable = 0;
    for (size_t i = 0; i < sizeof(k_commands) / sizeof(k_commands[0]); i++) {
        if (strcmp(cmd, k_commands[i].name) == 0) {
            snprintf(code_out, code_sz, "%s", k_commands[i].code);
            *repeatable = k_commands[i].repeatable;
            return code_out;
        }
    }
    if (strlen(cmd) == 3 &&
        isupper((unsigned char)cmd[0]) &&
        isupper((unsigned char)cmd[1]) &&
        isupper((unsigned char)cmd[2])) {
        snprintf(code_out, code_sz, "%s", cmd);
        return code_out;
    }
    return NULL;
}

static void dev_reset_conn_state(oppo_dev_t *d) {
    if (d->tcp_fd >= 0) {
        close(d->tcp_fd);
        d->tcp_fd = -1;
    }
    if (d->conn_fd >= 0) {
        close(d->conn_fd);
        d->conn_fd = -1;
    }
    d->conn_deadline_ms = 0;
    d->rx_len = 0;
    d->rx_buf[0] = '\0';
    d->last_cmd[0] = '\0';
    if (d->power != -1) {
        d->power = -1;
        d->state_dirty = 1;
    }
    if (d->last_reported_avail != 0) {
        d->state_dirty = 1;
    }
}

static void dev_schedule_probe(oppo_dev_t *d, uint64_t now, int reset_backoff) {
    if (!d->state_plugin) {
        d->next_probe_ms = 0;
        return;
    }
    if (reset_backoff || d->probe_backoff_ms < PROBE_RETRY_MS) {
        d->probe_backoff_ms = PROBE_RETRY_MS;
    } else {
        d->probe_backoff_ms *= 2;
        if (d->probe_backoff_ms > PROBE_RETRY_MAX_MS) {
            d->probe_backoff_ms = PROBE_RETRY_MAX_MS;
        }
    }
    d->next_probe_ms = now + d->probe_backoff_ms;
}

static oppo_dev_t *dev_find_by_id(const char *device_id) {
    if (!device_id || !device_id[0]) return NULL;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].in_use && strcmp(s_devs[i].device_id, device_id) == 0) {
            return &s_devs[i];
        }
    }
    return NULL;
}

static oppo_dev_t *dev_find_by_addr(const char *host, int port) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].in_use && s_devs[i].port == port && strcmp(s_devs[i].host, host) == 0) {
            return &s_devs[i];
        }
    }
    return NULL;
}

static oppo_dev_t *dev_alloc(const char *device_id, const char *host, int port) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (!s_devs[i].in_use) {
            oppo_dev_t *d = &s_devs[i];
            memset(d, 0, sizeof(*d));
            d->in_use = 1;
            if (device_id) snprintf(d->device_id, sizeof(d->device_id), "%s", device_id);
            snprintf(d->host, sizeof(d->host), "%s", host);
            d->port = port;
            d->tcp_fd = -1;
            d->conn_fd = -1;
            d->power = -1;
            d->last_reported_avail = -1;
            d->last_reported_power = -2;
            return d;
        }
    }
    return NULL;
}

static void dev_set_power(oppo_dev_t *d, int pwr) {
    if (d->power != pwr) {
        d->power = pwr;
        d->state_dirty = 1;
    }
    if (d->last_reported_avail != 1 || d->last_reported_power != pwr) {
        d->state_dirty = 1;
    }
}

/* Parse complete response lines/frames in d->rx_buf.
 * Returns 1 if @ER was seen for the active command, 0 otherwise. */
static int dev_parse_rx(oppo_dev_t *d) {
    int saw_er = 0;
    while (d->rx_len > 0) {
        size_t end = 0;
        int found = 0;
        for (size_t i = 0; i < d->rx_len; i++) {
            if (d->rx_buf[i] == '\r' || d->rx_buf[i] == '\n') {
                end = i;
                found = 1;
                break;
            }
        }
        if (!found) break;

        char line[256];
        size_t copy_len = end < sizeof(line) - 1 ? end : sizeof(line) - 1;
        memcpy(line, d->rx_buf, copy_len);
        line[copy_len] = '\0';

        size_t consume = end + 1;
        while (consume < d->rx_len && (d->rx_buf[consume] == '\r' || d->rx_buf[consume] == '\n')) {
            consume++;
        }
        memmove(d->rx_buf, d->rx_buf + consume, d->rx_len - consume);
        d->rx_len -= consume;
        d->rx_buf[d->rx_len] = '\0';

        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;

        if (strncmp(p, "@ER", 3) == 0) {
            saw_er = 1;
        } else if (strncmp(p, "@QPW OK ON", 10) == 0 ||
                   strncmp(p, "@OK QPW ON", 10) == 0 ||
                   strncmp(p, "@PON OK", 7) == 0) {
            dev_set_power(d, 1);
        } else if (strncmp(p, "@QPW OK OFF", 11) == 0 ||
                   strncmp(p, "@OK QPW OFF", 11) == 0 ||
                   strncmp(p, "@POF OK", 7) == 0) {
            dev_set_power(d, 0);
        } else if (is_power_cmd(d->last_cmd)) {
            if (strncmp(p, "@OK ON", 6) == 0) {
                dev_set_power(d, 1);
            } else if (strncmp(p, "@OK OFF", 7) == 0) {
                dev_set_power(d, 0);
            }
        }
    }
    return saw_er;
}

static void wol_path(char *out, size_t out_sz) {
    const char *dir = getenv("HARMONY_PLUGIN_DATA");
    if (!dir || !dir[0]) dir = "/data/harmony/plugin-data/" ID;
    snprintf(out, out_sz, "%s/mac.txt", dir);
}

static void wol_load(oppo_dev_t *d) {
    if (d->mac[0]) return;
    char path[256], line[128];
    wol_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char host[128], mac[32];
        if (sscanf(line, "%127s %31s", host, mac) == 2 && strcmp(host, d->host) == 0) {
            snprintf(d->mac, sizeof(d->mac), "%s", mac);
            break;
        }
    }
    fclose(f);
}

static void wol_save(const oppo_dev_t *d) {
    if (!d->mac[0]) return;
    char path[256], tmp[272], line[128];
    wol_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *in = fopen(path, "r");
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    if (in) {
        while (fgets(line, sizeof(line), in)) {
            char host[128], mac[32];
            if (sscanf(line, "%127s %31s", host, mac) == 2 && strcmp(host, d->host) != 0) {
                fprintf(out, "%s %s\n", host, mac);
            }
        }
        fclose(in);
    }
    fprintf(out, "%s %s\n", d->host, d->mac);
    fclose(out);
    rename(tmp, path);
}

static void wol_learn(oppo_dev_t *d) {
    FILE *f = fopen("/proc/net/arp", "r");
    if (!f) return;
    char line[256];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char ip[64], hw[32], flags[32], mac[32];
        if (sscanf(line, "%63s %31s %31s %31s", ip, hw, flags, mac) == 4 &&
            strcmp(ip, d->host) == 0 && strcmp(mac, "00:00:00:00:00:00") != 0) {
            if (strcmp(d->mac, mac) != 0) {
                snprintf(d->mac, sizeof(d->mac), "%s", mac);
                wol_save(d);
                printf("[*] learned MAC %s of %s for Wake-on-LAN\n", d->mac, d->host);
            }
            break;
        }
    }
    fclose(f);
}

static int parse_mac(const char *str, uint8_t mac[6]) {
    unsigned int b[6];
    if (sscanf(str, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        if (b[i] > 0xff) return -1;
        mac[i] = (uint8_t)b[i];
    }
    return 0;
}

static void send_wol_packet(const uint8_t mac[6], struct in_addr bcast) {
    uint8_t pkt[102];
    memset(pkt, 0xff, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, mac, 6);
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(9);
    dst.sin_addr = bcast;
    sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
    close(fd);
}

static void wol_wake(oppo_dev_t *d) {
    wol_load(d);
    uint8_t mac[6];
    if (!d->mac[0] || parse_mac(d->mac, mac) != 0) return;

    struct in_addr target;
    int have_target = inet_aton(d->host, &target);

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    char buf[1024];
    struct ifconf ifc = {.ifc_len = sizeof(buf), .ifc_buf = buf};
    if (ioctl(fd, SIOCGIFCONF, &ifc) == 0) {
        int n = ifc.ifc_len / (int)sizeof(struct ifreq);
        for (int i = 0; i < n; i++) {
            struct ifreq ifr = ifc.ifc_req[i];
            if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0) continue;
            if ((ifr.ifr_flags & IFF_LOOPBACK) || !(ifr.ifr_flags & IFF_UP)) continue;
            if (ioctl(fd, SIOCGIFADDR, &ifr) != 0) continue;
            uint32_t ip = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
            if (ioctl(fd, SIOCGIFNETMASK, &ifr) != 0) continue;
            uint32_t mask = ((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr;
            if (have_target && (ip & mask) != (target.s_addr & mask)) continue;
            struct in_addr bcast = {.s_addr = (ip & mask) | ~mask};
            send_wol_packet(mac, bcast);
        }
    }
    struct in_addr global_bcast = {.s_addr = INADDR_BROADCAST};
    send_wol_packet(mac, global_bcast);
    close(fd);
}

static int dev_send_raw(oppo_dev_t *d, const char *code) {
    if (d->tcp_fd < 0) return -1;
    char frame[32];
    int len;
    if (is_bdp_port(d->port)) {
        len = snprintf(frame, sizeof(frame), "REMOTE %s", code);
    } else if (is_magnetar_port(d->port)) {
        len = snprintf(frame, sizeof(frame), "#%s\r\n", code);
    } else {
        len = snprintf(frame, sizeof(frame), "#%s\r", code);
    }
    if (len <= 0 || len >= (int)sizeof(frame)) return -1;
    snprintf(d->last_cmd, sizeof(d->last_cmd), "%s", code);
    if (plg_send_all(d->tcp_fd, frame, (size_t)len) != 0) {
        dev_reset_conn_state(d);
        dev_schedule_probe(d, plg_mono_ms(), 1);
        return -1;
    }
    d->last_tx_ms = plg_mono_ms();
    return 0;
}

static void dev_on_connected(oppo_dev_t *d, int fd, int query_power_now) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK)) {
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    d->tcp_fd = fd;
    d->conn_fd = -1;
    d->conn_deadline_ms = 0;
    d->fail_until_ms = 0;
    d->probe_backoff_ms = PROBE_RETRY_MS;
    d->next_probe_ms = 0;
    d->rx_len = 0;
    d->rx_buf[0] = '\0';
    d->last_tx_ms = plg_mono_ms();
    if (d->last_reported_avail != 1) {
        d->state_dirty = 1;
    }
    wol_learn(d);
    if (query_power_now && d->state_plugin) {
        dev_send_raw(d, "QPW");
    }
}

/* Blocking connect used only when an interactive user command needs an immediate socket */
static int dev_ensure_connected_sync(oppo_dev_t *d, int fast_fail) {
    if (d->tcp_fd >= 0) return 0;
    if (d->conn_fd >= 0) {
        close(d->conn_fd);
        d->conn_fd = -1;
        d->conn_deadline_ms = 0;
    }
    uint64_t now = plg_mono_ms();
    if (fast_fail && d->fail_until_ms > now) {
        return -1;
    }
    int timeout_ms = fast_fail ? 400 : 2000;
    int fd = plg_tcp_connect(d->host, d->port, timeout_ms);
    if (fd < 0) {
        d->fail_until_ms = plg_mono_ms() + OFFLINE_BACKOFF_MS;
        dev_schedule_probe(d, plg_mono_ms(), 0);
        return -1;
    }
    dev_on_connected(d, fd, 0);
    return 0;
}

/* Non-blocking connect used for background state probes so offline players never block keys */
static void dev_start_probe_connect(oppo_dev_t *d, uint64_t now) {
    if (d->tcp_fd >= 0 || d->conn_fd >= 0) return;
    struct in_addr addr;
    if (inet_aton(d->host, &addr) == 0) {
        dev_schedule_probe(d, now, 0);
        return;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        dev_schedule_probe(d, now, 0);
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->port);
    sin.sin_addr = addr;

    int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (rc == 0) {
        dev_on_connected(d, fd, 1);
        return;
    }
    if (errno == EINPROGRESS) {
        d->conn_fd = fd;
        d->conn_deadline_ms = now + 1500;
        return;
    }
    close(fd);
    if (d->last_reported_avail != 0) d->state_dirty = 1;
    dev_schedule_probe(d, now, 0);
}

static void dev_finish_probe_connect(oppo_dev_t *d, uint64_t now, int timed_out) {
    if (d->conn_fd < 0) return;
    int err = timed_out ? ETIMEDOUT : 0;
    if (!timed_out) {
        socklen_t len = sizeof(err);
        if (getsockopt(d->conn_fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
            err = errno;
        }
    }
    if (err == 0) {
        int fd = d->conn_fd;
        d->conn_fd = -1;
        dev_on_connected(d, fd, 1);
        return;
    }
    close(d->conn_fd);
    d->conn_fd = -1;
    d->conn_deadline_ms = 0;
    if (d->last_reported_avail != 0) {
        d->state_dirty = 1;
    }
    dev_schedule_probe(d, now, 0);
}

/* Wait briefly for the player's answer so rapid commands are paced and @ER / power is caught.
 * Returns 0 on success/timeout, -1 if socket closed, -2 if @ER received. */
static int dev_wait_answer(oppo_dev_t *d, int wait_ms) {
    if (d->tcp_fd < 0 || wait_ms <= 0) return 0;
    struct pollfd pfd = {.fd = d->tcp_fd, .events = POLLIN};
    int r = poll(&pfd, 1, wait_ms);
    if (r <= 0) return 0;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        dev_reset_conn_state(d);
        dev_schedule_probe(d, plg_mono_ms(), 1);
        return -1;
    }
    if (pfd.revents & POLLIN) {
        if (d->rx_len >= sizeof(d->rx_buf) - 1) {
            d->rx_len = 0;
        }
        ssize_t n = recv(d->tcp_fd, d->rx_buf + d->rx_len, sizeof(d->rx_buf) - 1 - d->rx_len, MSG_DONTWAIT);
        if (n <= 0) {
            dev_reset_conn_state(d);
            dev_schedule_probe(d, plg_mono_ms(), 1);
            return -1;
        }
        d->rx_len += (size_t)n;
        d->rx_buf[d->rx_len] = '\0';
        if (dev_parse_rx(d)) return -2;
    }
    return 0;
}

/* Send code to player. Returns 0 on success, -1 on network error, -2 on @ER response. */
static int dev_send_cmd(oppo_dev_t *d, const char *code, int fast_fail) {
    if (dev_ensure_connected_sync(d, fast_fail) != 0) return -1;

    /* Drain any stale buffered bytes without blocking */
    if (d->tcp_fd >= 0) {
        struct pollfd pfd = {.fd = d->tcp_fd, .events = POLLIN};
        if (poll(&pfd, 1, 0) > 0) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                dev_reset_conn_state(d);
                if (dev_ensure_connected_sync(d, fast_fail) != 0) return -1;
            } else if (pfd.revents & POLLIN) {
                ssize_t n = recv(d->tcp_fd, d->rx_buf + d->rx_len, sizeof(d->rx_buf) - 1 - d->rx_len, MSG_DONTWAIT);
                if (n <= 0) {
                    dev_reset_conn_state(d);
                    if (dev_ensure_connected_sync(d, fast_fail) != 0) return -1;
                } else {
                    d->rx_len += (size_t)n;
                    d->rx_buf[d->rx_len] = '\0';
                    dev_parse_rx(d);
                }
            }
        }
    }

    if (dev_send_raw(d, code) != 0) {
        /* One transparent reconnect if an idle socket dropped silently */
        if (dev_ensure_connected_sync(d, fast_fail) != 0) return -1;
        if (dev_send_raw(d, code) != 0) return -1;
    }

    int ans = dev_wait_answer(d, RESPONSE_WAIT_MS);
    if (ans == -2) return -2;
    if (ans < 0) return -1;

    /* OPPO UDP-203/205 in Network Standby can drop the first wake-up byte;
     * if nothing arrived within RESPONSE_WAIT_MS on PON/POW, send once more. */
    if (d->tcp_fd >= 0 && d->rx_len == 0 && (strcmp(code, "PON") == 0 || strcmp(code, "POW") == 0)) {
        usleep(150000);
        if (dev_send_raw(d, code) == 0) {
            ans = dev_wait_answer(d, RESPONSE_WAIT_MS);
            if (ans == -2) return -2;
            if (ans < 0) return -1;
        }
    }

    return 0;
}

static void dev_query_power(oppo_dev_t *d, uint64_t now) {
    if (!d->state_plugin) return;
    if (d->tcp_fd >= 0) {
        if (dev_send_raw(d, "QPW") == 0) {
            dev_wait_answer(d, 250);
        }
    } else if (d->conn_fd < 0) {
        dev_start_probe_connect(d, now);
    }
}

/* Callback for inv_step() from common/hub_devices.h */
static void on_inv_device(const char *dev, const char *cfg) {
    char plugin[64], dev_id[64], state_src[32], host[128], mac[32];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    if (strcmp(plugin, ID) != 0) return;

    plg_json_str(dev, "id", dev_id, sizeof(dev_id));
    if (!dev_id[0]) return;
    plg_json_str(dev, "stateSource", state_src, sizeof(state_src));
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) return;
    int port = (int)plg_json_num(cfg, "port", DEFAULT_PORT, 1, 65535);
    plg_json_str(cfg, "mac", mac, sizeof(mac));

    oppo_dev_t *d = dev_find_by_id(dev_id);
    if (!d) d = dev_find_by_addr(host, port);
    if (!d) d = dev_alloc(dev_id, host, port);
    if (!d) return;

    int changed = !d->from_inv || strcmp(d->host, host) != 0 || d->port != port;
    snprintf(d->device_id, sizeof(d->device_id), "%s", dev_id);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    if (mac[0]) {
        snprintf(d->mac, sizeof(d->mac), "%s", mac);
        wol_save(d);
    }
    int sp = strcmp(state_src, "plugin") == 0 ? 1 : 0;
    if (d->state_plugin != sp) {
        d->state_plugin = sp;
        changed = 1;
    }
    d->from_inv = 1;
    d->seen_inv = 1;

    if (changed) {
        dev_reset_conn_state(d);
        if (d->state_plugin) {
            d->last_reported_avail = -1;
            d->state_dirty = 1;
            dev_start_probe_connect(d, plg_mono_ms());
        }
    }
}

static void inv_begin(void) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].in_use) s_devs[i].seen_inv = 0;
    }
    inv_start(&s_inv);
}

static void inv_finish(void) {
    s_inv_loaded = 1;
    int removed = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].in_use && s_devs[i].from_inv && !s_devs[i].seen_inv) {
            if (s_devs[i].state_plugin) removed = 1;
            dev_reset_conn_state(&s_devs[i]);
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
            s_devs[i].tcp_fd = -1;
            s_devs[i].conn_fd = -1;
        }
    }
    if (removed) {
        for (int i = 0; i < MAX_DEVS; i++) {
            if (s_devs[i].in_use && s_devs[i].state_plugin) {
                s_devs[i].state_dirty = 1;
                break;
            }
        }
    }
}

static void send_state_report(int ipc_fd) {
    int count = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->in_use || !d->state_plugin) continue;
        int avail = d->tcp_fd >= 0 ? 1 : 0;
        const char *pwr = avail ? (d->power == 1 ? "on" : d->power == 0 ? "off" : "unknown") : "unknown";
        hub_state_t st = {
            .id = d->device_id,
            .available = avail,
            .power = pwr,
            .volume = -1,
            .muted = -1,
        };
        hub_state_add(&st);
        d->last_reported_avail = avail;
        d->last_reported_power = avail ? d->power : -1;
        d->state_dirty = 0;
        count++;
    }
    if (count > 0) {
        hub_state_send(ipc_fd, ID);
    } else {
        for (int i = 0; i < MAX_DEVS; i++) {
            s_devs[i].state_dirty = 0;
        }
    }
}

static void on_command(int ipc_fd, const char *buf) {
    char req_id[128], cmd[64], action[32], device_id[64], host[128], mac[32], code[8];
    plg_json_str(buf, "id", req_id, sizeof(req_id));
    plg_json_str(buf, "command", cmd, sizeof(cmd));
    plg_json_str(buf, "action", action, sizeof(action));
    plg_json_str(buf, "device_id", device_id, sizeof(device_id));
    plg_json_str(buf, "host", host, sizeof(host));
    int port = (int)plg_json_int(buf, "port", DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = DEFAULT_PORT;
    plg_json_str(buf, "mac", mac, sizeof(mac));

    int repeatable = 0;
    if (!lookup_code(cmd, code, sizeof(code), &repeatable)) {
        plg_reply_err(ipc_fd, req_id, "unknown command");
        return;
    }

    if (strcmp(action, "release") == 0) {
        plg_reply_ok(ipc_fd, req_id);
        return;
    }
    if (strcmp(action, "repeat") == 0 && !repeatable) {
        plg_reply_ok(ipc_fd, req_id);
        return;
    }

    oppo_dev_t *d = dev_find_by_id(device_id);
    if (!d && host[0]) d = dev_find_by_addr(host, port);
    if (!d) {
        if (!host[0]) {
            plg_reply_err(ipc_fd, req_id, "missing host in config");
            return;
        }
        d = dev_alloc(device_id, host, port);
        if (!d) {
            plg_reply_err(ipc_fd, req_id, "too many players");
            return;
        }
    } else if (host[0] && (strcmp(d->host, host) != 0 || d->port != port)) {
        snprintf(d->host, sizeof(d->host), "%s", host);
        d->port = port;
        dev_reset_conn_state(d);
    }

    if (mac[0] && strcmp(d->mac, mac) != 0) {
        snprintf(d->mac, sizeof(d->mac), "%s", mac);
        wol_save(d);
    }

    if (strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0) {
        d->wol_pending = 0;
    }

    int is_repeat = strcmp(action, "repeat") == 0;
    int rc = dev_send_cmd(d, code, is_repeat);
    if (rc == 0) {
        d->wol_pending = 0;
        if (d->state_plugin && is_power_cmd(code) && strcmp(code, "QPW") != 0) {
            d->event_ask_ms = plg_mono_ms() + POWER_SETTLE_MS;
        }
        if (d->state_dirty) send_state_report(ipc_fd);
        plg_reply_ok(ipc_fd, req_id);
        return;
    }

    if (rc == -2) {
        d->wol_pending = 0;
        if (d->state_dirty) send_state_report(ipc_fd);
        plg_reply_err(ipc_fd, req_id, "command rejected by player (@ER)");
        return;
    }

    if (strcmp(code, "PON") == 0 && !is_repeat) {
        uint64_t now = plg_mono_ms();
        wol_wake(d);
        d->wol_pending = 1;
        d->wol_until_ms = now + WOL_RETRY_WINDOW_MS;
        d->wol_next_ms = now + WOL_RETRY_INTERVAL_MS;
        d->fail_until_ms = 0;
        if (d->state_dirty) send_state_report(ipc_fd);
        plg_reply_ok(ipc_fd, req_id);
        return;
    }

    if (d->state_dirty) send_state_report(ipc_fd);
    plg_reply_err(ipc_fd, req_id, "failed to reach player");
}

static void on_event(const char *buf) {
    char event[64];
    plg_json_str(buf, "event", event, sizeof(event));
    if (strcmp(event, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices") && s_inv.fd < 0) {
            inv_begin();
        }
    } else if (strcmp(event, "command_sent") == 0) {
        char dev_id[64], pwr[32];
        plg_json_str(buf, "device", dev_id, sizeof(dev_id));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        if (dev_id[0] && pwr[0]) {
            oppo_dev_t *d = dev_find_by_id(dev_id);
            if (d && d->state_plugin) {
                uint64_t now = plg_mono_ms();
                /* Burst poll + forced report 2-3s after external power command (docs/PLUGINS.md Rule 6) */
                d->event_ask_ms = now + EVENT_ASK_MS;
                d->event_ask2_ms = now + EVENT_REPORT_MS;
                d->event_report_ms = now + EVENT_REPORT_MS;
            }
        }
    }
}

static void wol_retry_step(oppo_dev_t *d, uint64_t now) {
    if (!d->wol_pending) return;
    if (now >= d->wol_until_ms) {
        d->wol_pending = 0;
        return;
    }
    if (now < d->wol_next_ms) return;
    d->wol_next_ms = now + WOL_RETRY_INTERVAL_MS;

    int rc = dev_send_cmd(d, "PON", 1);
    if (rc == 0 || rc == -2) {
        d->wol_pending = 0;
        if (rc == 0 && d->state_plugin) {
            d->event_ask_ms = plg_mono_ms() + POWER_SETTLE_MS;
        }
    } else {
        wol_wake(d);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < MAX_DEVS; i++) {
        s_devs[i].tcp_fd = -1;
        s_devs[i].conn_fd = -1;
    }

    int ipc_fd = plg_open_ipc(argv[1]);
    if (ipc_fd < 0) {
        perror("plg_open_ipc");
        return 1;
    }

    inv_begin();

    char buf[4096];
    while (s_running) {
        uint64_t now = plg_mono_ms();

        if (!s_inv_loaded && s_inv.fd < 0 && now >= s_inv.next) {
            inv_begin();
        } else if (s_inv.fd < 0 && s_inv.next > 0 && now >= s_inv.next) {
            inv_begin();
        }

        int wait_ms = 1000;
        if (s_inv.fd >= 0 && s_inv.deadline > now) {
            int rem = (int)(s_inv.deadline - now);
            if (rem < wait_ms) wait_ms = rem;
        } else if (s_inv.fd < 0 && s_inv.next > now) {
            int rem = (int)(s_inv.next - now);
            if (rem < wait_ms) wait_ms = rem;
        }

        struct pollfd pfds[2 + MAX_DEVS * 2];
        int pfd_dev[2 + MAX_DEVS * 2];
        int pfd_kind[2 + MAX_DEVS * 2]; /* 0=ipc, 1=inv, 2=tcp_rx, 3=conn_tx */
        int nfds = 0;

        pfds[nfds].fd = ipc_fd;
        pfds[nfds].events = POLLIN;
        pfd_dev[nfds] = -1;
        pfd_kind[nfds] = 0;
        nfds++;

        int inv_idx = -1;
        if (s_inv.fd >= 0) {
            inv_idx = nfds;
            pfds[nfds].fd = s_inv.fd;
            pfds[nfds].events = s_inv.sent ? POLLIN : POLLOUT;
            pfd_dev[nfds] = -1;
            pfd_kind[nfds] = 1;
            nfds++;
        }

        for (int i = 0; i < MAX_DEVS; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (!d->in_use) continue;

            if (d->tcp_fd >= 0) {
                pfds[nfds].fd = d->tcp_fd;
                pfds[nfds].events = POLLIN;
                pfd_dev[nfds] = i;
                pfd_kind[nfds] = 2;
                nfds++;

                uint64_t next_ka = d->last_tx_ms + KEEPALIVE_INTERVAL_MS;
                int rem = next_ka > now ? (int)(next_ka - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            } else if (d->conn_fd >= 0) {
                pfds[nfds].fd = d->conn_fd;
                pfds[nfds].events = POLLOUT;
                pfd_dev[nfds] = i;
                pfd_kind[nfds] = 3;
                nfds++;

                int rem = d->conn_deadline_ms > now ? (int)(d->conn_deadline_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            } else if (d->state_plugin && d->next_probe_ms > 0) {
                int rem = d->next_probe_ms > now ? (int)(d->next_probe_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }

            if (d->event_ask_ms > 0) {
                int rem = d->event_ask_ms > now ? (int)(d->event_ask_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
            if (d->event_ask2_ms > 0) {
                int rem = d->event_ask2_ms > now ? (int)(d->event_ask2_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
            if (d->event_report_ms > 0) {
                int rem = d->event_report_ms > now ? (int)(d->event_report_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
            if (d->wol_pending) {
                int rem = d->wol_next_ms > now ? (int)(d->wol_next_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
        }

        if (wait_ms < 5) wait_ms = 5;
        int nready = poll(pfds, (nfds_t)nfds, wait_ms);
        if (nready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        now = plg_mono_ms();

        /* 1. Inventory HTTP progress */
        if (s_inv.fd >= 0) {
            short rev = inv_idx >= 0 ? pfds[inv_idx].revents : 0;
            if (inv_step(&s_inv, rev, on_inv_device)) {
                inv_finish();
            }
        }

        /* 2. TCP socket reads & non-blocking connect completions */
        for (int k = 1; k < nfds; k++) {
            int idx = pfd_dev[k];
            if (idx < 0 || !s_devs[idx].in_use) continue;
            oppo_dev_t *d = &s_devs[idx];
            short rev = pfds[k].revents;

            if (pfd_kind[k] == 2 && d->tcp_fd >= 0) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    dev_reset_conn_state(d);
                    dev_schedule_probe(d, now, 1);
                } else if (rev & POLLIN) {
                    if (d->rx_len >= sizeof(d->rx_buf) - 1) d->rx_len = 0;
                    ssize_t n = recv(d->tcp_fd, d->rx_buf + d->rx_len, sizeof(d->rx_buf) - 1 - d->rx_len, MSG_DONTWAIT);
                    if (n <= 0) {
                        dev_reset_conn_state(d);
                        dev_schedule_probe(d, now, 1);
                    } else {
                        d->rx_len += (size_t)n;
                        d->rx_buf[d->rx_len] = '\0';
                        dev_parse_rx(d);
                    }
                }
            } else if (pfd_kind[k] == 3 && d->conn_fd >= 0) {
                if (rev) {
                    dev_finish_probe_connect(d, now, 0);
                } else if (now >= d->conn_deadline_ms) {
                    dev_finish_probe_connect(d, now, 1);
                }
            }
        }

        /* 3. Periodic timers per device */
        for (int i = 0; i < MAX_DEVS; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (!d->in_use) continue;

            if (d->tcp_fd >= 0 && now - d->last_tx_ms >= KEEPALIVE_INTERVAL_MS) {
                dev_send_raw(d, "QPW");
            }
            if (d->tcp_fd < 0 && d->conn_fd < 0 && d->state_plugin &&
                d->next_probe_ms > 0 && now >= d->next_probe_ms) {
                dev_start_probe_connect(d, now);
            }
            if (d->event_ask_ms > 0 && now >= d->event_ask_ms) {
                d->event_ask_ms = 0;
                dev_query_power(d, now);
            }
            if (d->event_ask2_ms > 0 && now >= d->event_ask2_ms) {
                d->event_ask2_ms = 0;
                dev_query_power(d, now);
            }
            if (d->event_report_ms > 0 && now >= d->event_report_ms) {
                d->event_report_ms = 0;
                d->state_dirty = 1;
            }
            wol_retry_step(d, now);
        }

        /* 4. Incoming IPC messages from the Hub */
        if (pfds[0].revents & POLLIN) {
            ssize_t n = recv(ipc_fd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                if (plg_json_has(buf, "event", "")) {
                    on_event(buf);
                } else {
                    on_command(ipc_fd, buf);
                }
            }
        }

        /* 5. Flush state reports if any device changed or forced report expired */
        int any_dirty = 0;
        for (int i = 0; i < MAX_DEVS; i++) {
            if (s_devs[i].in_use && s_devs[i].state_plugin && s_devs[i].state_dirty) {
                any_dirty = 1;
                break;
            }
        }
        if (any_dirty) {
            send_state_report(ipc_fd);
        }
    }

    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].in_use) dev_reset_conn_state(&s_devs[i]);
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(ipc_fd);
    return 0;
}
