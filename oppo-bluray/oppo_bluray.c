/* OPPO Digital & Magnetar Blu-ray Disc Player TCP/IP Control Plugin for Harmony-NG
 *
 * Supported families:
 *   - OPPO UDP-203 / UDP-205                  (TCP port 23,    "#<CODE>\r")
 *   - OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95 (TCP port 48360, "REMOTE <CODE>")
 *   - OPPO BDP-83 / BDP-83SE                   (TCP port 19999, "REMOTE <CODE>")
 *   - Magnetar UDP800 / UDP900                 (TCP port 8102,  "#<CODE>\r\n" + Wake-on-LAN)
 *
 * Reports live two-way power state ("on" / "off" from @OK ON / @OK OFF replies to QPW)
 * to the Hub for devices configured with "stateSource": "plugin".
 */
#include "plugin.h"
#include "events.h"
#include "hub_devices.h"
#include "wol.h"
#include <ctype.h>
#include <stdarg.h>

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
#define RELOAD_MS 60000
#define EVENT_ASK_MS 1000

#ifndef KEEPALIVE_INTERVAL_MS
#define KEEPALIVE_INTERVAL_MS 15000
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
    int from_file;
    int seen_in_file;
    int state_plugin;
    int tcp_fd;
    int power; /* -1 unknown, 0 off, 1 on */
    uint64_t last_tx_ms;
    uint64_t fail_until_ms;
    int wol_pending;
    uint64_t wol_next_ms;
    uint64_t wol_end_ms;
    uint64_t event_ask_ms;
    uint64_t next_probe_ms;
} oppo_dev_t;

static const char *s_data;
static int s_hub_fd = -1;
static oppo_dev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_report_dirty;
static uint64_t s_last_report_ms;
static uint64_t s_last_reload_ms;
static uint64_t s_session;
static uint64_t s_seq;

static void mark_dirty(void) {
    s_report_dirty = 1;
}

static void dev_tcp_close(oppo_dev_t *d, int report) {
    if (d->tcp_fd >= 0) {
        close(d->tcp_fd);
        d->tcp_fd = -1;
        if (d->power != -1) {
            d->power = -1;
        }
        if (report && d->state_plugin) mark_dirty();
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

static void parse_rx_text(oppo_dev_t *d, const char *rx, int *got_er, char *err_buf, size_t err_size) {
    const char *p = rx;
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
        } else if (strncmp(p, "@QPW OK ON", 10) == 0 || strncmp(p, "@OK ON", 6) == 0 || strncmp(p, "@OK QPW ON", 10) == 0 || strncmp(p, "@PON OK", 7) == 0) {
            if (d->power != 1) {
                d->power = 1;
                if (d->state_plugin) mark_dirty();
            }
        } else if (strncmp(p, "@QPW OK OFF", 11) == 0 || strncmp(p, "@OK OFF", 7) == 0 || strncmp(p, "@OK QPW OFF", 11) == 0 || strncmp(p, "@POF OK", 7) == 0) {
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
    d->tcp_fd = fd;
    d->last_tx_ms = plg_mono_ms();
    if (s_data) wol_learn(s_data, d->host);
    sleep_ms(INITIAL_SETTLE_MS);
    tcp_drain_and_check_err(d, NULL, 0);
    if (d->state_plugin) mark_dirty();
    return 0;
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

    if (plg_send_all(d->tcp_fd, wire, (size_t)len) != 0) {
        dev_tcp_close(d, 1);
        if (tcp_ensure_connected(d) != 0) return -1;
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
    if (tcp_ensure_connected(d) != 0) return;
    int port = d->port > 0 && d->port <= 65535 ? d->port : DEFAULT_PORT;
    char wire[16];
    int len = wire_format(wire, sizeof(wire), port, "QPW");
    if (len <= 0 || (size_t)len >= sizeof(wire)) return;
    if (plg_send_all(d->tcp_fd, wire, (size_t)len) != 0) {
        dev_tcp_close(d, 1);
        return;
    }
    d->last_tx_ms = plg_mono_ms();
    tcp_wait_answer(d, NULL, 0);
}

/* ---------------------------------------------------------------- devices.json */

typedef struct { const char *p; } jcur;

static void j_ws(jcur *j) {
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n') j->p++;
}

static void j_put(char *out, size_t out_sz, size_t *o, unsigned char c) {
    if (out && *o + 1 < out_sz) out[(*o)++] = (char)c;
}

static int j_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p != '"') return -1;
    j->p++;
    size_t o = 0;
    while (*j->p && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '\\' && *j->p) {
            char esc = *j->p++;
            switch (esc) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = *j->p;
                        int v = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                                h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                        if (v < 0) break;
                        cp = cp * 16 + (unsigned)v;
                        j->p++;
                    }
                    if (cp < 0x80) j_put(out, out_sz, &o, (unsigned char)cp);
                    else if (cp < 0x800) {
                        j_put(out, out_sz, &o, (unsigned char)(0xc0 | (cp >> 6)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    } else {
                        j_put(out, out_sz, &o, (unsigned char)(0xe0 | (cp >> 12)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | ((cp >> 6) & 0x3f)));
                        j_put(out, out_sz, &o, (unsigned char)(0x80 | (cp & 0x3f)));
                    }
                    continue;
                }
                default: c = (unsigned char)esc; break;
            }
        }
        j_put(out, out_sz, &o, c);
    }
    if (*j->p != '"') return -1;
    j->p++;
    if (out && out_sz) out[o] = '\0';
    return 0;
}

static int j_skip_value(jcur *j);

static int j_skip_composite(jcur *j, char open, char close) {
    j->p++;
    j_ws(j);
    if (*j->p == close) {
        j->p++;
        return 0;
    }
    for (;;) {
        if (open == '{') {
            if (j_str(j, NULL, 0) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
        }
        if (j_skip_value(j) != 0) return -1;
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == close) {
            j->p++;
            return 0;
        }
        return -1;
    }
}

static int j_skip_value(jcur *j) {
    j_ws(j);
    char c = *j->p;
    if (c == '"') return j_str(j, NULL, 0);
    if (c == '{') return j_skip_composite(j, '{', '}');
    if (c == '[') return j_skip_composite(j, '[', ']');
    if (!c) return -1;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    return 0;
}

static int j_scalar_str(jcur *j, char *out, size_t out_sz) {
    j_ws(j);
    if (*j->p == '"') return j_str(j, out, out_sz);
    const char *s = j->p;
    while (*j->p && !strchr(",}] \t\r\n", *j->p)) j->p++;
    size_t len = (size_t)(j->p - s);
    if (out && out_sz) {
        if (len >= out_sz) len = out_sz - 1;
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return j->p > s ? 0 : -1;
}

static int j_int(jcur *j, int *out) {
    j_ws(j);
    if (*j->p == '"') {
        char t[32];
        if (j_str(j, t, sizeof(t)) != 0) return -1;
        *out = atoi(t);
        return 0;
    }
    char *end = NULL;
    long v = strtol(j->p, &end, 10);
    if (!end || end == j->p) return -1;
    j->p = end;
    *out = (int)v;
    return 0;
}

static int j_null(jcur *j) {
    j_ws(j);
    if (strncmp(j->p, "null", 4) != 0 || (j->p[4] && !strchr(",}] \t\r\n", j->p[4]))) return 0;
    j->p += 4;
    return 1;
}

static int parse_config_obj(jcur *j, char *host, size_t host_sz, int *port, char *mac, size_t mac_sz) {
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    if (*j->p == '}') {
        j->p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(j, key, sizeof(key)) != 0) return -1;
        j_ws(j);
        if (*j->p != ':') return -1;
        j->p++;
        if (strcmp(key, "host") == 0 || strcmp(key, "ip_address") == 0 || strcmp(key, "address") == 0) {
            if (!j_null(j) && j_str(j, host, host_sz) != 0) return -1;
        } else if (strcmp(key, "port") == 0) {
            if (!j_null(j) && j_int(j, port) != 0) return -1;
        } else if (strcmp(key, "mac") == 0) {
            if (!j_null(j) && j_str(j, mac, mac_sz) != 0) return -1;
        } else if (j_skip_value(j) != 0) {
            return -1;
        }
        j_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == '}') {
            j->p++;
            return 0;
        }
        return -1;
    }
}

static int parse_device_obj(jcur *j, oppo_dev_t *d) {
    memset(d, 0, sizeof(*d));
    d->tcp_fd = -1;
    d->port = DEFAULT_PORT;
    d->power = -1;
    j_ws(j);
    if (*j->p != '{') return -1;
    j->p++;
    j_ws(j);
    char plugin[64] = "", type[64] = "", state_source[32] = "";
    if (*j->p != '}') {
        for (;;) {
            char key[64];
            if (j_str(j, key, sizeof(key)) != 0) return -1;
            j_ws(j);
            if (*j->p != ':') return -1;
            j->p++;
            if (strcmp(key, "id") == 0 || strcmp(key, "deviceId") == 0) {
                if (!j_null(j) && j_scalar_str(j, d->device_id, sizeof(d->device_id)) != 0) return -1;
            } else if (strcmp(key, "plugin") == 0) {
                if (!j_null(j) && j_str(j, plugin, sizeof(plugin)) != 0) return -1;
            } else if (strcmp(key, "type") == 0) {
                if (!j_null(j) && j_str(j, type, sizeof(type)) != 0) return -1;
            } else if (strcmp(key, "stateSource") == 0) {
                if (!j_null(j) && j_str(j, state_source, sizeof(state_source)) != 0) return -1;
            } else if (strcmp(key, "config") == 0) {
                if (!j_null(j) &&
                    parse_config_obj(j, d->host, sizeof(d->host), &d->port, d->mac, sizeof(d->mac)) != 0) {
                    return -1;
                }
            } else if (j_skip_value(j) != 0) {
                return -1;
            }
            j_ws(j);
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == '}') {
                j->p++;
                break;
            }
            return -1;
        }
    } else {
        j->p++;
    }
    if (d->port <= 0 || d->port > 65535) d->port = DEFAULT_PORT;
    d->state_plugin = strcmp(state_source, "plugin") == 0;
    return (strcasecmp(plugin, ID) == 0 || strcasecmp(type, "plugin:" ID) == 0) ? 1 : 0;
}

static int parse_devices_json(const char *json, oppo_dev_t *out, int max, int *count) {
    jcur j = {json};
    *count = 0;
    j_ws(&j);
    if (*j.p != '{') return -1;
    j.p++;
    j_ws(&j);
    if (*j.p == '}') {
        j.p++;
        return 0;
    }
    for (;;) {
        char key[64];
        if (j_str(&j, key, sizeof(key)) != 0) return -1;
        j_ws(&j);
        if (*j.p != ':') return -1;
        j.p++;
        if (strcmp(key, "devices") == 0) {
            j_ws(&j);
            if (*j.p != '[') return -1;
            j.p++;
            j_ws(&j);
            if (*j.p == ']') {
                j.p++;
            } else {
                for (;;) {
                    oppo_dev_t tmp;
                    int r = parse_device_obj(&j, &tmp);
                    if (r < 0) return -1;
                    if (r == 1 && *count < max) out[(*count)++] = tmp;
                    j_ws(&j);
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == ']') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
        } else if (j_skip_value(&j) != 0) {
            return -1;
        }
        j_ws(&j);
        if (*j.p == ',') {
            j.p++;
            continue;
        }
        if (*j.p == '}') {
            j.p++;
            return 0;
        }
        return -1;
    }
}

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
    d->port = DEFAULT_PORT;
    d->power = -1;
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
        d->from_file = 0;
    }
    if (!d->from_file && host && host[0]) {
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

#define DEVICES_FILE_MAX (16L * 1024 * 1024)
static int s_file_read;
static struct stat s_file_st;

static void load_devices_file(void) {
    const char *env = getenv("HARMONY_DEVICES_FILE");
    const char *path = env && env[0] ? env : "/data/harmony/config/devices.json";
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) {
        fclose(fp);
        return;
    }
    if (s_file_read && st.st_ino == s_file_st.st_ino && st.st_size == s_file_st.st_size &&
        st.st_mtim.tv_sec == s_file_st.st_mtim.tv_sec && st.st_mtim.tv_nsec == s_file_st.st_mtim.tv_nsec) {
        fclose(fp);
        return;
    }
    if (st.st_size <= 0 || st.st_size > DEVICES_FILE_MAX) {
        fclose(fp);
        return;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1);
    if (!buf) {
        fclose(fp);
        return;
    }
    size_t got = fread(buf, 1, sz, fp);
    fclose(fp);
    buf[got] = '\0';
    oppo_dev_t tmp[MAX_DEVS];
    int nt = 0;
    int ok = parse_devices_json(buf, tmp, MAX_DEVS, &nt) == 0;
    free(buf);
    if (!ok) return;

    s_file_read = 1;
    s_file_st = st;
    for (int i = 0; i < s_ndevs; i++) s_devs[i].seen_in_file = 0;
    for (int i = 0; i < nt; i++) {
        oppo_dev_t *t = &tmp[i];
        if (!t->device_id[0]) continue;
        oppo_dev_t *d = dev_find_by_id(t->device_id);
        if (!d) d = dev_add();
        if (!d) continue;
        int changed = !d->from_file || strcmp(d->host, t->host) != 0 || d->port != t->port;
        memcpy(d->device_id, t->device_id, sizeof(d->device_id));
        snprintf(d->host, sizeof(d->host), "%s", t->host);
        d->port = t->port;
        if (t->mac[0]) snprintf(d->mac, sizeof(d->mac), "%s", t->mac);
        if (d->state_plugin != t->state_plugin) mark_dirty();
        d->state_plugin = t->state_plugin;
        d->from_file = 1;
        d->seen_in_file = 1;
        if (changed) {
            dev_tcp_close(d, 1);
            d->fail_until_ms = 0;
            if (d->state_plugin) {
                dev_query_power(d);
                mark_dirty();
            }
        }
    }
    for (int i = 0; i < s_ndevs;) {
        if (s_devs[i].from_file && !s_devs[i].seen_in_file) {
            dev_tcp_close(&s_devs[i], 1);
            mark_dirty();
            s_devs[i] = s_devs[s_ndevs - 1];
            s_ndevs--;
        } else {
            i++;
        }
    }
}

/* ---------------------------------------------------------------- state reports */

static void sb_add(char *b, size_t sz, size_t *pos, const char *fmt, ...) {
    if (*pos + 1 >= sz) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b + *pos, sz - *pos, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t left = sz - 1 - *pos;
    *pos += (size_t)n < left ? (size_t)n : left;
}

static int build_states(char *states, size_t states_sz) {
    size_t pos = 0;
    int count = 0;
    sb_add(states, states_sz, &pos, "[");
    int first = 1;
    for (int i = 0; i < s_ndevs; i++) {
        oppo_dev_t *d = &s_devs[i];
        if (!d->device_id[0] || !d->state_plugin) continue;
        count++;
        char id_esc[96];
        plg_json_escape(d->device_id, id_esc, sizeof(id_esc));
        const char *comma = first ? "" : ",";
        first = 0;
        if (d->tcp_fd < 0) {
            sb_add(states, states_sz, &pos,
                   "%s{\"device\":\"%s\",\"available\":false,\"power\":\"unknown\"}", comma, id_esc);
            continue;
        }
        const char *power = d->power == 1 ? "on" : d->power == 0 ? "off" : "unknown";
        sb_add(states, states_sz, &pos,
               "%s{\"device\":\"%s\",\"available\":true,\"power\":\"%s\"}", comma, id_esc, power);
    }
    sb_add(states, states_sz, &pos, "]");
    return count;
}

static void send_state_report(int hub_fd, uint64_t now) {
    char states[3900];
    if (build_states(states, sizeof(states)) == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
        return;
    }
    if (plg_state_send(hub_fd, ID, s_session, ++s_seq, states) == 0) {
        s_last_report_ms = now;
        s_report_dirty = 0;
    }
}

static void maybe_report(int hub_fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (!s_report_dirty) {
        if (s_last_report_ms && now - s_last_report_ms >= REPORT_INTERVAL_MS) send_state_report(hub_fd, now);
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
        s_last_reload_ms = 0;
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
        d->event_ask_ms = now + EVENT_ASK_MS;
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
    s_hub_fd = fd;
    s_data = plg_data_dir(ID);
    s_session = (uint64_t)time(NULL) * 1000ULL + (plg_mono_ms() % 1000ULL);

    load_devices_file();
    s_last_reload_ms = plg_mono_ms();
    maybe_report(fd);

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait = 500;
        for (int i = 0; i < s_ndevs; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (d->wol_pending) {
                int rem = d->wol_next_ms > now ? (int)(d->wol_next_ms - now) : 0;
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
        }

        int r = plg_recv(fd, buf, sizeof(buf), wait);
        if (r < 0) break;
        if (r > 0) handle(fd, buf);

        now = plg_mono_ms();
        if (!s_last_reload_ms || now - s_last_reload_ms >= RELOAD_MS) {
            s_last_reload_ms = now;
            load_devices_file();
        }
        for (int i = 0; i < s_ndevs; i++) {
            oppo_dev_t *d = &s_devs[i];
            if (d->wol_pending && now >= d->wol_next_ms) {
                wol_retry_step(d);
            }
            if (d->event_ask_ms && now >= d->event_ask_ms) {
                d->event_ask_ms = 0;
                dev_query_power(d);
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
