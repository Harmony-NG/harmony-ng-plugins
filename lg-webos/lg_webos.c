/* LG webOS TV (2014 and later) over its SSAP WebSocket: wss://<tv>:3001 (ws://<tv>:3000 on
 * older firmware). The TV gives a client key once the user accepts the Hub on the TV screen.
 * Remote buttons go to the TV's pointer input socket; volume, channels, inputs, apps, text and
 * power are SSAP requests. Wake-on-LAN for PowerOn while the TV is off the network. The power,
 * volume, input and app of a device with "stateSource": "plugin" are reported to the Hub as the TV tells them
 * (docs/API.md 13.4).
 * One poll() loop, no threads. Protocol as in aiowebostv (Apache-2.0). */
#include "plugin.h"
#include "events.h"
#define HUB_INPUTS input_command /* the device's inputs, for the state report */
#include "hub_devices.h"
#include "tls.h"
#include "ws.h"
#include "wol.h"
#include "lg_manifest.h"
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#define ID "lg-webos"
#define CONNECT_MS 2000
#define READY_WAIT_MS 3000
#ifndef IDLE_PING_MS
#define IDLE_PING_MS 20000
#endif

/* An input command is kept until the TV shows that input: the TV may still be starting */
#ifndef INPUT_TIMEOUT_MS
#define INPUT_TIMEOUT_MS 60000
#endif
#ifndef INPUT_RETRY_MS
#define INPUT_RETRY_MS 1500
#endif
#ifndef INPUT_SETTLE_MS /* a starting TV may go back to its last input: check once more */
#define INPUT_SETTLE_MS 4000
#endif
#define REPLY_WAIT_MS 2000

/* Live state */
#ifndef PONG_MS /* a healthy TV was seen to take more than 10 s */
#define PONG_MS 15000
#endif
#ifndef DOUBT_MS /* a state in doubt (connection lost, shutdown or start announced) is not reported, then unknown */
#define DOUBT_MS 30000
#endif
#ifndef ASK_AGAIN_MS /* a state in doubt is read again */
#define ASK_AGAIN_MS 10000
#endif
#ifndef AUDIT_MS /* and any other: a subscription can go silent */
#define AUDIT_MS 300000
#endif
#ifndef HEARTBEAT_MS /* the Hub takes a device as unknown after 90 s without a report */
#define HEARTBEAT_MS 25000
#endif
#define REPORT_GAP_MS 1100 /* the Hub refuses a second report within 1 s */
#ifndef HOLD_MS /* after a power command: the Hub takes an old state reported now as its result */
#define HOLD_MS 2500
#endif
#ifndef OFF_CHECK_MS /* how often a TV that is off is looked for */
#define OFF_CHECK_MS 5000
#endif
#ifndef RETRY_UNIT_MS
#define RETRY_UNIT_MS 1000
#endif
#ifndef STABLE_MS /* a connection this old: the next one is tried at once again */
#define STABLE_MS 30000
#endif
#ifndef OTHER_TV_MS /* the connection stays with another TV so long after its last command */
#define OTHER_TV_MS 30000
#endif
#define TRY_CONNECT_MS 2000
#ifndef TRY_MS /* a TV that starts took 4 to 8 s until the TLS handshake worked */
#define TRY_MS 12000
#endif
#ifndef REGISTER_MS /* a TV that has a key for the Hub answers the registration in this time */
#define REGISTER_MS 15000
#endif
#ifndef LATE_MS /* a ping not answered for so long: "on" is not repeated as if it were fresh */
#define LATE_MS 2000
#endif
#define RESUME_MS 300 /* the TV answers again: what it said meanwhile comes first */
#define VOL_WAIT_MS 500 /* the first report of a connection waits so long for the volume, and for the app */
#define APP_EMPTY_MS 3000 /* no app at all: between two (2.1 s seen); then not known */
#define NAME_AGAIN_MS 60000 /* an app without a name is asked for again, when it is seen again */
#define MAX_INPUTS 16 /* as hub_devices.h reads them */
#define MAX_NAMES 16
#define MAX_DEVS 8

#ifndef LG_PORT_WSS
#define LG_PORT_WSS 3001
#endif
#ifndef LG_PORT_WS
#define LG_PORT_WS 3000
#endif

static tls_conn_t *s_tls, *s_ptls;      /* main and pointer connections (TLS state) */
static ws_t s_ws = { .fd = -1 }, s_pws = { .fd = -1 };
static struct {
    char host[64];
    int registered;      /* the TV took our client key */
    int signed_failed;   /* this TV refused the signed manifest: send the unsigned one */
    int prefer_ws;       /* wss did not work on this TV: try ws first */
    char pointer_url[256];
    int prompt;          /* it shows its accept prompt: that waits for the user */
    uint64_t open_ms;
} s_tv;
static struct { char host[64]; uint64_t until_ms; } s_pair;
static struct {
    char host[64];          /* empty: no input wanted */
    int n;                  /* HDMI number */
    int confirmed_once;     /* the TV showed it, checked again after INPUT_SETTLE_MS */
    uint64_t until_ms, next_ms;
} s_input;
static struct { char id[32]; int done, ok, error; char app[64], state[32], processing[48]; } s_reply; /* the request waited for */
static const char *s_data;
static unsigned s_req_id;

/* A device of the Hub with this TV, and its own list of inputs */
typedef struct {
    char id[64];
    int n_in;
    struct {
        char name[64];
        char app[64]; /* the app its command leads to; empty: not known which */
        int by_name;  /* no command of this plugin: its name tells */
    } in[MAX_INPUTS];
} hdev_t;

/* The TV whose state is reported, one at a time */
enum { PW_UNKNOWN = -1, PW_OFF, PW_ON };
static struct {
    char host[64];              /* empty: none */
    hdev_t *dev;                /* the Hub's devices with this TV (heap-allocated to n_id) */
    int n_id;
    int power;                  /* the last one that the TV confirmed */
    uint64_t doubt_ms;          /* since when it may not hold any more, 0: it does */
    int vol;                    /* 0 to 100, -1: not known */
    int muted;                  /* 0/1, -1: not known */
    char sound_output[32];      /* e.g. tv_speaker, external_arc */
    uint64_t vol_wait_ms;       /* until when a report waits for the first one of this connection */
    char app[64];               /* id of the app in front, HDMI inputs and the tuner are ones too. Empty: not known */
    uint64_t empty_ms;          /* since when the TV names none, 0: it does */
    uint64_t app_wait_ms;       /* until when a report waits for the first app, or for the name of a new one */
    char port_app[4][64];       /* the apps of HDMI 1 to 4 as the TV lists them */
    struct { char id[64], title[64]; unsigned seq; uint64_t ms; enum { NM_FREE, NM_ASKED, NM_KNOWN, NM_NONE } st; } name[MAX_NAMES];
    unsigned name_seq;
    int answers;                /* a TV that was off takes connections: that is the doubt */
    unsigned conn;              /* number of the connection, in the ids of its subscriptions */
    int sub;                    /* subscribed on the connection there is */
    int no_power;               /* this TV has no getPowerState */
    int opened;                 /* the connection was opened here, not for a command */
    int blocked;                /* the TV wants to pair again: not without the user */
    uint64_t up_ms, asked_ms, ping_ms; /* subscribed; state read last; ping not answered yet, 0 none */
    int tries;
    uint64_t resume_ms;         /* no report before, after a late answer */
    uint64_t next_ms;           /* the next attempt to connect */
    pid_t pid;                  /* a child finds out whether the TV takes connections */
    uint64_t try_end_ms;
    int told;                   /* why it takes none is in the log */
    uint64_t other_ms;          /* the last command for another TV */
    int dirty, empty;           /* something new to report; no device left: say so once */
    uint64_t reported_ms, hold_ms, hold_in_ms; /* hold: after a power command, after one for an input */
} s_live; /* power/vol/muted set to unknown/-1 in main() so s_live stays out of .data */
static inv_t *s_inv;
static uint64_t s_inv_next;
typedef struct { char host[64]; hdev_t dev[MAX_DEVS]; int n; } new_list_t;
static new_list_t *s_new; /* the device list being read */

static void live_lost(void);
static void live_later(void);
static void live_subscribe(void);
static void live_message(const char *msg, int ok);
static void live_volume(const char *msg, int ok);
static void live_app(const char *msg, int ok);
static void live_name(const char *msg, int ok, unsigned seq);
static void live_ports(const char *msg, int ok);
static const char *app_id(const char *name);

static void key_path(const char *host, char *out, size_t sz) {
    snprintf(out, sz, "%s/key-%s", s_data, host);
}

static int live_is(const char *host) {
    return s_live.host[0] && plg_streq(s_live.host, host);
}

static void tv_close(void) {
    if (s_live.sub) live_lost();
    else if (s_live.opened) live_later(); /* it did not take the registration: not again at once */
    s_live.opened = 0;
    ws_close(&s_pws);
    tmp_free(s_ptls, sizeof(*s_ptls)); s_ptls = NULL;
    ws_close(&s_ws);
    tmp_free(s_tls, sizeof(*s_tls)); s_tls = NULL;
    s_tv.registered = s_tv.prompt = 0;
    s_tv.pointer_url[0] = '\0';
    s_tv.host[0] = '\0';
}

static void pair_end(int ok, const char *msg) {
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
    printf("[%c] " ID ": %s\n", ok ? '+' : '-', msg);
    s_pair.host[0] = '\0';
}

static int send_register(void) {
    char key[80] = "", path[200], esc[100];
    key_path(s_tv.host, path, sizeof(path));
    plg_read_file(path, key, sizeof(key));
    plg_json_escape(key, esc, sizeof(esc));
    char *msg = tmp_alloc(4096);
    if (!msg) return -1;
    snprintf(msg, 4096,
             "{\"type\":\"register\",\"id\":\"register_0\",\"payload\":{\"forcePairing\":false,"
             "\"pairingType\":\"PROMPT\",%s%s%s\"manifest\":%s}}",
             key[0] ? "\"client-key\":\"" : "", esc, key[0] ? "\"," : "",
             s_tv.signed_failed ? LG_MANIFEST_UNSIGNED : LG_MANIFEST_SIGNED);
    int rc = ws_send_text(&s_ws, msg);
    tmp_free(msg, 4096);
    return rc;
}

/* ws://host:port/path or wss://... of the pointer socket: connected with TLS when wss */
static int pointer_connect(void) {
    if (s_pws.fd >= 0) return 0;
    if (!s_tv.pointer_url[0]) return -1;
    const char *u = s_tv.pointer_url;
    int secure = strncmp(u, "wss://", 6) == 0;
    if (!secure && strncmp(u, "ws://", 5) != 0) return -1;
    u += (secure ? 6 : 5) + strcspn(u + (secure ? 6 : 5), ":/"); /* the host part is skipped: */
    int port = secure ? 443 : 80;                                  /* the TV's own address is used */
    if (*u == ':') port = atoi(++u);
    const char *path = strchr(u, '/');
    char pin[200];
    snprintf(pin, sizeof(pin), "%s/tv-%s.pin", s_data, s_tv.host);
    tmp_free(s_ptls, sizeof(*s_ptls)); s_ptls = NULL;
    if (secure) {
        s_ptls = tmp_alloc(sizeof(*s_ptls));
        if (!s_ptls) return -1;
    }
    if (ws_connect(&s_pws, s_tv.host, port, path ? path : "/", secure ? s_ptls : NULL, pin, CONNECT_MS) != 0) {
        tmp_free(s_ptls, sizeof(*s_ptls)); s_ptls = NULL;
        printf("[-] " ID ": the pointer socket of %s did not open\n", s_tv.host);
        return -1;
    }
    return 0;
}

static void on_msg(const char *msg) {
    char type[24], id[32];
    plg_json_str(msg, "type", type, sizeof(type));
    plg_json_str(msg, "id", id, sizeof(id));
    if (s_reply.id[0] && strcmp(id, s_reply.id) == 0) {
        char rv[8];
        plg_json_str(msg, "returnValue", rv, sizeof(rv));
        plg_json_str(msg, "appId", s_reply.app, sizeof(s_reply.app));
        plg_json_str(msg, "state", s_reply.state, sizeof(s_reply.state));
        plg_json_str(msg, "processing", s_reply.processing, sizeof(s_reply.processing));
        s_reply.ok = strcmp(type, "response") == 0 && strcmp(rv, "false") != 0;
        s_reply.error = strcmp(type, "error") == 0;
        s_reply.done = 1;
    }
    char sub[16];
    int n = snprintf(sub, sizeof(sub), "st%u_", s_live.conn);
    if (s_live.sub && strncmp(id, sub, (size_t)n) == 0) { /* an earlier connection has another number */
        const char *what = id + n;
        int ok = strcmp(type, "response") == 0;
        if (strncmp(what, "power", 5) == 0) live_message(msg, ok);
        else if (strncmp(what, "volume", 6) == 0) live_volume(msg, ok);
        else if (strncmp(what, "app", 3) == 0) live_app(msg, ok);
        else if (strncmp(what, "inputs", 6) == 0) live_ports(msg, ok);
        else if (strncmp(what, "name", 4) == 0) live_name(msg, ok, (unsigned)strtoul(what + 4, NULL, 10));
        return;
    }
    if (strcmp(type, "registered") == 0) {
        char key[80], path[200];
        plg_json_str(msg, "client-key", key, sizeof(key));
        if (key[0]) {
            key_path(s_tv.host, path, sizeof(path));
            if (plg_write_file(path, key, 0600) == 0) printf("[*] " ID ": client key of %s saved\n", s_tv.host);
        }
        s_tv.registered = 1;
        printf("[+] " ID ": registered with %s\n", s_tv.host);
        wol_learn(s_data, s_tv.host);
        ws_send_text(&s_ws, "{\"type\":\"request\",\"id\":\"pointer\","
                            "\"uri\":\"ssap://com.webos.service.networkinput/getPointerInputSocket\"}");
        if (s_pair.host[0] && strcmp(s_pair.host, s_tv.host) == 0) pair_end(1, "Paired: the TV accepted the Hub");
        if (live_is(s_tv.host)) live_subscribe();
    } else if (strcmp(type, "response") == 0 && strcmp(id, "pointer") == 0) {
        plg_json_str(msg, "socketPath", s_tv.pointer_url, sizeof(s_tv.pointer_url));
    } else if (strcmp(type, "response") == 0 && strcmp(id, "register_0") == 0) {
        char pt[16];
        plg_json_str(msg, "pairingType", pt, sizeof(pt));
        if (strcmp(pt, "PROMPT") == 0) s_tv.prompt = 1;
        if (strcmp(pt, "PROMPT") == 0) printf("[*] " ID ": %s asks to accept the Hub: choose Accept on the TV\n", s_tv.host);
        if (strcmp(pt, "PROMPT") == 0 && s_live.opened && !s_pair.host[0]) {
            /* nobody asked for this connection: no prompt again and again */
            printf("[-] " ID ": %s does not know the Hub any more, its power is not known: pair again\n", s_tv.host);
            s_live.blocked = 1;
            tv_close();
        }
    } else if (strcmp(type, "error") == 0) {
        char err[128];
        plg_json_str(msg, "error", err, sizeof(err));
        if (strcmp(id, "register_0") == 0) {
            if (!s_tv.signed_failed) { /* newer firmware: the unsigned manifest */
                s_tv.signed_failed = 1;
                printf("[*] " ID ": %s refused the signed manifest (%s), sending the unsigned one\n", s_tv.host, err);
                send_register();
                return;
            }
            printf("[-] " ID ": %s refused the Hub: %s\n", s_tv.host, err);
            if (s_pair.host[0]) pair_end(0, "The TV refused the Hub (Decline on the TV, or no answer)");
            s_tv.signed_failed = 0;
            tv_close();
        } else {
            printf("[-] " ID ": request %s failed: %s\n", id, err);
        }
    }
}

static void pump(ws_t *w, int wait_ms, int until_registered) {
    char *msg = tmp_alloc(16384);
    if (!msg) return;
    uint64_t end = plg_mono_ms() + (uint64_t)wait_ms;
    do {
        if (w->fd < 0) break;
        struct pollfd pfd = { .fd = w->fd, .events = POLLIN };
        int left = (int)(end - plg_mono_ms());
        if (!ws_pending(w) && poll(&pfd, 1, left > 0 ? left : 0) <= 0) {
            if (wait_ms) continue;
            break;
        }
        int n = ws_recv(w, msg, 16384);
        if (n < 0) {
            if (w == &s_ws) {
                printf("[*] " ID ": the TV closed the connection\n");
                tv_close();
            }
            break;
        }
        if (w == &s_ws && n > 0) on_msg(msg);
    } while (wait_ms && plg_mono_ms() < end &&
             (until_registered ? !s_tv.registered : !s_tv.pointer_url[0]));
    tmp_free(msg, 16384);
}

/* A new connection to host (wss, else ws; ports 1: only the one that prefer_ws says) with the registration sent.
 * 0 when the TV took it. */
static int tv_open(const char *host, int ports) {
    tv_close();
    snprintf(s_tv.host, sizeof(s_tv.host), "%s", host);
    char pin[200];
    snprintf(pin, sizeof(pin), "%s/tv-%s.pin", s_data, host);
    int ok = -1;
    for (int i = 0; i < ports && ok != 0; i++) {
        int wss = (i == 0) != (s_tv.prefer_ws != 0);
        if (wss && !s_tls) {
            s_tls = tmp_alloc(sizeof(*s_tls));
            if (!s_tls) continue;
        }
        ok = ws_connect(&s_ws, host, wss ? LG_PORT_WSS : LG_PORT_WS, "/", wss ? s_tls : NULL, pin, CONNECT_MS);
        if (ok == 0) {
            if (!wss) { tmp_free(s_tls, sizeof(*s_tls)); s_tls = NULL; }
            s_tv.prefer_ws = !wss;
        } else if (wss) {
            tmp_free(s_tls, sizeof(*s_tls)); s_tls = NULL;
        }
    }
    if (ok != 0 || send_register() != 0) {
        s_tv.host[0] = '\0';
        return -1;
    }
    s_tv.open_ms = plg_mono_ms();
    return 0;
}

static int has_key(const char *host) {
    char key[80] = "", path[200];
    key_path(host, path, sizeof(path));
    plg_read_file(path, key, sizeof(key));
    return key[0] != '\0';
}

/* A TV that has a key and leaves the registration without an answer, whoever opened the connection: closed, or
 * nothing would open a new one. Not while it asks the user. */
static void register_step(void) {
    if (s_ws.fd < 0 || s_tv.registered || s_tv.prompt || s_pair.host[0] || plg_mono_ms() - s_tv.open_ms < REGISTER_MS ||
        !has_key(s_tv.host)) return;
    printf("[-] " ID ": %s does not answer the registration, closing the connection\n", s_tv.host);
    int live = live_is(s_tv.host) && !s_live.opened;
    tv_close();
    if (live) live_later();
}

/* Registered connection to host. 0 when the TV takes requests; -1 when it is off the network,
 * refuses, or shows its accept prompt (the connection stays open for it). */
static int tv_connect(const char *host) {
    if (s_ws.fd >= 0 && strcmp(s_tv.host, host) == 0) {
        if (s_tv.registered && ws_alive(&s_ws, IDLE_PING_MS, 1000, on_msg)) return 0;
        /* the prompt is still up, or live_step() just sent the registration */
        if (!s_tv.registered && s_ws.fd >= 0 && !s_live.opened) return -1;
    }
    if (!(s_ws.fd >= 0 && !s_tv.registered && strcmp(s_tv.host, host) == 0) && tv_open(host, 2) != 0) return -1;
    pump(&s_ws, READY_WAIT_MS, 1);
    if (!s_tv.registered) return -1;
    pump(&s_ws, 1500, 0); /* the pointer socket's address */
    return 0;
}

static int request(const char *host, const char *uri, const char *payload) {
    char *msg = malloc(2048);
    if (!msg) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (tv_connect(host) != 0) { free(msg); return -1; }
        snprintf(msg, 2048, "{\"type\":\"request\",\"id\":\"req_%u\",\"uri\":\"ssap://%s\"%s%s}",
                 ++s_req_id, uri, payload ? ",\"payload\":" : "", payload ? payload : "");
        if (ws_send_text(&s_ws, msg) == 0) { free(msg); return 0; }
        tv_close();
    }
    free(msg);
    return -1;
}

static int button(const char *host, const char *name) {
    char msg[96];
    snprintf(msg, sizeof(msg), "type:button\nname:%s\n\n", name);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (tv_connect(host) != 0) return -1;
        if (pointer_connect() == 0 && ws_send_text(&s_pws, msg) == 0) return 0;
        ws_close(&s_pws); /* a new pointer socket (the TV gives a new address on request) */
        s_tv.pointer_url[0] = '\0';
        ws_send_text(&s_ws, "{\"type\":\"request\",\"id\":\"pointer\","
                            "\"uri\":\"ssap://com.webos.service.networkinput/getPointerInputSocket\"}");
        pump(&s_ws, 1500, 0);
    }
    return -1;
}

/* A request and the TV's answer to it. 0 answered (s_reply.ok says how), -1 no answer. */
static int ask(const char *host, const char *uri, const char *payload) {
    memset(&s_reply, 0, sizeof(s_reply));
    if (request(host, uri, payload) != 0) return -1;
    snprintf(s_reply.id, sizeof(s_reply.id), "req_%u", s_req_id);
    uint64_t end = plg_mono_ms() + REPLY_WAIT_MS;
    while (!s_reply.done && s_ws.fd >= 0 && plg_mono_ms() < end) {
        struct pollfd pfd = { .fd = s_ws.fd, .events = POLLIN };
        if (ws_pending(&s_ws) || poll(&pfd, 1, 100) > 0) pump(&s_ws, 0, 1);
    }
    s_reply.id[0] = '\0';
    return s_reply.done ? 0 : -1;
}

/* The TV's power state, read once it answers: POWER_ON (screen lit), POWER_SCREEN_OFF, or
 * POWER_STANDBY: off, yet still taking connections, so only Wake-on-LAN turns it on. A TV does so
 * for a while after it is switched off (a G4: about 3 minutes seen), then it can leave the network
 * without a word, also with Turn on via Wi-Fi. POWER_UNKNOWN: it answers with an error, an older TV without
 * getPowerState. POWER_NO_ANSWER: nothing, or no state in it. It may have left the network just now. */
enum { POWER_NO_ANSWER = -2, POWER_UNKNOWN, POWER_STANDBY, POWER_ON, POWER_SCREEN_OFF };
static int power_state(const char *host) {
    if (ask(host, "com.webos.service.tvpower/power/getPowerState", NULL) != 0) return POWER_NO_ANSWER;
    if (s_reply.error) return POWER_UNKNOWN;
    if (!s_reply.ok || !s_reply.state[0]) return POWER_NO_ANSWER;
    printf("[*] " ID ": %s power state: %s%s%s\n", host, s_reply.state, s_reply.processing[0] ? ", " : "",
           s_reply.processing);
    const char *p = s_reply.processing; /* on its way to standby: already off */
    if (strstr(p, "Standby") || strstr(p, "Suspend") || strstr(p, "Power Off")) return POWER_STANDBY;
    if (strcmp(s_reply.state, "Active") == 0 || strcmp(s_reply.state, "Screen Saver") == 0) return POWER_ON;
    if (strcmp(s_reply.state, "Screen Off") == 0) return POWER_SCREEN_OFF;
    return POWER_STANDBY; /* Active Standby, Suspend, Power Off */
}

static void input_cancel(void) {
    if (s_input.host[0]) printf("[*] " ID ": HDMI %d on %s no longer wanted\n", s_input.n, s_input.host);
    s_input.host[0] = '\0';
}

static void input_want(const char *host, int n) {
    snprintf(s_input.host, sizeof(s_input.host), "%s", host);
    s_input.n = n;
    s_input.confirmed_once = 0;
    s_input.next_ms = 0;
    s_input.until_ms = plg_mono_ms() + INPUT_TIMEOUT_MS;
}

/* One attempt at the wanted input. Called from the main loop until the TV shows it. */
static void input_step(void) {
    if (!s_input.host[0] || s_pair.host[0] || plg_mono_ms() < s_input.next_ms) return;
    if (plg_mono_ms() > s_input.until_ms) {
        printf("[-] " ID ": %s did not switch to HDMI %d, giving up\n", s_input.host, s_input.n);
        s_input.host[0] = '\0';
        return;
    }
    char want[32], payload[32];
    snprintf(want, sizeof(want), "com.webos.app.hdmi%d", s_input.n);
    snprintf(payload, sizeof(payload), "{\"inputId\":\"HDMI_%d\"}", s_input.n);
    int wait_ms = INPUT_RETRY_MS;
    if (ask(s_input.host, "com.webos.applicationManager/getForegroundAppInfo", NULL) != 0) {
        /* off or still starting: a fresh connection and registration next time. Without a
         * client key the connection is kept, so that the TV does not ask again. */
        char key[80] = "", path[200];
        key_path(s_input.host, path, sizeof(path));
        plg_read_file(path, key, sizeof(key));
        if (key[0]) tv_close();
    } else if (s_reply.ok && strcmp(s_reply.app, want) == 0) {
        if (s_input.confirmed_once) {
            printf("[+] " ID ": %s is on HDMI %d\n", s_input.host, s_input.n);
            s_input.host[0] = '\0';
            return;
        }
        s_input.confirmed_once = 1;
        wait_ms = INPUT_SETTLE_MS;
    } else {
        int readable = s_reply.ok;
        s_input.confirmed_once = 0;
        if (ask(s_input.host, "tv/switchInput", payload) == 0 && s_reply.ok && !readable) {
            /* this TV does not tell its input: its acceptance is all there is */
            printf("[+] " ID ": %s accepted HDMI %d\n", s_input.host, s_input.n);
            s_input.host[0] = '\0';
            return;
        }
    }
    s_input.next_ms = plg_mono_ms() + (uint64_t)wait_ms;
}

/* ---- Live state ----
 * The TV says what it does over the subscription to getPowerState. As an LG G4 (webOS 26) does it:
 *   off:  Active + "Request Power Off", ... "Prepare Active Standby", after 4 s Active Standby; it stays
 *         connected for 3 minutes, then leaves the network without a word
 *   on:   Active Standby + "Prepare Power On", "LastInput Ready", "Screen On", after 3 s Active
 * So a lost connection says nothing about the power. While the state is in doubt nothing is reported,
 * and after DOUBT_MS it is unknown. "off" stays when the TV leaves the network after it.
 *
 * The volume comes the same way, over getVolume. With a soundbar on eARC the G4 says volumeSyncable false
 * and a "volume" that starts at 0 and counts the presses: not the soundbar's, so it is not known.
 *
 * What it shows is the app in front, over getForegroundAppInfo: an HDMI input is com.webos.app.hdmi1 to 4, the
 * tuner com.webos.app.livetv. The Hub uses "input" when it runs an activity, and drops a name that is not in the
 * device's list: only an input that is meant goes there. "app" is only shown: every other app, by the name that
 * the TV has for it (getAppInfo). The labels of the TV's inputs change by themselves and are not used. */

/* Subscription (or, with type "request", a single answer, under an id of its own) */
static int live_send(const char *type, const char *what, const char *uri) {
    char msg[200];
    snprintf(msg, sizeof(msg), "{\"type\":\"%s\",\"id\":\"st%u_%s%s\",\"uri\":\"ssap://%s\"}", type, s_live.conn, what,
             strcmp(type, "request") == 0 ? "_again" : "", uri);
    return ws_send_text(&s_ws, msg);
}

static int live_ask_app(const char *type) {
    return live_send(type, "app", "com.webos.applicationManager/getForegroundAppInfo");
}

static void app_clear(void) {
    s_live.app[0] = '\0';
    s_live.empty_ms = s_live.app_wait_ms = 0;
}

static int live_ask_power(const char *type) {
    s_live.asked_ms = plg_mono_ms();
    return live_send(type, "power", "com.webos.service.tvpower/power/getPowerState");
}

static int live_ask_volume(const char *type) {
    return live_send(type, "volume", "audio/getVolume");
}

static void live_set(int power) {
    if (power != s_live.power) {
        /* changes are told while the TV is off too; read again all the same, in case one was not */
        if (power == PW_ON && s_live.power == PW_OFF && s_live.sub) {
            live_ask_volume("request");
            live_ask_app("request");
        }
        if (power == PW_OFF) app_clear();
        printf("[*] " ID ": %s is %s\n", s_live.host, power == PW_ON ? "on" : power == PW_OFF ? "off" :
               "not known to be on or off");
        s_live.power = power;
        s_live.hold_ms = s_live.hold_in_ms = 0;
        s_live.dirty = 1;
    } else if (s_live.doubt_ms) {
        s_live.dirty = 1;
    }
    s_live.doubt_ms = 0;
    s_live.answers = 0;
}

static void live_doubt(void) {
    if (s_live.power != PW_UNKNOWN && !s_live.doubt_ms) s_live.doubt_ms = plg_mono_ms();
}

/* An answer or a notification of the subscription, or a single answer */
static void live_message(const char *msg, int ok) {
    char rv[8], st[32], pr[48];
    plg_json_str(msg, "returnValue", rv, sizeof(rv));
    if (!ok) {
        char err[96];
        plg_json_str(msg, "error", err, sizeof(err));
        printf("[-] " ID ": %s does not tell its power state: %s\n", s_live.host, err);
        s_live.no_power = 1;
        live_set(PW_UNKNOWN);
        return;
    }
    plg_json_str(msg, "state", st, sizeof(st));
    if (strcmp(rv, "false") == 0 || !st[0]) return;
    plg_json_str(msg, "processing", pr, sizeof(pr));
    printf("[*] " ID ": %s says: %s%s%s\n", s_live.host, st, pr[0] ? ", " : "", pr);
    s_live.asked_ms = plg_mono_ms();
    int off = !strcmp(st, "Active Standby") || !strcmp(st, "Suspend") || !strcmp(st, "Power Off");
    int on = !strcmp(st, "Active") || /* these two only keep a TV on */
             (s_live.power == PW_ON && (!strcmp(st, "Screen Saver") || !strcmp(st, "Screen Off")));
    if (off && !strcasestr(pr, "Power On") && !strcasestr(pr, "Screen On") && !strcasestr(pr, "LastInput"))
        live_set(PW_OFF);
    else if (on && !strcasestr(pr, "Power Off") && !strcasestr(pr, "Standby") && !strcasestr(pr, "Suspend"))
        live_set(PW_ON);
    else
        live_doubt(); /* on its way, or a state not known here */
}

/* The volume in an answer of getVolume: in "volumeStatus", or (older webOS) in the payload itself. -1: not known */
static int volume_of(const char *msg) {
    char v[8];
    plg_json_str(msg, "returnValue", v, sizeof(v));
    if (strcmp(v, "false") == 0) return -1;
    plg_json_str(msg, "volumeSyncable", v, sizeof(v));
    if (strcmp(v, "false") == 0) return -1;
    const char *p = strstr(msg, "\"volume\":");
    if (!p) return -1;
    p += strlen("\"volume\":");
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return -1; /* -1, null, a string */
    char *end;
    long n = strtol(p, &end, 10);
    while (*end == ' ') end++;
    return n > 100 || (*end != ',' && *end != '}') ? -1 : (int)n;
}

static void live_volume(const char *msg, int ok) {
    int vol = ok ? volume_of(msg) : -1;
    int muted = -1;
    if (!ok) {
        s_live.sound_output[0] = '\0';
    } else {
        char rv[8], sync[8];
        plg_json_str(msg, "returnValue", rv, sizeof(rv));
        if (strcmp(rv, "false") == 0) {
            s_live.sound_output[0] = '\0';
        } else {
            plg_json_str(msg, "volumeSyncable", sync, sizeof(sync));
            if (strcmp(sync, "false") != 0) {
                char v[16];
                plg_json_str(msg, "muteStatus", v, sizeof(v));
                if (!v[0]) plg_json_str(msg, "muted", v, sizeof(v));
                if (strcmp(v, "true") == 0) muted = 1;
                else if (strcmp(v, "false") == 0) muted = 0;
            }
            char so[32] = "";
            plg_json_str(msg, "soundOutput", so, sizeof(so));
            if (!so[0]) plg_json_str(msg, "scenario", so, sizeof(so));
            if (so[0]) snprintf(s_live.sound_output, sizeof(s_live.sound_output), "%.31s", so);
        }
    }
    if (s_live.vol_wait_ms || vol != s_live.vol || muted != s_live.muted) s_live.dirty |= s_live.power == PW_ON;
    if ((vol < 0) != (s_live.vol < 0) || (vol < 0 && s_live.vol_wait_ms))
        printf("[*] " ID ": the volume of %s is %s\n", s_live.host, vol < 0 ? "not known (a soundbar or receiver?)" : "known");
    s_live.vol_wait_ms = 0;
    s_live.vol = vol;
    s_live.muted = muted;
}

/* Where the value of the first "key" in msg starts, when it starts with the character c. Else NULL */
static const char *json_at(const char *msg, const char *key, char c) {
    char search[24];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(msg, search);
    if (!p) return NULL;
    for (p += strlen(search); *p == ' '; p++) {}
    return *p == c ? p : NULL;
}

/* The JSON object at p ('{') without the objects and lists inside it, so that plg_json_str() finds only its own
 * values. Returns where it ends, NULL when it does not (cut off). */
static const char *json_own(const char *p, char *out, size_t sz) {
    int depth = 0;
    size_t n = 0;
    for (; *p; p++) {
        const char *from = p;
        int own = depth == 1;
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
            if (!*p) return NULL;
        } else if (*p == '{' || *p == '[') {
            depth++;
            continue;
        } else if (*p == '}' || *p == ']') {
            if (--depth == 0) {
                out[n] = '\0';
                return p + 1;
            }
            continue;
        }
        size_t len = (size_t)(p - from) + 1;
        if (own && n + len < sz) {
            memcpy(out + n, from, len);
            n += len;
        }
    }
    return NULL;
}

/* 1 to 4 for an HDMI input, 0 for another app */
static int port_of(const char *app) {
    for (int i = 0; i < 4; i++) if (s_live.port_app[i][0] && strcmp(s_live.port_app[i], app) == 0) return i + 1;
    static const char pre[] = "com.webos.app.hdmi";
    const char *n = app + sizeof(pre) - 1;
    if (strncmp(app, pre, sizeof(pre) - 1) != 0 || *n < '1' || *n > '4' || n[1]) return 0;
    return s_live.port_app[*n - '1'][0] ? 0 : *n - '0'; /* the TV lists another app for that port */
}

/* The name of an input that every TV has; NULL: another app */
static const char *std_input(const char *app) {
    static const char *const hdmi[] = { "HDMI 1", "HDMI 2", "HDMI 3", "HDMI 4" };
    int port = port_of(app);
    if (port) return hdmi[port - 1];
    if (strcmp(app, "com.webos.app.livetv") == 0) return "Live TV";
    if (strcmp(app, "com.webos.app.av1") == 0 || strcmp(app, "com.webos.app.externalinput.av1") == 0) return "AV 1";
    if (strcmp(app, "com.webos.app.component1") == 0 || strcmp(app, "com.webos.app.externalinput.component") == 0) return "Component";
    return NULL;
}

/* The TV's name for an app, NULL when it is not known (yet) */
static const char *title_of(const char *app) {
    for (int i = 0; i < MAX_NAMES; i++)
        if (s_live.name[i].st == NM_KNOWN && strcmp(s_live.name[i].id, app) == 0) return s_live.name[i].title;
    return NULL;
}

/* Asks the TV for the name of app, once. 1 while the answer is awaited. */
static int title_ask(const char *app) {
    uint64_t now = plg_mono_ms();
    int k = 0;
    for (int i = 0; i < MAX_NAMES; i++) {
        if (s_live.name[i].st != NM_FREE && strcmp(s_live.name[i].id, app) == 0) {
            k = i;
            break;
        }
        if (s_live.name[i].ms < s_live.name[k].ms) k = i; /* a free one has 0, else the oldest goes */
    }
    if (strcmp(s_live.name[k].id, app) == 0) {
        if (s_live.name[k].st == NM_KNOWN) {
            s_live.name[k].ms = now;
            return 0;
        }
        if (now - s_live.name[k].ms < NAME_AGAIN_MS) return s_live.name[k].st == NM_ASKED;
    }
    char msg[256];
    snprintf(s_live.name[k].id, sizeof(s_live.name[k].id), "%.63s", app);
    s_live.name[k].title[0] = '\0';
    s_live.name[k].st = NM_ASKED;
    s_live.name[k].seq = ++s_live.name_seq;
    s_live.name[k].ms = now;
    snprintf(msg, sizeof(msg), "{\"type\":\"request\",\"id\":\"st%u_name%u\",\"uri\":\"ssap://com.webos.applicationManager/"
             "getAppInfo\",\"payload\":{\"id\":\"%s\"}}", s_live.conn, s_live.name_seq, app);
    ws_send_text(&s_ws, msg);
    return 1;
}

static void live_name(const char *msg, int ok, unsigned seq) {
    int k = 0;
    while (k < MAX_NAMES && !(s_live.name[k].st == NM_ASKED && s_live.name[k].seq == seq)) k++;
    if (k == MAX_NAMES) return;
    char *own = tmp_alloc(4096);
    if (!own) return;
    char v[256] = "", id[64];
    const char *info = ok ? json_at(msg, "appInfo", '{') : NULL;
    plg_json_str(msg, "returnValue", id, sizeof(id));
    if (info && strcmp(id, "false") != 0 && json_own(info, own, 4096) && json_at(own, "title", '"'))
        plg_json_str(own, "title", v, sizeof(v));
    tmp_free(own, 4096);
    plg_json_str(msg, "appId", id, sizeof(id));
    if (id[0] && strcmp(id, s_live.name[k].id) != 0) v[0] = '\0';
    hub_media_text(v, s_live.name[k].title, sizeof(s_live.name[k].title)); /* as the Hub takes text */
    s_live.name[k].st = s_live.name[k].title[0] ? NM_KNOWN : NM_NONE;
    if (!s_live.name[k].title[0]) printf("[-] " ID ": %s has no name for the app %s\n", s_live.host, s_live.name[k].id);
    if (strcmp(s_live.name[k].id, s_live.app) != 0) return; /* another app is in front by now */
    s_live.app_wait_ms = 0;
    s_live.dirty |= s_live.power == PW_ON;
}

/* The app in front. No app for a moment is the time between two; anything else that is no app id: not known */
static void live_app(const char *msg, int ok) {
    char rv[8], id[80] = "";
    plg_json_str(msg, "returnValue", rv, sizeof(rv));
    const char *p = ok && strcmp(rv, "false") != 0 ? json_at(msg, "appId", '"') : NULL;
    if (p && p[1] == '"') {
        s_live.app_wait_ms = 0;
        if (s_live.app[0] && !s_live.empty_ms) s_live.empty_ms = plg_mono_ms();
        return;
    }
    if (p) plg_json_str(msg, "appId", id, sizeof(id));
    if (strlen(id) >= sizeof(s_live.app) || id[strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")])
        id[0] = '\0';
    uint64_t until = s_live.app_wait_ms ? s_live.app_wait_ms : plg_mono_ms() + VOL_WAIT_MS;
    s_live.app_wait_ms = s_live.empty_ms = 0;
    if (id[0] && !std_input(id) && title_ask(id)) s_live.app_wait_ms = until;
    if (strcmp(id, s_live.app) == 0) return;
    snprintf(s_live.app, sizeof(s_live.app), "%.63s", id);
    s_live.hold_in_ms = 0;
    s_live.dirty |= s_live.power == PW_ON;
}

/* getExternalInputList: which app is which HDMI input */
static void live_ports(const char *msg, int ok) {
    char own[1024], id[16], app[64];
    const char *p = ok ? json_at(msg, "devices", '[') : NULL;
    if (!p) return; /* then the usual ids */
    int was = port_of(s_live.app);
    for (p++; p && *p && *p != ']';) {
        if (*p != '{') {
            p++;
            continue;
        }
        if (!(p = json_own(p, own, sizeof(own)))) break;
        plg_json_str(own, "id", id, sizeof(id));
        plg_json_str(own, "appId", app, sizeof(app));
        if (strncmp(id, "HDMI_", 5) != 0 || id[5] < '1' || id[5] > '4' || id[6] || !app[0]) continue;
        if (strcmp(s_live.port_app[id[5] - '1'], app) == 0) continue;
        snprintf(s_live.port_app[id[5] - '1'], sizeof(s_live.port_app[0]), "%s", app);
    }
    if (port_of(s_live.app) != was) s_live.dirty |= s_live.power == PW_ON;
}

/* The app that a command of the Hub's device leads to, empty when it cannot be told */
static void app_of_command(const char *cmd, char *out, size_t sz) {
    const char *n = cmd + 4;
    out[0] = '\0';
    if (plg_prefix(cmd, "HDMI")) {
        while (*n == ' ' || *n == '_') n++;
        if (*n >= '1' && *n <= '4' && !n[1]) snprintf(out, sz, "com.webos.app.hdmi%c", *n);
    } else if (plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:")) {
        snprintf(out, sz, "%s", app_id(strchr(cmd, ':') + 1));
    } else if (plg_prefix(cmd, "ssap:tv/switchInput") && (cmd[19] == ' ' || cmd[19] == '\0')) {
        char iid[32] = "";
        plg_json_str(cmd, "inputId", iid, sizeof(iid));
        if (plg_prefix(iid, "HDMI_") && iid[5] >= '1' && iid[5] <= '4' && !iid[6])
            snprintf(out, sz, "com.webos.app.hdmi%c", iid[5]);
        else if (strcasecmp(iid, "AV_1") == 0 || strcasecmp(iid, "AV1") == 0)
            snprintf(out, sz, "com.webos.app.externalinput.av1");
        else if (strcasecmp(iid, "COMP_1") == 0 || strcasecmp(iid, "COMP1") == 0 || strcasecmp(iid, "COMPONENT") == 0)
            snprintf(out, sz, "com.webos.app.externalinput.component");
        else if (iid[0])
            snprintf(out, sz, "com.webos.app.externalinput.%s", iid);
    }
}

/* The commands of this plugin that select an input */
static int input_command(const char *cmd) {
    return plg_prefix(cmd, "HDMI") || plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:") || plg_prefix(cmd, "ssap:");
}

/* What the TV shows as an input of the device: the name in its list, else NULL. Without a list the Hub takes any
 * name, but an app is no input then: only HDMI and the tuner are */
static const char *input_of(const hdev_t *d) {
    const char *std = std_input(s_live.app), *title = std ? NULL : title_of(s_live.app);
    if (!s_live.app[0]) return NULL;
    if (!d->n_in) return std;
    char port[32] = "";
    if (port_of(s_live.app)) snprintf(port, sizeof(port), "com.webos.app.hdmi%d", port_of(s_live.app));
    for (int i = 0; i < d->n_in; i++) {
        const char *name = d->in[i].name;
        if (!d->in[i].by_name ? strcmp(d->in[i].app, port[0] ? port : s_live.app) == 0 :
            std ? plg_streq(name, std) || (!port[0] && plg_streq(name, "TV")) : title && plg_streq(name, title)) return name;
    }
    return NULL;
}

/* The app for the Hub: at most 32 bytes, also with its quotes escaped. NULL for an input and when not known */
static const char *app_shown(void) {
    static char out[33];
    const char *title = s_live.app[0] && !std_input(s_live.app) ? title_of(s_live.app) : NULL;
    if (!title) return NULL;
    for (size_t max = 32;; max--) {
        hub_media_text(title, out, max + 1);
        size_t n = strlen(out);
        for (const char *p = out; *p; p++) n += *p == '"' || *p == '\\';
        if (n <= 32) return out;
    }
}

/* Registered: called once for each connection */
static void live_subscribe(void) {
    s_live.conn++;
    s_live.sub = 1;
    s_live.no_power = s_live.blocked = 0;
    s_live.ping_ms = 0;
    s_live.up_ms = plg_mono_ms();
    s_live.vol = -1;
    s_live.muted = -1;
    s_live.sound_output[0] = '\0';
    s_live.vol_wait_ms = s_live.up_ms + VOL_WAIT_MS;
    live_ask_power("subscribe"); /* when it fails, live_step() finds the connection closed */
    live_ask_volume("subscribe");
    app_clear();
    memset(s_live.name, 0, sizeof(s_live.name)); /* the TV's language may have changed */
    memset(s_live.port_app, 0, sizeof(s_live.port_app));
    s_live.app_wait_ms = s_live.vol_wait_ms;
    live_ask_app("subscribe");
    live_send("request", "inputs", "tv/getExternalInputList"); /* once: as a subscription it talks all the time */
}

static void live_later(void) {
    static const int wait[] = { 1, 2, 5, 10, 20, 30 };
    int n = (int)(sizeof(wait) / sizeof(wait[0]));
    s_live.next_ms = plg_mono_ms() + (uint64_t)(s_live.power == PW_OFF ? OFF_CHECK_MS :
                                                wait[s_live.tries < n ? s_live.tries : n - 1] * RETRY_UNIT_MS);
    if (s_live.tries < n) s_live.tries++;
}

/* The connection with the subscription is being closed, whoever does it */
static void live_lost(void) {
    s_live.sub = 0;
    s_live.ping_ms = s_live.vol_wait_ms = 0;
    s_live.vol = -1; /* it may change until the TV is back */
    s_live.muted = -1;
    s_live.sound_output[0] = '\0';
    app_clear();
    if (plg_mono_ms() - s_live.up_ms >= STABLE_MS) s_live.tries = 0;
    if (s_live.power != PW_OFF) live_doubt();
    live_later();
}

static void try_stop(void) {
    if (s_live.pid <= 0) return;
    kill(s_live.pid, SIGKILL);
    while (waitpid(s_live.pid, NULL, 0) < 0 && errno == EINTR) {}
    s_live.pid = 0;
}

/* Whether the TV takes a WebSocket: found out by a child, since a TV that is off or starting keeps
 * whoever asks waiting for seconds, and the keys must not wait. Exit code 0: wss, 1: ws, else no. */
static void try_start(void) {
    char pin[200];
    snprintf(pin, sizeof(pin), "%s/tv-%s.pin", s_data, s_live.host);
    s_live.try_end_ms = plg_mono_ms() + TRY_MS;
    s_live.pid = fork();
    if (s_live.pid != 0) return;
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    for (int fd = 3; fd < 256; fd++) close(fd); /* not the plugin's connections */
    int null = s_live.told ? open("/dev/null", O_WRONLY) : -1, there = 0;
    if (null >= 0) dup2(null, STDOUT_FILENO);
    char known[80] = ""; /* a TV with a pinned key has wss: the client key does not go over ws without the user */
    plg_read_file(pin, known, sizeof(known));
    for (int ws = 0; ws < (known[0] ? 1 : 2); ws++) {
        int port = ws ? LG_PORT_WS : LG_PORT_WSS, fd = plg_tcp_connect(s_live.host, port, TRY_CONNECT_MS);
        if (fd < 0) continue;
        close(fd);
        there = 1;
        ws_t w = { .fd = -1 };
        tls_conn_t *t = ws ? NULL : tmp_alloc(sizeof(*t));
        if (!ws && !t) _exit(2);
        if (ws_connect(&w, s_live.host, port, "/", t, pin, TRY_MS) == 0) _exit(ws);
    }
    _exit(there ? 3 : 2);
}

/* Keeps the connection, called from the main loop */
static void live_step(void) {
    if (!s_live.host[0]) return;
    if ((s_live.sub || s_live.opened) && s_ws.fd < 0) tv_close();
    uint64_t now = plg_mono_ms();
    if (s_live.doubt_ms && now - s_live.doubt_ms >= DOUBT_MS) live_set(PW_UNKNOWN);
    if (s_live.empty_ms && now - s_live.empty_ms >= APP_EMPTY_MS) {
        app_clear();
        s_live.dirty |= s_live.power == PW_ON;
    }

    if (s_ws.fd >= 0 && live_is(s_tv.host)) {
        try_stop();
        if (!s_live.sub) return; /* the registration is on its way, or the TV shows its prompt for the user */
        if (s_live.ping_ms && s_ws.last_rx_ms >= s_live.ping_ms) {
            if (now - s_live.ping_ms >= LATE_MS) s_live.resume_ms = now + RESUME_MS;
            s_live.ping_ms = 0;
        }
        if (s_live.ping_ms && now - s_live.ping_ms >= PONG_MS) {
            printf("[-] " ID ": %s does not answer any more, connecting again\n", s_live.host);
            tv_close();
        } else if (!s_live.ping_ms && now - s_ws.last_rx_ms >= IDLE_PING_MS) {
            s_live.ping_ms = now;
            if (ws_send_frame(&s_ws, 9, "hng", 3) != 0) tv_close();
        } else if (!s_live.no_power && now - s_live.asked_ms >= (s_live.doubt_ms || s_live.power == PW_UNKNOWN ?
                                                                 ASK_AGAIN_MS : AUDIT_MS)) {
            live_ask_power("request");
            if (s_live.power == PW_ON) {
                live_ask_volume("request");
                live_ask_app("request");
            }
        }
        return;
    }
    /* pairing, or another TV has the connection */
    if (s_live.blocked || s_pair.host[0] || (s_input.host[0] && !live_is(s_input.host)) ||
        (s_live.other_ms && now - s_live.other_ms < OTHER_TV_MS)) {
        try_stop();
        return;
    }
    if (s_live.pid > 0) {
        int st = 0;
        pid_t w = waitpid(s_live.pid, &st, WNOHANG);
        if (w == 0 && now < s_live.try_end_ms) return;
        if (w == 0) try_stop();
        s_live.pid = 0;
        int got = w > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 2; /* 0 wss, 1 ws, 2 not there, 3 it refuses */
        if (got == 2) {
            if (s_live.answers) live_set(s_live.power); /* off the network again: still off */
            live_later();
            return;
        }
        if (s_live.power == PW_OFF && !s_live.doubt_ms) {
            live_doubt();
            s_live.answers = 1;
        }
        s_live.told = got == 3;
        if (got == 3) {
            live_later();
            return;
        }
        s_tv.prefer_ws = got;
        if (tv_open(s_live.host, 1) != 0) {
            live_later();
            return;
        }
        s_live.opened = 1;
        s_live.up_ms = plg_mono_ms();
        return;
    }
    if (now < s_live.next_ms) return;
    if (has_key(s_live.host)) try_start();
    if (s_live.pid <= 0) live_later(); /* not paired */
}

/* A power command was sent to host: what is known is older than it. Reported again when nothing changes. */
static void live_power_sent(const char *host, int wake) {
    if (!live_is(host)) return;
    s_live.hold_ms = plg_mono_ms() + HOLD_MS;
    s_live.dirty = 1;
    if (!wake || s_live.sub) return;
    s_live.tries = 0;
    s_live.next_ms = plg_mono_ms() + RETRY_UNIT_MS;
}

/* The same for a command that selects an input: the Hub would take the old one as its result */
static void live_input_sent(const char *host) {
    if (!live_is(host)) return;
    s_live.hold_in_ms = plg_mono_ms() + HOLD_MS;
    s_live.dirty = 1;
}

static void inv_device(const char *dev, const char *cfg) {
    static int said;
    char v[16], id[64], host[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return; /* the Hub refuses its state */
    if (!cfg[0]) cfg = dev;
    plg_json_str(dev, "id", id, sizeof(id));
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host));
    if (!s_new || !id[0] || !host[0] || s_new->n == MAX_DEVS) return;
    if (s_new->n && !plg_streq(s_new->host, host)) {
        if (!said) printf("[-] " ID ": the state of one TV is reported, %s, not of %s\n", s_new->host, host);
        said = 1;
        return;
    }
    for (int i = 0; i < s_new->n; i++) if (strcmp(s_new->dev[i].id, id) == 0) return; /* refused with the whole report */
    snprintf(s_new->host, sizeof(s_new->host), "%s", host);
    hdev_t *d = &s_new->dev[s_new->n++];
    snprintf(d->id, sizeof(d->id), "%s", id);
    const char *name, *cmd;
    for (; d->n_in < MAX_INPUTS && (name = inv_input(s_inv, d->n_in, &cmd)); d->n_in++) {
        snprintf(d->in[d->n_in].name, sizeof(d->in[0].name), "%s", name);
        d->in[d->n_in].by_name = !input_command(cmd);
        app_of_command(cmd, d->in[d->n_in].app, sizeof(d->in[0].app));
    }
}

/* The whole list was read: it replaces the devices known until now */
static void inv_done(void) {
    if (!s_new) return;
    if (s_new->n == s_live.n_id && strcmp(s_new->host, s_live.host) == 0 &&
        (!s_live.n_id || !memcmp(s_new->dev, s_live.dev, (size_t)s_live.n_id * sizeof(*s_live.dev)))) {
        tmp_free(s_new, sizeof(*s_new)); s_new = NULL;
        return;
    }
    hdev_t *next = s_new->n ? malloc((size_t)s_new->n * sizeof(*s_live.dev)) : NULL;
    if (s_new->n && !next) { tmp_free(s_new, sizeof(*s_new)); s_new = NULL; return; }
    if (next) memcpy(next, s_new->dev, (size_t)s_new->n * sizeof(*s_live.dev));
    if (strcmp(s_new->host, s_live.host) != 0) {
        try_stop();
        unsigned conn = s_live.conn;
        uint64_t reported = s_live.reported_ms;
        free(s_live.dev);
        memset(&s_live, 0, sizeof(s_live));
        s_live.conn = conn;
        s_live.reported_ms = reported;
        s_live.power = PW_UNKNOWN;
        s_live.vol = -1;
        s_live.muted = -1;
        s_live.sound_output[0] = '\0';
        s_live.doubt_ms = plg_mono_ms(); /* not "unknown" at once: the TV is asked now */
        snprintf(s_live.host, sizeof(s_live.host), "%s", s_new->host);
        if (s_ws.fd >= 0 && s_tv.registered && live_is(s_tv.host)) live_subscribe();
    } else {
        free(s_live.dev);
    }
    s_live.empty = !s_new->n;
    s_live.n_id = s_new->n;
    s_live.dev = next;
    tmp_free(s_new, sizeof(*s_new)); s_new = NULL;
    s_live.dirty = 1;
    printf("[*] " ID ": reporting the state of %d device(s) to the Hub\n", s_live.n_id);
    if (s_live.n_id && !has_key(s_live.host)) printf("[-] " ID ": %s is not paired, its state is not known\n", s_live.host);
}

static void inv_read(void) {
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    if (!s_new) s_new = tmp_alloc(sizeof(*s_new));
    else memset(s_new, 0, sizeof(*s_new));
    if (!s_inv) s_inv = tmp_alloc(sizeof(*s_inv));
    if (!s_new || !s_inv) {
        tmp_free(s_new, sizeof(*s_new)); s_new = NULL;
        tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
        s_inv_next = plg_mono_ms() + 5000;
        return;
    }
    inv_start(s_inv);
    if (s_inv->fd >= 0 && plg_event_on("config_changed")) s_inv->next += 9 * INVENTORY_MS; /* seldom: an event can get lost */
    s_inv_next = s_inv->next;
    if (s_inv->fd < 0) { tmp_free(s_new, sizeof(*s_new)); s_new = NULL; tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL; }
}

/* When the next report is due */
static uint64_t report_at(void) {
    if (s_live.empty) return s_live.reported_ms + REPORT_GAP_MS;
    if (!s_live.n_id || s_live.doubt_ms) return UINT64_MAX;
    uint64_t at = s_live.dirty ? 0 : s_live.reported_ms + HEARTBEAT_MS;
    if (at < s_live.hold_ms) at = s_live.hold_ms;
    if (at < s_live.hold_in_ms) at = s_live.hold_in_ms;
    /* silent: it may have changed. A TV that is off does fall silent */
    if (s_live.power == PW_ON && s_live.ping_ms && plg_mono_ms() - s_live.ping_ms >= LATE_MS) return UINT64_MAX;
    if (at < s_live.resume_ms) at = s_live.resume_ms;
    if (at < s_live.vol_wait_ms) at = s_live.vol_wait_ms;
    if (at < s_live.app_wait_ms) at = s_live.app_wait_ms;
    return s_live.reported_ms && at < s_live.reported_ms + REPORT_GAP_MS ? s_live.reported_ms + REPORT_GAP_MS : at;
}

static void report(int fd) {
    int on = s_live.power == PW_ON;
    for (int i = 0; i < s_live.n_id; i++)
        hub_state_add(&(hub_state_t){ .id = s_live.dev[i].id, .available = s_live.power != PW_UNKNOWN,
                                      .power = on ? "on" : "off", .volume = on ? s_live.vol : -1,
                                      .muted = on ? s_live.muted : -1,
                                      .input = on ? input_of(&s_live.dev[i]) : NULL, .app = on ? app_shown() : NULL });
    errno = 0; /* hub_state_send() does not say whether the Hub took it */
    hub_state_send(fd, ID);
    s_live.dirty = errno != 0; /* again after REPORT_GAP_MS */
    if (!s_live.dirty) s_live.empty = 0;
    s_live.reported_ms = plg_mono_ms();
}

/* How long poll() may wait */
static int live_wait(int most) {
    uint64_t now = plg_mono_ms(), at = report_at();
    if (s_live.pid > 0 && most > 100) most = 100;
    if (s_live.host[0] && !s_live.sub && s_live.next_ms > now && s_live.next_ms < at) at = s_live.next_ms;
    if (s_live.empty_ms && s_live.empty_ms + APP_EMPTY_MS < at) at = s_live.empty_ms + APP_EMPTY_MS;
    if (at <= now) return 0;
    return at - now < (uint64_t)most ? (int)(at - now) : most;
}

typedef struct { const char *name, *value; } map_t;
/* Remote buttons (pointer socket names) */
static const map_t s_buttons[] = {
    {"Up", "UP"}, {"DirectionUp", "UP"}, {"Down", "DOWN"}, {"DirectionDown", "DOWN"}, {"Left", "LEFT"},
    {"DirectionLeft", "LEFT"}, {"Right", "RIGHT"}, {"DirectionRight", "RIGHT"}, {"Select", "ENTER"},
    {"OK", "ENTER"}, {"Enter", "ENTER"}, {"Back", "BACK"}, {"Return", "BACK"}, {"Exit", "EXIT"},
    {"Home", "HOME"}, {"Menu", "MENU"}, {"QuickSettings", "QMENU"}, {"Settings", "QMENU"}, {"Info", "INFO"},
    {"Guide", "GUIDE"}, {"Captions", "CC"}, {"Subtitles", "CC"}, {"VolumeUp", "VOLUMEUP"},
    {"VolumeDown", "VOLUMEDOWN"}, {"VolumeMute", "MUTE"}, {"Mute", "MUTE"}, {"ChannelUp", "CHANNELUP"},
    {"ChannelDown", "CHANNELDOWN"}, {"Play", "PLAY"}, {"Pause", "PAUSE"}, {"Stop", "STOP"},
    {"FastForward", "FASTFORWARD"}, {"Fwd", "FASTFORWARD"}, {"Rewind", "REWIND"}, {"Rev", "REWIND"},
    {"Record", "RECORD"}, {"Red", "RED"}, {"Green", "GREEN"}, {"Yellow", "YELLOW"}, {"Blue", "BLUE"},
    {"Input", "INPUT_HUB"}, {"Netflix", "NETFLIX"}, {"Amazon", "AMAZON"}, {"AspectRatio", "ASPECT_RATIO"},
    {"AudioDescription", "AD"}, {"Live", "LIVE_ZOOM"}, {"Recent", "RECENT"}, {"ScreenRemote", "SCREEN_REMOTE"},
    {"0", "0"}, {"1", "1"}, {"2", "2"}, {"3", "3"}, {"4", "4"}, {"5", "5"}, {"6", "6"}, {"7", "7"},
    {"8", "8"}, {"9", "9"}, {"Asterisk", "ASTERISK"}, {"Dash", "DASH"}, {NULL, NULL}
};
/* webOS app ids */
static const map_t s_apps[] = {
    {"youtube", "youtube.leanback.v4"}, {"netflix", "netflix"}, {"prime", "amazon"}, {"primevideo", "amazon"},
    {"disney", "com.disney.disneyplus-prod"}, {"disney+", "com.disney.disneyplus-prod"},
    {"spotify", "spotify-beehive"}, {"plex", "cdp-30"}, {"appletv", "com.apple.appletv"},
    {"livetv", "com.webos.app.livetv"}, {"browser", "com.webos.app.browser"}, {"hdmi1", "com.webos.app.hdmi1"},
    {"hdmi2", "com.webos.app.hdmi2"}, {"hdmi3", "com.webos.app.hdmi3"}, {"hdmi4", "com.webos.app.hdmi4"},
    {NULL, NULL}
};

static const char *lookup(const map_t *m, const char *name) {
    for (; m->name; m++) if (plg_streq(m->name, name)) return m->value;
    return NULL;
}

/* The webOS app id for the name in an app: command, or that name itself */
static const char *app_id(const char *name) {
    const char *id = lookup(s_apps, name);
    return id ? id : name;
}

/* A button name as webOS spells it (capitals, digits, '_'): sent as written */
static int is_raw_button(const char *s) {
    if (!*s) return 0;
    for (; *s; s++) if (!((*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_')) return 0;
    return 1;
}

/* Held buttons the TV should repeat: sent again on each repeat. Others act once. */
static int repeats(const char *b) {
    return !strcmp(b, "UP") || !strcmp(b, "DOWN") || !strcmp(b, "LEFT") || !strcmp(b, "RIGHT") ||
           !strcmp(b, "VOLUMEUP") || !strcmp(b, "VOLUMEDOWN") || !strcmp(b, "CHANNELUP") ||
           !strcmp(b, "CHANNELDOWN") || !strcmp(b, "FASTFORWARD") || !strcmp(b, "REWIND");
}

static void handle_setup(int fd, const char *buf) {
    char req_id[64], action[64];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    if (plg_streq(action, "get_config")) {
        plg_setup_reply(fd, req_id, 1, NULL,
                        "{\"message\":\"Enter TV address to inspect live status (power, volume, mute, sound output, inputs) or prepare device settings.\"}");
        return;
    }
    char params_buf[1024];
    int has_params = 0;
    if (plg_setup_params(buf)) {
        if (plg_setup_params_copy(buf, params_buf, sizeof(params_buf)) != 0) {
            plg_setup_reply(fd, req_id, 0, "Invalid setup params", NULL);
            return;
        }
        has_params = 1;
    }
    char host[64] = "", mac[32] = "";
    if (has_params) {
        plg_json_str(params_buf, "host", host, sizeof(host));
        plg_json_str(params_buf, "mac", mac, sizeof(mac));
    }
    if (!host[0]) snprintf(host, sizeof(host), "%s", s_live.host);
    int is_live = host[0] && live_is(host);
    if (plg_streq(action, "list_inputs")) {
        if (host[0] && !plg_host_name_ok(host)) {
            plg_setup_reply(fd, req_id, 0, "Invalid hostname or IP address", NULL);
            return;
        }
        char list[512] = "";
        size_t pos = 0;
        if (is_live) {
            for (int i = 0; i < 4; i++) {
                if (s_live.port_app[i][0]) {
                    int w = snprintf(list + pos, sizeof(list) - pos, "%sHDMI %d: %s",
                                     pos ? "; " : "", i + 1, s_live.port_app[i]);
                    if (w > 0 && (size_t)w < sizeof(list) - pos) pos += (size_t)w;
                }
            }
        }
        char *msg = tmp_alloc(600), *esc = tmp_alloc(3624), *data = tmp_alloc(3968);
        if (!msg || !esc || !data) {
            tmp_free(msg, 600);
            tmp_free(esc, 3624);
            tmp_free(data, 3968);
            plg_setup_reply(fd, req_id, 0, "Out of memory", NULL);
            return;
        }
        snprintf(msg, 600, pos ? "External inputs: %s" :
                 "No external input list cached for this TV (connect and pair with the TV while it is on).", list);
        plg_json_escape(msg, esc, 3624);
        int dn = snprintf(data, 3968, "{\"message\":\"%s\"}", esc);
        int rc = (dn > 0 && dn < 3968) ? plg_setup_reply(fd, req_id, 1, NULL, data) : -1;
        tmp_free(msg, 600);
        tmp_free(esc, 3624);
        tmp_free(data, 3968);
        if (rc != 0) plg_setup_reply(fd, req_id, 0, "setup reply too large", NULL);
        return;
    }
    if (plg_streq(action, "status") || plg_streq(action, "apply_config")) {
        int is_apply = plg_streq(action, "apply_config");
        if (is_apply && !host[0]) {
            plg_setup_reply(fd, req_id, 0, "Hostname or IP address is required", NULL);
            return;
        }
        if (host[0] && !plg_host_name_ok(host)) {
            plg_setup_reply(fd, req_id, 0, "Invalid hostname or IP address", NULL);
            return;
        }
        char use_mac[18] = "";
        unsigned char mac_raw[6];
        if (mac[0]) {
            if (wol_parse_mac(mac, mac_raw) != 0) {
                plg_setup_reply(fd, req_id, 0, "Invalid MAC address", NULL);
                return;
            }
            wol_format_mac(mac_raw, use_mac);
        } else if (host[0]) {
            char learned_mac[32] = "", mpath[256];
            snprintf(mpath, sizeof(mpath), "%s/mac-%s", s_data, host);
            plg_read_file(mpath, learned_mac, sizeof(learned_mac));
            if (learned_mac[0] && wol_parse_mac(learned_mac, mac_raw) == 0)
                wol_format_mac(mac_raw, use_mac);
        }
        int paired = host[0] ? has_key(host) : 0;
        char *msg = tmp_alloc(512), *msg_esc = tmp_alloc(3088), *data = tmp_alloc(4592);
        if (!msg || !msg_esc || !data) {
            tmp_free(msg, 512);
            tmp_free(msg_esc, 3088);
            tmp_free(data, 4592);
            plg_setup_reply(fd, req_id, 0, "Out of memory", NULL);
            return;
        }
        char h_esc[384];
        snprintf(msg, 512, "Paired: %s; live: %s; power: %s, vol: %d, muted: %d, soundOutput: %s, app: %s",
                 paired ? "yes" : "no",
                 is_live ? (s_live.sub ? "connected" : "disconnected") : "not monitored",
                 is_live ? (s_live.power == PW_ON ? "on" : s_live.power == PW_OFF ? "off" : "unknown") : "unknown",
                 is_live ? s_live.vol : -1,
                 is_live ? s_live.muted : -1,
                 (is_live && s_live.sound_output[0]) ? s_live.sound_output : "-",
                 (is_live && s_live.app[0]) ? s_live.app : "-");
        plg_json_escape(msg, msg_esc, 3088);
        plg_json_escape(host, h_esc, sizeof(h_esc));
        int dn;
        if (is_apply) {
            dn = snprintf(data, 4592,
                          "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"mac\":\"%s\"},"
                          "\"device_config\":{\"host\":\"%s\"%s%s%s}}",
                          msg_esc, h_esc, use_mac, h_esc,
                          use_mac[0] ? ",\"mac\":\"" : "", use_mac[0] ? use_mac : "", use_mac[0] ? "\"" : "");
        } else {
            dn = snprintf(data, 4592,
                          "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"mac\":\"%s\"}}",
                          msg_esc, h_esc, use_mac);
        }
        int rc = (dn > 0 && dn < 4592) ? plg_setup_reply(fd, req_id, 1, NULL, data) : -1;
        tmp_free(msg, 512);
        tmp_free(msg_esc, 3088);
        tmp_free(data, 4592);
        if (rc != 0) plg_setup_reply(fd, req_id, 0, "setup reply too large", NULL);
        return;
    }
    plg_setup_reply(fd, req_id, 0, "unknown setup action", NULL);
}

static void handle(int fd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) { /* first: an event is never a command */
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            s_inv_next = 0;
        } else if (strcmp(event, "command_sent") == 0) {
            char dev_id[64] = "", pwr[16], inp[64];
            plg_json_str(buf, "device", dev_id, sizeof(dev_id));
            int match_dev = 0, match_link = 0;
            for (int i = 0; i < s_live.n_id; i++) {
                if (dev_id[0] && plg_streq(dev_id, s_live.dev[i].id)) match_dev = 1;
                if (plg_json_has(buf, "linkedTo", s_live.dev[i].id)) match_link = 1;
            }
            plg_json_str(buf, "power", pwr, sizeof(pwr));
            plg_json_str(buf, "input", inp, sizeof(inp));
            if (pwr[0] && (match_dev || match_link)) {
                if (s_live.sub) live_ask_power("request");
                else if (plg_streq(pwr, "on") && s_live.host[0]) {
                    s_live.tries = 0;
                    s_live.next_ms = plg_mono_ms() + RETRY_UNIT_MS;
                }
            }
            if (inp[0] && match_dev && s_live.sub) live_ask_app("request");
        }
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(fd, buf);
        return;
    }
    if (plg_streq(m.action, "start_pair")) {
        struct in_addr a;
        if (plg_resolve_ipv4(m.host, &a) != 0) {
            plg_status(ID, 0, "start_pair", "error", "Enter the TV's address (IPv4 or a host name the Hub can resolve)", "");
            return;
        }
        long t = plg_json_int(buf, "timeout_s", 45);
        input_cancel();
        snprintf(s_pair.host, sizeof(s_pair.host), "%s", m.host);
        s_pair.until_ms = plg_mono_ms() + (uint64_t)(t > 5 ? t - 2 : 3) * 1000;
        tv_close();
        if (tv_connect(m.host) != 0 && s_ws.fd < 0) pair_end(0, "The TV does not answer: turn it on and check the address");
        return;
    }
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        plg_reply(fd, &m, 0, "missing host");
        return;
    }
    if (s_live.host[0]) s_live.other_ms = live_is(m.host) ? 0 : plg_mono_ms();
    const char *cmd = m.command;
    char payload[600], esc[512];

    const char *b = lookup(s_buttons, cmd);
    if (!b && is_raw_button(cmd)) b = cmd;
    if (b) {
        if (m.is_release || (m.is_repeat && !repeats(b))) return;
        /* someone is using the TV: stop insisting on an input. Volume does not say that. */
        if (strcmp(b, "VOLUMEUP") && strcmp(b, "VOLUMEDOWN") && strcmp(b, "MUTE")) input_cancel();
        int ok = button(m.host, b) == 0;
        if (!ok) printf("[-] " ID ": button %s not sent to %s\n", b, m.host);
        plg_reply(fd, &m, ok, ok ? NULL : "button command failed");
        return;
    }
    if (!plg_once(&m)) return; /* everything below acts once per button */
    if (plg_streq(cmd, "Disconnect") || plg_streq(cmd, "PowerOff") || plg_streq(cmd, "PowerToggle") ||
        plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:") || plg_prefix(cmd, "channel:"))
        input_cancel();

    if (plg_streq(cmd, "Disconnect")) {
        if (s_ws.fd >= 0) printf("[*] " ID ": disconnected from %s\n", s_tv.host);
        tv_close();
        plg_reply(fd, &m, 1, NULL);
    } else if (plg_streq(cmd, "Connect")) {
        int ok = tv_connect(m.host) == 0;
        if (!ok) printf("[-] " ID ": Connect to %s failed\n", m.host);
        plg_reply(fd, &m, ok, ok ? NULL : "Connect failed");
    } else if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "WakeOnLan") || plg_streq(cmd, "PowerToggle")) {
        char mac[32];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        int toggle = plg_streq(cmd, "PowerToggle");
        int st = POWER_STANDBY; /* off the network, or WakeOnLan: the magic packet */
        if (!plg_streq(cmd, "WakeOnLan") && tv_connect(m.host) == 0) {
            st = power_state(m.host);
            /* a TV that cannot say: on when toggled, its screen off for PowerOn (as before) */
            if (st == POWER_UNKNOWN) st = toggle ? POWER_ON : POWER_SCREEN_OFF;
            if (st == POWER_NO_ANSWER) { /* the magic packet: it does nothing to a TV that is on. Never turnOff */
                printf("[-] " ID ": %s does not tell its power state, connecting again\n", m.host);
                tv_close();
            }
        }
        if (st == POWER_ON) {
            int ok = !toggle || request(m.host, "system/turnOff", NULL) == 0;
            if (!ok) printf("[-] " ID ": %s does not answer\n", m.host);
            plg_reply(fd, &m, ok, ok ? NULL : "TV did not answer");
        } else if (st == POWER_SCREEN_OFF) {
            int ok = request(m.host, "com.webos.service.tvpower/power/turnOnScreen", NULL) == 0;
            plg_reply(fd, &m, ok, ok ? NULL : "TV did not answer");
        } else if (wol_wake(s_data, m.host, mac, "", 0) != 0) {
            printf("[-] " ID ": %s is off and its MAC is not known: set the MAC Address, or turn the TV on once "
                   "while the plugin runs\n", m.host);
            plg_reply(fd, &m, 0, "no MAC address known for Wake-on-LAN");
        } else {
            plg_reply(fd, &m, 1, NULL);
        }
        live_power_sent(m.host, 1);
    } else if (plg_streq(cmd, "PowerOff")) {
        int ok = request(m.host, "system/turnOff", NULL) == 0;
        if (!ok) printf("[-] " ID ": %s does not answer\n", m.host);
        plg_reply(fd, &m, ok, ok ? NULL : "TV did not answer");
        live_power_sent(m.host, 0);
    } else if (plg_streq(cmd, "Volume")) {
        snprintf(payload, sizeof(payload), "{\"volume\":%ld}", m.value < 0 ? 0 : m.value > 100 ? 100 : m.value);
        int ok = request(m.host, "audio/setVolume", payload) == 0;
        plg_reply(fd, &m, ok, ok ? NULL : "volume command failed");
    } else if (plg_prefix(cmd, "HDMI")) {
        const char *n = cmd + 4;
        while (*n == ' ' || *n == '_') n++;
        input_want(m.host, *n >= '1' && *n <= '9' ? *n - '0' : 1);
        /* Reply confirms queueing: input_step() retries asynchronously up to INPUT_TIMEOUT_MS. */
        plg_reply(fd, &m, 1, NULL);
        live_input_sent(m.host);
    } else if (plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:")) {
        const char *app = strchr(cmd, ':') + 1;
        plg_json_escape(app_id(app), esc, sizeof(esc));
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\"}", esc);
        int ok = request(m.host, "system.launcher/launch", payload) == 0;
        if (!ok) printf("[-] " ID ": app '%s' not launched\n", app);
        plg_reply(fd, &m, ok, ok ? NULL : "app launch failed");
        live_input_sent(m.host);
    } else if (plg_prefix(cmd, "text:")) {
        plg_json_escape(cmd + 5, esc, sizeof(esc));
        snprintf(payload, sizeof(payload), "{\"text\":\"%s\",\"replace\":0}", esc);
        int ok = request(m.host, "com.webos.service.ime/insertText", payload) == 0;
        plg_reply(fd, &m, ok, ok ? NULL : "text command failed");
    } else if (plg_prefix(cmd, "channel:")) {
        plg_json_escape(cmd + 8, esc, sizeof(esc));
        snprintf(payload, sizeof(payload), "{\"channelNumber\":\"%s\"}", esc);
        int ok = request(m.host, "tv/openChannel", payload) == 0;
        plg_reply(fd, &m, ok, ok ? NULL : "channel command failed");
    } else if (plg_prefix(cmd, "toast:")) {
        plg_json_escape(cmd + 6, esc, sizeof(esc));
        snprintf(payload, sizeof(payload), "{\"message\":\"%s\"}", esc);
        int ok = request(m.host, "system.notifications/createToast", payload) == 0;
        plg_reply(fd, &m, ok, ok ? NULL : "toast command failed");
    } else if (plg_prefix(cmd, "ssap:")) {
        /* ssap:<uri> [<JSON payload>], e.g. ssap:audio/setVolume {"volume":12} */
        char uri[256];
        const char *p = cmd + 5;
        while (*p == '/') p++;
        size_t ul = strcspn(p, " ");
        snprintf(uri, sizeof(uri), "%.*s", (int)(ul < sizeof(uri) ? ul : sizeof(uri) - 1), p);
        int ok = request(m.host, uri, p[ul] ? p + ul + 1 : NULL) == 0;
        plg_reply(fd, &m, ok, ok ? NULL : "ssap request failed");
    } else {
        printf("[-] " ID ": unknown command '%s'\n", cmd);
        plg_reply(fd, &m, 0, "unknown command");
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_data = plg_data_dir(ID);
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    int reports = hub && hub[0];
    s_live.power = PW_UNKNOWN;
    s_live.vol = -1;
    s_live.muted = -1;
    char buf[4096];
    while (plg_running) {
        if (reports && plg_mono_ms() >= s_inv_next && (!s_inv || s_inv->fd < 0 || !s_inv_next)) inv_read();
        struct pollfd pfd[4] = { { .fd = fd, .events = POLLIN }, { .fd = s_ws.fd, .events = POLLIN },
                                 { .fd = s_pws.fd, .events = POLLIN },
                                 { .fd = s_inv ? s_inv->fd : -1, .events = s_inv && s_inv->sent ? POLLIN : POLLOUT } };
        int pending = ws_pending(&s_ws) || ws_pending(&s_pws);
        int pr = pending ? 1 : poll(pfd, 4, live_wait(s_pair.host[0] || s_input.host[0] ? 100 : 1000));
        if (pr < 0 && errno != EINTR) break;
        if (s_ws.fd >= 0 && (ws_pending(&s_ws) || (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))) pump(&s_ws, 0, 1);
        if (s_pws.fd >= 0 && (ws_pending(&s_pws) || (pfd[2].revents & (POLLIN | POLLHUP | POLLERR)))) pump(&s_pws, 0, 1);
        if (s_pair.host[0] && plg_mono_ms() > s_pair.until_ms) pair_end(0, "No answer on the TV: choose Accept when it asks, then pair again");
        if (pr > 0 && (pfd[0].revents & POLLIN) && plg_recv(fd, buf, sizeof(buf), 0) > 0) handle(fd, buf);
        input_step();
        register_step();
        if (s_inv && s_inv->fd >= 0) {
            if (inv_step(s_inv, pr > 0 ? pfd[3].revents : 0, inv_device)) inv_done();
            if (s_inv->fd < 0) {
                if (s_inv_next) s_inv_next = s_inv->next;
                tmp_free(s_new, sizeof(*s_new)); s_new = NULL;
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
            }
        }
        live_step();
        if (reports && plg_mono_ms() >= report_at()) report(fd);
    }
    try_stop();
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    tmp_free(s_inv, sizeof(*s_inv));
    tmp_free(s_new, sizeof(*s_new));
    free(s_live.dev);
    tv_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
