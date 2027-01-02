/* Philips Hue plugin for Harmony-NG.
 *
 * Controls Hue lights and groups directly via the Hue Bridge CLIP v1 REST API over HTTPS
 * (port 443 via BearSSL with TOFU certificate pinning) or HTTP (e.g. port 80). Supports link-button
 * pairing (POST /api), light/group state control, inventory tracking via common/hub_devices.h,
 * state polling, and immediate inventory refresh on config_changed events.
 *
 * Privacy: never logs app_key or full authenticated URLs. */
#define PRIVATE_LOG
#include "plugin.h"
#include "tls.h"
#include "events.h"
#include "hub_devices.h"

#define ID "philips-hue"
#define MAX_DEVICES 16
#define RESP_MAX 16384
#define RAW_MAX 16384
#define KEY_MAX 128

#ifndef HTTP_TIMEOUT_MS
#define HTTP_TIMEOUT_MS 1500
#endif
#ifndef PAIR_TIMEOUT_MS
#define PAIR_TIMEOUT_MS 30000
#endif
#ifndef PAIR_POLL_MS
#define PAIR_POLL_MS 1500
#endif
#ifndef POLL_MS
#define POLL_MS 15000
#endif
#ifndef POLL_MAX_MS
#define POLL_MAX_MS 60000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 30000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif

#define HUE_ERR_NET -1
#define HUE_ERR_TLS -2
#define HUE_ERR_PIN -3

typedef struct {
    int used;
    int report;        /* 1 when stateSource == "plugin" */
    char id[64];
    char host[64];
    int port;
    int use_tls;
    int is_group;      /* 0 light, 1 group */
    char target_id[32];
    char app_key[KEY_MAX]; /* optional config override only; paired key lives on disk */
    int bri_step;
    int trans_ds;
    /* cached state */
    int known;         /* 1 once polled or updated */
    int available;
    int on;
    int bri;           /* 1..254, 0 unknown */
    int ct;            /* 153..500, 0 unknown */
    int hue;           /* 0..65535, -1 unknown */
    int poll_ms;
    uint64_t next_poll;
} hue_dev_t;

typedef struct {
    int active;
    char host[64];
    int port;
    int use_tls;
    char devicetype[48];
    int told_confirm;
    uint64_t started;
    uint64_t deadline;
    uint64_t next_try;
} pair_state_t;

typedef struct {
    int active;
    char device_id[64];
    char cmd[32];
    uint64_t deadline;
} hold_state_t;

static int s_fd = -1;
static const char *s_data;
static hue_dev_t s_devs[MAX_DEVICES];
static pair_state_t s_pair;
static hold_state_t s_hold;
static int s_listed;
static int s_inv_now;
static int s_dirty;
static int s_seen[MAX_DEVICES];
static uint64_t s_list_at;
static uint64_t s_sent_at;
static uint64_t s_due;
static char s_raw[RAW_MAX];
static char s_resp[RESP_MAX];

static void due(uint64_t t) {
    if (t < s_due) s_due = t;
}

static void mark_dirty(void) {
    s_dirty = 1;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ---- Validation and file helpers ---- */

static int target_id_ok(const char *s) {
    if (!s || !s[0] || strlen(s) >= 32) return 0;
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '-' || c == '_'))
            return 0;
    }
    return 1;
}

static int app_key_ok(const char *s) {
    if (!s || !s[0] || strlen(s) >= KEY_MAX) return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7f || c == '/' || c == '\\' || c == '?' || c == '#' || c == '"')
            return 0;
    }
    return 1;
}

static void key_file_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/key_%s.txt", s_data, host);
}

static void pin_file_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/pin_%s.txt", s_data, host);
}

static int load_app_key(const char *override_key, const char *host, char *out, size_t sz) {
    out[0] = '\0';
    if (override_key && override_key[0]) {
        if (!app_key_ok(override_key)) return -1;
        snprintf(out, sz, "%s", override_key);
        return 0;
    }
    if (!plg_host_name_ok(host)) return -1;
    char path[256];
    key_file_path(host, path, sizeof(path));
    if (plg_read_file(path, out, sz) <= 0) {
        out[0] = '\0';
        return -1;
    }
    if (!app_key_ok(out)) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

static int save_app_key(const char *host, const char *key) {
    if (!plg_host_name_ok(host) || !app_key_ok(key)) return -1;
    char path[256];
    key_file_path(host, path, sizeof(path));
    return plg_write_file(path, key, 0600);
}

static void sanitize_hub_name(const char *in, char *out, size_t sz) {
    size_t n = 0;
    for (const char *p = in ? in : ""; *p && n + 1 < sz; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-') {
            out[n++] = c;
        }
    }
    if (n == 0 && sz > 3) {
        strcpy(out, "hub");
        return;
    }
    out[n] = '\0';
}

/* ---- Minimal depth-aware JSON helpers ---- */

static const char *skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

/* Returns pointer to the start of the value for direct key `key` in object at `obj`, or NULL. */
static const char *json_field(const char *obj, const char *key) {
    const char *p = skip_ws(obj);
    if (!p || *p != '{') return NULL;
    size_t klen = strlen(key);
    int depth = 0;
    for (; *p; p++) {
        if (*p == '{' || *p == '[') {
            depth++;
        } else if (*p == '}' || *p == ']') {
            if (--depth == 0) return NULL;
        } else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') p += (*p == '\\' && p[1]) ? 2 : 1;
            if (!*p) return NULL;
            if (depth == 1 && (size_t)(p - s) == klen && memcmp(s, key, klen) == 0) {
                const char *after = skip_ws(p + 1);
                if (*after == ':') return skip_ws(after + 1);
            }
        }
    }
    return NULL;
}

/* Extract JSON string starting at `val` into `out` (with basic unescaping). 0 on success. */
static int json_read_str(const char *val, char *out, size_t sz) {
    if (!sz) return -1;
    out[0] = '\0';
    val = skip_ws(val);
    if (!val || *val != '"') return -1;
    const char *p = val + 1;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < sz) {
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
                for (; k < 4 && plg_hex_nibble(p[k]) >= 0; k++) {
                    cp = cp * 16 + (unsigned int)plg_hex_nibble(p[k]);
                }
                p += k;
                c = (cp < 0x80) ? (char)cp : '?';
            } else {
                c = e;
            }
        }
        out[i++] = c;
    }
    out[i] = '\0';
    return 0;
}

static int json_read_bool(const char *val, int *out) {
    val = skip_ws(val);
    if (!val) return -1;
    if (strncmp(val, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (strncmp(val, "false", 5) == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int json_read_long(const char *val, long *out) {
    val = skip_ws(val);
    if (!val || !(*val == '-' || (*val >= '0' && *val <= '9'))) return -1;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val) return -1;
    *out = v;
    return 0;
}

/* Returns 1 if top-level key exists in JSON object `buf` (used for optional "by" field). */
static int json_has_top_key(const char *buf, const char *key) {
    return json_field(buf, key) != NULL;
}

/* Advance `p` past the JSON element starting at `p`. Returns pointer after element, or NULL. */
static const char *json_skip_elem(const char *p) {
    p = skip_ws(p);
    if (!p || !*p) return NULL;
    if (*p == '"') {
        for (p++; *p && *p != '"';) p += (*p == '\\' && p[1]) ? 2 : 1;
        return *p ? p + 1 : NULL;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') {
                for (p++; *p && *p != '"';) p += (*p == '\\' && p[1]) ? 2 : 1;
                if (!*p) return NULL;
            } else if (*p == '{' || *p == '[') {
                depth++;
            } else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != ']' && *p != '}' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

/* Truncate `dst` safely on a UTF-8 boundary to <= max_bytes (excluding NUL). */
static void truncate_reason(const char *src, char *dst, size_t max_bytes) {
    size_t i = 0;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (src[i] && i < max_bytes) i++;
    while (i > 0 && ((unsigned char)src[i] & 0xC0) == 0x80) i--;
    memcpy(dst, src, i);
    dst[i] = '\0';
}

/* ---- HTTP / HTTPS transport ---- */

static int decode_chunked(const char *src, size_t src_len, char *dst, size_t dst_sz, int *complete) {
    size_t pos = 0, out = 0;
    *complete = 0;
    for (;;) {
        if (pos >= src_len) return 0;
        size_t chunk_sz = 0;
        int digits = 0;
        while (pos < src_len) {
            int nib = plg_hex_nibble(src[pos]);
            if (nib < 0) break;
            if (chunk_sz > (SIZE_MAX >> 4)) return -1;
            chunk_sz = (chunk_sz << 4) | (size_t)nib;
            digits++;
            pos++;
        }
        if (!digits) return -1;
        /* optional chunk extension and line ending */
        while (pos < src_len && src[pos] != '\n') pos++;
        if (pos >= src_len) return 0;
        pos++; /* skip '\n' */
        if (chunk_sz == 0) {
            *complete = 1;
            break;
        }
        if (chunk_sz > src_len - pos) return 0;
        size_t copy = chunk_sz;
        if (out + copy >= dst_sz) copy = (dst_sz > out + 1) ? dst_sz - out - 1 : 0;
        if (copy) memcpy(dst + out, src + pos, copy);
        out += copy;
        pos += chunk_sz;
        if (pos + 1 >= src_len && !(pos < src_len && src[pos] == '\n')) return 0;
        if (pos < src_len && src[pos] == '\r') pos++;
        if (pos < src_len && src[pos] == '\n') pos++;
    }
    dst[out] = '\0';
    return (int)out;
}

static int hdr_val_int_ci(const char *hdrs, size_t hdr_len, const char *name, long *out) {
    size_t nlen = strlen(name);
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t llen = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (llen > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < p + llen && (*v == ' ' || *v == '\t')) v++;
            char *ep = NULL;
            long val = strtol(v, &ep, 10);
            if (ep != v && val >= 0) {
                *out = val;
                return 0;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return -1;
}

static int hdr_has_token_ci(const char *hdrs, size_t hdr_len, const char *name, const char *token) {
    size_t nlen = strlen(name);
    size_t tlen = strlen(token);
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t llen = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (llen > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            const char *le = p + llen;
            for (; v + tlen <= le; v++) {
                if (strncasecmp(v, token, tlen) == 0) {
                    int left_ok = (v == p + nlen + 1) || v[-1] == ' ' || v[-1] == '\t' || v[-1] == ',';
                    int right_ok = (v + tlen == le) || v[tlen] == ' ' || v[tlen] == '\t' ||
                                   v[tlen] == '\r' || v[tlen] == ',' || v[tlen] == ';';
                    if (left_ok && right_ok) return 1;
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return 0;
}

/* Parse raw HTTP response in s_raw[0..got) into status code + s_resp.
 * Returns 1 if response is complete, 0 if more bytes needed, -1 if malformed. */
static int parse_http_resp(const char *raw, size_t got, int eof, int *code_out, char *resp, size_t resp_sz) {
    const char *hdr_end = NULL;
    for (size_t i = 0; i + 3 < got; i++) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            hdr_end = raw + i;
            break;
        }
    }
    if (!hdr_end) return eof ? -1 : 0;
    size_t hdr_len = (size_t)(hdr_end - raw);
    if (hdr_len < 12 || strncmp(raw, "HTTP/", 5) != 0) return -1;
    const char *sp = memchr(raw, ' ', hdr_len);
    if (!sp) return -1;
    int code = atoi(sp + 1);
    const char *body = hdr_end + 4;
    size_t body_len = got - (size_t)(body - raw);
    *code_out = code;

    if (code == 204 || code == 304) {
        if (resp && resp_sz) resp[0] = '\0';
        return 1;
    }
    if (hdr_has_token_ci(raw, hdr_len, "Transfer-Encoding", "chunked")) {
        int complete = 0;
        int rc = decode_chunked(body, body_len, resp, resp_sz, &complete);
        if (rc < 0) return -1;
        return (complete || eof) ? 1 : 0;
    }
    long clen = -1;
    if (hdr_val_int_ci(raw, hdr_len, "Content-Length", &clen) == 0) {
        if ((long)body_len < clen && !eof && got + 1 < RAW_MAX) return 0;
        size_t take = body_len;
        if (clen >= 0 && (size_t)clen < take) take = (size_t)clen;
        if (take >= resp_sz) take = resp_sz - 1;
        memcpy(resp, body, take);
        resp[take] = '\0';
        return 1;
    }
    if (!eof && got + 1 < RAW_MAX) return 0;
    size_t take = body_len >= resp_sz ? resp_sz - 1 : body_len;
    memcpy(resp, body, take);
    resp[take] = '\0';
    return 1;
}

static int tcp_connect_timed(const char *host, int port, int timeout_ms) {
    int fd = plg_tcp_connect(host, port, timeout_ms);
    if (fd < 0) return -1;
    struct timeval tv = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000
    };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

/* Perform one HTTP or HTTPS request to Hue Bridge.
 * Returns HTTP status code (>0), HUE_ERR_NET, HUE_ERR_TLS, or HUE_ERR_PIN. */
static int hue_http(const char *host, int port, int use_tls, const char *method,
                    const char *path, const char *body, char *resp, size_t resp_sz) {
    if (resp && resp_sz) resp[0] = '\0';
    if (!plg_host_name_ok(host) || port < 1 || port > 65535) return HUE_ERR_NET;

    char req[1024];
    char host_hdr[80];
    size_t blen = body ? strlen(body) : 0;
    int default_port = use_tls ? 443 : 80;
    if (port == default_port) snprintf(host_hdr, sizeof(host_hdr), "%s", host);
    else snprintf(host_hdr, sizeof(host_hdr), "%s:%d", host, port);

    int req_len;
    if (blen > 0) {
        req_len = snprintf(req, sizeof(req),
                           "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Harmony-NG\r\n"
                           "Content-Type: application/json\r\nContent-Length: %u\r\n"
                           "Connection: close\r\n\r\n",
                           method, path, host_hdr, (unsigned)blen);
    } else {
        req_len = snprintf(req, sizeof(req),
                           "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Harmony-NG\r\n"
                           "Connection: close\r\n\r\n",
                           method, path, host_hdr);
    }
    if (req_len <= 0 || (size_t)req_len >= sizeof(req)) return HUE_ERR_NET;

    int fd = tcp_connect_timed(host, port, HTTP_TIMEOUT_MS);
    if (fd < 0) return HUE_ERR_NET;

    uint64_t deadline = plg_mono_ms() + (uint64_t)HTTP_TIMEOUT_MS * 2ULL;
    size_t got = 0;
    int code = HUE_ERR_NET;

    if (use_tls) {
        static tls_conn_t tc;
        char pin[256];
        pin_file_path(host, pin, sizeof(pin));
        if (tls_open(&tc, fd, pin) != 0) {
            int err = br_ssl_engine_last_error(&tc.sc.eng);
            return err == BR_ERR_X509_NOT_TRUSTED ? HUE_ERR_PIN : HUE_ERR_TLS;
        }
        int wok = tls_write(&tc, req, (size_t)req_len) == 0 &&
                  (!blen || tls_write(&tc, body, blen) == 0);
        if (!wok) {
            tls_close(&tc);
            return HUE_ERR_NET;
        }
        while (got + 1 < sizeof(s_raw) && plg_mono_ms() < deadline) {
            int n = br_sslio_read(&tc.ioc, s_raw + got, sizeof(s_raw) - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            s_raw[got] = '\0';
            int st = parse_http_resp(s_raw, got, 0, &code, resp, resp_sz);
            if (st != 0) {
                tls_close(&tc);
                return st > 0 ? code : HUE_ERR_NET;
            }
        }
        tls_close(&tc);
    } else {
        int wok = plg_send_all(fd, req, (size_t)req_len) == 0 &&
                  (!blen || plg_send_all(fd, body, blen) == 0);
        if (!wok) {
            close(fd);
            return HUE_ERR_NET;
        }
        while (got + 1 < sizeof(s_raw) && plg_mono_ms() < deadline) {
            ssize_t n = recv(fd, s_raw + got, sizeof(s_raw) - 1 - got, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
            s_raw[got] = '\0';
            int st = parse_http_resp(s_raw, got, 0, &code, resp, resp_sz);
            if (st != 0) {
                close(fd);
                return st > 0 ? code : HUE_ERR_NET;
            }
        }
        close(fd);
    }
    s_raw[got] = '\0';
    if (parse_http_resp(s_raw, got, 1, &code, resp, resp_sz) > 0) return code;
    return HUE_ERR_NET;
}

/* ---- Hue JSON response helpers ---- */

/* Inspect Hue array response (e.g. [{"error":{"type":101,"description":"..."}}] or [{"success":{...}}]).
 * Returns:
 *   0  if no error element found (and optionally copies "username" into username_out)
 *  >0  Hue error type (e.g. 101) with truncated description in err_desc
 *  -1  not a valid Hue JSON array response */
static int parse_hue_array(const char *json, char *username_out, size_t user_sz,
                           char *err_desc, size_t err_sz) {
    if (username_out && user_sz) username_out[0] = '\0';
    if (err_desc && err_sz) err_desc[0] = '\0';
    const char *p = skip_ws(json);
    if (!p || *p != '[') return -1;
    p = skip_ws(p + 1);
    int saw_any = 0;
    int saw_err = 0;
    int err_type = 0;
    while (p && *p && *p != ']') {
        if (*p == '{') {
            saw_any = 1;
            const char *ev = json_field(p, "error");
            if (ev && !saw_err) {
                long t = 0;
                if (json_read_long(json_field(ev, "type"), &t) == 0 && t > 0) err_type = (int)t;
                else err_type = 1;
                if (err_desc && err_sz) {
                    const char *dv = json_field(ev, "description");
                    char raw_desc[160];
                    if (dv && json_read_str(dv, raw_desc, sizeof(raw_desc)) == 0) {
                        truncate_reason(raw_desc, err_desc, err_sz - 1);
                    }
                }
                saw_err = 1;
            }
            const char *sv = json_field(p, "success");
            if (sv && username_out && user_sz) {
                const char *uv = json_field(sv, "username");
                if (uv) json_read_str(uv, username_out, user_sz);
            }
        }
        const char *next = json_skip_elem(p);
        if (!next || next <= p) return -1;
        p = skip_ws(next);
        if (p && *p == ',') p = skip_ws(p + 1);
    }
    if (!saw_any) return -1;
    return saw_err ? err_type : 0;
}

static const char *http_err_reason(int code) {
    if (code == HUE_ERR_PIN) return "Hue Bridge TLS certificate changed";
    if (code == HUE_ERR_TLS) return "Hue Bridge TLS handshake failed";
    return "Hue Bridge unreachable";
}

/* ---- Device tracking ---- */

static hue_dev_t *find_dev(const char *id) {
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (s_devs[i].used && strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

static hue_dev_t *alloc_dev(const char *id) {
    hue_dev_t *d = find_dev(id);
    if (d) return d;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!s_devs[i].used) {
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
            s_devs[i].used = 1;
            s_devs[i].hue = -1;
            s_devs[i].poll_ms = POLL_MS;
            snprintf(s_devs[i].id, sizeof(s_devs[i].id), "%s", id);
            return &s_devs[i];
        }
    }
    return NULL;
}

static void read_cfg(const char *cfg, char *host, size_t host_sz, int *port, int *use_tls,
                     int *is_group, char *target_id, size_t tid_sz,
                     char *app_key, size_t key_sz, int *bri_step, int *trans_ds) {
    plg_json_str(cfg, "host", host, host_sz);
    if (!host[0]) plg_json_str(cfg, "ip_address", host, host_sz);
    *port = (int)plg_json_num(cfg, "port", 443, 1, 65535);
    *use_tls = (*port == 443) || plg_json_true(cfg, "use_tls");
    char ttype[16];
    plg_json_str(cfg, "target_type", ttype, sizeof(ttype));
    *is_group = plg_streq(ttype, "group");
    plg_json_str(cfg, "target_id", target_id, tid_sz);
    if (!target_id[0]) snprintf(target_id, tid_sz, "1");
    plg_json_str(cfg, "app_key", app_key, key_sz);
    *bri_step = (int)plg_json_num(cfg, "brightness_step", 10, 1, 100);
    *trans_ds = (int)plg_json_num(cfg, "transition_ds", 4, 0, 65535);
}

static void update_dev_cfg(hue_dev_t *d, const char *host, int port, int use_tls,
                           int is_group, const char *target_id, const char *app_key,
                           int bri_step, int trans_ds) {
    int target_changed = strcmp(d->host, host) != 0 || d->port != port || d->use_tls != use_tls ||
                         d->is_group != is_group || strcmp(d->target_id, target_id) != 0 ||
                         strcmp(d->app_key, app_key) != 0;
    snprintf(d->host, sizeof(d->host), "%s", host);
    d->port = port;
    d->use_tls = use_tls;
    d->is_group = is_group;
    snprintf(d->target_id, sizeof(d->target_id), "%s", target_id);
    snprintf(d->app_key, sizeof(d->app_key), "%s", app_key);
    d->bri_step = bri_step;
    d->trans_ds = trans_ds;
    if (target_changed) {
        d->known = 0;
        d->available = 0;
        d->on = 0;
        d->bri = 0;
        d->ct = 0;
        d->hue = -1;
        d->poll_ms = POLL_MS;
        d->next_poll = 0;
    }
}

static void apply_state_json(hue_dev_t *d, const char *json) {
    int avail = 1;
    int on = d->on;
    long v = 0;
    if (d->is_group) {
        const char *st = json_field(json, "state");
        const char *act = json_field(json, "action");
        if (st) {
            int any_on = 0;
            if (json_read_bool(json_field(st, "any_on"), &any_on) == 0) on = any_on;
        }
        if (act) {
            if (!st && json_read_bool(json_field(act, "on"), &on) == 0) {}
            if (json_read_long(json_field(act, "bri"), &v) == 0 && v >= 1 && v <= 254) d->bri = (int)v;
            if (json_read_long(json_field(act, "ct"), &v) == 0 && v >= 153 && v <= 500) d->ct = (int)v;
            if (json_read_long(json_field(act, "hue"), &v) == 0 && v >= 0 && v <= 65535) d->hue = (int)v;
        }
    } else {
        const char *st = json_field(json, "state");
        if (st) {
            int reach = 1;
            if (json_read_bool(json_field(st, "reachable"), &reach) == 0) avail = reach;
            if (json_read_bool(json_field(st, "on"), &on) == 0) {}
            if (json_read_long(json_field(st, "bri"), &v) == 0 && v >= 1 && v <= 254) d->bri = (int)v;
            if (json_read_long(json_field(st, "ct"), &v) == 0 && v >= 153 && v <= 500) d->ct = (int)v;
            if (json_read_long(json_field(st, "hue"), &v) == 0 && v >= 0 && v <= 65535) d->hue = (int)v;
        }
    }
    int changed = !d->known || d->available != avail || d->on != on;
    d->known = 1;
    d->available = avail;
    d->on = on;
    if (changed) mark_dirty();
}

/* Query GET /api/<key>/<lights|groups>/<id>. Returns HTTP code (>0) or HUE_ERR_*. */
static int fetch_target_state(const char *host, int port, int use_tls, const char *key,
                              int is_group, const char *target_id, char *resp, size_t resp_sz) {
    char path[256];
    snprintf(path, sizeof(path), "/api/%s/%s/%s", key, is_group ? "groups" : "lights", target_id);
    return hue_http(host, port, use_tls, "GET", path, NULL, resp, resp_sz);
}

static void poll_device(hue_dev_t *d) {
    uint64_t now = plg_mono_ms();
    char key[KEY_MAX];
    if (load_app_key(d->app_key, d->host, key, sizeof(key)) != 0 || !target_id_ok(d->target_id)) {
        if (!d->known || d->available != 0) {
            d->known = 1;
            d->available = 0;
            mark_dirty();
        }
        d->next_poll = now + POLL_MAX_MS;
        return;
    }
    int code = fetch_target_state(d->host, d->port, d->use_tls, key, d->is_group,
                                  d->target_id, s_resp, sizeof(s_resp));
    if (code == 200) {
        const char *p = skip_ws(s_resp);
        if (p && *p == '{') {
            apply_state_json(d, s_resp);
            d->poll_ms = POLL_MS;
            d->next_poll = now + (uint64_t)d->poll_ms;
            return;
        }
    }
    if (!d->known || d->available != 0) {
        d->known = 1;
        d->available = 0;
        mark_dirty();
    }
    d->poll_ms = d->poll_ms * 2 > POLL_MAX_MS ? POLL_MAX_MS : d->poll_ms * 2;
    d->next_poll = now + (uint64_t)d->poll_ms;
}

static void send_state_report(void) {
    int count = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        hue_dev_t *d = &s_devs[i];
        if (!d->used || !d->report || !d->known) continue;
        hub_state_t st = {
            .id = d->id,
            .available = d->available,
            .power = d->on ? "on" : "off",
            .volume = -1,
            .muted = -1,
            .playing = NULL,
            .app = NULL,
        };
        hub_state_add(&st);
        count++;
    }
    if (count > 0) hub_state_send(s_fd, ID);
}

/* ---- Inventory callbacks ---- */

static void on_inv_device(const char *dev, const char *cfg) {
    char plugin[32], id[64], state_src[32];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    if (strcmp(plugin, ID) != 0) return;
    plg_json_str(dev, "id", id, sizeof(id));
    if (!id[0]) return;
    char host[64], target_id[32], app_key[KEY_MAX];
    int port, use_tls, is_group, bri_step, trans_ds;
    read_cfg(cfg, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), app_key, sizeof(app_key), &bri_step, &trans_ds);
    if (!host[0]) return;
    hue_dev_t *d = alloc_dev(id);
    if (!d) return;
    update_dev_cfg(d, host, port, use_tls, is_group, target_id, app_key, bri_step, trans_ds);
    plg_json_str(dev, "stateSource", state_src, sizeof(state_src));
    int report = strcmp(state_src, "plugin") == 0;
    if (report != d->report) mark_dirty();
    d->report = report;
    s_seen[d - s_devs] = 1;
}

static void on_inv_done(void) {
    s_listed = 1;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (s_devs[i].used && !s_seen[i]) {
            if (s_devs[i].report) mark_dirty();
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
        }
    }
}

/* ---- Pairing state machine ---- */

static void start_pairing(const char *buf, const plg_msg_t *m) {
    char host[64], target_id[32], app_key[KEY_MAX], hub_name[64], clean_name[20];
    int port, use_tls, is_group, bri_step, trans_ds;
    read_cfg(buf, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), app_key, sizeof(app_key), &bri_step, &trans_ds);
    if (!host[0] || !plg_host_name_ok(host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter a valid Hue Bridge IP address or hostname", "");
        s_pair.active = 0;
        return;
    }
    plg_json_str(buf, "hub_name", hub_name, sizeof(hub_name));
    sanitize_hub_name(hub_name, clean_name, sizeof(clean_name));

    memset(&s_pair, 0, sizeof(s_pair));
    s_pair.active = 1;
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.port = port;
    s_pair.use_tls = use_tls;
    snprintf(s_pair.devicetype, sizeof(s_pair.devicetype), "harmony-ng#%s", clean_name);
    s_pair.started = plg_mono_ms();
    s_pair.deadline = s_pair.started + PAIR_TIMEOUT_MS;
    s_pair.next_try = s_pair.started;
    (void)m;
    printf("[*] " ID ": pairing started\n");
}

static void pair_step(void) {
    if (!s_pair.active) return;
    uint64_t now = plg_mono_ms();
    if (now < s_pair.next_try) {
        due(s_pair.next_try);
        return;
    }

    char body[96];
    snprintf(body, sizeof(body), "{\"devicetype\":\"%s\"}", s_pair.devicetype);
    int code = hue_http(s_pair.host, s_pair.port, s_pair.use_tls, "POST", "/api",
                        body, s_resp, sizeof(s_resp));
    now = plg_mono_ms();

    if (code == HUE_ERR_PIN) {
        plg_status(ID, 0, "start_pair", "error",
                   "Hue Bridge TLS certificate changed (delete old pin to re-trust)", "");
        s_pair.active = 0;
        return;
    }
    if (code == HUE_ERR_TLS) {
        plg_status(ID, 0, "start_pair", "error", "Hue Bridge TLS handshake failed", "");
        s_pair.active = 0;
        return;
    }
    if (code == 200) {
        char username[KEY_MAX], err_desc[112];
        int err = parse_hue_array(s_resp, username, sizeof(username), err_desc, sizeof(err_desc));
        if (err == 0 && username[0]) {
            if (save_app_key(s_pair.host, username) == 0) {
                plg_status(ID, 1, "start_pair", "done", "Paired with Philips Hue Bridge", "");
                printf("[+] " ID ": paired with bridge\n");
                /* trigger immediate refresh for devices on this bridge */
                for (int i = 0; i < MAX_DEVICES; i++) {
                    if (s_devs[i].used && strcmp(s_devs[i].host, s_pair.host) == 0) {
                        s_devs[i].poll_ms = POLL_MS;
                        s_devs[i].next_poll = 0;
                    }
                }
            } else {
                plg_status(ID, 0, "start_pair", "error", "Failed to save Hue app key", "");
            }
            s_pair.active = 0;
            return;
        }
        if (err == 101) {
            if (now >= s_pair.deadline) {
                plg_status(ID, 0, "start_pair", "error",
                           "Timed out waiting for the Hue Bridge link button", "");
                s_pair.active = 0;
                return;
            }
            if (!s_pair.told_confirm) {
                plg_status(ID, 1, "start_pair", "confirm_on_device",
                           "Press the link button on your Hue Bridge", "");
                s_pair.told_confirm = 1;
            }
            s_pair.next_try = now + PAIR_POLL_MS;
            due(s_pair.next_try);
            return;
        }
        char msg[160];
        if (err > 0 && err_desc[0]) snprintf(msg, sizeof(msg), "Hue error %d: %s", err, err_desc);
        else if (err > 0) snprintf(msg, sizeof(msg), "Hue error %d", err);
        else snprintf(msg, sizeof(msg), "Unexpected response from Hue Bridge");
        plg_status(ID, 0, "start_pair", "error", msg, "");
        s_pair.active = 0;
        return;
    }
    if (now >= s_pair.deadline) {
        char msg[96];
        if (code > 0) snprintf(msg, sizeof(msg), "HTTP %d from Hue Bridge during pairing", code);
        else snprintf(msg, sizeof(msg), "Could not reach Hue Bridge");
        plg_status(ID, 0, "start_pair", "error", msg, "");
        s_pair.active = 0;
        return;
    }
    s_pair.next_try = now + PAIR_POLL_MS;
    due(s_pair.next_try);
}

/* ---- Command execution ---- */

static int bri_from_pct(int pct) {
    pct = clamp_int(pct, 1, 100);
    return clamp_int((pct * 254 + 50) / 100, 1, 254);
}

static int pct_to_bri_delta(int pct_delta) {
    if (pct_delta == 0) return 0;
    int d = (abs(pct_delta) * 254 + 50) / 100;
    if (d < 1) d = 1;
    if (d > 254) d = 254;
    return pct_delta > 0 ? d : -d;
}

static int kelvin_to_mireds(int kelvin) {
    kelvin = clamp_int(kelvin, 2000, 6500);
    int m = (1000000 + kelvin / 2) / kelvin;
    return clamp_int(m, 153, 500);
}

static int mireds_to_kelvin(int mireds) {
    if (mireds < 153 || mireds > 500) return 3000;
    return clamp_int((1000000 + mireds / 2) / mireds, 2000, 6500);
}

static int deg_to_hue(int deg) {
    deg = clamp_int(deg, 0, 360);
    return clamp_int((deg * 65535 + 180) / 360, 0, 65535);
}

static int is_repeat_cmd(const char *cmd) {
    return plg_streq(cmd, "BrightnessUp") || plg_streq(cmd, "BrightnessDown");
}

static void reply_hue_result(const plg_msg_t *m, int code, const char *resp, hue_dev_t *d, int did_on, int new_on, int new_bri, int new_ct, int new_hue) {
    if (code < 0) {
        if (d) {
            d->available = 0;
            d->known = 1;
            d->poll_ms = d->poll_ms * 2 > POLL_MAX_MS ? POLL_MAX_MS : d->poll_ms * 2;
            d->next_poll = plg_mono_ms() + (uint64_t)d->poll_ms;
            mark_dirty();
        }
        plg_reply(s_fd, m, 0, http_err_reason(code));
        return;
    }
    if (code != 200) {
        char reason[64];
        snprintf(reason, sizeof(reason), "HTTP %d from Hue Bridge", code);
        plg_reply(s_fd, m, 0, reason);
        return;
    }
    char err_desc[96], reason[124];
    int err = parse_hue_array(resp, NULL, 0, err_desc, sizeof(err_desc));
    if (err < 0) {
        plg_reply(s_fd, m, 0, "Invalid response from Hue Bridge");
        return;
    }
    if (err > 0) {
        char raw[128];
        if (err_desc[0]) snprintf(raw, sizeof(raw), "Hue error %d: %s", err, err_desc);
        else snprintf(raw, sizeof(raw), "Hue error %d", err);
        truncate_reason(raw, reason, 120);
        plg_reply(s_fd, m, 0, reason);
        return;
    }
    if (d) {
        int changed = !d->known || !d->available;
        d->known = 1;
        d->available = 1;
        d->poll_ms = POLL_MS;
        d->next_poll = plg_mono_ms() + (uint64_t)POLL_MS;
        if (did_on && d->on != new_on) {
            d->on = new_on;
            changed = 1;
        }
        if (new_bri >= 1 && new_bri <= 254) d->bri = new_bri;
        if (new_ct >= 153 && new_ct <= 500) d->ct = new_ct;
        if (new_hue >= 0 && new_hue <= 65535) d->hue = new_hue;
        if (changed) mark_dirty();
    }
    plg_reply(s_fd, m, 1, NULL);
}

static void handle_command(const char *buf, const plg_msg_t *m) {
    if (!m->command[0]) return;

    char host[64], target_id[32], cfg_key[KEY_MAX], key[KEY_MAX];
    int port, use_tls, is_group, bri_step, trans_ds;
    read_cfg(buf, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), cfg_key, sizeof(cfg_key), &bri_step, &trans_ds);

    if (m->is_release) {
        if (s_hold.active && strcmp(s_hold.device_id, m->device_id) == 0 &&
            plg_streq(s_hold.cmd, m->command)) {
            s_hold.active = 0;
        }
        plg_reply(s_fd, m, 1, NULL);
        return;
    }
    if (m->is_repeat && !is_repeat_cmd(m->command)) {
        plg_reply(s_fd, m, 1, NULL);
        return;
    }
    if (m->stale) {
        plg_reply(s_fd, m, 0, "Repeat waited too long");
        return;
    }
    if (!host[0] || !plg_host_name_ok(host)) {
        plg_reply(s_fd, m, 0, "Invalid Hue Bridge address");
        return;
    }
    if (!target_id_ok(target_id)) {
        plg_reply(s_fd, m, 0, "Invalid target ID");
        return;
    }
    if (load_app_key(cfg_key, host, key, sizeof(key)) != 0) {
        plg_reply(s_fd, m, 0, "Not paired with Hue Bridge");
        return;
    }

    hue_dev_t *d = m->device_id[0] ? alloc_dev(m->device_id) : NULL;
    if (d) {
        update_dev_cfg(d, host, port, use_tls, is_group, target_id, cfg_key, bri_step, trans_ds);
    }

    char path[256], body[192];
    snprintf(path, sizeof(path), "/api/%s/%s/%s/%s",
             key, is_group ? "groups" : "lights", target_id, is_group ? "action" : "state");

    int did_on = 0, new_on = 0, new_bri = 0, new_ct = 0, new_hue = -1;
    const char *c = m->command;

    if (plg_streq(c, "PowerOn")) {
        did_on = 1; new_on = 1;
        snprintf(body, sizeof(body), "{\"on\":true,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "PowerOff")) {
        did_on = 1; new_on = 0;
        snprintf(body, sizeof(body), "{\"on\":false,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "PowerToggle")) {
        int cur_on = 0;
        int gcode = fetch_target_state(host, port, use_tls, key, is_group, target_id, s_resp, sizeof(s_resp));
        if (gcode != 200) {
            reply_hue_result(m, gcode, s_resp, d, 0, 0, 0, 0, -1);
            return;
        }
        const char *p = skip_ws(s_resp);
        if (!p || *p != '{') {
            reply_hue_result(m, gcode, s_resp, d, 0, 0, 0, 0, -1);
            return;
        }
        if (d) apply_state_json(d, s_resp);
        if (is_group) {
            const char *st = json_field(s_resp, "state");
            if (!st || json_read_bool(json_field(st, "any_on"), &cur_on) != 0) {
                const char *act = json_field(s_resp, "action");
                if (act) json_read_bool(json_field(act, "on"), &cur_on);
            }
        } else {
            const char *st = json_field(s_resp, "state");
            if (st) json_read_bool(json_field(st, "on"), &cur_on);
        }
        did_on = 1;
        new_on = !cur_on;
        snprintf(body, sizeof(body), "{\"on\":%s,\"transitiontime\":%d}", new_on ? "true" : "false", trans_ds);
    } else if (plg_streq(c, "Brightness")) {
        if (json_has_top_key(buf, "by")) {
            long by = plg_json_int(buf, "by", 0);
            int delta = pct_to_bri_delta((int)clamp_int((int)by, -100, 100));
            if (delta == 0) {
                plg_reply(s_fd, m, 1, NULL);
                return;
            }
            if (delta > 0) {
                did_on = 1; new_on = 1;
                snprintf(body, sizeof(body), "{\"on\":true,\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
            } else {
                snprintf(body, sizeof(body), "{\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
            }
        } else {
            long val = plg_json_num(buf, "value", -1, 0, 100);
            if (val < 0) {
                plg_reply(s_fd, m, 0, "Brightness needs a value from 0 to 100");
                return;
            }
            if (val == 0) {
                did_on = 1; new_on = 0;
                snprintf(body, sizeof(body), "{\"on\":false,\"transitiontime\":%d}", trans_ds);
            } else {
                did_on = 1; new_on = 1; new_bri = bri_from_pct((int)val);
                snprintf(body, sizeof(body), "{\"on\":true,\"bri\":%d,\"transitiontime\":%d}", new_bri, trans_ds);
            }
        }
    } else if (plg_streq(c, "BrightnessUp") || plg_streq(c, "BrightnessDown")) {
        int up = plg_streq(c, "BrightnessUp");
        if (m->is_press || m->is_repeat) {
            uint64_t now = plg_mono_ms();
            s_hold.active = 1;
            snprintf(s_hold.device_id, sizeof(s_hold.device_id), "%s", m->device_id);
            snprintf(s_hold.cmd, sizeof(s_hold.cmd), "%.31s", c);
            s_hold.deadline = now + PLG_HOLD_DEADLINE_MS;
        }
        int delta = pct_to_bri_delta(up ? bri_step : -bri_step);
        if (up) {
            did_on = 1; new_on = 1;
            snprintf(body, sizeof(body), "{\"on\":true,\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
        } else {
            snprintf(body, sizeof(body), "{\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
        }
    } else if (plg_streq(c, "BrightnessMin")) {
        did_on = 1; new_on = 1; new_bri = 1;
        snprintf(body, sizeof(body), "{\"on\":true,\"bri\":1,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "BrightnessMax")) {
        did_on = 1; new_on = 1; new_bri = 254;
        snprintf(body, sizeof(body), "{\"on\":true,\"bri\":254,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "White")) {
        if (json_has_top_key(buf, "by")) {
            int cur_k = (d && d->ct >= 153 && d->ct <= 500) ? mireds_to_kelvin(d->ct) : 3000;
            long by = plg_json_int(buf, "by", 0);
            int target_k = clamp_int(cur_k + (int)by, 2000, 6500);
            new_ct = kelvin_to_mireds(target_k);
        } else {
            long val = plg_json_num(buf, "value", -1, 2000, 6500);
            if (val < 0) {
                plg_reply(s_fd, m, 0, "White needs a value from 2000 to 6500");
                return;
            }
            new_ct = kelvin_to_mireds((int)val);
        }
        did_on = 1; new_on = 1;
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "Color")) {
        long val = plg_json_num(buf, "value", -1, 0, 360);
        if (val < 0) {
            plg_reply(s_fd, m, 0, "Color needs a value from 0 to 360");
            return;
        }
        did_on = 1; new_on = 1; new_hue = deg_to_hue((int)val);
        snprintf(body, sizeof(body), "{\"on\":true,\"hue\":%d,\"sat\":254,\"transitiontime\":%d}", new_hue, trans_ds);
    } else if (plg_streq(c, "Alert")) {
        snprintf(body, sizeof(body), "{\"alert\":\"select\"}");
    } else if (plg_streq(c, "ColorTempWarm")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(2700);
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "ColorTempNeutral")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(4000);
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "ColorTempCool")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(6500);
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "ColorloopOn")) {
        did_on = 1; new_on = 1;
        snprintf(body, sizeof(body), "{\"on\":true,\"effect\":\"colorloop\"}");
    } else if (plg_streq(c, "ColorloopOff")) {
        snprintf(body, sizeof(body), "{\"effect\":\"none\"}");
    } else {
        plg_reply(s_fd, m, 0, "Unknown command");
        return;
    }

    int code = hue_http(host, port, use_tls, "PUT", path, body, s_resp, sizeof(s_resp));
    printf("[*] " ID ": device %s: %s -> %d\n", m->device_id, c, code);
    reply_hue_result(m, code, s_resp, d, did_on, new_on, new_bri, new_ct, new_hue);
}

static void handle_datagram(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            s_inv_now = 1;
        }
        return;
    }
    static plg_msg_t msg;
    plg_parse(buf, &msg);
    if (plg_streq(msg.action, "start_pair")) {
        start_pairing(buf, &msg);
        return;
    }
    if (plg_streq(msg.action, "cancel_pair")) {
        s_pair.active = 0;
        return;
    }
    handle_command(buf, &msg);
}

int main(int argc, char **argv) {
    char sock_path[128], buf[4096];
    static inv_t inv = {.fd = -1};
    s_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (s_fd < 0) return 1;
    s_data = plg_data_dir(ID);
    s_inv_now = 1;

    struct pollfd pfds[2];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        s_due = now + 1000;

        if (s_hold.active) {
            if (now >= s_hold.deadline) s_hold.active = 0;
            else due(s_hold.deadline);
        }

        if (inv.fd < 0 && (s_inv_now || now >= inv.next)) {
            s_inv_now = 0;
            memset(s_seen, 0, sizeof(s_seen));
            s_list_at = now ? now : 1;
            inv_start(&inv);
        }
        if (inv.fd >= 0) due(inv.deadline);

        if (s_pair.active) pair_step();

        now = plg_mono_ms();
        if (s_listed && !s_pair.active) {
            for (int i = 0; i < MAX_DEVICES; i++) {
                hue_dev_t *d = &s_devs[i];
                if (!d->used || !d->report) continue;
                if (now >= d->next_poll) {
                    poll_device(d);
                    now = plg_mono_ms();
                    break; /* at most one poll per loop turn */
                }
            }
        }
        for (int i = 0; i < MAX_DEVICES; i++) {
            hue_dev_t *d = &s_devs[i];
            if (d->used && d->report && d->next_poll > now) due(d->next_poll);
        }

        now = plg_mono_ms();
        if (s_listed) {
            uint64_t at = s_dirty ? s_sent_at + REPORT_GAP_MS : s_sent_at + HEARTBEAT_MS;
            if (!s_sent_at && s_dirty) at = now;
            if (now >= at) {
                send_state_report();
                s_sent_at = now;
                s_dirty = 0;
            } else {
                due(at);
            }
        }
        if (inv.fd < 0 && inv.next > now) due(inv.next);

        pfds[0] = (struct pollfd){.fd = s_fd, .events = POLLIN};
        pfds[1] = (struct pollfd){.fd = inv.fd, .events = inv.sent ? POLLIN : POLLOUT};
        now = plg_mono_ms();
        int wait = s_due > now ? (int)(s_due - now) : 0;
        if (wait > 1000) wait = 1000;
        int r = poll(pfds, 2, wait);
        if (r < 0 && errno != EINTR) break;
        if (r < 0) continue;
        if (inv.fd >= 0 && (pfds[1].revents || plg_mono_ms() >= inv.deadline)) {
            if (inv_step(&inv, pfds[1].revents, on_inv_device)) on_inv_done();
        }
        if ((pfds[0].revents & POLLIN) && plg_recv(s_fd, buf, sizeof(buf), 0) > 0) {
            handle_datagram(buf);
        }
    }

    if (inv.fd >= 0) close(inv.fd);
    close(s_fd);
    unlink(sock_path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
