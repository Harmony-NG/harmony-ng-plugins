/* Fire TV plugin: Fire TV sticks, cubes and Fire TV Edition sets over the local service of
 * Amazon's remote app. No ADB, no developer mode.
 *  - http://<tv>:8009/apps/FireTVRemote (DIAL) starts the service and wakes a device in light
 *    standby; in deep standby only Wake-on-LAN reaches it;
 *  - https://<tv>:8080/v1/... takes the PIN pairing and the commands (self-signed certificate).
 * The certificate's key is taken only while a pairing shows its PIN, and is stored together with
 * the token. A command is never sent twice: only a connection that could not be opened is retried. */
#include "hub_devices.h"
#include "events.h"
#include "tls.h"
#include "wol.h"
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#define ID "fire-tv"
#ifndef FIRE_MAX_DEVS
#define FIRE_MAX_DEVS 8
#endif
#ifndef FIRE_STATE_INTERVAL_MS
#define FIRE_STATE_INTERVAL_MS 15000
#endif
#ifndef FIRE_OFFLINE_MAX_MS
#define FIRE_OFFLINE_MAX_MS 120000
#endif
#define TV "/v1/FireTV"
#define MEDIA "/v1/media?action="
#define SEEK(dir) "{\"direction\":\"" dir "\",\"durationInSeconds\":\"10\",\"speed\":\"1\"}"
#ifndef TV_PORT
#define TV_PORT 8080
#define DIAL_PORT 8009
#endif
#define TIMEOUT_MS 2500
#define DIAL_MS 1000
#define PIN_MS 120000
/* After a wake the service on 8080 needs 2 to 3 s */
#ifndef WAKE_WAIT_MS
#define WAKE_WAIT_MS 5000
#endif
/* After Wake-on-LAN the device boots its network: DIAL is tried this long */
#define WOL_WAIT_MS 20000

enum { ERR_NET = -1, ERR_KEY = -2, ERR_UNPAIRED = -3 };

/* repeat: a held button sends the key again (navigation only: a seek or an app start is once) */
static const struct { const char *name, *path, *body; int repeat; } keys[] = {
    {"DirectionUp", TV "?action=dpad_up", "", 1},       {"Up", TV "?action=dpad_up", "", 1},
    {"DirectionDown", TV "?action=dpad_down", "", 1},   {"Down", TV "?action=dpad_down", "", 1},
    {"DirectionLeft", TV "?action=dpad_left", "", 1},   {"Left", TV "?action=dpad_left", "", 1},
    {"DirectionRight", TV "?action=dpad_right", "", 1}, {"Right", TV "?action=dpad_right", "", 1},
    {"Select", TV "?action=select", "", 0},             {"OK", TV "?action=select", "", 0},
    {"Enter", TV "?action=select", "", 0},
    {"Home", TV "?action=home", "", 0},
    {"Menu", TV "?action=menu", "", 0},
    {"Back", TV "?action=back", "", 0},
    /* the service has one play/pause toggle, no separate play, pause or stop */
    {"PlayPause", MEDIA "play", "", 0},
    {"Play", MEDIA "play", "", 0},
    {"Pause", MEDIA "play", "", 0},
    {"SkipForward", MEDIA "scan", SEEK("forward"), 0},  {"FastForward", MEDIA "scan", SEEK("forward"), 0},
    {"SkipBack", MEDIA "scan", SEEK("backward"), 0},    {"Rewind", MEDIA "scan", SEEK("backward"), 0},
};

static const struct { const char *name, *pkg; } apps[] = {
    {"Netflix", "com.netflix.ninja"},
    {"YouTube", "com.amazon.firetv.youtube"},
    {"PrimeVideo", "com.amazon.avod"},     {"Prime", "com.amazon.avod"},
    {"DisneyPlus", "com.disney.disneyplus"}, {"Disney", "com.disney.disneyplus"},
    {"Plex", "com.plexapp.android"},
    {"Kodi", "org.xbmc.kodi"},
    {"Spotify", "com.spotify.tv.android"},
    {"Twitch", "tv.twitch.android.app"},
    {"Hulu", "com.hulu.plus"},
    {"Max", "com.wbd.stream"},
};

static tls_conn_t *s_conn;
static char s_last_key[65];
static const char *data_dir;
typedef struct {
    char device_id[64];
    char host[64];
} fire_dev_t;
static fire_dev_t s_devs[FIRE_MAX_DEVS], s_listed[FIRE_MAX_DEVS];
static int s_ndevs, s_nlisted;
static int s_misses[FIRE_MAX_DEVS];
static uint64_t s_skip_until[FIRE_MAX_DEVS];
static inv_t *s_inv;
static uint64_t s_inv_next;
static uint64_t s_last_state_ms;
/* The pairing whose PIN is on the screen: its host, the key the TV showed, when it ends */
static struct { char host[64], key[65]; uint64_t until_ms; } s_pair;
/* After a Wake-on-LAN: DIAL is tried until the device answers */
static struct { char host[64]; uint64_t until_ms, next_ms; } s_wake;

static int ok2xx(int code) { return code >= 200 && code < 300; }

/* Starts the remote service and wakes a device in light standby. 0 when it answered. */
static int dial(const char *host) {
    int code = plg_http(host, DIAL_PORT, "POST", "/apps/FireTVRemote", NULL, "", NULL, 0, DIAL_MS);
    return code >= 200 && code < 400 ? 0 : -1;
}

/* A connection to the service. wake: a device that does not take it is woken first. */
static int service_connect(const char *host, int wake) {
    int fd = plg_tcp_connect(host, TV_PORT, TIMEOUT_MS);
    if (fd >= 0 || !wake || dial(host) != 0) return fd;
    uint64_t until = plg_mono_ms() + WAKE_WAIT_MS;
    while ((fd = plg_tcp_connect(host, TV_PORT, TIMEOUT_MS)) < 0 && plg_running && plg_mono_ms() < until) usleep(250000);
    return fd;
}

static int read_line(char *s, size_t size) {
    for (size_t i = 0; i + 1 < size; i++) {
        if (tls_read(s_conn, s + i, 1) || !s[i]) return -1;
        if (i && s[i - 1] == '\r' && s[i] == '\n') {
            s[i - 1] = 0;
            return 0;
        }
    }
    return -1;
}

/* The status code; with body also the payload (Content-Length or chunked, bounded by cap). It
 * does not wait for the TV to close the connection. */
static int read_response(char *body, size_t cap) {
    char s[1024];
    int code;
    if (read_line(s, sizeof(s)) || sscanf(s, "HTTP/1.%*d %d", &code) != 1) return ERR_NET;
    if (!body || !ok2xx(code)) return code;
    unsigned long length = cap;
    int chunked = 0;
    for (int i = 0;; i++) {
        if (i == 32 || read_line(s, sizeof(s))) return ERR_NET;
        if (!*s) break;
        if (plg_prefix(s, "Content-Length:")) length = strtoul(s + 15, NULL, 10);
        if (plg_prefix(s, "Transfer-Encoding:")) {
            if (!plg_streq(s + 18 + strspn(s + 18, " \t"), "chunked")) return ERR_NET;
            chunked = 1;
        }
    }
    size_t used = 0;
    do {
        if (chunked) {
            char *end;
            if (read_line(s, sizeof(s))) return ERR_NET;
            length = strtoul(s, &end, 16);
            if (end == s || (*end && *end != ';')) return ERR_NET;
            if (!length) break;
        }
        if (length >= cap - used || (length && tls_read(s_conn, body + used, length))) return ERR_NET;
        used += length;
        if (chunked && (read_line(s, sizeof(s)) || *s)) return ERR_NET;
    } while (chunked);
    body[used] = 0;
    return code;
}

static void pair_expire(void) {
    if (s_pair.host[0] && plg_mono_ms() >= s_pair.until_ms) s_pair.host[0] = 0;
}

static void clear_backoff(const char *host) {
    for (int i = 0; i < s_ndevs; i++) {
        if (plg_streq(s_devs[i].host, host)) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
        }
    }
    s_last_state_ms = 0;
}

/* One request. expected: the paired key, checked before a byte of it is sent (NULL: a pairing
 * that shows its PIN takes any key). The status code or ERR_*. */
static int http_req(const char *method, const char *host, const char *path, const char *body, const char *token,
                    const char *expected, int wake, char *result, size_t cap) {
    int fd = service_connect(host, wake);
    if (fd < 0) return ERR_NET;
    s_conn = tmp_alloc(sizeof(*s_conn));
    if (!s_conn) {
        close(fd);
        return ERR_NET;
    }
    if (tls_open(s_conn, fd, NULL)) {
        tmp_free(s_conn, sizeof(*s_conn));
        s_conn = NULL;
        return ERR_NET;
    }
    snprintf(s_last_key, sizeof(s_last_key), "%s", s_conn->x.got);
    int rc = ERR_KEY;
    if (strlen(s_conn->x.got) == 64 && (!expected || !strcmp(expected, s_conn->x.got))) {
        char wire[4096];
        size_t blen = body ? strlen(body) : 0;
        int send_body_hdr = (blen > 0 || strcmp(method, "POST") == 0);
        int n;
        if (send_body_hdr) {
            n = snprintf(wire, sizeof(wire),
                "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
                "Content-Type: application/json; charset=utf-8\r\nX-Api-Key: 0987654321\r\n"
                "%s%s%sContent-Length: %u\r\n\r\n%s", method, path, host, TV_PORT,
                token ? "X-Client-Token: " : "", token ? token : "", token ? "\r\n" : "",
                (unsigned)blen, body ? body : "");
        } else {
            n = snprintf(wire, sizeof(wire),
                "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
                "X-Api-Key: 0987654321\r\n"
                "%s%s%s\r\n", method, path, host, TV_PORT,
                token ? "X-Client-Token: " : "", token ? token : "", token ? "\r\n" : "");
        }
        rc = ERR_NET;
        if (n > 0 && (size_t)n < sizeof(wire) && !tls_write(s_conn, wire, (size_t)n)) rc = read_response(result, cap);
        wol_learn(data_dir, host);
    }
    tls_close(s_conn);
    tmp_free(s_conn, sizeof(*s_conn));
    s_conn = NULL;
    return rc;
}

static int post(const char *host, const char *path, const char *body, const char *token,
                const char *expected, int wake, char *result, size_t cap) {
    return http_req("POST", host, path, body, token, expected, wake, result, cap);
}

static int valid_token(const char *s) {
    size_t len = strlen(s);
    return len && len <= 256 && strcmp(s, "null") && strspn(s,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.~+/=") == len;
}

/* <data dir>/<host>.pair: the key's SHA-256 (hex), then the token */
static void pair_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s.pair", data_dir, host);
}

static int load_pair(const char *host, char record[324]) {
    if (!plg_host_name_ok(host)) return -1;
    char file[240];
    pair_path(host, file, sizeof(file));
    if (plg_read_file(file, record, 324) < 66 || record[64] != '\n' || !valid_token(record + 65)) return -1;
    record[64] = 0;
    return 0;
}

static int command_get(const char *host, const char *path, char *result, size_t cap) {
    char record[324];
    if (load_pair(host, record) != 0) return ERR_UNPAIRED;
    return http_req("GET", host, path, "", record + 65, record, 0, result, cap);
}

static int command_post(const char *host, const char *path, const char *body, int wake) {
    char record[324];
    if (load_pair(host, record) != 0) return ERR_UNPAIRED;
    return post(host, path, body, record + 65, record, wake, NULL, 0);
}

/* The TV's answer as the reply to the Hub */
static void answer(int sock, const plg_msg_t *m, int rc) {
    const char *why = NULL;
    char text[48];
    if (rc == ERR_UNPAIRED) why = "not paired: pair with the Fire TV first";
    else if (rc == ERR_KEY || rc == 401 || rc == 403) why = "the Fire TV does not accept this pairing: pair again";
    else if (rc < 0) why = "no answer from the Fire TV";
    else if (!ok2xx(rc)) {
        snprintf(text, sizeof(text), "the Fire TV answered %d", rc);
        why = text;
    }
    if (why) printf("[-] " ID ": %s: %s\n", plg_prefix(m->command, "text:") ? "text" : m->command, why);
    plg_reply(sock, m, !why, why);
}

static void pair_start(const char *host) {
    s_pair.host[0] = 0;
    dial(host);
    int rc = post(host, TV "/pin/display", "{\"friendlyName\":\"Harmony-NG\"}", NULL, NULL, 1, NULL, 0);
    if (!ok2xx(rc)) {
        plg_status(ID, 0, "start_pair", "error", "No PIN from the Fire TV: turn it on and check its address", "");
        return;
    }
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    snprintf(s_pair.key, sizeof(s_pair.key), "%s", s_last_key);
    s_pair.until_ms = plg_mono_ms() + PIN_MS;
    plg_status(ID, 1, "start_pair", "pin", "Enter the 4-digit PIN shown on the Fire TV", "");
}

/* The string value of "description" (the token), refused when it is cut or not a token */
static int token_of(char *reply, char *token, size_t sz) {
    char *p = strstr(reply, "\"description\"");
    if (!p) return -1;
    p += strlen("\"description\"");
    p += strspn(p, " \r\n\t");
    if (*p++ != ':') return -1;
    p += strspn(p, " \r\n\t");
    if (*p++ != '"') return -1;
    char *end = strchr(p, '"');
    if (!end || (size_t)(end - p) >= sz) return -1;
    *end = 0;
    strcpy(token, p);
    return valid_token(token) ? 0 : -1;
}

/* NULL when paired, else what went wrong. A wrong PIN keeps the pairing open for another try. */
static const char *pair_finish(const char *host, const char *msg) {
    char pin[16], body[32], reply[2048], token[258], file[240], record[324];
    pair_expire();
    if (!s_pair.host[0] || (*host && strcmp(host, s_pair.host)))
        return "Start pairing again on this Fire TV";
    plg_json_str(msg, "pin", pin, sizeof(pin));
    if (strlen(pin) != 4 || strspn(pin, "0123456789") != 4) return "Enter the four digits, leading zeros included";
    snprintf(body, sizeof(body), "{\"pin\":\"%s\"}", pin);
    int rc = post(s_pair.host, TV "/pin/verify", body, NULL, s_pair.key, 0, reply, sizeof(reply));
    if (rc == ERR_KEY) return "The Fire TV shows another key: start pairing again";
    if (rc < 0) return "No answer from the Fire TV";
    if (!ok2xx(rc) || token_of(reply, token, sizeof(token)) != 0) return "The Fire TV did not accept the PIN";
    pair_path(s_pair.host, file, sizeof(file));
    snprintf(record, sizeof(record), "%s\n%s", s_pair.key, token);
    if (plg_write_file(file, record, 0600)) return "Could not save the pairing on the Hub";
    clear_backoff(s_pair.host);
    s_pair.host[0] = 0;
    return NULL;
}

/* DIAL wakes light standby; with no answer Wake-on-LAN, then DIAL again from the main loop */
static void power_on(int sock, const plg_msg_t *m, const char *mac) {
    if (dial(m->host) == 0) {
        wol_learn(data_dir, m->host);
        plg_reply(sock, m, 1, NULL);
        return;
    }
    if (wol_wake(data_dir, m->host, mac, NULL, 0) != 0) {
        plg_reply(sock, m, 0, "no answer from the Fire TV, and no MAC address for Wake-on-LAN");
        return;
    }
    snprintf(s_wake.host, sizeof(s_wake.host), "%s", m->host);
    s_wake.until_ms = plg_mono_ms() + WOL_WAIT_MS;
    s_wake.next_ms = plg_mono_ms() + 1000;
    plg_reply(sock, m, 1, NULL);
}

static void wake_step(void) {
    uint64_t now = plg_mono_ms();
    if (!s_wake.host[0] || now < s_wake.next_ms) return;
    if (dial(s_wake.host) == 0 || now >= s_wake.until_ms) s_wake.host[0] = 0;
    s_wake.next_ms = plg_mono_ms() + 1000;
}

/* "sleep" for a device that is on. One that does not take a connection sleeps already: it is
 * not woken for this. */
static void power_off(int sock, const plg_msg_t *m, const char *mac, int toggle) {
    s_wake.host[0] = 0;
    int fd = plg_tcp_connect(m->host, TV_PORT, TIMEOUT_MS);
    if (fd < 0) {
        if (toggle) power_on(sock, m, mac);
        else plg_reply(sock, m, 1, NULL);
        return;
    }
    close(fd);
    answer(sock, m, command_post(m->host, TV "?action=sleep", "", 0));
}

/* Current Fire OS types on /keyboard (and answers 200 on /text without typing); older firmware
 * has only /text and refuses /keyboard */
static int send_text(const char *host, const char *text) {
    char esc[3100], body[3200];
    plg_json_escape(text, esc, sizeof(esc));
    snprintf(body, sizeof(body), "{\"text\":\"%s\"}", esc);
    int rc = command_post(host, TV "/keyboard", body, 1);
    if (rc >= 400 && rc != 401 && rc != 403) rc = command_post(host, TV "/text", body, 0);
    return rc;
}

static const char *app_package(const char *name) {
    for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); i++)
        if (plg_streq(name, apps[i].name)) return apps[i].pkg;
    return NULL;
}

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, ID) != 0 || strcmp(source, "plugin") != 0 || s_nlisted >= FIRE_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    fire_dev_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    char hbuf[256] = "";
    plg_json_str(dev, "id", tmp.device_id, sizeof(tmp.device_id));
    plg_json_str(from, "host", hbuf, sizeof(hbuf));
    size_t hlen = strlen(hbuf);
    if (tmp.device_id[0] && hlen < sizeof(tmp.host) && plg_host_name_ok(hbuf)) {
        memcpy(tmp.host, hbuf, hlen + 1);
        s_listed[s_nlisted++] = tmp;
    }
}

static void inv_done(void) {
    if (s_nlisted != s_ndevs || memcmp(s_listed, s_devs, sizeof(s_devs)) != 0) {
        s_last_state_ms = 0;
        memset(s_misses, 0, sizeof(s_misses));
        memset(s_skip_until, 0, sizeof(s_skip_until));
    }
    memcpy(s_devs, s_listed, sizeof(s_devs));
    s_ndevs = s_nlisted;
}

/* Fire TV's Lightning API does not expose discrete power (light standby still responds),
 * so power is reported honestly as "unknown" while available reflects authenticated reachability. */
static void report_states(int sock) {
    pair_expire();
    if (s_ndevs <= 0 || s_pair.host[0]) return;
    uint64_t now = plg_mono_ms();
    if (s_last_state_ms && now - s_last_state_ms < 1100) return;
    for (int i = 0; i < s_ndevs; i++) {
        int avail = 0;
        if (now >= s_skip_until[i]) {
            int rc = command_get(s_devs[i].host, TV "/status", NULL, 0);
            if (ok2xx(rc)) {
                avail = 1;
                s_misses[i] = 0;
                s_skip_until[i] = 0;
            } else {
                uint64_t gap = (uint64_t)FIRE_STATE_INTERVAL_MS << (s_misses[i] < 6 ? s_misses[i] + 1 : 7);
                if (s_misses[i] < 100) s_misses[i]++;
                s_skip_until[i] = plg_mono_ms() + (gap < FIRE_OFFLINE_MAX_MS ? gap : FIRE_OFFLINE_MAX_MS);
            }
        }
        hub_state_t hs = {
            .id = s_devs[i].device_id,
            .available = avail,
            .power = "unknown",
            .volume = -1,
            .muted = -1,
        };
        hub_state_add(&hs);
    }
    hub_state_send(sock, ID);
    s_last_state_ms = plg_mono_ms();
}

static void setup_reply_checked(int sock, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (plg_setup_reply(sock, req_id, ok, reason, data_json) != 0)
        plg_setup_reply(sock, req_id, 0, "Setup reply too large", NULL);
}

static const char *next_json_obj(const char *p, const char **end_out) {
    while (*p && *p != '{') p++;
    if (!*p) return NULL;
    const char *start = p;
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            if (--depth == 0) {
                *end_out = p + 1;
                return start;
            }
        }
    }
    return NULL;
}

static void handle_setup(int sock, const char *buf) {
    char req_id[64], action[64], pobj[1024];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    int has_params = plg_setup_params_copy(buf, pobj, sizeof(pobj)) == 0;
    if (plg_streq(action, "get_config")) {
        setup_reply_checked(sock, req_id, 1, NULL,
                            "{\"message\":\"Enter Fire TV IP address to check pairing status or discover installed apps.\"}");
        return;
    }
    if (!plg_streq(action, "reset_pair") && !plg_streq(action, "check_status") && !plg_streq(action, "list_apps")) {
        setup_reply_checked(sock, req_id, 0, "unknown setup action", NULL);
        return;
    }
    char host[256] = "", mac[32] = "";
    if (has_params) {
        plg_json_str(pobj, "host", host, sizeof(host));
        plg_json_str(pobj, "mac", mac, sizeof(mac));
    }
    if (strlen(host) >= 64 || !plg_host_name_ok(host)) {
        setup_reply_checked(sock, req_id, 0, "Enter a valid hostname or IPv4 address", NULL);
        return;
    }
    char mac_norm[32] = "";
    if (mac[0]) {
        unsigned char mraw[6];
        char mfmt[18];
        if (wol_parse_mac(mac, mraw) != 0) {
            setup_reply_checked(sock, req_id, 0, "Invalid MAC address", NULL);
            return;
        }
        wol_format_mac(mraw, mfmt);
        snprintf(mac_norm, sizeof(mac_norm), "%s", mfmt);
    }
    if (plg_streq(action, "reset_pair")) {
        char file[240];
        pair_path(host, file, sizeof(file));
        int rm = unlink(file);
        if (rm != 0 && errno != ENOENT) {
            setup_reply_checked(sock, req_id, 0, "Could not remove saved pairing", NULL);
            return;
        }
        clear_backoff(host);
        setup_reply_checked(sock, req_id, 1, NULL,
                            rm == 0 ? "{\"message\":\"Pairing cleared. Run Pair with Fire TV to pair again.\"}"
                                    : "{\"message\":\"No saved pairing found for this host.\"}");
        return;
    }
    if (plg_streq(action, "check_status")) {
        char st[1024];
        int rc = command_get(host, TV "/status", st, sizeof(st));
        if (rc == ERR_UNPAIRED) {
            setup_reply_checked(sock, req_id, 0, "Not paired yet — run Pair with Fire TV first", NULL);
            return;
        }
        if (!ok2xx(rc)) {
            const char *why = rc == ERR_KEY ? "Certificate key changed — clear pairing and pair again"
                : (rc == 401 || rc == 403) ? "Fire TV rejected the saved pairing token — pair again"
                : "Could not reach Fire TV status endpoint";
            setup_reply_checked(sock, req_id, 0, why, NULL);
            return;
        }
        char os_ver[64] = "", plat[64] = "", msg[320], msg_esc[640], h_esc[128], m_esc[64], data[1400];
        plg_json_str(st, "osVersion", os_ver, sizeof(os_ver));
        plg_json_str(st, "platformType", plat, sizeof(plat));
        snprintf(msg, sizeof(msg), "Connected (paired): %s%s%s",
                 plat[0] ? plat : "Fire TV", os_ver[0] ? " OS " : "", os_ver[0] ? os_ver : "");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        plg_json_escape(host, h_esc, sizeof(h_esc));
        plg_json_escape(mac_norm, m_esc, sizeof(m_esc));
        snprintf(data, sizeof(data),
                 "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"mac\":\"%s\"},"
                 "\"device_config\":{\"host\":\"%s\"%s%s%s}}",
                 msg_esc, h_esc, m_esc, h_esc,
                 m_esc[0] ? ",\"mac\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
        setup_reply_checked(sock, req_id, 1, NULL, data);
        return;
    }
    /* list_apps */
    char *body = tmp_alloc(16384);
    if (!body) {
        setup_reply_checked(sock, req_id, 0, "Out of memory", NULL);
        return;
    }
    int rc = command_get(host, TV "/appsV2", body, 16384);
    if (!ok2xx(rc)) {
        tmp_free(body, 16384);
        const char *why = rc == ERR_UNPAIRED ? "Not paired yet — run Pair with Fire TV first"
            : rc == ERR_KEY ? "Certificate key changed — clear pairing and pair again"
            : (rc == 401 || rc == 403) ? "Fire TV rejected the saved pairing token — pair again"
            : "Could not read /v1/FireTV/appsV2";
        setup_reply_checked(sock, req_id, 0, why, NULL);
        return;
    }
    char list[4096];
    list[0] = '\0';
    size_t pos = 0;
    int count = 0, truncated = strlen(body) >= 16383;
    const char *p = body, *end = NULL;
    while ((p = next_json_obj(p, &end)) != NULL) {
        size_t span = (size_t)(end - p);
        if (span < 1024) {
            char obj[1024], name[96] = "", appid[128] = "", inst[16] = "";
            memcpy(obj, p, span);
            obj[span] = '\0';
            plg_json_str(obj, "name", name, sizeof(name));
            plg_json_str(obj, "appId", appid, sizeof(appid));
            plg_json_str(obj, "isInstalled", inst, sizeof(inst));
            if (appid[0] && (!inst[0] || !plg_streq(inst, "false"))) {
                int w = snprintf(list + pos, sizeof(list) - pos, "%s%s: app:%s",
                                 count ? "; " : "", name[0] ? name : appid, appid);
                if (w < 0 || (size_t)w >= sizeof(list) - pos) {
                    list[pos] = '\0';
                    truncated = 1;
                    break;
                }
                pos += (size_t)w;
                count++;
            }
        }
        p = end;
    }
    tmp_free(body, 16384);
    char summary[4400], esc[7600], data[7900];
    snprintf(summary, sizeof(summary), count ? "Apps (%d%s): %s" : "No installed apps returned.",
             count, truncated ? ", truncated" : "", list);
    plg_json_escape(summary, esc, sizeof(esc));
    snprintf(data, sizeof(data), "{\"message\":\"%s\"}", esc);
    setup_reply_checked(sock, req_id, 1, NULL, data);
}

static void handle(int sock, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            if (s_inv) s_inv->next = 0;
            s_inv_next = 0;
        }
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(sock, buf);
        return;
    }
    int starting = plg_streq(m.action, "start_pair");
    if (plg_streq(m.action, "finish_pair")) {
        const char *err = pair_finish(m.host, buf);
        plg_status(ID, !err, "finish_pair", err ? "error" : "done", err ? err : "Paired with the Fire TV", "");
        return;
    }
    /* also what makes the host safe in a file name and a header */
    if (!plg_host_name_ok(m.host)) {
        if (starting) plg_status(ID, 0, "start_pair", "error", "Enter the Fire TV's address (IPv4 or a host name the Hub can resolve)", "");
        else if (plg_once(&m)) plg_reply(sock, &m, 0, "no valid host configured");
        return;
    }
    if (starting) {
        pair_start(m.host);
        return;
    }
    if (m.is_release || m.stale) return;

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!plg_streq(m.command, keys[i].name)) continue;
        if (m.is_repeat && !keys[i].repeat) return;
        answer(sock, &m, command_post(m.host, keys[i].path, keys[i].body, !m.is_repeat));
        return;
    }
    if (!plg_once(&m)) return;

    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "Wake")) {
        power_on(sock, &m, mac);
    } else if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Sleep")) {
        power_off(sock, &m, mac, 0);
    } else if (plg_streq(m.command, "PowerToggle")) {
        power_off(sock, &m, mac, 1);
    } else if (plg_streq(m.command, "WakeOnLan")) {
        int ok = wol_wake(data_dir, m.host, mac, NULL, 0) == 0;
        plg_reply(sock, &m, ok, ok ? NULL : "no MAC address known");
    } else if (plg_prefix(m.command, "text:")) {
        answer(sock, &m, send_text(m.host, m.command + 5));
    } else {
        int named = plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:");
        const char *arg = named ? strchr(m.command, ':') + 1 : m.command;
        const char *pkg = app_package(arg);
        if (!pkg && named) pkg = arg;
        if (!pkg || !*pkg || strspn(pkg, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._") != strlen(pkg)) {
            printf("[-] " ID ": unknown command '%s'\n", m.command);
            plg_reply(sock, &m, 0, named ? "not an app name or package" : "unknown command");
            return;
        }
        char path[560];
        snprintf(path, sizeof(path), TV "/app/%s", pkg);
        answer(sock, &m, command_post(m.host, path, "", 1));
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int sock = plg_open(argc, argv, ID, path, sizeof(path));
    if (sock < 0) return 1;
    data_dir = plg_data_dir(ID);
    int has_cfg_ev = plg_event_on("config_changed");
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if ((!s_inv || s_inv->fd < 0) && now >= s_inv_next) {
            s_nlisted = 0;
            memset(s_listed, 0, sizeof(s_listed));
            if (!s_inv) s_inv = tmp_alloc(sizeof(*s_inv));
            if (s_inv) {
                inv_start(s_inv);
                if (has_cfg_ev && s_inv->fd >= 0) s_inv->next = now + (uint64_t)INVENTORY_MS * 10ULL;
                if (s_inv->fd < 0) s_inv->next = now + 5000;
                s_inv_next = s_inv->next;
                if (s_inv->fd < 0) { tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL; }
            } else {
                s_inv_next = now + 5000;
            }
        }
        struct pollfd p[2] = {{.fd = sock, .events = POLLIN},
                              {.fd = s_inv ? s_inv->fd : -1, .events = s_inv && s_inv->sent ? POLLIN : POLLOUT}};
        int pr = poll(p, 2, 500);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0 && p[0].revents) {
            int r = plg_recv(sock, buf, sizeof(buf), 0);
            if (r < 0) break;
            if (r > 0) handle(sock, buf);
        }
        if (s_inv && s_inv->fd >= 0) {
            if (inv_step(s_inv, pr > 0 ? p[1].revents : 0, inv_device)) inv_done();
            if (s_inv->fd < 0) {
                s_inv_next = s_inv->next;
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
            }
        }
        wake_step();
        pair_expire();
        if (s_ndevs > 0 && !s_pair.host[0] &&
            (!s_last_state_ms || plg_mono_ms() - s_last_state_ms >= FIRE_STATE_INTERVAL_MS)) {
            report_states(sock);
        }
    }
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    tmp_free(s_inv, sizeof(*s_inv));
    close(sock);
    unlink(path);
    return 0;
}
