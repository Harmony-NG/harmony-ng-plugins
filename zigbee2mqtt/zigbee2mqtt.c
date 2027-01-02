/* Zigbee2MQTT plugin for Harmony-NG: controls Zigbee2MQTT devices and groups directly over
 * MQTT 3.1.1 (plain TCP or TLS with TOFU certificate pinning via BearSSL).
 *
 * One poll() loop: Hub command/event datagrams, Hub inventory refresh, up to 8 shared MQTT
 * broker connections serving up to 32 Hub devices, plus 1 temporary pairing connection.
 * Passwords are never logged or written to status files. */
#include <ctype.h>
#include "plugin.h"
#include "tls.h"
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"

#define ID "zigbee2mqtt"
#define BROKERS 8
#define DEVICES 32
#define QUEUE_LEN 16
#define MQTT_RX_MAX 16384
#define MQTT_TX_MAX 4096
#define TOPIC_MAX 256
#define PAYLOAD_MAX 256
#define REASON_MAX 120

#ifndef CONNECT_MS
#define CONNECT_MS 3000
#endif
#ifndef CONNACK_MS
#define CONNACK_MS 4000
#endif
#ifndef KEEPALIVE_S
#define KEEPALIVE_S 30
#endif
#ifndef PING_MS
#define PING_MS 15000
#endif
#ifndef PING_WAIT_MS
#define PING_WAIT_MS 5000
#endif
#ifndef RETRY_MS
#define RETRY_MS 1000
#endif
#ifndef RETRY_MAX_MS
#define RETRY_MAX_MS 30000
#endif
#ifndef SOON_MS
#define SOON_MS 500
#endif
#ifndef STEADY_MS
#define STEADY_MS 30000
#endif
#ifndef JOB_TTL_MS
#define JOB_TTL_MS 4000
#endif
#ifndef PAIR_MS
#define PAIR_MS 7000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif
#ifndef GATHER_MS
#define GATHER_MS 150
#endif
#ifndef IDLE_MS
#define IDLE_MS 3600000
#endif

/* ---- JSON helpers (top-level depth 1 matching, safe on nested objects and bad input) ---- */

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *json_top_val(const char *obj, const char *key) {
    if (!obj) return NULL;
    const char *p = json_skip_ws(obj);
    if (!*p) return NULL;
    int target_depth = (*p == '{') ? 1 : 0;
    size_t klen = strlen(key);
    int depth = 0;
    for (; *p; p++) {
        if (*p == '{' || *p == '[') {
            depth++;
        } else if (*p == '}' || *p == ']') {
            if (--depth < target_depth) return NULL;
        } else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p += 2;
                else p++;
            }
            if (!*p) return NULL;
            if (depth == target_depth && (size_t)(p - s) == klen && memcmp(s, key, klen) == 0) {
                const char *v = json_skip_ws(p + 1);
                if (*v == ':') return json_skip_ws(v + 1);
            }
        }
    }
    return NULL;
}

static int json_decode_str(const char *v, char *out, size_t out_sz) {
    if (!out_sz) return 0;
    out[0] = '\0';
    if (!v || *v != '"') return 0;
    v++;
    size_t i = 0;
    while (*v && *v != '"' && i + 1 < out_sz) {
        char c = *v++;
        if (c == '\\' && *v) {
            char e = *v++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u') {
                unsigned int cp = 0;
                int k = 0;
                for (; k < 4 && plg_hex_nibble(v[k]) >= 0; k++) cp = (cp << 4) | (unsigned)plg_hex_nibble(v[k]);
                v += k;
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
    return *v == '"' || i + 1 == out_sz;
}

static int json_get_str(const char *obj, const char *key, char *out, size_t out_sz) {
    const char *v = json_top_val(obj, key);
    if (!v || *v != '"') {
        if (out_sz) out[0] = '\0';
        return 0;
    }
    return json_decode_str(v, out, out_sz);
}

static long round_to_long(double d) {
    return (long)(d >= 0.0 ? d + 0.5 : d - 0.5);
}

static int json_get_double(const char *obj, const char *key, double *out) {
    const char *v = json_top_val(obj, key);
    if (!v) return 0;
    char *end = NULL;
    double d = strtod(v, &end);
    if (end == v || d != d || d > 1e15 || d < -1e15) return 0;
    *out = d;
    return 1;
}

static long json_get_long(const char *obj, const char *key, long dflt, long lo, long hi) {
    double d;
    if (!json_get_double(obj, key, &d)) return dflt;
    long v = round_to_long(d);
    return (v < lo || v > hi) ? dflt : v;
}

static int json_get_bool(const char *obj, const char *key, int dflt) {
    const char *v = json_top_val(obj, key);
    if (!v) return dflt;
    if (strncmp(v, "true", 4) == 0) return 1;
    if (strncmp(v, "false", 5) == 0) return 0;
    if (strncmp(v, "1", 1) == 0) return 1;
    if (strncmp(v, "0", 1) == 0) return 0;
    return dflt;
}

static int json_valid_obj(const char *s, size_t len) {
    size_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
    if (i >= len || s[i] != '{') return 0;
    int depth = 0, in_str = 0;
    for (; i < len; i++) {
        char c = s[i];
        if (in_str) {
            if (c == '\\') {
                if (i + 1 >= len) return 0;
                i++;
            } else if (c == '"') {
                in_str = 0;
            }
        } else {
            if (c == '"') in_str = 1;
            else if (c == '{' || c == '[') depth++;
            else if (c == '}' || c == ']') {
                if (--depth == 0) return 1;
                if (depth < 0) return 0;
            }
        }
    }
    return 0;
}

/* ---- Data structures ---- */

typedef struct {
    char host[64];
    int port;
    int use_tls;
    char username[64];
    char password[64];
    char base_topic[96];
    char friendly_name[128];
    int brightness_step;
    double transition;
} dev_cfg_t;

typedef struct {
    int used;
    char id[32];
    char topic[TOPIC_MAX];
    char payload[PAYLOAD_MAX];
    uint64_t at;
    int broker_idx;
} job_t;

typedef enum { BK_OFF, BK_LOOKUP, BK_TCP, BK_TLS, BK_CONNECT, BK_READY } bk_state_t;

typedef struct {
    int used;
    int is_pair;
    int pair_done;
    char host[64];
    int port;
    int use_tls;
    char username[64];
    char password[64];
    char client_id[32];
    char pin_path[256];
    lookup_t look;
    int fd;
    short poll_events;
    bk_state_t st;
    int refs;
    uint64_t deadline, retry_at, tried_at, up_at, last_tx_ms, last_rx_ms, ping_sent_at;
    int retry_ms;
    int pkt_id;
    char last_err[REASON_MAX];
    /* TLS engine (allocated only when use_tls == 1) */
    br_ssl_client_context sc;
    tls_x509_t x;
    unsigned char *iobuf;
    /* RX / TX buffers */
    unsigned char rx_buf[MQTT_RX_MAX];
    size_t rx_len;
    unsigned char tx_buf[MQTT_TX_MAX];
    size_t tx_off, tx_len;
    /* Queued PUBLISH jobs waiting for BK_READY */
    job_t q[QUEUE_LEN];
    int qlen;
} broker_t;

typedef struct {
    int used;
    int report;
    char id[64];
    dev_cfg_t cfg;
    int broker;            /* index in s_brokers[] */
    uint64_t added, pushed_at;
    int sub_sent;          /* subscribed on current broker connection */
    int bridge_online;     /* -1 unknown, 0 offline, 1 online */
    int has_power, power_on;
    int has_bri, brightness;   /* 0..254 */
    int has_ct, color_temp;    /* mireds 153..500 */
    int has_hue, hue;          /* 0..360 */
    uint64_t hold_deadline;
    int last_avail, last_power; /* for dirty detection */
} device_t;

static broker_t s_brokers[BROKERS];
static broker_t s_pair_b;
static int s_pair_active;
static char s_pair_host[64];
static int s_pair_port;
static int s_pair_tls;
static device_t s_devs[DEVICES];
static int s_fd;
static int s_listed, s_dirty, s_inv_again;
static uint64_t s_dirty_at, s_due;
static uint32_t s_client_seq;

/* Inventory scan scratch */
static uint64_t s_seen_mask, s_list_at;
static int s_left;

static void due(uint64_t t) {
    if (t < s_due) s_due = t;
}

static void changed(void) {
    if (!s_dirty) s_dirty_at = plg_mono_ms();
    s_dirty = 1;
}

static void strip_trailing_slash(char *s) {
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == '/') s[--n] = '\0';
}

static void make_pin_path(const char *host, int port, char *out, size_t sz) {
    char safe[64];
    size_t i = 0;
    for (; host[i] && i + 1 < sizeof(safe); i++) {
        char c = host[i];
        safe[i] = (isalnum((unsigned char)c) || c == '-' || c == '.') ? c : '_';
    }
    safe[i] = '\0';
    snprintf(out, sz, "%s/pin-%s-%d", plg_data_dir(ID), safe, port);
}

static void make_client_id(char *out, size_t sz) {
    unsigned char r[4];
    if (plg_random(r, sizeof(r)) != 0) {
        uint32_t v = (uint32_t)getpid() ^ (++s_client_seq * 2654435761u);
        memcpy(r, &v, 4);
    }
    snprintf(out, sz, "harmony-ng-z2m-%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
}

static void reply_id(const char *id, int ok, const char *reason) {
    if (!id || !id[0]) return;
    plg_msg_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_fd, &m, ok, reason);
}

/* ---- MQTT 3.1.1 encode/decode ---- */

static size_t mqtt_encode_len(uint32_t len, unsigned char out[4]) {
    if (len > 268435455u) return 0;
    size_t n = 0;
    do {
        unsigned char b = (unsigned char)(len % 128u);
        len /= 128u;
        if (len > 0) b |= 0x80u;
        out[n++] = b;
    } while (len > 0);
    return n;
}

/* Returns 1 on complete varint, 0 if more bytes needed, -1 if malformed. */
static int mqtt_decode_len(const unsigned char *buf, size_t avail, uint32_t *val, size_t *hdr_len) {
    uint32_t mult = 1, v = 0;
    for (size_t i = 0; i < 4; i++) {
        if (i >= avail) return 0;
        unsigned char b = buf[i];
        v += (uint32_t)(b & 0x7Fu) * mult;
        if (!(b & 0x80u)) {
            *val = v;
            *hdr_len = i + 1;
            return 1;
        }
        mult *= 128u;
    }
    return -1;
}

static int broker_tx_queue(broker_t *b, const unsigned char *data, size_t len) {
    if (b->tx_off > 0) {
        if (b->tx_off == b->tx_len) {
            b->tx_off = b->tx_len = 0;
        } else if (len > sizeof(b->tx_buf) - b->tx_len) {
            memmove(b->tx_buf, b->tx_buf + b->tx_off, b->tx_len - b->tx_off);
            b->tx_len -= b->tx_off;
            b->tx_off = 0;
        }
    }
    if (len > sizeof(b->tx_buf) - b->tx_len) return -1;
    memcpy(b->tx_buf + b->tx_len, data, len);
    b->tx_len += len;
    b->last_tx_ms = plg_mono_ms();
    return 0;
}

static int mqtt_put_str(unsigned char *dst, size_t cap, size_t *pos, const char *s) {
    size_t slen = strlen(s);
    if (slen > 65535 || *pos + 2 + slen > cap) return -1;
    dst[(*pos)++] = (unsigned char)(slen >> 8);
    dst[(*pos)++] = (unsigned char)(slen & 0xFF);
    memcpy(dst + *pos, s, slen);
    *pos += slen;
    return 0;
}

static int mqtt_send_packet(broker_t *b, unsigned char header, const unsigned char *body, size_t body_len) {
    unsigned char hdr[5];
    hdr[0] = header;
    size_t rlen = mqtt_encode_len((uint32_t)body_len, hdr + 1);
    if (!rlen || 1 + rlen + body_len > sizeof(b->tx_buf)) return -1;
    if (b->tx_off > 0) {
        memmove(b->tx_buf, b->tx_buf + b->tx_off, b->tx_len - b->tx_off);
        b->tx_len -= b->tx_off;
        b->tx_off = 0;
    }
    if (1 + rlen + body_len > sizeof(b->tx_buf) - b->tx_len) return -1;
    broker_tx_queue(b, hdr, 1 + rlen);
    if (body_len) broker_tx_queue(b, body, body_len);
    return 0;
}

static int mqtt_send_connect(broker_t *b) {
    unsigned char body[512];
    size_t pos = 0;
    unsigned char flags = 0x02; /* Clean Session */
    if (b->username[0]) flags |= 0x80;
    if (b->username[0] && b->password[0]) flags |= 0x40;
    if (b->password[0] && !b->username[0]) {
        snprintf(b->last_err, sizeof(b->last_err), "username is required when password is set");
        return -1;
    }
    /* Protocol name "MQTT", level 4 (3.1.1), flags, keepalive */
    const unsigned char vh[] = { 0x00, 0x04, 'M', 'Q', 'T', 'T', 0x04, flags,
                                 (unsigned char)(KEEPALIVE_S >> 8), (unsigned char)(KEEPALIVE_S & 0xFF) };
    memcpy(body, vh, sizeof(vh));
    pos = sizeof(vh);
    if (mqtt_put_str(body, sizeof(body), &pos, b->client_id) != 0) return -1;
    if (b->username[0] && mqtt_put_str(body, sizeof(body), &pos, b->username) != 0) return -1;
    if (b->username[0] && b->password[0] && mqtt_put_str(body, sizeof(body), &pos, b->password) != 0) return -1;
    return mqtt_send_packet(b, 0x10, body, pos);
}

static int mqtt_send_subscribe(broker_t *b, const char *topic) {
    unsigned char body[TOPIC_MAX + 8];
    size_t pos = 0;
    b->pkt_id = (b->pkt_id % 65534) + 1;
    body[pos++] = (unsigned char)(b->pkt_id >> 8);
    body[pos++] = (unsigned char)(b->pkt_id & 0xFF);
    if (mqtt_put_str(body, sizeof(body), &pos, topic) != 0) return -1;
    if (pos + 1 > sizeof(body)) return -1;
    body[pos++] = 0x00; /* QoS 0 */
    return mqtt_send_packet(b, 0x82, body, pos);
}

static int mqtt_send_publish(broker_t *b, const char *topic, const char *payload) {
    unsigned char body[TOPIC_MAX + PAYLOAD_MAX + 4];
    size_t pos = 0;
    if (mqtt_put_str(body, sizeof(body), &pos, topic) != 0) return -1;
    size_t plen = strlen(payload);
    if (pos + plen > sizeof(body)) return -1;
    memcpy(body + pos, payload, plen);
    pos += plen;
    return mqtt_send_packet(b, 0x30, body, pos); /* QoS 0, no retain */
}

static int mqtt_send_puback(broker_t *b, uint16_t pid) {
    unsigned char body[2] = { (unsigned char)(pid >> 8), (unsigned char)(pid & 0xFF) };
    return mqtt_send_packet(b, 0x40, body, 2);
}

static int mqtt_send_pingreq(broker_t *b) {
    return mqtt_send_packet(b, 0xC0, NULL, 0);
}

static int mqtt_send_disconnect(broker_t *b) {
    return mqtt_send_packet(b, 0xE0, NULL, 0);
}

static const char *connack_reason(unsigned char rc) {
    switch (rc) {
    case 1: return "MQTT protocol version rejected";
    case 2: return "MQTT client id rejected";
    case 3: return "MQTT broker unavailable";
    case 4: return "MQTT bad username or password";
    case 5: return "MQTT not authorized";
    default: return "MQTT connection refused";
    }
}

/* ---- Broker queue & device helpers ---- */

static void broker_fail_queue(broker_t *b, const char *why) {
    for (int i = 0; i < b->qlen; i++) reply_id(b->q[i].id, 0, why);
    b->qlen = 0;
}

static void pair_finish(int ok, const char *msg) {
    if (!s_pair_active) return;
    s_pair_active = 0;
    if (ok) {
        char hesc[136], cfg[256];
        plg_json_escape(s_pair_host, hesc, sizeof(hesc));
        snprintf(cfg, sizeof(cfg), "\"host\": \"%s\", \"port\": %d, \"use_tls\": %s",
                 hesc, s_pair_port, s_pair_tls ? "true" : "false");
        plg_status(ID, 1, "start_pair", "done", msg, cfg);
        printf("[+] " ID ": pairing check succeeded (%s:%d%s)\n", s_pair_host, s_pair_port, s_pair_tls ? " TLS" : "");
    } else {
        plg_status(ID, 0, "start_pair", "error", msg, "");
        printf("[-] " ID ": pairing check failed (%s:%d%s): %s\n",
               s_pair_host, s_pair_port, s_pair_tls ? " TLS" : "", msg);
    }
}

static void broker_close_sock(broker_t *b) {
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
    b->poll_events = 0;
    b->rx_len = 0;
    b->tx_off = b->tx_len = 0;
    b->ping_sent_at = 0;
}

static void broker_drop(broker_t *b, const char *why, int fail_jobs) {
    uint64_t now = plg_mono_ms();
    int was_ready = (b->st == BK_READY);
    if (b->st >= BK_CONNECT) {
        if (was_ready && now - b->up_at >= STEADY_MS) b->retry_ms = RETRY_MS;
    } else if (b->st == BK_TCP || b->st == BK_TLS) {
        lookup_doubt(&b->look);
    }
    snprintf(b->last_err, sizeof(b->last_err), "%s", why);
    if (!b->is_pair) {
        printf("[-] " ID ": broker %s:%d%s: %s\n", b->host, b->port, b->use_tls ? " (TLS)" : "", why);
        for (int i = 0; i < DEVICES; i++) {
            if (s_devs[i].used && s_devs[i].broker == (int)(b - s_brokers)) {
                s_devs[i].sub_sent = 0;
                if (was_ready) changed();
            }
        }
    }
    broker_close_sock(b);
    b->st = BK_OFF;
    b->tried_at = now;
    b->retry_at = now + (uint64_t)b->retry_ms;
    b->retry_ms = b->retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : b->retry_ms * 2;
    if (b->qlen && !fail_jobs && b->retry_at > b->tried_at + SOON_MS) {
        b->retry_at = b->tried_at + SOON_MS;
    }
    if (fail_jobs) broker_fail_queue(b, why);
    if (b->is_pair && s_pair_active) pair_finish(0, why);
}

static int net_flush(broker_t *b);

static void pair_flush_disconnect(broker_t *b) {
    if (b->fd < 0) return;
    if (b->use_tls) {
        br_ssl_engine_context *eng = &b->sc.eng;
        size_t len = 0;
        if (b->tx_off < b->tx_len && (br_ssl_engine_current_state(eng) & BR_SSL_SENDAPP)) {
            unsigned char *buf = br_ssl_engine_sendapp_buf(eng, &len);
            size_t k = b->tx_len - b->tx_off;
            if (k > len) k = len;
            memcpy(buf, b->tx_buf + b->tx_off, k);
            br_ssl_engine_sendapp_ack(eng, k);
            b->tx_off += k;
            br_ssl_engine_flush(eng, 0);
        }
        while (br_ssl_engine_current_state(eng) & BR_SSL_SENDREC) {
            unsigned char *buf = br_ssl_engine_sendrec_buf(eng, &len);
            ssize_t n = send(b->fd, buf, len, MSG_NOSIGNAL);
            if (n <= 0) break;
            br_ssl_engine_sendrec_ack(eng, (size_t)n);
        }
    } else {
        while (b->tx_off < b->tx_len) {
            ssize_t n = send(b->fd, b->tx_buf + b->tx_off, b->tx_len - b->tx_off, MSG_NOSIGNAL);
            if (n <= 0) break;
            b->tx_off += (size_t)n;
        }
    }
    b->tx_off = b->tx_len = 0;
}

static void broker_free(broker_t *b) {
    if (b->st == BK_READY && b->fd >= 0) {
        mqtt_send_disconnect(b);
        pair_flush_disconnect(b);
    }
    broker_fail_queue(b, "plugin stopped or broker removed");
    lookup_stop(&b->look);
    broker_close_sock(b);
    free(b->iobuf);
    b->iobuf = NULL;
    b->used = 0;
    b->pair_done = 0;
    b->st = BK_OFF;
    b->refs = 0;
}

static void broker_subscribe_all(broker_t *b) {
    int bi = (int)(b - s_brokers);
    char seen_bases[DEVICES][96];
    int n_bases = 0;
    for (int i = 0; i < DEVICES; i++) {
        device_t *d = &s_devs[i];
        if (!d->used || d->broker != bi) continue;
        int have_base = 0;
        for (int k = 0; k < n_bases; k++) {
            if (strcmp(seen_bases[k], d->cfg.base_topic) == 0) { have_base = 1; break; }
        }
        if (!have_base && n_bases < DEVICES) {
            snprintf(seen_bases[n_bases++], sizeof(seen_bases[0]), "%s", d->cfg.base_topic);
            char btopic[TOPIC_MAX];
            snprintf(btopic, sizeof(btopic), "%s/bridge/state", d->cfg.base_topic);
            mqtt_send_subscribe(b, btopic);
        }
        if (!d->sub_sent) {
            char dtopic[TOPIC_MAX];
            snprintf(dtopic, sizeof(dtopic), "%s/%s", d->cfg.base_topic, d->cfg.friendly_name);
            if (mqtt_send_subscribe(b, dtopic) == 0) d->sub_sent = 1;
        }
    }
}

static void broker_subscribe_device(broker_t *b, device_t *d) {
    if (b->st != BK_READY || d->sub_sent) return;
    int bi = (int)(b - s_brokers);
    int base_already = 0;
    for (int i = 0; i < DEVICES; i++) {
        if (&s_devs[i] != d && s_devs[i].used && s_devs[i].broker == bi &&
            s_devs[i].sub_sent && strcmp(s_devs[i].cfg.base_topic, d->cfg.base_topic) == 0) {
            base_already = 1;
            break;
        }
    }
    if (!base_already) {
        char btopic[TOPIC_MAX];
        snprintf(btopic, sizeof(btopic), "%s/bridge/state", d->cfg.base_topic);
        mqtt_send_subscribe(b, btopic);
    }
    char dtopic[TOPIC_MAX];
    snprintf(dtopic, sizeof(dtopic), "%s/%s", d->cfg.base_topic, d->cfg.friendly_name);
    if (mqtt_send_subscribe(b, dtopic) == 0) d->sub_sent = 1;
}

static void broker_flush_queue(broker_t *b) {
    if (b->st != BK_READY) return;
    int done = 0;
    uint64_t now = plg_mono_ms();
    for (; done < b->qlen; done++) {
        job_t *j = &b->q[done];
        if (now - j->at >= JOB_TTL_MS) {
            reply_id(j->id, 0, b->last_err[0] ? b->last_err : "MQTT broker timeout");
            continue;
        }
        if (mqtt_send_publish(b, j->topic, j->payload) != 0) break;
        reply_id(j->id, 1, NULL);
    }
    if (!done) return;
    b->qlen -= done;
    memmove(b->q, b->q + done, (size_t)b->qlen * sizeof(b->q[0]));
}

/* ---- Incoming MQTT message handling ---- */

static void handle_bridge_state(int bi, const char *base_topic, const char *payload, size_t plen) {
    char tmp[128];
    if (plen >= sizeof(tmp)) plen = sizeof(tmp) - 1;
    memcpy(tmp, payload, plen);
    tmp[plen] = '\0';
    int online = -1;
    if (strcasecmp(tmp, "online") == 0) online = 1;
    else if (strcasecmp(tmp, "offline") == 0) online = 0;
    else if (json_valid_obj(tmp, plen)) {
        char st[32];
        if (json_get_str(tmp, "state", st, sizeof(st))) {
            if (strcasecmp(st, "online") == 0) online = 1;
            else if (strcasecmp(st, "offline") == 0) online = 0;
        }
    }
    if (online < 0) return;
    for (int i = 0; i < DEVICES; i++) {
        device_t *d = &s_devs[i];
        if (!d->used || d->broker != bi || strcmp(d->cfg.base_topic, base_topic) != 0) continue;
        if (d->bridge_online != online) {
            d->bridge_online = online;
            changed();
        }
    }
}

static void handle_device_state(device_t *d, const char *payload, size_t plen) {
    if (!json_valid_obj(payload, plen)) return;
    char st[32];
    if (json_get_str(payload, "state", st, sizeof(st))) {
        int on = -1;
        if (strcasecmp(st, "ON") == 0 || strcasecmp(st, "OPEN") == 0) on = 1;
        else if (strcasecmp(st, "OFF") == 0 || strcasecmp(st, "CLOSE") == 0) on = 0;
        if (on >= 0) {
            if (!d->has_power || d->power_on != on) changed();
            d->has_power = 1;
            d->power_on = on;
        }
    }
    double v;
    if (json_get_double(payload, "brightness", &v)) {
        int b = (int)round_to_long(v);
        if (b < 0) b = 0;
        if (b > 254) b = 254;
        d->has_bri = 1;
        d->brightness = b;
    }
    if (json_get_double(payload, "color_temp", &v)) {
        int m = (int)round_to_long(v);
        if (m < 153) m = 153;
        if (m > 500) m = 500;
        d->has_ct = 1;
        d->color_temp = m;
    }
    const char *color = json_top_val(payload, "color");
    if (color && *color == '{' && json_get_double(color, "hue", &v)) {
        int h = (int)round_to_long(v);
        while (h < 0) h += 360;
        while (h > 360) h -= 360;
        d->has_hue = 1;
        d->hue = h;
    }
}

static void handle_publish(broker_t *b, const char *topic, const char *payload, size_t plen) {
    if (b->is_pair) return;
    int bi = (int)(b - s_brokers);
    for (int i = 0; i < DEVICES; i++) {
        device_t *d = &s_devs[i];
        if (!d->used || d->broker != bi) continue;
        char expect[TOPIC_MAX];
        snprintf(expect, sizeof(expect), "%s/bridge/state", d->cfg.base_topic);
        if (strcmp(topic, expect) == 0) {
            handle_bridge_state(bi, d->cfg.base_topic, payload, plen);
            return;
        }
    }
    for (int i = 0; i < DEVICES; i++) {
        device_t *d = &s_devs[i];
        if (!d->used || d->broker != bi) continue;
        char expect[TOPIC_MAX];
        snprintf(expect, sizeof(expect), "%s/%s", d->cfg.base_topic, d->cfg.friendly_name);
        if (strcmp(topic, expect) == 0) {
            handle_device_state(d, payload, plen);
        }
    }
}

static int net_flush(broker_t *b);

/* Parse as many complete MQTT packets as are present in b->rx_buf. Returns 0 ok, -1 drop. */
static int mqtt_process_rx(broker_t *b) {
    size_t off = 0;
    while (off < b->rx_len) {
        unsigned char *p = b->rx_buf + off;
        size_t avail = b->rx_len - off;
        if (avail < 2) break;
        uint32_t rem = 0;
        size_t hdr_len = 0;
        int d = mqtt_decode_len(p + 1, avail - 1, &rem, &hdr_len);
        if (d < 0) {
            broker_drop(b, "malformed MQTT remaining length", 0);
            return -1;
        }
        if (d == 0) break; /* fragmented header */
        size_t total = 1 + hdr_len + (size_t)rem;
        if (total > sizeof(b->rx_buf)) {
            broker_drop(b, "MQTT packet too large", 0);
            return -1;
        }
        if (avail < total) break; /* fragmented body */

        unsigned char type = (unsigned char)(p[0] >> 4);
        unsigned char flags = (unsigned char)(p[0] & 0x0F);
        unsigned char *body = p + 1 + hdr_len;
        b->last_rx_ms = plg_mono_ms();

        if (type == 2) { /* CONNACK */
            if (flags != 0 || rem != 2 || b->st != BK_CONNECT) {
                broker_drop(b, "malformed MQTT CONNACK", 0);
                return -1;
            }
            unsigned char rc = body[1];
            if (rc != 0) {
                int auth_fail = (rc == 4 || rc == 5);
                broker_drop(b, connack_reason(rc), auth_fail);
                return -1;
            }
            b->st = BK_READY;
            b->up_at = b->last_rx_ms;
            b->last_err[0] = '\0';
            if (b->is_pair) {
                mqtt_send_disconnect(b);
                b->pair_done = 1;
                return -1;
            }
            printf("[+] " ID ": broker %s:%d%s: connected\n", b->host, b->port, b->use_tls ? " (TLS)" : "");
            broker_subscribe_all(b);
            broker_flush_queue(b);
            changed();
        } else if (type == 3) { /* PUBLISH */
            unsigned char qos = (unsigned char)((flags >> 1) & 0x03);
            if (qos == 3 || rem < 2) {
                broker_drop(b, "malformed MQTT PUBLISH", 0);
                return -1;
            }
            size_t tlen = ((size_t)body[0] << 8) | body[1];
            if (2 + tlen > rem) {
                broker_drop(b, "malformed MQTT PUBLISH topic", 0);
                return -1;
            }
            size_t pos = 2 + tlen;
            uint16_t pid = 0;
            if (qos > 0) {
                if (pos + 2 > rem) {
                    broker_drop(b, "malformed MQTT PUBLISH packet id", 0);
                    return -1;
                }
                pid = (uint16_t)(((uint16_t)body[pos] << 8) | body[pos + 1]);
                pos += 2;
            }
            if (tlen < TOPIC_MAX) {
                char topic[TOPIC_MAX];
                memcpy(topic, body + 2, tlen);
                topic[tlen] = '\0';
                /* NUL-terminate payload safely in a temporary buffer if it sits at end of rx_buf */
                size_t plen = rem - pos;
                char *pl = malloc(plen + 1);
                if (pl) {
                    memcpy(pl, body + pos, plen);
                    pl[plen] = '\0';
                    handle_publish(b, topic, pl, plen);
                    free(pl);
                }
            }
            if (qos == 1) mqtt_send_puback(b, pid);
        } else if (type == 4) { /* PUBACK */
            if (rem != 2) {
                broker_drop(b, "malformed MQTT PUBACK", 0);
                return -1;
            }
        } else if (type == 9) { /* SUBACK */
            if (rem < 3) {
                broker_drop(b, "malformed MQTT SUBACK", 0);
                return -1;
            }
            for (uint32_t i = 2; i < rem; i++) {
                if (body[i] == 0x80) {
                    printf("[-] " ID ": broker %s:%d: subscription rejected\n", b->host, b->port);
                }
            }
        } else if (type == 13) { /* PINGRESP */
            if (rem != 0) {
                broker_drop(b, "malformed MQTT PINGRESP", 0);
                return -1;
            }
            b->ping_sent_at = 0;
        } else if (type == 0 || type > 14) {
            broker_drop(b, "invalid MQTT packet type", 0);
            return -1;
        }
        off += total;
    }
    if (off > 0) {
        b->rx_len -= off;
        if (b->rx_len > 0) memmove(b->rx_buf, b->rx_buf + off, b->rx_len);
    }
    return 0;
}

/* ---- Non-blocking TCP / BearSSL TLS I/O ---- */

static void tls_on_handshake_done(broker_t *b) {
    if (!b->x.expect[0] && b->x.got[0] && b->pin_path[0]) {
        if (plg_write_file(b->pin_path, b->x.got, 0644) == 0) {
            printf("[*] " ID ": pinned TLS key for %s:%d\n", b->host, b->port);
        }
    }
    b->st = BK_CONNECT;
    b->deadline = plg_mono_ms() + CONNACK_MS;
    if (mqtt_send_connect(b) != 0) {
        broker_drop(b, b->last_err[0] ? b->last_err : "MQTT CONNECT failed", 1);
    }
}

static int tls_pump(broker_t *b) {
    br_ssl_engine_context *eng = &b->sc.eng;
    int want_in = 0, want_out = 0;
    size_t len;
    for (;;) {
        unsigned st = br_ssl_engine_current_state(eng);
        if (st == BR_SSL_CLOSED) {
            int err = br_ssl_engine_last_error(eng);
            if (err == BR_ERR_X509_NOT_TRUSTED) {
                broker_drop(b, "TLS certificate key changed", 1);
            } else {
                broker_drop(b, "TLS connection failed", 0);
            }
            return -1;
        }
        if (st & BR_SSL_SENDREC) {
            if (!want_out) {
                unsigned char *buf = br_ssl_engine_sendrec_buf(eng, &len);
                ssize_t n = send(b->fd, buf, len, MSG_NOSIGNAL);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && errno == EAGAIN) {
                    want_out = 1;
                } else if (n <= 0) {
                    broker_drop(b, "broker closed connection", 0);
                    return -1;
                } else {
                    br_ssl_engine_sendrec_ack(eng, (size_t)n);
                    continue;
                }
            }
        }
        if (st & BR_SSL_RECVAPP) {
            unsigned char *buf = br_ssl_engine_recvapp_buf(eng, &len);
            size_t room = sizeof(b->rx_buf) - b->rx_len;
            if (room == 0) {
                broker_drop(b, "MQTT packet too large", 0);
                return -1;
            }
            size_t k = len < room ? len : room;
            memcpy(b->rx_buf + b->rx_len, buf, k);
            b->rx_len += k;
            br_ssl_engine_recvapp_ack(eng, k);
            if (mqtt_process_rx(b) != 0) return -1;
            continue;
        }
        if (st & BR_SSL_SENDAPP) {
            if (b->st == BK_TLS) {
                tls_on_handshake_done(b);
                if (b->st != BK_CONNECT) return -1;
                continue;
            }
            if (b->tx_off < b->tx_len) {
                unsigned char *buf = br_ssl_engine_sendapp_buf(eng, &len);
                size_t k = b->tx_len - b->tx_off;
                if (k > len) k = len;
                memcpy(buf, b->tx_buf + b->tx_off, k);
                br_ssl_engine_sendapp_ack(eng, k);
                b->tx_off += k;
                if (b->tx_off == b->tx_len) {
                    b->tx_off = b->tx_len = 0;
                    br_ssl_engine_flush(eng, 0);
                }
                continue;
            }
        }
        if ((st & BR_SSL_RECVREC) && !want_in) {
            unsigned char *buf = br_ssl_engine_recvrec_buf(eng, &len);
            ssize_t n = recv(b->fd, buf, len, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) {
                want_in = 1;
            } else if (n <= 0) {
                broker_drop(b, "broker closed connection", 0);
                return -1;
            } else {
                br_ssl_engine_recvrec_ack(eng, (size_t)n);
                continue;
            }
        }
        break;
    }
    b->poll_events = 0;
    if (want_in || (br_ssl_engine_current_state(eng) & BR_SSL_RECVREC)) b->poll_events |= POLLIN;
    if (want_out || (br_ssl_engine_current_state(eng) & BR_SSL_SENDREC) || b->tx_off < b->tx_len) b->poll_events |= POLLOUT;
    return 0;
}

static int net_flush(broker_t *b) {
    if (b->fd < 0) return -1;
    if (b->use_tls) return tls_pump(b);
    while (b->tx_off < b->tx_len) {
        ssize_t n = send(b->fd, b->tx_buf + b->tx_off, b->tx_len - b->tx_off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) {
            broker_drop(b, "broker closed connection", 0);
            return -1;
        }
        b->tx_off += (size_t)n;
    }
    if (b->tx_off == b->tx_len) b->tx_off = b->tx_len = 0;
    b->poll_events = (short)(POLLIN | (b->tx_off < b->tx_len ? POLLOUT : 0));
    return 0;
}

static void broker_dial(broker_t *b) {
    int r = lookup_ip(&b->look);
    if (r == 0) {
        b->st = BK_LOOKUP;
        return;
    }
    if (r < 0) {
        broker_drop(b, "broker hostname lookup failed", 0);
        return;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        broker_drop(b, "socket failed", 0);
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)b->port);
    sin.sin_addr = b->look.ip;
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(fd);
        broker_drop(b, "broker unreachable", 0);
        return;
    }
    b->fd = fd;
    b->st = BK_TCP;
    b->poll_events = POLLOUT;
    b->deadline = plg_mono_ms() + (b->is_pair ? PAIR_MS : CONNECT_MS);
}

static void broker_on_tcp_connected(broker_t *b) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(b->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) {
        broker_drop(b, "broker unreachable", 0);
        return;
    }
    lookup_stop(&b->look);
    if (b->use_tls) {
        if (!b->iobuf) b->iobuf = malloc(BR_SSL_BUFSIZE_BIDI);
        if (!b->iobuf) {
            broker_drop(b, "out of memory for TLS", 1);
            return;
        }
        make_pin_path(b->host, b->port, b->pin_path, sizeof(b->pin_path));
        memset(&b->x, 0, sizeof(b->x));
        b->x.vtable = &tls_x_vtable;
        plg_read_file(b->pin_path, b->x.expect, sizeof(b->x.expect));
        tls_client_init(&b->sc);
        br_ssl_engine_set_x509(&b->sc.eng, &b->x.vtable);
        br_ssl_engine_set_buffer(&b->sc.eng, b->iobuf, BR_SSL_BUFSIZE_BIDI, 1);
        br_ssl_client_reset(&b->sc, NULL, 0);
        b->st = BK_TLS;
        b->deadline = plg_mono_ms() + (b->is_pair ? PAIR_MS : CONNECT_MS);
        tls_pump(b);
    } else {
        b->st = BK_CONNECT;
        b->deadline = plg_mono_ms() + (b->is_pair ? PAIR_MS : CONNACK_MS);
        if (mqtt_send_connect(b) != 0) {
            broker_drop(b, b->last_err[0] ? b->last_err : "MQTT CONNECT failed", 1);
            return;
        }
        net_flush(b);
    }
}

static void broker_step(broker_t *b, short revents) {
    if (!b->used) return;
    uint64_t now = plg_mono_ms();
    if (b->st == BK_OFF) {
        if (b->is_pair) return;
        if (b->qlen && now - b->q[0].at >= JOB_TTL_MS) {
            broker_drop(b, b->last_err[0] ? b->last_err : "broker unreachable", 1);
        }
        if (now >= b->retry_at) broker_dial(b);
    } else if (b->st == BK_LOOKUP) {
        if (lookup_step(&b->look, revents)) broker_dial(b);
    } else if (b->st == BK_TCP) {
        if (revents) broker_on_tcp_connected(b);
        else if (now >= b->deadline) broker_drop(b, "broker connect timeout", 0);
    } else if (b->st == BK_TLS) {
        if (revents || (br_ssl_engine_current_state(&b->sc.eng) & (BR_SSL_SENDREC | BR_SSL_SENDAPP | BR_SSL_RECVAPP))) {
            tls_pump(b);
        }
        if (b->st == BK_TLS && now >= b->deadline) broker_drop(b, "TLS handshake timeout", 0);
    } else if (b->st == BK_CONNECT || b->st == BK_READY) {
        if (b->use_tls) {
            if (revents || b->tx_off < b->tx_len) tls_pump(b);
        } else {
            if (revents & POLLIN) {
                for (;;) {
                    size_t room = sizeof(b->rx_buf) - b->rx_len;
                    if (!room) { broker_drop(b, "MQTT packet too large", 0); break; }
                    ssize_t n = recv(b->fd, b->rx_buf + b->rx_len, room, 0);
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && errno == EAGAIN) break;
                    if (n <= 0) { broker_drop(b, "broker closed connection", 0); break; }
                    b->rx_len += (size_t)n;
                    if (mqtt_process_rx(b) != 0) break;
                }
            }
            if (b->st >= BK_CONNECT && (revents & (POLLERR | POLLHUP)) && !(revents & POLLIN)) {
                broker_drop(b, "broker closed connection", 0);
            }
            if (b->st >= BK_CONNECT && b->tx_off < b->tx_len) net_flush(b);
        }
        if (b->is_pair && b->pair_done) {
            pair_flush_disconnect(b);
            broker_close_sock(b);
            b->st = BK_OFF;
            b->pair_done = 0;
            pair_finish(1, "Connected to MQTT broker");
            return;
        }
        now = plg_mono_ms();
        if (b->st == BK_CONNECT && now >= b->deadline) {
            broker_drop(b, "MQTT CONNACK timeout", 0);
        }
        if (b->st == BK_READY) {
            if (b->ping_sent_at && now - b->ping_sent_at >= PING_WAIT_MS) {
                broker_drop(b, "MQTT ping timeout", 0);
            } else if (!b->ping_sent_at && now - b->last_rx_ms >= PING_MS && now - b->last_tx_ms >= PING_MS) {
                if (mqtt_send_pingreq(b) == 0) {
                    b->ping_sent_at = now;
                    net_flush(b);
                }
            } else if (b->tx_off < b->tx_len) {
                net_flush(b);
            }
            broker_flush_queue(b);
            if (b->st == BK_READY && b->tx_off < b->tx_len) net_flush(b);
        }
    }

    now = plg_mono_ms();
    if (!b->used) return;
    if (b->st == BK_OFF && !b->is_pair) due(b->retry_at);
    else if (b->st == BK_LOOKUP) due(lookup_due(&b->look));
    else if (b->st == BK_TCP || b->st == BK_TLS || b->st == BK_CONNECT) due(b->deadline);
    else if (b->st == BK_READY) {
        if (b->ping_sent_at) due(b->ping_sent_at + PING_WAIT_MS);
        else {
            uint64_t pt = (b->last_rx_ms > b->last_tx_ms ? b->last_rx_ms : b->last_tx_ms) + PING_MS;
            due(pt);
        }
    }
    if (b->qlen) due(b->q[0].at + JOB_TTL_MS);
}

/* ---- Config parsing, broker sharing, device lifecycle ---- */

static void parse_cfg(const char *cfg, dev_cfg_t *c) {
    memset(c, 0, sizeof(*c));
    json_get_str(cfg, "host", c->host, sizeof(c->host));
    if (!c->host[0]) json_get_str(cfg, "ip_address", c->host, sizeof(c->host));
    c->port = (int)json_get_long(cfg, "port", 1883, 1, 65535);
    c->use_tls = json_get_bool(cfg, "use_tls", 0) || c->port == 8883;
    json_get_str(cfg, "username", c->username, sizeof(c->username));
    json_get_str(cfg, "password", c->password, sizeof(c->password));
    json_get_str(cfg, "base_topic", c->base_topic, sizeof(c->base_topic));
    if (!c->base_topic[0]) strcpy(c->base_topic, "zigbee2mqtt");
    strip_trailing_slash(c->base_topic);
    if (!c->base_topic[0]) strcpy(c->base_topic, "zigbee2mqtt");
    json_get_str(cfg, "friendly_name", c->friendly_name, sizeof(c->friendly_name));
    c->brightness_step = (int)json_get_long(cfg, "brightness_step", 10, 1, 100);
    double tr = 0;
    if (json_get_double(cfg, "transition", &tr) && tr > 0 && tr <= 3600) c->transition = tr;
}

static int broker_for(const dev_cfg_t *c) {
    for (int i = 0; i < BROKERS; i++) {
        broker_t *b = &s_brokers[i];
        if (!b->used) continue;
        if (b->port == c->port && b->use_tls == c->use_tls &&
            strcmp(b->host, c->host) == 0 &&
            strcmp(b->username, c->username) == 0 &&
            strcmp(b->password, c->password) == 0) {
            return i;
        }
    }
    for (int i = 0; i < BROKERS; i++) {
        if (s_brokers[i].used) continue;
        broker_t *b = &s_brokers[i];
        memset(b, 0, sizeof(*b));
        b->used = 1;
        b->fd = -1;
        snprintf(b->host, sizeof(b->host), "%s", c->host);
        snprintf(b->look.host, sizeof(b->look.host), "%s", c->host);
        b->port = c->port;
        b->use_tls = c->use_tls;
        snprintf(b->username, sizeof(b->username), "%s", c->username);
        snprintf(b->password, sizeof(b->password), "%s", c->password);
        make_client_id(b->client_id, sizeof(b->client_id));
        b->retry_ms = RETRY_MS;
        b->retry_at = plg_mono_ms();
        return i;
    }
    return -1;
}

static void broker_release(int bi) {
    if (bi < 0 || bi >= BROKERS || !s_brokers[bi].used) return;
    if (--s_brokers[bi].refs <= 0) broker_free(&s_brokers[bi]);
}

static void dev_forget(device_t *d) {
    if (!d->used) return;
    broker_release(d->broker);
    memset(d, 0, sizeof(*d));
    d->broker = -1;
    changed();
}

static device_t *dev_for(const char *id, const dev_cfg_t *cfg) {
    device_t *d = NULL;
    for (int i = 0; i < DEVICES; i++) {
        if (s_devs[i].used && strcmp(s_devs[i].id, id) == 0) { d = &s_devs[i]; break; }
    }
    int report = 0;
    if (d) {
        int same_broker = (d->cfg.port == cfg->port && d->cfg.use_tls == cfg->use_tls &&
                           strcmp(d->cfg.host, cfg->host) == 0 &&
                           strcmp(d->cfg.username, cfg->username) == 0 &&
                           strcmp(d->cfg.password, cfg->password) == 0);
        int same_topic = (strcmp(d->cfg.base_topic, cfg->base_topic) == 0 &&
                          strcmp(d->cfg.friendly_name, cfg->friendly_name) == 0);
        if (same_broker && same_topic) {
            d->cfg = *cfg;
            return d;
        }
        report = d->report;
        dev_forget(d);
        d = NULL;
        for (int i = 0; i < DEVICES; i++) if (!s_devs[i].used) { d = &s_devs[i]; break; }
        if (!d) return NULL;
    } else {
        for (int i = 0; i < DEVICES; i++) if (!s_devs[i].used) { d = &s_devs[i]; break; }
        if (!d) return NULL;
    }
    int bi = broker_for(cfg);
    if (bi < 0) return NULL;
    memset(d, 0, sizeof(*d));
    d->used = 1;
    d->report = report;
    d->broker = bi;
    d->bridge_online = -1;
    d->last_avail = -1;
    d->last_power = -1;
    d->added = plg_mono_ms();
    snprintf(d->id, sizeof(d->id), "%s", id);
    d->cfg = *cfg;
    s_brokers[bi].refs++;
    if (s_brokers[bi].st == BK_READY) {
        broker_subscribe_device(&s_brokers[bi], d);
        net_flush(&s_brokers[bi]);
    }
    changed();
    return d;
}

static void on_device(const char *dev, const char *cfg_json) {
    char plugin[32], id[64], src[32];
    json_get_str(dev, "plugin", plugin, sizeof(plugin));
    json_get_str(dev, "id", id, sizeof(id));
    if (strcmp(plugin, ID) != 0) {
        if (strstr(dev, "\"plugins\":{")) {
            for (int i = 0; i < DEVICES; i++) {
                if (s_devs[i].used && strcmp(s_devs[i].id, id) == 0 &&
                    plg_mono_ms() - s_devs[i].pushed_at < IDLE_MS) {
                    s_seen_mask |= (1ULL << i);
                    s_devs[i].report = 0;
                }
            }
        }
        return;
    }
    if (!id[0]) return;
    dev_cfg_t cfg;
    parse_cfg(cfg_json, &cfg);
    if (!cfg.host[0] || !cfg.friendly_name[0]) return;
    device_t *d = dev_for(id, &cfg);
    if (!d) { s_left = 1; return; }
    s_seen_mask |= (1ULL << (d - s_devs));
    json_get_str(dev, "stateSource", src, sizeof(src));
    int report = (strcmp(src, "plugin") == 0);
    if (report != d->report) changed();
    d->report = report;
}

static void listed(void) {
    int gone = 0;
    s_listed = 1;
    for (int i = 0; i < DEVICES; i++) {
        if (s_devs[i].used && !((s_seen_mask >> i) & 1ULL) && s_devs[i].added < s_list_at) {
            dev_forget(&s_devs[i]);
            gone = 1;
        }
    }
    if ((s_left && gone) || s_inv_again) {
        s_list_at = 0;
        s_inv_again = 0;
    }
}

/* ---- State reporting (hub_devices.h) ---- */

static void report_state(void) {
    int any = 0;
    for (int i = 0; i < DEVICES; i++) {
        device_t *d = &s_devs[i];
        if (!d->used || !d->report) continue;
        broker_t *b = &s_brokers[d->broker];
        int avail = (b->st == BK_READY && d->bridge_online != 0);
        const char *power = (avail && d->has_power) ? (d->power_on ? "on" : "off") : "unknown";
        hub_state_t st = {
            .id = d->id,
            .available = avail,
            .power = power,
            .volume = -1,
            .muted = -1,
            .playing = NULL,
            .app = NULL,
        };
        hub_state_add(&st);
        d->last_avail = avail;
        d->last_power = d->has_power ? d->power_on : -1;
        any = 1;
    }
    if (any) hub_state_send(s_fd, ID);
}

/* ---- Command payload building ---- */

static int append_transition(char *buf, size_t sz, size_t pos, double t) {
    if (t <= 0) return snprintf(buf + pos, sz - pos, "}");
    long r = round_to_long(t);
    double diff = t - (double)r;
    if (diff < 0) diff = -diff;
    if (diff < 0.001) return snprintf(buf + pos, sz - pos, ",\"transition\":%ld}", r);
    return snprintf(buf + pos, sz - pos, ",\"transition\":%.2f}", t);
}

static const char *build_payload(device_t *d, const char *buf, const plg_msg_t *m, char *out, size_t sz) {
    const char *c = m->command;
    double tr = d->cfg.transition;
    int n = 0;
    out[0] = '\0';

    if (plg_streq(c, "PowerOn")) {
        n = snprintf(out, sz, "{\"state\":\"ON\"");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        d->has_power = 1; d->power_on = 1;
        return NULL;
    }
    if (plg_streq(c, "PowerOff")) {
        n = snprintf(out, sz, "{\"state\":\"OFF\"");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        d->has_power = 1; d->power_on = 0;
        return NULL;
    }
    if (plg_streq(c, "PowerToggle")) {
        n = snprintf(out, sz, "{\"state\":\"TOGGLE\"");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "Brightness")) {
        double delta = 0, val = 0;
        int pct;
        if (json_get_double(buf, "by", &delta)) {
            int cur = d->has_bri ? (int)((d->brightness * 100 + 127) / 254) : 0;
            pct = cur + (int)round_to_long(delta);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
        } else if (json_get_double(buf, "value", &val) && val >= 0 && val <= 100) {
            pct = (int)round_to_long(val);
        } else {
            return "Brightness needs value 0..100 or by delta";
        }
        if (pct == 0) {
            n = snprintf(out, sz, "{\"state\":\"OFF\"");
            d->has_power = 1; d->power_on = 0;
        } else {
            int bri = (pct * 254 + 50) / 100;
            if (bri < 1) bri = 1;
            if (bri > 254) bri = 254;
            n = snprintf(out, sz, "{\"state\":\"ON\",\"brightness\":%d", bri);
            d->has_power = 1; d->power_on = 1;
            d->has_bri = 1; d->brightness = bri;
        }
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "BrightnessUp") || plg_streq(c, "BrightnessDown")) {
        int step = (d->cfg.brightness_step * 254 + 50) / 100;
        if (step < 1) step = 1;
        if (plg_streq(c, "BrightnessDown")) step = -step;
        n = snprintf(out, sz, "{\"brightness_step\":%d", step);
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        if (d->has_bri) {
            int nb = d->brightness + step;
            d->brightness = nb < 0 ? 0 : nb > 254 ? 254 : nb;
        }
        return NULL;
    }
    if (plg_streq(c, "White")) {
        double delta = 0, val = 0;
        int kelvin;
        if (json_get_double(buf, "by", &delta)) {
            int cur_k = (d->has_ct && d->color_temp > 0) ? (1000000 + d->color_temp / 2) / d->color_temp : 4000;
            kelvin = cur_k + (int)round_to_long(delta);
            if (kelvin < 2000) kelvin = 2000;
            if (kelvin > 6500) kelvin = 6500;
        } else if (json_get_double(buf, "value", &val) && val >= 2000 && val <= 6500) {
            kelvin = (int)round_to_long(val);
        } else {
            return "White needs value 2000..6500 or by delta";
        }
        int mireds = (1000000 + kelvin / 2) / kelvin;
        if (mireds < 153) mireds = 153;
        if (mireds > 500) mireds = 500;
        n = snprintf(out, sz, "{\"state\":\"ON\",\"color_temp\":%d", mireds);
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        d->has_power = 1; d->power_on = 1;
        d->has_ct = 1; d->color_temp = mireds;
        return NULL;
    }
    if (plg_streq(c, "Color")) {
        double val = 0;
        if (!json_get_double(buf, "value", &val) || val < 0 || val > 360) {
            return "Color needs value 0..360";
        }
        int deg = (int)round_to_long(val);
        n = snprintf(out, sz, "{\"state\":\"ON\",\"color\":{\"hue\":%d,\"saturation\":100}", deg);
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        d->has_power = 1; d->power_on = 1;
        d->has_hue = 1; d->hue = deg;
        return NULL;
    }
    if (plg_streq(c, "BrightnessMin")) {
        n = snprintf(out, sz, "{\"state\":\"ON\",\"brightness\":1");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "BrightnessMax")) {
        n = snprintf(out, sz, "{\"state\":\"ON\",\"brightness\":254");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "ColorTempWarm")) {
        n = snprintf(out, sz, "{\"state\":\"ON\",\"color_temp\":370");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "ColorTempNeutral")) {
        n = snprintf(out, sz, "{\"state\":\"ON\",\"color_temp\":250");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "ColorTempCool")) {
        n = snprintf(out, sz, "{\"state\":\"ON\",\"color_temp\":153");
        if (n > 0 && (size_t)n < sz) append_transition(out, sz, (size_t)n, tr);
        return NULL;
    }
    if (plg_streq(c, "Blink")) {
        snprintf(out, sz, "{\"effect\":\"blink\"}");
        return NULL;
    }
    if (plg_streq(c, "Breathe")) {
        snprintf(out, sz, "{\"effect\":\"breathe\"}");
        return NULL;
    }
    if (plg_streq(c, "Open")) {
        snprintf(out, sz, "{\"state\":\"OPEN\"}");
        return NULL;
    }
    if (plg_streq(c, "Close")) {
        snprintf(out, sz, "{\"state\":\"CLOSE\"}");
        return NULL;
    }
    if (plg_streq(c, "StopCover")) {
        snprintf(out, sz, "{\"state\":\"STOP\"}");
        return NULL;
    }
    return "unknown command";
}

/* ---- Pairing & Hub datagram dispatch ---- */

static void start_pair(const char *cfg_json, const char *fallback_host) {
    if (s_pair_b.used) broker_free(&s_pair_b);
    dev_cfg_t cfg;
    parse_cfg(cfg_json, &cfg);
    if (!cfg.host[0] && fallback_host && fallback_host[0]) {
        snprintf(cfg.host, sizeof(cfg.host), "%s", fallback_host);
    }
    if (!cfg.host[0]) {
        plg_status(ID, 0, "start_pair", "error", "Broker host is required", "");
        return;
    }
    if (cfg.password[0] && !cfg.username[0]) {
        plg_status(ID, 0, "start_pair", "error", "Username is required when password is set", "");
        return;
    }
    memset(&s_pair_b, 0, sizeof(s_pair_b));
    s_pair_b.used = 1;
    s_pair_b.is_pair = 1;
    s_pair_b.fd = -1;
    snprintf(s_pair_b.host, sizeof(s_pair_b.host), "%s", cfg.host);
    snprintf(s_pair_b.look.host, sizeof(s_pair_b.look.host), "%s", cfg.host);
    s_pair_b.port = cfg.port;
    s_pair_b.use_tls = cfg.use_tls;
    snprintf(s_pair_b.username, sizeof(s_pair_b.username), "%s", cfg.username);
    snprintf(s_pair_b.password, sizeof(s_pair_b.password), "%s", cfg.password);
    make_client_id(s_pair_b.client_id, sizeof(s_pair_b.client_id));
    s_pair_b.retry_ms = PAIR_MS;
    snprintf(s_pair_host, sizeof(s_pair_host), "%s", cfg.host);
    s_pair_port = cfg.port;
    s_pair_tls = cfg.use_tls;
    s_pair_active = 1;
    printf("[*] " ID ": testing MQTT broker %s:%d%s\n", cfg.host, cfg.port, cfg.use_tls ? " (TLS)" : "");
    broker_dial(&s_pair_b);
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            s_list_at = 0;
            s_inv_again = 1;
        }
        return;
    }
    static plg_msg_t m;
    plg_parse(buf, &m);
    const char *cfg_json = json_top_val(buf, "config");
    if (!cfg_json) cfg_json = buf;

    if (plg_streq(m.action, "start_pair")) {
        start_pair(cfg_json, m.host);
        return;
    }

    int is_step = plg_streq(m.command, "BrightnessUp") || plg_streq(m.command, "BrightnessDown");
    if (m.is_release) {
        for (int i = 0; i < DEVICES; i++) {
            if (s_devs[i].used && strcmp(s_devs[i].id, m.device_id) == 0) s_devs[i].hold_deadline = 0;
        }
        plg_reply(s_fd, &m, 1, NULL);
        return;
    }
    if (m.stale) {
        plg_reply(s_fd, &m, 0, "repeat timed out");
        return;
    }
    if (m.is_repeat && !is_step) {
        plg_reply(s_fd, &m, 1, NULL);
        return;
    }

    dev_cfg_t cfg;
    parse_cfg(cfg_json, &cfg);
    if (!cfg.host[0] || !cfg.friendly_name[0] || !m.device_id[0]) {
        plg_reply(s_fd, &m, 0, "host and friendly_name are required");
        return;
    }
    if (cfg.password[0] && !cfg.username[0]) {
        plg_reply(s_fd, &m, 0, "username is required when password is set");
        return;
    }

    device_t *d = dev_for(m.device_id, &cfg);
    if (!d) {
        plg_reply(s_fd, &m, 0, "too many brokers or devices");
        return;
    }
    uint64_t now = plg_mono_ms();
    d->pushed_at = now;
    if (is_step) {
        if (m.is_repeat && d->hold_deadline && now > d->hold_deadline) {
            d->hold_deadline = 0;
            plg_reply(s_fd, &m, 1, NULL);
            return;
        }
        d->hold_deadline = now + PLG_HOLD_DEADLINE_MS;
    }

    char payload[PAYLOAD_MAX];
    const char *why = build_payload(d, buf, &m, payload, sizeof(payload));
    if (why) {
        plg_reply(s_fd, &m, 0, why);
        return;
    }

    char topic[TOPIC_MAX];
    int tn = snprintf(topic, sizeof(topic), "%s/%s/set", d->cfg.base_topic, d->cfg.friendly_name);
    if (tn <= 0 || (size_t)tn >= sizeof(topic)) {
        plg_reply(s_fd, &m, 0, "MQTT topic too long");
        return;
    }

    if (d->added >= s_list_at) s_list_at = 0;
    broker_t *b = &s_brokers[d->broker];
    if (b->st == BK_READY) {
        if (mqtt_send_publish(b, topic, payload) != 0) {
            plg_reply(s_fd, &m, 0, "MQTT send buffer full");
            return;
        }
        net_flush(b);
        plg_reply(s_fd, &m, 1, NULL);
        return;
    }
    if (b->qlen >= QUEUE_LEN) {
        plg_reply(s_fd, &m, 0, "too many commands queued");
        return;
    }
    job_t *j = &b->q[b->qlen++];
    j->used = 1;
    snprintf(j->id, sizeof(j->id), "%s", m.id);
    snprintf(j->topic, sizeof(j->topic), "%s", topic);
    snprintf(j->payload, sizeof(j->payload), "%s", payload);
    j->at = now;
    j->broker_idx = d->broker;
    if (b->st == BK_OFF && b->retry_at > now + SOON_MS) {
        b->retry_at = b->tried_at + SOON_MS;
        if (b->retry_at < now) b->retry_at = now;
    }
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    static inv_t inv = { .fd = -1 };
    uint64_t last_report = 0;
    for (int i = 0; i < BROKERS; i++) s_brokers[i].fd = -1;
    for (int i = 0; i < DEVICES; i++) s_devs[i].broker = -1;
    s_pair_b.fd = -1;

    s_fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_fd < 0) return 1;

    /* 0: Hub sock, 1: inv, 2: pair broker, 3..3+BROKERS-1: brokers */
    struct pollfd p[3 + BROKERS];
    memset(p, 0, sizeof(p));
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        s_due = now + 1000;

        if (inv.fd < 0 && (now >= inv.next || !s_list_at)) {
            inv_start(&inv);
            s_seen_mask = 0;
            s_left = 0;
            s_inv_again = 0;
            s_list_at = now ? now : 1;
        }
        if (inv.fd >= 0) due(inv.deadline);

        for (int i = 0; i < BROKERS; i++) {
            if (s_brokers[i].used) broker_step(&s_brokers[i], p[3 + i].revents);
        }
        if (s_pair_b.used) broker_step(&s_pair_b, p[2].revents);

        now = plg_mono_ms();
        if (s_listed) {
            uint64_t at = s_dirty ? s_dirty_at + GATHER_MS : last_report + HEARTBEAT_MS;
            if (at < last_report + REPORT_GAP_MS) at = last_report + REPORT_GAP_MS;
            if (now >= at) {
                report_state();
                s_dirty = 0;
                last_report = now;
            } else {
                due(at);
            }
        }

        p[0] = (struct pollfd){ .fd = s_fd, .events = POLLIN };
        p[1] = (struct pollfd){ .fd = inv.fd, .events = inv.sent ? POLLIN : POLLOUT };
        if (s_pair_b.used) {
            int fd = s_pair_b.st == BK_LOOKUP ? lookup_fd(&s_pair_b.look) : s_pair_b.fd;
            short ev = s_pair_b.st == BK_LOOKUP ? POLLIN : s_pair_b.poll_events;
            p[2] = (struct pollfd){ .fd = fd, .events = ev };
        } else {
            p[2] = (struct pollfd){ .fd = -1, .events = 0 };
        }
        for (int i = 0; i < BROKERS; i++) {
            broker_t *b = &s_brokers[i];
            if (!b->used) { p[3 + i] = (struct pollfd){ .fd = -1, .events = 0 }; continue; }
            int fd = b->st == BK_LOOKUP ? lookup_fd(&b->look) : b->fd;
            short ev = b->st == BK_LOOKUP ? POLLIN : b->poll_events;
            p[3 + i] = (struct pollfd){ .fd = fd, .events = ev };
        }

        now = plg_mono_ms();
        int timeout = s_due > now ? (int)(s_due - now) : 0;
        if (timeout > 1000) timeout = 1000;
        int r = poll(p, 3 + BROKERS, timeout);
        if (r < 0 && errno != EINTR) break;
        if (r < 0) {
            for (int i = 0; i < 3 + BROKERS; i++) p[i].revents = 0;
        }
        if (inv.fd >= 0 && inv_step(&inv, p[1].revents, on_device)) listed();
        if ((p[0].revents & POLLIN) && plg_recv(s_fd, buf, sizeof(buf), 0) > 0) handle(buf);
    }

    if (s_pair_b.used) broker_free(&s_pair_b);
    for (int i = 0; i < BROKERS; i++) {
        if (s_brokers[i].used) broker_free(&s_brokers[i]);
    }
    if (inv.fd >= 0) close(inv.fd);
    close(s_fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
