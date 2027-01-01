/* OPPO Digital & Magnetar Blu-ray Disc Player TCP/IP Control Plugin for Harmony-NG
 *
 * Supported families:
 *   - OPPO UDP-203 / UDP-205                  (TCP port 23,    "#<CODE>\r")
 *   - OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95 (TCP port 48360, "REMOTE <CODE>")
 *   - OPPO BDP-83 / BDP-83SE                   (TCP port 19999, "REMOTE <CODE>")
 *   - Magnetar UDP800 / UDP900                 (TCP port 8102,  "#<CODE>\r\n" + Wake-on-LAN)
 *
 * Reports live two-way power state ("on" / "off" from QPW/PON/POF/POW replies)
 * to the Hub for devices configured with "stateSource": "plugin".
 */
#include "plugin.h"
#include "events.h"
#include "hub_devices.h"
#include "wol.h"
#include <ctype.h>
#include <fcntl.h>
#include <netdb.h>

#define ID "oppo-bluray"
#define DEFAULT_PORT 23
#define MAX_DEVS 8
#define TCP_CONNECT_TIMEOUT_MS 2000
#define INITIAL_SETTLE_MS 150
#define ANSWER_MS 500
#define CONNECT_BACKOFF_MS 2000
#define WOL_RETRY_INTERVAL_MS 1000
#define WOL_RETRY_MAX_MS 60000
#define REPORT_INTERVAL_MS 25000
#define REPORT_MIN_GAP_MS 500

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
} CmdEntry;

static const CmdEntry kCommands[] = {
    {"PowerOn", "PON"},
    {"PowerOff", "POF"},
    {"PowerToggle", "POW"},
    {"Play", "PLA"},
    {"Pause", "PAU"},
    {"Stop", "STP"},
    {"Next", "NXT"},
    {"Previous", "PRE"},
    {"FastForward", "FWD"},
    {"Rewind", "REV"},
    {"Eject", "EJT"},
    {"Home", "HOM"},
    {"TopMenu", "TTL"},
    {"PopUpMenu", "MNU"},
    {"Return", "RET"},
    {"DirectionUp", "NUP"},
    {"DirectionDown", "NDN"},
    {"DirectionLeft", "NLT"},
    {"DirectionRight", "NRT"},
    {"Select", "SEL"},
    {"Info", "OSD"},
    {"Audio", "AUD"},
    {"Subtitle", "SUB"},
    {"Setup", "SET"},
    {"VolumeUp", "VUP"},
    {"VolumeDown", "VDN"},
    {"Mute", "MUT"},
    {"Input", "INP"},
    {"Resolution", "HDM"},
    {"HDR", "HDR"},
    {"Dimmer", "DIM"},
    {"PureAudio", "PUR"},
    {"Red", "RED"},
    {"Green", "GRN"},
    {"Yellow", "YLW"},
    {"Blue", "BLU"},
    {"Number0", "NU0"},
    {"Number1", "NU1"},
    {"Number2", "NU2"},
    {"Number3", "NU3"},
    {"Number4", "NU4"},
    {"Number5", "NU5"},
    {"Number6", "NU6"},
    {"Number7", "NU7"},
    {"Number8", "NU8"},
    {"Number9", "NU9"},
};

typedef struct {
    char device_id[64];
    char host[128];
    int port;
    char mac[32];
    int from_inv;
    int seen_in_inv;
    int state_plugin;
    int tcp_fd;
    int conn_fd;
    uint64_t conn_deadline_ms;
    int power; /* -1 unknown, 0 off, 1 on */
    char last_cmd[4];
    uint64_t last_tx_ms;
    uint64_t fail_until_ms;
    int wol_pending;
    uint64_t wol_next_ms;
    uint64_t wol_end_ms;
    uint64_t event_ask_ms;
    uint64_t event_ask2_ms;
    uint64_t force_report_ms;
    uint64_t next_probe_ms;
    int probe_backoff_ms;
} oppo_dev_t;

static const char *s_data;
static oppo_dev_t s_devs[MAX_DEVS];
static int s_ndevs;
static inv_t s_inv;
static int s_report_dirty;
static uint64_t s_last_report_ms;
static uint64_t s_session;
static uint64_t s_seq;

static void mark_dirty(void) {
    s_report_dirty = 1;
}

static void dev_cancel_connect(oppo_dev_t *d) {
    if (d->conn_fd >= 0) {
        close(d->conn_fd);
        d->conn_fd = -1;
        d->conn_deadline_ms = 0;
    }
}

static void dev_schedule_probe(oppo_dev_t *d, uint64_t now) {
    if (!d->state_plugin || !d->host[0]) {
        d->next_probe_ms = 0;
        return;
    }
    if (d->probe_backoff_ms <= 0) d->probe_backoff_ms = PROBE_RETRY_MS;
    d->next_probe_ms = now + (uint64_t)d->probe_backoff_ms;
    int next = d->probe_backoff_ms * 2;
    d->probe_backoff_ms = next > PROBE_RETRY_MAX_MS ? PROBE_RETRY_MAX_MS : next;
}

static void dev_tcp_close(oppo_dev_t *d, int report) {
    dev_cancel_connect(d);
    if (d->tcp_fd >= 0) {
        close(d->tcp_fd);
        d->tcp_fd = -1;
        d->power = -1;
        if (report && d->state_plugin) {
            mark_dirty();
            dev_schedule_probe(d, plg_mono_ms());
        }
    }
}

static const char *lookup_code(const char *cmd, char raw_buf[4]) {
    size_t count = sizeof(kCommands) / sizeof(kCommands[0]);
    for (size_t i = 0; i < count; i++) {
        if (plg_streq(cmd, kCommands[i].name)) return kCommands[i].code;
    }
    if (strlen(cmd) == 3 &&
        isupper((unsigned char)cmd[0]) &&
        isupper((unsigned char)cmd[1]) &&
        isupper((unsigned char)cmd[2])) {
        raw_buf[0] = cmd[0];
        raw_buf[1] = cmd[1];
        raw_buf[2] = cmd[2];
        raw_buf[3] = '\0';
        return raw_buf;
    }
    return NULL;
}

static int is_repeating(const char *cmd) {
    return plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown") ||
           plg_streq(cmd, "DirectionUp") || plg_streq(cmd, "DirectionDown") ||
           plg_streq(cmd, "DirectionLeft") || plg_streq(cmd, "DirectionRight") ||
           plg_streq(cmd, "FastForward") || plg_streq(cmd, "Rewind");
}

static int is_power_code(const char *code) {
    return strcmp(code, "QPW") == 0 || strcmp(code, "PON") == 0 ||
           strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0;
}

static int wire_format(char *out, size_t size, int port, const char *code) {
    if (port == 48360 || port == 19999) {
        return snprintf(out, size, "REMOTE %s", code);
    }
    return snprintf(out, size, port == 8102 ? "#%s\r\n" : "#%s\r", code);
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void set_last_cmd(oppo_dev_t *d, const char *code) {
    if (!code) {
        d->last_cmd[0] = '\0';
        return;
    }
    snprintf(d->last_cmd, sizeof(d->last_cmd), "%s", code);
}

static void parse_rx_text(oppo_dev_t *d, const char *rx, int *got_er, char *err_buf, size_t err_size) {
    const char *p = rx;
    int allow_bare = is_power_code(d->last_cmd);
    while (*p) {
        while (*p == '\r' || *p == '\n') p++;
        if (!*p) break;
        size_t len = strcspn(p, "\r\n");
        if (strncmp(p, "@ER", 3) == 0) {
            if (got_er) *got_er = 1;
            if (err_buf && err_size > 0) {
                size_t cpy = len < err_size - 1 ? len : err_size - 1;
                memcpy(err_buf, p, cpy);
                err_buf[cpy] = '\0';
            }
        } else if (strncmp(p, "@QPW OK ON", 10) == 0 ||
                   strncmp(p, "@OK QPW ON", 10) == 0 ||
                   strncmp(p, "@PON OK", 7) == 0 ||
                   (allow_bare && strncmp(p, "@OK ON", 6) == 0)) {
            if (d->power != 1) {
                d->power = 1;
                if (d->state_plugin) mark_dirty();
            }
        } else if (strncmp(p, "@QPW OK OFF", 11) == 0 ||
                   strncmp(p, "@OK QPW OFF", 11) == 0 ||
                   strncmp(p, "@POF OK", 7) == 0 ||
                   (allow_bare && strncmp(p, "@OK OFF", 7) == 0)) {
            if (d->power != 0) {
                d->power = 0;
                if (d->state_plugin) mark_dirty();
            }
        }
        p += len;
    }
}

static int tcp_drain_and_check_err(oppo_dev_t *d, char *err_buf, size_t err_size) {
    if (d->tcp_fd < 0) return 0;
    char rx[512];
    int got_er = 0;
    for (;;) {
        ssize_t n = recv(d->tcp_fd, rx, sizeof(rx) - 1, MSG_DONTWAIT);
        if (n > 0) {
            rx[n] = '\0';
            parse_rx_text(d, rx, &got_er, err_buf, err_size);
            continue;
        }
        if (n == 0) {
            dev_tcp_close(d, 1);
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) dev_tcp_close(d, 1);
        break;
    }
    return got_er;
}

static int tcp_wait_answer(oppo_dev_t *d, char *err_buf, size_t err_size) {
    if (d->tcp_fd < 0) return 0;
    struct pollfd pfd = { .fd = d->tcp_fd, .events = POLLIN };
    if (poll(&pfd, 1, ANSWER_MS) > 0) {
        return tcp_drain_and_check_err(d, err_buf, err_size);
    }
    return 0;
}

static void dev_on_connected(oppo_dev_t *d, int fd, int blocking_settle) {
    dev_cancel_connect(d);
    d->tcp_fd = fd;
    d->last_tx_ms = plg_mono_ms();
    d->fail_until_ms = 0;
    d->next_probe_ms = 0;
    d->probe_backoff_ms = PROBE_RETRY_MS;
    if (s_data) wol_learn(s_data, d->host);
    if (blocking_settle) sleep_ms(INITIAL_SETTLE_MS);
    tcp_drain_and_check_err(d, NULL, 0);
    if (d->state_plugin) mark_dirty();
}

static int tcp_ensure_connected(oppo_dev_t *d) {
    if (!d->host[0]) return -1;
    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    if (d->tcp_fd >= 0) {
        tcp_drain_and_check_err(d, NULL, 0);
        if (d->tcp_fd >= 0) return 0;
    }
    dev_tcp_close(d, 0);
    int fd = plg_tcp_connect(d->host, port, TCP_CONNECT_TIMEOUT_MS);
    if (fd < 0) return -1;
    dev_on_connected(d, fd, 1);
    return 0;
}

static int dev_send_qpw_nonblocking(oppo_dev_t *d) {
    if (d->tcp_fd < 0) return -1;
    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    char wire[16];
    int len = wire_format(wire, sizeof(wire), port, "QPW");
    if (len <= 0 || (size_t)len >= sizeof(wire)) return -1;
    set_last_cmd(d, "QPW");
    if (plg_send_all(d->tcp_fd, wire, (size_t)len) != 0) {
        dev_tcp_close(d, 1);
        return -1;
    }
    d->last_tx_ms = plg_mono_ms();
    return 0;
}

static void dev_start_nonblocking_connect(oppo_dev_t *d, uint64_t now) {
    if (d->tcp_fd >= 0 || d->conn_fd >= 0 || !d->host[0]) return;
    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo *res = NULL;
    if (getaddrinfo(d->host, port_s, &hints, &res) != 0 || !res) {
        dev_schedule_probe(d, now);
        return;
    }

    int fd = -1;
    int connected = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            connected = 1;
            break;
        }
        if (errno == EINPROGRESS) {
            d->conn_fd = fd;
            d->conn_deadline_ms = now + TCP_CONNECT_TIMEOUT_MS;
            d->next_probe_ms = 0;
            fd = -1;
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (connected && fd >= 0) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        dev_on_connected(d, fd, 0);
        dev_send_qpw_nonblocking(d);
    } else if (d->conn_fd < 0) {
        dev_schedule_probe(d, now);
    }
}

static void dev_finish_nonblocking_connect(oppo_dev_t *d, uint64_t now) {
    if (d->conn_fd < 0) return;
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(d->conn_fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
        dev_cancel_connect(d);
        dev_schedule_probe(d, now);
        return;
    }
    int fd = d->conn_fd;
    d->conn_fd = -1;
    d->conn_deadline_ms = 0;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    dev_on_connected(d, fd, 0);
    dev_send_qpw_nonblocking(d);
}

/* Returns:
 *   0  on success
 *  -1  on connection/socket failure (eligible for WoL retry on PowerOn)
 *  -2  when player connected and explicitly returned @ER (do not WoL-retry) */
static int tcp_send_cmd(oppo_dev_t *d, const char *code, char *err_buf, size_t err_size) {
    if (tcp_ensure_connected(d) != 0) return -1;

    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    char wire[32];
    int len = wire_format(wire, sizeof(wire), port, code);
    if (len <= 0 || (size_t)len >= sizeof(wire)) return -1;

    set_last_cmd(d, code);
    if (plg_send_all(d->tcp_fd, wire, (size_t)len) != 0) {
        dev_tcp_close(d, 1);
        if (tcp_ensure_connected(d) != 0) return -1;
        set_last_cmd(d, code);
        if (plg_send_all(d->tcp_fd, wire, (size_t)len) != 0) {
            dev_tcp_close(d, 1);
            return -1;
        }
    }
    d->last_tx_ms = plg_mono_ms();
    if (tcp_wait_answer(d, err_buf, err_size)) {
        return -2;
    }
    return 0;
}

static void dev_query_power(oppo_dev_t *d) {
    if (d->tcp_fd < 0) {
        if (d->state_plugin && d->conn_fd < 0) {
            dev_start_nonblocking_connect(d, plg_mono_ms());
        }
        return;
    }
    if (dev_send_qpw_nonblocking(d) == 0) {
        tcp_wait_answer(d, NULL, 0);
    }
}

/* ---------------------------------------------------------------- inventory & state */

static oppo_dev_t *dev_find_by_id(const char *id) {
    if (!id || !id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

static oppo_dev_t *dev_find_by_host(const char *host, int port) {
    if (!host || !host[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].host, host) == 0 && (port <= 0 || s_devs[i].port == port)) return &s_devs[i];
    }
    return NULL;
}

static oppo_dev_t *dev_add(void) {
    if (s_ndevs >= MAX_DEVS) return NULL;
    oppo_dev_t *d = &s_devs[s_ndevs++];
    memset(d, 0, sizeof(*d));
    d->tcp_fd = -1;
    d->conn_fd = -1;
    d->port = DEFAULT_PORT;
    d->power = -1;
    d->probe_backoff_ms = PROBE_RETRY_MS;
    return d;
}

static oppo_dev_t *dev_upsert(const char *id, const char *host, int port, const char *mac) {
    if ((!id || !id[0]) && (!host || !host[0])) return NULL;
    oppo_dev_t *d = id && id[0] ? dev_find_by_id(id) : NULL;
    if (!d && host && host[0]) d = dev_find_by_host(host, port);
    if (!d) {
        d = dev_add();
        if (!d) return NULL;
        snprintf(d->device_id, sizeof(d->device_id), "%s", id ? id : "");
        d->from_inv = 0;
    }
    if (!d->from_inv && host && host[0]) {
        int newport = port > 0 && port <= 65535 ? port : (d->port > 0 ? d->port : DEFAULT_PORT);
        if (!d->host[0] || strcmp(d->host, host) != 0 || d->port != newport) {
            dev_tcp_close(d, 1);
            snprintf(d->host, sizeof(d->host), "%s", host);
            d->port = newport;
            d->fail_until_ms = 0;
        }
    }
    if (mac && mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", mac);
    return d;
}

static void apply_inventory(const char *json) {
    hub_dev_t list[MAX_DEVS];
    int n = hub_parse_inventory(json, ID, list, MAX_DEVS);
    if (n < 0) return;

    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen_in_inv = 0;

    for (int i = 0; i < n; i++) {
        hub_dev_t *hd = &list[i];
        if (!hd->device_id[0]) continue;
        oppo_dev_t *d = dev_find_by_id(hd->device_id);
        if (!d) d = dev_add();
        if (!d) continue;

        int port = hd->port > 0 && hd->port <= 65535 ? hd->port : DEFAULT_PORT;
        int changed = !d->from_inv || strcmp(d->host, hd->host) != 0 || d->port != port;
        memcpy(d->device_id, hd->device_id, sizeof(d->device_id));
        memcpy(d->host, hd->host, sizeof(d->host));
        d->port = port;
        if (hd->mac[0]) memcpy(d->mac, hd->mac, sizeof(d->mac));

        int sp = hd->state_plugin ? 1 : 0;
        if (d->state_plugin != sp) mark_dirty();
        d->state_plugin = sp;
        d->from_inv = 1;
        d->seen_in_inv = 1;

        if (changed) {
            dev_tcp_close(d, 0);
            d->fail_until_ms = 0;
            d->probe_backoff_ms = PROBE_RETRY_MS;
            if (d->state_plugin) {
                mark_dirty();
                dev_start_nonblocking_connect(d, now);
            }
        } else if (d->state_plugin && d->tcp_fd < 0 && d->conn_fd < 0 && d->next_probe_ms == 0) {
            dev_start_nonblocking_connect(d, now);
        }
    }

    for (int i = 0; i < s_ndevs;) {
        if (s_devs[i].from_inv && !s_devs[i].seen_in_inv) {
            dev_tcp_close(&s_devs[i], 0);
            mark_dirty();
            s_devs[i] = s_devs[s_ndevs - 1];
            s_ndevs--;
        } else {
            i++;
        }
    }
}

static void send_state_report(int hub_fd, uint64_t now) {
    hub_state_t items[MAX_DEVS];
    int count = 0;
    for (int i = 0; i < s_ndevs && count < MAX_DEVS; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->device_id[0] || !d->state_plugin) continue;
        hub_state_t *st = &items[count++];
        memset(st, 0, sizeof(*st));
        memcpy(st->device, d->device_id, sizeof(st->device));
        st->available = d->tcp_fd >= 0 ? 1 : 0;
        st->power = d->tcp_fd < 0 ? -1 : d->power;
    }
    if (count == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
        return;
    }
    if (hub_state_send(hub_fd, ID, s_session, ++s_seq, items, count) == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
    }
}

static void maybe_report(int hub_fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) {
        if (s_last_report_ms && now - s_last_report_ms >= REPORT_INTERVAL_MS) {
            send_state_report(hub_fd, now);
        }
        return;
    }
    if (s_last_report_ms && now - s_last_report_ms < REPORT_MIN_GAP_MS) return;
    send_state_report(hub_fd, now);
}

/* ---------------------------------------------------------------- commands & events */

static void wol_retry_step(oppo_dev_t *d) {
    uint64_t now = plg_mono_ms();
    if (now >= d->wol_end_ms) {
        d->wol_pending = 0;
        return;
    }
    char err[64] = "";
    int rc = tcp_send_cmd(d, "PON", err, sizeof(err));
    if (rc == 0) {
        printf("[+] " ID ": %s woke up and accepted PON\n", d->host);
        d->wol_pending = 0;
        if (d->state_plugin) dev_query_power(d);
        return;
    }
    if (rc == -2) {
        printf("[-] " ID ": %s rejected PON (%s), stopping wake retries\n", d->host, err[0] ? err : "@ER");
        d->wol_pending = 0;
        return;
    }
    d->wol_next_ms = plg_mono_ms() + WOL_RETRY_INTERVAL_MS;
}

static void on_event(const char *name, const char *buf) {
    if (plg_streq(name, "config_changed") && plg_json_has(buf, "files", "devices")) {
        inv_refresh(&s_inv);
        return;
    }
    if (!plg_streq(name, "command_sent")) return;
    char id[64], power[16];
    plg_json_str(buf, "device", id, sizeof(id));
    plg_json_str(buf, "power", power, sizeof(power));
    if (!id[0] || !power[0]) return;
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->state_plugin || strcmp(d->device_id, id) != 0) continue;
        if (!d->event_ask_ms || d->event_ask_ms > now + EVENT_ASK_MS) {
            d->event_ask_ms = now + EVENT_ASK_MS;
        }
        d->event_ask2_ms = now + EVENT_REPORT_MS;
        d->force_report_ms = now + EVENT_REPORT_MS;
    }
}

static void handle(int ipc_fd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        on_event(event, buf);
        return;
    }

    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.host[0]) plg_json_str(buf, "ip_address", m.host, sizeof(m.host));

    int port = (int)plg_json_int(buf, "port", DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = DEFAULT_PORT;

    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));

    if (m.stale || !m.command[0]) return;

    oppo_dev_t *d = dev_upsert(m.device_id, m.host, port, mac);
    if (!d || !d->host[0]) {
        plg_reply(ipc_fd, &m, 0, "missing player IP address");
        return;
    }

    char raw_code[4];
    const char *code = lookup_code(m.command, raw_code);
    if (!code) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(ipc_fd, &m, 0, "unknown command");
        return;
    }

    int is_power_on = strcmp(code, "PON") == 0;
    if (is_power_on) {
        if (!plg_once(&m)) return;
    } else {
        if (m.is_release || (m.is_repeat && !is_repeating(m.command))) return;
        if (strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0) {
            d->wol_pending = 0;
        }
    }

    uint64_t now = plg_mono_ms();
    if (!is_power_on && d->fail_until_ms > now) {
        plg_reply(ipc_fd, &m, 0, "player offline");
        return;
    }

    char err[64] = "";
    int rc = tcp_send_cmd(d, code, err, sizeof(err));
    if (rc == 0) {
        d->fail_until_ms = 0;
        plg_reply(ipc_fd, &m, 1, "");
        if (d->state_plugin &&
            (strcmp(code, "PON") == 0 || strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0)) {
            d->event_ask_ms = plg_mono_ms() + 1200;
        }
        return;
    }

    if (rc == -2) {
        printf("[-] " ID ": %s:%d rejected %s (%s)\n", d->host, d->port, code, err[0] ? err : "@ER");
        plg_reply(ipc_fd, &m, 0, err[0] ? err : "player rejected command");
        return;
    }

    d->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
    if (d->state_plugin && d->next_probe_ms == 0) {
        dev_schedule_probe(d, d->fail_until_ms);
    }

    if (is_power_on) {
        wol_wake(s_data, d->host, d->mac, "", 0);
        d->wol_pending = 1;
        uint64_t t = plg_mono_ms();
        d->wol_next_ms = t + WOL_RETRY_INTERVAL_MS;
        d->wol_end_ms = t + WOL_RETRY_MAX_MS;
        plg_reply(ipc_fd, &m, 1, "Wake-on-LAN sent");
        return;
    }

    plg_reply(ipc_fd, &m, 0, "connection failed");
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_data = plg_data_dir(ID);
    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);

    inv_start(&s_inv);

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait = 500;

        int inv_wait = inv_next_ms(&s_inv, now);
        if (inv_wait < wait) wait = inv_wait;

        for (int i = 0; i < s_ndevs; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (d->wol_pending) {
                int rem = d->wol_next_ms > now ? (int)(d->wol_next_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->conn_fd >= 0 && d->conn_deadline_ms) {
                int rem = d->conn_deadline_ms > now ? (int)(d->conn_deadline_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->next_probe_ms) {
                int rem = d->next_probe_ms > now ? (int)(d->next_probe_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->tcp_fd >= 0) {
                uint64_t next_ka = d->last_tx_ms + KEEPALIVE_INTERVAL_MS;
                int rem = next_ka > now ? (int)(next_ka - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->event_ask_ms) {
                int rem = d->event_ask_ms > now ? (int)(d->event_ask_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->event_ask2_ms) {
                int rem = d->event_ask2_ms > now ? (int)(d->event_ask2_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
            if (d->force_report_ms) {
                int rem = d->force_report_ms > now ? (int)(d->force_report_ms - now) : 0;
                if (rem < wait) wait = rem;
            }
        }
        if (wait < 0) wait = 0;

        struct pollfd pfds[1 + MAX_DEVS * 2];
        int nfds = 0;
        pfds[nfds].fd = fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        int tcp_pfd[MAX_DEVS];
        int conn_pfd[MAX_DEVS];
        for (int i = 0; i < s_ndevs; i++) {
            tcp_pfd[i] = -1;
            conn_pfd[i] = -1;
            if (s_devs[i].tcp_fd >= 0) {
                tcp_pfd[i] = nfds;
                pfds[nfds].fd = s_devs[i].tcp_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
            if (s_devs[i].conn_fd >= 0) {
                conn_pfd[i] = nfds;
                pfds[nfds].fd = s_devs[i].conn_fd;
                pfds[nfds].events = POLLOUT;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }

        int pr = poll(pfds, (nfds_t)nfds, wait);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        now = plg_mono_ms();
        for (int i = 0; i < s_ndevs; i++) {
            if (tcp_pfd[i] >= 0 && pfds[tcp_pfd[i]].revents) {
                tcp_drain_and_check_err(&s_devs[i], NULL, 0);
            }
            if (conn_pfd[i] >= 0) {
                if (pfds[conn_pfd[i]].revents) {
                    dev_finish_nonblocking_connect(&s_devs[i], now);
                } else if (s_devs[i].conn_deadline_ms && now >= s_devs[i].conn_deadline_ms) {
                    dev_cancel_connect(&s_devs[i]);
                    dev_schedule_probe(&s_devs[i], now);
                }
            }
        }

        if (pfds[0].revents & POLLIN) {
            int r = plg_recv(fd, buf, sizeof(buf), 0);
            if (r < 0) break;
            if (r > 0) handle(fd, buf);
        }

        char *inv_json = inv_step(&s_inv, plg_mono_ms());
        if (inv_json) {
            apply_inventory(inv_json);
            free(inv_json);
        }

        now = plg_mono_ms();
        for (int i = 0; i < s_ndevs; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (d->wol_pending && now >= d->wol_next_ms) {
                wol_retry_step(d);
            }
            if (d->state_plugin && d->tcp_fd < 0 && d->conn_fd < 0 &&
                d->next_probe_ms && now >= d->next_probe_ms) {
                dev_start_nonblocking_connect(d, now);
            }
            if (d->event_ask_ms && now >= d->event_ask_ms) {
                d->event_ask_ms = 0;
                dev_query_power(d);
            }
            if (d->event_ask2_ms && now >= d->event_ask2_ms) {
                d->event_ask2_ms = 0;
                dev_query_power(d);
            }
            if (d->force_report_ms && now >= d->force_report_ms) {
                d->force_report_ms = 0;
                mark_dirty();
            }
            if (d->tcp_fd >= 0 && plg_mono_ms() >= d->last_tx_ms + KEEPALIVE_INTERVAL_MS) {
                dev_query_power(d);
            }
        }
        maybe_report(fd);
    }

    for (int i = 0; i < s_ndevs; i++) dev_tcp_close(&s_devs[i], 0);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
