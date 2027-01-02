/* Zigbee2MQTT plugin for Harmony-NG.
 *
 * Reuses the Hub's own MQTT connection instead of opening a separate broker socket:
 *   - Publishes Zigbee2MQTT JSON commands to HARMONY_HUB_SOCKET using action="mqtt_publish"
 *     (Harmony-NG 4.9.0+, docs/PLUGINS.md).
 *   - Reads the Hub's MQTT status (mqtt.v2, mqtt.connected, mqtt.baseTopic) from
 *     GET http://127.0.0.1:<HUB_API_PORT>/api/status without blocking poll().
 *   - Reads device configs from GET /api/inventory on startup and config_changed.
 *
 * State reporting adapts automatically:
 *   - With plugin_mqtt_subscribe (Harmony-NG PR #1502+): subscribes to <base_topic>/<friendly_name>
 *     and <base_topic>/bridge/state (up to 48 subscriptions) and reports confirmed live state.
 *   - Without plugin_mqtt_subscribe (Harmony-NG 4.9.0 publish-only IPC): marks devices
 *     "assumed": true and "power": "unknown", exposing last-sent level, color_temp, and hue (0..1)
 *     while the Hub's MQTT client is connected. */
#include "plugin.h"
#include "events.h"
#include "hub_devices.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>

#define ID "zigbee2mqtt"
#define MAX_DEVICES 32
#define MAX_SUBS 48 /* matches Harmony-NG plugin_mqtt_subscribe limit */
#define DEFAULT_BASE_TOPIC "zigbee2mqtt"
#define TOPIC_MAX 255    /* CMD_MQTT_TOPIC_MAX in Harmony-NG */
#define PAYLOAD_MAX 2048 /* cmd_mqtt_payload_ok() limit */
#define IPC_DGRAM_MAX 8192
#define BASE_MAX 128
#define Z2M_NAME_MAX 192
#define DEFAULT_BRI_STEP 10
#define MAX_TRANSITION 3600
#define MIN_KELVIN 2000
#define MAX_KELVIN 6500
#define MIN_MIRED 153
#define MAX_MIRED 500
#define STATUS_BODY_MAX 8192

#ifndef STATUS_POLL_MS
#define STATUS_POLL_MS 10000
#endif
#ifndef STATUS_TIMEOUT_MS
#define STATUS_TIMEOUT_MS 3000
#endif
#ifndef STATUS_SYNC_MS
#define STATUS_SYNC_MS 600
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef PAIR_TIMEOUT_MS
#define PAIR_TIMEOUT_MS 4500
#endif

typedef struct {
    char base_topic[BASE_MAX];
    char friendly_name[Z2M_NAME_MAX];
    int brightness_step; /* 1..100 */
    int transition;      /* 0..3600 seconds */
    int qos;             /* 0 or 1 */
    int retain;          /* 0 or 1 */
} z2m_cfg_t;

typedef struct {
    int used, report;
    char id[64];
    z2m_cfg_t cfg;
    int confirmed; /* 1 after receiving an mqtt_message for this device */
    int has_power;
    int power_on;
    int has_bri;
    int bri; /* 0..254 */
    int has_ct;
    int ct_kelvin; /* 2000..6500 */
    int has_hue;
    int hue; /* 0..360 */
    int color_mode; /* 0 none, 1 ct, 2 hue */
} z2m_dev_t;

typedef struct {
    char base_topic[BASE_MAX];
    int online; /* -1 unknown, 0 offline, 1 online */
} bridge_state_t;

typedef struct {
    int known;       /* 1 after at least one valid /api/status response */
    int has_mqtt;    /* 1 if "mqtt" object was present */
    int v2;          /* mqtt.v2 */
    int connected;   /* mqtt.connected */
    int has_sub_ipc; /* capabilities contains "plugin_mqtt_subscribe" */
    char base_topic[BASE_MAX];
    uint64_t updated_at;
    uint64_t next_poll;
    int fd;
    int sent;
    uint64_t deadline;
    char buf[STATUS_BODY_MAX + 512];
    size_t len;
    uint32_t gen;
} hub_status_t;

typedef struct {
    int active;
    uint64_t deadline;
    uint32_t start_gen;
} pair_state_t;

static int s_hub_fd = -1;
static inv_t s_inv = { .fd = -1 };
static int s_inv_again = 0;
static z2m_dev_t s_devs[MAX_DEVICES];
static int s_ndevs = 0;
static int s_seen_mask[MAX_DEVICES];
static int s_listed = 0;
static int s_dirty = 0;
static uint64_t s_last_report = 0;
static uint64_t s_due = 0;
static uint64_t s_state_session = 0;
static uint64_t s_state_seq = 0;
static hub_status_t s_status = { .fd = -1 };
static pair_state_t s_pair;
static char s_active_subs[MAX_SUBS][TOPIC_MAX + 1];
static int s_nsub = 0;
static int s_sub_dirty = 0;
static uint64_t s_sub_retry_at = 0;
static bridge_state_t s_bridges[MAX_DEVICES];
static int s_nbridges = 0;
static char s_rx_payload[IPC_DGRAM_MAX];

static void sync_subscriptions(void);
static void send_unsub_all(void);

static void schedule_due(uint64_t at) {
    if (s_due == 0 || at < s_due) s_due = at;
}

static long clamp_long(long v, long lo, long hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static long round_clamp_long(double v, long lo, long hi) {
    if (!(v == v)) return 0;
    if (v <= (double)lo) return lo;
    if (v >= (double)hi) return hi;
    return (long)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

static int sanitize_log(const char *in, char *out, size_t out_sz) {
    if (!out_sz) return 0;
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        out[j++] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    out[j] = '\0';
    return (int)j;
}

static int kelvin_to_mireds(int k) {
    k = (int)clamp_long(k, MIN_KELVIN, MAX_KELVIN);
    int m = (1000000 + k / 2) / k;
    return (int)clamp_long(m, MIN_MIRED, MAX_MIRED);
}

static int mireds_to_kelvin(double mireds) {
    long m = round_clamp_long(mireds, MIN_MIRED, MAX_MIRED);
    long k = (1000000 + m / 2) / m;
    return (int)clamp_long(k, MIN_KELVIN, MAX_KELVIN);
}

static int pct_to_bri(int pct) {
    pct = (int)clamp_long(pct, 0, 100);
    if (pct == 0) return 0;
    int bri = (pct * 254 + 50) / 100;
    return (int)clamp_long(bri, 1, 254);
}

static int step_pct_to_bri(long pct_delta) {
    long mag = pct_delta < 0 ? -pct_delta : pct_delta;
    if (mag > 100) mag = 100;
    int delta = (int)((mag * 254 + 50) / 100);
    if (pct_delta != 0 && delta == 0) delta = 1;
    if (delta > 254) delta = 254;
    return pct_delta < 0 ? -delta : delta;
}

/* ---- Strict depth-aware JSON helpers ---- */

static const char *json_skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static int json_utf8_encode(unsigned int cp, char *out, size_t avail) {
    if (cp < 0x80) {
        if (avail < 1) return 0;
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (avail < 2) return 0;
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF) {
        if (avail < 3) return 0;
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        if (avail < 4) return 0;
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static int json_hex4(const char *p, unsigned int *out) {
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        int n = plg_hex_nibble(p[i]);
        if (n < 0) return -1;
        v = (v << 4) | (unsigned int)n;
    }
    *out = v;
    return 0;
}

/* Decodes a JSON string starting at '"'. Returns 0 on success, -1 on syntax error,
 * unclosed quote, truncation, unescaped control char, lone surrogate, or \u0000. */
static int json_read_str(const char *p, char *out, size_t out_sz) {
    if (!p || *p != '"' || !out || out_sz == 0) return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c < 0x20) return -1;
        if (c == '\\') {
            if (!*p) return -1;
            char e = *p++;
            unsigned char rep = 0;
            if (e == '"' || e == '\\' || e == '/') rep = (unsigned char)e;
            else if (e == 'b') rep = '\b';
            else if (e == 'f') rep = '\f';
            else if (e == 'n') rep = '\n';
            else if (e == 'r') rep = '\r';
            else if (e == 't') rep = '\t';
            else if (e == 'u') {
                unsigned int cp = 0;
                if (json_hex4(p, &cp) != 0) return -1;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (p[0] != '\\' || p[1] != 'u') return -1;
                    unsigned int lo = 0;
                    if (json_hex4(p + 2, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF) return -1;
                    p += 6;
                    cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return -1;
                }
                if (cp == 0) return -1;
                int w = json_utf8_encode(cp, out + i, out_sz - 1 - i);
                if (w == 0) return -1;
                i += (size_t)w;
                continue;
            } else {
                return -1;
            }
            if (i + 1 >= out_sz) return -1;
            out[i++] = (char)rep;
        } else {
            if (i + 1 >= out_sz) return -1;
            out[i++] = (char)c;
        }
    }
    if (*p != '"') return -1;
    out[i] = '\0';
    return 0;
}

static const char *json_skip_str(const char *p) {
    if (!p || *p != '"') return NULL;
    p++;
    while (*p) {
        if (*p == '\\') {
            if (!p[1]) return NULL;
            p += 2;
        } else if (*p == '"') {
            return p + 1;
        } else if ((unsigned char)*p < 0x20) {
            return NULL;
        } else {
            p++;
        }
    }
    return NULL;
}

/* Locates the value pointer for a key at top level of a JSON object (with or without outer {}). */
static const char *json_field(const char *json, const char *key) {
    if (!json || !key || !key[0]) return NULL;
    const char *p = json_skip_ws(json);
    int braced = (*p == '{');
    if (braced) p++;
    int depth = 0;
    char stack[32];
    int expect_key = 1;
    while (*p) {
        p = json_skip_ws(p);
        if (!*p) break;
        if (depth == 0) {
            if (braced && *p == '}') return NULL;
            if (*p == ',') {
                expect_key = 1;
                p++;
                continue;
            }
            if (expect_key && *p == '"') {
                char kbuf[96];
                if (json_read_str(p, kbuf, sizeof(kbuf)) == 0) {
                    const char *after = json_skip_str(p);
                    if (!after) return NULL;
                    const char *c = json_skip_ws(after);
                    if (*c == ':') {
                        const char *val = json_skip_ws(c + 1);
                        if (strcmp(kbuf, key) == 0) return val;
                        p = val;
                        expect_key = 0;
                        continue;
                    }
                }
                const char *after = json_skip_str(p);
                if (!after) return NULL;
                p = after;
                expect_key = 0;
                continue;
            }
        }
        if (*p == '"') {
            p = json_skip_str(p);
            if (!p) return NULL;
        } else if (*p == '{' || *p == '[') {
            if (depth >= (int)sizeof(stack)) return NULL;
            stack[depth++] = *p++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0) return NULL;
            char open = stack[--depth];
            if ((open == '{' && *p != '}') || (open == '[' && *p != ']')) return NULL;
            p++;
        } else {
            p++;
        }
    }
    return NULL;
}

static int json_is_null(const char *v) {
    if (!v) return 1;
    return strncmp(v, "null", 4) == 0 &&
           (v[4] == '\0' || v[4] == ',' || v[4] == '}' || v[4] == ']' || isspace((unsigned char)v[4]));
}

static int json_val_delim(char c) {
    return c == '\0' || c == ',' || c == '}' || c == ']' || isspace((unsigned char)c);
}

/* Returns: 1 found & valid, 0 absent or null, -1 malformed/truncated/NUL. */
static int json_field_str(const char *obj, const char *key, char *out, size_t out_sz) {
    if (out && out_sz) out[0] = '\0';
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return 0;
    if (*v != '"') return -1;
    return json_read_str(v, out, out_sz) == 0 ? 1 : -1;
}

/* Reads a finite JSON number (integer or float) without hex/trailing junk.
 * Returns 0 on success, -1 otherwise. */
static int json_read_double(const char *v, double *out) {
    if (!v || !out) return -1;
    int quoted = (*v == '"');
    if (quoted) v++;
    char tmp[64];
    size_t n = 0;
    while (*v && (quoted ? *v != '"' : !json_val_delim(*v))) {
        if (n + 1 >= sizeof(tmp)) return -1;
        tmp[n++] = *v++;
    }
    if (quoted && *v != '"') return -1;
    if (n == 0) return -1;
    tmp[n] = '\0';
    const char *s = tmp;
    if (*s == '-') s++;
    if (!isdigit((unsigned char)*s)) return -1;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return -1;
    errno = 0;
    char *ep = NULL;
    double d = strtod(tmp, &ep);
    if (ep != tmp + n || errno == ERANGE || !(d == d) || d > 1e18 || d < -1e18) return -1;
    *out = d;
    return 0;
}

/* Reads a strict integer value (or integral quoted integer). Returns: 1 ok, 0 absent/null, -1 invalid. */
static int json_field_long(const char *obj, const char *key, long *out) {
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return 0;
    int quoted = (*v == '"');
    if (quoted) v++;
    char tmp[32];
    size_t n = 0;
    while (*v && (quoted ? *v != '"' : !json_val_delim(*v))) {
        if (n + 1 >= sizeof(tmp)) return -1;
        tmp[n++] = *v++;
    }
    if (quoted && *v != '"') return -1;
    if (n == 0) return -1;
    tmp[n] = '\0';
    const char *s = tmp;
    if (*s == '-') s++;
    if (!isdigit((unsigned char)*s)) return -1;
    for (const char *q = s; *q; q++) {
        if (!isdigit((unsigned char)*q)) return -1;
    }
    errno = 0;
    char *ep = NULL;
    long val = strtol(tmp, &ep, 10);
    if (ep != tmp + n || errno == ERANGE) return -1;
    *out = val;
    return 1;
}

/* Returns: 1 valid, 0 absent/null, -1 invalid. */
static int json_field_double(const char *obj, const char *key, double *out) {
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return 0;
    return json_read_double(v, out) == 0 ? 1 : -1;
}

/* Accepts bare true/false/1/0 and quoted "true"/"false"/"1"/"0" with strict delimiters.
 * Returns: 1 valid, 0 absent/null, -1 invalid. */
static int json_field_bool(const char *obj, const char *key, int *out) {
    const char *v = json_field(obj, key);
    if (!v || json_is_null(v)) return 0;
    if (*v == '"') {
        char s[16];
        if (json_read_str(v, s, sizeof(s)) != 0) return -1;
        if (strcmp(s, "true") == 0 || strcmp(s, "1") == 0) {
            *out = 1;
            return 1;
        }
        if (strcmp(s, "false") == 0 || strcmp(s, "0") == 0) {
            *out = 0;
            return 1;
        }
        return -1;
    }
    if (strncmp(v, "true", 4) == 0 && json_val_delim(v[4])) {
        *out = 1;
        return 1;
    }
    if (strncmp(v, "false", 5) == 0 && json_val_delim(v[5])) {
        *out = 0;
        return 1;
    }
    if (v[0] == '1' && json_val_delim(v[1])) {
        *out = 1;
        return 1;
    }
    if (v[0] == '0' && json_val_delim(v[1])) {
        *out = 0;
        return 1;
    }
    return -1;
}

static int json_array_has_str(const char *arr, const char *target) {
    if (!arr || *arr != '[' || !target) return 0;
    const char *p = arr + 1;
    while (*p) {
        p = json_skip_ws(p);
        if (*p == ']') return 0;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '"') {
            char val[96];
            if (json_read_str(p, val, sizeof(val)) == 0 && strcmp(val, target) == 0) return 1;
            p = json_skip_str(p);
            if (!p) return 0;
        } else {
            return 0;
        }
    }
    return 0;
}

/* ---- Topic & config validation ---- */

static int topic_segment_chars_ok(const char *s) {
    if (!s || !s[0]) return 0;
    int prev_slash = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == '+' || *p == '#') return 0;
        if (*p == '/') {
            if (prev_slash) return 0;
            prev_slash = 1;
        } else {
            prev_slash = 0;
        }
    }
    return 1;
}

/* Strips leading/trailing '/' from base_topic, then validates MQTT rules. */
static int clean_base_topic(const char *in, char *out, size_t out_sz) {
    if (!in || !in[0]) in = DEFAULT_BASE_TOPIC;
    while (*in == '/') in++;
    size_t len = strlen(in);
    while (len > 0 && in[len - 1] == '/') len--;
    if (len == 0 || len >= out_sz) return -1;
    memmove(out, in, len);
    out[len] = '\0';
    return topic_segment_chars_ok(out) ? 0 : -1;
}

static int valid_friendly_name(const char *s) {
    if (!s || !s[0]) return 0;
    size_t len = strlen(s);
    if (s[0] == '/' || s[len - 1] == '/') return 0;
    return topic_segment_chars_ok(s);
}

static int build_set_topic(const z2m_cfg_t *cfg, char *out, size_t out_sz) {
    if (!cfg->base_topic[0] || !valid_friendly_name(cfg->friendly_name)) return -1;
    int n = snprintf(out, out_sz, "%s/%s/set", cfg->base_topic, cfg->friendly_name);
    if (n <= 0 || n > TOPIC_MAX || (size_t)n >= out_sz) return -1;
    return 0;
}

static int collides_with_hub_base(const char *topic) {
    if (!s_status.base_topic[0]) return 0;
    size_t blen = strlen(s_status.base_topic);
    if (strcmp(topic, s_status.base_topic) == 0) return 1;
    if (strncmp(topic, s_status.base_topic, blen) == 0 && topic[blen] == '/') return 1;
    return 0;
}

static int read_cfg(const char *obj, const z2m_cfg_t *fallback, z2m_cfg_t *out, char *err, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    if (fallback) {
        *out = *fallback;
    } else {
        snprintf(out->base_topic, sizeof(out->base_topic), "%s", DEFAULT_BASE_TOPIC);
        out->brightness_step = DEFAULT_BRI_STEP;
    }

    char raw_base[BASE_MAX];
    int rc = json_field_str(obj, "base_topic", raw_base, sizeof(raw_base));
    if (rc < 0) {
        if (err) snprintf(err, err_sz, "Invalid base_topic");
        return -1;
    }
    if (rc == 1) {
        if (clean_base_topic(raw_base, out->base_topic, sizeof(out->base_topic)) != 0) {
            if (err) snprintf(err, err_sz, "Invalid base_topic (wildcards, control chars, or //)");
            return -1;
        }
    } else if (clean_base_topic(out->base_topic, out->base_topic, sizeof(out->base_topic)) != 0) {
        if (err) snprintf(err, err_sz, "Invalid base_topic");
        return -1;
    }

    char raw_name[Z2M_NAME_MAX];
    rc = json_field_str(obj, "friendly_name", raw_name, sizeof(raw_name));
    if (rc < 0) {
        if (err) snprintf(err, err_sz, "Invalid or too long friendly_name");
        return -1;
    }
    if (rc == 1) {
        snprintf(out->friendly_name, sizeof(out->friendly_name), "%s", raw_name);
    }
    if (!valid_friendly_name(out->friendly_name)) {
        if (err) snprintf(err, err_sz, "Missing or invalid friendly_name");
        return -1;
    }

    long v = 0;
    rc = json_field_long(obj, "brightness_step", &v);
    if (rc == 1) out->brightness_step = (int)clamp_long(v, 1, 100);
    if (out->brightness_step < 1 || out->brightness_step > 100) out->brightness_step = DEFAULT_BRI_STEP;

    rc = json_field_long(obj, "transition", &v);
    if (rc == 1) out->transition = (int)clamp_long(v, 0, MAX_TRANSITION);
    if (out->transition < 0 || out->transition > MAX_TRANSITION) out->transition = 0;

    rc = json_field_long(obj, "qos", &v);
    if (rc == 1) out->qos = (v == 1) ? 1 : 0;
    if (out->qos != 1) out->qos = 0;

    int b = 0;
    rc = json_field_bool(obj, "retain", &b);
    if (rc == 1) out->retain = b;

    char topic[TOPIC_MAX + 1];
    if (build_set_topic(out, topic, sizeof(topic)) != 0) {
        if (err) snprintf(err, err_sz, "MQTT topic exceeds %d bytes", TOPIC_MAX);
        return -1;
    }
    return 0;
}

/* ---- Hub /api/status (MQTT connection check) ---- */

static void reset_sub_state(void) {
    send_unsub_all();
    s_sub_dirty = 0;
    s_sub_retry_at = 0;
    for (int i = 0; i < s_ndevs; i++) {
        s_devs[i].confirmed = 0;
        s_devs[i].has_power = 0;
    }
    s_nbridges = 0;
}

static void parse_status_response(const char *raw, size_t len) {
    (void)len;
    if (strncmp(raw, "HTTP/", 5) != 0) return;
    const char *eol = strstr(raw, "\r\n");
    if (!eol) return;
    const char *sp = memchr(raw, ' ', (size_t)(eol - raw));
    if (!sp || atoi(sp + 1) != 200) return;
    const char *body = strstr(raw, "\r\n\r\n");
    if (!body) return;
    body += 4;
    const char *caps = json_field(body, "capabilities");
    int prev_sub = s_status.has_sub_ipc;
    int new_sub = (caps && *caps == '[' && json_array_has_str(caps, "plugin_mqtt_subscribe")) ? 1 : 0;
    s_status.has_sub_ipc = new_sub;

    const char *mqtt = json_field(body, "mqtt");
    s_status.known = 1;
    s_status.gen++;
    s_status.updated_at = plg_mono_ms();
    if (!mqtt || *mqtt != '{') {
        s_status.has_mqtt = 0;
        s_status.v2 = 0;
        s_status.connected = 0;
        s_status.base_topic[0] = '\0';
        if (prev_sub != new_sub) s_dirty = 1;
        if (prev_sub || s_nsub > 0 || s_nbridges > 0) reset_sub_state();
        return;
    }
    int v2 = 0, conn = 0;
    int prev_conn = s_status.connected;
    int prev_ok = s_status.has_mqtt && s_status.v2 && s_status.connected;
    char prev_base[BASE_MAX];
    snprintf(prev_base, sizeof(prev_base), "%s", s_status.base_topic);
    s_status.has_mqtt = 1;
    s_status.v2 = (json_field_bool(mqtt, "v2", &v2) == 1) ? v2 : 0;
    s_status.connected = (json_field_bool(mqtt, "connected", &conn) == 1) ? conn : 0;
    char bt[BASE_MAX];
    if (json_field_str(mqtt, "baseTopic", bt, sizeof(bt)) == 1 &&
        clean_base_topic(bt, s_status.base_topic, sizeof(s_status.base_topic)) == 0) {
        /* stored */
    } else {
        s_status.base_topic[0] = '\0';
    }
    int now_ok = s_status.has_mqtt && s_status.v2 && s_status.connected;
    if (now_ok != prev_ok || prev_sub != new_sub) s_dirty = 1;
    if (new_sub && (prev_sub != new_sub || strcmp(prev_base, s_status.base_topic) != 0 ||
                    (!prev_conn && s_status.connected) || s_sub_dirty)) {
        sync_subscriptions();
    } else if (!new_sub && prev_sub) {
        reset_sub_state();
    }
}

static void status_close(void) {
    if (s_status.fd >= 0) {
        close(s_status.fd);
        s_status.fd = -1;
    }
    s_status.sent = 0;
    s_status.len = 0;
}

static void status_start(void) {
    if (s_status.fd >= 0) return;
    uint64_t now = plg_mono_ms();
    s_status.next_poll = now + STATUS_POLL_MS;
    s_status.deadline = now + STATUS_TIMEOUT_MS;
    s_status.sent = 0;
    s_status.len = 0;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(HUB_API_PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(fd);
        s_status.next_poll = now + 3000;
        return;
    }
    s_status.fd = fd;
}

static void status_step(short revents) {
    static const char req[] = "GET /api/status HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (s_status.fd < 0) return;
    uint64_t now = plg_mono_ms();
    int over = (now >= s_status.deadline);
    if (!over && !revents) return;
    if (!over && !s_status.sent) {
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(s_status.fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0 &&
            send(s_status.fd, req, sizeof(req) - 1, MSG_NOSIGNAL) == (ssize_t)(sizeof(req) - 1)) {
            s_status.sent = 1;
            return;
        }
        over = 1;
    }
    if (!over) {
        int eof = 0;
        while (s_status.len + 1 < sizeof(s_status.buf)) {
            ssize_t r = recv(s_status.fd, s_status.buf + s_status.len,
                             sizeof(s_status.buf) - 1 - s_status.len, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (r == 0) { eof = 1; break; }
            if (r < 0) break;
            s_status.len += (size_t)r;
        }
        s_status.buf[s_status.len] = '\0';
        if (eof && s_status.len > 0 && s_status.len + 1 < sizeof(s_status.buf))
            parse_status_response(s_status.buf, s_status.len);
    }
    status_close();
    if (!s_status.known) s_status.next_poll = now + 3000;
}

/* Short loopback-only sync probe used only when a command arrives before any /api/status
 * response has ever been seen, so startup races don't fail unnecessarily. */
static void status_probe_sync(int timeout_ms) {
    static const char req[] = "GET /api/status HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    int fd = plg_tcp_connect("127.0.0.1", HUB_API_PORT, timeout_ms);
    if (fd < 0) return;
    if (plg_send_all(fd, req, sizeof(req) - 1) == 0) {
        char buf[STATUS_BODY_MAX + 512];
        size_t got = 0;
        uint64_t end = plg_mono_ms() + (uint64_t)timeout_ms;
        while (got + 1 < sizeof(buf) && plg_mono_ms() < end) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int left = (int)(end - plg_mono_ms());
            if (left < 1) left = 1;
            int pr = poll(&pfd, 1, left);
            if (pr <= 0) break;
            ssize_t r = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            got += (size_t)r;
        }
        buf[got] = '\0';
        if (got > 0) parse_status_response(buf, got);
    }
    close(fd);
}

static void pair_finish(void) {
    if (!s_pair.active) return;
    s_pair.active = 0;
    if (s_status.gen == s_pair.start_gen) {
        plg_status(ID, 0, "start_pair", "error", "Could not read Hub MQTT status", "");
    } else if (s_status.known && s_status.has_mqtt && s_status.v2 && s_status.connected) {
        plg_status(ID, 1, "start_pair", "done", "Hub MQTT is connected and ready", "");
    } else if (s_status.known && (!s_status.has_mqtt || !s_status.v2)) {
        plg_status(ID, 0, "start_pair", "error",
                   "Hub firmware does not expose MQTT publish IPC (requires Harmony-NG 4.9.0+)", "");
    } else if (s_status.known && !s_status.connected) {
        plg_status(ID, 0, "start_pair", "error",
                   "Hub MQTT is disabled or disconnected; configure it in Hub Settings", "");
    } else {
        plg_status(ID, 0, "start_pair", "error", "Could not read Hub MQTT status", "");
    }
}

/* ---- Device tracking & Hub state reporting ---- */

static z2m_dev_t *find_dev(const char *id) {
    if (!id || !id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].used && strcmp(s_devs[i].id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

static z2m_dev_t *alloc_dev(const char *id) {
    z2m_dev_t *d = find_dev(id);
    if (d) return d;
    for (int i = 0; i < s_ndevs; i++) {
        if (!s_devs[i].used) {
            d = &s_devs[i];
            memset(d, 0, sizeof(*d));
            d->used = 1;
            snprintf(d->id, sizeof(d->id), "%s", id);
            return d;
        }
    }
    if (s_ndevs < MAX_DEVICES) {
        d = &s_devs[s_ndevs++];
        memset(d, 0, sizeof(*d));
        d->used = 1;
        snprintf(d->id, sizeof(d->id), "%s", id);
        return d;
    }
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].used && !s_devs[i].report) {
            d = &s_devs[i];
            memset(d, 0, sizeof(*d));
            d->used = 1;
            snprintf(d->id, sizeof(d->id), "%s", id);
            return d;
        }
    }
    return NULL;
}

static void on_inv_device(const char *dev, const char *cfg) {
    char pid[64] = "";
    char dtype[64] = "";
    char id[64] = "";
    char state_src[32] = "";
    json_field_str(dev, "plugin", pid, sizeof(pid));
    json_field_str(dev, "type", dtype, sizeof(dtype));
    int mine = (strcasecmp(pid, ID) == 0) ||
               (strncasecmp(dtype, "plugin:" ID, 7 + sizeof(ID) - 1) == 0 &&
                dtype[7 + sizeof(ID) - 1] == '\0');
    if (!mine) return;
    if (json_field_str(dev, "id", id, sizeof(id)) != 1 || !id[0]) return;
    json_field_str(dev, "stateSource", state_src, sizeof(state_src));

    z2m_cfg_t parsed;
    char err[96];
    if (read_cfg(cfg, NULL, &parsed, err, sizeof(err)) != 0) return;

    z2m_dev_t *d = alloc_dev(id);
    if (!d) return;
    int idx = (int)(d - s_devs);
    s_seen_mask[idx] = 1;
    if (strcmp(d->cfg.base_topic, parsed.base_topic) != 0 ||
        strcmp(d->cfg.friendly_name, parsed.friendly_name) != 0) {
        d->confirmed = d->has_power = d->power_on = 0;
        d->has_bri = d->has_ct = d->has_hue = 0;
        d->color_mode = 0;
    }
    d->cfg = parsed;
    int want_report = (state_src[0] == '\0' || strcmp(state_src, "plugin") == 0);
    if (d->report != want_report) s_dirty = 1;
    d->report = want_report;
}

static void inv_begin(void) {
    if (s_inv.fd >= 0) {
        s_inv_again = 1;
        return;
    }
    memset(s_seen_mask, 0, sizeof(s_seen_mask));
    inv_start(&s_inv);
}

static void prune_bridges(void) {
    for (int i = 0; i < s_nbridges; ) {
        int used = 0;
        for (int j = 0; j < s_ndevs; j++) {
            if (s_devs[j].used && s_devs[j].report &&
                strcmp(s_devs[j].cfg.base_topic, s_bridges[i].base_topic) == 0) {
                used = 1;
                break;
            }
        }
        if (!used) {
            if (i != --s_nbridges) s_bridges[i] = s_bridges[s_nbridges];
        } else {
            i++;
        }
    }
}

static void inv_finish(void) {
    s_listed = 1;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].used && s_devs[i].report && !s_seen_mask[i]) {
            s_devs[i].report = 0;
            s_devs[i].used = 0;
            s_dirty = 1;
        }
    }
    prune_bridges();
    if (s_status.has_sub_ipc) sync_subscriptions();
    s_dirty = 1;
}

static int bridge_state_for(const char *base_topic) {
    for (int i = 0; i < s_nbridges; i++) {
        if (strcmp(s_bridges[i].base_topic, base_topic) == 0) return s_bridges[i].online;
    }
    return -1;
}

static void bridge_set_state(const char *base_topic, int online) {
    for (int i = 0; i < s_nbridges; i++) {
        if (strcmp(s_bridges[i].base_topic, base_topic) == 0) {
            if (s_bridges[i].online != online) {
                s_bridges[i].online = online;
                s_dirty = 1;
            }
            return;
        }
    }
    if (s_nbridges < MAX_DEVICES) {
        snprintf(s_bridges[s_nbridges].base_topic, sizeof(s_bridges[0].base_topic), "%s", base_topic);
        s_bridges[s_nbridges].online = online;
        s_nbridges++;
        s_dirty = 1;
    }
}

static int send_sub_ipc(const char *action, const char *topic) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (!hub_sock || !hub_sock[0]) return -1;
    char dgram[TOPIC_MAX * 6 + 160];
    if (topic) {
        char top_esc[TOPIC_MAX * 6 + 1];
        plg_json_escape(topic, top_esc, sizeof(top_esc));
        int n = snprintf(dgram, sizeof(dgram),
                         "{\"action\":\"%s\",\"reporter\":\"" ID "\",\"topic\":\"%s\"}",
                         action, top_esc);
        if (n <= 0 || (size_t)n >= sizeof(dgram)) return -1;
    } else {
        snprintf(dgram, sizeof(dgram), "{\"action\":\"%s\",\"reporter\":\"" ID "\"}", action);
    }
    return plg_hub_sendto(s_hub_fd, dgram);
}

static void send_unsub_all(void) {
    if (s_nsub > 0) {
        (void)send_sub_ipc("mqtt_unsubscribe_all", NULL);
        s_nsub = 0;
    }
}

static void add_desired_topic(char desired[][TOPIC_MAX + 1], int *nd, const char *topic) {
    if (!topic || !topic[0] || strlen(topic) > TOPIC_MAX) return;
    if (collides_with_hub_base(topic)) return;
    for (int i = 0; i < *nd; i++) {
        if (strcmp(desired[i], topic) == 0) return;
    }
    if (*nd >= MAX_SUBS) return;
    snprintf(desired[(*nd)++], TOPIC_MAX + 1, "%s", topic);
}

static void sync_subscriptions(void) {
    if (!s_status.has_sub_ipc) return;
    static char desired[MAX_SUBS][TOPIC_MAX + 1];
    int nd = 0;

    /* Device state topics first so every device gets state before bridge/state if near cap */
    for (int i = 0; i < s_ndevs; i++) {
        z2m_dev_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        char t[TOPIC_MAX + 1];
        int n = snprintf(t, sizeof(t), "%s/%s", d->cfg.base_topic, d->cfg.friendly_name);
        if (n > 0 && n <= TOPIC_MAX) add_desired_topic(desired, &nd, t);
    }
    for (int i = 0; i < s_ndevs; i++) {
        z2m_dev_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        char t[TOPIC_MAX + 1];
        int n = snprintf(t, sizeof(t), "%s/bridge/state", d->cfg.base_topic);
        if (n > 0 && n <= TOPIC_MAX) add_desired_topic(desired, &nd, t);
    }

    int failed = 0;
    for (int i = 0; i < s_nsub; ) {
        int keep = 0;
        for (int j = 0; j < nd; j++) {
            if (strcmp(s_active_subs[i], desired[j]) == 0) { keep = 1; break; }
        }
        if (!keep) {
            if (send_sub_ipc("mqtt_unsubscribe", s_active_subs[i]) == 0) {
                if (i != --s_nsub) memcpy(s_active_subs[i], s_active_subs[s_nsub], sizeof(s_active_subs[0]));
            } else {
                failed = 1;
                i++;
            }
        } else {
            i++;
        }
    }

    for (int j = 0; j < nd && s_nsub < MAX_SUBS; j++) {
        int have = 0;
        for (int i = 0; i < s_nsub; i++) {
            if (strcmp(s_active_subs[i], desired[j]) == 0) { have = 1; break; }
        }
        if (!have) {
            if (send_sub_ipc("mqtt_subscribe", desired[j]) == 0) {
                memcpy(s_active_subs[s_nsub++], desired[j], sizeof(s_active_subs[0]));
            } else {
                failed = 1;
            }
        }
    }
    s_sub_dirty = failed;
    s_sub_retry_at = failed ? plg_mono_ms() + 5000 : 0;
    prune_bridges();
}

static void handle_bridge_payload(const char *base_topic, const char *payload) {
    const char *p = json_skip_ws(payload);
    if (*p == '{') {
        char st[32];
        if (json_field_str(p, "state", st, sizeof(st)) == 1) {
            if (strcasecmp(st, "online") == 0) bridge_set_state(base_topic, 1);
            else if (strcasecmp(st, "offline") == 0) bridge_set_state(base_topic, 0);
        }
        return;
    }
    size_t len = strlen(p);
    while (len > 0 && isspace((unsigned char)p[len - 1])) len--;
    if (len == 6 && strncasecmp(p, "online", 6) == 0) bridge_set_state(base_topic, 1);
    else if (len == 7 && strncasecmp(p, "offline", 7) == 0) bridge_set_state(base_topic, 0);
}

static void handle_device_mqtt_state(z2m_dev_t *d, const char *payload) {
    const char *p = json_skip_ws(payload);
    if (*p != '{') return;

    int changed = !d->confirmed;
    char st[32];
    if (json_field_str(p, "state", st, sizeof(st)) == 1) {
        int on = -1;
        if (strcasecmp(st, "ON") == 0 || strcasecmp(st, "OPEN") == 0) on = 1;
        else if (strcasecmp(st, "OFF") == 0 || strcasecmp(st, "CLOSE") == 0 || strcasecmp(st, "CLOSED") == 0) on = 0;
        if (on >= 0 && (!d->has_power || d->power_on != on)) {
            d->has_power = 1;
            d->power_on = on;
            changed = 1;
        }
    }

    double num = 0.0;
    if (json_field_double(p, "brightness", &num) == 1) {
        int bri = (int)round_clamp_long(num, 0, 254);
        if (!d->has_bri || d->bri != bri) {
            d->has_bri = 1;
            d->bri = bri;
            changed = 1;
        }
    }

    int explicit_mode = 0;
    char cm[32];
    if (json_field_str(p, "color_mode", cm, sizeof(cm)) == 1) {
        if (strcasecmp(cm, "color_temp") == 0) explicit_mode = 1;
        else if (strcasecmp(cm, "xy") == 0 || strcasecmp(cm, "hs") == 0) explicit_mode = 2;
        if (explicit_mode && d->color_mode != explicit_mode) {
            d->color_mode = explicit_mode;
            changed = 1;
        }
    }

    if (json_field_double(p, "color_temp", &num) == 1) {
        int k = mireds_to_kelvin(num);
        if (!d->has_ct || d->ct_kelvin != k) {
            d->has_ct = 1;
            d->ct_kelvin = k;
            changed = 1;
        }
        if (!explicit_mode && d->color_mode != 1) {
            d->color_mode = 1;
            changed = 1;
        }
    }

    const char *color = json_field(p, "color");
    if (color && *color == '{' && json_field_double(color, "hue", &num) == 1) {
        int hue = (int)round_clamp_long(num, 0, 360);
        if (!d->has_hue || d->hue != hue) {
            d->has_hue = 1;
            d->hue = hue;
            changed = 1;
        }
        if (!explicit_mode && d->color_mode != 2) {
            d->color_mode = 2;
            changed = 1;
        }
    }

    d->confirmed = 1;
    if (changed) s_dirty = 1;
}

static void handle_mqtt_message(const char *buf) {
    const char *data = json_field(buf, "data");
    if (!data || *data != '{') return;
    char topic[TOPIC_MAX + 1];
    if (json_field_str(data, "topic", topic, sizeof(topic)) != 1 || !topic[0]) return;
    if (json_field_str(data, "payload", s_rx_payload, sizeof(s_rx_payload)) < 0) return;

    for (int i = 0; i < s_ndevs; i++) {
        z2m_dev_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        char btopic[TOPIC_MAX + 1];
        int bn = snprintf(btopic, sizeof(btopic), "%s/bridge/state", d->cfg.base_topic);
        if (bn > 0 && bn <= TOPIC_MAX && strcmp(topic, btopic) == 0) {
            handle_bridge_payload(d->cfg.base_topic, s_rx_payload);
            break;
        }
    }
    for (int i = 0; i < s_ndevs; i++) {
        z2m_dev_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        char dtopic[TOPIC_MAX + 1];
        int dn = snprintf(dtopic, sizeof(dtopic), "%s/%s", d->cfg.base_topic, d->cfg.friendly_name);
        if (dn > 0 && dn <= TOPIC_MAX && strcmp(topic, dtopic) == 0) {
            handle_device_mqtt_state(d, s_rx_payload);
        }
    }
}

static double clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static void flush_states(int force) {
    uint64_t now = plg_mono_ms();
    int any = 0;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].used && s_devs[i].report) any = 1;
    }
    if (!any) {
        s_dirty = 0;
        return;
    }
    int due_hb = (s_last_report == 0 || now - s_last_report >= HEARTBEAT_MS);
    if (!force && !due_hb && !s_dirty) return;
    if (s_last_report != 0 && now - s_last_report < REPORT_GAP_MS) {
        schedule_due(s_last_report + REPORT_GAP_MS);
        return;
    }

    int mqtt_ok = (s_status.known && s_status.has_mqtt && s_status.v2 && s_status.connected) ? 1 : 0;
    char states[3900];
    size_t len = 0;
    states[len++] = '[';
    int dropped = 0;

    for (int i = 0; i < s_ndevs; i++) {
        z2m_dev_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        int br = s_status.has_sub_ipc ? bridge_state_for(d->cfg.base_topic) : -1;
        int avail = (mqtt_ok && br != 0) ? 1 : 0;
        int live = (s_status.has_sub_ipc && d->confirmed) ? 1 : 0;
        const char *pwr = (avail && live && d->has_power) ? (d->power_on ? "on" : "off") : "unknown";
        char id_esc[140];
        plg_json_escape(d->id, id_esc, sizeof(id_esc));
        char one[320];
        int n;
        if (live) {
            n = snprintf(one, sizeof(one),
                         "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\"",
                         len > 1 ? "," : "", id_esc, avail ? "true" : "false", pwr);
        } else {
            n = snprintf(one, sizeof(one),
                         "%s{\"device\":\"%s\",\"available\":%s,\"assumed\":true,\"power\":\"unknown\"",
                         len > 1 ? "," : "", id_esc, avail ? "true" : "false");
        }
        if (n < 0 || (size_t)n >= sizeof(one)) continue;
        size_t onelen = (size_t)n;
        if (avail && d->has_bri) {
            int k = snprintf(one + onelen, sizeof(one) - onelen, ",\"level\":%.4f",
                             clamp01((double)d->bri / 254.0));
            if (k > 0 && onelen + (size_t)k < sizeof(one)) onelen += (size_t)k;
        }
        if (avail && d->color_mode == 1 && d->has_ct) {
            int k = snprintf(one + onelen, sizeof(one) - onelen, ",\"color_temp\":%.4f",
                             clamp01((double)(d->ct_kelvin - MIN_KELVIN) / (double)(MAX_KELVIN - MIN_KELVIN)));
            if (k > 0 && onelen + (size_t)k < sizeof(one)) onelen += (size_t)k;
        } else if (avail && d->color_mode == 2 && d->has_hue) {
            int k = snprintf(one + onelen, sizeof(one) - onelen, ",\"hue\":%.4f",
                             clamp01((double)d->hue / 360.0));
            if (k > 0 && onelen + (size_t)k < sizeof(one)) onelen += (size_t)k;
        }
        if (onelen + 2 >= sizeof(one)) continue;
        one[onelen++] = '}';
        one[onelen] = '\0';
        if (len + onelen + 2 >= sizeof(states)) {
            dropped++;
            continue;
        }
        memcpy(states + len, one, onelen);
        len += onelen;
    }
    states[len++] = ']';
    states[len] = '\0';

    if (dropped) {
        static int warned;
        if (!warned) {
            printf("[-] " ID ": state report full, %d device(s) omitted\n", dropped);
            warned = 1;
        }
    }
    if (!s_state_session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        s_state_session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    plg_state_send(s_hub_fd, ID, s_state_session, ++s_state_seq, states);
    s_last_report = now;
    s_dirty = 0;
}

/* ---- Hub MQTT IPC publishing ---- */

static int publish_via_hub(const char *topic, const char *payload, int qos, int retain,
                           char *err, size_t err_sz) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (!hub_sock || !hub_sock[0]) {
        if (err) snprintf(err, err_sz, "Hub MQTT IPC unavailable");
        return -1;
    }
    size_t tlen = strlen(topic);
    size_t plen = strlen(payload);
    if (tlen == 0 || tlen > TOPIC_MAX) {
        if (err) snprintf(err, err_sz, "MQTT topic invalid or too long");
        return -1;
    }
    if (plen > PAYLOAD_MAX) {
        if (err) snprintf(err, err_sz, "MQTT payload too large");
        return -1;
    }
    if (collides_with_hub_base(topic)) {
        if (err) snprintf(err, err_sz, "Topic conflicts with Hub MQTT base topic");
        return -1;
    }

    char top_esc[TOPIC_MAX * 6 + 1];
    char pay_esc[PAYLOAD_MAX * 2 + 64];
    plg_json_escape(topic, top_esc, sizeof(top_esc));
    plg_json_escape(payload, pay_esc, sizeof(pay_esc));

    char dgram[IPC_DGRAM_MAX];
    int n = snprintf(dgram, sizeof(dgram),
                     "{\"action\":\"mqtt_publish\",\"reporter\":\"" ID "\","
                     "\"topic\":\"%s\",\"payload\":\"%s\",\"mode\":\"publish\","
                     "\"qos\":%d,\"retain\":%s}",
                     top_esc, pay_esc, qos ? 1 : 0, retain ? "true" : "false");
    if (n <= 0 || (size_t)n >= sizeof(dgram)) {
        if (err) snprintf(err, err_sz, "MQTT IPC datagram too large");
        return -1;
    }
    if (plg_hub_sendto(s_hub_fd, dgram) != 0) {
        if (err) snprintf(err, err_sz, "Failed to send to Hub MQTT IPC");
        return -1;
    }
    return 0;
}

static void append_transition(char *buf, size_t sz, int transition) {
    if (transition <= 0) return;
    size_t len = strlen(buf);
    if (len < 2 || buf[len - 1] != '}') return;
    snprintf(buf + len - 1, sz - (len - 1), ",\"transition\":%d}", transition);
}

typedef struct {
    int update_bri;
    int bri;
    int add_bri_delta;
    int bri_delta;
    int update_ct;
    int ct_kelvin;
    int update_hue;
    int hue;
} pending_state_t;

static int build_payload(const z2m_dev_t *d, const z2m_cfg_t *cfg, const char *buf,
                         const plg_msg_t *m, char *out, size_t out_sz,
                         pending_state_t *ps, char *err, size_t err_sz) {
    memset(ps, 0, sizeof(*ps));
    out[0] = '\0';

    if (plg_streq(m->command, "PowerOn")) {
        snprintf(out, out_sz, "{\"state\":\"ON\"}");
        append_transition(out, out_sz, cfg->transition);
        return 0;
    }
    if (plg_streq(m->command, "PowerOff")) {
        snprintf(out, out_sz, "{\"state\":\"OFF\"}");
        append_transition(out, out_sz, cfg->transition);
        return 0;
    }
    if (plg_streq(m->command, "PowerToggle")) {
        snprintf(out, out_sz, "{\"state\":\"TOGGLE\"}");
        append_transition(out, out_sz, cfg->transition);
        return 0;
    }
    if (plg_streq(m->command, "Brightness")) {
        double by = 0.0;
        int brc = json_field_double(buf, "by", &by);
        if (brc < 0) {
            if (err) snprintf(err, err_sz, "Invalid 'by' value");
            return -1;
        }
        if (brc == 1) {
            long by_l = round_clamp_long(by, -100, 100);
            if (by_l == 0) {
                if (err) snprintf(err, err_sz, "Zero 'by' delta");
                return -1;
            }
            int delta = step_pct_to_bri(by_l);
            snprintf(out, out_sz, "{\"brightness_step\":%d}", delta);
            append_transition(out, out_sz, cfg->transition);
            if (d->has_bri) {
                ps->add_bri_delta = 1;
                ps->bri_delta = delta;
            }
            return 0;
        }
        long pct = m->value;
        long jv = 0;
        int vrc = json_field_long(buf, "value", &jv);
        if (vrc < 0) {
            if (err) snprintf(err, err_sz, "Invalid brightness value");
            return -1;
        }
        if (vrc == 1) pct = jv;
        pct = clamp_long(pct, 0, 100);
        int bri = pct_to_bri((int)pct);
        if (bri == 0) {
            snprintf(out, out_sz, "{\"state\":\"OFF\"}");
        } else {
            snprintf(out, out_sz, "{\"state\":\"ON\",\"brightness\":%d}", bri);
        }
        append_transition(out, out_sz, cfg->transition);
        ps->update_bri = 1;
        ps->bri = bri;
        return 0;
    }
    if (plg_streq(m->command, "BrightnessUp") || plg_streq(m->command, "BrightnessDown")) {
        int sign = plg_streq(m->command, "BrightnessUp") ? 1 : -1;
        int delta = sign * step_pct_to_bri(cfg->brightness_step);
        snprintf(out, out_sz, "{\"brightness_step\":%d}", delta);
        append_transition(out, out_sz, cfg->transition);
        if (d->has_bri) {
            ps->add_bri_delta = 1;
            ps->bri_delta = delta;
        }
        return 0;
    }
    if (plg_streq(m->command, "BrightnessMin")) {
        snprintf(out, out_sz, "{\"state\":\"ON\",\"brightness\":1}");
        append_transition(out, out_sz, cfg->transition);
        ps->update_bri = 1;
        ps->bri = 1;
        return 0;
    }
    if (plg_streq(m->command, "BrightnessMax")) {
        snprintf(out, out_sz, "{\"state\":\"ON\",\"brightness\":254}");
        append_transition(out, out_sz, cfg->transition);
        ps->update_bri = 1;
        ps->bri = 254;
        return 0;
    }
    if (plg_streq(m->command, "White")) {
        double by = 0.0;
        int brc = json_field_double(buf, "by", &by);
        if (brc < 0) {
            if (err) snprintf(err, err_sz, "Invalid 'by' value");
            return -1;
        }
        int k = 0;
        int mired = 0;
        if (brc == 1) {
            if (!d->has_ct) {
                if (err) snprintf(err, err_sz, "Color temperature unknown");
                return -1;
            }
            long by_l = round_clamp_long(by, -(MAX_KELVIN - MIN_KELVIN),
                                         MAX_KELVIN - MIN_KELVIN);
            if (by_l == 0) {
                if (err) snprintf(err, err_sz, "Zero 'by' delta");
                return -1;
            }
            int cur_mired = kelvin_to_mireds(d->ct_kelvin);
            k = (int)clamp_long((long)d->ct_kelvin + by_l, MIN_KELVIN, MAX_KELVIN);
            mired = kelvin_to_mireds(k);
            if (mired == cur_mired) {
                if (by_l > 0 && cur_mired > MIN_MIRED) mired = cur_mired - 1;
                else if (by_l < 0 && cur_mired < MAX_MIRED) mired = cur_mired + 1;
            }
        } else {
            long jv = m->value;
            if (json_field_long(buf, "value", &jv) < 0) {
                if (err) snprintf(err, err_sz, "Invalid color temperature");
                return -1;
            }
            k = (int)clamp_long(jv, MIN_KELVIN, MAX_KELVIN);
            mired = kelvin_to_mireds(k);
        }
        snprintf(out, out_sz, "{\"state\":\"ON\",\"color_temp\":%d}", mired);
        append_transition(out, out_sz, cfg->transition);
        ps->update_ct = 1;
        ps->ct_kelvin = k;
        return 0;
    }
    if (plg_streq(m->command, "ColorTempWarm")) {
        snprintf(out, out_sz, "{\"state\":\"ON\",\"color_temp\":%d}", kelvin_to_mireds(2700));
        append_transition(out, out_sz, cfg->transition);
        ps->update_ct = 1;
        ps->ct_kelvin = 2700;
        return 0;
    }
    if (plg_streq(m->command, "ColorTempNeutral")) {
        snprintf(out, out_sz, "{\"state\":\"ON\",\"color_temp\":%d}", kelvin_to_mireds(4000));
        append_transition(out, out_sz, cfg->transition);
        ps->update_ct = 1;
        ps->ct_kelvin = 4000;
        return 0;
    }
    if (plg_streq(m->command, "ColorTempCool")) {
        snprintf(out, out_sz, "{\"state\":\"ON\",\"color_temp\":%d}", kelvin_to_mireds(6500));
        append_transition(out, out_sz, cfg->transition);
        ps->update_ct = 1;
        ps->ct_kelvin = 6500;
        return 0;
    }
    if (plg_streq(m->command, "Color")) {
        long jv = m->value;
        if (json_field_long(buf, "value", &jv) < 0) {
            if (err) snprintf(err, err_sz, "Invalid hue value");
            return -1;
        }
        int deg = (int)clamp_long(jv, 0, 360);
        snprintf(out, out_sz, "{\"state\":\"ON\",\"color\":{\"hue\":%d,\"saturation\":100}}", deg);
        append_transition(out, out_sz, cfg->transition);
        ps->update_hue = 1;
        ps->hue = deg;
        return 0;
    }
    if (plg_streq(m->command, "Blink")) {
        snprintf(out, out_sz, "{\"effect\":\"blink\"}");
        return 0;
    }
    if (plg_streq(m->command, "Breathe")) {
        snprintf(out, out_sz, "{\"effect\":\"breathe\"}");
        return 0;
    }
    if (plg_streq(m->command, "Open")) {
        snprintf(out, out_sz, "{\"state\":\"OPEN\"}");
        return 0;
    }
    if (plg_streq(m->command, "Close")) {
        snprintf(out, out_sz, "{\"state\":\"CLOSE\"}");
        return 0;
    }
    if (plg_streq(m->command, "StopCover")) {
        snprintf(out, out_sz, "{\"state\":\"STOP\"}");
        return 0;
    }
    if (err) snprintf(err, err_sz, "Unknown command");
    return -2;
}

static int is_repeatable_cmd(const char *cmd) {
    return plg_streq(cmd, "BrightnessUp") || plg_streq(cmd, "BrightnessDown");
}

static void apply_pending_state(z2m_dev_t *d, const pending_state_t *ps) {
    if (!d) return;
    if (ps->update_bri) {
        d->has_bri = 1;
        d->bri = ps->bri;
        s_dirty = 1;
    } else if (ps->add_bri_delta && d->has_bri) {
        d->bri = (int)clamp_long((long)d->bri + ps->bri_delta, 0, 254);
        s_dirty = 1;
    }
    if (ps->update_ct) {
        d->has_ct = 1;
        d->ct_kelvin = ps->ct_kelvin;
        d->color_mode = 1;
        s_dirty = 1;
    }
    if (ps->update_hue) {
        d->has_hue = 1;
        d->hue = ps->hue;
        d->color_mode = 2;
        s_dirty = 1;
    }
}

static void handle_datagram(const char *buf) {
    char ev[64];
    if (plg_event(buf, ev, sizeof(ev))) {
        if (strcmp(ev, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            inv_begin();
            status_start();
        } else if (strcmp(ev, "mqtt_message") == 0) {
            handle_mqtt_message(buf);
        }
        return;
    }

    plg_msg_t m;
    plg_parse(buf, &m);
    if (json_field_str(buf, "command", m.command, sizeof(m.command)) < 0) m.command[0] = '\0';
    if (json_field_str(buf, "device_id", m.device_id, sizeof(m.device_id)) < 0) m.device_id[0] = '\0';

    if (plg_streq(m.action, "start_pair")) {
        s_pair.active = 1;
        s_pair.deadline = plg_mono_ms() + PAIR_TIMEOUT_MS;
        s_pair.start_gen = s_status.gen;
        status_close();
        status_start();
        if (s_status.fd < 0) {
            pair_finish();
        } else {
            schedule_due(s_pair.deadline);
        }
        return;
    }
    if (plg_streq(m.action, "cancel_pair")) {
        s_pair.active = 0;
        return;
    }

    if (m.stale || m.is_release) return;
    if (!m.command[0]) {
        plg_reply(s_hub_fd, &m, 0, "Missing command");
        return;
    }
    if (m.is_repeat && !is_repeatable_cmd(m.command)) return;

    z2m_dev_t *d = find_dev(m.device_id);
    z2m_dev_t scratch;
    if (!d) {
        memset(&scratch, 0, sizeof(scratch));
        d = &scratch;
    }

    const char *cfg_json = json_field(buf, "config");
    z2m_cfg_t cfg;
    char err[128] = "";
    const z2m_cfg_t *fallback = (d != &scratch && d->cfg.friendly_name[0]) ? &d->cfg : NULL;
    if (cfg_json && *cfg_json == '{') {
        if (read_cfg(cfg_json, fallback, &cfg, err, sizeof(err)) != 0) {
            plg_reply(s_hub_fd, &m, 0, err);
            return;
        }
    } else if (fallback) {
        cfg = *fallback;
    } else {
        plg_reply(s_hub_fd, &m, 0, "Missing device config");
        return;
    }

    if (!s_status.known ||
        ((!s_status.has_mqtt || !s_status.v2 || !s_status.connected) &&
         plg_mono_ms() - s_status.updated_at >= 500)) {
        status_probe_sync(STATUS_SYNC_MS);
    }
    if (s_status.known) {
        if (!s_status.has_mqtt || !s_status.v2) {
            plg_reply(s_hub_fd, &m, 0, "Hub firmware lacks MQTT publish IPC");
            return;
        }
        if (!s_status.connected) {
            plg_reply(s_hub_fd, &m, 0, "Hub MQTT is not connected");
            return;
        }
    }

    char payload[PAYLOAD_MAX + 1];
    pending_state_t ps;
    int brc = build_payload(d, &cfg, buf, &m, payload, sizeof(payload), &ps, err, sizeof(err));
    if (brc != 0) {
        plg_reply(s_hub_fd, &m, 0, err[0] ? err : "Invalid command");
        return;
    }

    char topic[TOPIC_MAX + 1];
    if (build_set_topic(&cfg, topic, sizeof(topic)) != 0) {
        plg_reply(s_hub_fd, &m, 0, "Invalid MQTT topic");
        return;
    }
    if (publish_via_hub(topic, payload, cfg.qos, cfg.retain, err, sizeof(err)) != 0) {
        plg_reply(s_hub_fd, &m, 0, err);
        return;
    }

    if (d != &scratch && !s_status.has_sub_ipc) apply_pending_state(d, &ps);
    plg_reply(s_hub_fd, &m, 1, "");
}

int main(int argc, char **argv) {
    char sock_path[160];
    s_hub_fd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (s_hub_fd < 0) return 1;

    inv_begin();
    status_start();

    while (plg_running) {
        uint64_t now = plg_mono_ms();
        s_due = now + 1000;

        if (s_inv.fd < 0 && now >= s_inv.next) inv_begin();
        if (s_status.fd < 0 && now >= s_status.next_poll) status_start();
        if (s_status.has_sub_ipc && s_sub_dirty && now >= s_sub_retry_at) sync_subscriptions();
        if (s_inv.fd >= 0) schedule_due(s_inv.deadline);
        if (s_status.fd >= 0) schedule_due(s_status.deadline);
        if (s_pair.active) schedule_due(s_pair.deadline);
        if (s_status.has_sub_ipc && s_sub_dirty) schedule_due(s_sub_retry_at);
        if (s_listed) {
            if (s_dirty) {
                uint64_t at = s_last_report ? s_last_report + REPORT_GAP_MS : now;
                schedule_due(at > now ? at : now);
            } else if (s_last_report) {
                schedule_due(s_last_report + HEARTBEAT_MS);
            }
        }

        struct pollfd pfds[3];
        int nfds = 0;
        pfds[nfds].fd = s_hub_fd;
        pfds[nfds].events = POLLIN;
        int hub_idx = nfds++;

        int inv_idx = -1;
        if (s_inv.fd >= 0) {
            pfds[nfds].fd = s_inv.fd;
            pfds[nfds].events = s_inv.sent ? POLLIN : POLLOUT;
            inv_idx = nfds++;
        }

        int st_idx = -1;
        if (s_status.fd >= 0) {
            pfds[nfds].fd = s_status.fd;
            pfds[nfds].events = s_status.sent ? POLLIN : POLLOUT;
            st_idx = nfds++;
        }

        int timeout = (s_due > now) ? (int)(s_due - now) : 0;
        if (timeout > 1000) timeout = 1000;
        int r = poll(pfds, (nfds_t)nfds, timeout);
        if (r < 0 && errno == EINTR) continue;

        if (r > 0 && inv_idx >= 0 && (pfds[inv_idx].revents || plg_mono_ms() >= s_inv.deadline)) {
            if (inv_step(&s_inv, pfds[inv_idx].revents, on_inv_device)) inv_finish();
        } else if (s_inv.fd >= 0 && plg_mono_ms() >= s_inv.deadline) {
            if (inv_step(&s_inv, 0, on_inv_device)) inv_finish();
        }
        if (s_inv.fd < 0 && s_inv_again) {
            s_inv_again = 0;
            inv_begin();
        }

        if (st_idx >= 0) {
            short rev = (r > 0) ? pfds[st_idx].revents : 0;
            status_step(rev);
        }

        if (s_pair.active && (s_status.fd < 0 || plg_mono_ms() >= s_pair.deadline)) {
            if (s_status.fd >= 0) status_close();
            pair_finish();
        }

        if (r > 0 && (pfds[hub_idx].revents & POLLIN)) {
            char buf[IPC_DGRAM_MAX + 1];
            for (int k = 0; k < 16 && plg_running; k++) {
                ssize_t n = recv(s_hub_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
                if (n < 0) break;
                buf[n] = '\0';
                handle_datagram(buf);
            }
        }

        if (plg_running && s_listed) flush_states(0);
    }

    send_unsub_all();
    if (s_inv.fd >= 0) close(s_inv.fd);
    status_close();
    close(s_hub_fd);
    unlink(sock_path);
    char log_path[32];
    sanitize_log(ID, log_path, sizeof(log_path));
    printf("[*] %s: stopped\n", log_path);
    return 0;
}
