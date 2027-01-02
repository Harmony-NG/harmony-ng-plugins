/* Philips Hue plugin for Harmony-NG.
 *
 * Controls Hue lights and groups directly via the Hue Bridge CLIP v1 REST API over HTTPS
 * (port 443 via BearSSL with TOFU certificate pinning) or HTTP (e.g. port 80). Supports link-button
 * pairing (POST /api), light/group state control, inventory tracking via common/hub_devices.h,
 * non-blocking DNS via common/lookup.h, state polling, and immediate inventory refresh on
 * config_changed events.
 *
 * Privacy: never logs app_key or full authenticated URLs. */
#define PRIVATE_LOG
#include <limits.h>
#include "plugin.h"
#include "tls.h"
#include "lookup.h"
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
#define HUE_ERR_PIN_CORRUPT -4
#define HUE_ERR_PIN_WRITE -5

enum {
    CM_UNKNOWN = 0,
    CM_CT = 1,
    CM_HS = 2,
    CM_XY = 3
};

typedef struct {
    int used;
    int report;            /* 1 when stateSource == "plugin" */
    char id[64];
    char host[64];
    int port;
    int use_tls;
    int is_group;          /* 0 light, 1 group */
    char target_id[32];
    char app_key[KEY_MAX]; /* optional config override only; paired key lives on disk */
    int app_key_bad;       /* 1 when config had a non-empty invalid app_key override */
    int bri_step;
    int trans_ds;
    lookup_t lk;
    /* cached state */
    int known;             /* 1 once polled or updated */
    int available;
    int on;
    int bri;               /* 1..254, 0 unknown */
    int ct;                /* 153..500, 0 unknown */
    int hue;               /* 0..65535, -1 unknown */
    int colormode;         /* CM_* */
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
    lookup_t lk;
} pair_state_t;

typedef struct {
    int fd;
    uint64_t deadline;
    int timed_out;
    int got_eof;
} hue_io_t;

static int s_fd = -1;
static const char *s_data;
static hue_dev_t s_devs[MAX_DEVICES];
static pair_state_t s_pair;
static int s_listed;
static int s_inv_now;
static int s_dirty;
static int s_seen[MAX_DEVICES];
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

static long clamp_long(long v, long lo, long hi) {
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
        if (c <= 0x20 || c >= 0x7f || c == '/' || c == '\\' || c == '?' || c == '#' || c == '%' || c == '"')
            return 0;
    }
    return 1;
}

static int key_file_path(const char *host, char *out, size_t sz) {
    int n = snprintf(out, sz, "%s/key_%s.txt", s_data, host);
    return (n > 0 && (size_t)n < sz) ? 0 : -1;
}

static int pin_file_path(const char *host, char *out, size_t sz) {
    int n = snprintf(out, sz, "%s/pin_%s.txt", s_data, host);
    return (n > 0 && (size_t)n < sz) ? 0 : -1;
}

static int load_app_key(const char *override_key, const char *host, char *out, size_t sz) {
    if (!sz) return -1;
    out[0] = '\0';
    if (override_key && override_key[0]) {
        if (!app_key_ok(override_key) || strlen(override_key) >= sz) return -1;
        snprintf(out, sz, "%s", override_key);
        return 0;
    }
    if (!plg_host_name_ok(host) || strlen(host) >= 64) return -1;
    char path[256];
    if (key_file_path(host, path, sizeof(path)) != 0) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char raw[KEY_MAX + 2];
    size_t n = fread(raw, 1, sizeof(raw), f);
    int ferr = ferror(f);
    fclose(f);
    if (ferr || n == 0 || n >= sizeof(raw)) return -1;
    while (n > 0 && (raw[n - 1] == '\n' || raw[n - 1] == '\r')) n--;
    if (n == 0 || n >= sz || n >= KEY_MAX || memchr(raw, '\0', n) != NULL) return -1;
    memcpy(out, raw, n);
    out[n] = '\0';
    if (!app_key_ok(out)) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

static int save_app_key(const char *host, const char *key) {
    if (!plg_host_name_ok(host) || strlen(host) >= 64 || !app_key_ok(key)) return -1;
    char path[256];
    if (key_file_path(host, path, sizeof(path)) != 0) return -1;
    return plg_write_file(path, key, 0600);
}

/* Copies validated 64-hex-char pin into expect (when file exists).
 * Returns 0 if missing (first trust allowed) or valid, -1 if empty/unreadable/corrupt (fail closed). */
static int check_and_load_pin(const char *pin_path, char expect[65]) {
    expect[0] = '\0';
    if (!pin_path || !pin_path[0]) return 0;
    FILE *f = fopen(pin_path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char buf[80];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    int ferr = ferror(f);
    fclose(f);
    if (ferr) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    if (n != 64) return -1;
    for (size_t i = 0; i < 64; i++) {
        if (plg_hex_nibble(buf[i]) < 0) return -1;
    }
    memcpy(expect, buf, 65);
    return 0;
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

static void sanitize_log(const char *in, char *out, size_t sz) {
    if (!sz) return;
    size_t n = 0;
    for (const char *p = in ? in : ""; *p && n + 1 < sz; p++) {
        unsigned char c = (unsigned char)*p;
        out[n++] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    out[n] = '\0';
}

/* ---- Minimal depth-aware JSON helpers ---- */

static const char *skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static int is_json_delim(char c) {
    return c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == ',' || c == '}' || c == ']';
}

static int json_is_null(const char *val) {
    val = skip_ws(val);
    return val && strncmp(val, "null", 4) == 0 && is_json_delim(val[4]);
}

/* Returns pointer to the start of the value for direct key `key` in object at `obj`, or NULL.
 * Supports both braced JSON objects ("{...}") and brace-less config fragments from inv_char(). */
static const char *json_field(const char *obj, const char *key) {
    const char *p = skip_ws(obj);
    if (!p || !*p || (*p != '{' && *p != '"')) return NULL;
    size_t klen = strlen(key);
    int depth = (*p == '{') ? 0 : 1;
    int expect_key = (*p == '"') ? 1 : 0;
    for (; *p; p++) {
        if (*p == '{' || *p == '[') {
            depth++;
            if (depth == 1 && *p == '{') expect_key = 1;
        } else if (*p == '}' || *p == ']') {
            if (--depth <= 0) return NULL;
        } else if (depth == 1 && *p == ',') {
            expect_key = 1;
        } else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') p += (*p == '\\' && p[1]) ? 2 : 1;
            if (!*p) return NULL;
            if (depth == 1 && expect_key) {
                expect_key = 0;
                if ((size_t)(p - s) == klen && memcmp(s, key, klen) == 0) {
                    const char *after = skip_ws(p + 1);
                    if (*after == ':') return skip_ws(after + 1);
                }
            }
        } else if (depth == 1 && *p == ':') {
            expect_key = 0;
        }
    }
    return NULL;
}

/* Extract JSON string starting at `val` into `out` (with unescaping).
 * Returns -1 on non-string, missing closing quote, truncation, \u0000, or invalid escape. */
static int json_read_str(const char *val, char *out, size_t sz) {
    if (!sz) return -1;
    out[0] = '\0';
    val = skip_ws(val);
    if (!val || *val != '"') return -1;
    const char *p = val + 1;
    size_t i = 0;
    while (*p && *p != '"') {
        unsigned char uc = (unsigned char)*p++;
        if (uc < 0x20) {
            out[0] = '\0';
            return -1;
        }
        char c = (char)uc;
        if (c == '\\') {
            if (!*p) {
                out[0] = '\0';
                return -1;
            }
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == '"' || e == '\\' || e == '/') c = e;
            else if (e == 'u') {
                unsigned int cp = 0;
                for (int k = 0; k < 4; k++) {
                    int nib = plg_hex_nibble(p[k]);
                    if (nib < 0) {
                        out[0] = '\0';
                        return -1;
                    }
                    cp = (cp << 4) | (unsigned int)nib;
                }
                p += 4;
                if (cp == 0) {
                    out[0] = '\0';
                    return -1;
                }
                if (cp < 0x80) {
                    c = (char)cp;
                } else if (cp < 0x800) {
                    if (i + 2 >= sz) { out[0] = '\0'; return -1; }
                    out[i++] = (char)(0xC0 | (cp >> 6));
                    c = (char)(0x80 | (cp & 0x3F));
                } else {
                    if (i + 3 >= sz) { out[0] = '\0'; return -1; }
                    out[i++] = (char)(0xE0 | (cp >> 12));
                    out[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    c = (char)(0x80 | (cp & 0x3F));
                }
            } else {
                out[0] = '\0';
                return -1;
            }
        }
        if (i + 1 >= sz) {
            out[0] = '\0';
            return -1;
        }
        out[i++] = c;
    }
    if (*p != '"') {
        out[0] = '\0';
        return -1;
    }
    out[i] = '\0';
    return 0;
}

static int json_field_str(const char *obj, const char *key, char *out, size_t sz) {
    if (!sz) return -1;
    out[0] = '\0';
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return -1;
    return json_read_str(v, out, sz);
}

static int json_read_bool(const char *val, int *out) {
    val = skip_ws(val);
    if (!val) return -1;
    if (strncmp(val, "true", 4) == 0 && is_json_delim(val[4])) {
        *out = 1;
        return 0;
    }
    if (strncmp(val, "false", 5) == 0 && is_json_delim(val[5])) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int json_field_bool(const char *obj, const char *key, int dflt) {
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return dflt;
    int b = 0;
    if (json_read_bool(v, &b) == 0) return b;
    if (v[0] == '1' && is_json_delim(v[1])) return 1;
    if (v[0] == '0' && is_json_delim(v[1])) return 0;
    return dflt;
}

static int json_read_long(const char *val, long *out) {
    val = skip_ws(val);
    if (!val || !(*val == '-' || (*val >= '0' && *val <= '9'))) return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val || errno == ERANGE || !is_json_delim(*end)) return -1;
    *out = v;
    return 0;
}

/* Read integer or float JSON number and clamp into [lo, hi] in long (no UB / truncation). */
static int json_read_num_clamped(const char *val, long lo, long hi, long *out) {
    val = skip_ws(val);
    if (!val || !(*val == '-' || (*val >= '0' && *val <= '9'))) return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end != val && is_json_delim(*end)) {
        if (errno == ERANGE) *out = (val[0] == '-') ? lo : hi;
        else *out = clamp_long(v, lo, hi);
        return 0;
    }
    errno = 0;
    char *dend = NULL;
    double dv = strtod(val, &dend);
    if (dend == val || !is_json_delim(*dend) || !(dv == dv)) return -1;
    if (dv >= (double)hi) *out = hi;
    else if (dv <= (double)lo) *out = lo;
    else *out = clamp_long((long)(dv >= 0.0 ? dv + 0.5 : dv - 0.5), lo, hi);
    return 0;
}

static long json_field_num(const char *obj, const char *key, long dflt, long lo, long hi) {
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return dflt;
    long n = 0;
    if (json_read_long(v, &n) != 0 || n < lo || n > hi) return dflt;
    return n;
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
    while (*p && !is_json_delim(*p)) p++;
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

/* Decode HTTP/1.1 chunked transfer body.
 * Always NUL-terminates dst (when dst_sz > 0) before returning.
 * Returns decoded byte count (>=0), or -1 on malformed/overflowing framing. */
static int decode_chunked(const char *src, size_t src_len, char *dst, size_t dst_sz, int *complete) {
    if (complete) *complete = 0;
    if (!dst || dst_sz == 0) return -1;
    dst[0] = '\0';
    size_t pos = 0, out = 0;
    for (;;) {
        if (pos >= src_len) {
            dst[out] = '\0';
            return 0;
        }
        size_t chunk_sz = 0;
        int digits = 0;
        while (pos < src_len) {
            int nib = plg_hex_nibble(src[pos]);
            if (nib < 0) break;
            if (chunk_sz > (SIZE_MAX >> 4)) {
                dst[0] = '\0';
                return -1;
            }
            chunk_sz = (chunk_sz << 4) | (size_t)nib;
            digits++;
            pos++;
        }
        if (!digits) {
            dst[0] = '\0';
            return -1;
        }
        /* Require [ \t]*(;[^\r\n]*)?\r?\n after chunk size */
        while (pos < src_len && (src[pos] == ' ' || src[pos] == '\t')) pos++;
        if (pos < src_len && src[pos] == ';') {
            while (pos < src_len && src[pos] != '\r' && src[pos] != '\n') pos++;
        }
        if (pos >= src_len) {
            dst[out] = '\0';
            return 0;
        }
        if (src[pos] == '\r') {
            if (pos + 1 >= src_len) {
                dst[out] = '\0';
                return 0;
            }
            if (src[pos + 1] != '\n') {
                dst[0] = '\0';
                return -1;
            }
            pos += 2;
        } else if (src[pos] == '\n') {
            pos += 1;
        } else {
            dst[0] = '\0';
            return -1;
        }
        if (chunk_sz == 0) {
            /* Require final empty line (\r\n), allowing optional trailer lines ending in \r\n */
            for (;;) {
                if (pos >= src_len) {
                    dst[out] = '\0';
                    return 0;
                }
                if (src[pos] == '\r') {
                    if (pos + 1 >= src_len) {
                        dst[out] = '\0';
                        return 0;
                    }
                    if (src[pos + 1] != '\n') {
                        dst[0] = '\0';
                        return -1;
                    }
                    pos += 2;
                    break;
                }
                if (src[pos] == '\n') {
                    dst[0] = '\0';
                    return -1;
                }
                while (pos < src_len && src[pos] != '\r' && src[pos] != '\n') pos++;
                if (pos >= src_len) {
                    dst[out] = '\0';
                    return 0;
                }
                if (src[pos] != '\r' || pos + 1 >= src_len) {
                    if (src[pos] == '\r' && pos + 1 >= src_len) {
                        dst[out] = '\0';
                        return 0;
                    }
                    dst[0] = '\0';
                    return -1;
                }
                if (src[pos + 1] != '\n') {
                    dst[0] = '\0';
                    return -1;
                }
                pos += 2;
            }
            if (complete) *complete = 1;
            break;
        }
        if (chunk_sz > src_len - pos) {
            dst[out] = '\0';
            return 0;
        }
        if (chunk_sz >= dst_sz - out) {
            dst[0] = '\0';
            return -1;
        }
        memcpy(dst + out, src + pos, chunk_sz);
        out += chunk_sz;
        pos += chunk_sz;
        /* Require \r\n after every chunk body */
        if (pos >= src_len) {
            dst[out] = '\0';
            return 0;
        }
        if (src[pos] != '\r') {
            dst[0] = '\0';
            return -1;
        }
        if (pos + 1 >= src_len) {
            dst[out] = '\0';
            return 0;
        }
        if (src[pos + 1] != '\n') {
            dst[0] = '\0';
            return -1;
        }
        pos += 2;
    }
    dst[out] = '\0';
    return (int)out;
}

/* Returns 0 when valid non-negative integer found, 1 when header absent, -1 when malformed. */
static int hdr_val_int_ci(const char *hdrs, size_t hdr_len, const char *name, long *out) {
    size_t nlen = strlen(name);
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t llen = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (llen > nlen && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            const char *le = p + llen;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            while (le > v && (le[-1] == ' ' || le[-1] == '\t' || le[-1] == '\r')) le--;
            size_t vlen = (size_t)(le - v);
            if (vlen == 0 || vlen >= 32 || v[0] < '0' || v[0] > '9') return -1;
            char num[32];
            memcpy(num, v, vlen);
            num[vlen] = '\0';
            errno = 0;
            char *ep = NULL;
            long val = strtol(num, &ep, 10);
            if (errno == ERANGE || ep != num + vlen || val < 0) return -1;
            *out = val;
            return 0;
        }
        if (!eol) break;
        p = eol + 1;
    }
    return 1;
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

/* Parse raw HTTP response in raw[0..got) into status code + resp.
 * Returns 1 if response is complete, 0 if more bytes needed, -1 if malformed or truncated. */
static int parse_http_resp(const char *raw, size_t got, int eof, int full,
                           int *code_out, char *resp, size_t resp_sz) {
    if (resp && resp_sz) resp[0] = '\0';
    for (;;) {
        const char *hdr_end = NULL;
        for (size_t i = 0; i + 3 < got; i++) {
            if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                hdr_end = raw + i;
                break;
            }
        }
        if (!hdr_end) return (eof || full) ? -1 : 0;
        size_t hdr_len = (size_t)(hdr_end - raw);
        const char *eol = memchr(raw, '\n', hdr_len);
        size_t line_len = eol ? (size_t)(eol - raw) : hdr_len;
        if (line_len > 0 && raw[line_len - 1] == '\r') line_len--;
        if (line_len < 12 || strncmp(raw, "HTTP/", 5) != 0) return -1;
        const char *sp = memchr(raw, ' ', line_len);
        if (!sp || (size_t)((raw + line_len) - sp) < 4) return -1;
        if (sp[1] < '1' || sp[1] > '5' || sp[2] < '0' || sp[2] > '9' || sp[3] < '0' || sp[3] > '9') return -1;
        if (sp + 4 < raw + line_len && sp[4] != ' ') return -1;
        int code = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + (sp[3] - '0');
        if (code < 100 || code > 599) return -1;

        /* Skip interim 1xx responses (except 101 Switching Protocols) */
        if (code >= 100 && code < 200 && code != 101) {
            size_t consumed = (size_t)((hdr_end + 4) - raw);
            raw += consumed;
            got -= consumed;
            continue;
        }

        const char *body = hdr_end + 4;
        size_t body_len = got - (size_t)(body - raw);
        *code_out = code;

        if (code == 204 || code == 304) {
            if (resp && resp_sz) resp[0] = '\0';
            return 1;
        }
        if (hdr_has_token_ci(raw, hdr_len, "Transfer-Encoding", "chunked")) {
            if (!resp || !resp_sz) return -1;
            int complete = 0;
            int rc = decode_chunked(body, body_len, resp, resp_sz, &complete);
            if (rc < 0) {
                resp[0] = '\0';
                return -1;
            }
            if (complete) return 1;
            resp[0] = '\0';
            return (eof || full) ? -1 : 0;
        }
        long clen = -1;
        int cl_rc = hdr_val_int_ci(raw, hdr_len, "Content-Length", &clen);
        if (cl_rc < 0) return -1;
        if (cl_rc == 0) {
            if ((unsigned long)body_len < (unsigned long)clen) {
                return (eof || full) ? -1 : 0;
            }
            if (resp && resp_sz) {
                if ((size_t)clen >= resp_sz) return -1;
                memcpy(resp, body, (size_t)clen);
                resp[clen] = '\0';
            }
            return 1;
        }
        if (!eof) return full ? -1 : 0;
        if (resp && resp_sz) {
            if (body_len >= resp_sz) return -1;
            memcpy(resp, body, body_len);
            resp[body_len] = '\0';
        }
        return 1;
    }
}

static int wait_fd_deadline(hue_io_t *io, short events) {
    for (;;) {
        if (!plg_running) {
            io->timed_out = 1;
            return -1;
        }
        uint64_t now = plg_mono_ms();
        if (now >= io->deadline) {
            io->timed_out = 1;
            return -1;
        }
        uint64_t rem = io->deadline - now;
        int slice = rem > 250 ? 250 : (int)rem;
        struct pollfd pfd = {.fd = io->fd, .events = events};
        int r = poll(&pfd, 1, slice);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) continue;
        if (pfd.revents & POLLNVAL) return -1;
        return 0;
    }
}

static int hue_io_read(void *ctx, unsigned char *buf, size_t len) {
    hue_io_t *io = (hue_io_t *)ctx;
    for (;;) {
        if (wait_fd_deadline(io, POLLIN) != 0) return -1;
        ssize_t n = recv(io->fd, buf, len, MSG_DONTWAIT);
        if (n > 0) return (int)n;
        if (n == 0) {
            io->got_eof = 1;
            return -1;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        return -1;
    }
}

static int hue_io_write(void *ctx, const unsigned char *buf, size_t len) {
    hue_io_t *io = (hue_io_t *)ctx;
    for (;;) {
        if (wait_fd_deadline(io, POLLOUT) != 0) return -1;
        ssize_t n = send(io->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) return (int)n;
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return -1;
    }
}

static int hue_write_all_plain(hue_io_t *io, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        int n = hue_io_write(io, p, len);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int tcp_connect_ip_deadline(struct in_addr ip, int port, uint64_t deadline) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = ip;
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r != 0 && errno == EINPROGRESS) {
        hue_io_t io = {.fd = fd, .deadline = deadline, .timed_out = 0, .got_eof = 0};
        if (wait_fd_deadline(&io, POLLOUT) == 0) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) r = 0;
        }
    }
    if (r != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int hue_tls_open(tls_conn_t *t, int fd, const char *pin_path, hue_io_t *io) {
    memset(&t->x, 0, sizeof(t->x));
    if (check_and_load_pin(pin_path, t->x.expect) != 0) {
        printf("[-] Hue Bridge TLS pin file is empty or corrupt: refused (delete old pin to re-trust)\n");
        close(fd);
        t->fd = -1;
        return HUE_ERR_PIN_CORRUPT;
    }
    t->x.vtable = &tls_x_vtable;
    t->fd = fd;
    tls_client_init(&t->sc);
    br_ssl_engine_set_x509(&t->sc.eng, &t->x.vtable);
    br_ssl_engine_set_buffer(&t->sc.eng, t->iobuf, sizeof(t->iobuf), 1);
    br_ssl_client_reset(&t->sc, NULL, 0);
    br_sslio_init(&t->ioc, &t->sc.eng, hue_io_read, io, hue_io_write, io);
    if (br_sslio_flush(&t->ioc) != 0) {
        int err = br_ssl_engine_last_error(&t->sc.eng);
        close(fd);
        t->fd = -1;
        if (err == BR_ERR_X509_NOT_TRUSTED) {
            printf("[-] the device shows another key than the pinned one: refused (delete old pin to re-trust)\n");
            return HUE_ERR_PIN;
        }
        if (io->timed_out) return HUE_ERR_NET;
        printf("[-] TLS handshake failed (BearSSL error %d)\n", err);
        return HUE_ERR_TLS;
    }
    if (pin_path && pin_path[0] && !t->x.expect[0]) {
        if (plg_write_file(pin_path, t->x.got, 0644) != 0) {
            printf("[-] failed to persist Hue Bridge TLS pin file\n");
            close(fd);
            t->fd = -1;
            return HUE_ERR_PIN_WRITE;
        }
        printf("[*] pinned the device's key\n");
    }
    return 0;
}

/* Perform one HTTP or HTTPS request to a pre-resolved Hue Bridge IPv4 address.
 * Returns HTTP status code (>0), HUE_ERR_NET, HUE_ERR_TLS, HUE_ERR_PIN, HUE_ERR_PIN_CORRUPT, or HUE_ERR_PIN_WRITE. */
static int hue_http_ip(const char *host, struct in_addr ip, int port, int use_tls,
                       const char *method, const char *path, const char *body,
                       char *resp, size_t resp_sz, uint64_t deadline) {
    if (resp && resp_sz) resp[0] = '\0';
    if (!plg_host_name_ok(host) || strlen(host) >= 64 || port < 1 || port > 65535) return HUE_ERR_NET;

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

    if (!deadline) deadline = plg_mono_ms() + (uint64_t)HTTP_TIMEOUT_MS * 2ULL;
    if (plg_mono_ms() >= deadline) return HUE_ERR_NET;
    int fd = tcp_connect_ip_deadline(ip, port, deadline);
    if (fd < 0) return HUE_ERR_NET;

    hue_io_t io = {.fd = fd, .deadline = deadline, .timed_out = 0, .got_eof = 0};
    size_t got = 0;
    int code = HUE_ERR_NET;

    if (use_tls) {
        static tls_conn_t tc;
        char pin[256];
        if (pin_file_path(host, pin, sizeof(pin)) != 0) {
            close(fd);
            return HUE_ERR_NET;
        }
        int trc = hue_tls_open(&tc, fd, pin, &io);
        if (trc != 0) return trc;
        int wok = tls_write(&tc, req, (size_t)req_len) == 0 &&
                  (!blen || tls_write(&tc, body, blen) == 0);
        if (!wok) {
            tls_close(&tc);
            return HUE_ERR_NET;
        }
        while (got + 1 < sizeof(s_raw) && plg_running && plg_mono_ms() < deadline) {
            int n = br_sslio_read(&tc.ioc, s_raw + got, sizeof(s_raw) - 1 - got);
            if (n <= 0) break;
            got += (size_t)n;
            s_raw[got] = '\0';
            int full = (got + 1 >= sizeof(s_raw));
            int st = parse_http_resp(s_raw, got, 0, full, &code, resp, resp_sz);
            if (st != 0) {
                tls_close(&tc);
                if (st < 0 && resp && resp_sz) resp[0] = '\0';
                return st > 0 ? code : HUE_ERR_NET;
            }
        }
        int tls_err = br_ssl_engine_last_error(&tc.sc.eng);
        tls_close(&tc);
        s_raw[got] = '\0';
        int full = (got + 1 >= sizeof(s_raw));
        if (!io.timed_out && !full && tls_err == BR_ERR_OK &&
            parse_http_resp(s_raw, got, 1, 0, &code, resp, resp_sz) > 0) {
            return code;
        }
        if (resp && resp_sz) resp[0] = '\0';
        return HUE_ERR_NET;
    }

    int wok = hue_write_all_plain(&io, req, (size_t)req_len) == 0 &&
              (!blen || hue_write_all_plain(&io, body, blen) == 0);
    if (!wok) {
        close(fd);
        return HUE_ERR_NET;
    }
    while (got + 1 < sizeof(s_raw) && plg_running && plg_mono_ms() < deadline) {
        int n = hue_io_read(&io, (unsigned char *)s_raw + got, sizeof(s_raw) - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        s_raw[got] = '\0';
        int full = (got + 1 >= sizeof(s_raw));
        int st = parse_http_resp(s_raw, got, 0, full, &code, resp, resp_sz);
        if (st != 0) {
            close(fd);
            if (st < 0 && resp && resp_sz) resp[0] = '\0';
            return st > 0 ? code : HUE_ERR_NET;
        }
    }
    close(fd);
    s_raw[got] = '\0';
    int full = (got + 1 >= sizeof(s_raw));
    if (io.got_eof && !io.timed_out && !full &&
        parse_http_resp(s_raw, got, 1, 0, &code, resp, resp_sz) > 0) {
        return code;
    }
    if (resp && resp_sz) resp[0] = '\0';
    return HUE_ERR_NET;
}

/* Resolve host synchronously with a bounded timeout (used only for foreground commands lacking a fresh cached IP). */
static int resolve_host_bounded(const char *host, struct in_addr *out, lookup_t *cache, uint64_t deadline) {
    if (plg_parse_ipv4(host, out) == 0) return 0;
    uint64_t now = plg_mono_ms();
    if (cache && strcmp(cache->host, host) == 0 && cache->ip.s_addr &&
        !cache->fresh && now < cache->again) {
        *out = cache->ip;
        return 0;
    }
    int wait_ms = 1000;
    if (deadline) {
        if (now >= deadline) return -1;
        uint64_t rem = deadline - now;
        if (rem < (uint64_t)wait_ms) wait_ms = (int)rem;
        if (wait_ms < 1) wait_ms = 1;
    }
    char ip_txt[16];
    if (plg_lookup(host, ip_txt, wait_ms) != 0 || plg_parse_ipv4(ip_txt, out) != 0) return -1;
    if (cache && strcmp(cache->host, host) == 0) {
        lookup_stop(cache);
        cache->ip = *out;
        cache->fresh = 0;
        cache->ended = plg_mono_ms();
        cache->again = cache->ended + LOOKUP_KEEP_MS;
    }
    return 0;
}

/* ---- Hue JSON response helpers ---- */

/* Inspect Hue array response (e.g. [{"error":{"type":101,"description":"..."}}] or [{"success":{...}}]).
 * Returns:
 *   0  if at least one valid "success" object was found and no error element was found
 *  >0  Hue error type (e.g. 101) with truncated description in err_desc
 *  -1  not a valid Hue JSON array response (unclosed, trailing garbage, empty, truncated username, etc.) */
static int parse_hue_array(const char *json, char *username_out, size_t user_sz,
                           char *err_desc, size_t err_sz) {
    if (username_out && user_sz) username_out[0] = '\0';
    if (err_desc && err_sz) err_desc[0] = '\0';
    const char *p = skip_ws(json);
    if (!p || *p != '[') return -1;
    p = skip_ws(p + 1);
    int saw_valid = 0;
    int saw_err = 0;
    int err_type = 0;
    while (p && *p && *p != ']') {
        if (*p != '{') return -1;
        const char *next = json_skip_elem(p);
        if (!next || next <= p) return -1;

        const char *ev = json_field(p, "error");
        if (ev) {
            if (*ev != '{') return -1;
            saw_valid = 1;
            if (!saw_err) {
                long t = 0;
                if (json_read_long(json_field(ev, "type"), &t) == 0 && t > 0 && t <= INT_MAX) {
                    err_type = (int)t;
                } else {
                    err_type = 1;
                }
                if (err_desc && err_sz) {
                    const char *dv = json_field(ev, "description");
                    char raw_desc[512];
                    if (dv && json_read_str(dv, raw_desc, sizeof(raw_desc)) == 0) {
                        truncate_reason(raw_desc, err_desc, err_sz - 1);
                    }
                }
                saw_err = 1;
            }
        }
        const char *sv = json_field(p, "success");
        if (sv) {
            if (*sv != '{') return -1;
            saw_valid = 1;
            if (username_out && user_sz) {
                const char *uv = json_field(sv, "username");
                if (uv && json_read_str(uv, username_out, user_sz) != 0) return -1;
            }
        }
        p = skip_ws(next);
        if (*p == ',') {
            p = skip_ws(p + 1);
            if (*p == ']') return -1;
        } else if (*p != ']') {
            return -1;
        }
    }
    if (!p || *p != ']') return -1;
    if (*skip_ws(p + 1) != '\0') return -1;
    if (!saw_valid) return -1;
    return saw_err ? err_type : 0;
}

static const char *http_err_reason(int code) {
    if (code == HUE_ERR_PIN_WRITE) return "Failed to save Hue Bridge TLS pin";
    if (code == HUE_ERR_PIN_CORRUPT) return "Hue Bridge TLS pin file is corrupt";
    if (code == HUE_ERR_PIN) return "Hue Bridge TLS certificate changed";
    if (code == HUE_ERR_TLS) return "Hue Bridge TLS handshake failed";
    return "Hue Bridge unreachable";
}

/* ---- Device tracking ---- */

static void reset_lookup(lookup_t *l, const char *host) {
    lookup_stop(l);
    memset(l, 0, sizeof(*l));
    if (host && strlen(host) < sizeof(l->host)) snprintf(l->host, sizeof(l->host), "%s", host);
}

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
                     char *app_key, size_t key_sz, int *app_key_bad, int *bri_step, int *trans_ds) {
    host[0] = '\0';
    if (json_field_str(cfg, "host", host, host_sz) != 0) host[0] = '\0';
    if (!host[0] && json_field_str(cfg, "ip_address", host, host_sz) != 0) host[0] = '\0';
    *port = (int)json_field_num(cfg, "port", 443, 1, 65535);
    *use_tls = (*port == 443) || json_field_bool(cfg, "use_tls", 1);
    char ttype[16];
    json_field_str(cfg, "target_type", ttype, sizeof(ttype));
    *is_group = plg_streq(ttype, "group");
    if (json_field_str(cfg, "target_id", target_id, tid_sz) != 0 || !target_id[0]) {
        snprintf(target_id, tid_sz, "1");
    }
    app_key[0] = '\0';
    if (app_key_bad) *app_key_bad = 0;
    const char *kv = json_field(cfg, "app_key");
    if (kv && !json_is_null(kv)) {
        if (json_read_str(kv, app_key, key_sz) != 0) {
            app_key[0] = '\0';
            if (app_key_bad) *app_key_bad = 1;
        } else if (app_key[0] && !app_key_ok(app_key)) {
            if (app_key_bad) *app_key_bad = 1;
        }
    }
    *bri_step = (int)json_field_num(cfg, "brightness_step", 10, 1, 100);
    *trans_ds = (int)json_field_num(cfg, "transition_ds", 4, 0, 65535);
}

static void update_dev_cfg(hue_dev_t *d, const char *host, int port, int use_tls,
                           int is_group, const char *target_id, const char *app_key,
                           int app_key_bad, int bri_step, int trans_ds) {
    int host_changed = strcmp(d->host, host) != 0;
    int target_changed = host_changed || d->port != port || d->use_tls != use_tls ||
                         d->is_group != is_group || strcmp(d->target_id, target_id) != 0 ||
                         strcmp(d->app_key, app_key) != 0 || d->app_key_bad != app_key_bad;
    snprintf(d->host, sizeof(d->host), "%s", host);
    if (host_changed) reset_lookup(&d->lk, host);
    d->port = port;
    d->use_tls = use_tls;
    d->is_group = is_group;
    snprintf(d->target_id, sizeof(d->target_id), "%s", target_id);
    snprintf(d->app_key, sizeof(d->app_key), "%s", app_key);
    d->app_key_bad = app_key_bad;
    d->bri_step = bri_step;
    d->trans_ds = trans_ds;
    if (target_changed) {
        d->known = 0;
        d->available = 0;
        d->on = 0;
        d->bri = 0;
        d->ct = 0;
        d->hue = -1;
        d->colormode = CM_UNKNOWN;
        d->poll_ms = POLL_MS;
        d->next_poll = 0;
    }
}

static int parse_colormode(const char *obj) {
    char cm[16];
    if (json_field_str(obj, "colormode", cm, sizeof(cm)) != 0) return CM_UNKNOWN;
    if (strcmp(cm, "ct") == 0) return CM_CT;
    if (strcmp(cm, "hs") == 0) return CM_HS;
    if (strcmp(cm, "xy") == 0) return CM_XY;
    return CM_UNKNOWN;
}

static int extract_target_on(int is_group, const char *json, int *on_out) {
    const char *p = skip_ws(json);
    if (!p || *p != '{') return -1;
    if (is_group) {
        const char *st = json_field(json, "state");
        if (st && *st == '{' && json_read_bool(json_field(st, "any_on"), on_out) == 0) return 0;
        const char *act = json_field(json, "action");
        if (act && *act == '{' && json_read_bool(json_field(act, "on"), on_out) == 0) return 0;
        return -1;
    }
    const char *st = json_field(json, "state");
    if (st && *st == '{' && json_read_bool(json_field(st, "on"), on_out) == 0) return 0;
    return -1;
}

static int extract_target_ct(int is_group, const char *json, int *ct_out) {
    const char *p = skip_ws(json);
    if (!p || *p != '{') return -1;
    const char *sub = is_group ? json_field(json, "action") : json_field(json, "state");
    long v = 0;
    if (sub && *sub == '{' && json_read_long(json_field(sub, "ct"), &v) == 0 && v >= 153 && v <= 500) {
        *ct_out = (int)v;
        return 0;
    }
    return -1;
}

static int apply_state_json(hue_dev_t *d, const char *json) {
    int avail = 1;
    int on = 0;
    if (extract_target_on(d->is_group, json, &on) != 0) return -1;

    int bri = d->bri;
    int ct = d->ct;
    int hue = d->hue;
    int cm = d->colormode;
    long v = 0;

    int got_ct = 0, got_hue = 0;
    if (d->is_group) {
        const char *act = json_field(json, "action");
        if (act && *act == '{') {
            if (json_read_long(json_field(act, "bri"), &v) == 0 && v >= 1 && v <= 254) bri = (int)v;
            if (json_read_long(json_field(act, "ct"), &v) == 0 && v >= 153 && v <= 500) { ct = (int)v; got_ct = 1; }
            if (json_read_long(json_field(act, "hue"), &v) == 0 && v >= 0 && v <= 65535) { hue = (int)v; got_hue = 1; }
            int pcm = parse_colormode(act);
            if (pcm != CM_UNKNOWN) cm = pcm;
            else if (got_ct && !got_hue) cm = CM_CT;
            else if (got_hue && !got_ct) cm = CM_HS;
        }
    } else {
        const char *st = json_field(json, "state");
        if (st && *st == '{') {
            int reach = 1;
            if (json_read_bool(json_field(st, "reachable"), &reach) == 0) avail = reach;
            if (json_read_long(json_field(st, "bri"), &v) == 0 && v >= 1 && v <= 254) bri = (int)v;
            if (json_read_long(json_field(st, "ct"), &v) == 0 && v >= 153 && v <= 500) { ct = (int)v; got_ct = 1; }
            if (json_read_long(json_field(st, "hue"), &v) == 0 && v >= 0 && v <= 65535) { hue = (int)v; got_hue = 1; }
            int pcm = parse_colormode(st);
            if (pcm != CM_UNKNOWN) cm = pcm;
            else if (got_ct && !got_hue) cm = CM_CT;
            else if (got_hue && !got_ct) cm = CM_HS;
        }
    }
    int changed = !d->known || d->available != avail || d->on != on ||
                  d->bri != bri || d->ct != ct || d->hue != hue || d->colormode != cm;
    d->known = 1;
    d->available = avail;
    d->on = on;
    d->bri = bri;
    d->ct = ct;
    d->hue = hue;
    d->colormode = cm;
    if (changed) mark_dirty();
    return 0;
}

/* Query GET /api/<key>/<lights|groups>/<id>. Returns HTTP code (>0) or HUE_ERR_*. */
static int fetch_target_state(const char *host, struct in_addr ip, int port, int use_tls,
                              const char *key, int is_group, const char *target_id,
                              char *resp, size_t resp_sz, uint64_t deadline) {
    char path[256];
    snprintf(path, sizeof(path), "/api/%s/%s/%s", key, is_group ? "groups" : "lights", target_id);
    return hue_http_ip(host, ip, port, use_tls, "GET", path, NULL, resp, resp_sz, deadline);
}

static int poll_device(hue_dev_t *d) {
    uint64_t now = plg_mono_ms();
    char key[KEY_MAX];
    if (d->app_key_bad || !plg_host_name_ok(d->host) || strlen(d->host) >= 64 ||
        load_app_key(d->app_key, d->host, key, sizeof(key)) != 0 || !target_id_ok(d->target_id)) {
        if (!d->known || d->available != 0) {
            d->known = 1;
            d->available = 0;
            mark_dirty();
        }
        d->next_poll = now + POLL_MAX_MS;
        return 1;
    }
    int lk_st = lookup_ip(&d->lk);
    if (lk_st == 0) return 0; /* async lookup running */
    if (lk_st < 0) {
        if (!d->known || d->available != 0) {
            d->known = 1;
            d->available = 0;
            mark_dirty();
        }
        d->poll_ms = d->poll_ms * 2 > POLL_MAX_MS ? POLL_MAX_MS : d->poll_ms * 2;
        d->next_poll = now + (uint64_t)d->poll_ms;
        return 1;
    }
    int code = fetch_target_state(d->host, d->lk.ip, d->port, d->use_tls, key, d->is_group,
                                  d->target_id, s_resp, sizeof(s_resp), 0);
    if (code == 200 && apply_state_json(d, s_resp) == 0) {
        d->poll_ms = POLL_MS;
        d->next_poll = now + (uint64_t)d->poll_ms;
        return 1;
    }
    if (code == HUE_ERR_NET) lookup_doubt(&d->lk);
    if (!d->known || d->available != 0) {
        d->known = 1;
        d->available = 0;
        mark_dirty();
    }
    d->poll_ms = d->poll_ms * 2 > POLL_MAX_MS ? POLL_MAX_MS : d->poll_ms * 2;
    d->next_poll = now + (uint64_t)d->poll_ms;
    return 1;
}

static int mireds_to_kelvin(int mireds) {
    if (mireds < 153 || mireds > 500) return 3000;
    return clamp_int((1000000 + mireds / 2) / mireds, 2000, 6500);
}

static void send_state_report(void) {
    static uint64_t session, seq;
    static char all[3950];
    size_t n = 1;
    if (!session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
        if (!session) session = 1;
    }
    all[0] = '[';
    all[1] = '\0';
    for (int i = 0; i < MAX_DEVICES; i++) {
        hue_dev_t *d = &s_devs[i];
        if (!d->used || !d->report || !d->known) continue;
        char id_esc[140], level[16] = "null", ctemp[16] = "null", hue_s[16] = "null", one[320];
        plg_json_escape(d->id, id_esc, sizeof(id_esc));
        if (d->available && d->on) {
            if (d->bri >= 1 && d->bri <= 254) {
                int p = (d->bri * 10000 + 127) / 254;
                p = clamp_int(p, 0, 10000);
                snprintf(level, sizeof(level), "%d.%04d", p / 10000, p % 10000);
            }
            if (d->colormode == CM_CT && d->ct >= 153 && d->ct <= 500) {
                int k = mireds_to_kelvin(d->ct);
                int p = ((k - 2000) * 10000 + 2250) / 4500;
                p = clamp_int(p, 0, 10000);
                snprintf(ctemp, sizeof(ctemp), "%d.%04d", p / 10000, p % 10000);
            } else if (d->colormode == CM_HS && d->hue >= 0 && d->hue <= 65535) {
                int p = (int)(((long)d->hue * 10000L + 32767L) / 65535L);
                if (p < 0) p = 0;
                if (p > 10000) p = 10000;
                snprintf(hue_s, sizeof(hue_s), "%d.%04d", p / 10000, p % 10000);
            }
        }
        int k = snprintf(one, sizeof(one),
                         "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\",\"level\":%s,\"color_temp\":%s,\"hue\":%s}",
                         n > 1 ? "," : "", id_esc,
                         d->available ? "true" : "false",
                         !d->available ? "unknown" : (d->on ? "on" : "off"),
                         level, ctemp, hue_s);
        if (k < 0 || n + (size_t)k + 2 > sizeof(all)) break;
        memcpy(all + n, one, (size_t)k + 1);
        n += (size_t)k;
    }
    if (n == 1) return;
    strcpy(all + n, "]");
    plg_state_send(s_fd, ID, session, ++seq, all);
}

/* ---- Inventory callbacks ---- */

static void on_inv_device(const char *dev, const char *cfg) {
    char plugin[32], id[64], state_src[32];
    if (json_field_str(dev, "plugin", plugin, sizeof(plugin)) != 0 || strcmp(plugin, ID) != 0) return;
    if (json_field_str(dev, "id", id, sizeof(id)) != 0 || !id[0]) return;
    char host[64], target_id[32], app_key[KEY_MAX];
    int port, use_tls, is_group, app_key_bad, bri_step, trans_ds;
    read_cfg(cfg, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), app_key, sizeof(app_key), &app_key_bad, &bri_step, &trans_ds);
    if (!host[0]) return;
    hue_dev_t *d = alloc_dev(id);
    if (!d) return;
    update_dev_cfg(d, host, port, use_tls, is_group, target_id, app_key, app_key_bad, bri_step, trans_ds);
    json_field_str(dev, "stateSource", state_src, sizeof(state_src));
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
            lookup_stop(&s_devs[i].lk);
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
        }
    }
}

/* ---- Pairing state machine ---- */

static void stop_pairing(void) {
    lookup_stop(&s_pair.lk);
    s_pair.active = 0;
}

static void start_pairing(const char *buf, const plg_msg_t *m) {
    char host[64], target_id[32], app_key[KEY_MAX], hub_name[64], clean_name[20];
    int port, use_tls, is_group, app_key_bad, bri_step, trans_ds;
    const char *cfg = json_field(buf, "config");
    const char *src = (cfg && *cfg == '{') ? cfg : buf;
    read_cfg(src, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), app_key, sizeof(app_key), &app_key_bad, &bri_step, &trans_ds);
    if (!host[0]) {
        if (json_field_str(buf, "host", host, sizeof(host)) != 0) host[0] = '\0';
        if (!host[0] && json_field_str(buf, "ip_address", host, sizeof(host)) != 0) host[0] = '\0';
    }
    if (src != buf && !json_field(src, "port") && json_field(buf, "port")) {
        port = (int)json_field_num(buf, "port", 443, 1, 65535);
        use_tls = (port == 443) || json_field_bool(src, "use_tls", json_field_bool(buf, "use_tls", 1));
    }
    if (!host[0] || !plg_host_name_ok(host) || strlen(host) >= sizeof(s_pair.host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter a valid Hue Bridge IPv4 address or hostname", "");
        stop_pairing();
        return;
    }
    json_field_str(buf, "hub_name", hub_name, sizeof(hub_name));
    sanitize_hub_name(hub_name, clean_name, sizeof(clean_name));

    uint64_t timeout_ms = PAIR_TIMEOUT_MS;
    long t_cfg = json_field_num(buf, "timeout_s", -1, 1, 60);
    if (t_cfg < 0 && src != buf) t_cfg = json_field_num(src, "timeout_s", -1, 1, 60);
    if (t_cfg > 0) timeout_ms = (uint64_t)t_cfg * 1000ULL;

    stop_pairing();
    memset(&s_pair, 0, sizeof(s_pair));
    s_pair.active = 1;
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.port = port;
    s_pair.use_tls = use_tls;
    snprintf(s_pair.devicetype, sizeof(s_pair.devicetype), "harmony-ng#%s", clean_name);
    s_pair.started = plg_mono_ms();
    s_pair.deadline = s_pair.started + timeout_ms;
    s_pair.next_try = s_pair.started;
    snprintf(s_pair.lk.host, sizeof(s_pair.lk.host), "%s", host);
    s_pair.told_confirm = 1;
    plg_status(ID, 1, "start_pair", "confirm_on_device",
               "Press the link button on your Hue Bridge", "");
    (void)m;
    printf("[*] " ID ": pairing started\n");
}

static void pair_step(void) {
    if (!s_pair.active) return;
    uint64_t now = plg_mono_ms();
    if (now >= s_pair.deadline) {
        plg_status(ID, 0, "start_pair", "error",
                   "Timed out waiting for the Hue Bridge link button", "");
        stop_pairing();
        return;
    }
    if (now < s_pair.next_try) {
        due(s_pair.next_try < s_pair.deadline ? s_pair.next_try : s_pair.deadline);
        return;
    }

    int lk_st = lookup_ip(&s_pair.lk);
    if (lk_st == 0) {
        due(s_pair.deadline);
        return;
    }
    int code = HUE_ERR_NET;
    if (lk_st > 0) {
        char body[96];
        snprintf(body, sizeof(body), "{\"devicetype\":\"%s\"}", s_pair.devicetype);
        code = hue_http_ip(s_pair.host, s_pair.lk.ip, s_pair.port, s_pair.use_tls, "POST", "/api",
                           body, s_resp, sizeof(s_resp), 0);
    }
    now = plg_mono_ms();

    if (code == HUE_ERR_PIN_WRITE) {
        plg_status(ID, 0, "start_pair", "error", "Failed to save Hue Bridge TLS pin file", "");
        stop_pairing();
        return;
    }
    if (code == HUE_ERR_PIN_CORRUPT) {
        plg_status(ID, 0, "start_pair", "error",
                   "Hue Bridge TLS pin file is corrupt (delete old pin to re-trust)", "");
        stop_pairing();
        return;
    }
    if (code == HUE_ERR_PIN) {
        plg_status(ID, 0, "start_pair", "error",
                   "Hue Bridge TLS certificate changed (delete old pin to re-trust)", "");
        stop_pairing();
        return;
    }
    if (code == HUE_ERR_TLS) {
        plg_status(ID, 0, "start_pair", "error", "Hue Bridge TLS handshake failed", "");
        stop_pairing();
        return;
    }
    if (code == 404 || code == 405 || (code >= 300 && code < 400)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "HTTP %d from Hue Bridge during pairing", code);
        plg_status(ID, 0, "start_pair", "error", msg, "");
        stop_pairing();
        return;
    }
    if (code == 200) {
        char username[KEY_MAX], err_desc[112];
        int err = parse_hue_array(s_resp, username, sizeof(username), err_desc, sizeof(err_desc));
        if (err == 0 && username[0]) {
            if (save_app_key(s_pair.host, username) == 0) {
                plg_status(ID, 1, "start_pair", "done", "Paired with Philips Hue Bridge", "");
                printf("[+] " ID ": paired with bridge\n");
                for (int i = 0; i < MAX_DEVICES; i++) {
                    if (s_devs[i].used && strcmp(s_devs[i].host, s_pair.host) == 0) {
                        s_devs[i].poll_ms = POLL_MS;
                        s_devs[i].next_poll = 0;
                    }
                }
            } else {
                plg_status(ID, 0, "start_pair", "error", "Failed to save Hue app key", "");
            }
            stop_pairing();
            return;
        }
        if (err == 101) {
            if (now >= s_pair.deadline) {
                plg_status(ID, 0, "start_pair", "error",
                           "Timed out waiting for the Hue Bridge link button", "");
                stop_pairing();
                return;
            }
            uint64_t next = now + PAIR_POLL_MS;
            if (next > s_pair.deadline) next = s_pair.deadline;
            s_pair.next_try = next;
            due(next);
            return;
        }
        char msg[160];
        if (err > 0 && err_desc[0]) snprintf(msg, sizeof(msg), "Hue error %d: %s", err, err_desc);
        else if (err > 0) snprintf(msg, sizeof(msg), "Hue error %d", err);
        else snprintf(msg, sizeof(msg), "Unexpected response from Hue Bridge");
        plg_status(ID, 0, "start_pair", "error", msg, "");
        stop_pairing();
        return;
    }
    if (code == HUE_ERR_NET && lk_st > 0) lookup_doubt(&s_pair.lk);
    if (now >= s_pair.deadline) {
        char msg[96];
        if (code > 0) snprintf(msg, sizeof(msg), "HTTP %d from Hue Bridge during pairing", code);
        else snprintf(msg, sizeof(msg), "Could not reach Hue Bridge");
        plg_status(ID, 0, "start_pair", "error", msg, "");
        stop_pairing();
        return;
    }
    uint64_t next = now + PAIR_POLL_MS;
    if (next > s_pair.deadline) next = s_pair.deadline;
    s_pair.next_try = next;
    due(next);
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

static int deg_to_hue(int deg) {
    deg = clamp_int(deg, 0, 360);
    return clamp_int((deg * 65535 + 180) / 360, 0, 65535);
}

static int is_repeat_cmd(const char *cmd) {
    return plg_streq(cmd, "BrightnessUp") || plg_streq(cmd, "BrightnessDown");
}

static void reply_hue_result(const plg_msg_t *m, int code, const char *resp, hue_dev_t *d,
                             int did_on, int new_on, int new_bri, int bri_delta,
                             int new_ct, int new_hue, int new_cm) {
    if (code < 0) {
        if (d) {
            if (code == HUE_ERR_NET) lookup_doubt(&d->lk);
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
        if (bri_delta != 0) {
            if (d->bri >= 1 && d->bri <= 254) {
                int nb = clamp_int(d->bri + bri_delta, 1, 254);
                if (d->bri != nb) {
                    d->bri = nb;
                    changed = 1;
                }
            }
            d->next_poll = plg_mono_ms() + (uint64_t)(POLL_MS < 500 ? POLL_MS : 500);
        } else {
            d->next_poll = plg_mono_ms() + (uint64_t)POLL_MS;
        }
        if (did_on && d->on != new_on) {
            d->on = new_on;
            changed = 1;
        }
        if (new_bri >= 1 && new_bri <= 254 && d->bri != new_bri) {
            d->bri = new_bri;
            changed = 1;
        }
        if (new_ct >= 153 && new_ct <= 500 && d->ct != new_ct) {
            d->ct = new_ct;
            changed = 1;
        }
        if (new_hue >= 0 && new_hue <= 65535 && d->hue != new_hue) {
            d->hue = new_hue;
            changed = 1;
        }
        if (new_cm >= 0 && d->colormode != new_cm) {
            d->colormode = new_cm;
            changed = 1;
        }
        if (changed) mark_dirty();
    }
    plg_reply(s_fd, m, 1, NULL);
}

static void handle_command(const char *buf, const plg_msg_t *m) {
    char cmd[512], dev_id[64], log_dev[64];
    if (json_field_str(buf, "command", cmd, sizeof(cmd)) != 0) cmd[0] = '\0';
    if (json_field_str(buf, "device_id", dev_id, sizeof(dev_id)) != 0) dev_id[0] = '\0';
    if (!cmd[0]) {
        if (m->id[0]) plg_reply(s_fd, m, 0, "Missing command");
        return;
    }
    sanitize_log(dev_id, log_dev, sizeof(log_dev));

    const char *cfg = json_field(buf, "config");
    const char *cfg_obj = (cfg && *cfg == '{') ? cfg : "";
    char host[64], target_id[32], cfg_key[KEY_MAX], key[KEY_MAX];
    int port, use_tls, is_group, app_key_bad, bri_step, trans_ds;
    read_cfg(cfg_obj, host, sizeof(host), &port, &use_tls, &is_group,
             target_id, sizeof(target_id), cfg_key, sizeof(cfg_key), &app_key_bad, &bri_step, &trans_ds);

    if (m->is_release) {
        plg_reply(s_fd, m, 1, NULL);
        return;
    }
    if (m->is_repeat && !is_repeat_cmd(cmd)) {
        plg_reply(s_fd, m, 1, NULL);
        return;
    }
    if (m->stale) {
        plg_reply(s_fd, m, 0, "Repeat waited too long");
        return;
    }
    if (!host[0] || !plg_host_name_ok(host) || strlen(host) >= sizeof(host)) {
        plg_reply(s_fd, m, 0, "Invalid Hue Bridge address");
        return;
    }
    if (!target_id_ok(target_id)) {
        plg_reply(s_fd, m, 0, "Invalid target ID");
        return;
    }
    if (app_key_bad) {
        plg_reply(s_fd, m, 0, "Invalid app key in device config");
        return;
    }
    if (load_app_key(cfg_key, host, key, sizeof(key)) != 0) {
        plg_reply(s_fd, m, 0, "Not paired with Hue Bridge");
        return;
    }

    hue_dev_t *d = dev_id[0] ? alloc_dev(dev_id) : NULL;
    if (d) {
        update_dev_cfg(d, host, port, use_tls, is_group, target_id, cfg_key, app_key_bad, bri_step, trans_ds);
    }

    uint64_t cmd_deadline = plg_mono_ms() + (uint64_t)HTTP_TIMEOUT_MS * 2ULL;
    struct in_addr ip;
    if (resolve_host_bounded(host, &ip, d ? &d->lk : NULL, cmd_deadline) != 0) {
        reply_hue_result(m, HUE_ERR_NET, "", d, 0, 0, 0, 0, 0, -1, -1);
        return;
    }

    char path[256], body[192];
    snprintf(path, sizeof(path), "/api/%s/%s/%s/%s",
             key, is_group ? "groups" : "lights", target_id, is_group ? "action" : "state");

    int did_on = 0, new_on = 0, new_bri = 0, bri_delta = 0, new_ct = 0, new_hue = -1, new_cm = -1;
    const char *c = cmd;
    const char *by_val = json_field(buf, "by");
    int has_by = by_val && !json_is_null(by_val);

    if (plg_streq(c, "PowerOn")) {
        did_on = 1; new_on = 1;
        snprintf(body, sizeof(body), "{\"on\":true,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "PowerOff")) {
        did_on = 1; new_on = 0;
        snprintf(body, sizeof(body), "{\"on\":false,\"transitiontime\":%d}", trans_ds);
    } else if (plg_streq(c, "PowerToggle")) {
        int cur_on = 0;
        int gcode = fetch_target_state(host, ip, port, use_tls, key, is_group, target_id,
                                       s_resp, sizeof(s_resp), cmd_deadline);
        if (gcode != 200) {
            reply_hue_result(m, gcode, s_resp, d, 0, 0, 0, 0, 0, -1, -1);
            return;
        }
        if (extract_target_on(is_group, s_resp, &cur_on) != 0) {
            plg_reply(s_fd, m, 0, "Invalid state response from Hue Bridge");
            return;
        }
        if (d) apply_state_json(d, s_resp);
        did_on = 1;
        new_on = !cur_on;
        snprintf(body, sizeof(body), "{\"on\":%s,\"transitiontime\":%d}", new_on ? "true" : "false", trans_ds);
    } else if (plg_streq(c, "Brightness")) {
        if (has_by) {
            long by = 0;
            if (json_read_num_clamped(by_val, -100, 100, &by) != 0) {
                plg_reply(s_fd, m, 0, "Brightness needs a numeric by value");
                return;
            }
            int delta = pct_to_bri_delta((int)by);
            if (delta == 0) {
                plg_reply(s_fd, m, 1, NULL);
                return;
            }
            bri_delta = delta;
            if (delta > 0) {
                did_on = 1; new_on = 1;
                snprintf(body, sizeof(body), "{\"on\":true,\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
            } else {
                snprintf(body, sizeof(body), "{\"bri_inc\":%d,\"transitiontime\":%d}", delta, trans_ds);
            }
        } else {
            long val = json_field_num(buf, "value", -1, 0, 100);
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
        int delta = pct_to_bri_delta(up ? bri_step : -bri_step);
        bri_delta = delta;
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
        if (has_by) {
            long by = 0;
            if (json_read_num_clamped(by_val, -4500, 4500, &by) != 0) {
                plg_reply(s_fd, m, 0, "White needs a numeric by value");
                return;
            }
            if (by == 0) {
                plg_reply(s_fd, m, 1, NULL);
                return;
            }
            int cur_mired = (d && d->ct >= 153 && d->ct <= 500) ? d->ct : 0;
            if (cur_mired == 0) {
                int gcode = fetch_target_state(host, ip, port, use_tls, key, is_group, target_id,
                                               s_resp, sizeof(s_resp), cmd_deadline);
                if (gcode != 200) {
                    reply_hue_result(m, gcode, s_resp, d, 0, 0, 0, 0, 0, -1, -1);
                    return;
                }
                if (d) apply_state_json(d, s_resp);
                if (extract_target_ct(is_group, s_resp, &cur_mired) != 0) {
                    plg_reply(s_fd, m, 0, "Current color temperature is unknown");
                    return;
                }
            }
            int cur_k = mireds_to_kelvin(cur_mired);
            long target_k = clamp_long((long)cur_k + by, 2000, 6500);
            new_ct = kelvin_to_mireds((int)target_k);
            if (new_ct == cur_mired) {
                if (by > 0 && cur_mired > 153) new_ct = cur_mired - 1;
                else if (by < 0 && cur_mired < 500) new_ct = cur_mired + 1;
            }
        } else {
            long val = json_field_num(buf, "value", -1, 2000, 6500);
            if (val < 0) {
                plg_reply(s_fd, m, 0, "White needs a value from 2000 to 6500");
                return;
            }
            new_ct = kelvin_to_mireds((int)val);
        }
        did_on = 1; new_on = 1; new_cm = CM_CT;
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "Color")) {
        long val = json_field_num(buf, "value", -1, 0, 360);
        if (val < 0) {
            plg_reply(s_fd, m, 0, "Color needs a value from 0 to 360");
            return;
        }
        did_on = 1; new_on = 1; new_hue = deg_to_hue((int)val); new_cm = CM_HS;
        snprintf(body, sizeof(body), "{\"on\":true,\"hue\":%d,\"sat\":254,\"transitiontime\":%d}", new_hue, trans_ds);
    } else if (plg_streq(c, "Alert")) {
        snprintf(body, sizeof(body), "{\"alert\":\"select\"}");
    } else if (plg_streq(c, "ColorTempWarm")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(2700); new_cm = CM_CT;
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "ColorTempNeutral")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(4000); new_cm = CM_CT;
        snprintf(body, sizeof(body), "{\"on\":true,\"ct\":%d,\"transitiontime\":%d}", new_ct, trans_ds);
    } else if (plg_streq(c, "ColorTempCool")) {
        did_on = 1; new_on = 1; new_ct = kelvin_to_mireds(6500); new_cm = CM_CT;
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

    int code = hue_http_ip(host, ip, port, use_tls, "PUT", path, body, s_resp, sizeof(s_resp), cmd_deadline);
    printf("[*] " ID ": device %s: %s -> %d\n", log_dev, c, code);
    reply_hue_result(m, code, s_resp, d, did_on, new_on, new_bri, bri_delta, new_ct, new_hue, new_cm);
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
    if (json_field_str(buf, "id", msg.id, sizeof(msg.id)) != 0) msg.id[0] = '\0';
    if (json_field_str(buf, "action", msg.action, sizeof(msg.action)) != 0) strcpy(msg.action, "tap");
    msg.is_press = strcmp(msg.action, "press") == 0;
    msg.is_repeat = strcmp(msg.action, "repeat") == 0;
    msg.is_release = strcmp(msg.action, "release") == 0;
    msg.is_tap = !msg.is_press && !msg.is_repeat && !msg.is_release;
    {
        long ts = 0;
        const char *tsv = json_field(buf, "ts");
        if (tsv && !json_is_null(tsv)) {
            if (json_read_long(tsv, &ts) == 0 && ts > 0) {
                msg.stale = msg.is_repeat && plg_mono_ms() > (uint64_t)ts + PLG_STALE_REPEAT_MS;
            } else {
                char ts_str[24] = "";
                if (json_read_str(tsv, ts_str, sizeof(ts_str)) == 0) {
                    uint64_t t = strtoull(ts_str, NULL, 10);
                    msg.stale = msg.is_repeat && t && plg_mono_ms() > t + PLG_STALE_REPEAT_MS;
                } else {
                    msg.stale = 0;
                }
            }
        } else {
            msg.stale = 0;
        }
    }
    if (plg_streq(msg.action, "start_pair")) {
        start_pairing(buf, &msg);
        return;
    }
    if (plg_streq(msg.action, "cancel_pair")) {
        stop_pairing();
        return;
    }
    handle_command(buf, &msg);
}

static void drain_commands(char *buf, size_t buf_sz) {
    for (int n = 0; n < 16 && plg_running; n++) {
        if (plg_recv(s_fd, buf, buf_sz, 0) <= 0) break;
        handle_datagram(buf);
    }
}

int main(int argc, char **argv) {
    char sock_path[128], buf[4096];
    static inv_t inv = {.fd = -1};
    s_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (s_fd < 0) return 1;
    s_data = plg_data_dir(ID);
    s_inv_now = 1;

    struct pollfd pfds[3 + MAX_DEVICES];
    int pfd_dev[3 + MAX_DEVICES];
    while (plg_running) {
        drain_commands(buf, sizeof(buf));
        if (!plg_running) break;

        uint64_t now = plg_mono_ms();
        s_due = now + 1000;

        if (inv.fd < 0 && (s_inv_now || now >= inv.next)) {
            s_inv_now = 0;
            memset(s_seen, 0, sizeof(s_seen));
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
                    int ran = poll_device(d);
                    now = plg_mono_ms();
                    if (ran) break; /* at most one poll per loop turn */
                }
            }
            for (int i = 0; i < MAX_DEVICES; i++) {
                hue_dev_t *d = &s_devs[i];
                if (d->used && d->report && !(lookup_fd(&d->lk) >= 0 && (d->lk.fresh || !d->lk.ip.s_addr)))
                    due(d->next_poll > now ? d->next_poll : now);
            }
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

        int nfds = 0;
        pfds[nfds] = (struct pollfd){.fd = s_fd, .events = POLLIN};
        pfd_dev[nfds++] = -1;

        int inv_idx = -1;
        if (inv.fd >= 0) {
            inv_idx = nfds;
            pfds[nfds] = (struct pollfd){.fd = inv.fd, .events = inv.sent ? POLLIN : POLLOUT};
            pfd_dev[nfds++] = -1;
        }

        int pair_lk_idx = -1;
        int pair_lfd = s_pair.active ? lookup_fd(&s_pair.lk) : -1;
        if (pair_lfd >= 0) {
            pair_lk_idx = nfds;
            pfds[nfds] = (struct pollfd){.fd = pair_lfd, .events = POLLIN};
            pfd_dev[nfds++] = -1;
            due(lookup_due(&s_pair.lk));
        }

        for (int i = 0; i < MAX_DEVICES; i++) {
            int lfd = s_devs[i].used ? lookup_fd(&s_devs[i].lk) : -1;
            if (lfd >= 0) {
                pfds[nfds] = (struct pollfd){.fd = lfd, .events = POLLIN};
                pfd_dev[nfds++] = i;
                due(lookup_due(&s_devs[i].lk));
            }
        }

        now = plg_mono_ms();
        int wait = s_due > now ? (int)(s_due - now) : 0;
        if (wait > 1000) wait = 1000;
        int r = poll(pfds, (nfds_t)nfds, wait);
        if (r < 0 && errno != EINTR) break;
        if (r < 0) continue;

        if (pfds[0].revents & POLLIN) drain_commands(buf, sizeof(buf));
        if (inv_idx >= 0 && (pfds[inv_idx].revents || plg_mono_ms() >= inv.deadline)) {
            if (inv_step(&inv, pfds[inv_idx].revents, on_inv_device)) on_inv_done();
        }
        if (pair_lk_idx >= 0) lookup_step(&s_pair.lk, pfds[pair_lk_idx].revents);
        for (int k = 0; k < nfds; k++) {
            int di = pfd_dev[k];
            if (di >= 0 && s_devs[di].used) lookup_step(&s_devs[di].lk, pfds[k].revents);
        }
    }

    stop_pairing();
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (s_devs[i].used) lookup_stop(&s_devs[i].lk);
    }
    if (inv.fd >= 0) close(inv.fd);
    close(s_fd);
    unlink(sock_path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
