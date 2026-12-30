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

#define ID "apple-tv"
#define COMPANION_LINK_NAME "harmony-ng"
#define MAX_SESSIONS 4
#define MAX_PORT_CACHE 8
#define CONNECT_BACKOFF_MS 3000
#define PAIR_TIMEOUT_MS 120000
#define RX_TIMEOUT_MS 2500
#define OPTIONAL_TIMEOUT_MS 1000 /* for the answer to a message that an Apple TV may not know */
#define BODY_TIMEOUT_MS 1000     /* for the rest of a message of which the header is in */
#define RX_FRAME_MAX 4096        /* longest message that is read; a longer one is discarded */
#define SKIP_FRAME_MAX 1048576   /* longest message that is discarded: beyond it the session closes */
#define SKIP_TIMEOUT_MS 5000     /* to receive all of a message that is discarded */

static const char *s_data_dir = NULL;
static int s_debug = 0;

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
    int discovered = atv_mdns_discover_port(host, 1200, 3, s_debug, ID);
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
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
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
} atv_sess_t;

static atv_sess_t s_sessions[MAX_SESSIONS];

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
    s->next_xid = 1;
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
        uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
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

/* Every event of the Apple TV, also one that comes in while a command waits for its answer.
 * Nothing uses them yet. */
static void on_event(const atv_sess_t *s, const opack_doc_t *doc, int root) {
    const opack_node_t *tn = opack_dict_get(doc, root, "_t");
    const opack_node_t *in = opack_dict_get(doc, root, "_i");
    if (!tn || tn->type != OPACK_INT || tn->ival != COMP_MSG_EVENT || !in || in->type != OPACK_STR) return;
    if (s_debug) printf("[d] %s: event %.*s from %s\n", ID, (int)(in->len < 40 ? in->len : 40), (const char *)in->ptr, s->host);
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
}

/* Is this message the answer to request xid? */
static int is_answer(const opack_doc_t *doc, int root, uint32_t xid) {
    const opack_node_t *tn = opack_dict_get(doc, root, "_t");
    const opack_node_t *xn = opack_dict_get(doc, root, "_x");
    return tn && tn->type == OPACK_INT && tn->ival == COMP_MSG_RESPONSE &&
           xn && xn->type == OPACK_INT && (uint32_t)xn->ival == xid;
}

/* rx takes RX_FRAME_MAX bytes: resp_doc points into it */
static int sess_send_opack_req(atv_sess_t *s, opack_buf_t *op, uint32_t xid,
                               opack_doc_t *resp_doc, int *resp_root, uint8_t *rx) {
    if (enc_send(s, op->buf, op->len) != 0) return -1;
    uint64_t deadline = plg_mono_ms() + RX_TIMEOUT_MS;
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
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return -1;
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
    if (tlv_get(pd->ptr, pd->len, TLV_ERROR, &err, 1) >= 1) return -1;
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
    uint64_t deadline = plg_mono_ms() + (uint64_t)timeout_ms;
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
    if (s_debug && r > 0) printf("[d] %s: %s did not answer %s\n", ID, s->host, name);
    if (s_debug && r == 0 && opack_dict_get(&doc, root, "_em")) printf("[d] %s: %s declined %s\n", ID, s->host, name);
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

    uint32_t xid = s->next_xid++;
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
    opack_int(&op, 128);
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

    uint32_t xid = s->next_xid++;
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
 * answers no FetchAttentionState and sends no TVSystemStatus. -1: the session is lost. */
static int sess_start_tvrc(atv_sess_t *s) {
    uint32_t xid = s->next_xid++;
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
    if (enc_send(s, op.buf, op.len) != 0) return -1;
    return await_optional(s, xid, "TVRCSessionStart");
}

/* Did the other side close the connection (and not just leave us waiting)? */
static int peer_closed(int fd) {
    uint8_t b;
    ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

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
    if (s->fail_until_ms && plg_mono_ms() < s->fail_until_ms) return -1;

    int port = resolve_target_port(host, cfg_port, 0);
    int fd = (port > 0) ? plg_tcp_connect(host, port, 2000) : -1;
    if (fd < 0 && cfg_port <= 0) {
        /* Apple TV may have rebooted onto a new ephemeral port: force fresh mDNS lookup */
        port = resolve_target_port(host, 0, 1);
        if (port > 0) fd = plg_tcp_connect(host, port, 2000);
    }
    if (fd < 0) {
        s->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
        return -1;
    }

    s->fd = fd;
    s->port = port;
    int verified = sess_pair_verify(s, &cred) == 0;
    int ok = verified && sess_send_system_info(s, cred.client_id) == 0 &&
             sess_start_companion(s) == 0 && sess_start_tvrc(s) == 0;
    if (verified && !ok && peer_closed(s->fd)) {
        /* an Apple TV that closes the session over one of the two it may not know: once more without them */
        sess_close(s);
        s->fd = plg_tcp_connect(host, port, 2000);
        ok = s->fd >= 0 && sess_pair_verify(s, &cred) == 0 && sess_start_companion(s) == 0;
    }
    if (!ok) {
        sess_close(s);
        s->fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
        return -1;
    }

    s->fail_until_ms = 0;
    wol_learn(s_data_dir, host);
    printf("[*] %s: connected to %s:%d\n", ID, host, port);
    if (out_sess) *out_sess = s;
    return 0;
}

/* =========================================================================
 * Companion Commands (_hidC, _launchApp, FetchAttentionState)
 * ========================================================================= */
/* 0: acknowledged, 1: declined, -1: no answer, so it may or may not have arrived; the session is closed */
static int send_hid_request(atv_sess_t *s, atv_hid_cmd_t cmd, int btn_state) {
    uint32_t xid = s->next_xid++;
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
    uint32_t xid = s->next_xid++;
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
    uint8_t rx_plain[RX_FRAME_MAX];
    if (sess_send_opack_req(s, &op, xid, &doc, NULL, rx_plain) != 0) {
        sess_close(s);
        return -1;
    }
    return 0;
}

/* A Media Control command (_mcc); skip_s != 0 adds SkipBy's seconds. 0 sent and accepted, 1 the
 * Apple TV answered with an error (_em: no app playing, say; the session stays), -1 the session
 * failed (closed). */
static int send_media_cmd(atv_sess_t *s, int mcc, int skip_s) {
    uint32_t xid = s->next_xid++;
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

/* The power state: 1 (asleep), 2 (screensaver), 3 (awake), 4 (idle), 0 when the Apple TV answers without
 * one, -1 when it does not answer. The session is closed only when it is lost. */
static int fetch_attention_state(atv_sess_t *s) {
    uint32_t xid = s->next_xid++;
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

    opack_doc_t doc;
    int root = -1;
    uint8_t rx_plain[RX_FRAME_MAX];
    int r = enc_send(s, op.buf, op.len) != 0 ? -1 : await_answer(s, xid, RX_TIMEOUT_MS, &doc, &root, rx_plain);
    if (r < 0) sess_close(s);
    if (r != 0) return -1;
    int c_idx = opack_dict_get_idx(&doc, root, "_c");
    const opack_node_t *st = opack_dict_get(&doc, c_idx, "state");
    return st && st->type == OPACK_INT && st->ival >= 1 && st->ival <= 4 ? (int)st->ival : 0;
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

static void power_command(const char *command, const char *host, int cfg_port, const char *mac) {
    int toggle = plg_streq(command, "PowerToggle");
    atv_hid_cmd_t cmd = toggle ? power_toggle_cmd(host, cfg_port) : plg_streq(command, "PowerOn") ? HID_WAKE : HID_SLEEP;
    int packet = 0; /* Wake-on-LAN sent, or tried */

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
            return;
        }
        if (cmd == HID_WAKE && !packet) { /* now: connecting can take seconds */
            packet = 1;
            wol_wake(s_data_dir, host, mac, "", 0);
        }
    }
    printf("[-] %s: %s not acknowledged by %s\n", ID, command, host);
    if (cmd != HID_SLEEP && !packet && wol_wake(s_data_dir, host, mac, "", 0) != 0) {
        printf("[-] %s: %s unreachable and no MAC known for Wake-on-LAN\n", ID, host);
    }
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
    sess_close(sess_find(s_pair.host));
    printf("[+] %s: paired with %s\n", ID, s_pair.host);
    pair_close();
    plg_status(ID, 1, "finish_pair", "done", "Paired with Apple TV.", "");
}

/* =========================================================================
 * The Hub's device list, and reports of the state of its devices
 *
 * Read when the plugin starts and after a config_changed, never on a timer. The state is always
 * "unknown": nothing follows the power of an Apple TV yet, and the Hub wants no guess.
 * ========================================================================= */
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 2000 /* at most one report in this time */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000 /* a report at least this often: the Hub wants one every 30 s */
#endif
#define MAX_HUB_DEVS 8     /* that are reported, on at most MAX_SESSIONS Apple TVs */
#define MAX_KNOWN 32
#define NEVER UINT64_MAX

typedef struct { char id[64], host[64]; } hdev_t;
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
} s_hub;
static inv_t s_inv = {.fd = -1};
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
    printf("[-] %s: device %s (%s) gets no state: at most %d devices on %d Apple TVs\n", ID, d->id, d->host, MAX_HUB_DEVS, MAX_SESSIONS);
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
            if (n == MAX_HUB_DEVS || (!same && hosts == MAX_SESSIONS)) {
                too_many(d);
                continue;
            }
            hosts += !same;
            snprintf(now[n].id, sizeof(now[n].id), "%s", d->id);
            snprintf(now[n].host, sizeof(now[n].host), "%s", d->host);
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
    s_hub.have = 1;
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
    if (!s_hub.on || strcmp(name, "config_changed") != 0 || !plg_json_has(buf, "files", "devices")) return;
    s_hub.n_asked = 0;
    list_ask();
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
        hub_state_t st = {.id = s_hub.dev[i].id, .available = 0, .volume = -1, .muted = -1};
        hub_state_add(&st);
    }
    hub_state_send(fd, ID);
    s_hub.reported = plg_mono_ms();
    s_hub.told = s_hub.n > 0;
    s_hub.dirty = 0;
}

/* Starts what is due. The time until there is more, at most timeout_ms. */
static int hub_step(int fd, int timeout_ms) {
    if (!s_hub.on) return timeout_ms;
    uint64_t now = plg_mono_ms(), at = NEVER;
    if (s_inv.fd < 0 && now >= s_inv.next) {
        memset(&s_read, 0, sizeof(s_read));
        inv_start(&s_inv);
        if (s_inv.fd >= 0) s_inv.next = NEVER; /* not again after a minute; a read that fails sets it */
    }
    if (s_hub.n || s_hub.told) {
        at = !s_hub.reported ? 0 : s_hub.reported + (s_hub.dirty ? REPORT_GAP_MS : HEARTBEAT_MS);
        if (now >= at) {
            state_report(fd);
            at = s_hub.told ? now + HEARTBEAT_MS : NEVER;
        }
    }
    if (s_inv.fd >= 0 && s_inv.deadline < at) at = s_inv.deadline;
    if (s_inv.fd < 0 && s_inv.next < at) at = s_inv.next;
    return at <= now ? 0 : at - now < (uint64_t)timeout_ms ? (int)(at - now) : timeout_ms;
}

static int recv_poll_all(int sfd, char *buf, size_t sz, int timeout_ms) {
    struct pollfd pfds[2 + MAX_SESSIONS];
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
    int pr = poll(pfds, (nfds_t)nfds + 1, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    list_step(pr > 0 ? pfds[list].revents : 0);
    if (pr == 0) return 0;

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

    if (!(pfds[0].revents & POLLIN)) return 0;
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

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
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
        if (m.stale) continue;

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

        /* One-shot commands: power, connect/disconnect, apps */
        int is_conn = plg_streq(m.command, "Connect") || plg_streq(m.command, "Disconnect");
        int is_power = plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerOff") ||
                       plg_streq(m.command, "PowerToggle") || plg_streq(m.command, "WakeOnLan");
        int is_app = plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:") ||
                     plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://");

        if ((is_conn || is_power || is_app) && !plg_once(&m)) continue;

        if (plg_streq(m.command, "Disconnect")) {
            sess_close(sess_find(m.host));
            continue;
        }
        if (plg_streq(m.command, "Connect")) {
            atv_sess_t *s = NULL;
            sess_connect(m.host, cfg_port, &s);
            continue;
        }

        if (is_power) {
            char mac[32] = {0};
            plg_json_str(buf, "mac", mac, sizeof(mac));
            if (plg_streq(m.command, "WakeOnLan")) {
                wol_wake(s_data_dir, m.host, mac, "", 0);
                continue;
            }
            power_command(m.command, m.host, cfg_port, mac);
            continue;
        }

        if (is_app) {
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) != 0) continue;
            if (plg_prefix(m.command, "http://") || plg_prefix(m.command, "https://")) {
                send_launch_app(s, m.command, 1);
            } else {
                const char *arg = plg_prefix(m.command, "app:") ? m.command + 4 : m.command + 7;
                const char *bundle = atv_resolve_app(arg);
                if (bundle) send_launch_app(s, bundle, 0);
                else printf("[-] %s: unknown app '%s'\n", ID, arg);
            }
            continue;
        }

        /* App Switcher: two Home clicks back to back, as a double press of the Siri Remote's TV
         * button: one key or screen button for it on any remote */
        int is_switcher = plg_streq(m.command, "AppSwitcher");
        const atv_media_map_t *media = is_switcher ? NULL : atv_map_media(m.command);
        if (is_switcher || media) {
            if (!plg_once(&m)) continue; /* one request each: holds and releases add nothing */
            atv_sess_t *s = NULL;
            if (sess_connect(m.host, cfg_port, &s) != 0) continue;
            if (s->held_cmd != HID_UNKNOWN) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
                s->held_cmd = HID_UNKNOWN;
            }
            if (is_switcher) {
                for (int i = 0; i < 2; i++) {
                    if (send_hid_event(s, HID_HOME, COMP_BTN_DOWN) != 0 ||
                        send_hid_event(s, HID_HOME, COMP_BTN_UP) != 0) break;
                }
                continue;
            }
            int r = send_media_cmd(s, media->mcc, media->skip_s);
            if (r == 1 && media->mcc == MCC_PLAY) {
                /* nothing to resume through Media Control: the toggle starts what is selected
                 * (Pause gets no such fallback: on nothing playing the toggle would start it) */
                if (send_hid_event(s, HID_PLAY_PAUSE, COMP_BTN_DOWN) == 0)
                    send_hid_event(s, HID_PLAY_PAUSE, COMP_BTN_UP);
            } else if (r == 1 && s_debug) {
                printf("[d] %s: %s: the Apple TV declined it\n", ID, m.command);
            }
            continue;
        }

        atv_hid_cmd_t hcmd = atv_map_command(m.command);
        if (hcmd == HID_UNKNOWN) {
            printf("[-] %s: unknown command '%s'\n", ID, m.command);
            continue;
        }

        atv_sess_t *s = NULL;
        if (sess_connect(m.host, cfg_port, &s) != 0) continue;

        if (m.is_press) {
            if (s->held_cmd != HID_UNKNOWN && s->held_cmd != hcmd) {
                send_hid_event(s, s->held_cmd, COMP_BTN_UP);
            }
            s->held_cmd = hcmd;
            s->held_last_ms = plg_mono_ms();
            send_hid_event(s, hcmd, COMP_BTN_DOWN);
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
            if (send_hid_event(s, hcmd, COMP_BTN_DOWN) == 0) {
                send_hid_event(s, hcmd, COMP_BTN_UP);
            }
        }
    }

    pair_close();
    if (s_inv.fd >= 0) close(s_inv.fd);
    for (int i = 0; i < MAX_SESSIONS; i++) sess_close(&s_sessions[i]);
    close(sfd);
    unlink(sock_path);
    printf("[*] %s: stopped\n", ID);
    return 0;
}
