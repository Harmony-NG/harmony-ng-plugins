/* Chromecast Audio / Google Cast control over the local CASTV2 protocol (TLS port 8009):
 * receiver volume/mute/stop, media session auto-connect and playback/queue/seek commands,
 * protobuf CastMessage framing, heartbeat PING/PONG, and live Hub state/media reporting.
 *
 * TLS: Google Cast devices rotate their self-signed TLS certificates periodically, so this
 * plugin opens TLS with pin_path = NULL (no certificate verification or pinning). Pinning
 * would break local control on cert rotation, and unverified TLS means a LAN MITM attacker
 * could impersonate a Cast device.
 *
 * Transport: one non-blocking poll() loop manages up to MAX_DEVS (8) Cast devices using
 * BearSSL's low-level engine API (via common/tls.h helpers and libbearssl.so.0) and
 * non-blocking DNS lookups (common/lookup.h).
 *
 * State reporting uses common/hub_devices.h: hub_state_add_media() when the Hub advertises
 * device_state_media via hub_capability(), otherwise hub_state_add(). */
#include "plugin.h"
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"
#include "tls.h"

#define ID "chromecast-audio"
#define MAX_DEVS 8
#define DEFAULT_PORT 8009
#define MAX_FRAME_LEN 65536
#define TX_BUF_MAX 32768
#define MAX_PENDING 8
#define MAX_QUEUED 4

#ifndef CONNECT_TIMEOUT_MS
#define CONNECT_TIMEOUT_MS 3000
#endif
#ifndef PING_INTERVAL_MS
#define PING_INTERVAL_MS 5000
#endif
#ifndef PONG_TIMEOUT_MS
#define PONG_TIMEOUT_MS 15000
#endif
#ifndef BACKOFF_MIN_MS
#define BACKOFF_MIN_MS 1000
#endif
#ifndef BACKOFF_MAX_MS
#define BACKOFF_MAX_MS 30000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef CMD_TIMEOUT_MS
#define CMD_TIMEOUT_MS 3000
#endif
#ifndef PAIR_TIMEOUT_MS
#define PAIR_TIMEOUT_MS 8000
#endif
#ifndef MEDIA_STATUS_TIMEOUT_MS
#define MEDIA_STATUS_TIMEOUT_MS 1000
#endif

#define NS_CONN      "urn:x-cast:com.google.cast.tp.connection"
#define NS_HEARTBEAT "urn:x-cast:com.google.cast.tp.heartbeat"
#define NS_RECEIVER  "urn:x-cast:com.google.cast.receiver"
#define NS_MEDIA     "urn:x-cast:com.google.cast.media"

#define SENDER_ID   "sender-0"
#define RECEIVER_ID "receiver-0"

/* ---- Safe JSON helpers ---- */

static const char *json_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *json_skip_str(const char *p, const char *end) {
    if (p >= end || *p != '"') return NULL;
    p++;
    while (p < end) {
        if (*p == '\\') {
            p++;
            if (p >= end) return NULL;
            p++;
        } else if (*p == '"') {
            return p + 1;
        } else {
            p++;
        }
    }
    return NULL;
}

static const char *json_skip_val(const char *p, const char *end) {
    p = json_ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') return json_skip_str(p, end);
    if (*p == '{' || *p == '[') {
        char stk[64];
        int depth = 0;
        while (p < end) {
            if (*p == '"') {
                p = json_skip_str(p, end);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') {
                if (depth >= (int)sizeof(stk)) return NULL;
                stk[depth++] = (*p == '{') ? '}' : ']';
            } else if (*p == '}' || *p == ']') {
                if (depth <= 0 || stk[--depth] != *p) return NULL;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    if (end - p >= 4 && memcmp(p, "true", 4) == 0) return p + 4;
    if (end - p >= 5 && memcmp(p, "false", 5) == 0) return p + 5;
    if (end - p >= 4 && memcmp(p, "null", 4) == 0) return p + 4;
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        if (*p == '-') p++;
        if (p >= end || *p < '0' || *p > '9') return NULL;
        while (p < end && *p >= '0' && *p <= '9') p++;
        if (p < end && *p == '.') {
            p++;
            if (p >= end || *p < '0' || *p > '9') return NULL;
            while (p < end && *p >= '0' && *p <= '9') p++;
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            p++;
            if (p < end && (*p == '+' || *p == '-')) p++;
            if (p >= end || *p < '0' || *p > '9') return NULL;
            while (p < end && *p >= '0' && *p <= '9') p++;
        }
        return p;
    }
    return NULL;
}

static size_t json_utf8_encode(unsigned int cp, char *out, size_t room) {
    if (cp < 0x80 && room >= 1) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800 && room >= 2) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000 && room >= 3) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF && room >= 4) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static int json_hex4(const char *p, const char *end, unsigned int *out) {
    if (end - p < 4) return -1;
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        int n = plg_hex_nibble(p[i]);
        if (n < 0) return -1;
        v = (v << 4) | (unsigned int)n;
    }
    *out = v;
    return 0;
}

static int json_read_str_ex(const char *p, const char *end, char *out, size_t out_sz, int allow_trunc) {
    if (!out_sz) return -1;
    out[0] = '\0';
    p = json_ws(p, end);
    if (p >= end || *p != '"') return -1;
    p++;
    size_t o = 0;
    int full = 0;
    while (p < end && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (p >= end) return -1;
            char e = *p++;
            if (e == 'u') {
                unsigned int cp = 0;
                if (json_hex4(p, end, &cp) != 0) return -1;
                p += 4;
                if (cp == 0) return -1;
                if (cp >= 0xDC00 && cp <= 0xDFFF) return -1; /* lone low surrogate */
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (end - p < 6 || p[0] != '\\' || p[1] != 'u') return -1;
                    unsigned int lo = 0;
                    if (json_hex4(p + 2, end, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF) return -1;
                    cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                    p += 6;
                }
                if (!full) {
                    size_t w = json_utf8_encode(cp, out + o, out_sz - 1 - o);
                    if (w == 0) full = 1;
                    else o += w;
                }
                continue;
            }
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else c = (unsigned char)e;
        }
        if (!full) {
            if (o + 1 < out_sz) out[o++] = (char)c;
            else full = 1;
        }
    }
    out[o] = '\0';
    if (p >= end || *p != '"') return -1;
    if (full && !allow_trunc) {
        out[0] = '\0';
        return -2;
    }
    return 0;
}

static int json_read_str(const char *p, const char *end, char *out, size_t out_sz) {
    return json_read_str_ex(p, end, out, out_sz, 1);
}

static int json_read_str_exact(const char *p, const char *end, char *out, size_t out_sz) {
    return json_read_str_ex(p, end, out, out_sz, 0);
}

static const char *json_find_key(const char *obj, const char *end, const char *key) {
    obj = json_ws(obj, end);
    if (obj >= end || *obj != '{') return NULL;
    const char *p = obj + 1;
    size_t klen = strlen(key);
    while (p < end) {
        p = json_ws(p, end);
        if (p >= end || *p == '}') return NULL;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"') return NULL;
        const char *kstart = p + 1;
        const char *kend = json_skip_str(p, end);
        if (!kend) return NULL;
        size_t cur_len = (size_t)((kend - 1) - kstart);
        int match = (cur_len == klen && memcmp(kstart, key, klen) == 0);
        p = json_ws(kend, end);
        if (p >= end || *p != ':') return NULL;
        p = json_ws(p + 1, end);
        if (match) return p;
        p = json_skip_val(p, end);
        if (!p) return NULL;
    }
    return NULL;
}

static const char *json_find_obj(const char *obj, const char *end, const char *key, const char **out_end) {
    const char *v = json_find_key(obj, end, key);
    if (!v || v >= end || *v != '{') return NULL;
    const char *ve = json_skip_val(v, end);
    if (!ve) return NULL;
    *out_end = ve;
    return v;
}

static const char *json_find_arr(const char *obj, const char *end, const char *key, const char **out_end) {
    const char *v = json_find_key(obj, end, key);
    if (!v || v >= end || *v != '[') return NULL;
    const char *ve = json_skip_val(v, end);
    if (!ve) return NULL;
    *out_end = ve;
    return v;
}

static const char *json_arr_elem(const char *arr, const char *end, int idx, const char **out_end) {
    arr = json_ws(arr, end);
    if (arr >= end || *arr != '[') return NULL;
    const char *p = arr + 1;
    int i = 0;
    while (p < end) {
        p = json_ws(p, end);
        if (p >= end || *p == ']') return NULL;
        if (*p == ',') {
            p++;
            continue;
        }
        const char *ve = json_skip_val(p, end);
        if (!ve) return NULL;
        if (i == idx) {
            *out_end = ve;
            return p;
        }
        i++;
        p = ve;
    }
    return NULL;
}

static int json_is_delim(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == '}' || c == ']';
}

static int json_read_bool(const char *v, const char *end, int *out) {
    v = json_ws(v, end);
    if (end - v >= 4 && memcmp(v, "true", 4) == 0 && (end - v == 4 || json_is_delim(v[4]))) {
        *out = 1;
        return 0;
    }
    if (end - v >= 5 && memcmp(v, "false", 5) == 0 && (end - v == 5 || json_is_delim(v[5]))) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int json_is_null(const char *v, const char *end) {
    v = json_ws(v, end);
    return end - v >= 4 && memcmp(v, "null", 4) == 0 && (end - v == 4 || json_is_delim(v[4]));
}

static double dabs(double x) { return x < 0.0 ? -x : x; }

static int json_check_num_syntax(const char *s, size_t n) {
    size_t i = 0;
    if (i >= n) return -1;
    if (s[i] == '-') i++;
    if (i >= n || s[i] < '0' || s[i] > '9') return -1;
    while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    if (i < n && s[i] == '.') {
        i++;
        if (i >= n || s[i] < '0' || s[i] > '9') return -1;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= n || s[i] < '0' || s[i] > '9') return -1;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    }
    return i == n ? 0 : -1;
}

static int json_read_double(const char *v, const char *end, double *out) {
    v = json_ws(v, end);
    char tmp[64];
    int quoted = 0;
    if (v < end && *v == '"') {
        quoted = 1;
        v++;
    }
    size_t n = 0;
    while (v < end) {
        char c = *v;
        if (quoted) {
            if (c == '"') break;
        } else if (json_is_delim(c)) {
            break;
        }
        if (n + 1 >= sizeof(tmp)) return -1; /* truncated literal */
        tmp[n++] = c;
        v++;
    }
    if (quoted) {
        if (v >= end || *v != '"') return -1; /* unclosed quote */
        v++;
    }
    if (v < end && !json_is_delim(*v)) return -1;
    tmp[n] = '\0';
    if (!n || json_check_num_syntax(tmp, n) != 0) return -1;
    char *ep = NULL;
    errno = 0;
    double d = strtod(tmp, &ep);
    if (ep != tmp + n || *ep != '\0' || errno == ERANGE || d != d || d > 1e18 || d < -1e18) return -1;
    *out = d;
    return 0;
}

static int json_read_i64(const char *v, const char *end, int64_t *out) {
    v = json_ws(v, end);
    char tmp[32];
    size_t n = 0;
    if (v < end && *v == '-') {
        tmp[n++] = *v++;
    }
    size_t digits = 0;
    while (v < end && *v >= '0' && *v <= '9') {
        if (n + 1 >= sizeof(tmp)) return -1;
        tmp[n++] = *v++;
        digits++;
    }
    if (!digits) return -1;
    if (v < end && !json_is_delim(*v)) return -1;
    tmp[n] = '\0';
    char *ep = NULL;
    errno = 0;
    long long val = strtoll(tmp, &ep, 10);
    if (errno == ERANGE || ep != tmp + n || *ep != '\0') return -1;
    *out = (int64_t)val;
    return 0;
}

static int json_get_str(const char *obj, const char *end, const char *key, char *out, size_t out_sz) {
    const char *v = json_find_key(obj, end, key);
    if (!v) return -1;
    return json_read_str(v, end, out, out_sz);
}

static int json_get_str_exact(const char *obj, const char *end, const char *key, char *out, size_t out_sz) {
    const char *v = json_find_key(obj, end, key);
    if (!v) return -1;
    return json_read_str_exact(v, end, out, out_sz);
}

/* Parse optional integer port in 1..65535. Returns 0 if absent/null (*has_out = 0) or valid (*has_out = 1),
 * -1 if present and non-null with invalid syntax or out-of-range value. */
static int json_get_port_strict(const char *obj, const char *end, const char *key, int *has_out, int *port_out) {
    *has_out = 0;
    *port_out = 0;
    const char *v = json_find_key(obj, end, key);
    if (!v) return 0;
    v = json_ws(v, end);
    if (v >= end) return -1;
    if (end - v >= 4 && memcmp(v, "null", 4) == 0) {
        const char *a = json_ws(v + 4, end);
        return (a == end || *a == ',' || *a == '}') ? 0 : -1;
    }
    if (*v < '0' || *v > '9') return -1;
    unsigned long val = 0;
    while (v < end && *v >= '0' && *v <= '9') {
        val = val * 10 + (unsigned long)(*v - '0');
        if (val > 65535) return -1;
        v++;
    }
    v = json_ws(v, end);
    if (v < end && *v != ',' && *v != '}') return -1;
    if (val < 1) return -1;
    *has_out = 1;
    *port_out = (int)val;
    return 0;
}

static int json_get_double(const char *obj, const char *end, const char *key, double *out) {
    const char *v = json_find_key(obj, end, key);
    if (!v) return -1;
    return json_read_double(v, end, out);
}

static int json_get_bool(const char *obj, const char *end, const char *key, int *out) {
    const char *v = json_find_key(obj, end, key);
    if (!v) return -1;
    return json_read_bool(v, end, out);
}

static int json_get_i64(const char *obj, const char *end, const char *key, int64_t *out) {
    const char *v = json_find_key(obj, end, key);
    if (!v) return -1;
    return json_read_i64(v, end, out);
}

/* ---- CASTV2 CastMessage protobuf codec ---- */

typedef struct {
    uint64_t protocol_version;
    char source_id[128];
    char dest_id[128];
    char ns[128];
    uint64_t payload_type;
    const char *payload_utf8;
    size_t payload_len;
} cast_msg_t;

static int pb_put_varint(uint8_t *buf, size_t cap, size_t *pos, uint64_t val) {
    do {
        if (*pos >= cap) return -1;
        uint8_t b = (uint8_t)(val & 0x7FU);
        val >>= 7;
        if (val) b |= 0x80U;
        buf[(*pos)++] = b;
    } while (val);
    return 0;
}

static int pb_put_str(uint8_t *buf, size_t cap, size_t *pos, uint8_t field_num, const char *s, size_t slen) {
    if (pb_put_varint(buf, cap, pos, ((uint64_t)field_num << 3) | 2U) != 0) return -1;
    if (pb_put_varint(buf, cap, pos, (uint64_t)slen) != 0) return -1;
    if (slen > cap || *pos > cap - slen) return -1;
    if (slen) memcpy(buf + *pos, s, slen);
    *pos += slen;
    return 0;
}

/* Encodes a 4-byte big-endian length prefix followed by the CastMessage protobuf.
 * Returns total encoded length (4 + body_len), or -1 if it does not fit in cap. */
static int pb_encode_cast(uint8_t *buf, size_t cap, const char *src, const char *dst,
                          const char *ns, const char *payload_utf8) {
    if (cap < 5) return -1;
    size_t pos = 4;
    /* field 1: protocol_version = 0 (CASTV2_1_0) */
    if (pb_put_varint(buf, cap, &pos, (1U << 3) | 0U) != 0 ||
        pb_put_varint(buf, cap, &pos, 0U) != 0)
        return -1;
    /* field 2: source_id */
    if (pb_put_str(buf, cap, &pos, 2, src, strlen(src)) != 0) return -1;
    /* field 3: destination_id */
    if (pb_put_str(buf, cap, &pos, 3, dst, strlen(dst)) != 0) return -1;
    /* field 4: namespace */
    if (pb_put_str(buf, cap, &pos, 4, ns, strlen(ns)) != 0) return -1;
    /* field 5: payload_type = 0 (STRING) */
    if (pb_put_varint(buf, cap, &pos, (5U << 3) | 0U) != 0 ||
        pb_put_varint(buf, cap, &pos, 0U) != 0)
        return -1;
    /* field 6: payload_utf8 */
    if (payload_utf8 && pb_put_str(buf, cap, &pos, 6, payload_utf8, strlen(payload_utf8)) != 0)
        return -1;
    uint32_t body_len = (uint32_t)(pos - 4);
    buf[0] = (uint8_t)((body_len >> 24) & 0xFFU);
    buf[1] = (uint8_t)((body_len >> 16) & 0xFFU);
    buf[2] = (uint8_t)((body_len >> 8) & 0xFFU);
    buf[3] = (uint8_t)(body_len & 0xFFU);
    return (int)pos;
}

static int pb_get_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out) {
    uint64_t val = 0;
    unsigned int shift = 0;
    for (int i = 0; i < 10; i++) {
        if (*pos >= len) return -1;
        uint8_t b = buf[(*pos)++];
        if (i == 9 && b > 0x01U) return -1; /* 64-bit overflow */
        val |= ((uint64_t)(b & 0x7FU)) << shift;
        if (!(b & 0x80U)) {
            *out = val;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

/* Safely decodes a serialized CastMessage (without the 4-byte length prefix).
 * Unknown fields with valid wire types (0, 1, 2, 5) are skipped after bounds checks.
 * Returns 0 on success, -1 on any malformed/truncated/invalid frame. */
static int pb_decode_cast(const uint8_t *buf, size_t len, cast_msg_t *out,
                          char *payload_buf, size_t payload_cap) {
    memset(out, 0, sizeof(*out));
    if (payload_cap) payload_buf[0] = '\0';
    size_t pos = 0;
    unsigned int seen = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (pb_get_varint(buf, len, &pos, &tag) != 0) return -1;
        uint64_t field = tag >> 3;
        uint64_t wire = tag & 0x07U;
        if (field == 0) return -1;
        if (field == 1) {
            if (wire != 0) return -1;
            if (pb_get_varint(buf, len, &pos, &out->protocol_version) != 0) return -1;
            seen |= 1U;
        } else if (field == 2 || field == 3 || field == 4) {
            if (wire != 2) return -1;
            uint64_t slen = 0;
            if (pb_get_varint(buf, len, &pos, &slen) != 0 || slen > len - pos) return -1;
            char *dst = field == 2 ? out->source_id : field == 3 ? out->dest_id : out->ns;
            size_t cap = field == 2 ? sizeof(out->source_id) : field == 3 ? sizeof(out->dest_id) : sizeof(out->ns);
            if (slen >= cap) return -1;
            if (slen) memcpy(dst, buf + pos, (size_t)slen);
            dst[slen] = '\0';
            pos += (size_t)slen;
            seen |= (1U << (unsigned int)(field - 1));
        } else if (field == 5) {
            if (wire != 0) return -1;
            if (pb_get_varint(buf, len, &pos, &out->payload_type) != 0) return -1;
            seen |= (1U << 4);
        } else if (field == 6) {
            if (wire != 2) return -1;
            uint64_t slen = 0;
            if (pb_get_varint(buf, len, &pos, &slen) != 0 || slen > len - pos) return -1;
            if (payload_cap == 0 || slen >= payload_cap) return -1;
            if (slen) memcpy(payload_buf, buf + pos, (size_t)slen);
            payload_buf[slen] = '\0';
            out->payload_utf8 = payload_buf;
            out->payload_len = (size_t)slen;
            pos += (size_t)slen;
        } else if (field == 7) {
            /* field 7: payload_binary (bytes, wire type 2) */
            if (wire != 2) return -1;
            uint64_t blen = 0;
            if (pb_get_varint(buf, len, &pos, &blen) != 0 || blen > len - pos) return -1;
            pos += (size_t)blen;
        } else {
            /* Skip unknown fields safely */
            if (wire == 0) {
                uint64_t dummy = 0;
                if (pb_get_varint(buf, len, &pos, &dummy) != 0) return -1;
            } else if (wire == 1) {
                if (len - pos < 8) return -1;
                pos += 8;
            } else if (wire == 2) {
                uint64_t blen = 0;
                if (pb_get_varint(buf, len, &pos, &blen) != 0 || blen > len - pos) return -1;
                pos += (size_t)blen;
            } else if (wire == 5) {
                if (len - pos < 4) return -1;
                pos += 4;
            } else {
                return -1; /* deprecated group / invalid wire type */
            }
        }
    }
    if ((seen & 0x1FU) != 0x1FU) return -1; /* required fields 1..5 missing */
    if (out->protocol_version != 0) return -1;
    if (out->payload_type == 0 && !out->payload_utf8) return -1;
    return 0;
}

/* ---- Device state & pending requests ---- */

enum {
    CS_IDLE = 0,
    CS_LOOKUP,
    CS_CONNECT,
    CS_TLS,
    CS_READY,
    CS_BACKOFF
};

typedef struct {
    int active;
    uint32_t req_id;
    plg_msg_t msg;
    uint64_t deadline;
    int is_media;
} pending_t;

typedef struct {
    int active;
    plg_msg_t msg;
    int has_by;
    double by_delta;
    int volume_step;
    int seek_step;
    int max_volume;
    uint64_t enqueued_at;
    uint64_t deadline;
} queued_cmd_t;

typedef struct {
    br_ssl_client_context sc;
    tls_x509_t x;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
} dev_tls_t;

typedef struct {
    char id[64];
    char host[64];
    int port;
    int is_pair;
    int report;
    int drop_when_idle;
    int volume_step;
    int seek_step;
    int max_volume;

    lookup_t lookup;
    unsigned conn_gen;
    unsigned lookup_gen;
    int conn_state;
    int fd;
    short events;
    dev_tls_t *tls;
    br_ssl_session_parameters sess;
    uint64_t deadline;
    uint64_t backoff_ms;
    uint64_t next_conn_at;
    uint64_t last_conn_attempt;
    uint64_t last_hb_tx;
    uint64_t last_rx_at;
    int need_connect_msg;
    uint32_t next_req_id;

    uint8_t *tx_buf;
    size_t tx_len;
    size_t tx_off;
    size_t tx_cap;

    uint8_t rx_hdr[4];
    size_t rx_hdr_got;
    uint8_t *rx_body;
    size_t rx_len;
    size_t rx_got;

    /* receiver / media state */
    int known;
    int available;
    int got_status;
    int standby;        /* -1 unknown, 0 false, 1 true */
    int volume;         /* -1 unknown, 0..100 (for hub_state_t.volume -> 0.00..1.00) */
    double volume_exact;/* -1.0 unknown, 0.0..1.0 */
    int muted;          /* -1 unknown, 0 false, 1 true */
    char app[48];
    char session_id[96];
    char transport_id[96];
    int has_media_ns;
    int media_ns_explicit;
    uint64_t media_wait_deadline;
    int media_connected;
    int media_ready;
    int64_t media_session_id;
    const char *playing;
    char title[HUB_MEDIA_TEXT + 1];
    char artist[HUB_MEDIA_TEXT + 1];
    char album[HUB_MEDIA_TEXT + 1];
    double elapsed_s;
    double duration_s;
    uint64_t elapsed_at;

    /* optimistic stepping targets while repeats are in flight */
    double vol_target;
    uint64_t vol_target_at;
    uint32_t vol_target_req;
    double seek_target;
    uint64_t seek_target_at;
    uint32_t seek_target_req;

    pending_t pending[MAX_PENDING];
    queued_cmd_t queued[MAX_QUEUED];
    int nqueued;
} cdev_t;

static cdev_t s_devs[MAX_DEVS];
static int s_ndevs;
static cdev_t s_pair_dev;
static int s_pair_active;
static uint64_t s_pair_deadline;
static int s_hub_fd = -1;
static int s_inv_ok;
static int s_dirty;
static int s_reported;
static uint64_t s_last_report_ms;
static int s_media = -1;
static uint64_t s_media_next;
static inv_t s_inv = {.fd = -1};
static char s_payload_scratch[MAX_FRAME_LEN + 1];

static void dev_free_resources(cdev_t *d);

static void sanitize_log(const char *s, char *out, size_t out_sz) {
    if (!out_sz) return;
    size_t i = 0;
    for (; s && s[i] && i + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[i] = '\0';
}

static void pair_finish(int ok, const char *stage, const char *msg, const char *cfg) {
    if (!s_pair_active) return;
    s_pair_active = 0;
    dev_free_resources(&s_pair_dev);
    plg_status(ID, ok, "start_pair", stage, msg, cfg);
}

static void pair_cancel(void) {
    if (!s_pair_active) return;
    s_pair_active = 0;
    dev_free_resources(&s_pair_dev);
}

static int has_any_pending(const cdev_t *d) {
    for (int i = 0; i < MAX_PENDING; i++)
        if (d->pending[i].active) return 1;
    return 0;
}

static void shift_queue_left(cdev_t *d) {
    for (int j = 1; j < d->nqueued; j++) d->queued[j - 1] = d->queued[j];
    d->nqueued--;
}

static uint32_t next_req(cdev_t *d) {
    if (++d->next_req_id == 0) d->next_req_id = 1;
    return d->next_req_id;
}

static void media_clear(cdev_t *d) {
    d->media_session_id = -1;
    d->playing = "idle";
    d->title[0] = d->artist[0] = d->album[0] = '\0';
    d->elapsed_s = -1.0;
    d->duration_s = -1.0;
    d->elapsed_at = 0;
    d->seek_target = -1.0;
    d->seek_target_at = 0;
    d->seek_target_req = 0;
}

static void fail_media_pending(cdev_t *d, const char *reason) {
    for (int i = 0; i < MAX_PENDING; i++) {
        if (!d->pending[i].active || !d->pending[i].is_media) continue;
        plg_reply(s_hub_fd, &d->pending[i].msg, 0, reason);
        d->pending[i].active = 0;
    }
}

static void fail_all_pending(cdev_t *d, const char *reason) {
    for (int i = 0; i < MAX_PENDING; i++) {
        if (!d->pending[i].active) continue;
        plg_reply(s_hub_fd, &d->pending[i].msg, 0, reason);
        d->pending[i].active = 0;
    }
    for (int i = 0; i < d->nqueued; i++) {
        if (plg_once(&d->queued[i].msg))
            plg_reply(s_hub_fd, &d->queued[i].msg, 0, reason);
    }
    d->nqueued = 0;
}

static void dev_close_conn(cdev_t *d, int schedule_backoff, const char *reason) {
    int prev_state = d->conn_state;
    d->conn_gen++;
    if (d->fd >= 0) {
        if (d->tls && prev_state == CS_READY) br_ssl_engine_close(&d->tls->sc.eng);
        close(d->fd);
        d->fd = -1;
    }
    if (prev_state != CS_READY) memset(&d->sess, 0, sizeof(d->sess));
    d->events = 0;
    d->tx_len = d->tx_off = 0;
    d->rx_hdr_got = d->rx_len = d->rx_got = 0;
    free(d->rx_body);
    d->rx_body = NULL;
    d->need_connect_msg = 0;
    d->got_status = 0;
    d->media_connected = 0;
    d->media_ready = 0;
    d->media_ns_explicit = 0;
    d->media_wait_deadline = 0;
    d->vol_target = -1.0;
    d->vol_target_at = 0;
    d->vol_target_req = 0;
    d->seek_target = -1.0;
    d->seek_target_at = 0;
    d->seek_target_req = 0;

    if (d->is_pair) {
        d->conn_state = CS_IDLE;
        if (s_pair_active) {
            char pmsg[384];
            if (reason && strcmp(reason, "lookup") == 0)
                snprintf(pmsg, sizeof(pmsg), "No address found for %s", d->host);
            else if (reason && (strcmp(reason, "connect") == 0 || strcmp(reason, "offline") == 0))
                snprintf(pmsg, sizeof(pmsg), "Could not connect to %s on port %d", d->host, d->port);
            else if (reason && strcmp(reason, "tls") == 0)
                snprintf(pmsg, sizeof(pmsg), "TLS handshake failed with %s on port %d", d->host, d->port);
            else
                snprintf(pmsg, sizeof(pmsg), "No CASTV2 response from %s on port %d", d->host, d->port);
            pair_finish(0, "error", pmsg, "");
        }
        return;
    }

    int was_avail = d->available;
    int was_known = d->known;
    if (d->report || was_avail) {
        d->available = 0;
        d->known = 1;
        d->standby = -1;
        d->volume = -1;
        d->volume_exact = -1.0;
        d->muted = -1;
        d->app[0] = '\0';
        d->session_id[0] = '\0';
        d->transport_id[0] = '\0';
        d->has_media_ns = 0;
        d->playing = NULL;
        d->title[0] = d->artist[0] = d->album[0] = '\0';
        d->elapsed_s = d->duration_s = -1.0;
        if (!was_known || was_avail) s_dirty |= d->report;
    }
    if (reason) fail_all_pending(d, reason);

    if (schedule_backoff) {
        uint64_t b = d->backoff_ms ? d->backoff_ms * 2 : BACKOFF_MIN_MS;
        if (b < BACKOFF_MIN_MS) b = BACKOFF_MIN_MS;
        if (b > BACKOFF_MAX_MS) b = BACKOFF_MAX_MS;
        d->backoff_ms = b;
        d->next_conn_at = plg_mono_ms() + b;
        d->conn_state = CS_BACKOFF;
    } else {
        d->conn_state = CS_IDLE;
    }
}

static void dev_free_resources(cdev_t *d) {
    d->lookup_gen++;
    lookup_stop(&d->lookup);
    dev_close_conn(d, 0, d->is_pair ? NULL : "device removed");
    memset(&d->sess, 0, sizeof(d->sess));
    free(d->tls);
    d->tls = NULL;
    free(d->tx_buf);
    d->tx_buf = NULL;
    d->tx_cap = 0;
    d->drop_when_idle = 0;
}

static int tx_queue(cdev_t *d, const char *dst, const char *ns, const char *payload_utf8) {
    uint8_t frame[2048];
    int n = pb_encode_cast(frame, sizeof(frame), SENDER_ID, dst, ns, payload_utf8);
    if (n < 0) return -1;
    if (d->tx_off == d->tx_len) d->tx_off = d->tx_len = 0;
    if (d->tx_off > 0 && d->tx_len + (size_t)n > d->tx_cap) {
        memmove(d->tx_buf, d->tx_buf + d->tx_off, d->tx_len - d->tx_off);
        d->tx_len -= d->tx_off;
        d->tx_off = 0;
    }
    if (d->tx_len + (size_t)n > d->tx_cap) {
        size_t need = d->tx_len + (size_t)n;
        if (need > TX_BUF_MAX) return -1;
        size_t ncap = d->tx_cap ? d->tx_cap * 2 : 2048;
        while (ncap < need) ncap *= 2;
        if (ncap > TX_BUF_MAX) ncap = TX_BUF_MAX;
        uint8_t *nb = realloc(d->tx_buf, ncap);
        if (!nb) return -1;
        d->tx_buf = nb;
        d->tx_cap = ncap;
    }
    memcpy(d->tx_buf + d->tx_len, frame, (size_t)n);
    d->tx_len += (size_t)n;
    return 0;
}

static void add_pending(cdev_t *d, uint32_t req_id, const plg_msg_t *m, int is_media) {
    if (!m || !m->id[0]) return;
    int slot = -1;
    uint64_t oldest = UINT64_MAX;
    int oldest_idx = 0;
    for (int i = 0; i < MAX_PENDING; i++) {
        if (!d->pending[i].active) {
            slot = i;
            break;
        }
        if (d->pending[i].deadline < oldest) {
            oldest = d->pending[i].deadline;
            oldest_idx = i;
        }
    }
    if (slot < 0) {
        slot = oldest_idx;
        plg_reply(s_hub_fd, &d->pending[slot].msg, 0, "busy");
    }
    pending_t *p = &d->pending[slot];
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->req_id = req_id;
    p->msg = *m;
    p->deadline = plg_mono_ms() + CMD_TIMEOUT_MS;
    p->is_media = is_media;
}

static void resolve_pending(cdev_t *d, uint32_t req_id, int is_media, int ok, const char *reason) {
    if (!req_id) return;
    for (int i = 0; i < MAX_PENDING; i++) {
        pending_t *p = &d->pending[i];
        if (!p->active || p->req_id != req_id || p->is_media != is_media) continue;
        plg_reply(s_hub_fd, &p->msg, ok, reason);
        p->active = 0;
        return;
    }
}

/* ---- Command execution ---- */

static int cmd_is_media(const char *c) {
    return plg_streq(c, "Play") || plg_streq(c, "Pause") || plg_streq(c, "PlayPause") ||
           plg_streq(c, "Stop") || plg_streq(c, "Next") || plg_streq(c, "Previous") ||
           plg_streq(c, "SeekForward") || plg_streq(c, "SeekBack") ||
           plg_streq(c, "Rewind") || plg_streq(c, "FastForward");
}

static int cmd_is_repeatable(const char *c) {
    return plg_streq(c, "VolumeUp") || plg_streq(c, "VolumeDown") ||
           plg_streq(c, "SeekForward") || plg_streq(c, "SeekBack") ||
           plg_streq(c, "Rewind") || plg_streq(c, "FastForward");
}

static int cmd_is_known(const char *c) {
    return cmd_is_media(c) || plg_streq(c, "VolumeUp") || plg_streq(c, "VolumeDown") ||
           plg_streq(c, "SetVolume") || plg_streq(c, "MuteToggle") ||
           plg_streq(c, "MuteOn") || plg_streq(c, "MuteOff") ||
           plg_streq(c, "StopApp") || plg_streq(c, "PowerOff");
}

static double current_elapsed_est(const cdev_t *d, uint64_t now) {
    if (d->seek_target >= 0.0 && now - d->seek_target_at < 2000) return d->seek_target;
    if (d->elapsed_s < 0.0) return -1.0;
    double el = d->elapsed_s;
    if (d->playing && strcmp(d->playing, "playing") == 0) el += (double)(now - d->elapsed_at) / 1000.0;
    if (d->duration_s > 0.0 && el > d->duration_s) el = d->duration_s;
    return el;
}

static int send_media_cmd(cdev_t *d, const plg_msg_t *m, const char *type, int has_seek, double seek_pos, int reply_ok) {
    if (!d->transport_id[0] || !d->media_connected || d->media_session_id < 0) {
        if (reply_ok) plg_reply(s_hub_fd, m, 0, "no active media session");
        return -1;
    }
    uint32_t rid = next_req(d);
    char payload[256];
    if (has_seek) {
        snprintf(payload, sizeof(payload),
                 "{\"type\":\"%s\",\"mediaSessionId\":%lld,\"currentTime\":%.2f,\"requestId\":%u}",
                 type, (long long)d->media_session_id, seek_pos, rid);
    } else {
        snprintf(payload, sizeof(payload),
                 "{\"type\":\"%s\",\"mediaSessionId\":%lld,\"requestId\":%u}",
                 type, (long long)d->media_session_id, rid);
    }
    if (tx_queue(d, d->transport_id, NS_MEDIA, payload) != 0) {
        if (reply_ok) plg_reply(s_hub_fd, m, 0, "send failed");
        return -1;
    }
    if (reply_ok) add_pending(d, rid, m, 1);
    return 0;
}

static int exec_cmd_now(cdev_t *d, const plg_msg_t *m, int has_by, double by_delta,
                        int volume_step, int seek_step, int max_volume) {
    const char *c = m->command;
    int reply_ok = plg_once(m);
    uint64_t now = plg_mono_ms();
    char payload[256];

    if (plg_streq(c, "VolumeUp") || plg_streq(c, "VolumeDown")) {
        int dir = plg_streq(c, "VolumeUp") ? 1 : -1;
        double base = (d->vol_target >= 0.0 && now - d->vol_target_at < 2000) ? d->vol_target : d->volume_exact;
        if (base < 0.0) {
            if (reply_ok) plg_reply(s_hub_fd, m, 0, "volume unknown");
            return -1;
        }
        double pct = base * 100.0 + (double)(dir * volume_step);
        if (dir > 0 && pct > (double)max_volume) pct = (base * 100.0 > (double)max_volume) ? base * 100.0 : (double)max_volume;
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        double lvl = (double)(int)(pct + 0.5) / 100.0;
        uint32_t rid = next_req(d);
        snprintf(payload, sizeof(payload), "{\"type\":\"SET_VOLUME\",\"volume\":{\"level\":%.2f},\"requestId\":%u}", lvl, rid);
        if (tx_queue(d, RECEIVER_ID, NS_RECEIVER, payload) != 0) {
            if (reply_ok) plg_reply(s_hub_fd, m, 0, "send failed");
            return -1;
        }
        d->vol_target = lvl;
        d->vol_target_at = now;
        d->vol_target_req = rid;
        if (reply_ok) add_pending(d, rid, m, 0);
        return 0;
    }

    if (plg_streq(c, "SetVolume")) {
        double pct;
        if (has_by) {
            double base = (d->vol_target >= 0.0 && now - d->vol_target_at < 2000) ? d->vol_target : d->volume_exact;
            if (base < 0.0) {
                plg_reply(s_hub_fd, m, 0, "volume unknown");
                return -1;
            }
            pct = base * 100.0 + by_delta;
            if (by_delta > 0.0 && pct > (double)max_volume)
                pct = (base * 100.0 > (double)max_volume) ? base * 100.0 : (double)max_volume;
        } else {
            pct = (double)m->value;
            if (pct > (double)max_volume) pct = (double)max_volume;
        }
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        double lvl = (double)(int)(pct + 0.5) / 100.0;
        uint32_t rid = next_req(d);
        snprintf(payload, sizeof(payload), "{\"type\":\"SET_VOLUME\",\"volume\":{\"level\":%.2f},\"requestId\":%u}", lvl, rid);
        if (tx_queue(d, RECEIVER_ID, NS_RECEIVER, payload) != 0) {
            plg_reply(s_hub_fd, m, 0, "send failed");
            return -1;
        }
        d->vol_target = lvl;
        d->vol_target_at = now;
        d->vol_target_req = rid;
        add_pending(d, rid, m, 0);
        return 0;
    }

    if (plg_streq(c, "MuteOn") || plg_streq(c, "MuteOff") || plg_streq(c, "MuteToggle")) {
        int want;
        if (plg_streq(c, "MuteOn")) want = 1;
        else if (plg_streq(c, "MuteOff")) want = 0;
        else {
            if (d->muted < 0) {
                plg_reply(s_hub_fd, m, 0, "mute state unknown");
                return -1;
            }
            want = !d->muted;
        }
        uint32_t rid = next_req(d);
        snprintf(payload, sizeof(payload), "{\"type\":\"SET_VOLUME\",\"volume\":{\"muted\":%s},\"requestId\":%u}",
                 want ? "true" : "false", rid);
        if (tx_queue(d, RECEIVER_ID, NS_RECEIVER, payload) != 0) {
            plg_reply(s_hub_fd, m, 0, "send failed");
            return -1;
        }
        add_pending(d, rid, m, 0);
        return 0;
    }

    if (plg_streq(c, "StopApp") || plg_streq(c, "PowerOff")) {
        if (!d->session_id[0]) {
            plg_reply(s_hub_fd, m, 1, "no active app");
            return 0;
        }
        char ses_esc[200];
        plg_json_escape(d->session_id, ses_esc, sizeof(ses_esc));
        uint32_t rid = next_req(d);
        snprintf(payload, sizeof(payload), "{\"type\":\"STOP\",\"sessionId\":\"%s\",\"requestId\":%u}", ses_esc, rid);
        if (tx_queue(d, RECEIVER_ID, NS_RECEIVER, payload) != 0) {
            plg_reply(s_hub_fd, m, 0, "send failed");
            return -1;
        }
        add_pending(d, rid, m, 0);
        return 0;
    }

    if (plg_streq(c, "Play")) return send_media_cmd(d, m, "PLAY", 0, 0.0, reply_ok);
    if (plg_streq(c, "Pause")) return send_media_cmd(d, m, "PAUSE", 0, 0.0, reply_ok);
    if (plg_streq(c, "Stop")) return send_media_cmd(d, m, "STOP", 0, 0.0, reply_ok);
    if (plg_streq(c, "PlayPause")) {
        const char *t = (d->playing && strcmp(d->playing, "playing") == 0) ? "PAUSE" : "PLAY";
        return send_media_cmd(d, m, t, 0, 0.0, reply_ok);
    }
    if (plg_streq(c, "Next")) return send_media_cmd(d, m, "QUEUE_NEXT", 0, 0.0, reply_ok);
    if (plg_streq(c, "Previous")) return send_media_cmd(d, m, "QUEUE_PREV", 0, 0.0, reply_ok);
    if (plg_streq(c, "SeekForward") || plg_streq(c, "FastForward") ||
        plg_streq(c, "SeekBack") || plg_streq(c, "Rewind")) {
        if (!d->transport_id[0] || !d->media_connected || d->media_session_id < 0) {
            if (reply_ok) plg_reply(s_hub_fd, m, 0, "no active media session");
            return -1;
        }
        int dir = (plg_streq(c, "SeekForward") || plg_streq(c, "FastForward")) ? 1 : -1;
        double cur = current_elapsed_est(d, now);
        if (cur < 0.0) {
            if (reply_ok) plg_reply(s_hub_fd, m, 0, "position unknown");
            return -1;
        }
        double target = cur + (double)(dir * seek_step);
        if (target < 0.0) target = 0.0;
        if (d->duration_s > 0.0 && target > d->duration_s) target = d->duration_s;
        if (send_media_cmd(d, m, "SEEK", 1, target, reply_ok) == 0) {
            d->seek_target = target;
            d->seek_target_at = now;
            d->seek_target_req = d->next_req_id;
            return 0;
        }
        return -1;
    }

    if (reply_ok) plg_reply(s_hub_fd, m, 0, "unknown command");
    return -1;
}

static void drain_queued(cdev_t *d) {
    if (d->conn_state != CS_READY || !d->got_status) return;
    while (d->nqueued > 0) {
        queued_cmd_t *q = &d->queued[0];
        uint64_t now = plg_mono_ms();
        if (q->msg.is_repeat && now - q->enqueued_at >= PLG_STALE_REPEAT_MS) {
            shift_queue_left(d);
            continue;
        }
        int need_media = cmd_is_media(q->msg.command);
        /* Wait for media status if an app with media namespace is actively connecting;
         * break rather than skipping to preserve strict FIFO order. */
        if (need_media && d->transport_id[0] && d->has_media_ns && !d->media_ready &&
            now < q->deadline) {
            break;
        }
        exec_cmd_now(d, &q->msg, q->has_by, q->by_delta, q->volume_step, q->seek_step, q->max_volume);
        shift_queue_left(d);
    }
}

/* ---- CASTV2 message handling ---- */

static int connect_media_transport(cdev_t *d, const char *tid, int ns_explicit) {
    char payload[128];
    snprintf(payload, sizeof(payload), "{\"type\":\"CONNECT\",\"origin\":{}}");
    if (tx_queue(d, tid, NS_CONN, payload) != 0) return -1;
    uint32_t rid = next_req(d);
    snprintf(payload, sizeof(payload), "{\"type\":\"GET_STATUS\",\"requestId\":%u}", rid);
    if (tx_queue(d, tid, NS_MEDIA, payload) != 0) return -1;
    d->media_connected = 1;
    d->media_ready = 0;
    d->media_ns_explicit = ns_explicit;
    d->media_wait_deadline = ns_explicit ? 0 : (plg_mono_ms() + MEDIA_STATUS_TIMEOUT_MS);
    return 0;
}

static int app_has_media_ns(const char *app_obj, const char *app_end, int *explicit_out) {
    const char *ns_end = NULL;
    const char *ns_arr = json_find_arr(app_obj, app_end, "namespaces", &ns_end);
    if (!ns_arr) {
        if (explicit_out) *explicit_out = 0;
        return 1; /* if omitted, probe media with a short timeout */
    }
    if (explicit_out) *explicit_out = 1;
    for (int i = 0; ; i++) {
        const char *ee = NULL;
        const char *el = json_arr_elem(ns_arr, ns_end, i, &ee);
        if (!el) break;
        char name[128];
        if (json_get_str_exact(el, ee, "name", name, sizeof(name)) == 0 && strcmp(name, NS_MEDIA) == 0)
            return 1;
    }
    return 0;
}

static void handle_receiver_status(cdev_t *d, const char *json, const char *end, uint32_t req_id) {
    const char *st_end = NULL;
    const char *st = json_find_obj(json, end, "status", &st_end);
    if (!st) return;

    if (d->is_pair) {
        char app[48] = "";
        const char *apps_end = NULL;
        const char *apps = json_find_arr(st, st_end, "applications", &apps_end);
        if (apps) {
            const char *a0_end = NULL;
            const char *a0 = json_arr_elem(apps, apps_end, 0, &a0_end);
            if (a0 && *a0 == '{') {
                int is_idle = 0;
                json_get_bool(a0, a0_end, "isIdleScreen", &is_idle);
                if (!is_idle) json_get_str(a0, a0_end, "displayName", app, sizeof(app));
            }
        }
        char msg[384], cfg[64];
        if (app[0])
            snprintf(msg, sizeof(msg), "Connected to Chromecast device at %s:%d (active app: %s)", d->host, d->port, app);
        else
            snprintf(msg, sizeof(msg), "Connected to Chromecast device at %s:%d", d->host, d->port);
        if (d->port == DEFAULT_PORT) cfg[0] = '\0';
        else snprintf(cfg, sizeof(cfg), "\"port\": %d", d->port);
        pair_finish(1, "done", msg, cfg);
        return;
    }

    int changed = !d->known || !d->available;
    d->known = 1;
    d->available = 1;
    d->got_status = 1;

    int sb = 0;
    if (json_get_bool(st, st_end, "isStandBy", &sb) == 0 && d->standby != sb) {
        d->standby = sb;
        changed = 1;
    }

    uint64_t now = plg_mono_ms();
    const char *vol_end = NULL;
    const char *vol = json_find_obj(st, st_end, "volume", &vol_end);
    if (vol) {
        double lvl = -1.0;
        if (json_get_double(vol, vol_end, "level", &lvl) == 0 && lvl >= 0.0 && lvl <= 1.0) {
            int pct = (int)(lvl * 100.0 + 0.5);
            if (d->volume != pct) {
                d->volume = pct;
                changed = 1;
            }
            d->volume_exact = lvl;
            if (d->vol_target >= 0.0) {
                int matched = dabs(lvl - d->vol_target) < 0.015;
                int expired = d->vol_target_at && (now - d->vol_target_at >= 500);
                int exact_reply = req_id != 0 && req_id == d->vol_target_req;
                if (matched || expired || exact_reply) {
                    d->vol_target = -1.0;
                    d->vol_target_at = 0;
                    d->vol_target_req = 0;
                }
            }
        }
        int muted = 0;
        if (json_get_bool(vol, vol_end, "muted", &muted) == 0 && d->muted != muted) {
            d->muted = muted;
            changed = 1;
        }
    }

    char new_app[sizeof(d->app)] = "";
    char new_sid[sizeof(d->session_id)] = "";
    char new_tid[sizeof(d->transport_id)] = "";
    int new_has_media = 0;
    int new_ns_explicit = 0;

    const char *apps_end = NULL;
    const char *apps = json_find_arr(st, st_end, "applications", &apps_end);
    if (apps) {
        const char *a0_end = NULL;
        const char *a0 = json_arr_elem(apps, apps_end, 0, &a0_end);
        if (a0 && *a0 == '{') {
            int is_idle = 0;
            json_get_bool(a0, a0_end, "isIdleScreen", &is_idle);
            if (!is_idle) {
                json_get_str(a0, a0_end, "displayName", new_app, sizeof(new_app));
                if (json_get_str_exact(a0, a0_end, "sessionId", new_sid, sizeof(new_sid)) != 0)
                    new_sid[0] = '\0';
                if (json_get_str_exact(a0, a0_end, "transportId", new_tid, sizeof(new_tid)) != 0)
                    new_tid[0] = '\0';
                if (new_tid[0])
                    new_has_media = app_has_media_ns(a0, a0_end, &new_ns_explicit);
            }
        }
    }

    if (strcmp(d->app, new_app) != 0) {
        snprintf(d->app, sizeof(d->app), "%s", new_app);
        changed = 1;
    }
    int tid_changed = strcmp(d->transport_id, new_tid) != 0;
    if (tid_changed && d->transport_id[0] && d->media_connected) {
        (void)tx_queue(d, d->transport_id, NS_CONN, "{\"type\":\"CLOSE\"}");
        fail_media_pending(d, "media session changed");
        d->media_connected = 0;
        d->media_ready = 0;
        d->media_wait_deadline = 0;
    }
    snprintf(d->session_id, sizeof(d->session_id), "%s", new_sid);
    snprintf(d->transport_id, sizeof(d->transport_id), "%s", new_tid);
    if (tid_changed || !d->media_connected || new_ns_explicit)
        d->has_media_ns = new_has_media;

    if (!d->transport_id[0]) {
        int had_playing = d->playing && strcmp(d->playing, "idle") != 0;
        int had_media = s_media == 1 && (d->title[0] != '\0' || d->artist[0] != '\0' ||
                                         d->album[0] != '\0' || d->duration_s >= 0.0);
        d->media_connected = 0;
        d->media_ready = 0;
        d->media_ns_explicit = 0;
        d->media_wait_deadline = 0;
        media_clear(d);
        if (had_playing || had_media) changed = 1;
    } else if (tid_changed || !d->media_connected) {
        media_clear(d);
        if (d->has_media_ns) {
            if (connect_media_transport(d, d->transport_id, new_ns_explicit) != 0) {
                if (req_id) resolve_pending(d, req_id, 0, 1, "");
                dev_close_conn(d, 1, "send failed");
                return;
            }
        } else {
            d->media_connected = 1;
            d->media_ready = 1;
            d->media_ns_explicit = new_ns_explicit;
            d->media_wait_deadline = 0;
        }
    }

    if (changed) s_dirty |= d->report;
    if (req_id) resolve_pending(d, req_id, 0, 1, "");
    drain_queued(d);
}

static void handle_media_status(cdev_t *d, const char *json, const char *end, uint32_t req_id) {
    d->media_ready = 1;
    d->media_wait_deadline = 0;
    const char *arr_end = NULL;
    const char *arr = json_find_arr(json, end, "status", &arr_end);
    if (!arr) {
        if (req_id) resolve_pending(d, req_id, 1, 1, "");
        drain_queued(d);
        return;
    }

    const char *s0_end = NULL;
    const char *s0 = json_arr_elem(arr, arr_end, 0, &s0_end);
    const char *was_playing = d->playing;
    int changed = 0;

    if (!s0 || *s0 != '{') {
        if ((d->playing && strcmp(d->playing, "idle") != 0) ||
            (s_media == 1 && (d->title[0] || d->artist[0] || d->album[0] || d->duration_s >= 0.0)))
            changed = 1;
        media_clear(d);
    } else {
        const char *msid_v = json_find_key(s0, s0_end, "mediaSessionId");
        if (msid_v) {
            int64_t msid = -1;
            if (json_read_i64(msid_v, s0_end, &msid) == 0) d->media_session_id = msid;
            else if (json_is_null(msid_v, s0_end)) d->media_session_id = -1;
        }

        char pstate[32] = "";
        json_get_str_exact(s0, s0_end, "playerState", pstate, sizeof(pstate));
        const char *np = (plg_streq(pstate, "PLAYING") || plg_streq(pstate, "BUFFERING")) ? "playing" :
                         plg_streq(pstate, "PAUSED") ? "paused" : "idle";
        if (d->playing != np) {
            d->playing = np;
            changed = 1;
        }

        double cur_time = -1.0;
        if (json_get_double(s0, s0_end, "currentTime", &cur_time) < 0 ||
            cur_time < 0.0 || cur_time > 2147483647.0)
            cur_time = -1.0;

        char title[sizeof(d->title)] = "";
        char artist[sizeof(d->artist)] = "";
        char album[sizeof(d->album)] = "";
        double dur = -1.0;
        int got_meta = 0;

        const char *med_end = NULL;
        const char *med = json_find_obj(s0, s0_end, "media", &med_end);
        if (med) {
            double dv = -1.0;
            if (json_get_double(med, med_end, "duration", &dv) == 0 && dv > 0.0 && dv <= 2147483647.0) dur = dv;
            const char *meta_end = NULL;
            const char *meta = json_find_obj(med, med_end, "metadata", &meta_end);
            if (meta) {
                got_meta = 1;
                char raw[4 * HUB_MEDIA_TEXT + 4];
                if (json_get_str(meta, meta_end, "title", raw, sizeof(raw)) == 0)
                    hub_media_text(raw, title, sizeof(title));
                if (json_get_str(meta, meta_end, "artist", raw, sizeof(raw)) == 0)
                    hub_media_text(raw, artist, sizeof(artist));
                if (!artist[0] && json_get_str(meta, meta_end, "albumArtist", raw, sizeof(raw)) == 0)
                    hub_media_text(raw, artist, sizeof(artist));
                if (!artist[0] && json_get_str(meta, meta_end, "subtitle", raw, sizeof(raw)) == 0)
                    hub_media_text(raw, artist, sizeof(artist));
                if (json_get_str(meta, meta_end, "albumName", raw, sizeof(raw)) == 0)
                    hub_media_text(raw, album, sizeof(album));
            }
        }
        if (!got_meta && strcmp(np, "idle") != 0) {
            /* keep prior metadata on sparse MEDIA_STATUS updates */
            snprintf(title, sizeof(title), "%s", d->title);
            snprintf(artist, sizeof(artist), "%s", d->artist);
            snprintf(album, sizeof(album), "%s", d->album);
            if (dur < 0.0) dur = d->duration_s;
        }

        uint64_t now = plg_mono_ms();
        int meta_changed = strcmp(title, d->title) != 0 || strcmp(artist, d->artist) != 0 ||
                           strcmp(album, d->album) != 0 ||
                           (dur >= 0.0) != (d->duration_s >= 0.0) ||
                           (dur >= 0.0 && dabs(dur - d->duration_s) >= 1.0);
        int el_changed = (cur_time >= 0.0) != (d->elapsed_s >= 0.0);
        if (!el_changed && cur_time >= 0.0 && d->elapsed_s >= 0.0) {
            double expect = d->elapsed_s + ((was_playing && strcmp(was_playing, "playing") == 0)
                                            ? (double)(now - d->elapsed_at) / 1000.0 : 0.0);
            if (dabs(cur_time - expect) > 2.0) el_changed = 1;
        }

        if ((meta_changed || el_changed) && s_media == 1) changed = 1;
        snprintf(d->title, sizeof(d->title), "%s", title);
        snprintf(d->artist, sizeof(d->artist), "%s", artist);
        snprintf(d->album, sizeof(d->album), "%s", album);
        d->duration_s = dur;
        d->elapsed_s = cur_time;
        d->elapsed_at = now;
        if (cur_time >= 0.0 && d->seek_target >= 0.0) {
            int matched = dabs(cur_time - d->seek_target) < 2.0;
            int expired = d->seek_target_at && (now - d->seek_target_at >= 500);
            int exact_reply = req_id != 0 && req_id == d->seek_target_req;
            if (matched || expired || exact_reply) {
                d->seek_target = -1.0;
                d->seek_target_at = 0;
                d->seek_target_req = 0;
            }
        }
    }

    if (changed) s_dirty |= d->report;
    if (req_id) resolve_pending(d, req_id, 1, 1, "");
    drain_queued(d);
}

static void handle_cast_frame(cdev_t *d, const uint8_t *body, size_t len) {
    cast_msg_t msg;
    if (pb_decode_cast(body, len, &msg, s_payload_scratch, sizeof(s_payload_scratch)) != 0) {
        printf("[-] " ID ": %s: ignored malformed protobuf frame (%u bytes)\n", d->id, (unsigned)len);
        return;
    }
    if (msg.payload_type != 0 || !msg.payload_utf8) return;
    if (strcmp(msg.dest_id, SENDER_ID) != 0 && strcmp(msg.dest_id, "*") != 0) return;
    d->last_rx_at = plg_mono_ms();

    const char *json = msg.payload_utf8;
    const char *end = json + msg.payload_len;
    char type[48] = "";
    if (json_get_str_exact(json, end, "type", type, sizeof(type)) != 0) return;
    int64_t rid64 = 0;
    uint32_t req_id = (json_get_i64(json, end, "requestId", &rid64) == 0 && rid64 > 0 && rid64 <= UINT32_MAX)
                          ? (uint32_t)rid64 : 0;

    if (strcmp(msg.ns, NS_HEARTBEAT) == 0) {
        if (strcmp(type, "PING") == 0) {
            if (tx_queue(d, msg.source_id, NS_HEARTBEAT, "{\"type\":\"PONG\"}") != 0) {
                dev_close_conn(d, !d->is_pair, d->is_pair ? "status" : "send failed");
            }
        }
        return;
    }
    if (strcmp(msg.ns, NS_CONN) == 0) {
        if (strcmp(type, "CLOSE") == 0) {
            if (strcmp(msg.source_id, RECEIVER_ID) == 0) {
                printf("[-] " ID ": %s: receiver sent CLOSE\n", d->id);
                dev_close_conn(d, !d->is_pair, d->is_pair ? "status" : "connection closed");
            } else if (!d->is_pair && d->transport_id[0] && strcmp(msg.source_id, d->transport_id) == 0) {
                fail_media_pending(d, "media session closed");
                d->media_connected = 0;
                d->media_ready = 0;
                d->has_media_ns = 0;
                d->media_ns_explicit = 0;
                d->media_wait_deadline = 0;
                d->transport_id[0] = '\0';
                d->session_id[0] = '\0';
                d->app[0] = '\0';
                media_clear(d);
                {
                    uint32_t rid = next_req(d);
                    char gs[64];
                    snprintf(gs, sizeof(gs), "{\"type\":\"GET_STATUS\",\"requestId\":%u}", rid);
                    (void)tx_queue(d, RECEIVER_ID, NS_RECEIVER, gs);
                }
                s_dirty |= d->report;
            }
        }
        return;
    }
    if (strcmp(msg.ns, NS_RECEIVER) == 0) {
        if (strcmp(msg.source_id, RECEIVER_ID) != 0) return;
        if (strcmp(type, "RECEIVER_STATUS") == 0) {
            handle_receiver_status(d, json, end, req_id);
        } else if (strcmp(type, "INVALID_REQUEST") == 0) {
            char rsn[64] = "";
            json_get_str(json, end, "reason", rsn, sizeof(rsn));
            if (d->is_pair) {
                char pmsg[384];
                snprintf(pmsg, sizeof(pmsg), "No CASTV2 response from %s on port %d", d->host, d->port);
                pair_finish(0, "error", pmsg, "");
                return;
            }
            if (req_id && req_id == d->vol_target_req) {
                d->vol_target = -1.0;
                d->vol_target_at = 0;
                d->vol_target_req = 0;
            }
            if (req_id) resolve_pending(d, req_id, 0, 0, rsn[0] ? rsn : "invalid request");
        }
        return;
    }
    if (d->is_pair) return;
    if (strcmp(msg.ns, NS_MEDIA) == 0) {
        if (!d->transport_id[0] || strcmp(msg.source_id, d->transport_id) != 0) return;
        if (strcmp(type, "MEDIA_STATUS") == 0) {
            handle_media_status(d, json, end, req_id);
        } else if (strcmp(type, "INVALID_REQUEST") == 0 || strcmp(type, "LOAD_FAILED") == 0 ||
                   strcmp(type, "LOAD_CANCELLED") == 0) {
            char rsn[64] = "";
            json_get_str(json, end, "reason", rsn, sizeof(rsn));
            if (req_id && req_id == d->seek_target_req) {
                d->seek_target = -1.0;
                d->seek_target_at = 0;
                d->seek_target_req = 0;
            }
            if (req_id) resolve_pending(d, req_id, 1, 0, rsn[0] ? rsn : type);
        }
        return;
    }
}

/* ---- Non-blocking connection / TLS engine ---- */

static void start_tcp_connect(cdev_t *d) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->port);
    sin.sin_addr = d->lookup.ip;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        dev_close_conn(d, !d->is_pair, d->is_pair ? "connect" : "socket failed");
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r != 0 && errno != EINPROGRESS) {
        close(fd);
        dev_close_conn(d, !d->is_pair, d->is_pair ? "connect" : "connect failed");
        return;
    }
    d->fd = fd;
    d->events = POLLOUT;
    d->conn_state = CS_CONNECT;
    d->deadline = plg_mono_ms() + CONNECT_TIMEOUT_MS;
    if (d->is_pair && d->deadline > s_pair_deadline) d->deadline = s_pair_deadline;
}

static void start_conn(cdev_t *d) {
    if (d->conn_state != CS_IDLE && d->conn_state != CS_BACKOFF) return;
    d->last_conn_attempt = plg_mono_ms();
    if (!plg_host_name_ok(d->host)) {
        dev_close_conn(d, !d->is_pair, d->is_pair ? "lookup" : "bad host");
        return;
    }
    int lr = lookup_ip(&d->lookup);
    if (lr == 1) {
        start_tcp_connect(d);
    } else if (lr == 0) {
        d->conn_state = CS_LOOKUP;
        if (d->is_pair && d->lookup.pid > 0 && d->lookup.deadline > s_pair_deadline)
            d->lookup.deadline = s_pair_deadline;
    } else {
        dev_close_conn(d, !d->is_pair, d->is_pair ? "lookup" : "lookup failed");
    }
}

static void start_tls_handshake(cdev_t *d) {
    if (!d->tls) {
        d->tls = calloc(1, sizeof(*d->tls));
        if (!d->tls) {
            dev_close_conn(d, !d->is_pair, d->is_pair ? "tls" : "out of memory");
            return;
        }
    }
    memset(&d->tls->x, 0, sizeof(d->tls->x));
    d->tls->x.vtable = &tls_x_vtable;
    /* pin_path = NULL: Cast devices rotate self-signed certificates periodically (see top comment). */
    tls_client_init(&d->tls->sc);
    br_ssl_engine_set_x509(&d->tls->sc.eng, &d->tls->x.vtable);
    br_ssl_engine_set_buffer(&d->tls->sc.eng, d->tls->iobuf, sizeof(d->tls->iobuf), 1);
    int resume = d->sess.session_id_len != 0;
    if (resume) br_ssl_engine_set_session_parameters(&d->tls->sc.eng, &d->sess);
    br_ssl_client_reset(&d->tls->sc, NULL, resume);
    d->conn_state = CS_TLS;
    d->deadline = plg_mono_ms() + CONNECT_TIMEOUT_MS;
    if (d->is_pair && d->deadline > s_pair_deadline) d->deadline = s_pair_deadline;
    d->need_connect_msg = 1;
}

static void consume_rx_bytes(cdev_t *d, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len && d->conn_state == CS_READY) {
        if (d->rx_hdr_got < 4) {
            size_t need = 4 - d->rx_hdr_got;
            size_t take = (len - off < need) ? (len - off) : need;
            memcpy(d->rx_hdr + d->rx_hdr_got, data + off, take);
            d->rx_hdr_got += take;
            off += take;
            if (d->rx_hdr_got == 4) {
                uint32_t flen = ((uint32_t)d->rx_hdr[0] << 24) |
                                ((uint32_t)d->rx_hdr[1] << 16) |
                                ((uint32_t)d->rx_hdr[2] << 8) |
                                (uint32_t)d->rx_hdr[3];
                if (flen == 0 || flen > MAX_FRAME_LEN) {
                    printf("[-] " ID ": %s: invalid frame length %u, reconnecting\n", d->id, flen);
                    dev_close_conn(d, !d->is_pair, d->is_pair ? "status" : "protocol error");
                    return;
                }
                d->rx_body = malloc(flen);
                if (!d->rx_body) {
                    dev_close_conn(d, !d->is_pair, d->is_pair ? "status" : "out of memory");
                    return;
                }
                d->rx_len = flen;
                d->rx_got = 0;
            }
            continue;
        }
        size_t need = d->rx_len - d->rx_got;
        size_t take = (len - off < need) ? (len - off) : need;
        memcpy(d->rx_body + d->rx_got, data + off, take);
        d->rx_got += take;
        off += take;
        if (d->rx_got == d->rx_len) {
            uint8_t *body = d->rx_body;
            size_t blen = d->rx_len;
            d->rx_body = NULL;
            d->rx_hdr_got = 0;
            d->rx_len = d->rx_got = 0;
            handle_cast_frame(d, body, blen);
            free(body);
        }
    }
}

static void pump_tls(cdev_t *d) {
    if (!d->tls) return;
    br_ssl_engine_context *eng = &d->tls->sc.eng;
    int can_send = 1, can_recv = 1;
    short want = 0;
    for (;;) {
        if (d->fd < 0 || (d->conn_state != CS_TLS && d->conn_state != CS_READY)) return;
        unsigned st = br_ssl_engine_current_state(eng);
        if (st == BR_SSL_CLOSED) {
            int err = br_ssl_engine_last_error(eng);
            if (err != BR_ERR_OK) printf("[-] " ID ": %s: TLS closed (BearSSL error %d)\n", d->id, err);
            memset(&d->sess, 0, sizeof(d->sess));
            const char *why = d->is_pair ? (d->conn_state == CS_TLS ? "tls" : "status") : "connection lost";
            dev_close_conn(d, !d->is_pair, why);
            return;
        }
        if ((st & BR_SSL_SENDAPP) && d->conn_state == CS_TLS) {
            if (!d->is_pair) br_ssl_engine_get_session_parameters(eng, &d->sess);
            d->conn_state = CS_READY;
            d->backoff_ms = 0;
            d->last_hb_tx = d->last_rx_at = plg_mono_ms();
            if (d->need_connect_msg) {
                d->need_connect_msg = 0;
                uint32_t rid = d->is_pair ? 1U : next_req(d);
                char q[96];
                snprintf(q, sizeof(q), "{\"type\":\"GET_STATUS\",\"requestId\":%u}", rid);
                if (tx_queue(d, RECEIVER_ID, NS_CONN, "{\"type\":\"CONNECT\",\"origin\":{},\"userAgent\":\"Harmony-NG\"}") != 0 ||
                    tx_queue(d, RECEIVER_ID, NS_RECEIVER, q) != 0) {
                    dev_close_conn(d, !d->is_pair, d->is_pair ? "status" : "send failed");
                    return;
                }
            }
            if (!d->is_pair) printf("[*] " ID ": connected to %s (port %d)\n", d->id, d->port);
            continue;
        }
        if (st & BR_SSL_RECVAPP) {
            size_t len = 0;
            unsigned char *b = br_ssl_engine_recvapp_buf(eng, &len);
            consume_rx_bytes(d, b, len);
            if (d->conn_state != CS_READY) return;
            br_ssl_engine_recvapp_ack(eng, len);
            continue;
        }
        if ((st & BR_SSL_SENDAPP) && d->tx_off < d->tx_len) {
            size_t len = 0;
            unsigned char *b = br_ssl_engine_sendapp_buf(eng, &len);
            size_t rem = d->tx_len - d->tx_off;
            if (len > rem) len = rem;
            memcpy(b, d->tx_buf + d->tx_off, len);
            br_ssl_engine_sendapp_ack(eng, len);
            d->tx_off += len;
            if (d->tx_off == d->tx_len) {
                d->tx_off = d->tx_len = 0;
                br_ssl_engine_flush(eng, 0);
            }
            continue;
        }
        if ((st & BR_SSL_SENDREC) && can_send) {
            size_t len = 0;
            unsigned char *b = br_ssl_engine_sendrec_buf(eng, &len);
            ssize_t n = send(d->fd, b, len, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                can_send = 0;
                want |= POLLOUT;
            } else if (n <= 0) {
                const char *why = d->is_pair ? (d->conn_state == CS_TLS ? "tls" : "status") : "send failed";
                dev_close_conn(d, !d->is_pair, why);
                return;
            } else {
                br_ssl_engine_sendrec_ack(eng, (size_t)n);
                continue;
            }
        }
        if ((st & BR_SSL_RECVREC) && can_recv) {
            size_t len = 0;
            unsigned char *b = br_ssl_engine_recvrec_buf(eng, &len);
            ssize_t n = recv(d->fd, b, len, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                can_recv = 0;
                want |= POLLIN;
            } else if (n <= 0) {
                const char *why = d->is_pair ? (d->conn_state == CS_TLS ? "tls" : "status") : "disconnected";
                dev_close_conn(d, !d->is_pair, why);
                return;
            } else {
                br_ssl_engine_recvrec_ack(eng, (size_t)n);
                continue;
            }
        }
        if (st & BR_SSL_SENDREC) want |= POLLOUT;
        if (st & BR_SSL_RECVREC) want |= POLLIN;
        d->events = want;
        return;
    }
}

static void expire_cmds(cdev_t *d, uint64_t now) {
    for (int i = 0; i < MAX_PENDING; i++) {
        if (d->pending[i].active && now >= d->pending[i].deadline) {
            plg_reply(s_hub_fd, &d->pending[i].msg, 0, "device timeout");
            d->pending[i].active = 0;
        }
    }
    int qi = 0;
    int popped = 0;
    while (qi < d->nqueued) {
        queued_cmd_t *q = &d->queued[qi];
        if (q->msg.is_repeat && now - q->enqueued_at >= PLG_STALE_REPEAT_MS) {
            for (int j = qi + 1; j < d->nqueued; j++) d->queued[j - 1] = d->queued[j];
            d->nqueued--;
            popped = 1;
            continue;
        }
        if (now >= q->deadline) {
            if (plg_once(&q->msg)) {
                if (cmd_is_media(q->msg.command) && d->got_status && (!d->transport_id[0] || !d->has_media_ns))
                    plg_reply(s_hub_fd, &q->msg, 0, "no active media session");
                else
                    plg_reply(s_hub_fd, &q->msg, 0, "device timeout");
            }
            for (int j = qi + 1; j < d->nqueued; j++) d->queued[j - 1] = d->queued[j];
            d->nqueued--;
            popped = 1;
        } else {
            qi++;
        }
    }
    if (popped) drain_queued(d);
}

static void dev_step(cdev_t *d, short revents, short lrev) {
    uint64_t now = plg_mono_ms();
    if (d->is_pair) {
        if (!s_pair_active) return;
        if (now >= s_pair_deadline) {
            const char *why = d->conn_state == CS_LOOKUP ? "lookup" :
                              d->conn_state == CS_CONNECT ? "connect" :
                              d->conn_state == CS_TLS ? "tls" : "status";
            dev_close_conn(d, 0, why);
            return;
        }
    } else {
        expire_cmds(d, now);
    }

    if (d->conn_state == CS_LOOKUP) {
        if (lookup_step(&d->lookup, lrev)) {
            if (d->lookup.ip.s_addr) start_tcp_connect(d);
            else dev_close_conn(d, !d->is_pair, d->is_pair ? "lookup" : "lookup failed");
        }
        return;
    }
    if (d->conn_state == CS_CONNECT) {
        if (revents) {
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(d->fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
                start_tls_handshake(d);
                if (d->conn_state == CS_TLS) pump_tls(d);
            } else {
                lookup_doubt(&d->lookup);
                dev_close_conn(d, !d->is_pair, d->is_pair ? "connect" : "offline");
            }
        } else if (now >= d->deadline) {
            lookup_doubt(&d->lookup);
            dev_close_conn(d, !d->is_pair, d->is_pair ? "connect" : "connect timeout");
        }
        return;
    }
    if (d->conn_state == CS_TLS) {
        if (revents) pump_tls(d);
        if (d->conn_state == CS_TLS && now >= d->deadline) {
            dev_close_conn(d, !d->is_pair, d->is_pair ? "tls" : "TLS timeout");
        }
        return;
    }
    if (d->conn_state == CS_READY) {
        if (!d->is_pair && now - d->last_rx_at >= PONG_TIMEOUT_MS) {
            printf("[-] " ID ": %s: heartbeat timeout, reconnecting\n", d->id);
            dev_close_conn(d, 1, "heartbeat timeout");
            return;
        }
        if (!d->is_pair && now - d->last_hb_tx >= PING_INTERVAL_MS) {
            d->last_hb_tx = now;
            if (tx_queue(d, RECEIVER_ID, NS_HEARTBEAT, "{\"type\":\"PING\"}") != 0) {
                dev_close_conn(d, 1, "send failed");
                return;
            }
        }
        if (revents || d->tx_off < d->tx_len) pump_tls(d);
        if (d->conn_state == CS_READY && !d->is_pair &&
            d->media_connected && !d->media_ready && d->media_wait_deadline &&
            now >= d->media_wait_deadline) {
            d->media_wait_deadline = 0;
            if (!d->media_ns_explicit) d->has_media_ns = 0;
            d->media_ready = 1;
            drain_queued(d);
        }
        if (!d->is_pair && d->drop_when_idle && !d->report && d->nqueued == 0 && !has_any_pending(d)) {
            dev_free_resources(d);
        }
        return;
    }
    if (d->is_pair) return;
    if (d->drop_when_idle && !d->report && d->nqueued == 0 && !has_any_pending(d)) {
        dev_free_resources(d);
        return;
    }
    if (d->conn_state == CS_BACKOFF) {
        if ((d->report || d->nqueued > 0) && now >= d->next_conn_at) start_conn(d);
        return;
    }
    if (d->conn_state == CS_IDLE && (d->report || d->nqueued > 0)) {
        start_conn(d);
    }
}

/* ---- Device registry & Hub inventory ---- */

static cdev_t *find_dev(const char *id) {
    for (int i = 0; i < s_ndevs; i++)
        if (strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    return NULL;
}

static void dev_set_addr(cdev_t *d, const char *host, int port) {
    if (strcmp(d->host, host) == 0 && d->port == port) return;
    d->lookup_gen++;
    lookup_stop(&d->lookup);
    dev_close_conn(d, 0, "address changed");
    memset(&d->sess, 0, sizeof(d->sess));
    snprintf(d->host, sizeof(d->host), "%s", host);
    snprintf(d->lookup.host, sizeof(d->lookup.host), "%s", host);
    d->lookup.ip.s_addr = 0;
    d->lookup.again = d->lookup.ended = 0;
    d->port = port;
    d->backoff_ms = 0;
    d->next_conn_at = 0;
    d->known = d->available = 0;
}

static cdev_t *add_dev(const char *id) {
    cdev_t *d = find_dev(id);
    if (d) return d;
    if (s_ndevs == MAX_DEVS) {
        for (int pass = 0; pass < 2 && !d; pass++) {
            for (int i = 0; i < s_ndevs; i++) {
                if (s_devs[i].report || has_any_pending(&s_devs[i]) || s_devs[i].nqueued > 0) continue;
                if (pass == 0 && s_devs[i].conn_state != CS_IDLE) continue;
                d = &s_devs[i];
                dev_free_resources(d);
                break;
            }
        }
        if (!d) return NULL;
    } else {
        d = &s_devs[s_ndevs++];
    }
    unsigned cgen = d->conn_gen + 1, lgen = d->lookup_gen + 1;
    memset(d, 0, sizeof(*d));
    d->conn_gen = cgen;
    d->lookup_gen = lgen;
    snprintf(d->id, sizeof(d->id), "%s", id);
    d->fd = -1;
    d->port = DEFAULT_PORT;
    d->volume_step = 5;
    d->seek_step = 10;
    d->max_volume = 100;
    d->standby = -1;
    d->volume = -1;
    d->volume_exact = -1.0;
    d->muted = -1;
    d->media_session_id = -1;
    d->elapsed_s = -1.0;
    d->duration_s = -1.0;
    d->vol_target = -1.0;
    d->seek_target = -1.0;
    return d;
}

static struct {
    char id[64], host[64];
    int port, volume_step, seek_step, max_volume;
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
    s_found[s_nfound].port = (int)plg_json_num(cfg, "port", DEFAULT_PORT, 1, 65535);
    s_found[s_nfound].volume_step = (int)plg_json_num(cfg, "volume_step", 5, 1, 50);
    s_found[s_nfound].seek_step = (int)plg_json_num(cfg, "seek_step", 10, 1, 300);
    s_found[s_nfound].max_volume = (int)plg_json_num(cfg, "max_volume", 100, 0, 100);
    s_nfound++;
}

static void inv_done(void) {
    int before = 0, after = 0;
    int was_report[MAX_DEVS];
    for (int i = 0; i < s_ndevs; i++) {
        was_report[i] = s_devs[i].report;
        before += s_devs[i].report;
        s_devs[i].report = 0;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s_nfound; i++) {
            cdev_t *d = find_dev(s_found[i].id);
            if (pass == 0 ? !d : d != NULL) continue;
            if (!d && !(d = add_dev(s_found[i].id))) continue;
            dev_set_addr(d, s_found[i].host, s_found[i].port);
            d->volume_step = s_found[i].volume_step;
            d->seek_step = s_found[i].seek_step;
            d->max_volume = s_found[i].max_volume;
            d->report = 1;
            d->drop_when_idle = 0;
            after++;
            if (d->conn_state == CS_IDLE) start_conn(d);
        }
    }
    for (int i = 0; i < s_ndevs; i++) {
        if (was_report[i] && !s_devs[i].report) {
            if (s_devs[i].nqueued == 0 && !has_any_pending(&s_devs[i]))
                dev_free_resources(&s_devs[i]);
            else
                s_devs[i].drop_when_idle = 1;
        }
    }
    if (!s_inv_ok || before != after) {
        printf("[*] " ID ": reporting the state of %d device(s)\n", after);
        s_dirty = 1;
    }
    if (s_nover && s_nover != s_nover_logged)
        printf("[-] " ID ": %d more device(s) exceed the limit of %d\n", s_nover, MAX_DEVS);
    s_nover_logged = s_nover;
    s_inv_ok = 1;
}

/* ---- State reporting ---- */

static void report_states(int fd) {
    uint64_t now = plg_mono_ms();
    int left = 0;
    for (int i = 0; i < s_ndevs; i++) left += s_devs[i].report && s_devs[i].known;
    for (int i = 0; i < s_ndevs; i++) {
        const cdev_t *d = &s_devs[i];
        if (!d->report || !d->known) continue;
        const char *pwr = d->standby == 1 ? "off" : "on";
        hub_state_t st = {d->id, d->available, pwr, d->volume, d->muted, d->playing, d->app};
        left--;
        if (s_media == 1) {
            long el = -1;
            if (d->available && d->elapsed_s >= 0.0) {
                double e = d->elapsed_s;
                if (d->playing && strcmp(d->playing, "playing") == 0) e += (double)(now - d->elapsed_at) / 1000.0;
                if (d->duration_s > 0.0 && e > d->duration_s) e = d->duration_s;
                if (e < 0.0) e = 0.0;
                if (e > 2147483647.0) e = 2147483647.0;
                el = (long)e;
            }
            long du = -1;
            if (d->available && d->duration_s >= 0.0 && d->duration_s <= 2147483647.0)
                du = (long)d->duration_s;
            hub_state_add_media(&st, &(hub_media_t){d->title, d->artist, d->album, el, du}, (size_t)left * 420);
        } else {
            hub_state_add(&st);
        }
    }
    hub_state_send(fd, ID);
    s_last_report_ms = now;
    s_dirty = 0;
    s_reported = 1;
}

static void flush_states(int fd) {
    uint64_t since = plg_mono_ms() - s_last_report_ms;
    int any = 0;
    for (int i = 0; i < s_ndevs; i++) any |= s_devs[i].report && s_devs[i].known;
    if ((s_dirty && since >= REPORT_GAP_MS) || ((any || s_reported) && since >= HEARTBEAT_MS))
        report_states(fd);
}

/* ---- Non-blocking pairing check ---- */

static void check_pair(const plg_msg_t *m, const char *buf) {
    char host[64] = "";
    const char *bend = buf + strlen(buf);
    const char *cfg_end = NULL, *cfg_obj = json_find_obj(buf, bend, "config", &cfg_end);

    const char *hv = json_find_key(buf, bend, "host");
    if (hv) {
        if (json_read_str_exact(hv, bend, host, sizeof(host)) == -2) {
            plg_status(ID, 0, "start_pair", "error", "Enter the device's IP address or host name", "");
            return;
        }
    }
    if (!host[0] && cfg_obj) {
        const char *chv = json_find_key(cfg_obj, cfg_end, "host");
        if (chv && json_read_str_exact(chv, cfg_end, host, sizeof(host)) == -2) {
            plg_status(ID, 0, "start_pair", "error", "Enter the device's IP address or host name", "");
            return;
        }
    }
    if (!host[0]) snprintf(host, sizeof(host), "%s", m->host);
    if (!plg_host_name_ok(host)) {
        plg_status(ID, 0, "start_pair", "error", "Enter the device's IP address or host name", "");
        return;
    }

    int has_port = 0, port = 0;
    if (json_get_port_strict(buf, bend, "port", &has_port, &port) != 0) {
        plg_status(ID, 0, "start_pair", "error", "Port must be an integer from 1 to 65535", "");
        return;
    }
    if (!has_port && cfg_obj) {
        if (json_get_port_strict(cfg_obj, cfg_end, "port", &has_port, &port) != 0) {
            plg_status(ID, 0, "start_pair", "error", "Port must be an integer from 1 to 65535", "");
            return;
        }
    }
    if (!has_port) port = DEFAULT_PORT;

    uint64_t timeout_ms = PAIR_TIMEOUT_MS;
    int64_t ts = 0;
    if (json_get_i64(buf, bend, "timeout_s", &ts) == 0) {
        if (ts < 1) ts = 1;
        if (ts > 30) ts = 30;
        timeout_ms = (uint64_t)ts * 1000ULL;
    }

    pair_cancel();
    unsigned pcgen = s_pair_dev.conn_gen + 1, plgen = s_pair_dev.lookup_gen + 1;
    memset(&s_pair_dev, 0, sizeof(s_pair_dev));
    s_pair_dev.conn_gen = pcgen;
    s_pair_dev.lookup_gen = plgen;
    s_pair_dev.is_pair = 1;
    s_pair_dev.fd = -1;
    snprintf(s_pair_dev.id, sizeof(s_pair_dev.id), "pair");
    snprintf(s_pair_dev.host, sizeof(s_pair_dev.host), "%s", host);
    snprintf(s_pair_dev.lookup.host, sizeof(s_pair_dev.lookup.host), "%s", host);
    s_pair_dev.port = port;
    s_pair_active = 1;
    s_pair_deadline = plg_mono_ms() + timeout_ms;
    start_conn(&s_pair_dev);
}

/* ---- Hub datagram dispatch ---- */

static void handle_datagram(int fd, const char *buf) {
    char ev[64];
    if (plg_event(buf, ev, sizeof(ev))) {
        if (strcmp(ev, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            s_inv.next = plg_mono_ms();
        }
        return;
    }

    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        check_pair(&m, buf);
        return;
    }
    if (m.stale || !m.command[0]) return;
    if (!cmd_is_known(m.command)) {
        char safe_cmd[48];
        sanitize_log(m.command, safe_cmd, sizeof(safe_cmd));
        printf("[-] " ID ": unknown command %s\n", safe_cmd);
        if (plg_once(&m)) plg_reply(fd, &m, 0, "unknown command");
        return;
    }
    if (!m.host[0] || !plg_host_name_ok(m.host)) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "bad host");
        return;
    }
    const char *dev_key = m.device_id[0] ? m.device_id : m.host;
    if (m.is_release || (m.is_repeat && !cmd_is_repeatable(m.command))) {
        (void)find_dev(dev_key);
        return;
    }

    cdev_t *d = add_dev(dev_key);
    if (!d) {
        if (plg_once(&m)) plg_reply(fd, &m, 0, "too many devices");
        return;
    }
    const char *buf_end = buf + strlen(buf);
    int use_fallback = d->report || !json_find_key(buf, buf_end, "config");
    int port = (int)plg_json_num(buf, "port", use_fallback ? d->port : DEFAULT_PORT, 1, 65535);
    int volume_step = (int)plg_json_num(buf, "volume_step", use_fallback ? d->volume_step : 5, 1, 50);
    int seek_step = (int)plg_json_num(buf, "seek_step", use_fallback ? d->seek_step : 10, 1, 300);
    int max_volume = (int)plg_json_num(buf, "max_volume", use_fallback ? d->max_volume : 100, 0, 100);
    d->volume_step = volume_step;
    d->seek_step = seek_step;
    d->max_volume = max_volume;
    dev_set_addr(d, m.host, port);

    int has_by = 0;
    double by_delta = 0.0;
    if (plg_streq(m.command, "SetVolume")) {
        const char *bv = json_find_key(buf, buf_end, "by");
        int by_is_null = 0;
        if (bv) {
            const char *bw = json_ws(bv, buf_end);
            if (buf_end - bw >= 4 && memcmp(bw, "null", 4) == 0) {
                const char *ba = json_ws(bw + 4, buf_end);
                if (ba == buf_end || *ba == ',' || *ba == '}') by_is_null = 1;
            }
        }
        if (bv && !by_is_null) {
            if (json_read_double(bv, buf_end, &by_delta) != 0) {
                if (plg_once(&m)) plg_reply(fd, &m, 0, "bad volume delta");
                return;
            }
            has_by = 1;
        } else {
            const char *vv = json_find_key(buf, buf_end, "value");
            double vnum = 0.0;
            if (!vv || json_read_double(vv, buf_end, &vnum) != 0) {
                if (plg_once(&m)) plg_reply(fd, &m, 0, "missing volume");
                return;
            }
            m.value = (long)(vnum + (vnum >= 0.0 ? 0.5 : -0.5));
        }
    }

    if (d->nqueued == 0 && d->conn_state == CS_READY && d->got_status &&
        !(cmd_is_media(m.command) && d->transport_id[0] && d->has_media_ns && !d->media_ready)) {
        exec_cmd_now(d, &m, has_by, by_delta, volume_step, seek_step, max_volume);
        return;
    }

    /* Do not enqueue repeat bursts while still connecting / awaiting initial status */
    if (m.is_repeat && (d->conn_state != CS_READY || !d->got_status)) {
        return;
    }

    /* Queue while connecting/handshaking/waiting for status or preserving FIFO order */
    uint64_t now = plg_mono_ms();
    if (d->nqueued < MAX_QUEUED) {
        queued_cmd_t *q = &d->queued[d->nqueued++];
        q->active = 1;
        q->msg = m;
        q->has_by = has_by;
        q->by_delta = by_delta;
        q->volume_step = volume_step;
        q->seek_step = seek_step;
        q->max_volume = max_volume;
        q->enqueued_at = now;
        q->deadline = now + (m.is_repeat ? PLG_STALE_REPEAT_MS : CMD_TIMEOUT_MS);
    } else if (plg_once(&m)) {
        plg_reply(fd, &m, 0, "busy connecting");
    }
    if (d->conn_state == CS_IDLE ||
        (d->conn_state == CS_BACKOFF && (now >= d->next_conn_at || now - d->last_conn_attempt >= BACKOFF_MIN_MS))) {
        start_conn(d);
    }
}

int main(int argc, char **argv) {
    char path[128];
    s_hub_fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_hub_fd < 0) return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = plg_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (s_inv.fd < 0 && now >= s_inv.next) {
            s_nfound = s_nover = 0;
            inv_start(&s_inv);
        }

        struct pollfd pfds[2 + 2 * (MAX_DEVS + 1)];
        int dev_fd_idx[MAX_DEVS], dev_lk_idx[MAX_DEVS];
        int polled_fd[MAX_DEVS], polled_lfd[MAX_DEVS];
        unsigned polled_cgen[MAX_DEVS], polled_lgen[MAX_DEVS];
        for (int i = 0; i < MAX_DEVS; i++) {
            dev_fd_idx[i] = dev_lk_idx[i] = -1;
            polled_fd[i] = polled_lfd[i] = -1;
            polled_cgen[i] = polled_lgen[i] = 0;
        }
        int pair_fd_idx = -1, pair_lk_idx = -1;
        int polled_pair_fd = -1, polled_pair_lfd = -1;
        unsigned polled_pair_cgen = 0, polled_pair_lgen = 0;
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){.fd = s_hub_fd, .events = POLLIN};
        int inv_idx = -1;
        if (s_inv.fd >= 0) {
            inv_idx = nfds;
            pfds[nfds++] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
        }
        if (s_pair_active) {
            polled_pair_cgen = s_pair_dev.conn_gen;
            polled_pair_lgen = s_pair_dev.lookup_gen;
            if (s_pair_dev.fd >= 0 && s_pair_dev.events) {
                pair_fd_idx = nfds;
                polled_pair_fd = s_pair_dev.fd;
                pfds[nfds++] = (struct pollfd){.fd = s_pair_dev.fd, .events = s_pair_dev.events};
            }
            int plfd = lookup_fd(&s_pair_dev.lookup);
            if (plfd >= 0) {
                pair_lk_idx = nfds;
                polled_pair_lfd = plfd;
                pfds[nfds++] = (struct pollfd){.fd = plfd, .events = POLLIN};
            }
        }
        int polled_ndevs = s_ndevs;
        for (int i = 0; i < polled_ndevs; i++) {
            cdev_t *d = &s_devs[i];
            polled_cgen[i] = d->conn_gen;
            polled_lgen[i] = d->lookup_gen;
            if (d->fd >= 0 && d->events) {
                dev_fd_idx[i] = nfds;
                polled_fd[i] = d->fd;
                pfds[nfds++] = (struct pollfd){.fd = d->fd, .events = d->events};
            }
            int lfd = lookup_fd(&d->lookup);
            if (lfd >= 0) {
                dev_lk_idx[i] = nfds;
                polled_lfd[i] = lfd;
                pfds[nfds++] = (struct pollfd){.fd = lfd, .events = POLLIN};
            }
        }

        int r = poll(pfds, (nfds_t)nfds, 100);
        if (r < 0 && errno != EINTR) break;

        if (r > 0 && (pfds[0].revents & POLLIN)) {
            ssize_t n;
            while (plg_running && (n = recv(s_hub_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle_datagram(s_hub_fd, buf);
            }
        }

        if (inv_idx >= 0 && s_inv.fd >= 0 && inv_step(&s_inv, r > 0 ? pfds[inv_idx].revents : 0, inv_device)) {
            inv_done();
        }
        if (s_media < 0 && plg_mono_ms() >= s_media_next) {
            s_media = hub_capability("device_state_media");
            if (s_media < 0) s_media_next = plg_mono_ms() + 10000;
            else printf("[*] " ID ": %s\n", s_media ? "the Hub takes title, artist, album and time: reported"
                                                     : "the Hub has no media fields: not reported");
            if (s_media == 1) s_dirty = 1;
        }

        if (s_pair_active) {
            short prev = (r > 0 && pair_fd_idx >= 0 && s_pair_dev.fd == polled_pair_fd &&
                          s_pair_dev.conn_gen == polled_pair_cgen) ? pfds[pair_fd_idx].revents : 0;
            short plrev = (r > 0 && pair_lk_idx >= 0 && lookup_fd(&s_pair_dev.lookup) == polled_pair_lfd &&
                           s_pair_dev.lookup_gen == polled_pair_lgen) ? pfds[pair_lk_idx].revents : 0;
            dev_step(&s_pair_dev, prev, plrev);
        }
        for (int i = 0; i < s_ndevs; i++) {
            short rev = (i < polled_ndevs && r > 0 && dev_fd_idx[i] >= 0 &&
                         s_devs[i].fd == polled_fd[i] && s_devs[i].conn_gen == polled_cgen[i])
                            ? pfds[dev_fd_idx[i]].revents : 0;
            short lrev = (i < polled_ndevs && r > 0 && dev_lk_idx[i] >= 0 &&
                          lookup_fd(&s_devs[i].lookup) == polled_lfd[i] && s_devs[i].lookup_gen == polled_lgen[i])
                             ? pfds[dev_lk_idx[i]].revents : 0;
            dev_step(&s_devs[i], rev, lrev);
        }

        if (plg_running) flush_states(s_hub_fd);
    }

    pair_cancel();
    for (int i = 0; i < s_ndevs; i++) dev_free_resources(&s_devs[i]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(s_hub_fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
