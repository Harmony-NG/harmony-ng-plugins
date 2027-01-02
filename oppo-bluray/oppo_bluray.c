/* OPPO / Magnetar Blu-ray IP Control plugin for Harmony-NG.
 * Supports OPPO UDP-203/205 (TCP 23, "#CODE\r"), BDP-9X/10X (TCP 48360, "REMOTE CODE"),
 * BDP-83 (TCP 19999, "REMOTE CODE"), and Magnetar UDP800/UDP900 (TCP 8102, "#CODE\r\n" + WoL).
 * Also reports live two-way power state ("on" / "off") to the Hub when stateSource == "plugin". */
#include "plugin.h"
#include "events.h"
#include "wol.h"
#include "hub_devices.h"

#define ID "oppo-bluray"
#define DEFAULT_PORT 23
#define MAX_DEVS 8
#define CMD_MAX_LEN 32
#define CONNECT_TIMEOUT_MS 2000
#define RECV_TIMEOUT_MS 500
#define FAIL_BACKOFF_MS 1000
#define HEARTBEAT_MS 25000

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

typedef struct {
    const char *name;
    const char *code;
    int repeatable;
} cmd_map_t;

static const cmd_map_t CMD_MAP[] = {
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
    int used;
    int from_inv;
    int seen_inv;
    int state_plugin;
    char device_id[64];
    char host[64];
    int port;
    char mac[18];
    int tcp_fd;
    int conn_fd;
    uint64_t conn_deadline_ms;
    int power; /* -1 unknown, 0 off, 1 on */
    int last_rep_avail;
    int last_rep_power;
    int qpw_missed;
    char last_cmd[8];
    char rx_buf[512];
    size_t rx_len;
    uint64_t last_io_ms;
    uint64_t fail_until_ms;
    uint64_t next_probe_ms;
    int probe_backoff_ms;
    int wol_pending;
    uint64_t wol_until_ms;
    uint64_t wol_next_ms;
    uint64_t event_ask1_ms;
    uint64_t event_ask2_ms;
    uint64_t force_report_ms;
} oppo_dev_t;

static oppo_dev_t s_devs[MAX_DEVS];
static inv_t s_inv = {.fd = -1};
static int s_state_dirty = 0;
static uint64_t s_last_report_ms = 0;

static void mark_dirty(void) {
    s_state_dirty = 1;
}

static int is_bdp_port(int port) {
    return port == 48360 || port == 19999;
}

static int is_magnetar_port(int port) {
    return port == 8102;
}

static int is_power_code(const char *code) {
    return strcmp(code, "QPW") == 0 ||
           strcmp(code, "PON") == 0 ||
           strcmp(code, "POF") == 0 ||
           strcmp(code, "POW") == 0;
}

static const char *lookup_cmd(const char *name, int *repeatable) {
    for (size_t i = 0; i < sizeof(CMD_MAP) / sizeof(CMD_MAP[0]); i++) {
        if (strcasecmp(name, CMD_MAP[i].name) == 0) {
            if (repeatable) *repeatable = CMD_MAP[i].repeatable;
            return CMD_MAP[i].code;
        }
    }
    if (strlen(name) == 3 &&
        name[0] >= 'A' && name[0] <= 'Z' &&
        name[1] >= 'A' && name[1] <= 'Z' &&
        name[2] >= 'A' && name[2] <= 'Z') {
        if (repeatable) *repeatable = 0;
        return name;
    }
    return NULL;
}

static size_t format_wire_cmd(int port, const char *code, char *out, size_t out_sz) {
    int n;
    if (is_bdp_port(port)) {
        n = snprintf(out, out_sz, "REMOTE %s", code);
    } else if (is_magnetar_port(port)) {
        n = snprintf(out, out_sz, "#%s\r\n", code);
    } else {
        n = snprintf(out, out_sz, "#%s\r", code);
    }
    if (n < 0 || (size_t)n >= out_sz) return 0;
    return (size_t)n;
}

static void dev_close_conn(oppo_dev_t *d) {
    if (d->conn_fd >= 0) {
        close(d->conn_fd);
        d->conn_fd = -1;
    }
    d->conn_deadline_ms = 0;
}

static void dev_disconnect(oppo_dev_t *d) {
    dev_close_conn(d);
    if (d->tcp_fd >= 0) {
        close(d->tcp_fd);
        d->tcp_fd = -1;
    }
    d->rx_len = 0;
    d->qpw_missed = 0;
    d->last_cmd[0] = '\0';
    if (d->state_plugin) {
        if (d->probe_backoff_ms <= 0) d->probe_backoff_ms = PROBE_RETRY_MS;
        d->next_probe_ms = plg_mono_ms() + (uint64_t)d->probe_backoff_ms;
        mark_dirty();
    }
}

static oppo_dev_t *dev_find_by_id(const char *device_id) {
    if (!device_id || !device_id[0]) return NULL;
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].used && strcmp(s_devs[i].device_id, device_id) == 0) return &s_devs[i];
    }
    return NULL;
}

static oppo_dev_t *dev_find_by_addr(const char *host, int port) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].used && strcmp(s_devs[i].host, host) == 0 && s_devs[i].port == port) return &s_devs[i];
    }
    return NULL;
}

static oppo_dev_t *dev_alloc(void) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (!s_devs[i].used) {
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
            s_devs[i].used = 1;
            s_devs[i].tcp_fd = -1;
            s_devs[i].conn_fd = -1;
            s_devs[i].power = -1;
            s_devs[i].last_rep_avail = -1;
            s_devs[i].last_rep_power = -2;
            s_devs[i].probe_backoff_ms = PROBE_RETRY_MS;
            return &s_devs[i];
        }
    }
    return NULL;
}

static oppo_dev_t *dev_get_for_cmd(const char *device_id, const char *host, int port, const char *mac) {
    oppo_dev_t *d = dev_find_by_id(device_id);
    if (!d) d = dev_find_by_addr(host, port);
    if (!d) {
        d = dev_alloc();
        if (!d) return NULL;
        if (device_id && device_id[0]) snprintf(d->device_id, sizeof(d->device_id), "%s", device_id);
        snprintf(d->host, sizeof(d->host), "%s", host);
        d->port = port;
    } else if (!d->from_inv) {
        if (strcmp(d->host, host) != 0 || d->port != port) {
            dev_disconnect(d);
            snprintf(d->host, sizeof(d->host), "%s", host);
            d->port = port;
            d->fail_until_ms = 0;
        }
        if (device_id && device_id[0] && !d->device_id[0]) {
            snprintf(d->device_id, sizeof(d->device_id), "%s", device_id);
        }
    }
    if (mac && mac[0] && !d->mac[0]) {
        snprintf(d->mac, sizeof(d->mac), "%s", mac);
    }
    return d;
}

static void dev_set_power(oppo_dev_t *d, int pwr) {
    if (d->power != pwr) {
        d->power = pwr;
        if (d->state_plugin) mark_dirty();
    }
}

/* Parse an answer line from OPPO/Magnetar.
 * Bare "@OK ON" / "@OK OFF" is also returned by PureAudio (PUR) and Dimmer (DIM) in
 * non-verbose mode, so only accept bare "@OK ON"/"@OK OFF" when the last code sent was
 * QPW, PON, POF, or POW. Explicit "@QPW OK ON"/"@QPW OK OFF" is always accepted.
 * Returns 1 if an @ER error line was seen, 0 otherwise. */
static int dev_parse_line(oppo_dev_t *d, const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (!*line) return 0;
    if (strncmp(line, "@ER", 3) == 0) return 1;
    if (strncmp(line, "@QPW OK ON", 10) == 0 ||
        strncmp(line, "@OK QPW ON", 10) == 0 ||
        strncmp(line, "@PON OK", 7) == 0) {
        dev_set_power(d, 1);
    } else if (strncmp(line, "@QPW OK OFF", 11) == 0 ||
               strncmp(line, "@OK QPW OFF", 11) == 0 ||
               strncmp(line, "@POF OK", 7) == 0) {
        dev_set_power(d, 0);
    } else if (is_power_code(d->last_cmd)) {
        if (strncmp(line, "@OK ON", 6) == 0) dev_set_power(d, 1);
        else if (strncmp(line, "@OK OFF", 7) == 0) dev_set_power(d, 0);
    }
    return 0;
}

static int dev_consume_rx(oppo_dev_t *d) {
    int saw_err = 0;
    size_t start = 0;
    for (size_t i = 0; i < d->rx_len; i++) {
        if (d->rx_buf[i] == '\r' || d->rx_buf[i] == '\n') {
            d->rx_buf[i] = '\0';
            if (i > start) {
                if (dev_parse_line(d, d->rx_buf + start)) saw_err = 1;
            }
            start = i + 1;
        }
    }
    if (start > 0) {
        d->rx_len -= start;
        memmove(d->rx_buf, d->rx_buf + start, d->rx_len);
    }
    if (d->rx_len >= sizeof(d->rx_buf) - 1) {
        d->rx_buf[d->rx_len] = '\0';
        if (dev_parse_line(d, d->rx_buf)) saw_err = 1;
        d->rx_len = 0;
    }
    return saw_err;
}

static void dev_drain_rx(oppo_dev_t *d) {
    if (d->tcp_fd < 0) return;
    for (;;) {
        char tmp[256];
        ssize_t n = recv(d->tcp_fd, tmp, sizeof(tmp), MSG_DONTWAIT);
        if (n > 0) {
            d->qpw_missed = 0;
            size_t copy = (size_t)n;
            if (d->rx_len + copy >= sizeof(d->rx_buf)) {
                dev_consume_rx(d);
                if (copy >= sizeof(d->rx_buf)) copy = sizeof(d->rx_buf) - 1;
            }
            memcpy(d->rx_buf + d->rx_len, tmp, copy);
            d->rx_len += copy;
            dev_consume_rx(d);
            continue;
        }
        if (n == 0) {
            dev_disconnect(d);
            return;
        }
        if (errno == EINTR) continue;
        break;
    }
}

static int dev_wait_answer(oppo_dev_t *d, int timeout_ms) {
    if (d->tcp_fd < 0) return -1;
    uint64_t end_ms = plg_mono_ms() + (uint64_t)timeout_ms;
    int saw_err = 0, got_any = 0;
    while (plg_mono_ms() < end_ms) {
        int rem = (int)(end_ms - plg_mono_ms());
        if (rem <= 0) break;
        struct pollfd pfd = {.fd = d->tcp_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            dev_disconnect(d);
            return -1;
        }
        if (pr == 0) break;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            dev_disconnect(d);
            return -1;
        }
        if (pfd.revents & POLLIN) {
            char tmp[256];
            ssize_t n = recv(d->tcp_fd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                dev_disconnect(d);
                return -1;
            }
            got_any = 1;
            d->qpw_missed = 0;
            size_t copy = (size_t)n;
            if (d->rx_len + copy >= sizeof(d->rx_buf)) {
                if (dev_consume_rx(d)) saw_err = 1;
                if (copy >= sizeof(d->rx_buf)) copy = sizeof(d->rx_buf) - 1;
            }
            memcpy(d->rx_buf + d->rx_len, tmp, copy);
            d->rx_len += copy;
            if (dev_consume_rx(d)) saw_err = 1;
            if (d->rx_len == 0) break;
        }
    }
    return saw_err ? -2 : (got_any ? 1 : 0);
}

static void dev_on_connected(oppo_dev_t *d, int fd, int learn_mac) {
    dev_close_conn(d);
    if (d->tcp_fd >= 0) close(d->tcp_fd);
    d->tcp_fd = fd;
    d->rx_len = 0;
    d->qpw_missed = 0;
    d->last_cmd[0] = '\0';
    d->last_io_ms = plg_mono_ms();
    d->fail_until_ms = 0;
    d->probe_backoff_ms = PROBE_RETRY_MS;
    d->next_probe_ms = 0;
    if (learn_mac) wol_learn(ID, d->host);
    if (d->state_plugin) mark_dirty();
}

static int dev_ensure_tcp(oppo_dev_t *d) {
    if (d->tcp_fd >= 0) return 0;
    dev_close_conn(d);
    uint64_t now = plg_mono_ms();
    if (now < d->fail_until_ms) return -1;
    int fd = plg_tcp_connect(d->host, d->port, CONNECT_TIMEOUT_MS);
    if (fd < 0) {
        d->fail_until_ms = plg_mono_ms() + FAIL_BACKOFF_MS;
        return -1;
    }
    dev_on_connected(d, fd, 1);
    return 0;
}

/* Send a command code over the open TCP session and wait for its answer.
 * Returns 0 on success, -2 if player answered @ER, -1 on transport error. */
static int dev_send_code(oppo_dev_t *d, const char *code) {
    char wire[CMD_MAX_LEN];
    size_t len = format_wire_cmd(d->port, code, wire, sizeof(wire));
    if (len == 0) return -1;

    if (dev_ensure_tcp(d) != 0) return -1;
    dev_drain_rx(d);
    if (d->tcp_fd < 0 && dev_ensure_tcp(d) != 0) return -1;

    snprintf(d->last_cmd, sizeof(d->last_cmd), "%s", code);
    if (plg_send_all(d->tcp_fd, wire, len) != 0) {
        dev_disconnect(d);
        if (dev_ensure_tcp(d) != 0) return -1;
        snprintf(d->last_cmd, sizeof(d->last_cmd), "%s", code);
        if (plg_send_all(d->tcp_fd, wire, len) != 0) {
            dev_disconnect(d);
            d->fail_until_ms = plg_mono_ms() + FAIL_BACKOFF_MS;
            return -1;
        }
    }
    d->last_io_ms = plg_mono_ms();
    int wr = dev_wait_answer(d, RECV_TIMEOUT_MS);
    if (wr < 0) return wr;
    d->last_io_ms = plg_mono_ms();
    return wr;
}

static void dev_query_power(oppo_dev_t *d) {
    if (d->tcp_fd < 0) return;
    int rc = dev_send_code(d, "QPW");
    if (rc < 0) return;
    d->last_io_ms = plg_mono_ms();
    if (rc == 1) {
        d->qpw_missed = 0;
    } else if (++d->qpw_missed >= 2) {
        dev_disconnect(d);
    }
}

/* Start a non-blocking TCP connect for background state probing. */
static void dev_start_probe(oppo_dev_t *d) {
    if (d->tcp_fd >= 0 || d->conn_fd >= 0) return;
    uint64_t now = plg_mono_ms();
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->port);
    if (plg_parse_ipv4(d->host, &sin.sin_addr) != 0) {
        char ip[16];
        if (plg_lookup(d->host, ip, 300) != 0 || plg_parse_ipv4(ip, &sin.sin_addr) != 0) {
            d->next_probe_ms = now + (uint64_t)d->probe_backoff_ms;
            if (d->probe_backoff_ms < PROBE_RETRY_MAX_MS) {
                d->probe_backoff_ms *= 2;
                if (d->probe_backoff_ms > PROBE_RETRY_MAX_MS) d->probe_backoff_ms = PROBE_RETRY_MAX_MS;
            }
            return;
        }
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r == 0) {
        fcntl(fd, F_SETFL, flags);
        struct timeval tv = {.tv_sec = RECV_TIMEOUT_MS / 1000, .tv_usec = (RECV_TIMEOUT_MS % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        dev_on_connected(d, fd, 1);
        dev_query_power(d);
        return;
    }
    if (errno != EINPROGRESS) {
        close(fd);
        d->next_probe_ms = now + (uint64_t)d->probe_backoff_ms;
        if (d->probe_backoff_ms < PROBE_RETRY_MAX_MS) {
            d->probe_backoff_ms *= 2;
            if (d->probe_backoff_ms > PROBE_RETRY_MAX_MS) d->probe_backoff_ms = PROBE_RETRY_MAX_MS;
        }
        return;
    }
    d->conn_fd = fd;
    d->conn_deadline_ms = now + CONNECT_TIMEOUT_MS;
}

static void dev_finish_probe(oppo_dev_t *d, short revents) {
    if (d->conn_fd < 0) return;
    uint64_t now = plg_mono_ms();
    int err = 0;
    socklen_t len = sizeof(err);
    if (revents && getsockopt(d->conn_fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
        int fd = d->conn_fd;
        d->conn_fd = -1;
        d->conn_deadline_ms = 0;
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        struct timeval tv = {.tv_sec = RECV_TIMEOUT_MS / 1000, .tv_usec = (RECV_TIMEOUT_MS % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        dev_on_connected(d, fd, 1);
        dev_query_power(d);
        return;
    }
    if (revents || now >= d->conn_deadline_ms) {
        dev_close_conn(d);
        d->next_probe_ms = now + (uint64_t)d->probe_backoff_ms;
        if (d->probe_backoff_ms < PROBE_RETRY_MAX_MS) {
            d->probe_backoff_ms *= 2;
            if (d->probe_backoff_ms > PROBE_RETRY_MAX_MS) d->probe_backoff_ms = PROBE_RETRY_MAX_MS;
        }
    }
}

static void on_inv_device(const char *dev, const char *cfg) {
    char plugin[48], id[64], host[64], mac[18], ss[24];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    if (strcmp(plugin, ID) != 0) return;
    plg_json_str(dev, "id", id, sizeof(id));
    if (!id[0]) return;
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host));
    if (!host[0]) return;
    int port = (int)plg_json_num(cfg, "port", DEFAULT_PORT, 1, 65535);
    plg_json_str(cfg, "mac", mac, sizeof(mac));
    plg_json_str(dev, "stateSource", ss, sizeof(ss));
    int sp = strcmp(ss, "plugin") == 0;

    oppo_dev_t *d = dev_find_by_id(id);
    if (!d) d = dev_find_by_addr(host, port);
    if (!d) {
        d = dev_alloc();
        if (!d) return;
    }
    int changed = !d->from_inv || strcmp(d->host, host) != 0 || d->port != port;
    snprintf(d->device_id, sizeof(d->device_id), "%s", id);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    if (mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
    if (d->state_plugin != sp) {
        d->state_plugin = sp;
        mark_dirty();
    }
    d->from_inv = 1;
    d->seen_inv = 1;
    if (changed) {
        dev_disconnect(d);
        d->fail_until_ms = 0;
        d->probe_backoff_ms = PROBE_RETRY_MS;
        d->next_probe_ms = 0;
        if (d->state_plugin) mark_dirty();
    }
}

static void inv_begin(void) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].used) s_devs[i].seen_inv = 0;
    }
    inv_start(&s_inv);
}

static void inv_finish(void) {
    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].used && s_devs[i].from_inv && !s_devs[i].seen_inv) {
            int was_sp = s_devs[i].state_plugin;
            dev_disconnect(&s_devs[i]);
            s_devs[i].used = 0;
            if (was_sp) mark_dirty();
        }
    }
}

static void send_state_report(int ipc_fd, int force) {
    int count = 0;
    int changed = 0;
    for (int i = 0; i < MAX_DEVS; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->used || !d->state_plugin || !d->device_id[0]) continue;
        int avail = d->tcp_fd >= 0 ? 1 : 0;
        int pwr = avail ? d->power : -1;
        if (avail != d->last_rep_avail || pwr != d->last_rep_power) {
            changed = 1;
            d->last_rep_avail = avail;
            d->last_rep_power = pwr;
        }
        hub_state_t st = {
            .id = d->device_id,
            .available = avail,
            .power = pwr == 1 ? "on" : pwr == 0 ? "off" : "unknown",
            .volume = -1,
            .muted = -1,
        };
        hub_state_add(&st);
        count++;
    }
    s_state_dirty = 0;
    if (count == 0) return;
    if (!force && !changed) return;
    hub_state_send(ipc_fd, ID);
    s_last_report_ms = plg_mono_ms();
}

static void wol_retry_step(void) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < MAX_DEVS; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->used || !d->wol_pending) continue;
        if (now >= d->wol_until_ms) {
            d->wol_pending = 0;
            continue;
        }
        if (now < d->wol_next_ms) continue;
        d->wol_next_ms = now + 1000;
        int rc = dev_send_code(d, "PON");
        if (rc >= 0) {
            d->wol_pending = 0;
            d->event_ask1_ms = plg_mono_ms() + 1200;
            printf("[*] %s (%s:%d) woke up and accepted PON\n", ID, d->host, d->port);
        } else if (rc == -2) {
            d->wol_pending = 0;
        }
    }
}

static void on_event(const char *buf) {
    char ev[48];
    plg_json_str(buf, "event", ev, sizeof(ev));
    if (strcmp(ev, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices") && s_inv.fd < 0) {
            inv_begin();
        }
    } else if (strcmp(ev, "command_sent") == 0) {
        char dev_id[64], pwr[16], cmd[48];
        plg_json_str(buf, "device", dev_id, sizeof(dev_id));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        plg_json_str(buf, "command", cmd, sizeof(cmd));
        oppo_dev_t *d = dev_find_by_id(dev_id);
        if (!d || !d->state_plugin) return;
        if (pwr[0] || strncasecmp(cmd, "Power", 5) == 0) {
            uint64_t now = plg_mono_ms();
            if (!d->event_ask1_ms || now + EVENT_ASK_MS > d->event_ask1_ms) {
                d->event_ask1_ms = now + EVENT_ASK_MS;
            }
            d->event_ask2_ms = now + EVENT_REPORT_MS;
            d->force_report_ms = now + EVENT_REPORT_MS;
            if (d->tcp_fd < 0 && d->conn_fd < 0) {
                d->next_probe_ms = now + EVENT_ASK_MS;
            }
        }
    }
}

static void on_command(int ipc_fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale) {
        plg_reply(ipc_fd, &m, 1, NULL);
        return;
    }

    int repeatable = 0;
    const char *code = lookup_cmd(m.command, &repeatable);
    if (!code) {
        plg_reply(ipc_fd, &m, 0, "unknown command");
        return;
    }

    if (m.is_release || (m.is_repeat && !repeatable)) {
        plg_reply(ipc_fd, &m, 1, NULL);
        return;
    }

    if (!m.host[0]) {
        plg_reply(ipc_fd, &m, 0, "host not configured");
        return;
    }

    int port = (int)plg_json_num(buf, "port", DEFAULT_PORT, 1, 65535);
    char mac[18];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    oppo_dev_t *d = dev_get_for_cmd(m.device_id, m.host, port, mac);
    if (!d) {
        plg_reply(ipc_fd, &m, 0, "too many devices");
        return;
    }

    if (strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0) {
        d->wol_pending = 0;
    }

    int rc = dev_send_code(d, code);
    if (rc >= 0) {
        d->wol_pending = 0;
        if (d->state_plugin && is_power_code(code) && strcmp(code, "QPW") != 0) {
            d->event_ask1_ms = plg_mono_ms() + 1200;
        }
        plg_reply(ipc_fd, &m, 1, NULL);
        return;
    }

    if (rc == -2) {
        d->wol_pending = 0;
        plg_reply(ipc_fd, &m, 0, "command rejected");
        return;
    }

    if (strcmp(code, "PON") == 0) {
        if (wol_wake(plg_data_dir(ID), d->host, d->mac[0] ? d->mac : NULL, NULL, 9) == 0) {
            d->wol_pending = 1;
            d->wol_until_ms = plg_mono_ms() + 60000;
            d->wol_next_ms = plg_mono_ms() + 1000;
            plg_reply(ipc_fd, &m, 1, NULL);
            return;
        }
    }

    plg_reply(ipc_fd, &m, 0, "player unreachable");
}

int main(int argc, char **argv) {
    char sock_path[128];
    int ipc_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (ipc_fd < 0) return 1;

    inv_begin();

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait_ms = 500;

        if (s_inv.fd < 0 && now >= s_inv.next) {
            inv_begin();
        }

        for (int i = 0; i < MAX_DEVS; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (!d->used) continue;

            if (d->wol_pending) {
                int rem = d->wol_next_ms > now ? (int)(d->wol_next_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
            if (d->event_ask1_ms) {
                if (now >= d->event_ask1_ms) {
                    d->event_ask1_ms = 0;
                    dev_query_power(d);
                } else {
                    int rem = (int)(d->event_ask1_ms - now);
                    if (rem < wait_ms) wait_ms = rem;
                }
            }
            if (d->event_ask2_ms) {
                if (now >= d->event_ask2_ms) {
                    d->event_ask2_ms = 0;
                    dev_query_power(d);
                } else {
                    int rem = (int)(d->event_ask2_ms - now);
                    if (rem < wait_ms) wait_ms = rem;
                }
            }
            if (d->force_report_ms) {
                if (now >= d->force_report_ms) {
                    d->force_report_ms = 0;
                    send_state_report(ipc_fd, 1);
                } else {
                    int rem = (int)(d->force_report_ms - now);
                    if (rem < wait_ms) wait_ms = rem;
                }
            }

            if (d->tcp_fd >= 0) {
                uint64_t due = d->last_io_ms + KEEPALIVE_INTERVAL_MS;
                if (now >= due) {
                    dev_query_power(d);
                    now = plg_mono_ms();
                    due = d->last_io_ms + KEEPALIVE_INTERVAL_MS;
                }
                int rem = due > now ? (int)(due - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            } else if (d->state_plugin && d->conn_fd < 0 && !d->wol_pending) {
                if (now >= d->next_probe_ms) {
                    dev_start_probe(d);
                    now = plg_mono_ms();
                }
                if (d->conn_fd < 0 && d->next_probe_ms > now) {
                    int rem = (int)(d->next_probe_ms - now);
                    if (rem < wait_ms) wait_ms = rem;
                }
            }

            if (d->conn_fd >= 0) {
                int rem = d->conn_deadline_ms > now ? (int)(d->conn_deadline_ms - now) : 0;
                if (rem < wait_ms) wait_ms = rem;
            }
        }

        if (s_state_dirty) {
            send_state_report(ipc_fd, 0);
        } else if (s_last_report_ms && now - s_last_report_ms >= HEARTBEAT_MS) {
            send_state_report(ipc_fd, 1);
        }

        struct pollfd pfds[2 + 2 * MAX_DEVS];
        int map_idx[2 + 2 * MAX_DEVS];
        int map_kind[2 + 2 * MAX_DEVS]; /* 0: ipc, 1: inv, 2: tcp_fd, 3: conn_fd */
        int nfds = 0;

        pfds[nfds] = (struct pollfd){.fd = ipc_fd, .events = POLLIN};
        map_idx[nfds] = -1;
        map_kind[nfds++] = 0;

        if (s_inv.fd >= 0) {
            pfds[nfds] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
            map_idx[nfds] = -1;
            map_kind[nfds++] = 1;
        }

        for (int i = 0; i < MAX_DEVS; i++) {
            if (!s_devs[i].used) continue;
            if (s_devs[i].tcp_fd >= 0) {
                pfds[nfds] = (struct pollfd){.fd = s_devs[i].tcp_fd, .events = POLLIN};
                map_idx[nfds] = i;
                map_kind[nfds++] = 2;
            }
            if (s_devs[i].conn_fd >= 0) {
                pfds[nfds] = (struct pollfd){.fd = s_devs[i].conn_fd, .events = POLLOUT};
                map_idx[nfds] = i;
                map_kind[nfds++] = 3;
            }
        }

        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int k = 0; k < nfds; k++) {
            int kind = map_kind[k];
            int idx = map_idx[k];
            short rev = pfds[k].revents;
            if (kind == 0 && (rev & POLLIN)) {
                ssize_t n = recv(ipc_fd, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    char ev[32]; if (plg_event(buf, ev, sizeof(ev))) on_event(buf);
                    else on_command(ipc_fd, buf);
                }
            } else if (kind == 1 && s_inv.fd >= 0) {
                if (inv_step(&s_inv, rev, on_inv_device)) {
                    inv_finish();
                }
            } else if (kind == 2 && idx >= 0 && s_devs[idx].used && s_devs[idx].tcp_fd >= 0) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    dev_disconnect(&s_devs[idx]);
                } else if (rev & POLLIN) {
                    dev_drain_rx(&s_devs[idx]);
                }
            } else if (kind == 3 && idx >= 0 && s_devs[idx].used && s_devs[idx].conn_fd >= 0) {
                dev_finish_probe(&s_devs[idx], rev);
            }
        }

        wol_retry_step();
        if (s_state_dirty) send_state_report(ipc_fd, 0);
    }

    for (int i = 0; i < MAX_DEVS; i++) {
        if (s_devs[i].used) dev_disconnect(&s_devs[i]);
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(ipc_fd);
    unlink(sock_path);
    return 0;
}
