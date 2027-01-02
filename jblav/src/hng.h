/* hng.h 1.14.0 sha256:153f9c78d88718d19de1b5b15aecd15e8ec415f96073b3eb037b4420f8e7e86c (copy of the header of https://github.com/mase1981/hng-framework, change it there; hng-gen --check verifies this copy) */
/* hng.h: the Harmony-NG plugin framework in one header. Version 1.14.0 (semver, HNG_FRAMEWORK_VERSION).
 *
 * A plugin is one C file: a declaration of the device (the tables) plus the callbacks it needs.
 *
 *     #define _GNU_SOURCE
 *     #include "plugin.h"          // the Hub's helper header (common/)
 *     #include "hng.h"
 *     static const hng_rule_t rules[] = {...};  static const hng_cmd_t cmds[] = {...};
 *     static const hng_plugin_t plugin = { .id = "my-device", .port = 23, .rules = rules, ... };
 *     HNG_MAIN(plugin)             // defines main(): the engine runs from here
 *
 * HNG_TABLE(cmds) in the declaration stands for .cmds = cmds, .n_cmds = the number of its rows.
 *
 * What the engine does: one TCP connection per device (text lines) or, with HNG_HTTP, HTTP(S) requests through a worker process
 * (hng_http.h), a command queue decided at its front, polling by deadlines, state parsing from the rules, the Hub's device list, state reports, pairing, one reply per command.
 *
 * Two more kinds of device, each with a #define before this file:
 *     HNG_WS      websocket: .ws = "/path" (.wss = 1 for TLS); a wire is a text message, a message from the device is a line of any
 *                 length up to 16 KB (on_line, hng_json). Needs BearSSL (manifest: "requires_libs": ["libbearssl.so.0"]).
 *     HNG_BINARY  binary over TCP: .frame says where a frame ends, a wire is hex ("AA 01 {value}"), on_frame gets the bytes.
 *
 * A text device that answers in JSON, one object per line, has #define HNG_JSON before this file: hng_json, lines up to 16 KB.
 * API: 15 functions (hng_main, hng_asked, hng_send, hng_reply, hng_cfg, hng_text, hng_num, hng_set_text, hng_set_num, hng_json, hng_now, hng_wake,
 * hng_token_save, hng_token_load, hng_default_decide; hng_json with HNG_WS, HNG_HTTP or HNG_JSON) and 10 callbacks (hng_ops_t). Everything else
 * in this file is internal.
 * A wire may hold placeholders: {value} (a slider's number), {key} of a config field, {field+n} and {field-n} (a number of
 * the state, stepped within 0 to 100), {!field} (the device's word for the other of on and off). '\n' splits a wire in two requests.
 * HTTP: a wire is the request target, for a GET; "target\tPOST {json}" (or PUT) sends a JSON body, whose values are JSON text.
 * Vendoring: copy this file (and hng_http.h for HTTP) into the plugin folder; its first line carries the version and gen/hng-gen --check verifies the copy.
 */
#ifndef HNG_H
#define HNG_H
#define HNG_FRAMEWORK_VERSION "1.14.0"
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include "plugin.h"
#include "wol.h"
#if defined(HNG_HTTP) + defined(HNG_WS) + defined(HNG_BINARY) > 1
#error "hng.h: one of HNG_HTTP, HNG_WS and HNG_BINARY"
#endif
#if defined(HNG_HTTP) || defined(HNG_WS)
#include <sys/prctl.h>
#endif
#ifdef HNG_WS
#ifndef PRIVATE_LOG /* ws.h and tls.h would print the address of the unit */
#define PRIVATE_LOG
#endif
#include "ws.h"
#endif

#ifndef HNG_MAX_DEVS
#define HNG_MAX_DEVS 8
#endif
#ifndef HNG_MAX_IN
#define HNG_MAX_IN 32
#endif
#define HNG_MAX_POLL 48
#define HNG_MAX_FIELDS 32
#define HNG_MAX_CFG 4
#define HNG_CFG_LEN 256 /* a setting of the device: at most 255 bytes, a longer one is refused */
#ifdef HNG_HTTP
#define HNG_VALUE_LEN 128 /* a title of 127 bytes */
#define HNG_WIRE_LEN 512
#define HNG_LINE_MAX 32784 /* a whole answer */
#elif defined(HNG_WS)
#define HNG_VALUE_LEN 128
#define HNG_WIRE_LEN 512
#ifndef HNG_WS_MAX
#define HNG_WS_MAX 16384 /* a longer message is dropped; a unit that sends its whole state in one raises it */
#endif
#define HNG_LINE_MAX HNG_WS_MAX /* a whole message */
#elif defined(HNG_BINARY)
#define HNG_VALUE_LEN 64
#define HNG_WIRE_LEN 512
#define HNG_LINE_MAX 1024 /* a whole frame */
#elif defined(HNG_JSON)
#define HNG_VALUE_LEN 128
#define HNG_WIRE_LEN 512
#define HNG_LINE_MAX 16384 /* one JSON answer */
#else
#define HNG_VALUE_LEN 64
#define HNG_WIRE_LEN 160
#endif
#define HNG_Q 4

/* ---- Declaration types ---- */

enum { HNG_TEXT, HNG_ENUM, HNG_NUM, HNG_WORD };

/* A line from the device: prefix, then the rest. Enum: wire[i] means canon[i] (any other value matches no rule).
 * Number: the rest is digits. Text: the rest as it is. Word: the first word of the rest. First matching rule wins.
 * HTTP: prefix is a JSON field path ("a.b.0") of the answer to poll number from, every rule of that poll applies; an enum
 * wire "*" stands for any other value, a text value listed in wire means none, a number is divided by div. */
typedef struct {
    const char *prefix;
    int field, type;
    const char *const *wire, *const *canon;
    int nvals, from, div;
} hng_rule_t;

/* A command: the wire text, for an input the value of the input field while it is selected, and whether it goes on while
 * its key is held */
typedef struct {
    const char *name, *wire, *input;
    int repeat;
} hng_cmd_t;

/* One setting with options, shown by the Hub as a select control: the chosen option runs cmds[i]. state is the report
 * field ("mode" or "fan_mode") that shows the option whose values[i] is the value of field; NULL: not shown. */
typedef struct {
    const char *name, *state, *field;
    const char *const *labels, *const *cmds, *const *values;
    int n;
} hng_select_t;

/* The range of a number field: whatever the unit, a callback or a stepped command puts there is kept inside it (-1 stays "unknown") */
typedef struct {
    const char *field;
    long min, max;
} hng_limit_t;

typedef struct hng_dev hng_dev_t;
typedef struct hng_job hng_job_t;

enum { HNG_SEND, HNG_WAIT, HNG_REFUSE };
/* What on_line and on_frame may return besides 1: the device said no; or it is news the device sent by itself, not the reply */
enum { HNG_ERROR = -1, HNG_NEWS = 2 };

/* Where a frame of a binary device ends. Give one of: size, end, len_bytes. Bytes before .start are skipped.
 * With a length: the frame is the len_at bytes before the field, the field, as many bytes as it says, and .tail more
 * (negative when the length counts more than what follows it). */
typedef struct {
    const char *start;   /* the bytes every frame of the device begins with; NULL: none (no 0x00 in it) */
    int size;            /* every frame has this many bytes */
    const char *end;     /* the bytes every frame ends with (no 0x00 in it) */
    int len_at;          /* position of the length field, counted from 0 */
    int len_bytes;       /* its width: 1, 2 or 4 */
    int little;          /* low byte first */
    int tail;            /* bytes of the frame after what the length counts, e.g. a checksum or an end byte */
} hng_frame_t;

/* The callbacks; every one may be NULL (the table-driven default runs) */
typedef struct {
    void (*on_connect)(hng_dev_t *d);                                   /* the connection is up */
    int (*on_line)(hng_dev_t *d, const char *line);                     /* a line came in; 1 = handled, 0 = rules parse it */
    int (*build_poll)(hng_dev_t *d, int step, char *wire, size_t sz);   /* 1 wire written, 0 round over, -1 skip step */
    int (*decide)(hng_dev_t *d, hng_job_t *job, char *wire, size_t sz); /* front job: HNG_SEND with wire, HNG_WAIT, HNG_REFUSE (wire = reason) */
    void (*on_state)(hng_dev_t *d);                                     /* the rules changed the state */
    void (*on_expire)(hng_dev_t *d, hng_job_t *job);                    /* a job waited CMD_WAIT_MS (3 s) and is answered ok false */
    void (*on_failure)(hng_dev_t *d, const char *why);                  /* connection failed or broke */
    int (*before_send)(hng_dev_t *d, char *wire, size_t sz);            /* last change of a wire; 0 refuses it */
    int (*on_frame)(hng_dev_t *d, const unsigned char *frame, size_t n); /* binary: a frame came in; 1 reply, HNG_ERROR, HNG_NEWS */
    int (*before_frame)(hng_dev_t *d, unsigned char *frame, int n, size_t sz); /* binary: last change of the n bytes (a checksum); the new n, 0 refuses */
} hng_ops_t;

/* The declaration of a device. Unset numbers and strings take the defaults noted here. */
typedef struct {
    const char *id;                  /* plugin id */
    int port;                        /* default TCP port */
    const char *term;                /* appended to every wire; default "\r" */
    int request;                     /* 0 push: the device sends its state; 1 request: one exchange in flight, the reply answers the command */
    char eol;                        /* a line of the device ends with this too, e.g. ';' (CR and LF always end one) */
    const char *strip;               /* characters removed from incoming lines (a prompt); default none */
    const char *const *errors;       /* request mode: a reply with one of these (any case) refuses the command */
    int n_errors;
    const char *const *poll;         /* queries sent every poll_ms; also once when the connection is up */
    int n_poll;
    const hng_rule_t *rules;
    int n_rules;
    const char *const *fields;       /* state field names */
    int n_fields;
    const hng_cmd_t *cmds;
    int n_cmds;
    const char *power;               /* state field that holds on/off, or "=on" for a device without a power state */
    const char *input, *muted, *volume; /* state field names for the Hub state (volume is a number 0 to 100) */
    const char *signal, *sound_mode;    /* text fields reported as the device's words, cut after a whole word at 23 bytes */
    const char *playing, *app;          /* playing, paused or idle; the app or source, at most 32 bytes */
    const char *title, *artist, *album; /* media text, at most 127 bytes */
    const char *elapsed, *duration;     /* number fields, seconds */
    const char *url;                    /* HTTP (HNG_HTTP): "https://{host}/path?command=", each wire is appended; NULL: TCP lines */
    const char *const *headers;         /* HTTP: "Name: value" lines of every request, values may hold {key} of a config field */
    int n_headers;
    const char *basic_user, *basic_pass; /* HTTP basic authentication from these config fields; no user field: an empty user */
    int tls_any;                        /* HTTPS to a device with its own certificate (HNG_TLS_ANY) */
    const char *ws;                     /* websocket (HNG_WS): the path, may hold {key} of a config field; default "/" */
    int wss;                            /* websocket over TLS: the unit's key is pinned on first use, Check forgets the pin */
    const char *ws_origin;              /* websocket: a unit that asks for an Origin header gets this followed by its host, e.g. "ws://" */
    const hng_frame_t *frame;           /* binary (HNG_BINARY): where a frame ends */
    const char *const *cfg, *const *cfg_default; /* the config fields wires and url use */
    int n_cfg;
    unsigned cfg_secret;                /* bit i: cfg[i] is never logged */
    const char *wake_mac;               /* the cfg field with the MAC: PowerOn or PowerToggle to a device that cannot be reached sends Wake-on-LAN and is answered ok */
    const char *learn_mac;              /* the state field with the MAC the device reports: kept in the data folder and used for wake-up when wake_mac is unset or empty */
    const char *percent;                /* characters that a setting placed in a wire has percent-encoded, e.g. "&=%" for a query string */
    const hng_limit_t *limits;          /* the ranges of number fields: never clamp only the wire */
    int n_limits;
    const char *once_poll, *once_field; /* a query for a value that does not change (a MAC, a model): left out once the unit has told once_field on this connection */
    int away_is_off;                    /* a unit that cannot be reached is reported as there and powered off (a device that closes its port in standby) */
    const hng_select_t *selects;
    int n_selects;
    int poll_ms, reply_ms;           /* defaults 30000 and 1000 */
    int gap_ms;                      /* quiet time before the next request to a device, default 500: small control ports hang when hammered */
    int linger_ms;                   /* TCP and binary: a device with one session is let go after this long with nothing to say; 0 keeps it */
    hng_ops_t ops;
} hng_plugin_t;

#define HNG_TABLE(name) .name = name, .n_##name = (int)(sizeof(name) / sizeof((name)[0]))

/* ---- API ---- */

int hng_main(int argc, char **argv, const hng_plugin_t *p);            /* the main loop; returns the exit code */
const char *hng_asked(const hng_dev_t *d);                             /* the wire (as written, before placeholders) whose answer is awaited, "" when none */
int hng_send(hng_dev_t *d, const char *wire);                          /* queue a wire: it leaves after the gap and, in request mode, the reply before it; 0 queued, -1 down or full */
void hng_reply(int fd, const char *id, int ok, const char *why);       /* the one reply of a command (fd -1: own socket) */
const char *hng_cfg(const hng_dev_t *d, const char *key);              /* the value of a setting of .cfg, "" when unset */
const char *hng_text(const hng_dev_t *d, const char *field);           /* state value of a text or enum field, "" when unknown */
long hng_num(const hng_dev_t *d, const char *field);                   /* state value of a number field, -1 when unknown */
void hng_set_text(hng_dev_t *d, const char *field, const char *v);     /* change the state; the Hub gets a report */
void hng_set_num(hng_dev_t *d, const char *field, long v);
int hng_json(const char *json, const char *path, char *out, size_t sz); /* HNG_WS, HNG_HTTP: the value at "a.b.0"; 0 when none */
uint64_t hng_now(void);                                                /* monotonic ms */
int hng_wake(const char *mac, const char *bcast, int port);            /* magic packet, 3 times; 0 sent */
int hng_token_save(const char *dir, const char *name, const char *text); /* written whole, renamed, mode 0600 */
int hng_token_load(const char *dir, const char *name, char *out, size_t sz);
int hng_default_decide(hng_dev_t *d, hng_job_t *job, char *wire, size_t sz); /* the table-driven decide, for a callback that only adds a case */

/* ---- Internal blocks (tested one by one in tests/) ---- */

/* hng-kit: line reader for text protocols. Tolerant of replies split at any byte, several lines in one read,
 * CR, LF or CRLF endings and Telnet option bytes. A line that does not fit is dropped whole, never cut. */


#ifndef HNG_LINE_MAX
#define HNG_LINE_MAX 128
#endif
#if defined(HNG_HTTP) || defined(HNG_WS) || defined(HNG_JSON) /* JSON: names and titles are UTF-8 */
#define HNG_LINE_UTF8 1
#else
#define HNG_LINE_UTF8 0
#endif

typedef struct {
    char buf[HNG_LINE_MAX];
    size_t len;
    int iac, over;
    char eol;
} hng_line_t;

PLG_FN void hng_line_feed(hng_line_t *l, const unsigned char *d, size_t n, int telnet,
                          void (*line)(void *ctx, const char *s), void *ctx) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = d[i];
        if (telnet) {
            if (l->iac == 1) {
                l->iac = c >= 0xFB && c <= 0xFE ? 2 : 0;
                continue;
            }
            if (l->iac == 2) {
                l->iac = 0;
                continue;
            }
            if (c == 0xFF) {
                l->iac = 1;
                continue;
            }
        }
        if (c == '\r' || c == '\n' || (l->eol && c == (unsigned char)l->eol)) {
            if (!l->over && l->len) {
                l->buf[l->len] = '\0';
                line(ctx, l->buf);
            }
            l->len = 0;
            l->over = 0;
        } else if (c >= 0x20 && c != 0x7F && (c < 0x7F || HNG_LINE_UTF8)) {
            if (l->over) continue;
            if (l->len + 1 >= sizeof(l->buf)) l->over = 1;
            else l->buf[l->len++] = (char)c;
        }
    }
}


/* hng-kit: frame reader for binary protocols, the same buffer: a frame is handed over whole or dropped whole. */
PLG_FN void hng_frame_feed(hng_line_t *l, const hng_frame_t *f, const unsigned char *d, size_t n,
                           void (*frame)(void *ctx, const unsigned char *p, size_t n), void *ctx) {
    size_t sn = f->start ? strlen(f->start) : 0, en = f->end ? strlen(f->end) : 0;
    unsigned char *b = (unsigned char *)l->buf;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = d[i];
        if (l->over > 0) { /* the rest of a frame that was too long */
            l->over--;
            continue;
        }
        if (l->len < sn && c != (unsigned char)f->start[l->len]) {
            l->len = 0;
            if (c != (unsigned char)f->start[0]) continue;
        }
        b[l->len++] = c;
        int whole = 0;
        if (f->size) {
            whole = l->len >= (size_t)f->size;
        } else if (en) {
            whole = l->len >= sn + en && !memcmp(b + l->len - en, f->end, en);
        } else if (l->len == (size_t)(f->len_at + f->len_bytes)) {
            unsigned long v = 0;
            for (int k = 0; k < f->len_bytes; k++) v = v << 8 | b[f->len_at + (f->little ? f->len_bytes - 1 - k : k)];
            long total = v > 0xFFFF ? -1 : (long)l->len + (long)v + f->tail;
            if (total < (long)l->len) l->len = 0; /* nonsense: look for the next start */
            else if (total > (long)sizeof(l->buf)) l->over = (int)(total - (long)l->len), l->len = 0;
            else whole = (size_t)total == l->len, l->iac = (int)total;
            if (!whole) continue;
        } else {
            whole = l->iac && l->len == (size_t)l->iac;
        }
        if (whole) {
            if (!l->over) {
                if (en && l->iac < 0) l->iac = 0; /* the end of a frame that did not fit */
                else frame(ctx, b, l->len);
            }
            l->len = 0;
            if (!en) l->iac = 0;
        } else if (l->len >= sizeof(l->buf)) { /* too long: keep what an end mark may begin with */
            size_t keep = en > 1 ? en - 1 : 0;
            memmove(b, b + l->len - keep, keep);
            l->len = keep;
            l->iac = en ? -1 : 0;
        }
    }
}

/* hng-kit: one persistent TCP connection per device. Non-blocking connect with a deadline, a bounded send
 * buffer that takes a whole line or none, partial-send aware flush, back-off for the next try. */


#ifndef HNG_TX_MAX
#define HNG_TX_MAX 1024
#endif

typedef struct {
    int fd, up, fails, pid; /* pid: the HTTP worker on the other end of fd */
    uint64_t deadline, last_try, last_rx, last_probe;
    char tx[HNG_TX_MAX];
    size_t tx_len;
    hng_line_t ln;
} hng_conn_t;

PLG_FN void hng_conn_init(hng_conn_t *c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

PLG_FN void hng_conn_close(hng_conn_t *c) {
    if (c->fd >= 0) close(c->fd);
    if (c->pid > 0) kill(c->pid, SIGKILL);
    c->pid = 0;
    c->fd = -1;
    c->up = 0;
    c->tx_len = 0;
    memset(&c->ln, 0, sizeof(c->ln));
}

/* 1 connected at once, 0 under way, -1 failed */
PLG_FN int hng_conn_start(hng_conn_t *c, const char *host, int port, uint64_t now, int connect_ms) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    c->last_try = now;
    if (port <= 0 || port > 65535 || plg_resolve_ipv4(host, &sin.sin_addr) != 0) {
        c->fails++;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        c->fails++;
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r != 0 && errno != EINPROGRESS) {
        close(fd);
        c->fails++;
        return -1;
    }
    c->fd = fd;
    c->deadline = now + (uint64_t)connect_ms;
    if (r == 0) {
        c->up = 1;
        c->last_rx = now;
        return 1;
    }
    return 0;
}

/* After POLLOUT or POLLERR on a connect under way: 1 up, -1 failed (closed) */
PLG_FN int hng_conn_finish(hng_conn_t *c, uint64_t now) {
    int err = 0;
    socklen_t el = sizeof(err);
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
        c->up = 1;
        c->last_rx = now;
        return 1;
    }
    hng_conn_close(c);
    c->fails++;
    return -1;
}

/* Both parts, or nothing: -1 when they do not fit */
PLG_FN int hng_conn_add(hng_conn_t *c, const void *text, size_t a, const void *term, size_t b) {
    if (a + b > sizeof(c->tx) - c->tx_len) return -1;
    memcpy(c->tx + c->tx_len, text, a);
    memcpy(c->tx + c->tx_len + a, term, b);
    c->tx_len += a + b;
    return 0;
}

PLG_FN int hng_conn_put(hng_conn_t *c, const char *text, const char *term) {
    return hng_conn_add(c, text, strlen(text), term, strlen(term));
}

/* 0 fine (maybe data left), -1 the connection broke (closed) */
PLG_FN int hng_conn_flush(hng_conn_t *c) {
    while (c->fd >= 0 && c->up && c->tx_len) {
        ssize_t n = send(c->fd, c->tx, c->tx_len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            memmove(c->tx, c->tx + n, c->tx_len - (size_t)n);
            c->tx_len -= (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            return 0;
        } else {
            hng_conn_close(c);
            return -1;
        }
    }
    return 0;
}

/* What is there: its length, 0 for nothing, -1 when the peer closed or the socket broke (closed) */
PLG_FN ssize_t hng_conn_recv(hng_conn_t *c, uint64_t now, unsigned char *rx, size_t sz) {
    ssize_t n = recv(c->fd, rx, sz, MSG_DONTWAIT);
    if (n > 0) {
        c->last_rx = now;
        return n;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    hng_conn_close(c);
    return -1;
}

/* Reads what is there and feeds the lines to cb. -1 when the peer closed or the socket broke (closed) */
PLG_FN int hng_conn_read(hng_conn_t *c, uint64_t now, int telnet, void (*cb)(void *ctx, const char *s), void *ctx) {
    unsigned char rx[512];
    ssize_t n = hng_conn_recv(c, now, rx, sizeof(rx));
    if (n > 0) hng_line_feed(&c->ln, rx, (size_t)n, telnet, cb, ctx);
    return n < 0 ? -1 : 0;
}

PLG_FN uint64_t hng_backoff_ms(int fails, uint64_t base, uint64_t max) {
    uint64_t w = base << (fails > 4 ? 4 : fails);
    return w > max ? max : w;
}


/* hng-kit: a fixed table of devices. A device that is not in the Hub's list gives up its place when idle.
 * The device struct of a plugin starts with a hng_slot_t; the functions walk the table by stride. */


typedef struct {
    int used, listed;
    char id[64], host[64];
    int port;
    uint64_t last_cmd;
    char cfg[HNG_MAX_CFG][HNG_CFG_LEN];
} hng_slot_t;

PLG_FN void *hng_slot_at(void *base, size_t stride, int i) {
    return (char *)base + (size_t)i * stride;
}

PLG_FN void *hng_slot_find(void *base, size_t stride, int n, const char *id) {
    for (int i = 0; i < n; i++) {
        hng_slot_t *s = hng_slot_at(base, stride, i);
        if (s->used && strcmp(s->id, id) == 0) return s;
    }
    return NULL;
}

/* A free slot, else the idle unlisted one whose last command is the oldest (busy says whether work is open on
 * it; evicted runs before the slot is reused). NULL when every slot is listed or busy. */
PLG_FN void *hng_slot_take(void *base, size_t stride, int n, int (*busy)(void *), void (*evicted)(void *)) {
    hng_slot_t *best = NULL;
    for (int i = 0; i < n; i++) {
        hng_slot_t *s = hng_slot_at(base, stride, i);
        if (!s->used) return s;
        if (s->listed || busy(s)) continue;
        if (!best || s->last_cmd < best->last_cmd) best = s;
    }
    if (best) evicted(best);
    return best;
}


/* hng-kit: the commands of one device wait here in order. The front one is decided when it is at the front
 * (the state may have changed since it arrived), not on arrival. A held command waits for a state or an
 * expiry and is cancelled by a named command. */



struct hng_job {
    char id[32], cmd[160];
    long value;
    int asked, held; /* held: it came from a key's repeat */
    uint64_t until;
};

typedef struct {
    hng_job_t j[HNG_Q];
    int n;
} hng_queue_t;


/* 0 queued, -1 full, -2 the id or the command does not fit (never cut) */
PLG_FN int hng_q_push(hng_queue_t *q, const char *id, const char *cmd, long value, uint64_t until) {
    if (strlen(cmd) >= sizeof(q->j[0].cmd) || strlen(id) >= sizeof(q->j[0].id)) return -2;
    if (q->n >= HNG_Q) return -1;
    hng_job_t *j = &q->j[q->n++];
    memset(j, 0, sizeof(*j));
    snprintf(j->id, sizeof(j->id), "%s", id);
    snprintf(j->cmd, sizeof(j->cmd), "%s", cmd);
    j->value = value;
    j->until = until;
    return 0;
}

PLG_FN void hng_q_pop(hng_queue_t *q) {
    if (q->n <= 0) return;
    memmove(&q->j[0], &q->j[1], (size_t)(q->n - 1) * sizeof(q->j[0]));
    q->n--;
}

PLG_FN void hng_q_remove(hng_queue_t *q, int i) {
    if (i < 0 || i >= q->n) return;
    memmove(&q->j[i], &q->j[i + 1], (size_t)(q->n - i - 1) * sizeof(q->j[0]));
    q->n--;
}

/* The nearest expiry (UINT64_MAX when empty) */
PLG_FN uint64_t hng_q_due(const hng_queue_t *q) {
    uint64_t w = UINT64_MAX;
    for (int i = 0; i < q->n; i++)
        if (q->j[i].until < w) w = q->j[i].until;
    return w;
}

/* Jobs whose time is over leave the queue; gone is called for each, in order */
PLG_FN int hng_q_expire(hng_queue_t *q, uint64_t now, void (*gone)(void *ctx, hng_job_t *j), void *ctx) {
    int n = 0;
    for (int i = 0; i < q->n;) {
        if (now < q->j[i].until) {
            i++;
            continue;
        }
        gone(ctx, &q->j[i]);
        hng_q_remove(q, i);
        n++;
    }
    return n;
}

/* Decides the front job, again and again while it is not HNG_WAIT. decide returns HNG_SEND (go), HNG_WAIT (keep it at
 * the front) or HNG_REFUSE; done(ctx, job, verdict) runs for each job that leaves. Stops after the queue is empty. */
PLG_FN void hng_q_run(hng_queue_t *q, int (*decide)(void *ctx, hng_job_t *j), void (*done)(void *ctx, hng_job_t *j, int verdict), void *ctx) {
    for (int guard = 0; q->n && guard < HNG_Q * 2; guard++) {
        hng_job_t *j = &q->j[0];
        int v = decide(ctx, j);
        if (v == HNG_WAIT) return;
        hng_job_t copy = *j;
        hng_q_pop(q);
        done(ctx, &copy, v);
    }
}


/* hng-kit: report timing and poll deadlines. The timeout of poll() comes from the nearest deadline and is never
 * zero for a deadline in the past (a past deadline that nothing advances spins the Hub's one core). */


PLG_FN void hng_next(uint64_t *w, uint64_t t) {
    if (t < *w) *w = t;
}

/* ms to wait for deadline w: at most cap_ms, at least 5 */
PLG_FN int hng_timeout(uint64_t w, uint64_t now, int cap_ms) {
    if (w == UINT64_MAX) return cap_ms;
    if (w <= now) return 5;
    return w - now > (uint64_t)cap_ms ? cap_ms : (int)(w - now);
}

/* A change goes out after it settled, at most one report per gap, and a heartbeat when nothing changes */
typedef struct {
    int dirty;
    uint64_t first, last, sent;
} hng_report_t;

PLG_FN void hng_report_mark(hng_report_t *r, uint64_t now) {
    if (!r->dirty) r->first = now;
    r->last = now;
    r->dirty = 1;
}

PLG_FN int hng_report_due(const hng_report_t *r, uint64_t now, uint64_t gap, uint64_t settle, uint64_t heartbeat) {
    int beat = r->sent && now - r->sent >= heartbeat;
    if (!r->dirty && !beat) return 0;
    if (r->sent && now - r->sent < gap) return 0;
    if (!beat && now - r->last < settle && now - r->first < 2000) return 0;
    return 1;
}

PLG_FN uint64_t hng_report_next(const hng_report_t *r, uint64_t heartbeat, uint64_t gap, uint64_t settle) {
    uint64_t w = r->sent ? r->sent + heartbeat : UINT64_MAX;
    if (r->dirty) {
        uint64_t d = r->last + settle;
        if (r->first + 2000 < d) d = r->first + 2000;
        if (r->sent && r->sent + gap > d) d = r->sent + gap;
        if (d < w) w = d;
    }
    return w;
}

PLG_FN void hng_report_sent(hng_report_t *r, uint64_t now) {
    r->dirty = 0;
    r->sent = now;
}


/* The pairing answer the Hub polls: /tmp/plugins/<id>.status */
static uint64_t s_log_t0, s_check_at;
static const char *s_log_id = "plugin";

/* One short line in the plugin's output, which the Hub keeps in its daemon log: what the plugin did, when (ms since it started) and to which unit (x.x.x.N).
 * A host name or anything secret is never printed. */
PLG_FN void hng_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
PLG_FN void hng_log(const char *fmt, ...) {
    char line[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("[*] %s: +%llu ms %s\n", s_log_id, (unsigned long long)(plg_mono_ms() - s_log_t0), line);
    fflush(stdout);
}

PLG_FN const char *hng_addr(const char *host, int port, char *out, size_t sz) {
    unsigned a, b, c, d;
    char tail;
    if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4) snprintf(out, sz, "x.x.x.%u:%d", d, port);
    else snprintf(out, sz, "<host>:%d", port);
    return out;
}

PLG_FN void hng_pair_status(const char *plugin_id, int ok, const char *msg) {
    hng_log("Check %s after %llu ms: %s", ok ? "answered" : "failed", (unsigned long long)(s_check_at ? plg_mono_ms() - s_check_at : 0), msg);
    plg_status(plugin_id, ok, "start_pair", ok ? "done" : "error", msg, "");
}


#define HNG_MAGIC_LEN 102

PLG_FN void hng_magic(const unsigned char mac[6], unsigned char out[HNG_MAGIC_LEN]) {
    memset(out, 0xFF, 6);
    for (int i = 0; i < 16; i++) memcpy(out + 6 + i * 6, mac, 6);
}


/* ---- Wire trace: the last lines sent and received, opt-in per device (config trace = 1), dumped to the plugin log by the command TraceDump ---- */

#define HNG_TRACE_N 64
#define HNG_TRACE_LEN 96

typedef struct {
    uint64_t t[HNG_TRACE_N];
    char dir[HNG_TRACE_N], text[HNG_TRACE_N][HNG_TRACE_LEN];
    int head, n;
} hng_trace_t;

/* Text after one of these words (and any = : space or quote) is replaced by *** up to the next space, quote, comma or brace */
PLG_FN void hng_redact(char *s) {
    static const char *const words[] = {"password", "passwd", "pass", "token", "secret", "key", "pin", "auth", "psk", "code"};
    for (size_t i = 0; s[i]; i++) {
        if (i && isalnum((unsigned char)s[i - 1])) continue;
        for (size_t w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
            size_t n = strlen(words[w]);
            if (strncasecmp(s + i, words[w], n) != 0) continue;
            size_t k = i + n;
            while (s[k] && strchr("=:\" '", s[k])) k++;
            if (k == i + n && s[k] != ' ') continue;
            while (s[k] == ' ') k++;
            size_t e = k;
            while (s[e] && !strchr(" \",'}]", s[e])) e++;
            if (e == k) continue;
            memmove(s + k + 3, s + e, strlen(s + e) + 1);
            memcpy(s + k, "***", 3);
            i = k + 2;
            break;
        }
    }
}

PLG_FN void hng_trace_add(hng_trace_t *t, uint64_t ms, char dir, const char *text) {
    int at = (t->head + t->n) % HNG_TRACE_N;
    if (t->n == HNG_TRACE_N) {
        t->head = (t->head + 1) % HNG_TRACE_N;
        at = (t->head + t->n - 1) % HNG_TRACE_N;
    } else {
        t->n++;
    }
    char tmp[HNG_TRACE_LEN * 2 + 8];
    size_t n = 0;
    for (const char *p = text; *p && n < sizeof(tmp) - 4; p++) tmp[n++] = (unsigned char)*p >= 0x20 && (unsigned char)*p < 0x7F ? *p : '.';
    tmp[n] = '\0';
    hng_redact(tmp);
    t->t[at] = ms;
    t->dir[at] = dir;
    if (strlen(tmp) >= HNG_TRACE_LEN) memcpy(tmp + HNG_TRACE_LEN - 4, "...", 4);
    size_t k = strlen(tmp) < HNG_TRACE_LEN ? strlen(tmp) : HNG_TRACE_LEN - 1;
    memcpy(t->text[at], tmp, k);
    t->text[at][k] = 0;
}

PLG_FN int hng_trace_dump(const hng_trace_t *t, FILE *f) {
    for (int i = 0; i < t->n; i++) {
        int at = (t->head + i) % HNG_TRACE_N;
        fprintf(f, "[%llu] %c %s\n", (unsigned long long)t->t[at], t->dir[at], t->text[at]);
    }
    return t->n;
}

/* ---- Engine ---- */

#ifndef CONNECT_MS
#define CONNECT_MS 1200
#endif
#ifndef CONNECT_RETRY_MS
#define CONNECT_RETRY_MS 5000
#endif
#ifndef CONNECT_BACKOFF_MAX_MS
#define CONNECT_BACKOFF_MAX_MS 60000
#endif
#ifndef SILENCE_MS
#define SILENCE_MS 45000
#endif
#ifndef SILENCE_SLACK_MS
#define SILENCE_SLACK_MS 15000
#endif
#ifndef IDLE_CLOSE_MS
#define IDLE_CLOSE_MS 15000
#endif
#ifndef CMD_WAIT_MS
#define CMD_WAIT_MS 3000
#endif
#define PAIR_TIMEOUT_S 5 /* what the manifest tells the Hub to wait for a Check (gen/emit.py reads it from here) */
#ifndef PAIR_WAIT_MS
#define PAIR_WAIT_MS (PAIR_TIMEOUT_S * 1000 - 500) /* the Check is answered, or told it was not, half a second before the Hub gives up */
#endif
#ifndef POLL_MS
#define POLL_MS 30000
#endif
#ifndef REPLY_MS
#define REPLY_MS 1000
#endif
#ifndef HTTP_REPLY_MS
#define HTTP_REPLY_MS 2000
#endif
#ifndef SEND_GAP_MS
#define SEND_GAP_MS 500
#endif
#ifndef CONNECT_GAP_MS
#define CONNECT_GAP_MS 2000
#endif
#ifndef HEALTHY_MS
#define HEALTHY_MS 10000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif
#ifndef REPORT_SETTLE_MS
#define REPORT_SETTLE_MS 300
#endif
#ifndef REPORT_HEARTBEAT_MS
#define REPORT_HEARTBEAT_MS 25000
#endif
#define HNG_MISS_MAX 3
#ifndef HNG_MISS_RETRY_MS
#define HNG_MISS_RETRY_MS 300000 /* a query given up on is tried once more this often */
#endif
#define HNG_TOO_MANY 429
#define HNG_CONFLICT 409 /* the device has no such value in its present state */
#define HNG_OUT 8 /* wires a device holds for its turn; one place is kept for the command itself */

enum { HNG_W_POLL = 1, HNG_W_CMD, HNG_W_HOOK };

typedef struct {
    char wire[HNG_WIRE_LEN], id[32];
    int kind, poll, more; /* more: another request of the same command follows */
    long value;
    uint64_t until;
} hng_out_t;

#if defined(HNG_HTTP) || defined(HNG_WS)
/* A worker process for a transport that blocks: this end of a socket pair, -1 on failure. In the worker *pid is 0. */
PLG_FN int hng_fork(int *pid) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    *pid = fork();
    if (*pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        for (int i = 3; i < 256; i++)
            if (i != sv[1]) close(i);
        return sv[1];
    }
    close(sv[1]);
    if (*pid < 0) {
        close(sv[0]);
        return -1;
    }
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
    return sv[0];
}

PLG_FN void hng_pin_path(const char *id, const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/pin-%s", plg_data_dir(id), host);
}

#endif

#if defined(HNG_HTTP) || defined(HNG_WS) || defined(HNG_JSON)
/* ---- JSON field paths ---- */

PLG_FN const char *hng_js_space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* Past the string that starts at p, NULL when it does not end */
PLG_FN const char *hng_js_string(const char *p) {
    for (p++; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '"') return p + 1;
    }
    return NULL;
}

/* Past the value at p, NULL when the text ends inside it */
PLG_FN const char *hng_js_skip(const char *p) {
    int depth = 0;
    p = hng_js_space(p);
    do {
        if (*p == '"') {
            if (!(p = hng_js_string(p))) return NULL;
        } else if (*p == '{' || *p == '[') {
            depth++, p++;
        } else if (*p == '}' || *p == ']') {
            if (!depth) return NULL;
            depth--, p++;
        } else if (!*p) {
            return NULL;
        } else if (!depth) {
            while (*p && !strchr(",}] \t\r\n", *p)) p++;
        } else {
            p++;
        }
    } while (depth);
    return p;
}

PLG_FN int hng_js_hex4(const char *p, unsigned *out) {
    *out = 0;
    for (int i = 0; i < 4; i++) {
        int v = plg_hex_nibble(p[i]);
        if (v < 0) return -1;
        *out = *out * 16 + (unsigned)v;
    }
    return 0;
}

/* The string at p, unescaped into out as UTF-8, cut before a character that does not fit */
PLG_FN void hng_js_text(const char *p, char *out, size_t sz) {
    size_t o = 0;
    for (p++; *p && *p != '"'; p++) {
        char u[4];
        size_t n = 1;
        u[0] = *p;
        if (*p == '\\' && p[1]) {
            p++;
            const char *from = "bfnrt", *e = strchr(from, *p);
            u[0] = e ? "\b\f\n\r\t"[e - from] : *p;
            unsigned cp, low;
            if (*p == 'u' && hng_js_hex4(p + 1, &cp) == 0) {
                p += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && p[1] == '\\' && p[2] == 'u' && hng_js_hex4(p + 3, &low) == 0 && low >= 0xDC00 && low < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    p += 6;
                }
                if (cp < 0x80) u[0] = (char)cp;
                else if (cp < 0x800) u[0] = (char)(0xC0 | cp >> 6), u[1] = (char)(0x80 | (cp & 63)), n = 2;
                else if (cp < 0x10000) u[0] = (char)(0xE0 | cp >> 12), u[1] = (char)(0x80 | (cp >> 6 & 63)), u[2] = (char)(0x80 | (cp & 63)), n = 3;
                else u[0] = (char)(0xF0 | cp >> 18), u[1] = (char)(0x80 | (cp >> 12 & 63)), u[2] = (char)(0x80 | (cp >> 6 & 63)), u[3] = (char)(0x80 | (cp & 63)), n = 4;
            }
        }
        if (o + n >= sz) break;
        memcpy(out + o, u, n);
        o += n;
    }
    out[o] = '\0';
}

/* The value at path ("a.b.0") of a JSON text: a string unescaped, a number or true or false as written.
 * 0 when there is none: a missing key, null, an object or array, or a text cut off before it. */
int hng_json(const char *p, const char *path, char *out, size_t sz) {
    out[0] = '\0';
    while (*path) {
        size_t n = strcspn(path, ".");
        p = hng_js_space(p);
        if (*p == '{') {
            for (p = hng_js_space(p + 1);; p = hng_js_space(p + 1)) {
                if (*p != '"') return 0;
                const char *key = p + 1, *end = hng_js_string(p);
                if (!end) return 0;
                p = hng_js_space(end);
                if (*p != ':') return 0;
                p++;
                if ((size_t)(end - 1 - key) == n && memcmp(key, path, n) == 0) break;
                if (!(p = hng_js_skip(p))) return 0;
                p = hng_js_space(p);
                if (*p != ',') return 0;
            }
        } else if (*p == '[') {
            p++;
            for (long i = strtol(path, NULL, 10); i > 0; i--) {
                if (!(p = hng_js_skip(p))) return 0;
                p = hng_js_space(p);
                if (*p != ',') return 0;
                p++;
            }
        } else {
            return 0;
        }
        path += n;
        if (*path == '.') path++;
    }
    p = hng_js_space(p);
    if (*p == '"') {
        if (!hng_js_string(p)) return 0;
        hng_js_text(p, out, sz);
        return 1;
    }
    size_t n = strcspn(p, ",}] \t\r\n");
    if (!n || n >= sz || *p == '{' || *p == '[' || *p == ']' || strncmp(p, "null", 4) == 0) return 0;
    memcpy(out, p, n);
    out[n] = '\0';
    return 1;
}
#endif

#ifdef HNG_WS
#ifndef HNG_WS_OPEN_MS
#define HNG_WS_OPEN_MS 4000 /* connect, TLS and upgrade */
#endif
#ifndef HNG_WS_PING_MS
#define HNG_WS_PING_MS 15000 /* a quiet unit is pinged; shorter than the silence that ends a connection */
#endif

static int s_ws_out = -1; /* the worker's end of the pair */

/* ws.h writes the path into the request line and has no place for more headers, so the Origin goes in behind the line */
PLG_FN void hng_ws_origin(char *path, size_t sz, const char *origin, const char *host) {
    size_t n = strlen(path);
    if (origin) snprintf(path + n, sz - n, " HTTP/1.1\r\nOrigin: %s%s\r\nX-Upgrade: websocket", origin, host);
}

/* A message of the device as one line for the engine */
PLG_FN void hng_ws_line(char *msg, size_t n) {
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)msg[i] < 0x20) msg[i] = ' ';
    msg[n] = '\n';
    if (plg_send_all(s_ws_out, msg, n + 1) != 0) _exit(0);
}

PLG_FN void hng_ws_meanwhile(const char *msg) { /* a message that came while a ping waited for its answer */
    static char copy[HNG_LINE_MAX];
    size_t n = strlen(msg);
    if (n < sizeof(copy) - 1) memcpy(copy, msg, n), hng_ws_line(copy, n);
}

/* Runs in the worker: '+' once the upgrade is done, then lines both ways; an empty line says the unit is still there */
PLG_FN void hng_ws_worker(int fd, const char *host, int port, const char *path, int secure, const char *pin) {
    static ws_t w;
    static tls_conn_t tls;
    static char msg[HNG_LINE_MAX], line[HNG_TX_MAX];
    size_t n = 0;
    s_ws_out = fd;
    if (ws_connect(&w, host, port, path, secure ? &tls : NULL, secure ? pin : NULL, HNG_WS_OPEN_MS) != 0 || plg_send_all(fd, "+", 1) != 0) return;
    uint64_t told = w.last_rx_ms;
    while (w.fd >= 0) {
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = w.fd, .events = POLLIN}};
        if (poll(p, 2, ws_pending(&w) ? 0 : 1000) < 0 && errno != EINTR) break;
        if (p[0].revents) {
            char in[512];
            ssize_t r = read(fd, in, sizeof(in));
            if (r <= 0) break;
            for (ssize_t i = 0; i < r; i++) {
                if (in[i] != '\n') {
                    if (n + 1 < sizeof(line)) line[n++] = in[i];
                    continue;
                }
                line[n] = '\0';
                n = 0;
                ws_send_text(&w, line);
            }
        }
        if (w.fd >= 0 && (ws_pending(&w) || p[1].revents)) {
            int got = ws_recv(&w, msg, sizeof(msg));
            if (got > 0 && got < (int)sizeof(msg) - 1) hng_ws_line(msg, (size_t)got); /* ws_recv cuts a longer one: dropped */
        }
        if (!ws_alive(&w, HNG_WS_PING_MS, 3000, hng_ws_meanwhile)) break;
        if (w.last_rx_ms != told) {
            told = w.last_rx_ms;
            if (plg_send_all(fd, "\n", 1) != 0) break;
        }
    }
}

PLG_FN int hng_ws_start(const char *host, int port, const char *path, int secure, const char *pin, int *pid) {
    int fd = hng_fork(pid);
    if (fd >= 0 && *pid == 0) {
        hng_ws_worker(fd, host, port, path, secure, pin);
        fflush(stdout);
        _exit(0);
    }
    return fd;
}

/* The worker's first byte: 1 the upgrade is done, -1 it failed (closed) */
PLG_FN int hng_ws_finish(hng_conn_t *c, uint64_t now) {
    char first = 0;
    ssize_t n = recv(c->fd, &first, 1, MSG_DONTWAIT);
    if (n == 1 && first == '+') {
        c->up = 1;
        c->last_rx = now;
        return 1;
    }
    hng_conn_close(c);
    c->fails++;
    return -1;
}
#endif

PLG_FN int hng_input_cmd(const char *cmd);
#define HUB_INPUTS hng_input_cmd
#include "hub_devices.h"
#include "events.h"
#ifdef HNG_HTTP
#include "hng_http.h"
#endif

struct hng_dev {
    hng_slot_t k;
    hng_conn_t c;
    hng_queue_t q;
    int avail, n_in, inflight, poll_idx, cur_poll, first_round, prompt_owed, trace, timeouts;
    uint64_t last_io, up_since;  /* the last byte sent or received, and when the connection came up */
    struct { char name[64], cmd[64]; } in[HNG_MAX_IN];
    char tv[HNG_MAX_FIELDS][HNG_VALUE_LEN];
    long nv[HNG_MAX_FIELDS];
    uint64_t inflight_until, next_poll;
    char inflight_id[32], asked[HNG_WIRE_LEN];
    hng_out_t out[HNG_OUT];
    int n_out, more;
    int parked;                      /* let go on purpose (.linger_ms): still available */
    int lost, bad_rounds;            /* HTTP: no answer; rounds in a row that asked to be left alone */
    uint64_t refused;                /* HTTP: bit i, poll i of this round was refused */
    int answered, failed, slow_down; /* HTTP: of this round */
    const char *path;             /* HTTP: what the url puts before every wire */
    unsigned char miss[HNG_MAX_POLL];
    uint64_t again[HNG_MAX_POLL];   /* when a query given up on is asked once more */
    uint32_t fed[HNG_MAX_POLL];     /* the fields its answers have set */
    int matched;                    /* the last line set or confirmed a field */
    int told;                       /* the unit has told .once_field on this connection */
};

static const hng_plugin_t *P;
static hng_dev_t s_dev[HNG_MAX_DEVS];
static hng_report_t s_rep;
static hng_trace_t s_trace;
static inv_t s_inv = {.fd = -1};
static int s_inv_again;
static struct {
    char id[64], host[64];
    int port, n_in, trace;
    struct { char name[64], cmd[64]; } in[HNG_MAX_IN];
    char cfg[HNG_MAX_CFG][HNG_CFG_LEN];
} s_new[HNG_MAX_DEVS];
static int s_nnew, s_hub_fd = -1;
static int s_f_power = -1, s_f_input = -1, s_f_muted = -1, s_f_volume = -1;

uint64_t hng_now(void) { return plg_mono_ms(); }

PLG_FN int hng_field(const char *name) {
    for (int i = 0; name && i < P->n_fields; i++)
        if (strcmp(P->fields[i], name) == 0) return i;
    return -1;
}

const char *hng_text(const hng_dev_t *d, const char *field) {
    int f = hng_field(field);
    return f < 0 ? "" : d->tv[f];
}

long hng_num(const hng_dev_t *d, const char *field) {
    int f = hng_field(field);
    return f < 0 ? -1 : d->nv[f];
}

/* Only what the Hub is shown dirties its report: a field a plugin keeps for itself never does */
PLG_FN void hng_mark(const hng_dev_t *d, int f) {
    const char *const shown[] = {P->power, P->input, P->muted, P->volume, P->signal, P->sound_mode, P->playing, P->app,
                                 P->title, P->artist, P->album, P->elapsed, P->duration};
    int hit = 0;
    for (size_t i = 0; i < sizeof(shown) / sizeof(shown[0]); i++) hit |= shown[i] && strcmp(shown[i], P->fields[f]) == 0;
    for (int i = 0; i < P->n_selects; i++) hit |= P->selects[i].state && strcmp(P->selects[i].field, P->fields[f]) == 0;
    if (hit && d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
}

PLG_FN long hng_bounded(int f, long v) {
    for (int i = 0; v >= 0 && i < P->n_limits; i++)
        if (strcmp(P->limits[i].field, P->fields[f]) == 0) return v < P->limits[i].min ? P->limits[i].min : v > P->limits[i].max ? P->limits[i].max : v;
    return v;
}

PLG_FN void hng_told(hng_dev_t *d, int f) {
    if (P->once_field && strcmp(P->once_field, P->fields[f]) == 0) d->told = 1;
}

PLG_FN void hng_mac_name(const hng_dev_t *d, char *out, size_t sz) {
    snprintf(out, sz, "mac-%s", d->k.host);
}

PLG_FN void hng_learn(const hng_dev_t *d, int f) {
    unsigned char m[6];
    char name[80];
    if (!P->learn_mac || f != hng_field(P->learn_mac) || wol_parse_mac(d->tv[f], m) != 0) return;
    hng_mac_name(d, name, sizeof(name));
    hng_token_save(plg_data_dir(P->id), name, d->tv[f]);
}

void hng_set_text(hng_dev_t *d, const char *field, const char *v) {
    int f = hng_field(field);
    if (f < 0 || strlen(v) >= HNG_VALUE_LEN) return;
    if (v[0]) hng_told(d, f);
    if (strcmp(d->tv[f], v) == 0) return;
    snprintf(d->tv[f], HNG_VALUE_LEN, "%s", v);
    hng_learn(d, f);
    hng_mark(d, f);
}

void hng_set_num(hng_dev_t *d, const char *field, long v) {
    int f = hng_field(field);
    if (f < 0) return;
    v = hng_bounded(f, v);
    if (v >= 0) hng_told(d, f);
    if (d->nv[f] == v) return;
    d->nv[f] = v;
    hng_mark(d, f);
}

void hng_reply(int fd, const char *id, int ok, const char *why) {
    plg_msg_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(fd < 0 ? s_hub_fd : fd, &m, ok, why);
}

int hng_wake(const char *mac, const char *bcast, int port) {
    unsigned char m[6];
#ifdef HNG_TEST_WAKE_PORT /* host tests: the packet goes to the fake device */
    bcast = "127.0.0.1";
    port = HNG_TEST_WAKE_PORT;
#endif
    return wol_parse_mac(mac, m) == 0 ? wol_send(m, bcast, port) : -1;
}

int hng_token_save(const char *dir, const char *name, const char *text) {
    char path[512];
    if (!dir || !name || !name[0] || strchr(name, '/') || strlen(text) > 4000) return -1;
    if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) return -1;
    mkdir(dir, 0700);
    return plg_write_file(path, text, 0600);
}

int hng_token_load(const char *dir, const char *name, char *out, size_t sz) {
    char path[512];
    if (!dir || !name || strchr(name, '/') || snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) return -1;
    return plg_read_file(path, out, sz);
}

PLG_FN const hng_cmd_t *hng_find_cmd(const char *name) {
    for (int i = 0; i < P->n_cmds; i++)
        if (plg_streq(P->cmds[i].name, name)) return &P->cmds[i];
    return NULL;
}

PLG_FN int hng_input_cmd(const char *cmd) {
    const hng_cmd_t *c = hng_find_cmd(cmd);
    return c && c->input;
}

PLG_FN void hng_input_name(const hng_dev_t *d, const char *value, char *out, size_t sz) {
    out[0] = '\0';
    if (!value[0]) return;
    const char *named = NULL;
    for (int i = 0; i < P->n_cmds; i++)
        if (P->cmds[i].input && strcmp(P->cmds[i].input, value) == 0) named = P->cmds[i].name;
    if (d->n_in == 0) {
        snprintf(out, sz, "%s", named ? named : value);
        return;
    }
    for (int i = 0; i < d->n_in; i++)
        if ((named && plg_streq(d->in[i].cmd, named)) || plg_streq(d->in[i].name, value)) {
            snprintf(out, sz, "%s", d->in[i].name);
            return;
        }
}

PLG_FN void hng_clear_state(hng_dev_t *d) {
    memset(d->tv, 0, sizeof(d->tv));
    for (int f = 0; f < HNG_MAX_FIELDS; f++) d->nv[f] = -1;
    d->avail = d->inflight = 0;
    d->poll_idx = d->cur_poll = -1;
    memset(d->miss, 0, sizeof(d->miss));
}

/* One request at a time with a quiet gap before the next. Unanswered polls double the gap before the next poll, never before a command. */
PLG_FN uint64_t hng_gap(const hng_dev_t *d, int poll) {
    uint64_t g = (uint64_t)(P->gap_ms ? P->gap_ms : SEND_GAP_MS);
    return poll ? g << (d->timeouts > 6 ? 6 : d->timeouts) : g;
}

PLG_FN int hng_ready(const hng_dev_t *d, uint64_t now, int poll) {
    return !d->last_io || now >= d->last_io + hng_gap(d, poll);
}

/* The gap of the wire that is next: the polls' own, unless the user waits behind it */
PLG_FN int hng_next_is_poll(const hng_dev_t *d) {
    return !d->q.n && (!d->n_out || d->out[0].kind == HNG_W_POLL);
}

PLG_FN uint64_t hng_reply_ms(void) {
    return (uint64_t)(P->reply_ms ? P->reply_ms : P->url ? HTTP_REPLY_MS : REPLY_MS);
}

/* A placeholder at p ("{name}", "{name+n}", "{name-n}", "{!name}"): its length, 0 when p is none */
PLG_FN size_t hng_placeholder(const char *p, char *name, size_t sz, char *op, long *step) {
    const char *s = p + 1;
    *op = 0;
    *step = 0;
    if (*p != '{') return 0;
    if (*s == '!') *op = '!', s++;
    size_t n = 0;
    while ((*s >= 'a' && *s <= 'z') || (n && (*s == '_' || (*s >= '0' && *s <= '9')))) {
        if (n + 1 >= sz) return 0;
        name[n++] = *s++;
    }
    name[n] = '\0';
    if (n && !*op && (*s == '+' || *s == '-')) {
        *op = *s;
        char *end;
        *step = strtol(s + 1, &end, 10);
        s = end;
    }
    return n && *s == '}' ? (size_t)(s - p) + 1 : 0;
}

PLG_FN int hng_cfg_index(const char *key) {
    for (int i = 0; i < P->n_cfg; i++)
        if (strcmp(P->cfg[i], key) == 0) return i;
    return -1;
}

const char *hng_cfg(const hng_dev_t *d, const char *key) {
    int c = hng_cfg_index(key);
    return c < 0 ? "" : d->k.cfg[c];
}

/* The value a placeholder stands for; NULL, or why it has none. apply: the state takes the value that is about to be sent. */
PLG_FN const char *hng_value_of(hng_dev_t *d, const char *name, char op, long step, long value, int apply, int mask, char *out, size_t sz) {
    int c = hng_cfg_index(name), f = hng_field(name);
#ifdef HNG_BINARY
    #define HNG_NUMBER "%02lX" /* a number in a hex wire is one byte */
#else
    #define HNG_NUMBER "%ld"
#endif
    if (c >= 0) {
        snprintf(out, sz, "%s", mask && (P->cfg_secret >> c & 1) ? "***" : d->k.cfg[c]);
        if (!out[0]) return "a setting of the device is empty";
        if (P->percent && !(mask && (P->cfg_secret >> c & 1))) {
            const char *v = d->k.cfg[c];
            for (size_t at = 0; *v && at + 4 < sz; v++)
                at += (size_t)snprintf(out + at, sz - at, strchr(P->percent, *v) ? "%%%02X" : "%c", (unsigned char)*v);
        }
    } else if (!op && strcmp(name, "value") == 0) {
        snprintf(out, sz, HNG_NUMBER, value < 0 ? 0 : value > 100 ? 100 : value);
    } else if (op == '!' && f >= 0) {
        const char *other = strcmp(d->tv[f], "on") == 0 ? "off" : strcmp(d->tv[f], "off") == 0 ? "on" : NULL;
        out[0] = '\0';
        for (int i = 0; other && i < P->n_rules; i++)
            for (int k = 0; P->rules[i].field == f && P->rules[i].type == HNG_ENUM && k < P->rules[i].nvals; k++)
                if (strcmp(P->rules[i].canon[k], other) == 0 && strcmp(P->rules[i].wire[k], "*") != 0) snprintf(out, sz, "%s", P->rules[i].wire[k]);
        if (!out[0]) return "the device state is not known";
        if (apply) hng_set_text(d, name, other);
    } else if (f >= 0) {
        if (op ? d->nv[f] < 0 : !d->tv[f][0] && d->nv[f] < 0) return "the device state is not known";
        long v = d->nv[f] + (op == '-' ? -step : step);
        v = v < 0 ? 0 : v > 100 && op ? 100 : v;
        v = hng_bounded(f, v);
        if (d->tv[f][0] && !op) snprintf(out, sz, "%s", d->tv[f]);
        else snprintf(out, sz, HNG_NUMBER, v);
        if (apply && op) hng_set_num(d, name, v);
    } else {
        return "unknown placeholder";
    }
    return NULL;
}

/* A wire with its placeholders filled in: NULL, or why it cannot be sent */
PLG_FN const char *hng_expand(hng_dev_t *d, const char *wire, long value, int apply, int mask, char *out, size_t sz) {
    size_t at = 0;
    out[0] = '\0';
#ifdef HNG_HTTP
    int body = 0;
#endif
    for (const char *p = wire; *p;) {
        char name[32], op, val[HNG_CFG_LEN + HNG_VALUE_LEN], lit[2] = {*p, 0};
        long step;
        size_t n = hng_placeholder(p, name, sizeof(name), &op, &step);
        const char *text = lit;
        if (n) {
            const char *why = hng_value_of(d, name, op, step, value, apply, mask, val, sizeof(val));
            if (why) return why;
            for (const char *c = val; *c; c++)
                if ((unsigned char)*c < 0x20 || *c == 0x7F) return "a setting holds a control character";
            text = val;
        }
#ifdef HNG_HTTP
        char json[2 * sizeof(val)];
        if (body && n) plg_json_escape(text, json, sizeof(json)), text = json;
        if (body || *p == '\t' ? hng_raw_put(out, sz, &at, text) : hng_url_put(out, sz, &at, text, n != 0)) return "the request is too long";
        body |= *p == '\t';
#else
        size_t len = strlen(text);
        if (at + len >= sz) return "the command is too long";
        memcpy(out + at, text, len + 1);
        at += len;
#endif
        p += n ? n : 1;
    }
    return NULL;
}

#ifdef HNG_HTTP
/* The header lines of a device, "Name: value\n" each: NULL, or why they cannot be sent. An empty setting sends no header. */
PLG_FN const char *hng_request_headers(hng_dev_t *d, char *out, size_t sz) {
    size_t at = 0;
    out[0] = '\0';
    for (int i = 0; i < P->n_headers; i++) {
        char line[HNG_HEADERS_MAX];
        size_t n = 0;
        int empty = 0;
        for (const char *p = P->headers[i]; *p;) {
            char name[32], op;
            long step;
            size_t len = hng_placeholder(p, name, sizeof(name), &op, &step);
            int c = len ? hng_cfg_index(name) : -1;
            const char *text = c >= 0 ? d->k.cfg[c] : p;
            size_t take = c >= 0 ? strlen(text) : 1;
            empty |= c >= 0 && !take;
            for (size_t k = 0; c >= 0 && k < take; k++)
                if ((unsigned char)text[k] < 0x20 || text[k] == 0x7F) return "a setting holds a control character";
            if (n + take >= sizeof(line)) return "a header is too long";
            memcpy(line + n, text, take);
            n += take;
            p += c >= 0 ? len : 1;
        }
        if (empty) continue;
        if (at + n + 2 > sz) return "the headers are too long";
        memcpy(out + at, line, n);
        at += n;
        out[at++] = '\n';
        out[at] = '\0';
    }
    int user = P->basic_user ? hng_cfg_index(P->basic_user) : -1, pass = P->basic_pass ? hng_cfg_index(P->basic_pass) : -1;
    if (pass >= 0 && d->k.cfg[pass][0]) {
        char pair[2 * HNG_CFG_LEN], enc[3 * HNG_CFG_LEN];
        snprintf(pair, sizeof(pair), "%s:%s", user >= 0 ? d->k.cfg[user] : "", d->k.cfg[pass]);
        plg_base64((const unsigned char *)pair, strlen(pair), enc, sizeof(enc));
        int w = snprintf(out + at, sz - at, "Authorization: Basic %s\n", enc);
        if (w < 0 || (size_t)w >= sz - at) return "the headers are too long";
    }
    return NULL;
}
#endif

/* Longer than two poll rounds, so that one lost reply does not end the session */
PLG_FN uint64_t hng_silence_ms(void) {
    uint64_t rounds = 2 * (uint64_t)(P->poll_ms ? P->poll_ms : POLL_MS) + SILENCE_SLACK_MS;
    return rounds > SILENCE_MS ? rounds : SILENCE_MS;
}

PLG_FN hng_out_t *hng_out_add(hng_dev_t *d, int kind, const char *wire) {
    if (d->n_out >= HNG_OUT || strlen(wire) >= HNG_WIRE_LEN) return NULL;
    hng_out_t *o = &d->out[d->n_out++];
    memset(o, 0, sizeof(*o));
    o->kind = kind;
    o->poll = -1;
    o->until = UINT64_MAX;
    snprintf(o->wire, sizeof(o->wire), "%s", wire);
    return o;
}

PLG_FN void hng_out_remove(hng_dev_t *d, int i) {
    memmove(&d->out[i], &d->out[i + 1], (size_t)(d->n_out - i - 1) * sizeof(d->out[0]));
    d->n_out--;
}

#ifdef HNG_BINARY
/* "AA 01 0F" or "AA010F" as bytes: how many, -1 when it is not that */
PLG_FN int hng_hex(const char *s, unsigned char *out, size_t sz) {
    size_t n = 0;
    for (; *s; s += 2, n++) {
        while (*s == ' ') s++;
        if (!*s) break;
        int hi = plg_hex_nibble(s[0]), lo = s[1] ? plg_hex_nibble(s[1]) : -1;
        if (hi < 0 || lo < 0 || n >= sz) return -1;
        out[n] = (unsigned char)(hi << 4 | lo);
    }
    return n ? (int)n : -1;
}

/* The bytes of a hex wire into the send buffer: NULL, or why not */
PLG_FN const char *hng_put_frame(hng_dev_t *d, const char *wire) {
    unsigned char frame[HNG_WIRE_LEN];
    int n = hng_hex(wire, frame, sizeof(frame));
    if (n < 0) return "the wire is not hex bytes";
    if (P->ops.before_frame && ((n = P->ops.before_frame(d, frame, n, sizeof(frame))) <= 0 || n > (int)sizeof(frame))) return "command refused";
    return hng_conn_add(&d->c, frame, (size_t)n, "", 0) ? "connection lost" : NULL;
}
#endif

const char *hng_asked(const hng_dev_t *d) { return d->inflight ? d->asked : ""; }

int hng_send(hng_dev_t *d, const char *wire) {
    return d->c.up && d->n_out < HNG_OUT - 1 && hng_out_add(d, HNG_W_HOOK, wire) ? 0 : -1;
}

/* A command failed: its requests that still wait are not sent */
PLG_FN void hng_fail_command(hng_dev_t *d, const char *id, const char *why) {
    for (int i = 0; i < d->n_out;)
        if (d->out[i].kind == HNG_W_CMD && strcmp(d->out[i].id, id) == 0) hng_out_remove(d, i);
        else i++;
    hng_reply(-1, id, 0, why);
}

PLG_FN int hng_check_waits(const hng_dev_t *d) {
    for (int i = 0; i < d->q.n; i++)
        if (d->q.j[i].cmd[0] == '@') return 1;
    return 0;
}

/* Writes the next wire when its turn has come */
PLG_FN void hng_pump(hng_dev_t *d, uint64_t now) {
    if (!d->n_out || !d->c.up || d->inflight || !hng_ready(d, now, hng_next_is_poll(d))) return;
    hng_out_t o = d->out[0];
    hng_out_remove(d, 0);
    if (o.kind == HNG_W_POLL && hng_check_waits(d)) hng_log("Check: asked '%s' (slot %s)", o.wire, d->k.id);
    char tpl[HNG_WIRE_LEN * 2], wire[HNG_TX_MAX - 8];
    snprintf(tpl, sizeof(tpl), "%s%s", d->path ? d->path : "", o.wire);
    if (d->trace) {
        char shown[HNG_TRACE_LEN * 2];
        if (!hng_expand(d, tpl, o.value, 0, 1, shown, sizeof(shown))) hng_trace_add(&s_trace, now, '>', shown);
    }
    size_t lead = 0;
#ifdef HNG_HTTP
    wire[lead++] = o.kind == HNG_W_POLL ? HNG_READ : HNG_COMMAND; /* only a read may be asked twice */
#endif
    const char *why = hng_expand(d, tpl, o.value, 1, 0, wire + lead, sizeof(wire) - lead);
#ifdef HNG_BINARY
    if (!why) why = hng_put_frame(d, wire);
#elif defined(HNG_WS)
    if (!why && hng_conn_put(&d->c, wire, "\n") != 0) why = "connection lost"; /* the worker sends the line as one message */
#else
    if (!why && hng_conn_put(&d->c, wire, P->url ? "\n" : P->term ? P->term : "\r") != 0) why = "connection lost";
#endif
    if (why) {
        if (o.kind == HNG_W_CMD) hng_fail_command(d, o.id, why);
        return;
    }
    d->last_io = now;
    hng_conn_flush(&d->c);
    if (P->request || o.kind == HNG_W_POLL) { /* a poll is answered in either mode */
        d->inflight = o.kind;
        snprintf(d->asked, sizeof(d->asked), "%s", o.wire);
        d->cur_poll = o.poll;
        d->more = o.more;
        d->inflight_until = now + hng_reply_ms();
        if (o.kind == HNG_W_CMD) snprintf(d->inflight_id, sizeof(d->inflight_id), "%s", o.id);
    } else if (o.kind == HNG_W_CMD && !o.more) {
        hng_reply(-1, o.id, 1, NULL);
    }
}

/* The answer to the request on the wire, which was a command */
PLG_FN void hng_answered(hng_dev_t *d, int good) {
    if (!good) {
        hng_fail_command(d, d->inflight_id, "refused by the device");
        return;
    }
    if (!d->more) hng_reply(-1, d->inflight_id, 1, NULL);
    if (d->k.listed) d->poll_idx = 0;
}

/* Answers every command that is on the wire or waits to get there */
PLG_FN void hng_drop_wires(hng_dev_t *d, const char *why) {
    for (int i = 0; i < d->n_out; i++)
        if (d->out[i].kind == HNG_W_CMD && !d->out[i].more) hng_reply(-1, d->out[i].id, 0, why);
    if (d->inflight == HNG_W_CMD && d->more) d->inflight = 0; /* answered with its last request */
    d->n_out = 0;
    if (d->inflight == HNG_W_CMD) hng_reply(-1, d->inflight_id, 0, why);
    d->inflight = 0;
}

PLG_FN char *hng_trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
    return s;
}

/* The rules: the first that matches wins. 1 when the state changed */
PLG_FN int hng_apply(hng_dev_t *d, const char *line) {
    int was = d->avail, changed = 0;
    for (int i = 0; i < P->n_rules; i++) {
        const hng_rule_t *r = &P->rules[i];
        size_t pl = strlen(r->prefix);
        if (strncmp(line, r->prefix, pl) != 0 || !line[pl]) continue;
        char rest[HNG_VALUE_LEN + 8];
        if (strlen(line + pl) >= sizeof(rest)) continue;
        snprintf(rest, sizeof(rest), "%s", line + pl);
        char *v = hng_trim(rest);
        if (r->type == HNG_WORD) v[strcspn(v, " \t")] = 0;
        if (!*v || strlen(v) >= HNG_VALUE_LEN) continue;
        if (r->type == HNG_ENUM) {
            int hit = -1;
            for (int k = 0; k < r->nvals; k++)
                if (strcmp(v, r->wire[k]) == 0) hit = k;
            if (hit < 0) continue;
            v = (char *)r->canon[hit];
            if (strcmp(d->tv[r->field], v) != 0) {
                snprintf(d->tv[r->field], HNG_VALUE_LEN, "%s", v);
                changed = 1;
                hng_mark(d, r->field);
            }
            hng_told(d, r->field);
        } else if (r->type == HNG_NUM) {
            long n = 0;
            int ok = 1;
            for (const char *c = v; *c; c++) {
                if (*c < '0' || *c > '9' || n > 100000000) ok = 0;
                else n = n * 10 + (*c - '0');
            }
            if (!ok) continue;
            n = hng_bounded(r->field, n);
            hng_told(d, r->field);
            if (d->nv[r->field] != n) {
                d->nv[r->field] = n;
                changed = 1;
                hng_mark(d, r->field);
            }
        } else if (strcmp(d->tv[r->field], v) != 0) {
            snprintf(d->tv[r->field], HNG_VALUE_LEN, "%s", v);
            changed = 1;
            hng_learn(d, r->field);
            hng_mark(d, r->field);
        }
        if (r->type != HNG_ENUM && r->type != HNG_NUM) hng_told(d, r->field);
        d->avail = d->matched = 1;
        if (P->request && d->inflight == HNG_W_POLL && d->cur_poll >= 0 && d->cur_poll < HNG_MAX_POLL) d->fed[d->cur_poll] |= (uint32_t)1 << r->field;
        break;
    }
    if (!was && d->avail) {
        changed = 1;
        if (d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
    }
    return changed;
}

/* One more time query i was not answered. After HNG_MISS_MAX of them it is left out for a while and what it told no longer holds. */
PLG_FN void hng_missed(hng_dev_t *d, int i) {
    if (i < 0 || i >= HNG_MAX_POLL) return;
    if (d->miss[i] < HNG_MISS_MAX) d->miss[i]++;
    if (d->miss[i] < HNG_MISS_MAX) return;
    d->again[i] = plg_mono_ms() + HNG_MISS_RETRY_MS;
    uint32_t gone = d->fed[i];
    for (int k = 0; P->url && k < P->n_rules; k++)
        if (P->rules[k].from == i) gone |= (uint32_t)1 << P->rules[k].field;
    for (int f = 0; f < HNG_MAX_FIELDS; f++) {
        if (!(gone >> f & 1) || (!d->tv[f][0] && d->nv[f] < 0)) continue;
        d->tv[f][0] = '\0';
        d->nv[f] = -1;
        hng_mark(d, f);
    }
}

PLG_FN int hng_is_error(const char *line) {
    for (int i = 0; i < P->n_errors; i++)
        if (strcasestr(line, P->errors[i])) return 1;
    return 0;
}

#ifdef HNG_HTTP
/* The state from a JSON answer: every rule of this poll, a field without a value is cleared */
PLG_FN int hng_apply_json(hng_dev_t *d, const char *body, int poll) {
    int changed = !d->avail;
    if (changed && d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
    d->avail = 1;
    for (int i = 0; i < P->n_rules; i++) {
        const hng_rule_t *r = &P->rules[i];
        if (r->from != poll) continue;
        char v[HNG_VALUE_LEN * 2], text[HNG_VALUE_LEN] = "";
        long n = -1;
        int got = hng_json(body, r->prefix, v, sizeof(v));
        if (r->type == HNG_ENUM) {
            const char *any = NULL, *hit = NULL;
            for (int k = 0; got && k < r->nvals; k++)
                if (strcmp(v, r->wire[k]) == 0) hit = r->canon[k];
                else if (strcmp(r->wire[k], "*") == 0) any = r->canon[k];
            if (got && (hit || any)) snprintf(text, sizeof(text), "%s", hit ? hit : any);
        } else if (r->type == HNG_NUM) {
            char *end;
            long x = got ? strtol(v, &end, 10) : -1;
            if (got && end != v && x >= 0) n = hng_bounded(r->field, x / (r->div > 0 ? r->div : 1));
        } else {
            for (int k = 0; got && k < r->nvals; k++)
                if (strcasecmp(v, r->wire[k]) == 0) got = 0;
            if (got) hub_media_text(v, text, sizeof(text));
        }
        if (r->type == HNG_NUM ? d->nv[r->field] != n : strcmp(d->tv[r->field], text) != 0) {
            d->nv[r->field] = n;
            snprintf(d->tv[r->field], HNG_VALUE_LEN, "%s", text);
            changed = 1;
            hng_mark(d, r->field);
        }
        if (n >= 0 || text[0]) hng_told(d, r->field);
    }
    return changed;
}

/* text with every secret setting of the device replaced: a service may repeat the key it was asked with */
PLG_FN void hng_mask_secrets(const hng_dev_t *d, const char *text, char *out, size_t sz) {
    size_t o = 0;
    while (*text && o + 4 < sz) {
        size_t hit = 0;
        for (int i = 0; !hit && i < P->n_cfg; i++) {
            size_t n = strlen(d->k.cfg[i]);
            if (P->cfg_secret >> i & 1 && n && strncmp(text, d->k.cfg[i], n) == 0) hit = n;
        }
        if (hit) memcpy(out + o, "***", 3), o += 3, text += hit;
        else out[o++] = *text++;
    }
    out[o] = '\0';
}

/* A refusal (an error text, or a 4xx other than "too many requests") counts against its endpoint; a server error may pass */
PLG_FN void hng_poll_status(hng_dev_t *d, int status, int good) {
    if (d->cur_poll < 0 || d->cur_poll >= HNG_MAX_POLL) return;
    if (good || status == HNG_CONFLICT) {
        d->answered = 1;
        d->miss[d->cur_poll] = 0;
        return;
    }
    d->failed = 1;
    if (status == HNG_TOO_MANY) d->slow_down = 1;
    else if (status < 500) d->refused |= (uint64_t)1 << d->cur_poll;
}

/* The end of a poll round. An endpoint is only dropped when another one answered in the same round, so a service that is
 * down or a wrong key drops nothing; the device is left alone longer only when it asks for it or nothing answered. */
PLG_FN void hng_round_done(hng_dev_t *d) {
    for (int i = 0; d->answered && i < HNG_MAX_POLL; i++)
        if (d->refused >> i & 1) hng_missed(d, i);
    d->bad_rounds = d->slow_down || (d->failed && !d->answered) ? d->bad_rounds + 1 : 0;
    d->answered = d->failed = d->slow_down = 0;
    d->refused = 0;
}

/* "<status> <body>" of the worker */
PLG_FN void hng_on_answer(hng_dev_t *d, const char *raw) {
    if (!d->inflight) return;
    int status = atoi(raw);
    const char *body = strchr(raw, ' ');
    body = body ? body + 1 : "";
    if (d->trace) {
        char shown[HNG_TRACE_LEN * 2];
        hng_mask_secrets(d, raw, shown, sizeof(shown));
        hng_trace_add(&s_trace, plg_mono_ms(), '<', shown);
    }
    if (!status) {
        d->lost = 1; /* the tick closes the worker: this is its own read */
        return;
    }
    d->last_io = plg_mono_ms();
    d->c.fails = d->timeouts = 0;
    int good = status >= 200 && status < 300 && !hng_is_error(body);
    if (d->inflight == HNG_W_CMD) {
        hng_answered(d, good);
    } else if (d->inflight == HNG_W_POLL) {
        hng_poll_status(d, status, good);
        if (status == HNG_CONFLICT) good = 1, body = "{}"; /* the fields of this request are cleared */
        if (good && !(P->ops.on_line && P->ops.on_line(d, body)) && hng_apply_json(d, body, d->cur_poll) && P->ops.on_state) P->ops.on_state(d);
    }
    d->inflight = 0;
}
#endif

/* The device said something: when it came, and whether it healed a connection */
PLG_FN uint64_t hng_heard(hng_dev_t *d) {
    uint64_t sent_at = d->last_io;
    d->last_io = plg_mono_ms();
    d->timeouts = 0;
    if (d->last_io - d->up_since >= HEALTHY_MS) d->c.fails = 0;
    return sent_at;
}

PLG_FN void hng_available(hng_dev_t *d) {
    if (d->avail) return;
    d->avail = 1;
    if (d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
}

/* It answers the request on the wire: good, or the device said no */
PLG_FN void hng_replied(hng_dev_t *d, int good, uint64_t sent_at) {
    if (!d->inflight) return;
    if (d->inflight == HNG_W_POLL && hng_check_waits(d)) hng_log("Check: reply after %llu ms (slot %s)", (unsigned long long)(plg_mono_ms() - sent_at), d->k.id);
    if (d->inflight == HNG_W_CMD) {
        hng_answered(d, good);
    } else if (d->inflight == HNG_W_POLL && d->cur_poll >= 0) {
        if (good) d->miss[d->cur_poll] = 0;
        else hng_missed(d, d->cur_poll);
    }
    d->inflight = 0;
}

#ifdef HNG_BINARY
PLG_FN void hng_on_frame(void *ctx, const unsigned char *frame, size_t n) {
    hng_dev_t *d = ctx;
    if (d->trace) {
        char shown[HNG_TRACE_LEN * 2];
        for (size_t i = 0; i < n && 3 * i + 4 < sizeof(shown); i++) snprintf(shown + 3 * i, 4, "%02X ", frame[i]);
        hng_trace_add(&s_trace, plg_mono_ms(), '<', shown);
    }
    uint64_t sent_at = hng_heard(d);
    int v = P->ops.on_frame ? P->ops.on_frame(d, frame, n) : 1;
    hng_available(d);
    if (v == 1 || v == HNG_ERROR) hng_replied(d, v == 1, sent_at);
    else d->last_io = sent_at; /* news: the request still waits, and the quiet gap does not start over */
}
#endif

PLG_FN void hng_on_line(void *ctx, const char *raw) {
    hng_dev_t *d = ctx;
#ifdef HNG_HTTP
    hng_on_answer(d, raw);
    return;
#endif
    if (d->trace) hng_trace_add(&s_trace, plg_mono_ms(), '<', raw);
    uint64_t sent_at = hng_heard(d);
    int handled = 0;
    d->matched = 0;
    char line[HNG_LINE_MAX + 4];
    size_t n = 0;
    for (const char *p = raw; *p && n < sizeof(line) - 1; p++)
        if (!P->strip || !strchr(P->strip, *p)) line[n++] = *p;
    line[n] = '\0';
    char *s = hng_trim(line);
    if (*s) {
        handled = P->ops.on_line ? P->ops.on_line(d, s) : 0;
        if (handled) hng_available(d);
        if (handled == HNG_NEWS) {
            d->last_io = sent_at;
            return;
        }
        if (!handled && hng_apply(d, s) && P->ops.on_state) P->ops.on_state(d);
    } else {
        /* a prompt: right after an answer it belongs to that answer, else it is the whole reply of a command */
        if (d->prompt_owed) {
            d->prompt_owed = 0;
            return;
        }
    }
    if (!d->inflight) return;
    /* an answer to a query that a rule reads is a value, whatever words are in it */
    int refused = hng_is_error(s) && !(d->inflight == HNG_W_POLL && d->matched);
    hng_replied(d, handled != HNG_ERROR && !refused, sent_at);
    if (*s && P->strip && P->strip[0]) d->prompt_owed = 1;
}

PLG_FN int hng_busy(void *s) {
    hng_dev_t *d = s;
    return d->q.n > 0 || d->n_out > 0 || d->c.fd >= 0;
}

/* 1: the command was PowerOn or PowerToggle and the magic packet is out */
PLG_FN int hng_woke(hng_dev_t *d, const char *cmd) {
    if (strcmp(cmd, "PowerOn") != 0 && strcmp(cmd, "PowerToggle") != 0) return 0;
    const char *mac = P->wake_mac ? hng_cfg(d, P->wake_mac) : "";
    char name[80], kept[32] = "";
    if (!mac[0] && P->learn_mac) {
        hng_mac_name(d, name, sizeof(name));
        if (hng_token_load(plg_data_dir(P->id), name, kept, sizeof(kept)) > 0) mac = kept;
    }
    if (!mac[0] || hng_wake(mac, NULL, 0) != 0) return 0;
    d->c.fails = 0; /* look for it again soon */
    return 1;
}

PLG_FN void hng_fail_jobs(hng_dev_t *d, const char *why) {
    if (P->ops.on_failure) P->ops.on_failure(d, why);
    for (int i = 0; i < d->q.n; i++) {
        if (d->q.j[i].cmd[0] == '@') hng_pair_status(P->id, 0, why);
        else if (hng_woke(d, d->q.j[i].cmd)) hng_reply(-1, d->q.j[i].id, 1, NULL);
        else hng_reply(-1, d->q.j[i].id, 0, why);
    }
    d->q.n = 0;
    hng_drop_wires(d, why);
}

/* The unit cannot be reached (now): a command is answered at once; a Check that is alone in the queue waits for its window and for the
 * next try, because a unit with a single session may be busy with another and answers a moment later */
PLG_FN void hng_unreachable(hng_dev_t *d) {
    hng_log("could not connect, %llu ms after the attempt (slot %s, %d failed in a row)", (unsigned long long)(plg_mono_ms() - d->c.last_try), d->k.id, d->c.fails + 1);
    if (d->parked) {
        d->parked = d->avail = 0;
        if (d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
    }
    if (P->away_is_off && d->k.listed && !d->c.fails) hng_report_mark(&s_rep, plg_mono_ms());
    int only_check = d->q.n > 0;
    for (int i = 0; i < d->q.n; i++) only_check &= d->q.j[i].cmd[0] == '@';
    if (!only_check) {
        hng_fail_jobs(d, "device unreachable");
        return;
    }
    hng_conn_close(&d->c);
    hng_drop_wires(d, "device unreachable");
}

PLG_FN void hng_close(hng_dev_t *d) {
    int was = d->avail;
    hng_conn_close(&d->c);
    hng_drop_wires(d, "connection lost");
    d->avail = d->parked = 0;
    d->poll_idx = -1;
    if (was && d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
}

PLG_FN void hng_free(void *s) {
    hng_dev_t *d = s;
    hng_fail_jobs(d, "device slot reused");
    hng_conn_close(&d->c);
    memset(d, 0, sizeof(*d));
    hng_conn_init(&d->c);
}

/* A pairing Check is in the queue, at its front or behind commands */
PLG_FN void hng_connected(hng_dev_t *d, uint64_t now) {
    if (!d->parked) hng_log("connected in %llu ms (slot %s)", (unsigned long long)(now - d->c.last_try), d->k.id);
    memset(d->miss, 0, sizeof(d->miss));
    d->prompt_owed = d->timeouts = d->lost = d->answered = d->failed = d->slow_down = 0;
    d->refused = 0;
    d->told = 0;
    d->up_since = d->last_io = now;
    int mac = P->learn_mac ? hng_field(P->learn_mac) : -1;
    if (mac >= 0 && !d->tv[mac][0]) { /* what an earlier run learned: the unit may not be asked before it is needed */
        char name[80], kept[32] = "";
        hng_mac_name(d, name, sizeof(name));
        if (hng_token_load(plg_data_dir(P->id), name, kept, sizeof(kept)) > 0) snprintf(d->tv[mac], HNG_VALUE_LEN, "%s", kept);
    }
    d->parked = 0;
    d->first_round = 1;
    d->poll_idx = d->k.listed || hng_check_waits(d) ? 0 : -1;
    d->next_poll = now;
#ifdef HNG_WS
    int proven = 1; /* the upgrade was the unit's answer */
#else
    int proven = P->url != NULL;
#endif
    if (proven && !P->n_poll) { /* nothing to read: available until a request goes unanswered */
        d->avail = 1;
        if (d->k.listed) hng_report_mark(&s_rep, plg_mono_ms());
    }
    d->c.ln.eol = P->eol;
    if (P->ops.on_connect) P->ops.on_connect(d);
}

PLG_FN void hng_connect(hng_dev_t *d, uint64_t now) {
#ifdef HNG_HTTP
    hng_url_t u;
    d->c.last_try = now;
    char headers[HNG_HEADERS_MAX];
    const char *why = hng_url_parse(P->url, d->k.host, d->k.port, &u) ? "the address of the device is not valid" : hng_request_headers(d, headers, sizeof(headers));
    int pid = 0, fd = why ? -1 : hng_http_start(&u, P->id, P->tls_any, headers, CONNECT_MS, (int)hng_reply_ms(), &pid);
    if (fd < 0) {
        d->c.fails++;
        hng_fail_jobs(d, why ? why : "the request process could not be started");
        return;
    }
    d->c.fd = fd;
    d->c.pid = pid;
    d->c.up = 1;
    d->c.last_rx = now;
    d->path = u.path;
    hng_connected(d, now);
#elif defined(HNG_WS)
    char unit[48], path[HNG_WIRE_LEN], pin[256];
    hng_log("connect %s (slot %s, %s), attempt %d", hng_addr(d->k.host, d->k.port, unit, sizeof(unit)), d->k.id, d->k.listed ? "listed" : "not listed", d->c.fails + 1);
    d->c.last_try = now;
    const char *why = !plg_host_name_ok(d->k.host) ? "the address of the device is not valid" : hng_expand(d, P->ws ? P->ws : "/", -1, 0, 0, path, sizeof(path));
    hng_pin_path(P->id, d->k.host, pin, sizeof(pin));
    if (!why) hng_ws_origin(path, sizeof(path), P->ws_origin, d->k.host);
    int pid = 0, fd = why ? -1 : hng_ws_start(d->k.host, d->k.port, path, P->wss, pin, &pid);
    if (fd < 0) {
        d->c.fails++;
        hng_fail_jobs(d, why ? why : "the connection process could not be started");
        return;
    }
    d->c.fd = fd;
    d->c.pid = pid;
    d->c.deadline = now + HNG_WS_OPEN_MS + 500;
#else
    char unit[48];
    if (!d->parked) hng_log("connect %s (slot %s, %s), attempt %d", hng_addr(d->k.host, d->k.port, unit, sizeof(unit)), d->k.id, d->k.listed ? "listed" : "not listed", d->c.fails + 1);
    int r = hng_conn_start(&d->c, d->k.host, d->k.port, now, CONNECT_MS);
    if (r == 1) hng_connected(d, now);
    else if (r < 0) hng_unreachable(d);
#endif
}

int hng_default_decide(hng_dev_t *d, hng_job_t *j, char *wire, size_t sz) {
    (void)d;
    const hng_cmd_t *c = hng_find_cmd(j->cmd);
    if (!c) {
        snprintf(wire, sz, "unknown command");
        return HNG_REFUSE;
    }
    snprintf(wire, sz, "%s", c->wire);
    return HNG_SEND;
}

typedef struct {
    hng_dev_t *d;
    uint64_t now;
    char wire[HNG_WIRE_LEN];
} hng_run_t;

PLG_FN int hng_decide(void *ctx, hng_job_t *j) {
    hng_run_t *r = ctx;
    r->wire[0] = '\0';
    if (j->cmd[0] == '@') return r->d->avail ? HNG_SEND : HNG_WAIT;
    if (r->d->inflight || (r->d->n_out && r->d->out[r->d->n_out - 1].kind != HNG_W_POLL) || !hng_ready(r->d, r->now, 0)) return HNG_WAIT;
    int v = P->ops.decide ? P->ops.decide(r->d, j, r->wire, sizeof(r->wire)) : hng_default_decide(r->d, j, r->wire, sizeof(r->wire));
    if (v != HNG_SEND) return v;
    char filled[HNG_TX_MAX];
    const char *why = hng_expand(r->d, r->wire, j->value, 0, 0, filled, sizeof(filled));
    if (!why || strcmp(why, "the device state is not known") != 0) return v;
    if (!j->asked) { /* read the state first, then the command is decided again */
        j->asked = 1;
        r->d->poll_idx = 0;
        return HNG_WAIT;
    }
    return r->d->poll_idx >= 0 ? HNG_WAIT : HNG_SEND;
}

PLG_FN void hng_done(void *ctx, hng_job_t *j, int verdict) {
    hng_run_t *r = ctx;
    hng_dev_t *d = r->d;
    if (j->cmd[0] == '@') {
        hng_pair_status(P->id, 1, "Device found");
        if (!d->k.listed) d->poll_idx = -1; /* nobody listed it: the one answer was all that was wanted */
        return;
    }
    if (verdict == HNG_REFUSE) {
        hng_reply(-1, j->id, 0, r->wire);
        return;
    }
    if (P->ops.before_send && !P->ops.before_send(d, r->wire, sizeof(r->wire))) {
        hng_reply(-1, j->id, 0, "command refused");
        return;
    }
    char *part = r->wire;
    for (;;) {
        char *next = strchr(part, '\n');
        if (next) *next++ = '\0';
        hng_out_t *o = d->c.up ? hng_out_add(d, HNG_W_CMD, part) : NULL;
        if (!o) {
            hng_fail_command(d, j->id, d->c.up ? "the command cannot be sent" : "connection lost");
            return;
        }
        snprintf(o->id, sizeof(o->id), "%s", j->id);
        o->value = j->value;
        o->until = j->until;
        o->more = next != NULL;
        if (!next) break;
        part = next;
    }
    d->k.last_cmd = r->now;
    hng_pump(d, r->now);
}

PLG_FN void hng_expired(void *ctx, hng_job_t *j) {
    hng_dev_t *d = ctx;
    if (j->cmd[0] == '@') hng_log("Check window over: slot %s, connection %s, the device has %sanswered on this connection, %d unanswered", d->k.id, d->c.up ? "up" : "down", d->avail ? "" : "not ", d->timeouts);
    if (P->ops.on_expire) P->ops.on_expire(d, j);
    if (j->cmd[0] == '@') {
        char why[120];
        if (d->c.up) snprintf(why, sizeof(why), "No answer from the device: connected, %d of its queries unanswered", d->timeouts);
        else snprintf(why, sizeof(why), "No answer from the device: not connected (%d connection attempt(s) failed)", d->c.fails);
        hng_pair_status(P->id, 0, why);
    } else {
        hng_reply(-1, j->id, 0, d->c.up ? "no answer from the device" : "device unreachable");
    }
}

PLG_FN void hng_poll_round(hng_dev_t *d, uint64_t now) {
    while (d->poll_idx >= 0 && !d->inflight && !d->n_out && d->c.up && hng_ready(d, now, hng_next_is_poll(d))) {
        char wire[HNG_WIRE_LEN];
        int idx = d->poll_idx, r;
        if (P->ops.build_poll) {
            r = P->ops.build_poll(d, idx, wire, sizeof(wire));
        } else if (idx >= P->n_poll) {
            r = 0;
        } else {
            r = idx < HNG_MAX_POLL && d->miss[idx] >= HNG_MISS_MAX && now < d->again[idx] ? -1 : 1;
            if (d->told && P->once_poll && strcmp(P->poll[idx], P->once_poll) == 0) r = -1;
            snprintf(wire, sizeof(wire), "%s", P->poll[idx]);
        }
        if (r == 0) {
            d->poll_idx = -1;
            d->first_round = 0;
            uint64_t every = (uint64_t)(P->poll_ms ? P->poll_ms : POLL_MS);
#ifdef HNG_HTTP
            hng_round_done(d);
#endif
            /* left alone longer each time, at most the poll interval or a minute */
            d->next_poll = now + (d->bad_rounds ? hng_backoff_ms(d->bad_rounds, every, every > CONNECT_BACKOFF_MAX_MS ? every : CONNECT_BACKOFF_MAX_MS) : every);
            return;
        }
        d->poll_idx = idx + 1;
        hng_out_t *o = r > 0 ? hng_out_add(d, HNG_W_POLL, wire) : NULL;
        if (!o) continue;
        o->poll = idx;
        hng_pump(d, now);
    }
}

/* The slot that talks to the unit at d's address: the first listed one, so that two devices of one unit share one connection */
PLG_FN hng_dev_t *hng_owner(hng_dev_t *d) {
    for (int i = 0; i < HNG_MAX_DEVS; i++)
        if (s_dev[i].k.used && s_dev[i].k.listed && s_dev[i].k.port == d->k.port && strcmp(s_dev[i].k.host, d->k.host) == 0 && !memcmp(s_dev[i].k.cfg, d->k.cfg, sizeof(d->k.cfg))) return &s_dev[i];
    return d;
}

/* The slot that holds a connection to the unit of d, when it is not d: one unit has one session, so d does not open another */
PLG_FN hng_dev_t *hng_keeper(const hng_dev_t *d) {
    for (int i = 0; i < HNG_MAX_DEVS; i++)
        if (&s_dev[i] != d && s_dev[i].k.used && s_dev[i].c.fd >= 0 && s_dev[i].k.port == d->k.port && strcmp(s_dev[i].k.host, d->k.host) == 0 &&
            !memcmp(s_dev[i].k.cfg, d->k.cfg, sizeof(d->k.cfg)))
            return &s_dev[i];
    return NULL;
}

/* What waits at d goes to the slot that holds the unit's connection, with its own deadline */
PLG_FN void hng_hand_over(hng_dev_t *d, hng_dev_t *to, uint64_t now) {
    hng_log("slot %s hands %d waiting job(s) to slot %s, which holds the unit's connection", d->k.id, d->q.n, to->k.id);
    for (int i = 0; i < d->q.n; i++) {
        hng_job_t *j = &d->q.j[i];
        if (hng_q_push(&to->q, j->id, j->cmd, j->value, j->until) != 0) hng_reply(-1, j->id, 0, "too many commands waiting");
        else to->q.j[to->q.n - 1].held = j->held;
    }
    d->q.n = 0;
    d->c.last_try = now;
    if (to->c.up && to->poll_idx < 0) to->poll_idx = 0;
}

/* d has no use for its connection any more. Another listed slot of the same unit takes it over as it is, with what the session told:
 * closing and connecting again at once is a second session to a unit that may not have let go of the first. HTTP has no session. */
PLG_FN void hng_release(hng_dev_t *d) {
    hng_dev_t *to = hng_owner(d);
    if (P->url || to == d || to->c.fd >= 0) {
        hng_close(d);
        return;
    }
    hng_log("slot %s passes the unit's connection to slot %s", d->k.id, to->k.id);
    to->c = d->c;
    to->avail = d->avail;
    to->timeouts = d->timeouts;
    to->prompt_owed = d->prompt_owed;
    to->first_round = d->first_round;
    to->poll_idx = d->poll_idx;
    to->next_poll = d->next_poll;
    to->up_since = d->up_since;
    to->last_io = d->last_io;
    memcpy(to->miss, d->miss, sizeof(to->miss));
    memcpy(to->again, d->again, sizeof(to->again));
    memcpy(to->fed, d->fed, sizeof(to->fed));
    memcpy(to->tv, d->tv, sizeof(to->tv));
    memcpy(to->nv, d->nv, sizeof(to->nv));
    hng_conn_init(&d->c);
    d->avail = 0;
    d->poll_idx = -1;
    hng_report_mark(&s_rep, plg_mono_ms());
}

PLG_FN void hng_tick_dev(hng_dev_t *d, uint64_t now) {
    if (!d->k.used) return;
    if (hng_owner(d) != d) {
        int idle = !d->q.n && !d->n_out && !d->inflight;
        if (d->c.fd >= 0 && idle) hng_release(d);
        if (idle) return;
    }
    hng_conn_t *c = &d->c;
    if (c->fd >= 0 && !c->up && now >= c->deadline) {
        hng_conn_close(c);
        c->fails++;
        hng_unreachable(d);
    }
    if (c->fd < 0 && (d->parked || now - c->last_try >= CONNECT_GAP_MS) &&
        (d->q.n || (d->k.listed && (d->parked ? now >= d->next_poll : now - c->last_try >= hng_backoff_ms(c->fails, CONNECT_RETRY_MS, CONNECT_BACKOFF_MAX_MS))))) {
        hng_dev_t *holder = P->url ? NULL : hng_keeper(d);
        if (holder && d->q.n) hng_hand_over(d, holder, now);
        else if (!holder) hng_connect(d, now);
    }
    if (c->up && hng_conn_flush(c) < 0) {
        c->fails++;
        hng_close(d);
        hng_fail_jobs(d, "connection lost");
    }
    if (c->up && (d->lost || (P->url && d->inflight && now >= d->inflight_until))) {
        d->lost = 0;
        c->fails++;
        hng_fail_jobs(d, "device unreachable");
        hng_close(d);
    }
    if (c->up) {
        if (d->inflight && now >= d->inflight_until) {
            if (d->inflight == HNG_W_CMD) {
                if (!d->more) hng_reply(-1, d->inflight_id, 1, NULL);
                if (d->k.listed) d->poll_idx = 0;
            } else if (d->inflight == HNG_W_POLL && d->cur_poll >= 0) {
                if (hng_check_waits(d)) hng_log("Check: no reply after %llu ms (slot %s, query %d, %d unanswered)", (unsigned long long)(now - d->last_io), d->k.id, d->cur_poll, d->timeouts + 1);
                hng_missed(d, d->cur_poll);
                d->timeouts++;
            }
            d->last_io = now;
            d->inflight = 0;
        }
        /* not for HTTP: each of its requests has its own deadline */
        if (!P->url && d->k.listed && now - c->last_rx >= hng_silence_ms()) {
            c->fails++;
            printf("[-] %s: %s:%d silent, reconnecting\n", P->id, d->k.host, d->k.port);
            hng_close(d);
        } else if (!d->k.listed && !d->q.n && !d->n_out && !d->inflight && now - d->k.last_cmd >= IDLE_CLOSE_MS) {
            hng_release(d);
        }
    }
    for (int i = 0; i < d->n_out;) {
        if (d->out[i].kind != HNG_W_CMD || now < d->out[i].until) {
            i++;
            continue;
        }
        char id[32];
        snprintf(id, sizeof(id), "%s", d->out[i].id);
        hng_fail_command(d, id, "no answer from the device");
        i = 0;
    }
    if (d->c.up) {
        hng_pump(d, now);
        hng_run_t run = {.d = d, .now = now};
        hng_q_run(&d->q, hng_decide, hng_done, &run);
        if (d->k.listed && d->poll_idx < 0 && !d->inflight && !d->q.n && now >= d->next_poll) d->poll_idx = 0;
        if (!d->q.n || d->q.j[0].cmd[0] == '@' || d->q.j[0].asked) hng_poll_round(d, now);
        if (P->linger_ms && d->avail && !d->q.n && !d->n_out && !d->inflight && d->poll_idx < 0 && now - d->last_io >= (uint64_t)P->linger_ms) {
            hng_conn_close(c);
            d->parked = 1;
        }
    }
    hng_q_expire(&d->q, now, hng_expired, d);
}

PLG_FN uint64_t hng_due_dev(hng_dev_t *d) {
    uint64_t w = UINT64_MAX, now = plg_mono_ms();
    if (!d->k.used || (hng_owner(d) != d && !d->q.n && !d->n_out && !d->inflight)) return w;
    const hng_conn_t *c = &d->c;
    hng_next(&w, hng_q_due(&d->q));
    if (c->fd >= 0 && !c->up) hng_next(&w, c->deadline);
    if (c->fd < 0 && (d->k.listed || d->q.n)) {
        uint64_t t = d->parked ? (d->q.n ? now : d->next_poll) : c->last_try + (d->q.n ? CONNECT_GAP_MS : hng_backoff_ms(c->fails, CONNECT_RETRY_MS, CONNECT_BACKOFF_MAX_MS));
        hng_next(&w, t > now ? t : now + 50);
    }
    if (c->up) {
        if (P->linger_ms) hng_next(&w, d->last_io + (uint64_t)P->linger_ms > now ? d->last_io + (uint64_t)P->linger_ms : now + 50);
        if (d->inflight) hng_next(&w, d->inflight_until);
        if (!d->inflight && (d->n_out || d->q.n || d->poll_idx >= 0 || d->k.listed)) {
            uint64_t t = d->last_io ? d->last_io + hng_gap(d, hng_next_is_poll(d)) : 0;
            if (t <= now) t = now + (d->q.n || d->n_out ? 50 : 0);
            if (!d->q.n && !d->n_out && d->poll_idx < 0 && d->next_poll > t) t = d->next_poll;
            hng_next(&w, t);
        }
        if (d->k.listed && !P->url) hng_next(&w, c->last_rx + hng_silence_ms());
        else if (!d->k.listed && !d->q.n && !d->n_out && !d->inflight) hng_next(&w, d->k.last_cmd + IDLE_CLOSE_MS);
    }
    return w;
}

PLG_FN int hng_cloud(void) {
    return P->url && !strstr(P->url, "{host}");
}

/* 0, or -1 when a setting does not fit: a cut key or token would only fail later, and silently */
PLG_FN int hng_read_cfg(const char *from, char out[HNG_MAX_CFG][HNG_CFG_LEN]) {
    for (int i = 0; i < P->n_cfg && i < HNG_MAX_CFG; i++) {
        char v[HNG_CFG_LEN + 8]; /* room to see that there is more, also after a multi-byte character */
        plg_json_str(from, P->cfg[i], v, sizeof(v));
        if (!v[0] && P->cfg_default) snprintf(v, sizeof(v), "%s", P->cfg_default[i]);
        if (strlen(v) >= HNG_CFG_LEN) return -1;
        memcpy(out[i], v, strlen(v) + 1);
    }
    return 0;
}

PLG_FN void hng_inv_device(const char *dev, const char *cfg) {
    char v[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, P->id) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0 || s_nnew == HNG_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    plg_json_str(dev, "id", s_new[s_nnew].id, sizeof(s_new[0].id));
    plg_json_str(from, "host", s_new[s_nnew].host, sizeof(s_new[0].host));
    if (hng_cloud()) s_new[s_nnew].host[0] = '\0';
    memset(s_new[s_nnew].cfg, 0, sizeof(s_new[0].cfg));
    if (hng_read_cfg(from, s_new[s_nnew].cfg) != 0) {
        printf("[-] %s: a setting of device %s is longer than %d bytes\n", P->id, s_new[s_nnew].id, HNG_CFG_LEN - 1);
        return;
    }
    s_new[s_nnew].port = (int)plg_json_num(from, "port", P->port, 1, 65535);
    s_new[s_nnew].n_in = 0;
    s_new[s_nnew].trace = plg_json_int(from, "trace", 0) != 0;
    const char *cmd, *name;
    for (int i = 0; s_new[s_nnew].n_in < HNG_MAX_IN && (name = inv_input(&s_inv, i, &cmd)); i++) {
        snprintf(s_new[s_nnew].in[s_new[s_nnew].n_in].name, 64, "%s", name);
        snprintf(s_new[s_nnew].in[s_new[s_nnew].n_in++].cmd, 64, "%s", cmd);
    }
    if (!s_new[s_nnew].id[0] || (!s_new[s_nnew].host[0] && !hng_cloud())) return;
    for (int i = 0; i < s_nnew; i++)
        if (strcmp(s_new[i].id, s_new[s_nnew].id) == 0) return;
    s_nnew++;
}

PLG_FN hng_dev_t *hng_slot(const char *id, const char *host, int port, char cfg[HNG_MAX_CFG][HNG_CFG_LEN], int listed) {
    hng_dev_t *d = hng_slot_find(s_dev, sizeof(s_dev[0]), HNG_MAX_DEVS, id);
    for (int i = 0; listed && !d && i < HNG_MAX_DEVS; i++) /* a unit has one connection: the listed device takes over the slot of the unit's Check or command */
        if (s_dev[i].k.used && !s_dev[i].k.listed && s_dev[i].k.port == port && strcmp(s_dev[i].k.host, host) == 0 && !memcmp(s_dev[i].k.cfg, cfg, sizeof(s_dev[i].k.cfg))) {
            d = &s_dev[i];
            hng_log("device %s takes over slot %s (same unit)", id, d->k.id);
            snprintf(d->k.id, sizeof(d->k.id), "%s", id);
        }
    if (!d) {
        d = hng_slot_take(s_dev, sizeof(s_dev[0]), HNG_MAX_DEVS, hng_busy, hng_free);
        if (!d) return NULL;
        memset(d, 0, sizeof(*d));
        hng_conn_init(&d->c);
        hng_clear_state(d);
        d->k.used = 1;
        snprintf(d->k.id, sizeof(d->k.id), "%s", id);
        d->k.last_cmd = plg_mono_ms();
    }
    if (strcmp(d->k.host, host) != 0 || d->k.port != port || memcmp(d->k.cfg, cfg, sizeof(d->k.cfg))) {
        if (d->c.fd >= 0) hng_close(d);
        hng_clear_state(d);
        snprintf(d->k.host, sizeof(d->k.host), "%s", host);
        d->k.port = port;
        memcpy(d->k.cfg, cfg, sizeof(d->k.cfg));
    }
    if (listed) d->k.listed = 1;
    return d;
}

PLG_FN void hng_inv_done(void) {
    for (int i = 0; i < HNG_MAX_DEVS; i++) {
        hng_dev_t *d = &s_dev[i];
        int keep = 0;
        for (int n = 0; n < s_nnew; n++) keep |= d->k.used && strcmp(d->k.id, s_new[n].id) == 0;
        if (d->k.used && d->k.listed && !keep) {
            d->k.listed = 0;
            hng_log("slot %s is not in the Hub's list any more (connection %s)", d->k.id, d->c.fd >= 0 ? "open" : "closed");
            hng_report_mark(&s_rep, plg_mono_ms());
        }
    }
    for (int n = 0; n < s_nnew; n++) {
        hng_dev_t *d = hng_slot(s_new[n].id, s_new[n].host, s_new[n].port, s_new[n].cfg, 1);
        if (!d) continue;
        d->n_in = s_new[n].n_in;
        d->trace = s_new[n].trace;
        memcpy(d->in, s_new[n].in, sizeof(d->in));
        hng_report_mark(&s_rep, plg_mono_ms());
    }
    for (int i = 0; i < HNG_MAX_DEVS; i++) { /* a slot of a deleted device that no new device took over frees the unit's single session now, not when it is idle for a while */
        hng_dev_t *d = &s_dev[i];
        if (d->k.used && !d->k.listed && d->c.fd >= 0 && !d->q.n && !d->n_out && !d->inflight) {
            hng_log("slot %s gives up its connection: its device is gone", d->k.id);
            hng_release(d);
        }
    }
    static int logged = -1;
    if (s_nnew != logged) hng_log("the Hub's list has %d device(s) of this plugin", logged = s_nnew);
    if (s_inv_again) {
        s_inv_again = 0;
        s_inv.next = 0;
    }
}

#define HNG_WORDS_MAX 23
#define HNG_ENTRY_RESERVE 200 /* bytes of the report kept free for each entry still to come */

/* The device's words for the Hub: spaces collapsed, at most 23 bytes, cut only after a whole word; "" when nothing fits */
PLG_FN void hng_words(const char *s, char *out) {
    size_t n = 0, whole = 0;
    for (; *s; s++) {
        if (*s == ' ') {
            if (!n || out[n - 1] == ' ') continue;
            whole = n;
        }
        if (n == HNG_WORDS_MAX) {
            n = *s == ' ' ? n : whole;
            break;
        }
        out[n++] = *s;
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = '\0';
}

/* Adds "key":"value" to the entry that was added last; left out when the value is empty or the report is full */
PLG_FN void hng_state_extra(const char *key, const char *value) {
    char esc[2 * HNG_VALUE_LEN + 8], add[2 * HNG_VALUE_LEN + 32];
    if (!value[0] || !s_states_len) return;
    plg_json_escape(value, esc, sizeof(esc));
    int n = snprintf(add, sizeof(add), ",\"%s\":\"%s\"}", key, esc);
    if (n < 0 || (size_t)n >= sizeof(add) || s_states_len + (size_t)n + 1 > sizeof(s_states)) return;
    memcpy(s_states + s_states_len - 1, add, (size_t)n + 1);
    s_states_len += (size_t)n - 1;
}

PLG_FN void hng_state_extras(const hng_dev_t *d) {
    if (!d->avail) return;
    for (int i = 0; i < P->n_selects; i++) {
        const hng_select_t *s = &P->selects[i];
        const char *v = s->state ? hng_text(d, s->field) : "";
        for (int k = 0; v[0] && k < s->n; k++)
            if (strcmp(v, s->values[k]) == 0) {
                hng_state_extra(s->state, s->labels[k]);
                break;
            }
    }
    const char *const words[2][2] = {{"signal", P->signal}, {"soundMode", P->sound_mode}};
    for (int i = 0; i < 2; i++) {
        char out[HNG_WORDS_MAX + 1];
        hng_words(words[i][1] ? hng_text(d, words[i][1]) : "", out);
        hng_state_extra(words[i][0], out);
    }
}

/* A select command arrives with "option": it becomes the command of that option. 0 when the option is not known */
PLG_FN int hng_select(const char *buf, char *command, size_t sz) {
    for (int i = 0; i < P->n_selects; i++) {
        const hng_select_t *s = &P->selects[i];
        if (!plg_streq(s->name, command)) continue;
        char option[64];
        plg_json_str(buf, "option", option, sizeof(option));
        for (int k = 0; k < s->n; k++)
            if (strcmp(s->labels[k], option) == 0) {
                snprintf(command, sz, "%s", s->cmds[k]);
                return 1;
            }
        return 0;
    }
    return 1;
}

PLG_FN void hng_report(uint64_t now) {
    int any = 0;
    for (int i = 0; i < HNG_MAX_DEVS; i++) {
        hng_dev_t *d = &s_dev[i];
        if (!d->k.used || !d->k.listed) continue;
        hng_dev_t *o = hng_owner(d);
        if (o != d) {
            d->avail = o->avail;
            memcpy(d->tv, o->tv, sizeof(d->tv));
            memcpy(d->nv, o->nv, sizeof(d->nv));
        }
        char in[64] = "";
        if (s_f_input >= 0) hng_input_name(d, d->tv[s_f_input], in, sizeof(in));
        int vol = s_f_volume >= 0 && d->nv[s_f_volume] >= 0 ? (int)(d->nv[s_f_volume] > 100 ? 100 : d->nv[s_f_volume]) : -1;
        const char *power = s_f_power >= 0 && d->tv[s_f_power][0] ? d->tv[s_f_power] : NULL;
        if (P->power && P->power[0] == '=') power = P->power + 1;
        int away = P->away_is_off && !d->avail && o->c.fails > 0;
        if (away) power = "off";
        char app[33], title[128], artist[128], album[128];
        hub_media_text(hng_text(d, P->app ? P->app : ""), app, sizeof(app));
        hub_media_text(hng_text(d, P->title ? P->title : ""), title, sizeof(title));
        hub_media_text(hng_text(d, P->artist ? P->artist : ""), artist, sizeof(artist));
        hub_media_text(hng_text(d, P->album ? P->album : ""), album, sizeof(album));
        hub_state_t st = {.id = d->k.id, .available = d->avail || away, .power = power, .volume = vol,
                          .muted = s_f_muted >= 0 ? (strcmp(d->tv[s_f_muted], "on") == 0 ? 1 : d->tv[s_f_muted][0] ? 0 : -1) : -1,
                          .input = in, .app = app, .playing = P->playing ? hng_text(d, P->playing) : NULL};
        size_t at = s_states_len;
        if (P->title || P->artist || P->album || P->elapsed || P->duration) {
            hub_media_t media = {.title = title, .artist = artist, .album = album,
                                 .elapsed = P->elapsed ? hng_num(d, P->elapsed) : -1, .duration = P->duration ? hng_num(d, P->duration) : -1};
            hub_state_add_media(&st, &media, (size_t)(HNG_MAX_DEVS - 1 - i) * HNG_ENTRY_RESERVE);
        } else {
            hub_state_add(&st);
        }
        if (s_states_len != at) hng_state_extras(d);
        any = 1;
    }
    hng_report_sent(&s_rep, now);
    if (any) hub_state_send(s_hub_fd, P->id);
}

PLG_FN int hng_command_waits(const hng_dev_t *d) {
    for (int i = 0; i < d->n_out; i++)
        if (d->out[i].kind == HNG_W_CMD) return 1;
    return d->q.n > 0;
}

PLG_FN void hng_handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0) {
            if (s_inv.fd < 0) s_inv.next = 0;
            else s_inv_again = 1; /* the list that is being read may be older than this change: read it once more when it is in */
        }
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    uint64_t now = plg_mono_ms();
    int pair = strcmp(m.action, "start_pair") == 0;
    if (!pair && (m.stale || !m.command[0])) return;
    long port = plg_json_int(buf, "port", 0);
    if (!pair && strcmp(m.command, "TraceDump") == 0) {
        printf("[*] %s: wire trace, %d line(s)\n", P->id, hng_trace_dump(&s_trace, stdout));
        fflush(stdout);
        plg_reply(s_hub_fd, &m, 1, NULL);
        return;
    }
    if (hng_cloud()) m.host[0] = '\0';
    char cfg[HNG_MAX_CFG][HNG_CFG_LEN] = {{0}};
    int cut = hng_read_cfg(buf, cfg);
    const char *bad = cut ? "A setting is too long" : !m.host[0] && !hng_cloud() ? "Enter the address of the device" : port < 0 || port > 65535 ? "The port is not valid" : NULL;
    if (bad) {
        if (pair) hng_pair_status(P->id, 0, bad);
        else plg_reply(s_hub_fd, &m, 0, bad);
        return;
    }
    /* one connection to a unit: a command or a Check for an address that a slot already has goes through that slot, whatever device id it carries */
    int eff = port ? (int)port : P->port;
    hng_dev_t *d = NULL;
    for (int i = 0; i < HNG_MAX_DEVS; i++)
        if (s_dev[i].k.used && s_dev[i].k.port == eff && strcmp(s_dev[i].k.host, m.host) == 0 && !memcmp(s_dev[i].k.cfg, cfg, sizeof(cfg)) && (!d || (!d->k.listed && s_dev[i].k.listed))) d = &s_dev[i];
    if (!d) d = hng_slot(pair ? "pair" : (m.device_id[0] ? m.device_id : "0"), m.host, eff, cfg, 0);
    if (!d) {
        if (pair) hng_pair_status(P->id, 0, "Too many devices");
        else plg_reply(s_hub_fd, &m, 0, "device limit reached");
        return;
    }
    d->trace = plg_json_int(buf, "trace", 0) != 0 || (d->k.listed && d->trace);
    if (pair) {
#if defined(HNG_TLS_ANY) || defined(HNG_WS)
        char pin[256]; /* Check trusts the key the device shows now; the host is a file name here, so only a well formed one */
        hng_pin_path(P->id, m.host, pin, sizeof(pin));
        if (plg_host_name_ok(m.host)) unlink(pin);
        if (d->c.fd >= 0) hng_close(d); /* a new handshake pins it now */
#endif
        char unit[48];
        s_check_at = now;
        hng_log("Check for %s queued on slot %s (%s), connection %s, window %d ms", hng_addr(m.host, (int)eff, unit, sizeof(unit)), d->k.id, d->k.listed ? "listed" : "not listed", d->c.up ? "up" : "down", PAIR_WAIT_MS);
        if (hng_q_push(&d->q, "", "@pair", 0, now + PAIR_WAIT_MS) != 0) hng_pair_status(P->id, 0, "The device is busy: press Check again");
        else if (d->c.up && d->poll_idx < 0) d->poll_idx = 0; /* an open connection nothing polls: ask now */
        return;
    }
    if (m.is_release) { /* a repeat that still waits is not sent after the key is up */
        for (int i = 0; i < d->q.n;)
            if (d->q.j[i].held && plg_streq(d->q.j[i].cmd, m.command)) {
                hng_reply(-1, d->q.j[i].id, 1, NULL);
                hng_q_remove(&d->q, i);
            } else {
                i++;
            }
        plg_reply(s_hub_fd, &m, 1, NULL);
        return;
    }
    const hng_cmd_t *held = m.is_repeat ? hng_find_cmd(m.command) : NULL;
    if (m.is_repeat && (!held || !held->repeat || hng_command_waits(d))) {
        plg_reply(s_hub_fd, &m, 1, NULL); /* a repeat goes only when nothing waits: the device's own pace, never a pile */
        return;
    }
    if (!hng_select(buf, m.command, sizeof(m.command))) {
        plg_reply(s_hub_fd, &m, 0, "unknown option");
        return;
    }
    const hng_cmd_t *valued = hng_find_cmd(m.command);
    if (valued && strstr(valued->wire, "{value}") && plg_json_int(buf, "value", LONG_MIN) == LONG_MIN) {
        plg_reply(s_hub_fd, &m, 0, "the command needs a value: send it from a slider"); /* a default would set the device */
        return;
    }
    d->k.last_cmd = now;
    if (!d->k.listed) d->trace = plg_json_int(buf, "trace", 0) != 0;
    int pushed = hng_q_push(&d->q, m.id, m.command, m.value, now + CMD_WAIT_MS);
    if (pushed != 0) plg_reply(s_hub_fd, &m, 0, pushed == -2 ? "the command is too long" : "too many commands waiting");
    else d->q.j[d->q.n - 1].held = m.is_repeat;
}

#ifdef HNG_WS /* a websocket is open when its worker says so, a TCP socket when it can be written */
#define HNG_OPENING POLLIN
#define hng_finish hng_ws_finish
#else
#define HNG_OPENING POLLOUT
#define hng_finish hng_conn_finish
#endif

int hng_main(int argc, char **argv, const hng_plugin_t *plugin) {
    P = plugin;
    s_log_id = P->id;
    s_log_t0 = plg_mono_ms();
    s_f_power = P->power && P->power[0] != '=' ? hng_field(P->power) : -1;
    s_f_input = hng_field(P->input);
    s_f_muted = hng_field(P->muted);
    s_f_volume = hng_field(P->volume);
    char path[128];
    int fd = plg_open(argc, argv, P->id, path, sizeof(path));
    if (fd < 0) return 1;
#if defined(HNG_HTTP) || defined(HNG_WS)
    signal(SIGCHLD, SIG_IGN); /* workers that end are reaped at once */
#endif
    s_hub_fd = fd;
    for (int i = 0; i < HNG_MAX_DEVS; i++) hng_conn_init(&s_dev[i].c);
    inv_start(&s_inv);
    static char buf[4096];
    while (plg_running) {
        struct pollfd p[2 + HNG_MAX_DEVS];
        int pi[2 + HNG_MAX_DEVS], np = 0;
        p[np] = (struct pollfd){.fd = fd, .events = POLLIN};
        pi[np++] = -1;
        if (s_inv.fd >= 0) {
            p[np] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
            pi[np++] = -2;
        }
        for (int i = 0; i < HNG_MAX_DEVS; i++) {
            hng_dev_t *d = &s_dev[i];
            if (!d->k.used || d->c.fd < 0) continue;
            p[np] = (struct pollfd){.fd = d->c.fd, .events = d->c.up ? POLLIN | (d->c.tx_len ? POLLOUT : 0) : HNG_OPENING};
            pi[np++] = i;
        }
        uint64_t w = UINT64_MAX, now = plg_mono_ms();
        hng_next(&w, s_inv.fd < 0 ? s_inv.next : s_inv.deadline);
        int listed = 0;
        for (int i = 0; i < HNG_MAX_DEVS; i++) {
            hng_next(&w, hng_due_dev(&s_dev[i]));
            listed |= s_dev[i].k.used && s_dev[i].k.listed;
        }
        if (listed) hng_next(&w, hng_report_next(&s_rep, REPORT_HEARTBEAT_MS, REPORT_GAP_MS, REPORT_SETTLE_MS));
        int r = poll(p, (nfds_t)np, hng_timeout(w, now, 1000));
        if (r < 0 && errno != EINTR) break;
        now = plg_mono_ms();
        for (int k = 0; r > 0 && k < np; k++) {
            if (!p[k].revents) continue;
            if (pi[k] == -1) {
                if (plg_recv(fd, buf, sizeof(buf), 0) > 0) hng_handle(buf);
            } else if (pi[k] == -2) {
                if (inv_step(&s_inv, p[k].revents, hng_inv_device)) hng_inv_done();
            } else {
                hng_dev_t *d = &s_dev[pi[k]];
                if (!d->k.used || d->c.fd != p[k].fd) continue;
                if (!d->c.up) {
                    if (hng_finish(&d->c, now) > 0) hng_connected(d, now);
                    else hng_unreachable(d);
                    continue;
                }
                if (p[k].revents & POLLIN) {
#ifdef HNG_BINARY
                    unsigned char rx[512];
                    ssize_t got = hng_conn_recv(&d->c, now, rx, sizeof(rx));
                    if (got > 0) hng_frame_feed(&d->c.ln, P->frame, rx, (size_t)got, hng_on_frame, d);
                    if (got < 0) {
#else
                    if (hng_conn_read(&d->c, now, 0, hng_on_line, d) < 0) {
#endif
                        d->c.fails++;
                        hng_close(d);
                        hng_fail_jobs(d, "connection lost");
                    }
                } else if (p[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    d->c.fails++;
                    hng_close(d);
                    hng_fail_jobs(d, "connection lost");
                }
                if (d->c.up && (p[k].revents & POLLOUT) && hng_conn_flush(&d->c) < 0) {
                    hng_close(d);
                    hng_fail_jobs(d, "connection lost");
                }
            }
        }
        if (s_inv.fd < 0 && now >= s_inv.next) {
            s_nnew = 0;
            inv_start(&s_inv);
        } else if (s_inv.fd >= 0 && r == 0 && inv_step(&s_inv, 0, hng_inv_device)) {
            hng_inv_done();
        }
        for (int i = 0; i < HNG_MAX_DEVS; i++) hng_tick_dev(&s_dev[i], now);
        listed = 0;
        for (int i = 0; i < HNG_MAX_DEVS; i++) listed |= s_dev[i].k.used && s_dev[i].k.listed;
        if (listed && hng_report_due(&s_rep, now, REPORT_GAP_MS, REPORT_SETTLE_MS, REPORT_HEARTBEAT_MS)) hng_report(now);
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    for (int i = 0; i < HNG_MAX_DEVS; i++) hng_conn_close(&s_dev[i].c);
    close(fd);
    unlink(path);
    printf("[*] %s: stopped\n", P->id);
    return 0;
}

#define HNG_MAIN(plugin) int main(int argc, char **argv) { return hng_main(argc, argv, &(plugin)); }

#endif
