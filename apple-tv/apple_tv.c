/* Apple TV Companion Link plugin daemon for Harmony-NG.
 *
 * Implements Apple's Companion Link protocol (_companion-link._tcp) over TCP using:
 * - mDNS (_companion-link._tcp.local.) automatic port discovery (or explicit port override)
 * - 4-digit PIN Pair-Setup (SRP-6a + Ed25519 + ChaCha20-Poly1305)
 * - Per-host Pair-Verify encrypted OPACK sessions (X25519 + Ed25519 + ChaCha20-Poly1305)
 * - Remote buttons with press/release holds, app/URL launch, PowerOn/Off/Toggle, and WoL fallback
 *
 * Protocol attribution: Based on pyatv documentation (https://pyatv.dev/documentation/, MIT License).
 * This is an independent C implementation; no upstream code is copied. */
#include "plugin.h"
#include "events.h"
#include "hub_devices.h"
#include "wol.h"
#include "atv_crypto.h"
#include "atv_srp.h"
#include "atv_proto.h"
#include <sys/ioctl.h>

#define ID "apple-tv"
#define COMPANION_LINK_NAME "harmony-ng"
#define MAX_LIVE 4               /* Apple TVs whose power is followed */
#define MAX_SESSIONS (MAX_LIVE + 1) /* one more, for the keys of an Apple TV that is not followed */
#define MAX_PORT_CACHE 8
#define CONNECT_BACKOFF_MS 3000
#define MDNS_RETRIES 3
#define PAIR_TIMEOUT_MS 120000
#define RX_TIMEOUT_MS 2500
#define OPTIONAL_TIMEOUT_MS 1000 /* for the answer to a message that an Apple TV may not know */
#define BODY_TIMEOUT_MS 1000     /* for the rest of a message of which the header is in */
#define RX_FRAME_MAX 4096        /* longest message that is read; a longer one is discarded */
#define SKIP_FRAME_MAX 1048576   /* longest message that is discarded: beyond it the session closes */
#define SKIP_TIMEOUT_MS 5000     /* to receive all of a message that is discarded */

static const char *s_data_dir = NULL;
static int s_debug = 0;

/* While this is set (plg_mono_ms()), nothing waits for the network longer than until then: a whole
 * command, or a connection made in the background, has a limit and not only each of its steps. */
static uint64_t s_io_until = 0;
#define COMMAND_LIMIT_MS 12500

static uint64_t io_deadline(int timeout_ms) {
    uint64_t t = plg_mono_ms() + (uint64_t)timeout_ms;
    return s_io_until && s_io_until < t ? s_io_until : t;
}

static int io_left(int timeout_ms) {
    uint64_t t = io_deadline(timeout_ms), now = plg_mono_ms();
    return t > now ? (int)(t - now) : 1; /* 0 would be no limit for a socket */
}

/* =========================================================================
 * Hex & Credential Storage (per-host)
 * ========================================================================= */
typedef struct {
    char client_id[40];
    uint8_t client_ltsk[32];
    uint8_t client_ltpk[32];
    char atv_id[64];
    uint8_t atv_ltpk[32];
} atv_cred_t;

static void hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = hx[(in[i] >> 4) & 0xF];
        out[2 * i + 1] = hx[in[i] & 0xF];
    }
    out[2 * len] = '\0';
}

static int hex_decode(const char *hex, uint8_t *out, size_t len) {
    if (!hex || strlen(hex) != len * 2) return -1;
    for (size_t i = 0; i < len; i++) {
        int hi = plg_hex_nibble(hex[2 * i]);
        int lo = plg_hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void sanitize_host(const char *host, char *out, size_t out_sz) {
    size_t i = 0;
    for (; host && host[i] && i + 1 < out_sz; i++) {
        char c = host[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out[i] = c;
        } else {
            out[i] = '_';
        }
    }
    out[i] = '\0';
}

static void cred_path_for(const char *host, char *out, size_t sz) {
    char safe[80];
    sanitize_host(host, safe, sizeof(safe));
    snprintf(out, sz, "%s/cred-%s", s_data_dir, safe);
}

static int cred_load(const char *host, atv_cred_t *c) {
    char path[256], buf[1024];
    cred_path_for(host, path, sizeof(path));
    if (plg_read_file(path, buf, sizeof(buf)) < 0) return -1;
    memset(c, 0, sizeof(*c));
    char sk_hex[80] = {0}, pk_hex[80] = {0}, ap_hex[80] = {0};
    plg_json_str(buf, "client_id", c->client_id, sizeof(c->client_id));
    plg_json_str(buf, "client_ltsk", sk_hex, sizeof(sk_hex));
    plg_json_str(buf, "client_ltpk", pk_hex, sizeof(pk_hex));
    plg_json_str(buf, "atv_id", c->atv_id, sizeof(c->atv_id));
    plg_json_str(buf, "atv_ltpk", ap_hex, sizeof(ap_hex));
    if (!c->client_id[0] || !c->atv_id[0]) return -1;
    if (hex_decode(sk_hex, c->client_ltsk, 32) != 0) return -1;
    if (hex_decode(pk_hex, c->client_ltpk, 32) != 0) return -1;
    if (hex_decode(ap_hex, c->atv_ltpk, 32) != 0) return -1;
    return 0;
}

static int cred_save(const char *host, const atv_cred_t *c) {
    char path[256], sk_hex[65], pk_hex[65], ap_hex[65], cid_esc[96], aid_esc[128], json[768];
    cred_path_for(host, path, sizeof(path));
    hex_encode(c->client_ltsk, 32, sk_hex);
    hex_encode(c->client_ltpk, 32, pk_hex);
    hex_encode(c->atv_ltpk, 32, ap_hex);
    plg_json_escape(c->client_id, cid_esc, sizeof(cid_esc));
    plg_json_escape(c->atv_id, aid_esc, sizeof(aid_esc));
    snprintf(json, sizeof(json),
             "{\"client_id\":\"%s\",\"client_ltsk\":\"%s\",\"client_ltpk\":\"%s\","
             "\"atv_id\":\"%s\",\"atv_ltpk\":\"%s\"}\n",
             cid_esc, sk_hex, pk_hex, aid_esc, ap_hex);
    return plg_write_file(path, json, 0600);
}

static void make_uuid_str(char out[40]) {
    uint8_t r[16];
    if (plg_random(r, sizeof(r)) != 0) memset(r, 0x42, sizeof(r));
    r[6] = (uint8_t)((r[6] & 0x0F) | 0x40);
    r[8] = (uint8_t)((r[8] & 0x3F) | 0x80);
    snprintf(out, 40,
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7],
             r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

/* =========================================================================
 * Port Cache (in-memory, zero flash wear)
 * ========================================================================= */
static struct {
    char host[64];
    int port;
} s_port_cache[MAX_PORT_CACHE];

static int port_cache_get(const char *host) {
    for (int i = 0; i < MAX_PORT_CACHE; i++) {
        if (s_port_cache[i].host[0] && plg_streq(s_port_cache[i].host, host)) {
            return s_port_cache[i].port;
        }
    }
    return 0;
}

static void port_cache_set(const char *host, int port) {
    int slot = -1;
    for (int i = 0; i < MAX_PORT_CACHE; i++) {
        if (s_port_cache[i].host[0] && plg_streq(s_port_cache[i].host, host)) {
            s_port_cache[i].port = port;
            return;
        }
        if (!s_port_cache[i].host[0] && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    snprintf(s_port_cache[slot].host, sizeof(s_port_cache[slot].host), "%s", host);
    s_port_cache[slot].port = port;
}

static int resolve_target_port(const char *host, int cfg_port, int force_mdns) {
    if (cfg_port > 0) return cfg_port;
    if (!force_mdns) {
        int cached = port_cache_get(host);
        if (cached > 0) return cached;
    }
    int discovered = atv_mdns_discover_port(host, 1200, MDNS_RETRIES, s_io_until, s_debug, ID);
    if (discovered > 0) {
        port_cache_set(host, discovered);
        if (s_debug) printf("[d] %s: mDNS discovered %s:%d\n", ID, host, discovered);
    }
    return discovered;
}

/* =========================================================================
 * Companion Framing I/O
 * ========================================================================= */
static int recv_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    uint64_t deadline = io_deadline(timeout_ms);
    while (got < len) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) return -1;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) return -1;
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int frame_send(int fd, uint8_t ftype, const uint8_t *payload, size_t len) {
    if (len > 0xFFFFFFU) return -1;
    uint8_t hdr[4] = {
        ftype,
        (uint8_t)((len >> 16) & 0xFFU),
        (uint8_t)((len >> 8) & 0xFFU),
        (uint8_t)(len & 0xFFU)
    };
    if (plg_send_all(fd, hdr, 4) != 0) return -1;
    if (len > 0 && plg_send_all(fd, payload, len) != 0) return -1;
    return 0;
}

static int frame_recv(int fd, uint8_t *ftype, uint8_t *buf, size_t buf_sz, size_t *out_len, int timeout_ms) {
    uint8_t hdr[4];
    uint32_t len = 0;
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;

    while (plg_mono_ms() < deadline) {
        if (recv_exact(fd, hdr, 4, (int)(deadline - plg_mono_ms())) != 0) return -1;
        len = ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];

        if (hdr[0] == ATV_FRAME_NOOP && len == 0) continue; /* keepalive noop */
        if (len > buf_sz) return -1;
        if (len > 0 && recv_exact(fd, buf, len, (int)(deadline - plg_mono_ms())) != 0) return -1;

        *ftype = hdr[0];
        *out_len = len;
        return 0;
    }

    return -1; /* timeout */
}

/* Companion Link uses a 12-byte little-endian counter nonce (pyatv: Chacha20Cipher
 * nonce_length=12), so the counter occupies the first bytes, not the last 8. */
static void nonce_from_u64(uint8_t out[12], uint64_t ctr) {
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)((ctr >> (8 * i)) & 0xFFU);
    memset(out + 8, 0, 4);
}

static void nonce_from_str(uint8_t out[12], const char *tag8) {
    memset(out, 0, 4);
    memcpy(out + 4, tag8, 8);
}

/* =========================================================================
 * Active Sessions (Pair-Verify + E_OPACK)
 * ========================================================================= */
typedef struct {
    int used;
    char host[64];
    int port;
    int fd;
    uint64_t last_use_ms;
    uint64_t fail_until_ms;
    uint32_t next_xid;
    uint32_t local_sid;
    uint64_t combined_sid;
    uint8_t tx_key[32];
    uint8_t rx_key[32];
    uint64_t tx_ctr;
    uint64_t rx_ctr;
    uint32_t skip_left;    /* bytes still to come of a message that is discarded */
    uint64_t skip_until_ms;
    atv_hid_cmd_t held_cmd;
    uint64_t held_last_ms;
    atv_hid_cmd_t last_power; /* the last HID_WAKE or HID_SLEEP it acknowledged; kept when the session closes */

    /* What the Apple TV says about its power, in this session */
    uint64_t rx_ms;        /* when something came in last */
    int power;             /* TVSystemStatus: 1 asleep, 2 screensaver, 3 awake, 4 idle; 0 not known, -1 not heard yet */
    uint32_t heard;        /* a new number each time it says so; kept when the session closes */
    uint32_t ask_xid;      /* the request that asks for it, 0: none */

    /* Of an Apple TV that is followed (live). Its slot is never given to another one. */
    int cfg_port;
    uint8_t live, fresh;   /* fresh: a new session, not asked and subscribed yet */
    uint8_t was_up, tries;
    uint8_t given_up;      /* not paired, or it refused the pairing: no attempts until a new pairing */
    uint8_t hold_on, hold_asked;
    int8_t state;          /* as power, but it outlives a short loss; 0: not known */
    int8_t shown, told;    /* what to report and what was: SHOW_* */
    uint32_t hold_heard;
    uint64_t up_ms, next_ms; /* connected since; the next attempt */
    uint64_t lost_ms;      /* since when state is from an earlier session, 0: it is not */
    uint64_t check_ms;     /* a liveness check was sent, 0: none */
    uint64_t mute_ms;      /* connected, but its power is not known: since when, 0: it is known */
    uint64_t again_ms;     /* when to ask again */
    uint8_t asks, mutes;   /* asked again so often; new connections made for it */
    uint8_t mute_said;     /* that is in the log */
    uint64_t hold_ms;      /* reports wait for the result of a power command, at most until then; 0: no */
} atv_sess_t;
enum { SHOW_GONE, SHOW_UNKNOWN, SHOW_OFF, SHOW_ON };

static atv_sess_t s_sessions[MAX_SESSIONS];
#ifndef XID_FIRST
#define XID_FIRST 1 /* the number of the first request */
#endif

static void sess_init_all(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
        s_sessions[i].fd = -1;
    }
}

static atv_sess_t *sess_find(const char *host) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].used && plg_streq(s_sessions[i].host, host)) return &s_sessions[i];
    }
    return NULL;
}

static atv_sess_t *sess_get_slot(const char *host) {
    atv_sess_t *s = sess_find(host);
    if (s) return s;
    int best = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!s_sessions[i].used) { best = i; break; }
        if (s_sessions[i].live) continue; /* at most MAX_LIVE of them: one is left */
        if (s_sessions[i].last_use_ms < oldest) {
            oldest = s_sessions[i].last_use_ms;
            best = i;
        }
    }
    s = &s_sessions[best];
    if (s->fd >= 0) close(s->fd);
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->fd = -1;
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->next_xid = XID_FIRST;
    s->power = -1;
    return s;
}

static int enc_send(atv_sess_t *s, const uint8_t *plain, size_t len) {
    if (s->fd < 0 || len + 16 > 4096) return -1;
    size_t flen = len + 16;
    uint8_t hdr[4] = {
        ATV_FRAME_E_OPACK,
        (uint8_t)((flen >> 16) & 0xFFU),
        (uint8_t)((flen >> 8) & 0xFFU),
        (uint8_t)(flen & 0xFFU)
    };
    uint8_t pkt[4 + 4096];
    uint8_t nonce[12], tag[16];
    nonce_from_u64(nonce, s->tx_ctr++);
    memcpy(pkt, hdr, 4);
    atv_aead_seal(s->tx_key, nonce, hdr, 4, plain, len, pkt + 4, tag);
    memcpy(pkt + 4 + len, tag, 16);
    return plg_send_all(s->fd, pkt, 4 + flen);
}

/* Discards what is in of an oversized message (artwork, the answer to _systemInfo), without waiting:
 * the main loop calls it again when more arrives. -1: closed, or the rest took too long. */
static int skip_pending(atv_sess_t *s) {
    uint8_t junk[1024];
    while (s->skip_left) {
        ssize_t n = recv(s->fd, junk, s->skip_left < sizeof(junk) ? s->skip_left : sizeof(junk), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return plg_mono_ms() > s->skip_until_ms ? -1 : 0;
        if (n <= 0) return -1;
        s->rx_ms = plg_mono_ms();
        s->skip_left -= (uint32_t)n;
    }
    return 0;
}

enum { RX_FAILED = -1, RX_MESSAGE, RX_NOOP, RX_OVERSIZED };

/* The next message, decrypted in place: rx takes RX_FRAME_MAX bytes. RX_OVERSIZED: a longer one,
 * discarded as it comes in (skip_pending). Its tag is not checked, as nothing of it is used; it
 * counts as received, so the next message still proves the whole sequence. */
static int enc_recv(atv_sess_t *s, uint8_t *rx, size_t *out_len, int timeout_ms) {
    *out_len = 0;
    if (s->skip_left) { /* the messages behind it are only in once it is */
        uint64_t deadline = io_deadline(timeout_ms);
        while (skip_pending(s) == 0 && s->skip_left) {
            uint64_t now = plg_mono_ms();
            struct pollfd pfd = { .fd = s->fd, .events = POLLIN };
            if (now >= deadline) return RX_FAILED;
            if (poll(&pfd, 1, (int)(deadline - now)) < 0 && errno != EINTR) return RX_FAILED;
        }
        return s->skip_left ? RX_FAILED : RX_NOOP;
    }

    uint8_t hdr[4];
    if (recv_exact(s->fd, hdr, 4, timeout_ms) != 0) return RX_FAILED;
    s->rx_ms = plg_mono_ms();
    uint32_t flen = ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
    if (hdr[0] == ATV_FRAME_NOOP && flen == 0) return RX_NOOP; /* keepalive */
    if (hdr[0] != ATV_FRAME_E_OPACK || flen < 16 || flen > SKIP_FRAME_MAX) return RX_FAILED;
    if (flen > RX_FRAME_MAX) {
        s->rx_ctr++;
        s->skip_left = flen;
        s->skip_until_ms = plg_mono_ms() + SKIP_TIMEOUT_MS;
        if (s_debug) printf("[d] %s: discarding a message of %u bytes\n", ID, (unsigned)flen);
        return skip_pending(s) == 0 ? RX_OVERSIZED : RX_FAILED;
    }
    if (recv_exact(s->fd, rx, flen, BODY_TIMEOUT_MS) != 0) return RX_FAILED;
    uint8_t nonce[12];
    nonce_from_u64(nonce, s->rx_ctr++);
    size_t plen = flen - 16;
    if (atv_aead_open(s->rx_key, nonce, hdr, 4, rx, plen, rx + plen, rx) != 0) {
        printf("[-] %s: E_OPACK authentication failed for %s\n", ID, s->host);
        return RX_FAILED;
    }
    *out_len = plen;
    return RX_MESSAGE;
}

/* The number of a request. They go on after a reconnection, and stay positive in 32 bits, as an iPhone's do. */
static uint32_t new_xid(atv_sess_t *s) {
    uint32_t xid = s->next_xid;
    s->next_xid = xid < INT32_MAX ? xid + 1 : 1;
    return xid;
}

/* Is n the number of request xid? Also when the Apple TV wrote it in a size that takes it for negative */
static int is_xid(const opack_node_t *n, uint32_t xid) {
    if (!n || n->type != OPACK_INT) return 0;
    return n->ival == (int64_t)xid || (n->len > 0 && n->len < 8 && (n->ival & ((1LL << (8 * n->len)) - 1)) == (int64_t)xid);
}

/* Is this message the answer to request xid? */
static int is_answer(const opack_doc_t *doc, int root, uint32_t xid) {
    const opack_node_t *tn = opack_dict_get(doc, root, "_t");
    return tn && tn->type == OPACK_INT && tn->ival == COMP_MSG_RESPONSE && is_xid(opack_dict_get(doc, root, "_x"), xid);
}

/* It said what its power is: the "state" in the contents of an event or an answer */
static void heard_power(atv_sess_t *s, const opack_doc_t *doc, int root) {
    static uint32_t count;
    const opack_node_t *st = opack_dict_get(doc, opack_dict_get_idx(doc, root, "_c"), "state");
    int v = st && st->type == OPACK_INT && st->ival >= 1 && st->ival <= 4 ? (int)st->ival : 0;
    if (!v && s_debug) printf("[d] %s: %s gives no power state that is known\n", ID, s->host);
    s->power = v;
    s->heard = ++count;
}

/* Every message that nobody waits for, also one that comes in while a command waits for its answer:
 * events, and the answer to ask_power() */
static void on_event(atv_sess_t *s, const opack_doc_t *doc, int root) {
    if (s->ask_xid && is_answer(doc, root, s->ask_xid)) {
        s->ask_xid = 0;
        /* a refusal says nothing against what an event told */
        if (s->power < 0 || !opack_dict_get(doc, root, "_em")) heard_power(s, doc, root);
        return;
    }
    const opack_node_t *tn = opack_dict_get(doc, root, "_t");
    const opack_node_t *in = opack_dict_get(doc, root, "_i");
    if (!tn || tn->type != OPACK_INT || tn->ival != COMP_MSG_EVENT || !in || in->type != OPACK_STR) return;
    if (s_debug) printf("[d] %s: event %.*s from %s\n", ID, (int)(in->len < 40 ? in->len : 40), (const char *)in->ptr, s->host);
    if (in->len == 14 && memcmp(in->ptr, "TVSystemStatus", 14) == 0) heard_power(s, doc, root);
}

static void sess_close(atv_sess_t *s) {
    if (!s) return;
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    s->held_cmd = HID_UNKNOWN;
    s->combined_sid = 0;
    s->skip_left = 0;
    s->power = -1;
    s->ask_xid = 0;
    s->check_ms = 0;
}

/* rx takes RX_FRAME_MAX bytes: resp_doc points into it */
static int sess_send_opack_req(atv_sess_t *s, opack_buf_t *op, uint32_t xid,
                               opack_doc_t *resp_doc, int *resp_root, uint8_t *rx) {
    if (enc_send(s, op->buf, op->len) != 0) return -1;
    uint64_t deadline = io_deadline(RX_TIMEOUT_MS);
    uint64_t now;
    while ((now = plg_mono_ms()) < deadline) {
        size_t rlen = 0;
        int rr = enc_recv(s, rx, &rlen, (int)(deadline - now));
        if (rr == RX_FAILED) return -1;
        if (rr != RX_MESSAGE) continue;
        int root = opack_parse(resp_doc, rx, rlen);
        if (root < 0) continue;
        if (is_answer(resp_doc, root, xid)) {
            if (resp_root) *resp_root = root;
            return 0;
        }
        on_event(s, resp_doc, root);
    }
    return -1;
}

#define REFUSED (-2)
#define TLV_ERROR_AUTH 2 /* it does not know this pairing (any more) */
/* REFUSED: a new pairing is needed */
static int sess_pair_verify(atv_sess_t *s, const atv_cred_t *cred) {
    uint8_t eph_sk[32], eph_pk[32];
    if (plg_random(eph_sk, sizeof(eph_sk)) != 0) return -1;
    atv_x25519_pub(eph_pk, eph_sk);

    /* M1: PV_Start */
    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 1);
    tlv_add(&tlv, TLV_PUBLIC_KEY, eph_pk, 32);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 2);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    opack_str(&op, "_auTy");
    opack_int(&op, 4);
    if (frame_send(s->fd, ATV_FRAME_PV_START, op.buf, op.len) != 0) return -1;

    /* M2: PV_Next */
    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(s->fd, &ftype, rbuf, sizeof(rbuf), &rlen, RX_TIMEOUT_MS) != 0 ||
        ftype != ATV_FRAME_PV_NEXT) return -1;

    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) return -1;

    uint8_t state = 0, err = 0, srv_pk[32], enc_m2[512];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return err == TLV_ERROR_AUTH ? REFUSED : -1;
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 2) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_PUBLIC_KEY, srv_pk, 32) != 32) return -1;
    int enc_len = tlv_get(pd->ptr, pd->len, TLV_ENCRYPTED_DATA, enc_m2, sizeof(enc_m2));
    if (enc_len < 16) return -1;

    uint8_t shared[32], pv_key[32], nonce[12], sub_m2[512];
    atv_x25519(shared, eph_sk, srv_pk);
    atv_hkdf_sha512(shared, 32, "Pair-Verify-Encrypt-Salt", 24,
                    "Pair-Verify-Encrypt-Info", 24, pv_key, 32);
    nonce_from_str(nonce, "PV-Msg02");
    size_t pt_len = (size_t)enc_len - 16;
    if (atv_aead_open(pv_key, nonce, NULL, 0, enc_m2, pt_len, enc_m2 + pt_len, sub_m2) != 0) return -1;

    uint8_t srv_id[64], srv_sig[64];
    int sid_len = tlv_get(sub_m2, pt_len, TLV_IDENTIFIER, srv_id, sizeof(srv_id));
    if (sid_len <= 0 || tlv_get(sub_m2, pt_len, TLV_SIGNATURE, srv_sig, 64) != 64) return -1;

    uint8_t srv_info[32 + 64 + 32];
    memcpy(srv_info, srv_pk, 32);
    memcpy(srv_info + 32, srv_id, (size_t)sid_len);
    memcpy(srv_info + 32 + sid_len, eph_pk, 32);
    if (atv_ed25519_verify(srv_sig, srv_info, 32 + (size_t)sid_len + 32, cred->atv_ltpk) != 0) {
        printf("[-] %s: Pair-Verify signature check failed for %s\n", ID, s->host);
        return -1;
    }

    /* M3: PV_Next */
    size_t cid_len = strlen(cred->client_id);
    uint8_t cli_info[32 + 40 + 32], cli_sig[64];
    memcpy(cli_info, eph_pk, 32);
    memcpy(cli_info + 32, cred->client_id, cid_len);
    memcpy(cli_info + 32 + cid_len, srv_pk, 32);
    atv_ed25519_sign(cli_sig, cli_info, 32 + cid_len + 32, cred->client_ltsk, cred->client_ltpk);

    tlv_init(&tlv);
    tlv_add(&tlv, TLV_IDENTIFIER, cred->client_id, cid_len);
    tlv_add(&tlv, TLV_SIGNATURE, cli_sig, 64);

    uint8_t enc_m3[512];
    size_t sub_len = tlv.len;
    if (sub_len + 16 > sizeof(enc_m3)) return -1;
    nonce_from_str(nonce, "PV-Msg03");
    atv_aead_seal(pv_key, nonce, NULL, 0, tlv.buf, sub_len, enc_m3, enc_m3 + sub_len);

    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 3);
    tlv_add(&tlv, TLV_ENCRYPTED_DATA, enc_m3, sub_len + 16);

    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s->fd, ATV_FRAME_PV_NEXT, op.buf, op.len) != 0) return -1;

    /* M4: PV_Next */
    if (frame_recv(s->fd, &ftype, rbuf, sizeof(rbuf), &rlen, RX_TIMEOUT_MS) != 0 ||
        ftype != ATV_FRAME_PV_NEXT) return -1;
    root = opack_parse(&doc, rbuf, rlen);
    pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) return -1;
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return err == TLV_ERROR_AUTH ? REFUSED : -1;
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 4) return -1;

    atv_hkdf_sha512(shared, 32, "", 0, "ClientEncrypt-main", 18, s->tx_key, 32);
    atv_hkdf_sha512(shared, 32, "", 0, "ServerEncrypt-main", 18, s->rx_key, 32);
    s->tx_ctr = 0;
    s->rx_ctr = 0;
    return 0;
}

/* Waits for the answer to a request that the Apple TV may ignore. 0: answered (*root is -1 when it is too
 * long to read), 1: no answer in time, the session is still usable, -1: the session is lost. rx takes
 * RX_FRAME_MAX bytes: doc points into it. */
static int await_answer(atv_sess_t *s, uint32_t xid, int timeout_ms, opack_doc_t *doc, int *root, uint8_t *rx) {
    uint64_t deadline = io_deadline(timeout_ms);
    uint64_t now;
    *root = -1;
    while ((now = plg_mono_ms()) < deadline) {
        struct pollfd pfd = { .fd = s->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0 && errno != EINTR) return -1;
        if (pr <= 0) continue;
        size_t rlen = 0;
        int rr = enc_recv(s, rx, &rlen, BODY_TIMEOUT_MS);
        if (rr == RX_FAILED) return -1;
        if (rr == RX_OVERSIZED) return 0;
        if (rr != RX_MESSAGE) continue;
        *root = opack_parse(doc, rx, rlen);
        if (*root < 0 || is_answer(doc, *root, xid)) return 0;
        on_event(s, doc, *root);
        *root = -1;
    }
    return 1;
}

/* For a message that the Apple TV may not know. What it says is not used, and any answer will do: an
 * error, one too long to read. Without one the session goes on as well, so its keys work. -1: the
 * session is lost. */
static int await_optional(atv_sess_t *s, uint32_t xid, const char *name) {
    opack_doc_t doc;
    uint8_t rx[RX_FRAME_MAX];
    int root;
    int r = await_answer(s, xid, OPTIONAL_TIMEOUT_MS, &doc, &root, rx);
    if (r < 0) return -1;
    if (s_debug || s->live) {
        if (r > 0) printf("[-] %s: %s did not answer %s\n", ID, s->host, name);
        else if (opack_dict_get(&doc, root, "_em")) printf("[-] %s: %s declined %s\n", ID, s->host, name);
    }
    return 0;
}

/* Tells the Apple TV who this remote is: without it, tvOS closes the session after 30 seconds. The
 * identifiers come from the pairing's client_id, so they differ per Hub and per pairing and stay the
 * same after a restart. -1: the session is lost. */
static int sess_send_system_info(atv_sess_t *s, const char *client_id) {
    uint8_t h[64];
    char rp_id[13], pub_id[18];
    atv_sha512(client_id, strlen(client_id), h);
    h[0] = (uint8_t)((h[0] | 0x02) & 0xFE); /* formed as a locally administered MAC address */
    hex_encode(h, 6, rp_id);
    snprintf(pub_id, sizeof(pub_id), "%02X:%02X:%02X:%02X:%02X:%02X", h[0], h[1], h[2], h[3], h[4], h[5]);

    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_systemInfo");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 10);
    opack_str(&op, "_bf");
    opack_int(&op, 0);
    opack_str(&op, "_cf");
    opack_int(&op, 512);
    opack_str(&op, "_clFl");
    opack_int(&op, -128); /* 0x30 0x80: the bytes that tvOS is known to take */
    opack_str(&op, "_i");
    opack_str(&op, rp_id);
    opack_str(&op, "_idsID");
    opack_bytes(&op, client_id, strlen(client_id));
    opack_str(&op, "_pubID");
    opack_str(&op, pub_id);
    opack_str(&op, "_sf");
    opack_int(&op, 256);
    opack_str(&op, "_sv");
    opack_str(&op, "170.18");
    opack_str(&op, "model");
    opack_str(&op, "iPhone10,6");
    opack_str(&op, "name");
    opack_str(&op, COMPANION_LINK_NAME);
    if (enc_send(s, op.buf, op.len) != 0) return -1;

    return await_optional(s, xid, "_systemInfo");
}

static int sess_start_companion(atv_sess_t *s) {
    uint8_t rb[4];
    if (plg_random(rb, 4) != 0) memset(rb, 0x11, 4);
    s->local_sid = ((uint32_t)(rb[0] & 0x7F) << 24) | ((uint32_t)rb[1] << 16) |
                   ((uint32_t)rb[2] << 8) | rb[3];
    if (s->local_sid == 0) s->local_sid = 1;

    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_sessionStart");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 2);
    opack_str(&op, "_srvT");
    opack_str(&op, "com.apple.tvremoteservices");
    opack_str(&op, "_sid");
    opack_int(&op, s->local_sid);

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain) != 0) return -1;

    int c_idx = opack_dict_get_idx(&doc, root, "_c");
    const opack_node_t *rsid = opack_dict_get(&doc, c_idx, "_sid");
    if (!rsid || rsid->type != OPACK_INT) return -1;
    uint32_t remote_sid = (uint32_t)rsid->ival;
    s->combined_sid = ((uint64_t)remote_sid << 32) | (uint64_t)s->local_sid;
    return 0;
}

/* Opens a TV Remote session, after _systemInfo and _sessionStart: until a pairing has done so, tvOS
 * answers no FetchAttentionState and sends no TVSystemStatus. */
static int send_tvrc(atv_sess_t *s, uint32_t xid) {
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "TVRCSessionStart");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 1);
    opack_str(&op, "ProtocolVersionKey");
    opack_str(&op, "1.2");
    return enc_send(s, op.buf, op.len);
}

/* -1: the session is lost */
static int sess_start_tvrc(atv_sess_t *s) {
    uint32_t xid = new_xid(s);
    if (send_tvrc(s, xid) != 0) return -1;
    return await_optional(s, xid, "TVRCSessionStart");
}

/* Did the other side close the connection (and not just leave us waiting)? */
static int peer_closed(int fd) {
    uint8_t b;
    ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

/* The connection was there, but no session came of it. Was it the network or the Apple TV? Bytes that it did not
 * confirm point to the network; when it has them all, its software gave no (good) answer. */
static void log_no_session(const atv_sess_t *s, const char *step, uint64_t since) {
    int left = 0;
    char got[48] = "it confirmed every byte";
    if (s->fd < 0) snprintf(got, sizeof(got), "no second connection");
    else if (peer_closed(s->fd)) snprintf(got, sizeof(got), "it closed the connection");
    else if (ioctl(s->fd, TIOCOUTQ, &left) != 0) snprintf(got, sizeof(got), "not known what it got");
    else if (left > 0) snprintf(got, sizeof(got), "%d bytes not confirmed by it", left);
    printf("[-] %s: no session with %s: %s failed after %d ms, %s\n", ID, s->host, step, (int)(plg_mono_ms() - since), got);
}

/* Opens the session over a new connection, which it takes over. 0, -1, or REFUSED. */
static int sess_open(atv_sess_t *s, const atv_cred_t *cred, int fd, int port) {
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    char ip[16] = "";
    if (getpeername(fd, (struct sockaddr *)&peer, &len) == 0) inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
    s->fd = fd;
    s->port = port;
    const char *step = "Pair-Verify";
    uint64_t since = plg_mono_ms();
    int verified = sess_pair_verify(s, cred);
    int ok = verified == 0;
    if (ok) {
        step = "_systemInfo";
        since = plg_mono_ms();
        ok = sess_send_system_info(s, cred->client_id) == 0;
    }
    if (ok) {
        step = "_sessionStart";
        since = plg_mono_ms();
        ok = sess_start_companion(s) == 0;
    }
    if (ok) {
        step = "TVRCSessionStart";
        since = plg_mono_ms();
        ok = sess_start_tvrc(s) == 0;
    }
    if (verified == 0 && !ok && peer_closed(s->fd)) {
        /* an Apple TV that closes the session over one of the two it may not know: once more without them */
        if (s_debug) printf("[d] %s: %s closed the connection at %s: once more without it\n", ID, s->host, step);
        sess_close(s);
        step = "a session with only _sessionStart";
        since = plg_mono_ms();
        s->fd = plg_tcp_connect(ip, port, io_left(2000));
        ok = s->fd >= 0 && sess_pair_verify(s, cred) == 0 && sess_start_companion(s) == 0;
    }
    if (!ok) {
        if (verified != REFUSED) log_no_session(s, step, since);
        sess_close(s);
        return verified == REFUSED ? REFUSED : -1;
    }
    s->fail_until_ms = 0;
    s->fresh = 1;
    s->rx_ms = plg_mono_ms();
    wol_learn(s_data_dir, s->host);
    printf("[*] %s: connected to %s:%d\n", ID, s->host, port);
    return 0;
}

static void bg_drop(atv_sess_t *s);
static void live_command(const char *host, uint32_t heard, atv_hid_cmd_t acknowledged);

static int sess_connect(const char *host, int cfg_port, atv_sess_t **out_sess) {
    atv_cred_t cred;
    if (cred_load(host, &cred) != 0) {
        printf("[-] %s: %s is not paired yet (run Pair with Apple TV first)\n", ID, host);
        return -1;
    }

    atv_sess_t *s = sess_get_slot(host);
    s->last_use_ms = plg_mono_ms();
    if (s->fd >= 0 && s->combined_sid != 0) {
        if (out_sess) *out_sess = s;
        return 0;
    }
    if (s->live) bg_drop(s); /* this one does not wait for it */
    if (s->fail_until_ms && plg_mono_ms() < s->fail_until_ms) return -1;

    int cached = cfg_port <= 0 && port_cache_get(host) > 0;
    int port = resolve_target_port(host, cfg_port, 0);
    int fd = (port > 0) ? plg_tcp_connect(host, port, io_left(2000)) : -1;
    if (fd < 0 && cached) {
        /* Apple TV may have rebooted onto a new ephemeral port: look it up again */
        port = resolve_target_port(host, 0, 1);
        if (port > 0) fd = plg_tcp_connect(host, port, io_left(2000));
    }
    if (fd < 0 || sess_open(s, &cred, fd, port) != 0) {
        s->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
        return -1;
    }
    if (out_sess) *out_sess = s;
    return 0;
}

/* =========================================================================
 * Companion Commands (_hidC, _launchApp, FetchAttentionState)
 * ========================================================================= */
/* 0: acknowledged, 1: declined, -1: no answer, so it may or may not have arrived; the session is closed */
static int send_hid_request(atv_sess_t *s, atv_hid_cmd_t cmd, int btn_state) {
    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_hidC");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 3);
    opack_str(&op, "_hidC");
    opack_int(&op, (int64_t)cmd);
    opack_str(&op, "_hBtS");
    opack_int(&op, btn_state);
    opack_str(&op, "_sid");
    opack_int(&op, (int64_t)s->combined_sid);

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain) != 0) {
        sess_close(s);
        return -1;
    }
    return opack_dict_get(&doc, root, "_em") ? 1 : 0;
}

static int send_hid_event(atv_sess_t *s, atv_hid_cmd_t cmd, int btn_state) {
    return send_hid_request(s, cmd, btn_state) < 0 ? -1 : 0;
}

static int send_launch_app(atv_sess_t *s, const char *target, int is_url) {
    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_launchApp");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 2);
    opack_str(&op, is_url ? "_urlS" : "_bundleID");
    opack_str(&op, target);
    opack_str(&op, "_sid");
    opack_int(&op, (int64_t)s->combined_sid);

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain) != 0) {
        sess_close(s);
        return -1;
    }
    return (root >= 0 && opack_dict_get(&doc, root, "_em")) ? 1 : 0;
}

/* A Media Control command (_mcc); skip_s != 0 adds SkipBy's seconds. 0 sent and accepted, 1 the
 * Apple TV answered with an error (_em: no app playing, say; the session stays), -1 the session
 * failed (closed). */
static int send_media_cmd(atv_sess_t *s, int mcc, int skip_s) {
    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_mcc");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, skip_s ? 2 : 1);
    opack_str(&op, "_mcc");
    opack_int(&op, mcc);
    if (skip_s) {
        opack_str(&op, "_skpS");
        opack_double(&op, (double)skip_s);
    }

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    if (sess_send_opack_req(s, &op, xid, &doc, &root, rx_plain) != 0) {
        sess_close(s);
        return -1;
    }
    return opack_dict_get(&doc, root, "_em") ? 1 : 0;
}

/* Asks for the power state, without waiting: on_event() takes the answer */
static int ask_power(atv_sess_t *s) {
    uint32_t xid = new_xid(s);
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "FetchAttentionState");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_REQUEST);
    opack_str(&op, "_x");
    opack_int(&op, xid);
    opack_str(&op, "_c");
    opack_dict_start(&op, 0);
    s->ask_xid = xid;
    int rc = enc_send(s, op.buf, op.len);
    if (rc != 0) s->ask_xid = 0;
    return rc;
}

/* Asks for an event each time the power state changes. Of its other events none is of use. */
static int subscribe_power(atv_sess_t *s) {
    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 4);
    opack_str(&op, "_i");
    opack_str(&op, "_interest");
    opack_str(&op, "_t");
    opack_int(&op, COMP_MSG_EVENT);
    opack_str(&op, "_x");
    opack_int(&op, new_xid(s));
    opack_str(&op, "_c");
    opack_dict_start(&op, 1);
    opack_str(&op, "_regEvents");
    opack_put_byte(&op, 0xD1); /* a list of one */
    opack_str(&op, "TVSystemStatus");
    return enc_send(s, op.buf, op.len);
}

/* The power state: 1 (asleep), 2 (screensaver), 3 (awake), 4 (idle), 0 when the Apple TV answers without
 * one, -1 when it does not answer. The session is closed only when it is lost. */
static int fetch_attention_state(atv_sess_t *s) {
    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    int r = ask_power(s) != 0 ? -1 : await_answer(s, s->ask_xid, RX_TIMEOUT_MS, &doc, &root, rx_plain);
    if (r == 0 && root >= 0) on_event(s, &doc, root);
    else if (r < 0) sess_close(s);
    s->ask_xid = 0;
    return r != 0 ? -1 : s->power > 0 ? s->power : 0;
}

/* =========================================================================
 * Power: PowerOn, PowerOff, PowerToggle
 *
 * Sent, acknowledged and done are three things. A session can be dead without a sign of it: then a command
 * is sent, but never arrives. The answer says that the Apple TV took the command, not that it is awake
 * or asleep yet. Only Wake and Sleep are ever sent, so sending one twice, because just its answer
 * got lost, asks for the same state again.
 * ========================================================================= */

/* A session for a power command, also in the pause after a failed connection. *fresh: made just now */
static int power_connect(const char *host, int cfg_port, atv_sess_t **s, int *fresh) {
    atv_sess_t *old = sess_find(host);
    if (old) old->fail_until_ms = 0;
    *fresh = !old || old->fd < 0 || old->combined_sid == 0;
    return sess_connect(host, cfg_port, s);
}

/* What PowerToggle has to send, decided here once. HID_UNKNOWN: the Apple TV is unreachable. */
static atv_hid_cmd_t power_toggle_cmd(const char *host, int cfg_port) {
    atv_sess_t *s = NULL;
    int fresh = 0;
    if (power_connect(host, cfg_port, &s, &fresh) != 0) return HID_UNKNOWN;
    int state = fetch_attention_state(s);
    if (state < 0 && !fresh) { /* a dead session, or one that ignores the question: a new one tells */
        sess_close(s);
        if (power_connect(host, cfg_port, &s, &fresh) != 0) return HID_UNKNOWN;
        state = fetch_attention_state(s);
    }
    if (state > 0) return state == 1 ? HID_WAKE : HID_SLEEP;
    /* not known: the opposite of what it last took, and Wake (which does no harm) before that */
    atv_hid_cmd_t cmd = s->last_power == HID_WAKE ? HID_SLEEP : HID_WAKE;
    printf("[*] %s: %s does not tell its power state: PowerToggle sends %s\n", ID, host, cmd == HID_WAKE ? "Wake" : "Sleep");
    return cmd;
}

/* Returns 0 accepted by Apple TV, 1 declined (_em), 2 Wake-on-LAN sent, -1 failed/unreachable. */
static int power_command(const char *command, const char *host, int cfg_port, const char *mac) {
    const atv_sess_t *before = sess_find(host);
    uint32_t heard = before ? before->heard : 0;
    int toggle = plg_streq(command, "PowerToggle");
    atv_hid_cmd_t cmd = toggle ? power_toggle_cmd(host, cfg_port) : plg_streq(command, "PowerOn") ? HID_WAKE : HID_SLEEP;
    int packet = 0, wol_sent = 0; /* Wake-on-LAN tried / sent */

    /* at most twice, the second time in a new session */
    for (int i = 0; cmd != HID_UNKNOWN && i < 2; i++) {
        atv_sess_t *s = NULL;
        int fresh;
        if (power_connect(host, cfg_port, &s, &fresh) != 0) break;
        int down = send_hid_request(s, cmd, COMP_BTN_DOWN);
        int up = down < 0 ? -1 : send_hid_request(s, cmd, COMP_BTN_UP);
        if (up >= 0) {
            if (down || up) printf("[-] %s: %s declined %s\n", ID, host, command);
            else s->last_power = cmd;
            live_command(host, heard, down || up ? HID_UNKNOWN : cmd);
            return (down || up) ? 1 : 0;
        }
        if (cmd == HID_WAKE && !packet) { /* now: connecting can take seconds */
            packet = 1;
            wol_sent = wol_wake(s_data_dir, host, mac, "", 0) == 0;
        }
    }
    printf("[-] %s: %s not acknowledged by %s\n", ID, command, host);
    live_command(host, heard, HID_UNKNOWN);
    if (cmd != HID_SLEEP && !packet) {
        wol_sent = wol_wake(s_data_dir, host, mac, "", 0) == 0;
        if (!wol_sent)
            printf("[-] %s: %s unreachable and no MAC known for Wake-on-LAN\n", ID, host);
    }
    return wol_sent ? 2 : -1;
}

/* =========================================================================
 * Pairing Flow (Pair-Setup M1..M6)
 * ========================================================================= */
static struct {
    int fd;
    char host[64];
    int port;
    uint8_t salt[32];
    size_t salt_len;
    uint8_t B[SRP_BYTES];
    size_t B_len;
    uint64_t until_ms;
} s_pair = { .fd = -1 };

static void pair_close(void) {
    if (s_pair.fd >= 0) {
        close(s_pair.fd);
        s_pair.fd = -1;
    }
    s_pair.until_ms = 0;
}

static void do_start_pair(const char *host, int cfg_port) {
    pair_close();
    if (!host || !host[0]) {
        plg_status(ID, 0, "start_pair", "error", "Apple TV IP address or host name is required.", "");
        return;
    }
    if (cfg_port < 0 || cfg_port > 65535) {
        plg_status(ID, 0, "start_pair", "error", "Use a Companion port from 1 to 65535, or 0 for automatic discovery.", "");
        return;
    }
    int port = resolve_target_port(host, cfg_port, cfg_port <= 0);
    if (port <= 0) {
        plg_status(ID, 0, "start_pair", "error",
                   "Could not find Apple TV Companion port via mDNS; enter Port manually or check network.", "");
        return;
    }
    int fd = plg_tcp_connect(host, port, 3000);
    if (fd < 0) {
        plg_status(ID, 0, "start_pair", "error", "Could not connect to Apple TV for pairing.", "");
        return;
    }

    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_METHOD, 0);
    tlv_add_u8(&tlv, TLV_STATE, 1);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 2);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    opack_str(&op, "_pwTy");
    opack_int(&op, 1);
    if (frame_send(fd, ATV_FRAME_PS_START, op.buf, op.len) != 0) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Failed to send Pair-Setup M1.", "");
        return;
    }

    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "No Pair-Setup M2 reply from Apple TV.", "");
        return;
    }

    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Invalid Pair-Setup M2 payload.", "");
        return;
    }

    uint8_t err = 0, state = 0;
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Apple TV refused pairing (busy or backoff).", "");
        return;
    }
    int slen = tlv_get(pd->ptr, pd->len, TLV_SALT, s_pair.salt, sizeof(s_pair.salt));
    int blen = tlv_get(pd->ptr, pd->len, TLV_PUBLIC_KEY, s_pair.B, sizeof(s_pair.B));
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 2 || slen <= 0 || blen <= 0) {
        close(fd);
        plg_status(ID, 0, "start_pair", "error", "Incomplete Pair-Setup M2 response.", "");
        return;
    }

    s_pair.fd = fd;
    snprintf(s_pair.host, sizeof(s_pair.host), "%s", host);
    s_pair.port = port;
    s_pair.salt_len = (size_t)slen;
    s_pair.B_len = (size_t)blen;
    s_pair.until_ms = plg_mono_ms() + PAIR_TIMEOUT_MS;
    plg_status(ID, 1, "start_pair", "pin", "Enter the 4-digit PIN shown on your Apple TV.", "");
}

static void do_finish_pair(const char *host, int port, const char *pin) {
    if (s_pair.fd < 0 || plg_mono_ms() > s_pair.until_ms) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Pairing session expired; start pairing again.", "");
        return;
    }
    /* A second client can start pairing another TV while Setup is showing a PIN
     * prompt. Leave that session intact. Legacy clients may omit the target. */
    if ((host && host[0] && !plg_streq(host, s_pair.host)) ||
        (port && port != s_pair.port)) {
        plg_status(ID, 0, "finish_pair", "error", "The pairing target changed. Pair with this Apple TV again.", "");
        return;
    }
    if (!pin || strlen(pin) != 4 || strspn(pin, "0123456789") != 4) {
        plg_status(ID, 0, "finish_pair", "error", "Enter the four digits shown on the Apple TV.", "");
        return;
    }

    atv_srp_client_t srp;
    memset(&srp, 0, sizeof(srp));
    if (plg_random(srp.a_priv, sizeof(srp.a_priv)) != 0 ||
        atv_srp_client_step(&srp, s_pair.salt, s_pair.salt_len,
                            s_pair.B, s_pair.B_len, "Pair-Setup", pin) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "SRP computation failed.", "");
        return;
    }

    /* M3: PS_Next */
    tlv_buf_t tlv;
    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 3);
    tlv_add(&tlv, TLV_PUBLIC_KEY, srp.A, SRP_BYTES);
    tlv_add(&tlv, TLV_PROOF, srp.M1, 64);

    opack_buf_t op;
    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s_pair.fd, ATV_FRAME_PS_NEXT, op.buf, op.len) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to send Pair-Setup M3.", "");
        return;
    }

    /* M4: PS_Next */
    uint8_t ftype = 0, rbuf[2048];
    size_t rlen = 0;
    if (frame_recv(s_pair.fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "No Pair-Setup M4 reply from Apple TV.", "");
        return;
    }
    opack_doc_t doc;
    int root = opack_parse(&doc, rbuf, rlen);
    const opack_node_t *pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid Pair-Setup M4 payload.", "");
        return;
    }
    uint8_t err = 0, state = 0, m2_srv[64];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid PIN code.", "");
        return;
    }
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 4 ||
        tlv_get(pd->ptr, pd->len, TLV_PROOF, m2_srv, 64) != 64 ||
        atv_ct_memcmp(m2_srv, srp.M2, 64) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV proof verification failed.", "");
        return;
    }

    /* M5: Exchange Ed25519 identity */
    atv_cred_t cred;
    memset(&cred, 0, sizeof(cred));
    make_uuid_str(cred.client_id);
    if (plg_random(cred.client_ltsk, 32) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "RNG failure.", "");
        return;
    }
    atv_ed25519_pubkey(cred.client_ltpk, cred.client_ltsk);

    uint8_t enc_key[32], sign_key[32], acc_sign_key[32];
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Encrypt-Salt", 23,
                    "Pair-Setup-Encrypt-Info", 23, enc_key, 32);
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Controller-Sign-Salt", 31,
                    "Pair-Setup-Controller-Sign-Info", 31, sign_key, 32);
    atv_hkdf_sha512(srp.K, 64, "Pair-Setup-Accessory-Sign-Salt", 30,
                    "Pair-Setup-Accessory-Sign-Info", 30, acc_sign_key, 32);

    size_t cid_len = strlen(cred.client_id);
    uint8_t dev_info[32 + 40 + 32], sig[64];
    memcpy(dev_info, sign_key, 32);
    memcpy(dev_info + 32, cred.client_id, cid_len);
    memcpy(dev_info + 32 + cid_len, cred.client_ltpk, 32);
    atv_ed25519_sign(sig, dev_info, 32 + cid_len + 32, cred.client_ltsk, cred.client_ltpk);

    tlv_init(&tlv);
    tlv_add(&tlv, TLV_IDENTIFIER, cred.client_id, cid_len);
    tlv_add(&tlv, TLV_PUBLIC_KEY, cred.client_ltpk, 32);
    tlv_add(&tlv, TLV_SIGNATURE, sig, 64);

    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "name");
    opack_str(&op, COMPANION_LINK_NAME);
    tlv_add(&tlv, TLV_NAME, op.buf, op.len);

    uint8_t nonce[12], enc_m5[512];
    size_t sub_len = tlv.len;
    if (sub_len + 16 > sizeof(enc_m5)) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Credential payload too large.", "");
        return;
    }
    nonce_from_str(nonce, "PS-Msg05");
    atv_aead_seal(enc_key, nonce, NULL, 0, tlv.buf, sub_len, enc_m5, enc_m5 + sub_len);

    tlv_init(&tlv);
    tlv_add_u8(&tlv, TLV_STATE, 5);
    tlv_add(&tlv, TLV_ENCRYPTED_DATA, enc_m5, sub_len + 16);

    opack_init(&op);
    opack_dict_start(&op, 1);
    opack_str(&op, "_pd");
    opack_bytes(&op, tlv.buf, tlv.len);
    if (frame_send(s_pair.fd, ATV_FRAME_PS_NEXT, op.buf, op.len) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to send Pair-Setup M5.", "");
        return;
    }

    /* M6: Receive accessory identity */
    if (frame_recv(s_pair.fd, &ftype, rbuf, sizeof(rbuf), &rlen, 5000) != 0 || ftype != ATV_FRAME_PS_NEXT) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "No Pair-Setup M6 reply from Apple TV.", "");
        return;
    }
    root = opack_parse(&doc, rbuf, rlen);
    pd = opack_dict_get(&doc, root, "_pd");
    if (!pd || pd->type != OPACK_BYTES) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Invalid Pair-Setup M6 payload.", "");
        return;
    }
    uint8_t enc_m6[512], sub_m6[512];
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV rejected credential exchange.", "");
        return;
    }
    int em6_len = tlv_get(pd->ptr, pd->len, TLV_ENCRYPTED_DATA, enc_m6, sizeof(enc_m6));
    if (tlv_get(pd->ptr, pd->len, TLV_STATE, &state, 1) != 1 || state != 6 || em6_len < 16) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Incomplete Pair-Setup M6 response.", "");
        return;
    }

    nonce_from_str(nonce, "PS-Msg06");
    size_t pm6_len = (size_t)em6_len - 16;
    if (atv_aead_open(enc_key, nonce, NULL, 0, enc_m6, pm6_len, enc_m6 + pm6_len, sub_m6) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to decrypt Pair-Setup M6.", "");
        return;
    }

    int aid_len = tlv_get(sub_m6, pm6_len, TLV_IDENTIFIER, (uint8_t *)cred.atv_id, sizeof(cred.atv_id) - 1);
    uint8_t atv_sig[64];
    if (aid_len <= 0 || tlv_get(sub_m6, pm6_len, TLV_PUBLIC_KEY, cred.atv_ltpk, 32) != 32 ||
        tlv_get(sub_m6, pm6_len, TLV_SIGNATURE, atv_sig, 64) != 64) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Missing Apple TV credentials in M6.", "");
        return;
    }
    cred.atv_id[aid_len] = '\0';

    uint8_t acc_info[32 + 64 + 32];
    memcpy(acc_info, acc_sign_key, 32);
    memcpy(acc_info + 32, cred.atv_id, (size_t)aid_len);
    memcpy(acc_info + 32 + aid_len, cred.atv_ltpk, 32);
    if (atv_ed25519_verify(atv_sig, acc_info, 32 + (size_t)aid_len + 32, cred.atv_ltpk) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Apple TV signature verification failed.", "");
        return;
    }

    if (cred_save(s_pair.host, &cred) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed to save pairing credentials.", "");
        return;
    }

    port_cache_set(s_pair.host, s_pair.port);
    atv_sess_t *s = sess_find(s_pair.host);
    sess_close(s);
    if (s) { /* its power can be followed (again) */
        s->given_up = 0;
        s->tries = 0;
        s->next_ms = 0;
    }
    printf("[+] %s: paired with %s\n", ID, s_pair.host);
    pair_close();
    plg_status(ID, 1, "finish_pair", "done", "Paired with Apple TV.", "");
}

/* =========================================================================
 * The Apple TVs whose power is followed (live): the connection to each
 *
 * One connection attempt at a time is made in the background, and the lookup and the TCP connection
 * of it wait for nothing. Nothing here ever sends a key, Wake, Sleep or Wake-on-LAN.
 * ========================================================================= */
#ifndef QUIET_MS
#define QUIET_MS 300000 /* nothing came in for so long: is the Apple TV still there? */
#endif
#ifndef LOST_MS
#define LOST_MS 30000 /* after a loss the last state counts for so long */
#endif
#ifndef STEADY_MS
#define STEADY_MS 60000 /* a session of at least this long: the waits start again at the first */
#endif
#ifndef RETRY_UNIT_MS
#define RETRY_UNIT_MS 1000
#endif
#ifndef MUTE_UNIT_MS
#define MUTE_UNIT_MS 1000 /* of the times in live_mute() */
#endif
#ifndef HOLD_MS
#define HOLD_MS 8000 /* for the event that shows the result of a power command */
#endif
#define ANSWER_MS 10000    /* for the answer to that question */
#define HOLD_ASK_MS 2500   /* for the answer when a power command showed no result */
#define SETTLE_MS 1500     /* a new session is only shown without a state after this time */
#define CALM_MS 5000       /* no handshake so soon after a command: it can keep the next one waiting */
#define HANDSHAKE_MS 3000
#define NEVER UINT64_MAX

static uint64_t s_command_ms; /* when the last command was done, 0: none yet */

static struct {
    enum { BG_IDLE, BG_NAME, BG_LOOKUP, BG_CONNECT } phase;
    atv_sess_t *s;
    int fd;            /* BG_NAME: the pipe of the child, BG_CONNECT: the connection */
    pid_t child;
    atv_mdns_t q;
    int asked, wait_ms; /* BG_LOOKUP: questions so far, the time for an answer */
    int looked_up, port;
    char ip[16];
    uint64_t until;
} s_bg;

static int is_up(const atv_sess_t *s) {
    return s->fd >= 0 && s->combined_sid != 0;
}

static void soonest(uint64_t *at, uint64_t t) {
    if (t < *at) *at = t;
}

/* A key is held, or a command came a moment ago: when that is over, 0 when there is nothing */
static uint64_t busy_until(uint64_t now) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].used && s_sessions[i].held_cmd != HID_UNKNOWN) return now + PLG_HOLD_DEADLINE_MS;
    }
    return s_command_ms && now < s_command_ms + CALM_MS ? s_command_ms + CALM_MS : 0;
}

static void live_later(atv_sess_t *s) {
    /* one failed attempt after a loss, and the second is still made before LOST_MS */
    static const uint16_t wait_s[] = {5, 10, 30, 60, 120, 300};
    s->next_ms = plg_mono_ms() + (uint64_t)wait_s[s->tries] * RETRY_UNIT_MS;
    if (s->tries < 5) s->tries++;
}

static void bg_stop(void) {
    if (s_bg.phase == BG_NAME) {
        kill(s_bg.child, SIGKILL);
        while (waitpid(s_bg.child, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (s_bg.phase == BG_LOOKUP) atv_mdns_close(&s_bg.q);
    else if (s_bg.phase != BG_IDLE && s_bg.fd >= 0) close(s_bg.fd);
    s_bg.phase = BG_IDLE;
}

static void bg_fail(void) {
    atv_sess_t *s = s_bg.s;
    bg_stop();
    live_later(s);
    if (s_debug) printf("[d] %s: %s not reached, again in %d s\n", ID, s->host, (int)((s->next_ms - plg_mono_ms() + 500) / 1000));
}

/* A command connects by itself, or the Apple TV is not followed any more */
static void bg_drop(atv_sess_t *s) {
    if (s_bg.phase == BG_IDLE || s_bg.s != s) return;
    bg_stop();
    s->next_ms = plg_mono_ms() + 5 * RETRY_UNIT_MS;
}

static void bg_lookup(void) {
    struct in_addr a;
    s_bg.looked_up = 1;
    if (plg_parse_ipv4(s_bg.ip, &a) != 0 || atv_mdns_open(&s_bg.q, a.s_addr, s_debug, ID) != 0) {
        s_bg.phase = BG_IDLE;
        bg_fail();
        return;
    }
    s_bg.phase = BG_LOOKUP;
    s_bg.wait_ms = 1200;
    s_bg.asked = 1;
    s_bg.until = plg_mono_ms() + (uint64_t)s_bg.wait_ms;
    atv_mdns_ask(&s_bg.q, 0);
}

static void bg_no_connection(void) {
    if (s_bg.phase == BG_CONNECT && s_bg.fd >= 0) close(s_bg.fd);
    s_bg.phase = BG_IDLE;
    /* it may have restarted with another port */
    if (s_bg.s->cfg_port <= 0 && !s_bg.looked_up) bg_lookup();
    else bg_fail();
}

static void bg_connect(int port) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    s_bg.phase = BG_CONNECT;
    s_bg.port = port;
    s_bg.until = plg_mono_ms() + 2000;
    s_bg.fd = plg_parse_ipv4(s_bg.ip, &sin.sin_addr) == 0 ? socket(AF_INET, SOCK_STREAM, 0) : -1;
    if (s_bg.fd < 0) {
        bg_no_connection();
        return;
    }
    int one = 1;
    setsockopt(s_bg.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(s_bg.fd, F_SETFL, fcntl(s_bg.fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(s_bg.fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) bg_no_connection();
}

static void bg_dial(void) {
    int port = s_bg.s->cfg_port > 0 ? s_bg.s->cfg_port : port_cache_get(s_bg.s->host);
    if (port > 0) bg_connect(port);
    else bg_lookup();
}

static void bg_start(atv_sess_t *s) {
    struct in_addr a;
    int p[2];
    s_bg.s = s;
    s_bg.looked_up = 0;
    s_bg.fd = -1;
    s_bg.ip[0] = '\0';
    if (plg_parse_ipv4(s->host, &a) == 0) {
        inet_ntop(AF_INET, &a, s_bg.ip, sizeof(s_bg.ip));
        bg_dial();
        return;
    }
    /* a name: the C library can wait long for a DNS server, so a child process asks (as plg_lookup) */
    if (!plg_host_name_ok(s->host) || pipe(p) != 0) {
        bg_fail();
        return;
    }
    s_bg.child = fork();
    if (s_bg.child == 0) {
        char ip[16] = "";
        _exit(PLG_RESOLVE(s->host, ip) == 0 && write(p[1], ip, sizeof(ip)) == (ssize_t)sizeof(ip) ? 0 : 1);
    }
    close(p[1]);
    s_bg.fd = p[0];
    if (s_bg.child < 0) {
        close(p[0]);
        bg_fail();
        return;
    }
    s_bg.phase = BG_NAME;
    s_bg.until = plg_mono_ms() + 5000;
}

/* The connection is there. The handshake is the one part that waits, HANDSHAKE_MS at most. */
static void bg_handshake(void) {
    atv_sess_t *s = s_bg.s;
    uint64_t now = plg_mono_ms(), busy = busy_until(now);
    atv_cred_t cred;
    if (busy) {
        bg_stop();
        s->next_ms = busy;
        return;
    }
    if (cred_load(s->host, &cred) != 0) {
        bg_fail();
        return;
    }
    int fd = s_bg.fd;
    s_bg.phase = BG_IDLE;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
    struct timeval tv = {.tv_sec = 2};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    s_io_until = now + HANDSHAKE_MS;
    int r = sess_open(s, &cred, fd, s_bg.port);
    s_io_until = 0;
    if (s_debug) printf("[d] %s: handshake with %s took %d ms\n", ID, s->host, (int)(plg_mono_ms() - now));
    if (r == REFUSED) {
        s->given_up = 1;
        printf("[-] %s: %s refuses the pairing: pair again to get its power state\n", ID, s->host);
    } else if (r != 0) {
        bg_fail();
    }
}

/* What to wait for */
static void bg_poll(struct pollfd p[2]) {
    p[0] = p[1] = (struct pollfd){.fd = -1};
    if (s_bg.phase == BG_NAME) p[0] = (struct pollfd){.fd = s_bg.fd, .events = POLLIN};
    if (s_bg.phase == BG_CONNECT) p[0] = (struct pollfd){.fd = s_bg.fd, .events = POLLOUT};
    if (s_bg.phase == BG_LOOKUP) {
        p[0] = (struct pollfd){.fd = s_bg.q.fd, .events = POLLIN};
        p[1] = (struct pollfd){.fd = s_bg.q.ufd, .events = POLLIN};
    }
}

/* After poll(), with what it filled in */
static void bg_step(const struct pollfd p[2]) {
    int late = s_bg.phase != BG_IDLE && plg_mono_ms() >= s_bg.until;
    if (s_bg.phase == BG_NAME && (p[0].revents || late)) {
        int ok = p[0].revents && read(s_bg.fd, s_bg.ip, sizeof(s_bg.ip)) == (ssize_t)sizeof(s_bg.ip);
        bg_stop();
        if (ok) bg_dial();
        else bg_fail();
    } else if (s_bg.phase == BG_LOOKUP) {
        int port = 0;
        for (int i = 0; i < 2 && !port; i++) if (p[i].revents & POLLIN) port = atv_mdns_read(&s_bg.q, p[i].fd, s_bg.s->host);
        if (port > 0) {
            bg_stop();
            port_cache_set(s_bg.s->host, port);
            bg_connect(port);
        } else if (late && s_bg.asked > MDNS_RETRIES) {
            bg_fail();
        } else if (late) {
            s_bg.asked++;
            s_bg.wait_ms += s_bg.wait_ms / 2;
            s_bg.until = plg_mono_ms() + (uint64_t)s_bg.wait_ms;
            atv_mdns_ask(&s_bg.q, 1);
        }
    } else if (s_bg.phase == BG_CONNECT && (p[0].revents || late)) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (p[0].revents && getsockopt(s_bg.fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) bg_handshake();
        else bg_no_connection();
    }
}

static void live_start(atv_sess_t *s) {
    s->given_up = 0;
    s->tries = 0;
    s->next_ms = 0;
}

static void live_on(const char *host, int cfg_port) {
    atv_sess_t *s = sess_get_slot(host);
    if (s->live && s->cfg_port == cfg_port) return;
    if (!s->live) {
        s->live = 1;
        s->fresh = 1; /* also a session that a command opened: not asked yet */
        s->was_up = 0;
        s->state = 0;
        s->shown = s->told = SHOW_GONE;
        s->lost_ms = s->hold_ms = 0;
    }
    s->cfg_port = cfg_port;
    live_start(s);
}

static void live_off(atv_sess_t *s) {
    bg_drop(s);
    s->live = 0;
    if (s->held_cmd == HID_UNKNOWN) sess_close(s);
}

/* A power command is done. Until the Apple TV says that it is on or off as the command wants, its state may be
 * the one from before, and the Hub could take that for the result. heard: s->heard from before the command. */
static void live_command(const char *host, uint32_t heard, atv_hid_cmd_t acknowledged) {
    atv_sess_t *s = sess_find(host);
    if (!s || !s->live) return;
    if (acknowledged != HID_UNKNOWN) {
        s->hold_ms = plg_mono_ms() + HOLD_MS;
        s->hold_on = acknowledged == HID_WAKE;
        s->hold_heard = heard;
        s->hold_asked = 0;
    }
    s->tries = 0;
    if (!is_up(s)) s->next_ms = plg_mono_ms() + 5 * RETRY_UNIT_MS;
}

static int live_holding(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) if (s_sessions[i].live && s_sessions[i].hold_ms) return 1;
    return 0;
}

static void live_hold(atv_sess_t *s, uint64_t now) {
    if (s->heard != s->hold_heard && s->power > 0 && (s->hold_asked || (s->power != 1) == s->hold_on)) {
        s->hold_ms = 0;
    } else if (now >= s->hold_ms && is_up(s) && !s->hold_asked && ask_power(s) == 0) {
        s->hold_asked = 1;
        s->hold_heard = s->heard;
        s->hold_ms = now + HOLD_ASK_MS;
    } else if (now >= s->hold_ms) { /* nobody knows */
        s->hold_ms = 0;
        s->state = 0;
        s->lost_ms = 0;
        if (s->power > 0) s->power = -1;
    }
}

/* Connected, but the Apple TV does not say what its power is. One that is just waking up can miss TVRCSessionStart, and
 * is silent from then on: ask again, soon and then less often, and when that does not help, in a new connection. */
static void live_mute(atv_sess_t *s, uint64_t now, uint64_t *at) {
    static const uint16_t ask_s[] = {2, 2, 25, 30, 120, 300}, connect_s[] = {6, 15, 60, 300};
    if (!is_up(s)) return;
    if (s->power > 0) {
        if (s->mute_said) printf("[*] %s: %s gives its power state again\n", ID, s->host);
        s->mute_ms = 0;
        s->mutes = s->mute_said = 0;
        return;
    }
    if (!s->mute_ms) {
        s->mute_ms = now;
        s->asks = 0;
        s->again_ms = now + (uint64_t)ask_s[0] * MUTE_UNIT_MS;
    }
    /* one that does answer, with nothing that is known, needs no new connection */
    uint64_t connect_ms = s->power < 0 ? s->mute_ms + (uint64_t)connect_s[s->mutes] * MUTE_UNIT_MS : NEVER;
    if (now >= connect_ms) {
        uint64_t busy = busy_until(now);
        if (!busy) {
            printf("[-] %s: still no power state from %s: a new connection\n", ID, s->host);
            sess_close(s);
            s->mute_ms = 0;
            if (s->mutes < 3) s->mutes++;
            s->was_up = 0;
            if (!s->lost_ms) s->lost_ms = now;
            s->next_ms = now;
            return;
        }
        connect_ms = busy;
    }
    if (now >= s->again_ms) {
        if (!s->mute_said) printf("[-] %s: no power state from %s: asking again\n", ID, s->host);
        s->mute_said = 1;
        if (s->asks < 5) s->asks++;
        s->again_ms = now + (uint64_t)ask_s[s->asks] * MUTE_UNIT_MS;
        int r = s->power < 0 ? send_tvrc(s, new_xid(s)) : 0;
        if (r == 0) r = ask_power(s);
        if (r == 0 && s->power < 0) r = subscribe_power(s);
        if (r != 0) {
            sess_close(s);
            return;
        }
    }
    soonest(at, connect_ms);
    soonest(at, s->again_ms);
}

static void live_one(atv_sess_t *s, uint64_t now, uint64_t *at) {
    if (is_up(s) && s->fresh) {
        s->fresh = 0;
        if (s->was_up && !s->lost_ms) s->lost_ms = now; /* a command replaced the session */
        s->was_up = 1;
        s->given_up = 0;
        s->up_ms = now;
        s->mute_ms = 0;
        if (ask_power(s) != 0 || subscribe_power(s) != 0) sess_close(s);
    }
    if (is_up(s) && s->check_ms) {
        if (s->rx_ms >= s->check_ms) s->check_ms = 0;
        else if (now >= s->check_ms + ANSWER_MS) sess_close(s);
    } else if (is_up(s) && now >= s->rx_ms + QUIET_MS) {
        s->check_ms = now;
        if (ask_power(s) != 0) sess_close(s);
    }
    if (s->hold_ms) live_hold(s, now);
    live_mute(s, now, at);
    if (!is_up(s) && s->was_up) {
        s->was_up = 0;
        printf("[-] %s: lost the connection to %s\n", ID, s->host);
        if (!s->lost_ms) s->lost_ms = now;
        if (now >= s->up_ms + STEADY_MS) s->tries = 0;
        live_later(s);
    }
    if (is_up(s) && s->power >= 0) {
        s->state = (int8_t)s->power;
        s->lost_ms = 0;
    }
    if (s->lost_ms && now >= s->lost_ms + LOST_MS) {
        s->state = 0;
        s->lost_ms = 0;
    }
    if (s->state > 0) s->shown = s->state == 1 ? SHOW_OFF : SHOW_ON;
    else s->shown = is_up(s) && (s->power >= 0 || now >= s->up_ms + SETTLE_MS) ? SHOW_UNKNOWN : SHOW_GONE;

    if (is_up(s)) {
        soonest(at, s->check_ms ? s->check_ms + ANSWER_MS : s->rx_ms + QUIET_MS);
        if (s->power < 0 && now < s->up_ms + SETTLE_MS) soonest(at, s->up_ms + SETTLE_MS);
    } else if (!s->given_up && s_bg.phase == BG_IDLE && !(s_pair.fd >= 0 && plg_streq(s_pair.host, s->host))) {
        atv_cred_t cred;
        uint64_t busy = busy_until(now), next = busy > s->next_ms ? busy : s->next_ms;
        if (now < next) {
            soonest(at, next);
        } else if (cred_load(s->host, &cred) != 0) {
            s->given_up = 1;
            printf("[-] %s: %s is not paired: no power state\n", ID, s->host);
        } else {
            bg_start(s);
        }
    }
    if (s->hold_ms) soonest(at, s->hold_ms);
    if (s->lost_ms) soonest(at, s->lost_ms + LOST_MS);
}

/* Starts what is due. When there is more: at that time. */
static uint64_t live_step(void) {
    uint64_t at = NEVER;
    for (int i = 0; i < MAX_SESSIONS; i++) if (s_sessions[i].live) live_one(&s_sessions[i], plg_mono_ms(), &at);
    if (s_bg.phase != BG_IDLE) soonest(&at, s_bg.until);
    return at;
}

/* Will the first state of an Apple TV be known in a moment? */
static int live_starting(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
        const atv_sess_t *s = &s_sessions[i];
        if (s->live && !s->given_up && !s->tries && s->shown == SHOW_GONE) return 1;
    }
    return 0;
}

/* =========================================================================
 * The Hub's device list, and reports of the state of its devices
 *
 * Read when the plugin starts and after a config_changed, never on a timer.
 * ========================================================================= */
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 2000 /* at most one report in this time */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000 /* a report at least this often: the Hub wants one every 30 s */
#endif
#define MAX_HUB_DEVS 8     /* that are reported, on at most MAX_LIVE Apple TVs */
#define MAX_KNOWN 32
#define SILENT_MS 45000    /* never without a report for longer, whatever they wait for */

typedef struct { char id[64], host[64]; int port; } hdev_t;
typedef struct { uint32_t id, host; } known_t; /* hashes of a device's id and host */

static struct {
    int on;            /* this Hub takes reports */
    hdev_t dev[MAX_HUB_DEVS];
    int n;
    known_t known[MAX_KNOWN]; /* every device of this plugin in the list, reported or not */
    int n_known;       /* MAX_KNOWN + 1: more than fit */
    known_t asked[MAX_HUB_DEVS]; /* that got their extra read since the last config_changed */
    int n_asked;
    int have, again;   /* the list was read; read it once more after this one */
    int dirty, told;   /* a change to report; the last report had devices */
    uint64_t reported; /* 0: never */
    uint64_t first;    /* the first report waits until then, for the state of the Apple TVs */
} s_hub;
static inv_t s_inv; /* main() sets .fd to -1 */
/* The list being read. Devices that are reported already come first, so a new one never takes the place of one. */
static struct {
    struct { hdev_t d; int rank; } dev[2 * MAX_HUB_DEVS]; /* rank 0: as before, 1: with another host, 2: new */
    int n, n_new, n_known;
    known_t known[MAX_KNOWN];
} s_read;

static uint32_t hash_of(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint32_t)tolower((unsigned char)*s)) * 16777619u;
    return h;
}

static void too_many(const hdev_t *d) {
    printf("[-] %s: device %s (%s) gets no state: at most %d devices on %d Apple TVs\n", ID, d->id, d->host, MAX_HUB_DEVS, MAX_LIVE);
}

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    hdev_t d;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    if (!cfg[0]) cfg = dev;
    plg_json_str(dev, "id", d.id, sizeof(d.id));
    plg_json_str(cfg, "host", d.host, sizeof(d.host));
    if (!d.host[0]) plg_json_str(cfg, "ip_address", d.host, sizeof(d.host));
    d.port = (int)plg_json_num(cfg, "port", 0, 1, 65535);
    if (!d.id[0] || !d.host[0]) return;
    if (s_read.n_known < MAX_KNOWN) s_read.known[s_read.n_known] = (known_t){hash_of(d.id), hash_of(d.host)};
    if (s_read.n_known <= MAX_KNOWN) s_read.n_known++;

    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return; /* the Hub refuses its state */
    for (int i = 0; i < s_read.n; i++) if (strcmp(s_read.dev[i].d.id, d.id) == 0) return; /* twice: the Hub refuses the whole report */
    int rank = 2;
    for (int i = 0; i < s_hub.n; i++) if (strcmp(s_hub.dev[i].id, d.id) == 0) rank = !plg_streq(s_hub.dev[i].host, d.host);
    if (rank == 2 && s_read.n_new == MAX_HUB_DEVS) {
        too_many(&d);
        return;
    }
    s_read.n_new += rank == 2;
    s_read.dev[s_read.n].d = d;
    s_read.dev[s_read.n++].rank = rank;
}

static void list_done(void) {
    hdev_t now[MAX_HUB_DEVS];
    int n = 0, hosts = 0;
    memset(now, 0, sizeof(now));
    for (int rank = 0; rank < 3; rank++) {
        for (int i = 0; i < s_read.n; i++) {
            const hdev_t *d = &s_read.dev[i].d;
            if (s_read.dev[i].rank != rank) continue;
            int same = 0;
            for (int k = 0; k < n; k++) same |= plg_streq(now[k].host, d->host);
            if (n == MAX_HUB_DEVS || (!same && hosts == MAX_LIVE)) {
                too_many(d);
                continue;
            }
            hosts += !same;
            snprintf(now[n].id, sizeof(now[n].id), "%s", d->id);
            snprintf(now[n].host, sizeof(now[n].host), "%s", d->host);
            now[n].port = d->port;
            n++;
        }
    }
    if (n != s_hub.n || memcmp(now, s_hub.dev, sizeof(now)) != 0) {
        s_hub.dirty = 1;
        printf("[*] %s: %d device(s) with this plugin as state source\n", ID, n);
    }
    memcpy(s_hub.dev, now, sizeof(now));
    s_hub.n = n;
    memcpy(s_hub.known, s_read.known, sizeof(s_hub.known));
    s_hub.n_known = s_read.n_known;
    if (!s_hub.have) s_hub.first = plg_mono_ms() + SETTLE_MS;
    s_hub.have = 1;

    /* first those that are gone, so that there is a slot for each new one */
    for (int i = 0; i < MAX_SESSIONS; i++) {
        int in = 0;
        for (int k = 0; k < n; k++) in |= plg_streq(now[k].host, s_sessions[i].host);
        if (s_sessions[i].live && !in) live_off(&s_sessions[i]);
    }
    for (int k = 0; k < n; k++) {
        int seen = 0; /* the port of the first device counts */
        for (int i = 0; i < k; i++) seen |= plg_streq(now[i].host, now[k].host);
        if (!seen) live_on(now[k].host, now[k].port);
    }
}

/* Goes on with the read in progress (revents: of its socket, 0 when nothing happened) */
static void list_step(short revents) {
    if (s_inv.fd < 0) return;
    if (inv_step(&s_inv, revents, inv_device)) list_done();
    else if (s_inv.fd < 0) printf("[-] %s: the Hub's device list was not read, again in 5 s\n", ID);
    if (s_inv.fd < 0 && s_hub.again) s_inv.next = s_hub.again = 0;
}

static void list_ask(void) {
    if (s_inv.fd >= 0) s_hub.again = 1; /* what is being read may be from before the change */
    else s_inv.next = 0;
}

static void on_hub_event(const char *name, const char *buf) {
    if (!s_hub.on) return;
    if (strcmp(name, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
        s_hub.n_asked = 0;
        list_ask();
        return;
    }
    if (strcmp(name, "command_sent") == 0) {
        char dev[64], pwr[16];
        plg_json_str(buf, "device", dev, sizeof(dev));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        if (!pwr[0]) return;
        for (int i = 0; i < s_hub.n; i++) {
            if (strcmp(s_hub.dev[i].id, dev) == 0 || plg_json_has(buf, "linkedTo", s_hub.dev[i].id)) {
                atv_sess_t *s = sess_find(s_hub.dev[i].host);
                if (s && is_up(s) && !s->ask_xid && ask_power(s) != 0) sess_close(s);
            }
        }
    }
}

/* Parse top-level integer "port" inside a NUL-terminated params object.
 * Returns 0 on success (*has_port = 0 if absent or null), -1 if invalid or outside 0..65535. */
static int parse_strict_port(const char *params, int *has_port, int *port_out) {
    *has_port = 0;
    *port_out = 0;
    if (!params) return 0;
    int depth = 0;
    for (const char *p = params; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        else if (*p == '"') {
            const char *key = p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return -1;
            const char *v = p + 1;
            while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
            if (depth == 1 && *v == ':' && p - key == 5 && strncmp(key, "\"port\"", 6) == 0) {
                for (v++; *v == ' ' || *v == '\t' || *v == '\r' || *v == '\n'; v++) {}
                if (strncmp(v, "null", 4) == 0 &&
                    (v[4] == ',' || v[4] == '}' || v[4] == ' ' || v[4] == '\t' || v[4] == '\r' || v[4] == '\n'))
                    return 0;
                if (*v < '0' || *v > '9') return -1;
                unsigned long val = 0;
                while (*v >= '0' && *v <= '9') {
                    val = val * 10 + (unsigned long)(*v - '0');
                    if (val > 65535) return -1;
                    v++;
                }
                while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
                if (*v != ',' && *v != '}') return -1;
                *has_port = 1;
                *port_out = (int)val;
                return 0;
            }
        }
    }
    return 0;
}

static void handle_setup(int sfd, const char *buf) {
    char req_id[64], action[64];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    if (plg_streq(action, "get_config")) {
        plg_setup_reply(sfd, req_id, 1, NULL,
                        "{\"message\":\"Enter Apple TV IP/host and optional port (0 = mDNS auto) to inspect Companion Link status.\"}");
        return;
    }
    char params_buf[1024];
    int has_params = 0;
    if (plg_setup_params(buf)) {
        if (plg_setup_params_copy(buf, params_buf, sizeof(params_buf)) != 0) {
            plg_setup_reply(sfd, req_id, 0, "Invalid setup params", NULL);
            return;
        }
        has_params = 1;
    }
    char host[64] = "", mac[32] = "";
    int port = 0, has_port = 0;
    if (has_params) {
        plg_json_str(params_buf, "host", host, sizeof(host));
        plg_json_str(params_buf, "mac", mac, sizeof(mac));
        if (parse_strict_port(params_buf, &has_port, &port) != 0) {
            plg_setup_reply(sfd, req_id, 0, "Port must be an integer from 0 to 65535", NULL);
            return;
        }
    }
    if (!host[0] && s_hub.n > 0) {
        snprintf(host, sizeof(host), "%s", s_hub.dev[0].host);
        if (!has_port) port = s_hub.dev[0].port;
    } else if (!has_port && host[0]) {
        for (int i = 0; i < s_hub.n; i++) {
            if (plg_streq(s_hub.dev[i].host, host)) {
                port = s_hub.dev[i].port;
                break;
            }
        }
    }
    if (plg_streq(action, "status") || plg_streq(action, "apply_config")) {
        int is_apply = plg_streq(action, "apply_config");
        if (is_apply && !host[0]) {
            plg_setup_reply(sfd, req_id, 0, "Hostname or IP address is required", NULL);
            return;
        }
        if (host[0] && !plg_host_name_ok(host)) {
            plg_setup_reply(sfd, req_id, 0, "Invalid hostname or IP address", NULL);
            return;
        }
        char use_mac[18] = "";
        unsigned char mac_raw[6];
        if (mac[0]) {
            if (wol_parse_mac(mac, mac_raw) != 0) {
                plg_setup_reply(sfd, req_id, 0, "Invalid MAC address", NULL);
                return;
            }
            wol_format_mac(mac_raw, use_mac);
        } else if (host[0]) {
            char learned_mac[32] = "", mpath[256];
            snprintf(mpath, sizeof(mpath), "%s/mac-%s", s_data_dir, host);
            plg_read_file(mpath, learned_mac, sizeof(learned_mac));
            if (learned_mac[0] && wol_parse_mac(learned_mac, mac_raw) == 0)
                wol_format_mac(mac_raw, use_mac);
        }
        atv_sess_t *s = host[0] ? sess_find(host) : NULL;
        atv_cred_t cred;
        int paired = host[0] ? (cred_load(host, &cred) == 0) : 0;
        const char *st_txt = !s ? "disconnected" : s->power == 1 ? "asleep (off)" :
                             s->power == 2 ? "screensaver (on)" : s->power == 3 ? "awake (on)" :
                             s->power == 4 ? "idle (on)" : "connected (power unknown)";
        char msg[400], msg_esc[2400], h_esc[384], data[3400];
        snprintf(msg, sizeof(msg), "Paired: %s; Apple TV %s: %s (port %d%s%s)",
                 paired ? "yes" : "no",
                 host[0] ? host : "(none)", st_txt, s && s->port ? s->port : port,
                 use_mac[0] ? ", MAC " : "", use_mac[0] ? use_mac : "");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        plg_json_escape(host, h_esc, sizeof(h_esc));
        int dn;
        if (is_apply) {
            dn = snprintf(data, sizeof(data),
                          "{\"message\":\"%s\",\"paired\":%s,"
                          "\"values\":{\"host\":\"%s\",\"port\":%d,\"mac\":\"%s\"},"
                          "\"device_config\":{\"host\":\"%s\",\"port\":%d%s%s%s}}",
                          msg_esc, paired ? "true" : "false", h_esc, port, use_mac, h_esc, port,
                          use_mac[0] ? ",\"mac\":\"" : "", use_mac[0] ? use_mac : "", use_mac[0] ? "\"" : "");
        } else {
            dn = snprintf(data, sizeof(data),
                          "{\"message\":\"%s\",\"paired\":%s,"
                          "\"values\":{\"host\":\"%s\",\"port\":%d,\"mac\":\"%s\"}}",
                          msg_esc, paired ? "true" : "false", h_esc, port, use_mac);
        }
        if (dn <= 0 || (size_t)dn >= sizeof(data) || plg_setup_reply(sfd, req_id, 1, NULL, data) != 0)
            plg_setup_reply(sfd, req_id, 0, "setup reply too large", NULL);
        return;
    }
    plg_setup_reply(sfd, req_id, 0, "unknown setup action", NULL);
}

/* A command for a device that is not in the list, or has another host there: a config_changed got lost, or
 * this Hub sends none. One extra read for each Apple TV until the next config_changed. */
static void list_check(const plg_msg_t *m) {
    if (!s_hub.on || !s_hub.have || s_inv.fd >= 0 || s_inv.next != NEVER || !m->device_id[0]) return;
    if (s_hub.n_known > MAX_KNOWN || s_hub.n_asked == MAX_HUB_DEVS) return;
    known_t k = {hash_of(m->device_id), hash_of(m->host)};
    for (int i = 0; i < s_hub.n_known; i++) if (s_hub.known[i].id == k.id && s_hub.known[i].host == k.host) return;
    for (int i = 0; i < s_hub.n_asked; i++) if (s_hub.asked[i].id == k.id || s_hub.asked[i].host == k.host) return;
    s_hub.asked[s_hub.n_asked++] = k;
    printf("[*] %s: device %s (%s) is not in the list: read once more\n", ID, m->device_id, m->host);
    list_ask();
}

/* All devices in one report: the Hub takes one left out as unknown. None left: one empty report. */
static void state_report(int fd) {
    for (int i = 0; i < s_hub.n; i++) {
        const atv_sess_t *s = sess_find(s_hub.dev[i].host); /* live_on() keeps it there */
        int show = !s ? SHOW_GONE : s->hold_ms ? SHOW_UNKNOWN : s->shown;
        hub_state_t st = {.id = s_hub.dev[i].id, .available = show != SHOW_GONE, .volume = -1, .muted = -1,
                          .power = show == SHOW_ON ? "on" : show == SHOW_OFF ? "off" : "unknown"};
        hub_state_add(&st);
    }
    for (int i = 0; i < MAX_SESSIONS; i++) s_sessions[i].told = s_sessions[i].hold_ms ? -1 : s_sessions[i].shown;
    hub_state_send(fd, ID);
    s_hub.reported = plg_mono_ms();
    s_hub.told = s_hub.n > 0;
    s_hub.dirty = 0;
}

/* Starts what is due. The time until there is more, at most timeout_ms. */
static int hub_step(int fd, int timeout_ms) {
    if (!s_hub.on) return timeout_ms;
    uint64_t at = live_step(), now = plg_mono_ms();
    if (s_inv.fd < 0 && now >= s_inv.next) {
        memset(&s_read, 0, sizeof(s_read));
        inv_start(&s_inv);
        if (s_inv.fd >= 0) s_inv.next = NEVER; /* not again after a minute; a read that fails sets it */
    }
    if (s_hub.n || s_hub.told) {
        int dirty = s_hub.dirty;
        for (int i = 0; i < MAX_SESSIONS; i++) dirty |= s_sessions[i].live && s_sessions[i].shown != s_sessions[i].told;
        uint64_t due = s_hub.reported ? s_hub.reported + (dirty ? REPORT_GAP_MS : HEARTBEAT_MS) : live_starting() ? s_hub.first : 0;
        if (s_hub.reported && live_holding()) due = s_hub.reported + SILENT_MS;
        if (now >= due) {
            state_report(fd);
            due = s_hub.told ? now + REPORT_GAP_MS : NEVER;
        }
        soonest(&at, due);
    }
    if (s_inv.fd >= 0) soonest(&at, s_inv.deadline);
    else soonest(&at, s_inv.next);
    return at <= now ? 0 : at - now < (uint64_t)timeout_ms ? (int)(at - now) : timeout_ms;
}

static int recv_poll_all(int sfd, char *buf, size_t sz, int timeout_ms) {
    struct pollfd pfds[4 + MAX_SESSIONS];
    int sess_map[1 + MAX_SESSIONS];
    pfds[0].fd = sfd;
    pfds[0].events = POLLIN;
    int nfds = 1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].used && s_sessions[i].fd >= 0) {
            pfds[nfds].fd = s_sessions[i].fd;
            pfds[nfds].events = POLLIN;
            sess_map[nfds] = i;
            nfds++;
        }
    }
    int list = nfds; /* the Hub's device list; ignored by poll() when it is not being read */
    pfds[list] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
    struct pollfd *bg = &pfds[list + 1]; /* the connection attempt in the background */
    bg_poll(bg);
    int pr = poll(pfds, (nfds_t)nfds + 3, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0) bg[0].revents = bg[1].revents = 0;
    list_step(pr > 0 ? pfds[list].revents : 0);
    if (pr == 0) {
        bg_step(bg);
        return 0;
    }

    for (int k = 1; k < nfds; k++) {
        if (pfds[k].revents & (POLLIN | POLLERR | POLLHUP)) {
            atv_sess_t *s = &s_sessions[sess_map[k]];
            uint8_t rx[RX_FRAME_MAX];
            size_t rlen = 0;
            int rr = 0;
            if ((pfds[k].revents & (POLLERR | POLLHUP)) && !(pfds[k].revents & POLLIN)) {
                sess_close(s);
            } else if ((rr = s->skip_left ? skip_pending(s) : enc_recv(s, rx, &rlen, 200)) < 0) {
                if (s_debug) printf("[d] %s: session closed by %s\n", ID, s->host);
                sess_close(s);
            } else if (rr == RX_MESSAGE && rlen) {
                opack_doc_t doc;
                int root = opack_parse(&doc, rx, rlen);
                if (root >= 0) on_event(s, &doc, root);
            }
        }
    }

    if (!(pfds[0].revents & POLLIN)) { /* a command goes before a handshake */
        bg_step(bg);
        return 0;
    }
    ssize_t n = recv(sfd, buf, sz - 1, 0);
    if (n < 0) return errno == EINTR ? 0 : -1;
    buf[n] = '\0';
    return 1;
}

/* =========================================================================
 * Main Daemon Loop
 * ========================================================================= */
int main(int argc, char **argv) {
    char sock_path[128];
    int sfd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (sfd < 0) return 1;

    s_debug = getenv("ATV_DEBUG") != NULL;
    s_data_dir = plg_data_dir(ID);
    sess_init_all();
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    s_hub.on = hub && hub[0];
    s_inv.fd = -1;
    int command = 0;

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (command) { /* the one before is done */
            command = 0;
            s_command_ms = now;
            s_io_until = 0;
        }
        int has_held = 0;
        for (int i = 0; i < MAX_SESSIONS; i++) {
            atv_sess_t *s = &s_sessions[i];
            if (!s->used || s->held_cmd == HID_UNKNOWN) continue;
            if (now - s->held_last_ms > PLG_HOLD_DEADLINE_MS) {
                atv_hid_cmd_t cmd = s->held_cmd;
                s->held_cmd = HID_UNKNOWN;
                if (s->fd >= 0) send_hid_event(s, cmd, COMP_BTN_UP);
            } else {
                has_held = 1;
            }
        }
        for (int i = 0; i < MAX_SESSIONS; i++) {
            atv_sess_t *s = &s_sessions[i];
            if (s->used && s->fd >= 0 && s->skip_left && now > s->skip_until_ms) {
                if (s_debug) printf("[d] %s: gave up on a message of %s that stopped halfway\n", ID, s->host);
                sess_close(s);
            }
        }
        if (s_pair.fd >= 0 && now > s_pair.until_ms) pair_close();

        int rr = recv_poll_all(sfd, buf, sizeof(buf), hub_step(sfd, has_held ? 100 : 1000));
        if (rr < 0) break;
        if (rr == 0) continue;

        char event[32];
        if (plg_event(buf, event, sizeof(event))) { /* before anything else: its data may hold a "command" */
            on_hub_event(event, buf);
            continue;
        }

        plg_msg_t m;
        plg_parse(buf, &m);
        if (plg_streq(m.command, "setup")) {
            handle_setup(sfd, buf);
            continue;
        }
        if (m.stale) continue;
        command = 1;

        int cfg_port = (int)plg_json_int(buf, "port", 0);

        if (plg_streq(m.action, "finish_pair") || plg_streq(m.action, "pin")) {
            char pin[32] = {0};
            plg_json_str(buf, "pin", pin, sizeof(pin));
            if (!pin[0]) plg_json_str(buf, "value", pin, sizeof(pin));
            do_finish_pair(m.host, cfg_port, pin);
            continue;
        }
        if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "start") || plg_streq(m.command, "Pair")) {
            do_start_pair(m.host, cfg_port);
            continue;
        }

        if (!m.host[0]) continue;
        list_check(&m); /* only plans it: the command comes first */
        s_io_until = plg_mono_ms() + COMMAND_LIMIT_MS;

        /* One-shot commands: power, connect/disconnect, apps */
        int is_conn = plg_streq(m.command, "Connect") || plg_streq(m.command, "Disconnect");
        int is_power = plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerOff") ||
                       plg_streq(m.command, "PowerToggle") || plg_streq(m.command, "WakeOnLan");
        int is_app = plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:") ||
                     plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://");

        if ((is_conn || is_power || is_app) && !plg_once(&m)) continue;

        if (plg_streq(m.command, "Disconnect")) {
            atv_sess_t *s = sess_find(m.host);
            if (!s || !s->live) {
                sess_close(s);
            } else if (s->held_cmd != HID_UNKNOWN) { /* the session goes on: it follows the power */
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = HID_UNKNOWN;
            }
            plg_reply(sfd, &m, 1, NULL);
            continue;
        }
        if (plg_streq(m.command, "Connect")) {
            atv_sess_t *s = NULL;
            int ok = sess_connect(m.host, cfg_port, &s) == 0;
            plg_reply(sfd, &m, ok, ok ? NULL : "connect failed");
            continue;
        }

        if (is_power) {
            char mac[32] = {0};
            plg_json_str(buf, "mac", mac, sizeof(mac));
            if (plg_streq(m.command, "WakeOnLan")) {
                int ok = wol_wake(s_data_dir, m.host, mac, "", 0) == 0;
                plg_reply(sfd, &m, ok, ok ? NULL : "no MAC address known");
                continue;
            }
            int prc = power_command(m.command, m.host, cfg_port, mac);
            int ok = prc == 0 || prc == 2;
            const char *why = ok ? NULL : prc == 1 ? "declined by Apple TV" :
                              plg_streq(m.command, "PowerOff") ? "Apple TV unreachable" :
                              "Apple TV unreachable and no MAC known for Wake-on-LAN";
            plg_reply(sfd, &m, ok, why);
            continue;
        }

        if (is_app) {
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) != 0) {
                plg_reply(sfd, &m, 0, "connect failed");
                continue;
            }
            int rc;
            if (plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://")) {
                rc = send_launch_app(s, m.command, 1);
            } else {
                const char *arg = plg_prefix(m.command, "app:") ? m.command + 4 : m.command + 7;
                const char *bundle = atv_resolve_app(arg);
                if (bundle) rc = send_launch_app(s, bundle, 0);
                else {
                    printf("[-] %s: unknown app '%s'\n", ID, arg);
                    rc = -1;
                }
            }
            plg_reply(sfd, &m, rc == 0, rc == 0 ? NULL : (rc == 1 ? "refused by Apple TV" : "app launch failed"));
            continue;
        }

        /* App Switcher: two Home clicks back to back, as a double press of the Siri Remote's TV
         * button: one key or screen button for it on any remote */
        int is_switcher = plg_streq(m.command, "AppSwitcher");
        const atv_media_map_t *media = is_switcher ? NULL : atv_map_media(m.command);
        if (is_switcher || media) {
            if (!plg_once(&m)) continue; /* one request each: holds and releases add nothing */
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) != 0) {
                plg_reply(sfd, &m, 0, "connect failed");
                continue;
            }
            if (s->held_cmd != HID_UNKNOWN) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = HID_UNKNOWN;
            }
            if (is_switcher) {
                int r = 0;
                for (int i = 0; i < 2; i++) {
                    r = send_hid_request(s, HID_HOME, COMP_BTN_DOWN);
                    if (r != 0) break;
                    r = send_hid_request(s, HID_HOME, COMP_BTN_UP);
                    if (r != 0) break;
                }
                plg_reply(sfd, &m, r == 0, r == 0 ? NULL : (r == 1 ? "declined by Apple TV" : "command failed"));
                continue;
            }
            int r = send_media_cmd(s, media->mcc, media->skip_s);
            if (r == 1 && media->mcc == MCC_PLAY) {
                int hr = send_hid_request(s, HID_PLAY_PAUSE, COMP_BTN_DOWN);
                if (hr == 0) hr = send_hid_request(s, HID_PLAY_PAUSE, COMP_BTN_UP);
                r = hr;
            } else if (r == 1 && s_debug) {
                printf("[d] %s: %s: the Apple TV declined it\n", ID, m.command);
            }
            plg_reply(sfd, &m, r == 0, r == 0 ? NULL : (r == 1 ? "declined by Apple TV" : "command failed"));
            continue;
        }

        atv_hid_cmd_t hcmd = atv_map_command(m.command);
        if (hcmd == HID_UNKNOWN) {
            printf("[-] %s: unknown command '%s'\n", ID, m.command);
            plg_reply(sfd, &m, 0, "unknown command");
            continue;
        }

        atv_sess_t *s = NULL;
        if (sess_connect(m.host, cfg_port, &s) != 0) {
            if (plg_once(&m)) plg_reply(sfd, &m, 0, "connect failed");
            continue;
        }

        if (m.is_press) {
            if (s->held_cmd != HID_UNKNOWN && s->held_cmd != hcmd) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
            }
            s->held_cmd = hcmd;
            s->held_last_ms = plg_mono_ms();
            int r = send_hid_request(s, hcmd, COMP_BTN_DOWN);
            plg_reply(sfd, &m, r == 0, r == 0 ? NULL : (r == 1 ? "declined by Apple TV" : "command failed"));
        } else if (m.is_repeat) {
            if (s->held_cmd != hcmd) {
                if (s->held_cmd != HID_UNKNOWN) send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = hcmd;
                send_hid_event(s, hcmd, COMP_BTN_DOWN);
            }
            s->held_last_ms = plg_mono_ms();
        } else if (m.is_release) {
            if (s->held_cmd == hcmd) s->held_cmd = HID_UNKNOWN;
            send_hid_event(s, hcmd, COMP_BTN_UP);
        } else {
            if (s->held_cmd != HID_UNKNOWN) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = HID_UNKNOWN;
            }
            int r = send_hid_request(s, hcmd, COMP_BTN_DOWN);
            if (r == 0) r = send_hid_request(s, hcmd, COMP_BTN_UP);
            plg_reply(sfd, &m, r == 0, r == 0 ? NULL : (r == 1 ? "declined by Apple TV" : "command failed"));
        }
    }

    pair_close();
    bg_stop();
    if (s_inv.fd >= 0) close(s_inv.fd);
    for (int i = 0; i < MAX_SESSIONS; i++) sess_close(&s_sessions[i]);
    close(sfd);
    unlink(sock_path);
    printf("[*] %s: stopped\n", ID);
    return 0;
}
