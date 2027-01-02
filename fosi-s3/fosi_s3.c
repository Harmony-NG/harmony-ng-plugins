/* Fosi Audio S3 network streamer plugin over its local StreamUnlimited-style HTTPS API (port 443,
 * self-signed TLS certificate, zero auth). Protocol reference: MIT-licensed faiz-m/ha_fosi_s3.
 *
 * Transport: HTTPS over BearSSL (shared libbearssl.so.0 on the Hub, static on Linux) with TLS
 * session resumption and HTTP/1.1 keep-alive (handling both Content-Length and chunked responses).
 * Each reported device runs a dedicated background thread subscribing via /api/event/modifyQueue
 * and long-polling /api/event/pollQueue so remote button commands on the main thread never stall
 * behind long-poll waits.
 *
 * State (docs/API.md 13.4): devices with stateSource == "plugin" report power (online -> "on",
 * networkStandby -> "off"), volume (0.00..1.00), mute, playing ("playing"|"paused"|"idle"), app
 * (active source/service), and Now Playing metadata (title, artist, album, elapsed, duration) when
 * the Hub advertises capability device_state_media. */
#include "plugin.h"
#include "hub_devices.h"
#include "tls.h"
#include <pthread.h>

#define ID "fosi-s3"

#ifndef FOSI_TIMEOUT_MS
#define FOSI_TIMEOUT_MS 2000
#endif
#ifndef POLL_TIMEOUT_MS
#define POLL_TIMEOUT_MS 1500
#endif
#ifndef POLL_MIN_INTERVAL_MS
#define POLL_MIN_INTERVAL_MS 500
#endif
#ifndef POLL_RETRY_MS
#define POLL_RETRY_MS 5000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif
#ifndef FAIL_FAST_MS
#define FAIL_FAST_MS 3000
#endif
#define KEEPALIVE_MS 4500
#define VOLUME_FRESH_MS 3000
#define LOOKUP_MS 500
#define LOOKUP_RETRY_MS 5000
#define DNS_MAX_AGE_MS 300000
#define MAX_DEVS 6
#define RESP_SZ 16384

/* StreamUnlimited / Fosi S3 API paths */
#define PATH_PLAYER_STATE   "player:player/data/value"
#define PATH_PLAYER_CONTROL "player:player/control"
#define PATH_PLAY_TIME      "player:player/data/playTime"
#define PATH_PLAY_MODE      "player:player/data/playMode"
#define PATH_VOLUME         "player:volume"
#define PATH_MUTE           "settings:/mediaPlayer/mute"
#define PATH_POWER          "powermanager:target"
#define PATH_DEVICE_NAME    "settings:/deviceName"
#define PATH_PRODUCT_NAME   "settings:/system/productName"
#define PATH_MANUFACTURER   "settings:/system/manufacturer"
#define PATH_VERSION        "settings:/version"
#define PATH_FEATURES       "machine:enabledFeatures"
#define PATH_BRIGHTNESS     "settings:/ui/displayBrightness"
#define PATH_AUDIO_ANALOG   "ui:/custom/audioOutputModeFalse"
#define PATH_AUDIO_OPTICAL  "ui:/custom/audioOutputModeTrue"

enum {
    FOSI_PLAY_UNKNOWN = 0,
    FOSI_PLAY_STOPPED,
    FOSI_PLAY_PLAYING,
    FOSI_PLAY_PAUSED,
    FOSI_PLAY_TRANSITIONING,
};

typedef struct {
    int fd;
    tls_conn_t *tc;
    br_ssl_session_parameters sess;
    uint64_t last_use;
    char ip[16];
    uint64_t dns_until;
    int dns_failed;
    uint64_t conn_fail_at;
    int timeout_ms;
} fosi_conn_t;

typedef struct {
    char id[64];
    char host[64];
    int port;
    int report;

    /* Main-thread command connection (touched only by main thread) */
    fosi_conn_t cmd_conn;

    /* Shared state protected by mu */
    pthread_mutex_t mu;
    int mu_init;
    int known, available;
    int power_on;       /* -1 unknown, 0 networkStandby, 1 online */
    int volume;         /* -1 unknown, 0..100 */
    int muted;          /* -1 unknown, 0/1 */
    int brightness;     /* -1 unknown, 0..100 */
    int optical_out;    /* -1 unknown, 0 analog, 1 optical */
    int play_state;     /* FOSI_PLAY_* */
    const char *playing;/* "playing", "paused", "idle", or NULL */
    char app[32];
    char title[HUB_MEDIA_TEXT + 1];
    char artist[HUB_MEDIA_TEXT + 1];
    char album[HUB_MEDIA_TEXT + 1];
    int is_live;
    long long elapsed_ms;
    long long duration_ms;
    uint64_t elapsed_at;
    uint64_t status_at;

    /* Background event-queue poll thread */
    pthread_t poll_thread;
    int thread_running;
    int thread_stop;
    int poll_subscribed;
    int poll_active_fd; /* active socket fd of poll thread for instant shutdown() */
    char poll_host[64];
    int poll_port;
} fdev_t;

static fdev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_inv_ok, s_reported;
static volatile int s_dirty;
static uint64_t s_last_report_ms;
static int s_media = -1;
static uint64_t s_media_next;
static int s_wake[2] = {-1, -1};

static void wake_main(void) {
    __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
    if (s_wake[1] >= 0) {
        char b = 1;
        ssize_t r = write(s_wake[1], &b, 1);
        (void)r;
    }
}

static void drain_wake(void) {
    if (s_wake[0] < 0) return;
    char tmp[64];
    while (read(s_wake[0], tmp, sizeof(tmp)) > 0) {}
}

/* ---- URL encoding & JSON helpers ---- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Strict RFC 3986 percent-encoding for URL query values */
static void url_encode(const char *s, char *out, size_t out_sz) {
    size_t o = 0;
    if (!out || out_sz == 0) return;
    for (const unsigned char *p = (const unsigned char *)s; *p && o + 4 < out_sz; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            out[o++] = (char)*p;
        } else {
            o += (size_t)snprintf(out + o, out_sz - o, "%%%02X", *p);
        }
    }
    out[o] = '\0';
}

/* Advance past a JSON string starting at opening '"'; returns pointer after closing '"' or NULL */
static const char *json_skip_str(const char *p) {
    if (!p || *p != '"') return NULL;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p += 2;
        else p++;
    }
    return *p == '"' ? p + 1 : NULL;
}

/* Advance past a JSON value (object, array, string, or primitive); returns pointer after it or NULL */
static const char *json_skip_val(const char *p) {
    if (!p) return NULL;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '"') return json_skip_str(p);
    if (*p == '{' || *p == '[') {
        char open_c = *p, close_c = open_c == '{' ? '}' : ']';
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = json_skip_str(p);
                if (!p) return NULL;
                continue;
            }
            if (*p == open_c) depth++;
            else if (*p == close_c && --depth == 0) return p + 1;
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) p++;
    return p;
}

/* Decode a JSON string literal starting at opening '"' into out (UTF-8, NUL-terminated).
 * Returns 1 on success, 0 if not a string. */
static int json_decode_str(const char *p, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    out[0] = '\0';
    if (!p) return 0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u') {
                unsigned int cp = 0;
                int k = 0;
                for (; k < 4 && hex_val(p[k]) >= 0; k++) cp = cp * 16 + (unsigned)hex_val(p[k]);
                p += k;
                if (cp < 0x80) c = (char)cp;
                else if (cp < 0x800 && i + 2 < out_sz) {
                    out[i++] = (char)(0xC0 | (cp >> 6));
                    c = (char)(0x80 | (cp & 0x3F));
                } else if (i + 3 < out_sz) {
                    out[i++] = (char)(0xE0 | (cp >> 12));
                    out[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    c = (char)(0x80 | (cp & 0x3F));
                } else {
                    break;
                }
            } else {
                c = e;
            }
        }
        out[i++] = c;
    }
    out[i] = '\0';
    return 1;
}

/* Locate a top-level key inside JSON object `obj`. Returns pointer to its value, or NULL. */
static const char *json_find_key(const char *obj, const char *key) {
    if (!obj || !key) return NULL;
    const char *p = obj;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '{') return NULL;
    p++;
    size_t klen = strlen(key);
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p == '}' || !*p) return NULL;
        if (*p != '"') return NULL;
        const char *kstart = p + 1;
        const char *kend = json_skip_str(p);
        if (!kend) return NULL;
        size_t len = (size_t)(kend - 1 - kstart);
        p = kend;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != ':') return NULL;
        p++;
        while (*p && isspace((unsigned char)*p)) p++;
        if (len == klen && memcmp(kstart, key, klen) == 0) return p;
        p = json_skip_val(p);
        if (!p) return NULL;
    }
    return NULL;
}

static int json_get_str(const char *obj, const char *key, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    out[0] = '\0';
    const char *v = json_find_key(obj, key);
    return v ? json_decode_str(v, out, out_sz) : 0;
}

static int json_get_obj(const char *obj, const char *key, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    out[0] = '\0';
    const char *v = json_find_key(obj, key);
    if (!v || *v != '{') return 0;
    const char *end = json_skip_val(v);
    if (!end || end <= v) return 0;
    size_t n = (size_t)(end - v);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, v, n);
    out[n] = '\0';
    return 1;
}

static long long json_get_i64(const char *obj, const char *key, long long dflt) {
    const char *v = json_find_key(obj, key);
    if (!v) return dflt;
    if (*v == '"') v++;
    char *end = NULL;
    long long n = strtoll(v, &end, 10);
    return end == v ? dflt : n;
}

static int json_get_bool(const char *obj, const char *key, int dflt) {
    const char *v = json_find_key(obj, key);
    if (!v) return dflt;
    if (strncmp(v, "true", 4) == 0) return 1;
    if (strncmp(v, "false", 5) == 0) return 0;
    return dflt;
}

/* Iterate objects inside a JSON array; *cur starts at '[' (or after previous object).
 * Copies next `{...}` into out and advances *cur. Returns 1 if an object was read, 0 at end. */
static int json_next_array_obj(const char **cur, char *out, size_t out_sz) {
    const char *p = *cur;
    if (!p || !out || out_sz == 0) return 0;
    out[0] = '\0';
    while (*p && *p != '{' && *p != ']') {
        if (*p == '"') {
            p = json_skip_str(p);
            if (!p) return 0;
            continue;
        }
        p++;
    }
    if (*p != '{') {
        *cur = p;
        return 0;
    }
    const char *end = json_skip_val(p);
    if (!end || end <= p) {
        *cur = p + strlen(p);
        return 0;
    }
    size_t n = (size_t)(end - p);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    *cur = end;
    return 1;
}

/* Typed value extractors for both /api/getData ({"value":{...}}) and pollQueue itemValue ({...}) */
static int extract_str_val(const char *json, char *out, size_t out_sz) {
    char sub[512];
    if (json_get_obj(json, "value", sub, sizeof(sub)) && json_get_str(sub, "string_", out, out_sz)) return 1;
    if (json_get_obj(json, "defaultValue", sub, sizeof(sub)) && json_get_str(sub, "string_", out, out_sz)) return 1;
    return json_get_str(json, "string_", out, out_sz);
}

static long long extract_i32_val(const char *json, long long dflt) {
    char sub[256];
    if (json_get_obj(json, "value", sub, sizeof(sub))) {
        long long v = json_get_i64(sub, "i32_", dflt);
        if (v != dflt || json_find_key(sub, "i32_") != NULL) return v;
    }
    return json_get_i64(json, "i32_", dflt);
}

static long long extract_i64_val(const char *json, long long dflt) {
    char sub[256];
    if (json_get_obj(json, "value", sub, sizeof(sub))) {
        long long v = json_get_i64(sub, "i64_", dflt);
        if (v != dflt || json_find_key(sub, "i64_") != NULL) return v;
    }
    return json_get_i64(json, "i64_", dflt);
}

static int extract_bool_val(const char *json, int dflt) {
    char sub[256];
    if (json_get_obj(json, "value", sub, sizeof(sub))) {
        int b = json_get_bool(sub, "bool_", -1);
        if (b >= 0) return b;
    }
    return json_get_bool(json, "bool_", dflt);
}

/* ---- HTTPS client over BearSSL (self-signed cert, keep-alive, chunked) ---- */

static void fconn_init(fosi_conn_t *c, int timeout_ms) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->timeout_ms = timeout_ms;
}

static void fconn_close(fosi_conn_t *c) {
    if (c->fd < 0) return;
    if (c->tc) tls_close(c->tc);
    else close(c->fd);
    c->fd = -1;
}

static void fconn_free(fosi_conn_t *c) {
    fconn_close(c);
    free(c->tc);
    c->tc = NULL;
    memset(&c->sess, 0, sizeof(c->sess));
}

static int fconn_resolve(fosi_conn_t *c, const char *host) {
    uint64_t now = plg_mono_ms();
    if (now < c->dns_until) return c->ip[0] ? 0 : -1;
    char ip[16];
    if (plg_lookup(host, ip, LOOKUP_MS) == 0) {
        snprintf(c->ip, sizeof(c->ip), "%s", ip);
        c->dns_until = now + DNS_MAX_AGE_MS;
        c->dns_failed = 0;
    } else {
        if (!c->dns_failed) printf("[-] " ID ": %s: no address found%s\n", host, c->ip[0] ? ", keeping the last one" : "");
        c->dns_failed = 1;
        c->dns_until = now + LOOKUP_RETRY_MS;
    }
    return c->ip[0] ? 0 : -1;
}

static void fconn_set_timeout(int fd, int timeout_ms) {
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int fconn_open(fosi_conn_t *c, const char *host, int port, int timeout_ms) {
    int fd = fconn_resolve(c, host) == 0 ? plg_tcp_connect(c->ip, port, timeout_ms) : -1;
    if (fd >= 0) {
        if (!c->tc && !(c->tc = calloc(1, sizeof(*c->tc)))) {
            close(fd);
            fd = -1;
        } else if (tls_open_session(c->tc, fd, NULL, &c->sess) != 0) {
            fd = -1; /* tls_open_session closed it */
        }
    }
    c->conn_fail_at = fd < 0 ? plg_mono_ms() : 0;
    if (fd < 0) return -1;
    c->fd = fd;
    return 0;
}

static int fconn_read(fosi_conn_t *c, char *buf, size_t len) {
    return br_sslio_read(&c->tc->ioc, buf, len);
}

/* Decode chunked transfer encoding: 1 complete, 0 incomplete, -1 malformed */
static int unchunk(const char *raw, size_t n, char *out, size_t out_sz) {
    size_t i = 0, o = 0;
    out[0] = '\0';
    for (;;) {
        const char *nl = memmem(raw + i, n - i, "\r\n", 2);
        if (!nl) return 0;
        size_t j = i;
        unsigned long sz = 0;
        for (int v; raw + j < nl && (v = hex_val(raw[j])) >= 0; j++) {
            if (sz > 0xFFFFFFF) return -1;
            sz = sz * 16 + (unsigned long)v;
        }
        if (j == i) return -1;
        while (raw + j < nl && (raw[j] == ' ' || raw[j] == '\t')) j++;
        if (raw + j < nl && raw[j] != ';') return -1;
        i = (size_t)(nl - raw) + 2;
        if (sz == 0) {
            for (;;) {
                const char *t = memmem(raw + i, n - i, "\r\n", 2);
                if (!t) return 0;
                if (t == raw + i) return 1;
                i = (size_t)(t - raw) + 2;
            }
        }
        if (sz > n || n - i < sz + 2) return sz > RESP_SZ ? -1 : 0;
        for (size_t k = 0; k < sz; k++)
            if (o + 1 < out_sz) out[o++] = raw[i + k];
        out[o] = '\0';
        i += sz;
        if (raw[i] != '\r' || raw[i + 1] != '\n') return -1;
        i += 2;
    }
}

static int fconn_read_response(fosi_conn_t *c, char *resp, size_t resp_sz, int *keep, int *answered) {
    char hdr[2048];
    size_t h = 0;
    char *end = NULL;
    *keep = 0;
    *answered = 0;
    if (resp && resp_sz) resp[0] = '\0';
    while (!end) {
        if (h + 1 >= sizeof(hdr)) return -1;
        int n = fconn_read(c, hdr + h, sizeof(hdr) - 1 - h);
        if (n <= 0) return -1;
        *answered = 1;
        h += (size_t)n;
        hdr[h] = '\0';
        end = strstr(hdr, "\r\n\r\n");
    }
    if (strncmp(hdr, "HTTP/1.", 7) != 0) return -1;
    int code = atoi(hdr + 9);
    long clen = -1;
    int close_after = strncmp(hdr, "HTTP/1.0", 8) == 0;
    int chunked = 0;
    for (char *line = strstr(hdr, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
        const char *l = line + 2;
        const char *eol = strstr(l, "\r\n");
        if (!eol) break;
        if (plg_prefix(l, "Content-Length:")) {
            clen = strtol(l + 15, NULL, 10);
        } else if (plg_prefix(l, "Connection:")) {
            const char *cl = strcasestr(l, "close");
            if (cl && cl < eol) close_after = 1;
        } else if (plg_prefix(l, "Transfer-Encoding:")) {
            const char *ch = strcasestr(l, "chunked");
            if (ch && ch < eol) chunked = 1;
            else close_after = 1;
            clen = -1;
        }
    }
    if (chunked) {
        char *raw = malloc(RESP_SZ + 2048);
        if (!raw) return -1;
        size_t cap = RESP_SZ + 2048;
        size_t rn = h - (size_t)(end + 4 - hdr);
        if (rn > cap) { free(raw); return -1; }
        memcpy(raw, end + 4, rn);
        int st;
        while ((st = unchunk(raw, rn, resp, resp_sz)) == 0) {
            if (rn == cap) { free(raw); return -1; }
            int n = fconn_read(c, raw + rn, cap - rn);
            if (n <= 0) { free(raw); return -1; }
            rn += (size_t)n;
        }
        free(raw);
        if (st < 0) return -1;
        *keep = !close_after;
        return code;
    }
    size_t got = h - (size_t)(end + 4 - hdr), r = 0;
    for (size_t i = 0; i < got; i++)
        if (resp && r + 1 < resp_sz) resp[r++] = end[4 + i];
    char buf[1024];
    while (clen < 0 || (long)got < clen) {
        size_t want = clen < 0 ? sizeof(buf)
                    : (size_t)(clen - (long)got) < sizeof(buf) ? (size_t)(clen - (long)got) : sizeof(buf);
        int n = fconn_read(c, buf, want);
        if (n <= 0) {
            if (clen >= 0) return -1;
            break;
        }
        for (int i = 0; i < n; i++)
            if (resp && r + 1 < resp_sz) resp[r++] = buf[i];
        got += (size_t)n;
    }
    if (resp && resp_sz) resp[r] = '\0';
    *keep = clen >= 0 && !close_after;
    return code;
}

/* HTTPS request with optional poll-fd registration (for instant shutdown on SIGTERM/stop).
 * Returns HTTP status code, or -1 on transport failure. */
static int fosi_request(fosi_conn_t *c, const char *host, int port, const char *method,
                        const char *target, const char *body, int timeout_ms,
                        fdev_t *cancel_dev, char *resp, size_t resp_sz) {
    char req[2560];
    size_t blen = body ? strlen(body) : 0;
    int n;
    if (body) {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                     "Content-Type: application/json\r\nContent-Length: %u\r\n"
                     "Connection: keep-alive\r\n\r\n%s",
                     method, target, host, port, (unsigned)blen, body);
    } else {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                     "Connection: keep-alive\r\n\r\n",
                     method, target, host, port);
    }
    if (n <= 0 || (size_t)n >= sizeof(req)) return -1;
    if (c->fd >= 0 && plg_mono_ms() - c->last_use > KEEPALIVE_MS) fconn_close(c);

    for (int attempt = 0; attempt < 2; attempt++) {
        int reused = c->fd >= 0;
        if (!reused && fconn_open(c, host, port, timeout_ms) != 0) return -1;
        fconn_set_timeout(c->fd, timeout_ms);
        if (cancel_dev) {
            pthread_mutex_lock(&cancel_dev->mu);
            cancel_dev->poll_active_fd = c->fd;
            int stopping = cancel_dev->thread_stop || !plg_running;
            pthread_mutex_unlock(&cancel_dev->mu);
            if (stopping) {
                fconn_close(c);
                pthread_mutex_lock(&cancel_dev->mu);
                cancel_dev->poll_active_fd = -1;
                pthread_mutex_unlock(&cancel_dev->mu);
                return -1;
            }
        }
        int keep = 0, code = -1, got = 0, timed_out = 0;
        int wrote = tls_write(c->tc, req, (size_t)n) == 0;
        if (wrote) {
            errno = 0;
            code = fconn_read_response(c, resp, resp_sz, &keep, &got);
            timed_out = code < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        if (cancel_dev) {
            pthread_mutex_lock(&cancel_dev->mu);
            cancel_dev->poll_active_fd = -1;
            pthread_mutex_unlock(&cancel_dev->mu);
        }
        c->last_use = plg_mono_ms();
        if (code < 0 || !keep) fconn_close(c);
        if (code >= 0) return code;
        if (!reused || (wrote && (got || timed_out))) return -1;
    }
    return -1;
}

static int fosi_get_data(fosi_conn_t *c, const char *host, int port, const char *path,
                         const char *roles, fdev_t *cancel_dev, char *resp, size_t resp_sz) {
    char ep[256], er[64], url[512];
    url_encode(path, ep, sizeof(ep));
    url_encode(roles, er, sizeof(er));
    snprintf(url, sizeof(url), "/api/getData?path=%s&roles=%s&type=structure", ep, er);
    return fosi_request(c, host, port, "GET", url, NULL, FOSI_TIMEOUT_MS, cancel_dev, resp, resp_sz);
}

static int fosi_set_data(fosi_conn_t *c, const char *host, int port, const char *path,
                         const char *role, const char *value_json) {
    char ep[192], er[64], body[512], resp[512];
    plg_json_escape(path, ep, sizeof(ep));
    plg_json_escape(role, er, sizeof(er));
    int n = snprintf(body, sizeof(body),
                     "{\"path\":\"%s\",\"role\":\"%s\",\"value\":%s,\"platform\":\"ios\"}",
                     ep, er, value_json);
    if (n <= 0 || (size_t)n >= sizeof(body)) return -1;
    int code = fosi_request(c, host, port, "POST", "/api/setData", body, FOSI_TIMEOUT_MS, NULL, resp, sizeof(resp));
    return code >= 200 && code < 300 ? 0 : -1;
}

static int fosi_get_rows(fosi_conn_t *c, const char *host, int port, const char *path,
                         char *resp, size_t resp_sz) {
    char ep[192], url[384];
    url_encode(path, ep, sizeof(ep));
    snprintf(url, sizeof(url), "/api/getRows?path=%s&roles=%%40all&from=0&to=30&type=structure", ep);
    return fosi_request(c, host, port, "GET", url, NULL, FOSI_TIMEOUT_MS, NULL, resp, resp_sz);
}

/* ---- State parsing (called with d->mu held) ---- */

static const char *map_service_id(const char *sid) {
    if (!sid || !sid[0]) return NULL;
    if (plg_streq(sid, "spotify")) return "Spotify";
    if (plg_streq(sid, "airplay")) return "AirPlay";
    if (plg_streq(sid, "googlecast") || plg_streq(sid, "googlecastlite") || plg_streq(sid, "cast")) return "Google Cast";
    if (plg_streq(sid, "hdmi")) return "HDMI In";
    if (plg_streq(sid, "spdifin") || plg_streq(sid, "optical")) return "Optical In";
    if (plg_streq(sid, "aux") || plg_streq(sid, "linein")) return "Line In";
    if (plg_streq(sid, "bluetooth") || plg_streq(sid, "shortBluetooth")) return "Bluetooth";
    if (plg_streq(sid, "tidal")) return "TIDAL";
    if (plg_streq(sid, "roon")) return "Roon";
    if (plg_streq(sid, "upnp") || plg_streq(sid, "dlna")) return "UPnP";
    return sid;
}

/* Parse player:player/data/value (from either getData or pollQueue itemValue). Returns 1 if changed. */
static int apply_player_state_locked(fdev_t *d, const char *json) {
    char val[RESP_SZ / 2], pld[RESP_SZ / 2];
    const char *src = json;
    if (json_get_obj(src, "value", val, sizeof(val))) src = val;
    if (json_get_obj(src, "playLogicData", pld, sizeof(pld))) src = pld;

    char state_str[32] = "";
    json_get_str(src, "state", state_str, sizeof(state_str));
    int ps = FOSI_PLAY_STOPPED;
    const char *playing = "idle";
    if (plg_streq(state_str, "playing")) {
        ps = FOSI_PLAY_PLAYING;
        playing = "playing";
    } else if (plg_streq(state_str, "transitioning")) {
        ps = FOSI_PLAY_TRANSITIONING;
        playing = "playing";
    } else if (plg_streq(state_str, "paused")) {
        ps = FOSI_PLAY_PAUSED;
        playing = "paused";
    } else if (state_str[0]) {
        ps = FOSI_PLAY_STOPPED;
        playing = "idle";
    }

    char tr[4096], md[3072], meta[2048], st_obj[512];
    char title_raw[256] = "", artist_raw[256] = "", album_raw[256] = "";
    char svc_name[64] = "", svc_id[64] = "";
    int is_live = 0;
    long long dur_ms = 0;

    if (json_get_obj(src, "status", st_obj, sizeof(st_obj))) {
        dur_ms = json_get_i64(st_obj, "duration", 0);
        if (dur_ms < 0) dur_ms = 0;
    }
    if (json_get_obj(src, "trackRoles", tr, sizeof(tr))) {
        json_get_str(tr, "title", title_raw, sizeof(title_raw));
        if (json_get_obj(tr, "mediaData", md, sizeof(md)) &&
            json_get_obj(md, "metaData", meta, sizeof(meta))) {
            if (!title_raw[0]) json_get_str(meta, "title", title_raw, sizeof(title_raw));
            json_get_str(meta, "artist", artist_raw, sizeof(artist_raw));
            json_get_str(meta, "album", album_raw, sizeof(album_raw));
            json_get_str(meta, "serviceName", svc_name, sizeof(svc_name));
            json_get_str(meta, "serviceID", svc_id, sizeof(svc_id));
            is_live = json_get_bool(meta, "live", 0);
        }
    }

    char title[sizeof(d->title)], artist[sizeof(d->artist)], album[sizeof(d->album)];
    hub_media_text(title_raw, title, sizeof(title));
    hub_media_text(artist_raw, artist, sizeof(artist));
    hub_media_text(album_raw, album, sizeof(album));

    char app[sizeof(d->app)] = "";
    const char *src_label = svc_name[0] ? svc_name : map_service_id(svc_id);
    if (src_label && src_label[0]) snprintf(app, sizeof(app), "%.*s", (int)(sizeof(app) - 1), src_label);

    int changed = (d->play_state != ps || d->playing != playing ||
                   strcmp(d->app, app) != 0 || strcmp(d->title, title) != 0 ||
                   strcmp(d->artist, artist) != 0 || strcmp(d->album, album) != 0 ||
                   d->duration_ms != dur_ms || d->is_live != is_live);

    d->play_state = ps;
    d->playing = playing;
    snprintf(d->app, sizeof(d->app), "%s", app);
    snprintf(d->title, sizeof(d->title), "%s", title);
    snprintf(d->artist, sizeof(d->artist), "%s", artist);
    snprintf(d->album, sizeof(d->album), "%s", album);
    d->duration_ms = dur_ms;
    d->is_live = is_live;
    if (ps == FOSI_PLAY_STOPPED || dur_ms <= 0 || is_live) {
        d->elapsed_ms = -1;
    }
    d->status_at = plg_mono_ms();
    return changed;
}

static int apply_power_state_locked(fdev_t *d, const char *json) {
    char val[512], pt[256], target[32] = "";
    const char *src = json;
    if (json_get_obj(src, "value", val, sizeof(val))) src = val;
    if (json_get_obj(src, "powerTarget", pt, sizeof(pt))) src = pt;
    json_get_str(src, "target", target, sizeof(target));
    if (!target[0]) return 0;
    int pwr = plg_streq(target, "networkStandby") ? 0 : 1;
    int changed = (d->power_on != pwr);
    d->power_on = pwr;
    d->status_at = plg_mono_ms();
    return changed;
}

static int apply_play_time_locked(fdev_t *d, long long ms) {
    if (ms < 0) return 0;
    uint64_t now = plg_mono_ms();
    int changed = 0;
    if (d->elapsed_ms < 0) {
        changed = 1;
    } else {
        long long expect = d->elapsed_ms + (d->playing && strcmp(d->playing, "playing") == 0
                                            ? (long long)(now - d->elapsed_at) : 0);
        if (ms > expect + 2000 || ms < expect - 2000) changed = 1;
    }
    d->elapsed_ms = ms;
    d->elapsed_at = now;
    return changed;
}

/* ---- Background event-queue poll thread ---- */

static const char *const s_sub_paths[] = {
    PATH_PLAYER_STATE,
    PATH_VOLUME,
    PATH_PLAYER_CONTROL,
    PATH_PLAY_TIME,
    PATH_PLAY_MODE,
    PATH_MUTE,
    PATH_POWER,
    PATH_DEVICE_NAME,
    PATH_FEATURES,
    PATH_BRIGHTNESS,
    PATH_AUDIO_ANALOG,
    PATH_AUDIO_OPTICAL,
    NULL,
};

static int poll_should_stop(fdev_t *d) {
    if (!plg_running) return 1;
    pthread_mutex_lock(&d->mu);
    int stop = d->thread_stop;
    pthread_mutex_unlock(&d->mu);
    return stop;
}

static void sleep_interruptible(fdev_t *d, int total_ms) {
    uint64_t until = plg_mono_ms() + (uint64_t)total_ms;
    while (!poll_should_stop(d)) {
        uint64_t now = plg_mono_ms();
        if (now >= until) break;
        uint64_t rem = until - now;
        if (rem > 50) rem = 50;
        struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)(rem * 1000000ULL)};
        nanosleep(&ts, NULL);
    }
}

/* Initial full state fetch (all 7 paths from faiz-m/ha_fosi_s3). Returns 0 if at least one succeeded. */
static int poll_fetch_full_state(fdev_t *d, fosi_conn_t *c, const char *host, int port) {
    char *resp = malloc(RESP_SZ);
    if (!resp) return -1;
    int any_ok = 0;
    int changed = 0;

    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_PLAYER_STATE, "value", d, resp, RESP_SZ) == 200) {
        any_ok = 1;
        pthread_mutex_lock(&d->mu);
        changed |= apply_player_state_locked(d, resp);
        pthread_mutex_unlock(&d->mu);
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_VOLUME, "@all", d, resp, RESP_SZ) == 200) {
        long long v = extract_i32_val(resp, -1);
        if (v >= 0 && v <= 100) {
            any_ok = 1;
            pthread_mutex_lock(&d->mu);
            if (d->volume != (int)v) { d->volume = (int)v; changed = 1; }
            pthread_mutex_unlock(&d->mu);
        }
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_MUTE, "value", d, resp, RESP_SZ) == 200) {
        int m = extract_bool_val(resp, -1);
        if (m >= 0) {
            any_ok = 1;
            pthread_mutex_lock(&d->mu);
            if (d->muted != m) { d->muted = m; changed = 1; }
            pthread_mutex_unlock(&d->mu);
        }
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_POWER, "@all", d, resp, RESP_SZ) == 200) {
        any_ok = 1;
        pthread_mutex_lock(&d->mu);
        changed |= apply_power_state_locked(d, resp);
        pthread_mutex_unlock(&d->mu);
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_PLAY_TIME, "value", d, resp, RESP_SZ) == 200) {
        long long pt = extract_i64_val(resp, -1);
        if (pt >= 0) {
            any_ok = 1;
            pthread_mutex_lock(&d->mu);
            changed |= apply_play_time_locked(d, pt);
            pthread_mutex_unlock(&d->mu);
        }
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_BRIGHTNESS, "value", d, resp, RESP_SZ) == 200) {
        long long b = extract_i32_val(resp, -1);
        if (b >= 0 && b <= 100) {
            any_ok = 1;
            pthread_mutex_lock(&d->mu);
            d->brightness = (int)b;
            pthread_mutex_unlock(&d->mu);
        }
    }
    if (!poll_should_stop(d) && fosi_get_data(c, host, port, PATH_AUDIO_OPTICAL, "@all", d, resp, RESP_SZ) == 200) {
        int pref = json_get_bool(resp, "preferred", -1);
        if (pref >= 0) {
            any_ok = 1;
            pthread_mutex_lock(&d->mu);
            d->optical_out = pref;
            pthread_mutex_unlock(&d->mu);
        }
    }

    free(resp);
    if (any_ok) {
        pthread_mutex_lock(&d->mu);
        int was_av = d->available, was_known = d->known;
        d->available = 1;
        d->known = 1;
        d->status_at = plg_mono_ms();
        pthread_mutex_unlock(&d->mu);
        if (!was_av || !was_known || changed) wake_main();
        return 0;
    }
    return -1;
}

static int poll_subscribe(fdev_t *d, fosi_conn_t *c, const char *host, int port,
                          char *queue_id, size_t qsz) {
    char body[2048], resp[512];
    size_t pos = 0;
    pos += (size_t)snprintf(body + pos, sizeof(body) - pos, "{\"queueId\":\"\",\"subscribe\":[");
    for (int i = 0; s_sub_paths[i] && pos + 96 < sizeof(body); i++) {
        pos += (size_t)snprintf(body + pos, sizeof(body) - pos, "%s{\"path\":\"%s\",\"type\":\"itemWithValue\"}",
                                i ? "," : "", s_sub_paths[i]);
    }
    pos += (size_t)snprintf(body + pos, sizeof(body) - pos, "],\"unsubscribe\":[]}");
    int code = fosi_request(c, host, port, "POST", "/api/event/modifyQueue", body,
                            FOSI_TIMEOUT_MS, d, resp, sizeof(resp));
    if (code < 200 || code >= 300) return -1;
    queue_id[0] = '\0';
    const char *p = resp;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '"') {
        json_decode_str(p, queue_id, qsz);
    } else if (*p == '{') {
        json_get_str(p, "queueId", queue_id, qsz);
    }
    return queue_id[0] ? 0 : -1;
}

static void poll_process_events(fdev_t *d, const char *resp, int *n_events_out) {
    const char *p = resp;
    while (*p && isspace((unsigned char)*p)) p++;
    *n_events_out = 0;
    if (*p != '[') return;
    p++;

    char *ev = malloc(RESP_SZ / 2);
    char *iv = malloc(RESP_SZ / 2);
    if (!ev || !iv) {
        free(ev);
        free(iv);
        return;
    }

    int changed = 0;
    while (json_next_array_obj(&p, ev, RESP_SZ / 2)) {
        (*n_events_out)++;
        char path[96];
        if (!json_get_str(ev, "path", path, sizeof(path))) continue;
        if (!json_get_obj(ev, "itemValue", iv, RESP_SZ / 2)) continue;

        pthread_mutex_lock(&d->mu);
        if (strcmp(path, PATH_PLAYER_STATE) == 0) {
            changed |= apply_player_state_locked(d, iv);
        } else if (strcmp(path, PATH_VOLUME) == 0) {
            long long v = extract_i32_val(iv, -1);
            if (v >= 0 && v <= 100 && d->volume != (int)v) {
                d->volume = (int)v;
                changed = 1;
            }
        } else if (strcmp(path, PATH_MUTE) == 0) {
            int m = extract_bool_val(iv, -1);
            if (m >= 0 && d->muted != m) {
                d->muted = m;
                changed = 1;
            }
        } else if (strcmp(path, PATH_POWER) == 0) {
            changed |= apply_power_state_locked(d, iv);
        } else if (strcmp(path, PATH_PLAY_TIME) == 0) {
            long long pt = extract_i64_val(iv, -1);
            if (pt >= 0) changed |= apply_play_time_locked(d, pt);
        } else if (strcmp(path, PATH_BRIGHTNESS) == 0) {
            long long b = extract_i32_val(iv, -1);
            if (b >= 0 && b <= 100) d->brightness = (int)b;
        } else if (strcmp(path, PATH_AUDIO_OPTICAL) == 0) {
            int pref = json_get_bool(iv, "preferred", -1);
            if (pref >= 0) d->optical_out = pref;
        } else if (strcmp(path, PATH_AUDIO_ANALOG) == 0) {
            int pref = json_get_bool(iv, "preferred", -1);
            if (pref >= 0) d->optical_out = !pref;
        }
        d->status_at = plg_mono_ms();
        pthread_mutex_unlock(&d->mu);
    }

    free(ev);
    free(iv);
    if (changed) wake_main();
}

static void *poll_thread_fn(void *arg) {
    fdev_t *d = (fdev_t *)arg;
    char host[64];
    int port;
    pthread_mutex_lock(&d->mu);
    snprintf(host, sizeof(host), "%s", d->poll_host);
    port = d->poll_port;
    pthread_mutex_unlock(&d->mu);

    fosi_conn_t conn;
    fconn_init(&conn, FOSI_TIMEOUT_MS);
    char *resp = malloc(RESP_SZ);
    if (!resp) return NULL;

    char queue_id[128] = "";

    while (!poll_should_stop(d)) {
        if (!queue_id[0]) {
            if (poll_fetch_full_state(d, &conn, host, port) != 0 ||
                poll_subscribe(d, &conn, host, port, queue_id, sizeof(queue_id)) != 0) {
                fconn_close(&conn);
                queue_id[0] = '\0';
                pthread_mutex_lock(&d->mu);
                int was_av = d->available, was_known = d->known;
                d->available = 0;
                d->known = 1;
                d->poll_subscribed = 0;
                pthread_mutex_unlock(&d->mu);
                if (was_av || !was_known) {
                    printf("[-] " ID ": %s poll lost, retrying in %d ms\n", host, POLL_RETRY_MS);
                    wake_main();
                }
                sleep_interruptible(d, POLL_RETRY_MS);
                continue;
            }
            pthread_mutex_lock(&d->mu);
            d->poll_subscribed = 1;
            pthread_mutex_unlock(&d->mu);
            printf("[*] " ID ": %s subscribed to event queue\n", host);
        }

        char eq[256], url[384];
        url_encode(queue_id, eq, sizeof(eq));
        snprintf(url, sizeof(url), "/api/event/pollQueue?queueId=%s&timeout=%d", eq, POLL_TIMEOUT_MS);

        uint64_t t0 = plg_mono_ms();
        int code = fosi_request(&conn, host, port, "GET", url, NULL,
                                POLL_TIMEOUT_MS + 2500, d, resp, RESP_SZ);
        if (poll_should_stop(d)) break;

        if (code == 200) {
            const char *p = resp;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '[') {
                int n_events = 0;
                poll_process_events(d, resp, &n_events);
                pthread_mutex_lock(&d->mu);
                int was_av = d->available;
                d->available = 1;
                d->known = 1;
                pthread_mutex_unlock(&d->mu);
                if (!was_av) wake_main();
                if (n_events == 0) {
                    uint64_t elapsed = plg_mono_ms() - t0;
                    if (elapsed < POLL_MIN_INTERVAL_MS) {
                        sleep_interruptible(d, (int)(POLL_MIN_INTERVAL_MS - elapsed));
                    }
                }
                continue;
            }
        }

        /* Connection dropped, non-200, or stale queue after reboot: back off & recover */
        fconn_close(&conn);
        queue_id[0] = '\0';
        pthread_mutex_lock(&d->mu);
        int was_av = d->available;
        d->available = 0;
        d->known = 1;
        d->poll_subscribed = 0;
        pthread_mutex_unlock(&d->mu);
        if (was_av) {
            printf("[-] " ID ": %s poll connection lost, retrying in %d ms\n", host, POLL_RETRY_MS);
            wake_main();
        }
        sleep_interruptible(d, POLL_RETRY_MS);
    }

    fconn_free(&conn);
    free(resp);
    return NULL;
}

static void start_poll_thread(fdev_t *d) {
    if (d->thread_running) return;
    pthread_mutex_lock(&d->mu);
    d->thread_stop = 0;
    d->poll_subscribed = 0;
    d->poll_active_fd = -1;
    snprintf(d->poll_host, sizeof(d->poll_host), "%s", d->host);
    d->poll_port = d->port;
    pthread_mutex_unlock(&d->mu);
    if (pthread_create(&d->poll_thread, NULL, poll_thread_fn, d) == 0) {
        d->thread_running = 1;
    }
}

static void stop_poll_thread(fdev_t *d) {
    if (!d->thread_running) return;
    pthread_mutex_lock(&d->mu);
    d->thread_stop = 1;
    int fd = d->poll_active_fd;
    pthread_mutex_unlock(&d->mu);
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    pthread_join(d->poll_thread, NULL);
    d->thread_running = 0;
    pthread_mutex_lock(&d->mu);
    d->poll_subscribed = 0;
    d->poll_active_fd = -1;
    pthread_mutex_unlock(&d->mu);
}

/* ---- Hub state reporting ---- */

static void report_states(int fd) {
    int left = 0;
    for (int i = 0; i < s_ndevs; i++) {
        pthread_mutex_lock(&s_devs[i].mu);
        left += s_devs[i].report && s_devs[i].known;
        pthread_mutex_unlock(&s_devs[i].mu);
    }
    for (int i = 0; i < s_ndevs; i++) {
        fdev_t *d = &s_devs[i];
        pthread_mutex_lock(&d->mu);
        if (!d->report || !d->known) {
            pthread_mutex_unlock(&d->mu);
            continue;
        }
        int av = d->available;
        const char *pwr = d->power_on == 0 ? "off" : "on";
        int vol = d->volume;
        int muted = d->muted;
        const char *playing = d->power_on == 0 ? "idle" : d->playing;
        char app[sizeof(d->app)], title[sizeof(d->title)], artist[sizeof(d->artist)], album[sizeof(d->album)];
        snprintf(app, sizeof(app), "%s", d->app);
        snprintf(title, sizeof(title), "%s", d->title);
        snprintf(artist, sizeof(artist), "%s", d->artist);
        snprintf(album, sizeof(album), "%s", d->album);
        int timed = av && d->power_on != 0 && playing && strcmp(playing, "idle") != 0 &&
                    d->duration_ms > 0 && !d->is_live && d->elapsed_ms >= 0;
        long el = -1, dur = -1;
        if (timed) {
            long long el_ms = d->elapsed_ms;
            if (strcmp(playing, "playing") == 0) el_ms += (long long)(plg_mono_ms() - d->elapsed_at);
            if (el_ms > d->duration_ms) el_ms = d->duration_ms;
            if (el_ms < 0) el_ms = 0;
            el = (long)(el_ms / 1000);
            dur = (long)(d->duration_ms / 1000);
        }
        pthread_mutex_unlock(&d->mu);

        hub_state_t st = {d->id, av, pwr, vol, muted, playing, app};
        left--;
        if (s_media == 1) {
            hub_state_add_media(&st, &(hub_media_t){title, artist, album, el, dur}, (size_t)left * 420);
        } else {
            hub_state_add(&st);
        }
    }
    hub_state_send(fd, ID);
    s_last_report_ms = plg_mono_ms();
    __atomic_store_n(&s_dirty, 0, __ATOMIC_RELEASE);
    s_reported = 1;
}

static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    int any = 0;
    for (int i = 0; i < s_ndevs; i++) any |= s_devs[i].report;
    int dirty = __atomic_load_n(&s_dirty, __ATOMIC_ACQUIRE);
    if ((dirty && since >= REPORT_GAP_MS) || ((any || s_reported) && since >= HEARTBEAT_MS)) {
        report_states(fd);
    }
}

/* ---- Devices & Inventory ---- */

static fdev_t *find_dev(const char *id) {
    for (int i = 0; i < s_ndevs; i++)
        if (strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    return NULL;
}

static void set_addr(fdev_t *d, const char *host, int port) {
    if (strcmp(d->host, host) == 0 && d->port == port) return;
    int was_running = d->thread_running;
    if (was_running) stop_poll_thread(d);
    fconn_free(&d->cmd_conn);
    fconn_init(&d->cmd_conn, FOSI_TIMEOUT_MS);
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    pthread_mutex_lock(&d->mu);
    d->known = d->available = 0;
    d->power_on = -1;
    d->volume = d->muted = d->brightness = d->optical_out = -1;
    d->play_state = FOSI_PLAY_UNKNOWN;
    d->playing = NULL;
    d->app[0] = d->title[0] = d->artist[0] = d->album[0] = '\0';
    d->elapsed_ms = -1;
    d->duration_ms = 0;
    d->is_live = 0;
    d->status_at = 0;
    pthread_mutex_unlock(&d->mu);
    if (was_running && d->report) start_poll_thread(d);
}

static fdev_t *add_dev(const char *id) {
    fdev_t *d = find_dev(id);
    if (d) return d;
    if (s_ndevs == MAX_DEVS) {
        for (int i = 0; i < s_ndevs && !d; i++)
            if (!s_devs[i].report) d = &s_devs[i];
        if (!d) return NULL;
        stop_poll_thread(d);
        fconn_free(&d->cmd_conn);
    } else {
        d = &s_devs[s_ndevs++];
        memset(d, 0, sizeof(*d));
        pthread_mutex_init(&d->mu, NULL);
        d->mu_init = 1;
    }
    snprintf(d->id, sizeof(d->id), "%s", id);
    d->host[0] = '\0';
    d->port = 0;
    d->report = 0;
    fconn_init(&d->cmd_conn, FOSI_TIMEOUT_MS);
    pthread_mutex_lock(&d->mu);
    d->known = d->available = 0;
    d->power_on = -1;
    d->volume = d->muted = d->brightness = d->optical_out = -1;
    d->play_state = FOSI_PLAY_UNKNOWN;
    d->playing = NULL;
    d->app[0] = d->title[0] = d->artist[0] = d->album[0] = '\0';
    d->elapsed_ms = -1;
    d->duration_ms = 0;
    d->is_live = 0;
    d->status_at = 0;
    d->poll_active_fd = -1;
    pthread_mutex_unlock(&d->mu);
    return d;
}

static int cfg_port(const char *cfg) {
    return (int)plg_json_num(cfg, "port", 443, 1, 65535);
}

static inv_t s_inv = {.fd = -1};
static struct {
    char id[64], host[64];
    int port;
} s_found[MAX_DEVS];
static int s_nfound, s_nover, s_nover_logged;

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    if (s_nfound == MAX_DEVS) {
        s_nover++;
        return;
    }
    plg_json_str(dev, "id", s_found[s_nfound].id, sizeof(s_found[0].id));
    plg_json_str(cfg, "host", s_found[s_nfound].host, sizeof(s_found[0].host));
    if (!s_found[s_nfound].host[0]) plg_json_str(cfg, "ip_address", s_found[s_nfound].host, sizeof(s_found[0].host));
    if (!s_found[s_nfound].id[0] || !s_found[s_nfound].host[0]) return;
    s_found[s_nfound].port = cfg_port(cfg);
    s_nfound++;
}

static void inv_done(void) {
    int before = 0, after = 0;
    for (int i = 0; i < s_ndevs; i++) {
        before += s_devs[i].report;
        s_devs[i].report = 0;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s_nfound; i++) {
            fdev_t *d = find_dev(s_found[i].id);
            if (pass == 0 ? !d : d != NULL) continue;
            if (!d && !(d = add_dev(s_found[i].id))) continue;
            set_addr(d, s_found[i].host, s_found[i].port);
            d->report = 1;
            start_poll_thread(d);
            after++;
        }
    }
    for (int i = 0; i < s_ndevs; i++) {
        if (!s_devs[i].report && s_devs[i].thread_running) stop_poll_thread(&s_devs[i]);
    }
    if (!s_inv_ok || before != after) {
        printf("[*] " ID ": reporting the state of %d device(s)\n", after);
        __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
    }
    if (s_nover && s_nover != s_nover_logged) {
        printf("[-] " ID ": %d more device(s) have the plugin as state source: not reported (%d at most)\n",
               s_nover, MAX_DEVS);
    }
    s_nover_logged = s_nover;
    s_inv_ok = 1;
}

/* ---- Commands ---- */

typedef struct {
    const char *name;
    const char *path;
} input_map_t;

static const input_map_t s_static_inputs[] = {
    {"InputHdmi",       "ui:/hdmi"},
    {"InputOptical",    "ui:/spdifin"},
    {"InputLineIn",     "ui:/aux"},
    {"InputBluetooth",  "ui:/shortBluetooth"},
    {"InputSpotify",    "ui:/spotify"},
    {"InputAirPlay",    "ui:/airplay"},
    {"InputGoogleCast", "ui:/googlecastlite"},
};

static const char *wake_input_path(const char *wake_input) {
    if (!wake_input || !wake_input[0] || plg_streq(wake_input, "optical")) return "ui:/spdifin";
    if (plg_streq(wake_input, "hdmi")) return "ui:/hdmi";
    if (plg_streq(wake_input, "line") || plg_streq(wake_input, "linein") ||
        plg_streq(wake_input, "line_in") || plg_streq(wake_input, "aux")) return "ui:/aux";
    if (plg_streq(wake_input, "bluetooth") || plg_streq(wake_input, "bt")) return "ui:/shortBluetooth";
    return "ui:/spdifin";
}

static int activate_path(fdev_t *d, const char *path) {
    return fosi_set_data(&d->cmd_conn, d->host, d->port, path, "activate",
                         "{\"type\":\"bool_\",\"bool_\":true}");
}

static int send_control(fdev_t *d, const char *ctrl) {
    char val[64];
    snprintf(val, sizeof(val), "{\"control\":\"%s\"}", ctrl);
    return fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_PLAYER_CONTROL, "activate", val);
}

static int refresh_volume(fdev_t *d) {
    char resp[512];
    if (fosi_get_data(&d->cmd_conn, d->host, d->port, PATH_VOLUME, "@all", NULL, resp, sizeof(resp)) != 200)
        return -1;
    long long v = extract_i32_val(resp, -1);
    if (v < 0 || v > 100) return -1;
    pthread_mutex_lock(&d->mu);
    d->volume = (int)v;
    d->status_at = plg_mono_ms();
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int refresh_mute(fdev_t *d) {
    char resp[512];
    if (fosi_get_data(&d->cmd_conn, d->host, d->port, PATH_MUTE, "value", NULL, resp, sizeof(resp)) != 200)
        return -1;
    int m = extract_bool_val(resp, -1);
    if (m < 0) return -1;
    pthread_mutex_lock(&d->mu);
    d->muted = m;
    d->status_at = plg_mono_ms();
    pthread_mutex_unlock(&d->mu);
    return 0;
}

static int refresh_player_state(fdev_t *d) {
    char *resp = malloc(RESP_SZ);
    if (!resp) return -1;
    int code = fosi_get_data(&d->cmd_conn, d->host, d->port, PATH_PLAYER_STATE, "value", NULL, resp, RESP_SZ);
    if (code == 200) {
        pthread_mutex_lock(&d->mu);
        apply_player_state_locked(d, resp);
        pthread_mutex_unlock(&d->mu);
    }
    free(resp);
    return code == 200 ? 0 : -1;
}

static int refresh_power(fdev_t *d) {
    char resp[1024];
    int code = fosi_get_data(&d->cmd_conn, d->host, d->port, PATH_POWER, "@all", NULL, resp, sizeof(resp));
    if (code == 200) {
        pthread_mutex_lock(&d->mu);
        apply_power_state_locked(d, resp);
        pthread_mutex_unlock(&d->mu);
    }
    return code == 200 ? 0 : -1;
}

static int cmd_volume_step(fdev_t *d, const plg_msg_t *m, const char *buf, int dir) {
    int max_vol = (int)plg_json_num(buf, "max_volume", 100, 0, 100);
    int step = (int)plg_json_num(buf, m->is_repeat ? "hold_step" : "volume_step", 2, 1, 20);
    pthread_mutex_lock(&d->mu);
    int cur = d->volume;
    int sub = d->poll_subscribed;
    uint64_t age = plg_mono_ms() - d->status_at;
    pthread_mutex_unlock(&d->mu);

    if (cur < 0 || (!m->is_repeat && !sub && age > VOLUME_FRESH_MS)) {
        if (refresh_volume(d) != 0) return -1;
        pthread_mutex_lock(&d->mu);
        cur = d->volume;
        pthread_mutex_unlock(&d->mu);
    }
    if (cur < 0) return -1;
    int v = cur + dir * step;
    if (dir > 0 && v > max_vol) v = cur > max_vol ? cur : max_vol;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v == cur) return 0;

    char val[64];
    snprintf(val, sizeof(val), "{\"type\":\"i32_\",\"i32_\":%d}", v);
    if (fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_VOLUME, "value", val) != 0) return -1;
    pthread_mutex_lock(&d->mu);
    d->volume = v;
    d->status_at = plg_mono_ms();
    int rep = d->report;
    pthread_mutex_unlock(&d->mu);
    if (rep) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
    return 0;
}

static int is_excluded_ui_path(const char *path) {
    return strcmp(path, PATH_AUDIO_ANALOG) == 0 ||
           strcmp(path, PATH_AUDIO_OPTICAL) == 0 ||
           strcmp(path, "ui:/custom/audioOutputModeHeader") == 0 ||
           strcmp(path, "ui:/deviceControl") == 0 ||
           strcmp(path, PATH_MUTE) == 0 ||
           strcmp(path, "player:micMute") == 0;
}

static int title_matches_dynamic(const char *title, const char *cmd) {
    if (plg_streq(cmd, "InputTidal")) return strcasestr(title, "tidal") != NULL;
    if (plg_streq(cmd, "InputRoon")) return strcasestr(title, "roon") != NULL;
    if (plg_streq(cmd, "InputUpnp")) return strcasestr(title, "upnp") != NULL || strcasestr(title, "dlna") != NULL;
    return 0;
}

/* Resolve a dynamic input (InputTidal, InputRoon, InputUpnp) via GET /api/getRows?path=ui: */
static int cmd_dynamic_input(fdev_t *d, const char *cmd, char *err, size_t err_sz) {
    char *resp = malloc(RESP_SZ);
    if (!resp) return -1;
    int code = fosi_get_rows(&d->cmd_conn, d->host, d->port, "ui:", resp, RESP_SZ);
    if (code != 200) {
        free(resp);
        snprintf(err, err_sz, "failed to read device inputs");
        return -1;
    }
    const char *rows = json_find_key(resp, "rows");
    if (!rows || *rows != '[') {
        free(resp);
        snprintf(err, err_sz, "no inputs listed by device");
        return -1;
    }
    const char *cur = rows + 1;
    char row[1024], found_path[192] = "";
    while (json_next_array_obj(&cur, row, sizeof(row))) {
        char title[128] = "", path[192] = "", rtype[32] = "";
        json_get_str(row, "title", title, sizeof(title));
        json_get_str(row, "path", path, sizeof(path));
        json_get_str(row, "type", rtype, sizeof(rtype));
        if (!title[0] || !path[0] || is_excluded_ui_path(path)) continue;
        if (rtype[0] && !plg_streq(rtype, "action") && !plg_streq(rtype, "container") && !plg_streq(rtype, "app"))
            continue;
        if (title_matches_dynamic(title, cmd)) {
            snprintf(found_path, sizeof(found_path), "%s", path);
            break;
        }
    }
    free(resp);
    if (!found_path[0]) {
        snprintf(err, err_sz, "input not available on device");
        return -1;
    }
    return activate_path(d, found_path);
}

/* Pairing "Check" button: probes productName, deviceName, and version over HTTPS */
static void check_pair(const plg_msg_t *m, const char *buf) {
    char resp[2048], name[96] = "", product[96] = "", version[64] = "";
    char msg[384], cfg[64] = "";
    if (!plg_host_name_ok(m->host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter the Fosi Audio S3's IP address or host name", "");
        return;
    }
    int given = (int)plg_json_num(buf, "port", 0, 1, 65535);
    int port = given ? given : 443;

    fosi_conn_t tmp;
    fconn_init(&tmp, FOSI_TIMEOUT_MS);

    int ok = 0;
    if (fosi_get_data(&tmp, m->host, port, PATH_PRODUCT_NAME, "@all", NULL, resp, sizeof(resp)) == 200 &&
        strchr(resp, '{')) {
        extract_str_val(resp, product, sizeof(product));
        if (product[0]) ok = 1;
    }
    if (ok || (tmp.ip[0] && !tmp.conn_fail_at)) {
        if (fosi_get_data(&tmp, m->host, port, PATH_DEVICE_NAME, "value", NULL, resp, sizeof(resp)) == 200 &&
            strchr(resp, '{')) {
            extract_str_val(resp, name, sizeof(name));
            if (name[0]) ok = 1;
        }
        if (ok && fosi_get_data(&tmp, m->host, port, PATH_VERSION, "@all", NULL, resp, sizeof(resp)) == 200 &&
            strchr(resp, '{')) {
            extract_str_val(resp, version, sizeof(version));
        }
    }
    int no_dns = !tmp.ip[0];
    fconn_free(&tmp);

    if (!ok) {
        if (no_dns) snprintf(msg, sizeof(msg), "No address found for %s", m->host);
        else snprintf(msg, sizeof(msg), "No Fosi Audio S3 API on %s (HTTPS port %d)", m->host, port);
        plg_status(ID, 0, "start_pair", "error", msg, "");
        return;
    }
    snprintf(msg, sizeof(msg), "Found %s (%s%s%s) on HTTPS port %d",
             name[0] ? name : product,
             product[0] ? product : "Fosi Audio S3",
             version[0] ? ", firmware " : "",
             version[0] ? version : "",
             port);
    if (given || port != 443) snprintf(cfg, sizeof(cfg), "\"port\": %d", port);
    plg_status(ID, 1, "start_pair", "done", msg, cfg);
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        check_pair(&m, buf);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) return;
    if (!plg_host_name_ok(m.host)) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "bad host");
        return;
    }
    fdev_t *d = add_dev(m.device_id[0] ? m.device_id : m.host);
    if (!d) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "too many devices");
        return;
    }
    set_addr(d, m.host, cfg_port(buf));

    const char *c = m.command;
    if (d->cmd_conn.conn_fail_at && plg_mono_ms() - d->cmd_conn.conn_fail_at < FAIL_FAST_MS) {
        if (m.is_release || m.is_repeat) return;
        printf("[-] " ID ": %s %s not sent: no connection %d ms ago\n",
               d->host, c, (int)(plg_mono_ms() - d->cmd_conn.conn_fail_at));
        plg_reply(fd, &m, 0, "offline");
        return;
    }

    int rc = -1, handled = 1;
    char err[96] = "";

    if (plg_streq(c, "VolumeUp") || plg_streq(c, "VolumeDown")) {
        if (m.is_release) return;
        rc = cmd_volume_step(d, &m, buf, plg_streq(c, "VolumeUp") ? 1 : -1);
        if (m.is_repeat) return;
    } else if (m.is_release || m.is_repeat) {
        return;
    } else if (plg_streq(c, "SetVolume")) {
        int max_vol = (int)plg_json_num(buf, "max_volume", 100, 0, 100);
        int v = m.value < 0 ? 0 : m.value > max_vol ? max_vol : (int)m.value;
        char val[64];
        snprintf(val, sizeof(val), "{\"type\":\"i32_\",\"i32_\":%d}", v);
        rc = fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_VOLUME, "value", val);
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            if (d->volume != v) {
                d->volume = v;
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "MuteOn") || plg_streq(c, "MuteOff")) {
        int mute = plg_streq(c, "MuteOn");
        rc = fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_MUTE, "value",
                           mute ? "{\"type\":\"bool_\",\"bool_\":true}" : "{\"type\":\"bool_\",\"bool_\":false}");
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            if (d->muted != mute) {
                d->muted = mute;
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "MuteToggle")) {
        pthread_mutex_lock(&d->mu);
        int muted = d->muted;
        int sub = d->poll_subscribed;
        uint64_t age = plg_mono_ms() - d->status_at;
        pthread_mutex_unlock(&d->mu);
        if (muted < 0 || (!sub && age > VOLUME_FRESH_MS)) {
            if (refresh_mute(d) == 0) {
                pthread_mutex_lock(&d->mu);
                muted = d->muted;
                pthread_mutex_unlock(&d->mu);
            }
        }
        if (muted >= 0) {
            int next_m = !muted;
            rc = fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_MUTE, "value",
                               next_m ? "{\"type\":\"bool_\",\"bool_\":true}" : "{\"type\":\"bool_\",\"bool_\":false}");
            if (rc == 0) {
                pthread_mutex_lock(&d->mu);
                d->muted = next_m;
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&d->mu);
            }
        }
    } else if (plg_streq(c, "PowerOn")) {
        /* Check current powermanager:target first so we never clobber the active input if already online */
        int rrc = refresh_power(d);
        pthread_mutex_lock(&d->mu);
        int pwr = d->power_on;
        pthread_mutex_unlock(&d->mu);
        if (rrc == 0 && pwr == 1) {
            rc = 0;
        } else {
            char wi[32];
            plg_json_str(buf, "wake_input", wi, sizeof(wi));
            rc = activate_path(d, wake_input_path(wi));
            if (rc == 0) {
                pthread_mutex_lock(&d->mu);
                d->power_on = 1;
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&d->mu);
            }
        }
    } else if (plg_streq(c, "PowerOff")) {
        /* Stop playback so the S3's idleTimer enters networkStandby (manual standby is BLE-only) */
        rc = send_control(d, "stop");
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            d->play_state = FOSI_PLAY_STOPPED;
            d->playing = "idle";
            if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "PlayPause")) {
        /* S3 uses "pause" as a play/pause toggle */
        rc = send_control(d, "pause");
    } else if (plg_streq(c, "Play")) {
        pthread_mutex_lock(&d->mu);
        int ps = d->play_state;
        int sub = d->poll_subscribed;
        uint64_t age = plg_mono_ms() - d->status_at;
        pthread_mutex_unlock(&d->mu);
        if (ps == FOSI_PLAY_UNKNOWN || (!sub && age > VOLUME_FRESH_MS)) {
            if (refresh_player_state(d) == 0) {
                pthread_mutex_lock(&d->mu);
                ps = d->play_state;
                pthread_mutex_unlock(&d->mu);
            }
        }
        if (ps == FOSI_PLAY_PLAYING || ps == FOSI_PLAY_TRANSITIONING) {
            rc = 0; /* already playing */
        } else if (ps != FOSI_PLAY_UNKNOWN) {
            rc = send_control(d, "pause");
            if (rc == 0) {
                pthread_mutex_lock(&d->mu);
                d->play_state = FOSI_PLAY_PLAYING;
                d->playing = "playing";
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&d->mu);
            }
        }
    } else if (plg_streq(c, "Pause")) {
        pthread_mutex_lock(&d->mu);
        int ps = d->play_state;
        int sub = d->poll_subscribed;
        uint64_t age = plg_mono_ms() - d->status_at;
        pthread_mutex_unlock(&d->mu);
        if (ps == FOSI_PLAY_UNKNOWN || (!sub && age > VOLUME_FRESH_MS)) {
            if (refresh_player_state(d) == 0) {
                pthread_mutex_lock(&d->mu);
                ps = d->play_state;
                pthread_mutex_unlock(&d->mu);
            }
        }
        if (ps == FOSI_PLAY_PAUSED || ps == FOSI_PLAY_STOPPED) {
            rc = 0; /* already paused or stopped */
        } else if (ps != FOSI_PLAY_UNKNOWN) {
            rc = send_control(d, "pause");
            if (rc == 0) {
                pthread_mutex_lock(&d->mu);
                d->play_state = FOSI_PLAY_PAUSED;
                d->playing = "paused";
                if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&d->mu);
            }
        }
    } else if (plg_streq(c, "Stop")) {
        rc = send_control(d, "stop");
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            d->play_state = FOSI_PLAY_STOPPED;
            d->playing = "idle";
            if (d->report) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "Next") || plg_streq(c, "SkipForward")) {
        rc = send_control(d, "next");
    } else if (plg_streq(c, "Previous") || plg_streq(c, "SkipBackward")) {
        rc = send_control(d, "previous");
    } else if (plg_streq(c, "OutputAnalog")) {
        rc = activate_path(d, PATH_AUDIO_ANALOG);
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            d->optical_out = 0;
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "OutputOptical")) {
        rc = activate_path(d, PATH_AUDIO_OPTICAL);
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            d->optical_out = 1;
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "SetBrightness")) {
        int b = m.value < 0 ? 0 : m.value > 100 ? 100 : (int)m.value;
        char val[64];
        snprintf(val, sizeof(val), "{\"type\":\"i32_\",\"i32_\":%d}", b);
        rc = fosi_set_data(&d->cmd_conn, d->host, d->port, PATH_BRIGHTNESS, "value", val);
        if (rc == 0) {
            pthread_mutex_lock(&d->mu);
            d->brightness = b;
            pthread_mutex_unlock(&d->mu);
        }
    } else if (plg_streq(c, "InputTidal") || plg_streq(c, "InputRoon") || plg_streq(c, "InputUpnp")) {
        rc = cmd_dynamic_input(d, c, err, sizeof(err));
    } else {
        handled = 0;
        for (size_t i = 0; i < sizeof(s_static_inputs) / sizeof(s_static_inputs[0]); i++) {
            if (plg_streq(c, s_static_inputs[i].name)) {
                handled = 1;
                rc = activate_path(d, s_static_inputs[i].path);
                break;
            }
        }
    }

    if (!handled) {
        printf("[-] " ID ": unknown command %s\n", c);
        plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    plg_reply(fd, &m, rc == 0, rc == 0 ? "" : err[0] ? err : "the device refused or did not answer");
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = plg_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (pipe(s_wake) == 0) {
        fcntl(s_wake[0], F_SETFL, O_NONBLOCK);
        fcntl(s_wake[1], F_SETFL, O_NONBLOCK);
    }

    char buf[4096];
    while (plg_running) {
        if (s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nfound = s_nover = 0;
            inv_start(&s_inv);
        }
        struct pollfd p[3] = {
            {.fd = fd, .events = POLLIN},
            {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT},
            {.fd = s_wake[0], .events = POLLIN},
        };
        int r = poll(p, 3, 250);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && (p[0].revents & POLLIN)) {
            ssize_t n;
            while (plg_running && (n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(fd, buf);
            }
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, r > 0 ? p[1].revents : 0, inv_device)) inv_done();
        if (r > 0 && (p[2].revents & POLLIN)) drain_wake();

        if (s_media < 0 && plg_mono_ms() >= s_media_next) {
            s_media = hub_capability("device_state_media");
            if (s_media < 0) s_media_next = plg_mono_ms() + 10000;
            else printf("[*] " ID ": %s\n", s_media ? "the Hub takes title, artist, album and time: reported"
                                                     : "the Hub has no media fields (firmware before 4.1.0): not reported");
            if (s_media == 1) __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
        }
        if (plg_running) flush_states(fd);
        for (int i = 0; i < s_ndevs; i++) {
            if (s_devs[i].cmd_conn.fd >= 0 && plg_mono_ms() - s_devs[i].cmd_conn.last_use > KEEPALIVE_MS) {
                fconn_close(&s_devs[i].cmd_conn);
            }
        }
    }

    for (int i = 0; i < s_ndevs; i++) {
        stop_poll_thread(&s_devs[i]);
        fconn_free(&s_devs[i].cmd_conn);
        if (s_devs[i].mu_init) pthread_mutex_destroy(&s_devs[i].mu);
    }
    if (s_wake[0] >= 0) close(s_wake[0]);
    if (s_wake[1] >= 0) close(s_wake[1]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
