/* Android TV Remote v2 transport adapted from Harmony-NG/harmony-ng-plugins
 * android-tv/android_tv.c @ 8b54e16297a575ea9d3ea359c8067c84a572dabc (MIT, iranl).
 * See vendor/Harmony-NG-LICENSE. JMGO integration: isolated request worker,
 * strict pairing pin, no WOL, no external plugin or inventory polling. */
#define _GNU_SOURCE
#include "plugin.h"
#include "bearssl.h"
#include "remote_worker.h"
#include <sys/prctl.h>
#include <sys/select.h>
#include <ctype.h>
#define ATV_PORT_CONTROL 6466
#define ATV_PORT_PAIR 6467
#define ATV_KEEPIDLE_S 5
#define ATV_KEEPINTVL_S 2
#define ATV_KEEPCNT 3
#define ATV_USER_TIMEOUT_MS 8000
#ifndef TCP_USER_TIMEOUT
#define TCP_USER_TIMEOUT 18
#endif
#ifndef ATV_DATA_DIR
#define ATV_DATA_DIR "/data/harmony/plugin-data/jmgo-n3-ultimate"
#define ATV_DEFAULT_DIR 1
#endif
#ifndef ATV_STATUS
#define ATV_STATUS "/tmp/plugins/jmgo-n3-ultimate.status"
#endif
static int s_debug;
static uint64_t mono_ms(void) { return plg_mono_ms(); }
static uint64_t io_deadline;
static size_t encode_varint(unsigned char *buf, uint64_t val) {
    size_t len = 0;
    while (val >= 0x80) {
        buf[len++] = (unsigned char)((val & 0x7F) | 0x80);
        val >>= 7;
    }
    buf[len++] = (unsigned char)(val & 0x7F);
    return len;
}

/* Reads one field of a protobuf message at p. Returns where the next one starts, NULL when the
 * field is not whole or not valid. val: the number (wire type 0), or the length of the bytes at
 * *data (wire type 2). */
static const unsigned char *read_field(const unsigned char *p, const unsigned char *end, int *field, int *wire,
                                       uint64_t *val, const unsigned char **data) {
    uint64_t v[2] = { 0, 0 };  /* the tag, then the number or the length */
    for (int i = 0; i < 2; i++) {
        int shift = 0;
        do {
            if (p >= end || shift > 63) return NULL;
            v[i] |= (uint64_t)(*p & 0x7F) << shift;
            shift += 7;
        } while (*p++ & 0x80);
        if (i == 0 && (v[0] & 7) != 0 && (v[0] & 7) != 2) break;
    }
    *field = v[0] >> 3 > 0xFFFF ? 0 : (int)(v[0] >> 3);
    *wire = (int)(v[0] & 7);
    *val = v[1];
    *data = p;
    uint64_t skip = *wire == 0 ? 0 : *wire == 2 ? v[1] : *wire == 1 ? 8 : *wire == 5 ? 4 : UINT64_MAX;
    return skip > (uint64_t)(end - p) ? NULL : p + skip;
}

/* What the TV says of its power in a RemoteMessage: 1 on, 0 in standby, -1 nothing (or the message
 * is damaged). It is RemoteStart (Field 40), whose bool "started" (Field 1) is left out when it is
 * false, as protobuf does: an empty RemoteStart is a TV in standby. */
static int parse_remote_start(const unsigned char *msg, size_t len) {
    const unsigned char *end = msg + len, *data, *d2;
    int field, wire, on = -1;
    uint64_t val;
    while (msg < end) {
        msg = read_field(msg, end, &field, &wire, &val, &data);
        if (!msg) return -1;
        if (field != 40 || wire != 2) continue;
        on = 0;
        while (data < msg) {
            data = read_field(data, msg, &field, &wire, &val, &d2);
            if (!data) return -1;
            if (field == 1 && wire == 0) on = val != 0;
        }
    }
    return on;
}

/* Build RemoteKeyInject (Field 10) */
static size_t build_remote_key_inject(unsigned char *out, size_t out_sz, int keycode, int direction) {
    unsigned char payload[32];
    size_t plen = 0;

    payload[plen++] = 0x08;
    plen += encode_varint(&payload[plen], (uint64_t)keycode);

    payload[plen++] = 0x10;
    plen += encode_varint(&payload[plen], (uint64_t)direction);

    size_t total = 0;
    out[total++] = 0x52;
    total += encode_varint(&out[total], plen);
    if (total + plen > out_sz) return 0;
    memcpy(&out[total], payload, plen);
    total += plen;
    return total;
}

/* Build RemoteAppLinkLaunchRequest (Field 90) */
static size_t build_remote_app_link(unsigned char *out, size_t out_sz, const char *app_link) {
    size_t link_len = strlen(app_link);
    unsigned char payload[512];
    size_t plen = 0;

    payload[plen++] = 0x0A;
    plen += encode_varint(&payload[plen], link_len);
    memcpy(&payload[plen], app_link, link_len);
    plen += link_len;

    size_t total = 0;
    out[total++] = 0xD2;
    out[total++] = 0x05;
    total += encode_varint(&out[total], plen);
    if (total + plen > out_sz) return 0;
    memcpy(&out[total], payload, plen);
    total += plen;
    return total;
}

/* Build RemotePingResponse (Field 9) */
static size_t build_ping_response(unsigned char *out, size_t out_sz, uint64_t val1) {
    unsigned char v[10];
    size_t n=encode_varint(v,val1);
    if(n>sizeof(v)||out_sz<n+4)return 0;
    out[0]=(unsigned char)(n+3);
    out[1]=0x4a;out[2]=(unsigned char)(n+1);out[3]=0x08;
    memcpy(out+4,v,n);
    return n+4;
}

/* =========================================================================
 * Client identity: an RSA key and self-signed certificate made on this Hub
 * The key used to be compiled in and published, so every install shared it.
 * ========================================================================= */
#define ATV_KEY_BITS 2048

static unsigned char s_cert[1536];
static size_t s_cert_len = 0;
static unsigned char s_key[2048];
static size_t s_key_len = 0;
static int identity_saved;

static size_t der_len_size(size_t len) {
    return len < 0x80 ? 1 : (len < 0x100 ? 2 : 3);
}

/* Writes tag + length + content at out; content may already sit at out + header size */
static size_t der_put(unsigned char *out, unsigned char tag, const void *content, size_t len) {
    size_t h = 1 + der_len_size(len);
    memmove(out + h, content, len);
    out[0] = tag;
    if (len < 0x80) {
        out[1] = (unsigned char)len;
    } else if (len < 0x100) {
        out[1] = 0x81;
        out[2] = (unsigned char)len;
    } else {
        out[1] = 0x82;
        out[2] = (unsigned char)(len >> 8);
        out[3] = (unsigned char)len;
    }
    return h + len;
}

/* DER INTEGER of an unsigned big-endian number */
static size_t der_uint(unsigned char *out, const unsigned char *num, size_t len) {
    while (len > 1 && num[0] == 0) {
        num++;
        len--;
    }
    unsigned char tmp[520];
    size_t n = 0;
    if (num[0] & 0x80) tmp[n++] = 0;
    memcpy(tmp + n, num, len);
    return der_put(out, 0x02, tmp, n + len);
}

static size_t der_name(unsigned char *out, const char *cn) {
    static const unsigned char oid_cn[] = { 0x06, 0x03, 0x55, 0x04, 0x03 };
    unsigned char atv[96];
    memcpy(atv, oid_cn, sizeof(oid_cn));
    size_t n = sizeof(oid_cn) + der_put(atv + sizeof(oid_cn), 0x0C, cn, strlen(cn));
    unsigned char seq[100];
    size_t sl = der_put(seq, 0x30, atv, n);
    unsigned char set[104];
    size_t tl = der_put(set, 0x31, seq, sl);
    return der_put(out, 0x30, set, tl);
}

/* Self-signed X.509 v3 certificate for pk, signed with sk (sha256WithRSAEncryption).
 * Returns its length, 0 on error. */
static size_t build_self_signed_cert(unsigned char *out, size_t out_sz, const br_rsa_private_key *sk,
                                     const br_rsa_public_key *pk, const unsigned char serial[8]) {
    static const unsigned char version[] = { 0xA0, 0x03, 0x02, 0x01, 0x02 };
    static const unsigned char alg_sig[] = { 0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7,
                                             0x0D, 0x01, 0x01, 0x0B, 0x05, 0x00 };
    static const unsigned char alg_rsa[] = { 0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7,
                                             0x0D, 0x01, 0x01, 0x01, 0x05, 0x00 };
    /* A fixed past start: the Hub clock may be unset at boot */
    static const char not_before[] = "200101000000Z";
    static const char not_after[] = "491231235959Z";

    unsigned char tbs[1100];
    size_t t = 0;
    memcpy(tbs + t, version, sizeof(version));
    t += sizeof(version);
    t += der_uint(tbs + t, serial, 8);
    memcpy(tbs + t, alg_sig, sizeof(alg_sig));
    t += sizeof(alg_sig);
    t += der_name(tbs + t, "atvremote");
    unsigned char val[40];
    size_t vl = der_put(val, 0x17, not_before, 13);
    vl += der_put(val + vl, 0x17, not_after, 13);
    t += der_put(tbs + t, 0x30, val, vl);
    t += der_name(tbs + t, "atvremote");

    unsigned char rsapub[540];
    size_t rl = der_uint(rsapub, pk->n, pk->nlen);
    rl += der_uint(rsapub + rl, pk->e, pk->elen);
    unsigned char bits[560];
    bits[0] = 0;
    size_t bl = 1 + der_put(bits + 1, 0x30, rsapub, rl);
    unsigned char spki[600];
    memcpy(spki, alg_rsa, sizeof(alg_rsa));
    size_t sl = sizeof(alg_rsa) + der_put(spki + sizeof(alg_rsa), 0x03, bits, bl);
    t += der_put(tbs + t, 0x30, spki, sl);

    unsigned char tbs_der[1110];
    size_t tbs_len = der_put(tbs_der, 0x30, tbs, t);

    unsigned char hash[32];
    br_sha256_context hc;
    br_sha256_init(&hc);
    br_sha256_update(&hc, tbs_der, tbs_len);
    br_sha256_out(&hc, hash);
    unsigned char sig[ATV_KEY_BITS / 8 + 1];
    sig[0] = 0;
    if (!br_rsa_i31_pkcs1_sign(BR_HASH_OID_SHA256, hash, sizeof(hash), sk, sig + 1)) return 0;

    unsigned char body[1500];
    size_t b = 0;
    memcpy(body, tbs_der, tbs_len);
    b += tbs_len;
    memcpy(body + b, alg_sig, sizeof(alg_sig));
    b += sizeof(alg_sig);
    b += der_put(body + b, 0x03, sig, sizeof(sig));
    if (b + 4 > out_sz) return 0;
    return der_put(out, 0x30, body, b);
}

static int read_urandom(void *buf, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, (unsigned char *)buf + got, len - got);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return -1;
        }
        got += (size_t)n;
    }
    close(fd);
    return 0;
}

/* Makes a new key pair and certificate into s_key / s_cert. Returns 0 on success. */
static int generate_identity(void) {
    unsigned char seed[48];
    if (read_urandom(seed, sizeof(seed)) != 0) return -1;
    br_hmac_drbg_context rng;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof(seed));

    static unsigned char kbuf_priv[BR_RSA_KBUF_PRIV_SIZE(ATV_KEY_BITS)];
    static unsigned char kbuf_pub[BR_RSA_KBUF_PUB_SIZE(ATV_KEY_BITS)];
    br_rsa_private_key sk;
    br_rsa_public_key pk;
    if (!br_rsa_i31_keygen(&rng.vtable, &sk, kbuf_priv, &pk, kbuf_pub, ATV_KEY_BITS, 65537)) return -1;

    unsigned char d[ATV_KEY_BITS / 8];
    size_t dlen = br_rsa_i31_compute_privexp(d, &sk, 65537);
    if (dlen == 0) return -1;
    if (br_encode_rsa_raw_der(NULL, &sk, &pk, d, dlen) > sizeof(s_key)) return -1;
    s_key_len = br_encode_rsa_raw_der(s_key, &sk, &pk, d, dlen);

    unsigned char serial[8];
    br_hmac_drbg_generate(&rng, serial, sizeof(serial));
    serial[0] = (unsigned char)((serial[0] & 0x7F) | 0x01);
    s_cert_len = build_self_signed_cert(s_cert, sizeof(s_cert), &sk, &pk, serial);
    memset(d, 0, sizeof(d));
    memset(kbuf_priv, 0, sizeof(kbuf_priv));
    return (s_key_len > 0 && s_cert_len > 0) ? 0 : -1;
}

static int read_blob(const char *path, unsigned char *buf, size_t cap, size_t *len) {
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return -1;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return -1;}
    FILE *f=fdopen(fd,"rb");
    if(!f){close(fd);return -1;}
    size_t n = fread(buf, 1, cap, f);
    int more = fgetc(f) != EOF;
    int failed=ferror(f);
    fclose(f);
    if (n == 0 || more || failed) return -1;
    *len = n;
    return 0;
}

static int write_blob(const char *path, const unsigned char *buf, size_t len, mode_t mode) {
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t written=0;
    int failed=fchmod(fd,mode & 0600);
    while(!failed&&written<len){
        ssize_t w=write(fd,buf+written,len-written);
        if(w<0&&errno==EINTR)continue;
        if(w<=0){failed=1;break;}
        written+=(size_t)w;
    }
    if(fsync(fd)!=0)failed=1;
    if(close(fd)!=0)failed=1;
    if(failed||rename(tmp,path)!=0){
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void make_data_dir(void) {
#ifdef ATV_DEFAULT_DIR
    mkdir("/data/harmony", 0755);
    mkdir("/data/harmony/plugin-data", 0755);
#endif
    mkdir(ATV_DATA_DIR, 0700);
}

/* Retry only persistence: never discard a valid generated key because storage is
 * temporarily full or read-only. Do not pair using an identity that cannot survive
 * a restart. */
static int save_identity(void) {
    if (identity_saved) return 0;
    make_data_dir();
    if (write_blob(ATV_DATA_DIR "/key.der", s_key, s_key_len, 0600) != 0 ||
        write_blob(ATV_DATA_DIR "/cert.der", s_cert, s_cert_len, 0644) != 0) {
        printf("[-] jmgo-tv: cannot save the client key to %s (retained in memory)\n", ATV_DATA_DIR);
        return -1;
    }
    identity_saved = 1;
    printf("[+] jmgo-tv: client key saved\n");
    return 0;
}

/* Loads this Hub's identity, or makes one on the first start (a minute or more on the Hub).
 * Returns 1 when a new identity was made (TVs paired before must pair again), 0 when loaded,
 * -1 on error. */
static int load_identity(void) {
    if (read_blob(ATV_DATA_DIR "/key.der", s_key, sizeof(s_key), &s_key_len) == 0 &&
        read_blob(ATV_DATA_DIR "/cert.der", s_cert, sizeof(s_cert), &s_cert_len) == 0) {
        int fd=open(ATV_DATA_DIR "/key.der",O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
        if(fd<0)return -1;
        struct stat st;
        int failed=fstat(fd,&st)||!S_ISREG(st.st_mode)||
            ((st.st_mode&0777)!=0600&&fchmod(fd,0600));
        close(fd);
        if (failed) return -1;
        identity_saved = 1;
        return 0;
    }
    printf("[*] jmgo-tv: generating this Hub's %d-bit client key (one time, may take minutes)...\n", ATV_KEY_BITS);
    if (generate_identity() != 0) {
        printf("[-] jmgo-tv: key generation failed\n");
        return -1;
    }
    /* A generated identity is ready even if its first write failed. */
    (void)save_identity();
    return 1;
}

/* =========================================================================
 * BearSSL Permissive X.509 Validator & TLS Engine
 * ========================================================================= */
typedef struct {
    const br_x509_class *vtable;
    br_x509_decoder_context dec;
    br_x509_pkey pkey;
    int first_cert;
    uint8_t rsa_n[512];
    size_t rsa_nlen;
    uint8_t rsa_e[16];
    size_t rsa_elen;
} permissive_x509_context;

static void px509_start_chain(const br_x509_class **ctx, const char *server_name) {
    permissive_x509_context *pc = (permissive_x509_context *)ctx;
    (void)server_name;
    pc->first_cert = 1;
}

static void px509_start_cert(const br_x509_class **ctx, uint32_t length) {
    permissive_x509_context *pc = (permissive_x509_context *)ctx;
    (void)length;
    if (pc->first_cert) {
        br_x509_decoder_init(&pc->dec, 0, 0);
    }
}

static void px509_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    permissive_x509_context *pc = (permissive_x509_context *)ctx;
    if (pc->first_cert) {
        br_x509_decoder_push(&pc->dec, buf, len);
    }
}

static void px509_end_cert(const br_x509_class **ctx) {
    permissive_x509_context *pc = (permissive_x509_context *)ctx;
    if (pc->first_cert) {
        if (br_x509_decoder_last_error(&pc->dec) == 0) {
            const br_x509_pkey *pk = br_x509_decoder_get_pkey(&pc->dec);
            if (pk) {
                pc->pkey = *pk;
                if (pk->key_type == BR_KEYTYPE_RSA) {
                    if (pk->key.rsa.n && pk->key.rsa.nlen > 0 && pk->key.rsa.nlen <= sizeof(pc->rsa_n)) {
                        memcpy(pc->rsa_n, pk->key.rsa.n, pk->key.rsa.nlen);
                        pc->rsa_nlen = pk->key.rsa.nlen;
                    }
                    if (pk->key.rsa.e && pk->key.rsa.elen > 0 && pk->key.rsa.elen <= sizeof(pc->rsa_e)) {
                        memcpy(pc->rsa_e, pk->key.rsa.e, pk->key.rsa.elen);
                        pc->rsa_elen = pk->key.rsa.elen;
                    }
                }
            }
        }
        pc->first_cert = 0;
    }
}

static unsigned px509_end_chain(const br_x509_class **ctx) {
    (void)ctx;
    return 0;
}

static const br_x509_pkey *px509_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    permissive_x509_context *pc = (permissive_x509_context *)ctx;
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return &pc->pkey;
}

static const br_x509_class px509_vtable = {
    sizeof(permissive_x509_context),
    px509_start_chain,
    px509_start_cert,
    px509_append,
    px509_end_cert,
    px509_end_chain,
    px509_get_pkey
};

/* Why the last socket read or write of the session failed: an errno, 0 when the TV closed the
 * connection, -1 when none failed (reset for each session) */
static int s_sock_err = -1;

/* Bytes the control session's socket took (counted for the socket s_ctl_tx_fd points to), for
 * telling whether a key-up written on it was acknowledged by the TV (see ctl_check_up_lost) */
static uint64_t s_ctl_tx = 0;
static const int *s_ctl_tx_fd = NULL;

static int sock_read(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        if (io_deadline && mono_ms() >= io_deadline) { s_sock_err=ETIMEDOUT; return -1; }
        ssize_t rlen = recv(fd, buf, len, 0);
        if (rlen <= 0) {
            if (rlen < 0 && errno == EINTR) continue;
            s_sock_err = rlen < 0 ? errno : 0;
            return -1;
        }
        return (int)rlen;
    }
}

static int sock_write(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    for (;;) {
        if (io_deadline && mono_ms() >= io_deadline) { s_sock_err=ETIMEDOUT; return -1; }
        ssize_t wlen = send(fd, buf, len, MSG_NOSIGNAL);
        if (wlen <= 0) {
            if (wlen < 0 && errno == EINTR) continue;
            s_sock_err = wlen < 0 ? errno : EPIPE;
            return -1;
        }
        if (ctx == s_ctl_tx_fd) s_ctl_tx += (uint64_t)wlen;
        return (int)wlen;
    }
}

/* TCP liveness of the control session (see ATV_KEEPIDLE_S). Returns 0 when every option is
 * set. */
static int set_liveness_opts(int fd) {
    int one = 1, idle = ATV_KEEPIDLE_S, intvl = ATV_KEEPINTVL_S, cnt = ATV_KEEPCNT;
    unsigned int user_timeout = ATV_USER_TIMEOUT_MS;
    int r = 0;
    r |= setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    r |= setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    r |= setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    r |= setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    r |= setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, sizeof(user_timeout));
    return r ? -1 : 0;
}

/* Returns the message length, 0 for a message larger than out (read and dropped: failing
 * left its bytes in the stream and the session lost sync), -1 on error */
static int read_delimited_msg(br_sslio_context *ioc, unsigned char *out, size_t out_max) {
    uint64_t msg_len = 0;
    int shift = 0;
    for (;;) {
        unsigned char b;
        if (br_sslio_read_all(ioc, &b, 1) != 0) return -1;
        msg_len |= (uint64_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
        if (shift > 35) return -1;
    }
    if (msg_len == 0) return 0;
    if (msg_len > out_max) {
        if (msg_len > 65536) return -1;
        unsigned char sink[256];
        size_t left = (size_t)msg_len;
        while (left > 0) {
            size_t n = left > sizeof(sink) ? sizeof(sink) : left;
            if (br_sslio_read_all(ioc, sink, n) != 0) return -1;
            left -= n;
        }
        printf("[-] jmgo-tv: dropped a %u-byte message from the TV (buffer %u)\n",
               (unsigned)msg_len, (unsigned)out_max);
        return 0;
    }
    if (br_sslio_read_all(ioc, out, (size_t)msg_len) != 0) return -1;
    return (int)msg_len;
}

/* =========================================================================
 * Control Channel (Port 6466)
 * ========================================================================= */
static const uint8_t s_remote_configure[] = {
    0x40, 0x0a, 0x3e, 0x08, 0xee, 0x04, 0x12, 0x39,
    0x0a, 0x0b, 'H', 'a', 'r', 'm', 'o', 'n', 'y', ' ', 'H', 'u', 'b',
    0x12, 0x08, 'L', 'o', 'g', 'i', 't', 'e', 'c', 'h',
    0x18, 0x01,
    0x22, 0x01, '1',
    0x2a, 0x14, 'c', 'o', 'm', '.', 'l', 'o', 'g', 'i', 't', 'e', 'c', 'h', '.', 'h', 'a', 'r', 'm', 'o', 'n', 'y',
    0x32, 0x05, '1', '.', '0', '.', '0'
};

static const uint8_t s_remote_set_active[] = {
    0x05, 0x12, 0x03, 0x08, 0xee, 0x04
};

typedef struct {
    int fd;
    br_ssl_client_context sc;
    br_sslio_context ioc;
    permissive_x509_context px509;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
    char host[64];
    int connected;
    uint64_t connected_ms; /* when the session was ready */
    uint64_t last_rx_ms;   /* last message from the TV */
    unsigned rx_msgs;      /* messages from the TV on this session, pings included */
    unsigned rx_pings;
    int power;             /* what the TV said on this session: 1 on, 0 in standby, -1 nothing yet */
} ctl_session_t;

static ctl_session_t s_ctl;

/* ms since the session was ready, for the logs */
static unsigned ctl_age_ms(void) {
    return s_ctl.connected ? (unsigned)(mono_ms() - s_ctl.connected_ms) : 0;
}

/* Closes the control session. A session that was ready logs one line on how it ended, with
 * what came from the TV on it: on a Hub test it shows whether the TV pings at all. */
static void ctl_disconnect(const char *why) {
    if (s_ctl.connected) {
        uint64_t now = mono_ms();
        if (s_ctl.rx_msgs) {
            printf("[*] jmgo-tv: session to %s ended after %u ms (%s): %u messages from the TV, %u pings, "
                   "last one %u ms before the end\n",
                   s_ctl.host, (unsigned)(now - s_ctl.connected_ms), why ? why : "closed", s_ctl.rx_msgs,
                   s_ctl.rx_pings, (unsigned)(now - s_ctl.last_rx_ms));
        } else {
            printf("[*] jmgo-tv: session to %s ended after %u ms (%s): no message from the TV\n",
                   s_ctl.host, (unsigned)(now - s_ctl.connected_ms), why ? why : "closed");
        }
    }
    if (s_ctl.connected || s_ctl.fd >= 0) {
        br_ssl_engine_close(&s_ctl.sc.eng);
        if (s_ctl.fd >= 0) close(s_ctl.fd);
        s_ctl.fd = -1;
        s_ctl.connected = 0;
        s_ctl.host[0] = '\0';
    }
}

/* Why the session failed, after a failed read or write: the socket error (ETIMEDOUT = the TV
 * stopped acknowledging, keepalive or user timeout), else the last recv/send error */
static const char *ctl_fail_reason(char *buf, size_t sz) {
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (s_ctl.fd >= 0) getsockopt(s_ctl.fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
    int tls_err = br_ssl_engine_last_error(&s_ctl.sc.eng);
    if (so_err || s_sock_err > 0) snprintf(buf, sz, "%s", strerror(so_err ? so_err : s_sock_err));
    else if (s_sock_err == 0) snprintf(buf, sz, "closed by the TV");
    else if (tls_err != BR_ERR_OK) snprintf(buf, sz, "TLS error %d", tls_err);
    else if (br_ssl_engine_current_state(&s_ctl.sc.eng) == BR_SSL_CLOSED) snprintf(buf, sz, "TLS close from the TV");
    else snprintf(buf, sz, "message from the TV not readable");
    return buf;
}

static void init_bearssl_client_trimmed(br_ssl_client_context *cc) {
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_RSA_WITH_AES_128_GCM_SHA256
    };
    br_ssl_client_zero(cc);
    br_ssl_engine_set_versions(&cc->eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_add_flags(&cc->eng, BR_OPT_NO_RENEGOTIATION);
    br_ssl_engine_set_suites(&cc->eng, suites, (sizeof suites) / (sizeof suites[0]));
    br_ssl_client_set_default_rsapub(cc);
    br_ssl_engine_set_default_rsavrfy(&cc->eng);
    br_ssl_engine_set_ec(&cc->eng, &br_ec_prime_i31);
    br_ssl_engine_set_default_aes_gcm(&cc->eng);
    br_ssl_engine_set_hash(&cc->eng, br_sha1_ID, &br_sha1_vtable);
    br_ssl_engine_set_hash(&cc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_prf_sha256(&cc->eng, &br_tls12_sha256_prf);
}

static void tv_pin_path(const char *host, char *out, size_t out_sz) {
    snprintf(out,out_sz,"%s/tv-%s.pin",ATV_DATA_DIR,host);
}
static int tv_fingerprint(const permissive_x509_context *px, char hex[65]) {
    if (!px->rsa_nlen || !px->rsa_elen) return -1;
    unsigned char digest[32]; br_sha256_context hc;
    br_sha256_init(&hc); br_sha256_update(&hc,px->rsa_n,px->rsa_nlen);
    br_sha256_update(&hc,px->rsa_e,px->rsa_elen); br_sha256_update(&hc,s_cert,s_cert_len); br_sha256_out(&hc,digest);
    for(unsigned i=0;i<32;i++) snprintf(hex+2*i,3,"%02x",digest[i]);
    return 0;
}
static RemoteStatus check_tv_pin(const char *host, const permissive_x509_context *px) {
    char path[160], expected[65], actual[65]; size_t len;
    tv_pin_path(host,path,sizeof(path));
    if(read_blob(path,(unsigned char*)expected,64,&len)||len!=64)return REMOTE_NOT_PAIRED;
    if(tv_fingerprint(px,actual))return REMOTE_UNAVAILABLE;
    expected[64]=0;
    return strcmp(expected,actual)==0?REMOTE_OK:REMOTE_KEY_CHANGED;
}
static int has_pin(const char *host) {
    char path[160], buf[64]; size_t len;
    tv_pin_path(host,path,sizeof(path));
    return read_blob(path,(unsigned char*)buf,sizeof(buf),&len)==0&&len==64;
}

/* A non-blocking socket on its way to the TV's control port, -1 when it cannot be made */
static int ctl_socket(const struct in_addr *ip) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(ATV_PORT_CONTROL);
    sin.sin_addr = *ip;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (set_liveness_opts(fd) != 0) printf("[-] jmgo-tv: TCP keepalive options not set: %s\n", strerror(errno));

    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The TLS session and its first messages on a connected socket, which it takes over */
static RemoteStatus ctl_open_session(const char *host, int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);

    struct timeval rtv = { .tv_sec = 1, .tv_usec = 500000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    memset(&s_ctl.px509, 0, sizeof(s_ctl.px509));
    s_ctl.px509.vtable = &px509_vtable;

    static br_x509_certificate chain[1];
    chain[0].data = s_cert;
    chain[0].data_len = s_cert_len;

    static br_skey_decoder_context skdc;
    br_skey_decoder_init(&skdc);
    br_skey_decoder_push(&skdc, s_key, s_key_len);

    init_bearssl_client_trimmed(&s_ctl.sc);
    br_ssl_engine_set_x509(&s_ctl.sc.eng, &s_ctl.px509.vtable);
    br_ssl_engine_set_buffer(&s_ctl.sc.eng, s_ctl.iobuf, sizeof(s_ctl.iobuf), 1);

    if (br_skey_decoder_last_error(&skdc) == 0 && br_skey_decoder_key_type(&skdc) == BR_KEYTYPE_RSA) {
        const br_rsa_private_key *sk = br_skey_decoder_get_rsa(&skdc);
        br_ssl_client_set_single_rsa(&s_ctl.sc, chain, 1, sk, br_rsa_pkcs1_sign_get_default());
    }

    s_ctl.fd = fd;
    s_sock_err = -1;
    s_ctl_tx_fd = &s_ctl.fd;
    s_ctl_tx = 0;
    br_ssl_client_reset(&s_ctl.sc, host, 0);
    br_sslio_init(&s_ctl.ioc, &s_ctl.sc.eng, sock_read, &s_ctl.fd, sock_write, &s_ctl.fd);

    /* Handshake on 6466:
     * 1. Read RemoteConfigure from TV
     * 2. Send our RemoteConfigure
     * 3. Read RemoteSetActive from TV
     * 4. Send our RemoteSetActive
     */
    unsigned char tmp[2048];
    int r = read_delimited_msg(&s_ctl.ioc, tmp, sizeof(tmp));
    RemoteStatus pin=check_tv_pin(host,&s_ctl.px509);
    if(pin==REMOTE_KEY_CHANGED||pin==REMOTE_NOT_PAIRED){
        ctl_disconnect("projector pairing key mismatch");return pin;
    }
    if(r<0||pin!=REMOTE_OK){ctl_disconnect(NULL);return REMOTE_UNAVAILABLE;}
    if (br_sslio_write_all(&s_ctl.ioc, s_remote_configure, sizeof(s_remote_configure)) != 0 ||
        br_sslio_flush(&s_ctl.ioc) != 0) {
        ctl_disconnect(NULL);
        return REMOTE_UNAVAILABLE;
    }

    r = read_delimited_msg(&s_ctl.ioc, tmp, sizeof(tmp));
    if (r < 0) {
        ctl_disconnect(NULL);
        return REMOTE_UNAVAILABLE;
    }

    if (br_sslio_write_all(&s_ctl.ioc, s_remote_set_active, sizeof(s_remote_set_active)) != 0 ||
        br_sslio_flush(&s_ctl.ioc) != 0) {
        ctl_disconnect(NULL);
        return REMOTE_UNAVAILABLE;
    }

    pin=check_tv_pin(host,&s_ctl.px509);
    if(pin!=REMOTE_OK){ctl_disconnect(NULL);return pin;}

    s_ctl.connected = 1;
    s_ctl.connected_ms = s_ctl.last_rx_ms = mono_ms();
    s_ctl.rx_msgs = s_ctl.rx_pings = 0;
    s_ctl.power = -1;
    snprintf(s_ctl.host, sizeof(s_ctl.host), "%s", host);
    /* The TV's MAC, for Wake-on-LAN when it is off the network later */
    make_data_dir();
    printf("[+] jmgo-tv: Control session connected to %s:%d\n", host, ATV_PORT_CONTROL);
    return REMOTE_OK;
}

static int valid_ip(struct in_addr ip){uint32_t n=ntohl(ip.s_addr);return n!=0&&n!=UINT32_MAX&&(n>>28)<14;}
static RemoteStatus ctl_connect_once(const char *host) {
    struct in_addr ip;
    if (plg_resolve_ipv4(host, &ip) != 0||!valid_ip(ip)) return REMOTE_UNAVAILABLE;
    int fd = ctl_socket(&ip);
    if (fd < 0) return REMOTE_UNAVAILABLE;
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (poll(&p, 1, 1500) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
        close(fd);
        return REMOTE_UNAVAILABLE;
    }
    return ctl_open_session(host, fd);
}

static int ctl_write_payload(const unsigned char *payload, size_t payload_len) {
    unsigned char frame[2048];
    size_t hdr_len = encode_varint(frame, payload_len);
    if (hdr_len + payload_len > sizeof(frame)) return -1;
    memcpy(&frame[hdr_len], payload, payload_len);
    if (br_sslio_write_all(&s_ctl.ioc, frame, hdr_len + payload_len) != 0 || br_sslio_flush(&s_ctl.ioc) != 0) {
        return -1;
    }
    return 0;
}

static int handle_ctl_read(void) {
    if (!s_ctl.connected || s_ctl.fd < 0) return -1;

    unsigned char buf[2048];
    int rlen = read_delimited_msg(&s_ctl.ioc, buf, sizeof(buf));
    if (rlen < 0) return -1;
    s_ctl.last_rx_ms = mono_ms();
    s_ctl.rx_msgs++;
    if (rlen == 0) {
        if (s_debug) printf("[d] jmgo-tv: +%u ms: TV message empty or too large (dropped)\n", ctl_age_ms());
        return 0;
    }

    int on = parse_remote_start(buf, (size_t)rlen);
    if (on >= 0 && on != s_ctl.power) {
        printf("[*] jmgo-tv: %s is %s\n", s_ctl.host, on ? "on" : "in standby");
        s_ctl.power = on;
    }

    const unsigned char *p=buf, *end=buf+rlen, *data;
    while(p<end){
        int field,wire; uint64_t val;
        p=read_field(p,end,&field,&wire,&val,&data);
        if(!p) return -1;
        if(field==3) return -2;
        if(field==8&&wire==2){
            const unsigned char *q=data,*d; int f,t; uint64_t v,token=0;
            while(q<p){ q=read_field(q,p,&f,&t,&v,&d); if(!q)return -1; if(f==1&&t==0)token=v; }
            unsigned char resp[32];size_t n=build_ping_response(resp,sizeof(resp),token);
            if(!n||br_sslio_write_all(&s_ctl.ioc,resp,n)||br_sslio_flush(&s_ctl.ioc))return -1;
            s_ctl.rx_pings++;
        }
    }
    return 0;
}

/* Reads every message waiting on the session: on the socket, and what BearSSL already holds
 * decrypted (poll() sees only the socket: a ping that came in the same TLS record as the TV's
 * last handshake message waited there until the TV sent something else). Run before each write,
 * so a session the TV ended (closed, reset, or no longer acknowledging) is found before a key
 * is written into it. Returns 0 while the session is up, -1 when it ended (it is closed). */
static int ctl_read_pending(void) {
    for (unsigned i=0;i<32;i++) {
        if (!s_ctl.connected || s_ctl.fd < 0) return -1;
        if (!(br_ssl_engine_current_state(&s_ctl.sc.eng) & BR_SSL_RECVAPP)) {
            struct pollfd p = { .fd = s_ctl.fd, .events = POLLIN, .revents = 0 };
            if (poll(&p, 1, 0) <= 0 || !(p.revents & (POLLIN | POLLERR | POLLHUP))) return 0;
        }
        int r = handle_ctl_read();
        if (r != 0) {
            char why[80];
            ctl_disconnect(r == -2 ? "the TV reported an error" : ctl_fail_reason(why, sizeof(why)));
            return -1;
        }
    }
    return 0;
}

void jmgo_pair_status(const char *action, const char *stage, const char *msg, int ok, int paired, const char *host) {
    /* Written whole, then renamed: the Hub polls this file and read half-written ones */
    mkdir("/tmp/plugins", 0755);
    FILE *f = fopen(ATV_STATUS ".tmp", "w");
    if (!f) return;
    fprintf(f, "{\n"
               "  \"ok\": %s,\n"
               "  \"action\": \"%s\",\n"
               "  \"stage\": \"%s\",\n"
               "  \"message\": \"%s\",\n"
               "  \"paired\": %s,\n"
               "  \"host\": \"%s\",\n"
               "  \"port\": %d\n"
               "}\n",
               ok ? "true" : "false",
               action ? action : "",
               stage ? stage : "",
               msg ? msg : "",
               paired ? "true" : "false",
               host ? host : "",
               ATV_PORT_CONTROL);
    fclose(f);
    rename(ATV_STATUS ".tmp", ATV_STATUS);
}

/* =========================================================================
 * POLO Pairing Implementation (Single-Threaded, No Pthreads)
 * Wire format matches Google TV / Android TV Remote Protocol v2 (Port 6467)
 * ========================================================================= */
static const uint8_t s_polo_pairing_request[] = {
    0x1f,
    0x08, 0x02,
    0x10, 0xc8, 0x01,
    0x52, 0x18,
    0x0a, 0x09, 'a','t','v','r','e','m','o','t','e',
    0x12, 0x0b, 'H','a','r','m','o','n','y',' ','H','u','b'
};

static const uint8_t s_polo_options[] = {
    0x10,
    0x08, 0x02,
    0x10, 0xc8, 0x01,
    0xa2, 0x01, 0x08,
    0x0a, 0x04, 0x08, 0x03, 0x10, 0x06,
    0x18, 0x01
};

static const uint8_t s_polo_configuration[] = {
    0x10,
    0x08, 0x02,
    0x10, 0xc8, 0x01,
    0xf2, 0x01, 0x08,
    0x0a, 0x04, 0x08, 0x03, 0x10, 0x06,
    0x10, 0x01
};

typedef struct {
    int fd;
    br_ssl_client_context sc;
    br_sslio_context ioc;
    permissive_x509_context px509;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
    char host[64];
    time_t started_at;
    int active;
} polo_session_t;

static polo_session_t s_polo;

static void polo_close(void) {
    if (s_polo.active || s_polo.fd >= 0) {
        br_ssl_engine_close(&s_polo.sc.eng);
        if (s_polo.fd >= 0) close(s_polo.fd);
        s_polo.fd = -1;
        s_polo.active = 0;
        s_polo.host[0] = '\0';
    }
}

static const uint8_t *strip_leading_zero(const uint8_t *data, size_t *len) {
    while (*len > 1 && *data == 0x00) {
        data++;
        (*len)--;
    }
    return data;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int is_polo_status_ok(const unsigned char *buf, size_t len) {
    const unsigned char *end=buf+len,*data; int field,wire; uint64_t value;
    while(buf<end){buf=read_field(buf,end,&field,&wire,&value,&data);if(!buf)return 0;if(field==2&&wire==0)return value==200;}return 0;
}
static void do_start_pair(const char *host) {
    polo_close();

    if (!host || !host[0]) {
        jmgo_pair_status("start", "error", "Host IP required", 0, 0, "");
        return;
    }

    printf("[*] jmgo-tv: Initiating POLO pairing with %s:%d...\n", host, ATV_PORT_PAIR);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        jmgo_pair_status("start", "error", "Failed to create TCP socket", 0, 0, host);
        return;
    }

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(ATV_PORT_PAIR);
    if (plg_resolve_ipv4(host, &sin.sin_addr) != 0||!valid_ip(sin.sin_addr)) {
        jmgo_pair_status("start", "error", "Address not valid or host name not found", 0, 0, host);
        close(fd);
        return;
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int cr = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (cr != 0 && errno != EINPROGRESS) {
        jmgo_pair_status("start", "error", "Failed to connect to device", 0, 0, host);
        close(fd);
        return;
    }
    if (cr != 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) {
            jmgo_pair_status("start", "error", "Connection timed out", 0, 0, host);
            close(fd);
            return;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
        if (so_err != 0) {
            jmgo_pair_status("start", "error", "Failed to connect to device", 0, 0, host);
            close(fd);
            return;
        }
    }
    fcntl(fd, F_SETFL, flags);

    struct timeval rtv = { .tv_sec = 8, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

    memset(&s_polo.px509, 0, sizeof(s_polo.px509));
    s_polo.px509.vtable = &px509_vtable;

    static br_x509_certificate chain[1];
    chain[0].data = s_cert;
    chain[0].data_len = s_cert_len;

    static br_skey_decoder_context skdc;
    br_skey_decoder_init(&skdc);
    br_skey_decoder_push(&skdc, s_key, s_key_len);

    init_bearssl_client_trimmed(&s_polo.sc);
    br_ssl_engine_set_x509(&s_polo.sc.eng, &s_polo.px509.vtable);
    br_ssl_engine_set_buffer(&s_polo.sc.eng, s_polo.iobuf, sizeof(s_polo.iobuf), 1);

    if (br_skey_decoder_last_error(&skdc) == 0 && br_skey_decoder_key_type(&skdc) == BR_KEYTYPE_RSA) {
        const br_rsa_private_key *sk = br_skey_decoder_get_rsa(&skdc);
        br_ssl_client_set_single_rsa(&s_polo.sc, chain, 1, sk, br_rsa_pkcs1_sign_get_default());
    }

    s_polo.fd = fd;
    br_ssl_client_reset(&s_polo.sc, host, 0);
    br_sslio_init(&s_polo.ioc, &s_polo.sc.eng, sock_read, &s_polo.fd, sock_write, &s_polo.fd);

    /* 1. PairingRequest */
    printf("[*] jmgo-tv: Sending PairingRequest...\n");
    if (br_sslio_write_all(&s_polo.ioc, s_polo_pairing_request, sizeof(s_polo_pairing_request)) != 0 ||
        br_sslio_flush(&s_polo.ioc) != 0) {
        jmgo_pair_status("start", "error", "Failed to write PairingRequest", 0, 0, host);
        polo_close();
        return;
    }

    unsigned char msg_buf[512];
    int rlen = read_delimited_msg(&s_polo.ioc, msg_buf, sizeof(msg_buf));
    if (rlen <= 0 || !is_polo_status_ok(msg_buf, (size_t)rlen)) {
        jmgo_pair_status("start", "error", "PairingRequest rejected by device", 0, 0, host);
        polo_close();
        return;
    }

    /* 2. Options */
    printf("[*] jmgo-tv: Sending Options...\n");
    if (br_sslio_write_all(&s_polo.ioc, s_polo_options, sizeof(s_polo_options)) != 0 ||
        br_sslio_flush(&s_polo.ioc) != 0) {
        jmgo_pair_status("start", "error", "Failed to write Options", 0, 0, host);
        polo_close();
        return;
    }

    rlen = read_delimited_msg(&s_polo.ioc, msg_buf, sizeof(msg_buf));
    if (rlen <= 0 || !is_polo_status_ok(msg_buf, (size_t)rlen)) {
        jmgo_pair_status("start", "error", "Options rejected by device", 0, 0, host);
        polo_close();
        return;
    }

    /* 3. Configuration */
    printf("[*] jmgo-tv: Sending Configuration...\n");
    if (br_sslio_write_all(&s_polo.ioc, s_polo_configuration, sizeof(s_polo_configuration)) != 0 ||
        br_sslio_flush(&s_polo.ioc) != 0) {
        jmgo_pair_status("start", "error", "Failed to write Configuration", 0, 0, host);
        polo_close();
        return;
    }

    rlen = read_delimited_msg(&s_polo.ioc, msg_buf, sizeof(msg_buf));
    if (rlen <= 0 || !is_polo_status_ok(msg_buf, (size_t)rlen)) {
        jmgo_pair_status("start", "error", "Configuration rejected by device", 0, 0, host);
        polo_close();
        return;
    }

    printf("[+] jmgo-tv: ConfigurationAck received! PIN should now be visible on TV screen.\n");
    s_polo.active = 1;
    s_polo.started_at = time(NULL);
    snprintf(s_polo.host, sizeof(s_polo.host), "%s", host);
    jmgo_pair_status("start", "need_pin", "PIN displayed on TV screen", 1, 0, host);
}

static void do_finish_pair(const char *pin_code) {
    if (!s_polo.active || s_polo.fd < 0) {
        printf("[-] jmgo-tv: No pairing session active\n");
        jmgo_pair_status("pin", "error", "No pairing session active", 0, 0, "");
        return;
    }

    if (time(NULL) - s_polo.started_at > 90) {
        printf("[-] jmgo-tv: Pairing session expired\n");
        jmgo_pair_status("pin", "error", "Pairing session expired", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    char clean_pin[32] = {0};
    size_t cpi = 0;
    for (size_t i = 0; pin_code[i] && cpi < sizeof(clean_pin) - 1; i++) {
        if (!strchr(" \t\r\n\v\f", pin_code[i])) {
            clean_pin[cpi++] = pin_code[i];
        }
    }
    clean_pin[cpi] = '\0';

    if (strlen(clean_pin) != 6) {
        printf("[-] jmgo-tv: Invalid PIN length %zu\n", strlen(clean_pin));
        jmgo_pair_status("pin", "error", "PIN must be exactly 6 characters", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    for (int i = 0; i < 6; i++) {
        if (hex_nibble(clean_pin[i]) < 0) {
            printf("[-] jmgo-tv: Invalid non-hex character in PIN\n");
            jmgo_pair_status("pin", "error", "PIN must be hexadecimal", 0, 0, s_polo.host);
            polo_close();
            return;
        }
    }

    /* Decode client certificate public key */
    br_x509_decoder_context dec;
    br_x509_decoder_init(&dec, 0, 0);
    br_x509_decoder_push(&dec, s_cert, s_cert_len);
    const br_x509_pkey *cli_pk = br_x509_decoder_get_pkey(&dec);
    if (!cli_pk || cli_pk->key_type != BR_KEYTYPE_RSA) {
        jmgo_pair_status("pin", "error", "Client key is not RSA", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    size_t cli_nlen = cli_pk->key.rsa.nlen;
    const uint8_t *cli_n = strip_leading_zero(cli_pk->key.rsa.n, &cli_nlen);
    size_t cli_elen = cli_pk->key.rsa.elen;
    const uint8_t *cli_e = strip_leading_zero(cli_pk->key.rsa.e, &cli_elen);

    size_t srv_nlen = s_polo.px509.rsa_nlen;
    const uint8_t *srv_n = strip_leading_zero(s_polo.px509.rsa_n, &srv_nlen);
    size_t srv_elen = s_polo.px509.rsa_elen;
    const uint8_t *srv_e = strip_leading_zero(s_polo.px509.rsa_e, &srv_elen);

    if (srv_nlen == 0 || srv_elen == 0) {
        jmgo_pair_status("pin", "error", "Server certificate key missing", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    uint8_t pin_bytes[2];
    pin_bytes[0] = (uint8_t)((hex_nibble(clean_pin[2]) << 4) | hex_nibble(clean_pin[3]));
    pin_bytes[1] = (uint8_t)((hex_nibble(clean_pin[4]) << 4) | hex_nibble(clean_pin[5]));
    uint8_t expected_first = (uint8_t)((hex_nibble(clean_pin[0]) << 4) | hex_nibble(clean_pin[1]));

    br_sha256_context hc;
    br_sha256_init(&hc);
    br_sha256_update(&hc, cli_n, cli_nlen);
    br_sha256_update(&hc, cli_e, cli_elen);
    br_sha256_update(&hc, srv_n, srv_nlen);
    br_sha256_update(&hc, srv_e, srv_elen);
    br_sha256_update(&hc, pin_bytes, 2);
    uint8_t hash[32];
    br_sha256_out(&hc, hash);

    if (hash[0] != expected_first) {
        printf("[-] jmgo-tv: PIN verification failed\n");
        jmgo_pair_status("pin", "error", "Incorrect PIN code entered", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    uint8_t secret_frame[43];
    secret_frame[0] = 42;
    secret_frame[1] = 0x08;
    secret_frame[2] = 0x02;
    secret_frame[3] = 0x10;
    secret_frame[4] = 0xc8;
    secret_frame[5] = 0x01;
    secret_frame[6] = 0xc2;
    secret_frame[7] = 0x02;
    secret_frame[8] = 0x22;
    secret_frame[9] = 0x0a;
    secret_frame[10] = 0x20;
    memcpy(&secret_frame[11], hash, 32);

    printf("[*] jmgo-tv: Sending SecretMessage with verified hash...\n");
    if (br_sslio_write_all(&s_polo.ioc, secret_frame, sizeof(secret_frame)) != 0 ||
        br_sslio_flush(&s_polo.ioc) != 0) {
        jmgo_pair_status("pin", "error", "Failed to transmit secret challenge", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    unsigned char msg_buf[512];
    int rlen = read_delimited_msg(&s_polo.ioc, msg_buf, sizeof(msg_buf));
    if (rlen <= 0 || !is_polo_status_ok(msg_buf, (size_t)rlen)) {
        jmgo_pair_status("pin", "error", "Device rejected PIN or Secret challenge", 0, 0, s_polo.host);
        polo_close();
        return;
    }

    char target_host[64], path[160], fingerprint[65];
    snprintf(target_host,sizeof(target_host),"%s",s_polo.host);
    tv_pin_path(target_host,path,sizeof(path));
    if(tv_fingerprint(&s_polo.px509,fingerprint)||write_blob(path,(unsigned char*)fingerprint,64,0600)){
        jmgo_pair_status("pin","error","Could not save projector key",0,0,target_host);
        polo_close(); return;
    }
    polo_close();
    ctl_disconnect("new pairing");
    jmgo_pair_status("pin","done","Pairing completed successfully",1,1,target_host);
    printf("[+] jmgo-tv: paired with %s\n",target_host);
}


const char *jmgo_hdmi_uri(unsigned input) {
    return input==1 ? "content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2FHW2" :
           input==2 ? "content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2FHW3" : NULL;
}
static int identity_ready;
static int prepare_identity(void) {
    if(identity_ready)return 0;
    int r=load_identity(); if(r<0)return -1;identity_ready=1;return 0;
}
static RemoteStatus remote_open(const char *host, uint64_t deadline) {
    if(!identity_ready)return REMOTE_IDENTITY_FAILED;
    if(!identity_saved)return REMOTE_IDENTITY_UNSAVED;
    if(!has_pin(host))return REMOTE_NOT_PAIRED;
    if(s_ctl.connected&&!strcmp(s_ctl.host,host)) {
        io_deadline=mono_ms()+1500;
        if(io_deadline>deadline)io_deadline=deadline;
        if(!ctl_read_pending())return REMOTE_OK;
    }
    ctl_disconnect("new connection");
    while(mono_ms()<deadline){
        io_deadline=mono_ms()+5000;
        if(io_deadline>deadline)io_deadline=deadline;
        RemoteStatus status=ctl_connect_once(host);
        if(status!=REMOTE_UNAVAILABLE)return status;
        if(mono_ms()+500>=deadline)break;
        usleep(500000);
    }
    return REMOTE_UNAVAILABLE;
}
static RemoteStatus remote_run(const RemoteRequest *r) {
    io_deadline=mono_ms()+12000;
    if(r->kind==R_PAIR_START){
        if(!identity_ready){
            jmgo_pair_status("start","error","Cannot load remote identity",0,0,r->host);return REMOTE_IDENTITY_FAILED;
        }
        if(save_identity()!=0){
            jmgo_pair_status("start","error","Cannot save client identity; free Hub storage and retry pairing",0,0,r->host);
            return REMOTE_IDENTITY_UNSAVED;
        }
        ctl_disconnect("pairing");
        do_start_pair(r->host);return REMOTE_OK;
    }
    if(r->kind==R_PAIR_PIN){
        if(!identity_saved){
            jmgo_pair_status("pin","error","Client identity not saved; retry pairing",0,0,r->host);
            return REMOTE_IDENTITY_UNSAVED;
        }
        if(!s_polo.active||strcmp(s_polo.host,r->host)){
            jmgo_pair_status("pin","error","No active pairing for this projector",0,0,r->host);return REMOTE_UNAVAILABLE;
        }
        do_finish_pair(r->pin);return REMOTE_OK;
    }
    /* Pairing uses a separate TLS session. A pending PIN must not block
       commands authenticated with an existing stored projector key. */
    if(s_polo.active&&time(NULL)-s_polo.started_at>90)polo_close();
    if(!identity_ready)return REMOTE_IDENTITY_FAILED;
    if(!identity_saved)return REMOTE_IDENTITY_UNSAVED;
    if(!has_pin(r->host))return REMOTE_NOT_PAIRED;
    if(mono_ms()>=r->deadline)return REMOTE_UNAVAILABLE;
    RemoteStatus status=remote_open(r->host,r->deadline);
    if(status!=REMOTE_OK)return status;
    if(r->kind==R_CONNECT)return REMOTE_OK;
    unsigned char payload[256];size_t n=0;
    if(r->kind==R_HDMI1||r->kind==R_HDMI2)
        n=build_remote_app_link(payload,sizeof(payload),jmgo_hdmi_uri(r->kind==R_HDMI1?1:2));
    else if(r->kind==R_HOME||r->kind==R_BACK||r->kind==R_LEFT)
        n=build_remote_key_inject(payload,sizeof(payload),r->kind==R_HOME?3:r->kind==R_BACK?4:21,3);
    if(!n||mono_ms()>=r->deadline)return REMOTE_UNAVAILABLE;
    io_deadline=mono_ms()+2000;
    if(io_deadline>r->deadline)io_deadline=r->deadline;
    if(ctl_write_payload(payload,n)){ctl_disconnect("remote write failed; delivery uncertain");return REMOTE_WRITE_FAILED;}
    return REMOTE_OK;
}
void jmgo_remote_worker(int fd, int parent_ipc, int parent_net,pid_t owner) {
    /* The parent owns native sockets. No external worker socket or other plugin state. */
    close(parent_ipc);if(parent_net>=0)close(parent_net);
    if(prctl(PR_SET_PDEATHSIG,SIGKILL,0,0,0)||getppid()!=owner||owner==1)_exit(1);
    signal(SIGTERM,SIG_DFL);signal(SIGINT,SIG_DFL);signal(SIGPIPE,SIG_IGN);
    s_ctl.fd=s_polo.fd=-1;
    RemoteResult ready={.status=prepare_identity()?REMOTE_IDENTITY_FAILED:
        identity_saved?REMOTE_OK:REMOTE_IDENTITY_UNSAVED};
    if(send(fd,&ready,sizeof(ready),MSG_NOSIGNAL)!=(ssize_t)sizeof(ready)||
        ready.status==REMOTE_IDENTITY_FAILED)_exit(1);
    for(;;){
        struct pollfd p[2]={{.fd=fd,.events=POLLIN},{.fd=s_ctl.connected?s_ctl.fd:-1,.events=POLLIN}};
        int buffered=s_ctl.connected&&(br_ssl_engine_current_state(&s_ctl.sc.eng)&BR_SSL_RECVAPP);
        int result=poll(p,2,buffered?0:250);
        if(result<0){if(errno==EINTR)continue;break;}
        if(p[0].revents&(POLLHUP|POLLERR|POLLNVAL))break;
        if(p[0].revents&POLLIN){
            RemoteRequest r;ssize_t n=recv(fd,&r,sizeof(r),0);
            if(n!=(ssize_t)sizeof(r))break;
            RemoteResult reply={.status=remote_run(&r)};
            if(send(fd,&reply,sizeof(reply),MSG_NOSIGNAL)!=(ssize_t)sizeof(reply))break;
        }else if(buffered||p[1].revents){
            io_deadline=mono_ms()+1500;ctl_read_pending();
        }
        if(s_polo.active&&time(NULL)-s_polo.started_at>90)polo_close();
    }
    polo_close();ctl_disconnect("worker stopping");close(fd);_exit(0);
}
