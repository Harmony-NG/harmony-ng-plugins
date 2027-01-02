/* Kodi: sends the keys, and reports what Kodi does to the Hub, over the JSON-RPC WebSocket every Kodi has
 * (TCP 9090).
 *
 * Only standard Kodi JSON-RPC: nothing here depends on the box, its chip, its maker or the system Kodi
 * runs on. HTTP and Bluetooth are the Hub's own, for a device that has them (the Kodi template).
 *
 * - A notification only says that something changed: what is reported is always read back.
 * - power is "on" (connected, and everything was read), "off" (Kodi said that it shuts the system down, see
 *   "Shutdown" below) or unknown: a box that is only silent can be off, asleep, or cut off from the network. */
#include <net/route.h>
#include "plugin.h"
#include "events.h"
#include "ws.h"
#include "lookup.h"
#include "hub_devices.h"

#define ID "kodi"

/* Every time the plugin works with, in ms. Design values for any Kodi, not settings: change one for a
 * reason that holds for Kodi in general, not for what a single box does. The tests set shorter ones. */
#ifndef CONNECT_MS
#define CONNECT_MS 3000       /* the TCP connection, and then the WebSocket handshake */
#endif
#define IO_MS 2000            /* the rest of a message that has begun */
#ifndef GRACE_MS
#define GRACE_MS 15000        /* the connection dropped without a word: the last state holds this long */
#endif
#ifndef LEAVING_MS
#define LEAVING_MS 10000      /* Kodi said that it quits, restarts or sleeps: connect again after this */
#endif
#ifndef BACK_MS
#define BACK_MS 10000         /* it was off and answers again: "off" until Kodi is read, but no longer than this */
#endif
#ifndef SHUTDOWN_MS
#define SHUTDOWN_MS 10000     /* Kodi shuts the system down: "off" at once, and checked after this */
#endif
#ifndef CHECK_MS
#define CHECK_MS 3000         /* that check: the box and the router get this long to answer, */
#endif
#define CHECK_PING_MS 700     /* and are asked this often */
#ifndef RECHECK_MS
#define RECHECK_MS 5000       /* the box still answers: it may be slow, so check again after this, */
#endif
#ifndef SLOW_MS
#define SLOW_MS 60000         /* until this long after Kodi said it: then the shutdown has failed */
#endif
#ifndef SILENT_MS
#define SILENT_MS 20000       /* nothing heard for this long: ask for a sign of life, */
#endif
#ifndef PONG_MS
#define PONG_MS 5000          /* which has to come within this time */
#endif
#ifndef ANSWER_MS
#define ANSWER_MS 10000       /* the answer to a question about the state */
#endif
#ifndef STABLE_MS
#define STABLE_MS 30000       /* a connection that lasted this long worked: the next retry is soon again */
#endif
#ifndef RETRY_MS
#define RETRY_MS 1000, 2000, 5000 /* between tries, the last one from then on */
#endif
#ifndef EAGER_MS
#define EAGER_MS 1000         /* instead, while Kodi may be starting: its port refuses, or the Hub just sent PowerOn, */
#endif
#ifndef EAGER_FOR_MS
#define EAGER_FOR_MS 60000    /* but no longer than this */
#endif
#ifndef STOP_MS
#define STOP_MS 1000          /* after a stop: the next track may follow */
#endif
#ifndef STARTING_MS
#define STARTING_MS 5000      /* after a play: without a player it is not idle yet */
#endif
#ifndef LOADING_MS
#define LOADING_MS 60000      /* after a play, until Kodi says that it runs: no position, but no longer than this */
#endif
#define SAME_MS 1000          /* Kodi 19 can say that it runs just before it says that it plays */
#define HEARD_MS 1500         /* after a volume or mute key's answer: until then its change has to show */
#define SAVER_MS 3000         /* a video that starts this soon after the screensaver can be the screensaver's */
#define AGAIN_MS 300          /* between two looks for a player that is starting, or that vanished */
#define SOON_MS 100           /* after any other change */
#define SETTLE_MS 150         /* all was read: a change that overtook the answers shows up within this time */
#ifndef READ_PLAYER_MS
#define READ_PLAYER_MS 60000  /* read everything again: with a player (a radio's title changes unannounced), */
#endif
#ifndef READ_IDLE_MS
#define READ_IDLE_MS 300000   /* without one, */
#endif
#ifndef READ_WIND_MS
#define READ_WIND_MS 5000     /* and while it winds */
#endif
#ifndef REPORT_MS
#define REPORT_MS 2000        /* at most one report in this time: the Hub refuses a second one within 1 s */
#endif
#ifndef REPORT_SOON_MS
#define REPORT_SOON_MS 1100   /* the same for a shutdown, and for the volume after a volume key */
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000    /* a report at least this often: the Hub wants one every 30 s */
#endif
#ifndef PAIR_MS
#define PAIR_MS 9000          /* the Check connection button */
#endif
#define REFRESH_MS 4000       /* the Refresh command: the Hub waits 5 s for its reply */
#ifndef JOB_MS
#define JOB_MS 3000           /* a key: from its press to Kodi's answer, also when it has to connect first */
#endif
#define SCROLL_MS 50           /* a held arrow: between two messages. Kodi counts at most 50 ms of a hold for each */
#define SCROLL_FILM_MS 150    /* the same while a video plays, where each one can be a jump in it */
#define SCROLL_END_MS 600     /* a hold ends this long after the Hub's last word of it: a release can be lost */
#define GUEST_MS 3600000      /* a device that is not in the plugin's list stays this long after its last key */
#define JUMP_S 2              /* a position this far off is news, in seconds */
#define MAX_DEVS 16
#define MAX_JOBS 32
#define MAX_TRIES 3           /* reads in a row that failed, before a longer wait */

enum { ST_OFF, ST_LOOKUP, ST_TCP, ST_UPGRADE, ST_READY };
/* What is asked on a connection, in this order; one question at a time */
enum { ASK_NONE, ASK_CONFIG, ASK_CAN, ASK_APP, ASK_PLAYERS, ASK_ITEM, ASK_PLAYER, ASK_SETTLE, ASK_PING };
enum { P_NONE, P_PICTURE, P_AUDIO, P_VIDEO }; /* the order that counts when several play */

enum { BY_UNSEEN, BY_KODI, BY_OTHER }; /* who a volume or mute key works on, see "Volume" below */

/* What plays started right after the screensaver. _SAID: that is in the log. MAYBE: it played already when this connection
 * began, or started right then, so nothing tells */
enum { SAVER_NO, SAVER_YES, SAVER_SAID, SAVER_MAYBE, SAVER_MAYBE_SAID };

enum { DOWN_NO, DOWN_WAIT, DOWN_CHECK, DOWN_KEPT, DOWN_BACK }; /* "off" is reported in all but the first */

typedef struct {
    int player, speed, volume, muted; /* speed 0: paused */
    char title[HUB_MEDIA_TEXT + 1], artist[HUB_MEDIA_TEXT + 1], album[HUB_MEDIA_TEXT + 1];
    long elapsed, duration;           /* seconds, -1 not known */
    uint64_t at;                      /* when elapsed was true */
    int bare;                         /* an item that Kodi knows nothing of but its file name */
    int unsure;                       /* it can be a screensaver's: what plays is not known */
} snap_t;

typedef struct {
    char id[64], host[64];
    int port, report;
} cfg_t;

typedef struct {
    cfg_t c;
    lookup_t look;
    ws_t ws;                          /* ws.fd: also while it connects */
    int st, retry;
    uint64_t until, up_at, retry_at;  /* until: the deadline of ST_TCP and ST_UPGRADE */
    uint64_t refused_at, eager_until; /* since when every try was refused, 0: the last one was not; after a PowerOn */
    char hdr[13], tail[4];            /* the handshake's answer: its first and its last characters */
    size_t hdr_len;
    int ask, msg, playerid;           /* msg: the id of the answer that counts, others are old */
    uint64_t ask_until;
    int again;                        /* changed during a read: 1 read once more, 2 this one is worth nothing */
    int tries;
    uint64_t read_at, play_at;        /* the next read; a play was announced, 0 none */
    uint64_t load_at, av_at;          /* a play whose OnAVStart has not come, 0 none; when the last one came */
    uint64_t behind;                  /* since when no read got through, 0: the last one did */
    snap_t next, now;                 /* being read; the one that is reported, when */
    int shown;                        /* it is known */
    uint64_t hold;                    /* the connection dropped: now counts until then, 0: no limit */
    uint64_t stay;                    /* Kodi said that it goes: no connection before this */
    int vol_by, mute_by;              /* BY_* */
    int key_wait, key_vol;            /* keys on trial: 1 volume, 2 mute, 0 none; the volume before, -1 not known */
    uint64_t key_at;                  /* when that ends, 0: not answered yet */
    uint64_t saver_at;                /* the screensaver started, or can have, 0: not, or too long ago to matter */
    int saver, saver_next;            /* SAVER_*: of what plays; of what starts soon after saver_at */
    int scroll, scroll_msg;           /* the arrow that is down: its place in s_key + 1, 0 none; its message on the way */
    uint64_t scroll_from, scroll_to;  /* since when it is down; held until then, 0: not held, or not yet */
    uint64_t scroll_at, scroll_sent;  /* the next message, the last one */
    int vol_key;                      /* the volume key that is down: its place in s_key + 1, 0 none */
    int can;                          /* canshutdown, as this connection's Kodi said */
    int down, net;                    /* DOWN_*; net: the router answered in this check */
    unsigned gen;                     /* the number of this shutdown: an answer to an older check never fits */
    uint64_t down_at, ping_at;        /* the end of DOWN_WAIT, DOWN_CHECK or DOWN_BACK; the next question */
    uint64_t down_limit;              /* a box that still answers then is not shutting down */
    int slow;                         /* it answered in a check of this shutdown */
    struct in_addr down_ip, gw;       /* the box that shuts down, and the router */
    uint64_t guest;                   /* not in the plugin's list: when the last key came, else 0 */
    char why[200], version[24];       /* what went wrong last; Kodi's version */
    int said;                         /* why is in the log */
} dev_t_;

/* A key on its way to Kodi. msg: the id of its question, 0 while there is no connection */
typedef struct {
    char id[32], dev[64], host[64];
    int port, key, msg;
    int step;                         /* of a held volume key, not its press */
    uint64_t sent, until;
} job_t;

static dev_t_ s_dev[MAX_DEVS];
static int s_ndev;
static const int s_retry[] = {RETRY_MS};
static int s_msg;                     /* the last message id, over all connections: an old answer never fits */
static char s_in[65536];
static int s_sock = -1;
static int s_dirty, s_media = -1;     /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_reported, s_media_next, s_pair_until;
static int s_pair_list;               /* the button waits for the device list */
static plg_msg_t s_held;              /* a Refresh that waits for its read */
static uint64_t s_held_until;
static int s_held_read;
static job_t s_job[MAX_JOBS];         /* oldest first */
static int s_njob;
static uint64_t s_soon;               /* until then a change is reported after REPORT_SOON_MS */
static int s_list_again;              /* read the device list (again), also when a read is under way */
static int s_ping = -1;               /* open during a check */
static unsigned s_gen;

static void pair_end(int ok, const char *msg) {
    if (!s_pair_until) return;
    s_pair_until = 0;
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", msg, "");
}

static void held_end(int ok, const char *why) {
    if (!s_held_until) return;
    s_held_until = 0;
    plg_reply(s_sock, &s_held, ok, why);
}

/* ---- JSON ---- */

/* Where key of the object at obj starts (its quote), among the object's own keys only. NULL when missing. */
static const char *top(const char *obj, const char *key) {
    size_t kl = strlen(key);
    int depth = 0, is_key = 0;
    for (const char *p = obj; p && *p; p++) {
        if (*p == '"') {
            const char *q = p + 1;
            while (*q && *q != '"') q += *q == '\\' && q[1] ? 2 : 1;
            if (!*q) return NULL;
            if (is_key && depth == 1 && (size_t)(q - p - 1) == kl && memcmp(p + 1, key, kl) == 0) return p;
            is_key = 0;
            p = q;
        } else if (*p == '{' || *p == '[') {
            depth++;
            is_key = *p == '{';
        } else if (*p == '}' || *p == ']') {
            if (--depth <= 0) return NULL;
        } else if (*p == ',') {
            is_key = 1; /* wrong in an array, but that is deeper than 1 */
        }
    }
    return NULL;
}

/* The value of key: its first character, NULL when missing */
static const char *val(const char *obj, const char *key) {
    const char *p = top(obj, key);
    if (!p) return NULL;
    p += strlen(key) + 2;
    while (*p == ' ' || *p == ':') p++;
    return p;
}

static const char *val_of(const char *obj, const char *key, char open) {
    const char *p = val(obj, key);
    return p && *p == open ? p : NULL;
}

static int num(const char *obj, const char *key, long *out) {
    const char *p = val(obj, key);
    char *end;
    if (!p) return 0;
    *out = strtol(p, &end, 10);
    return end != p;
}

static int is_true(const char *obj, const char *key) {
    const char *p = val(obj, key);
    return p && strncmp(p, "true", 4) == 0;
}

/* The text of key as the Hub takes it, empty when it has none. Kodi gives artists as a list: all of them. */
static void text(const char *obj, const char *key, char out[HUB_MEDIA_TEXT + 1]) {
    char raw[1024] = "", all[1024] = "";
    const char *p = val(obj, key);
    if (p && *p == '"') {
        plg_json_str(top(obj, key), key, all, sizeof(all));
    } else if (p && *p == '[') {
        size_t n = 0;
        for (p++; *p && *p != ']'; p++) {
            if (*p != '"') {
                if (*p == '{' || *p == '[') break; /* no list of texts */
                continue;
            }
            const char *q = p + 1;
            while (*q && *q != '"') q += *q == '\\' && q[1] ? 2 : 1;
            char one[1100];
            int l = snprintf(one, sizeof(one), "\"x\":%.*s\"", (int)(q - p), p);
            if (!*q || l < 0 || (size_t)l >= sizeof(one)) break;
            plg_json_str(one, "x", raw, sizeof(raw));
            if (raw[0]) n += (size_t)snprintf(all + n, sizeof(all) - n, "%s%s", n ? ", " : "", raw);
            if (n >= sizeof(all)) break;
            p = q;
        }
    }
    hub_media_text(all, out, HUB_MEDIA_TEXT + 1);
}

/* {"hours", "minutes", "seconds", "milliseconds"} in seconds, -1 when it is none */
static long seconds(const char *obj, const char *key) {
    const char *t = val_of(obj, key, '{');
    long h, m, s;
    if (!t || !num(t, "hours", &h) || !num(t, "minutes", &m) || !num(t, "seconds", &s)) return -1;
    if (h < 0 || h > 500000 || m < 0 || m > 59 || s < 0 || s > 59) return -1;
    return h * 3600 + m * 60 + s;
}

/* ---- Keys ---- */

static void sooner(int *timeout, uint64_t at, uint64_t now) {
    int left = at <= now ? 0 : at - now > 60000 ? 60000 : (int)(at - now);
    if (*timeout < 0 || left < *timeout) *timeout = left;
}

/* The commands of devices/kodi.json, with the same methods and parameters (test_fake_kodi.py compares them) */
static const struct { const char *name, *method, *params; } s_key[] = {
#define BUTTON(b) "Input.ButtonEvent", "{\"button\":\"" b "\",\"keymap\":\"R1\"}"
#define ACTION(a) "Input.ExecuteAction", "{\"action\":\"" a "\"}"
    {"DirectionUp", BUTTON("up")},
    {"DirectionDown", BUTTON("down")},
    {"DirectionLeft", BUTTON("left")},
    {"DirectionRight", BUTTON("right")},
    {"Select", BUTTON("select")},
    {"Back", BUTTON("back")},
    {"Home", "Input.Home", NULL},
    {"Info", "Input.Info", NULL},
    {"Menu", "Input.ContextMenu", NULL},
    {"PlayPause", ACTION("playpause")},
    {"Stop", ACTION("stop")},
    {"NextTrack", ACTION("skipnext")},
    {"PreviousTrack", ACTION("skipprevious")},
    {"FastForward", ACTION("fastforward")},
    {"Rewind", ACTION("rewind")},
    {"Subtitles", ACTION("showsubtitles")},
    {"OSD", ACTION("osd")},
    {"Fullscreen", ACTION("fullscreen")},
    {"VolumeUp", "Application.SetVolume", "{\"volume\":\"increment\"}"},
    {"VolumeDown", "Application.SetVolume", "{\"volume\":\"decrement\"}"},
    {"Mute", "Application.SetMute", "{\"mute\":\"toggle\"}"},
    {"UpdateLibrary", "VideoLibrary.Scan", NULL},
};

#define SCROLL_KEYS 4 /* the arrows, the first ones */

static int key_find(const char *name) {
    for (int i = 0; i < (int)(sizeof(s_key) / sizeof(s_key[0])); i++) if (plg_streq(s_key[i].name, name)) return i;
    return -1;
}

/* 1: a volume key, 2: mute, 0: another one */
static int key_sound(int key) {
    const char *m = s_key[key].method;
    return strcmp(m, "Application.SetVolume") == 0 ? 1 : strcmp(m, "Application.SetMute") == 0 ? 2 : 0;
}

static void job_end(int i, int ok, const char *why) {
    plg_msg_t m = {.value = 0};
    memcpy(m.id, s_job[i].id, sizeof(m.id));
    if (ok && key_sound(s_job[i].key)) s_soon = plg_mono_ms() + REPORT_MS;
    memmove(&s_job[i], &s_job[i + 1], (size_t)(--s_njob - i) * sizeof(s_job[0]));
    plg_reply(s_sock, &m, ok, why);
}

static int job_of(const job_t *j, const cfg_t *c) {
    return strcmp(j->dev, c->id) == 0 && strcmp(j->host, c->host) == 0 && j->port == c->port;
}

/* The connection is gone: a key that was sent may have worked, so none is sent again */
static void jobs_fail(const cfg_t *c, const char *why) {
    for (int i = s_njob - 1; i >= 0; i--) if (job_of(&s_job[i], c)) job_end(i, 0, why);
}

/* ---- What is known of a Kodi ---- */

static long position(const snap_t *s) {
    if (s->elapsed < 0) return -1;
    long pos = s->elapsed + (long)((int64_t)(plg_mono_ms() - s->at) * s->speed / 1000);
    if (s->duration >= 0 && pos > s->duration) pos = s->duration;
    return pos < 0 ? 0 : pos;
}

/* Nothing is known any more, now */
static void forget(dev_t_ *d) {
    if (d->shown) s_dirty = 1;
    d->shown = 0;
    d->hold = 0;
}

static void show(dev_t_ *d) {
    const snap_t *a = &d->now, *b = &d->next;
    long jump = position(b) - position(a);
    if (!d->shown || a->player != b->player || a->speed != b->speed || a->unsure != b->unsure || a->volume != b->volume || a->muted != b->muted ||
        strcmp(a->title, b->title) != 0 || strcmp(a->artist, b->artist) != 0 || strcmp(a->album, b->album) != 0 ||
        a->duration != b->duration || (a->elapsed < 0) != (b->elapsed < 0) || jump > JUMP_S || jump < -JUMP_S ||
        (b->speed != 0 && b->speed != 1)) /* winding: the Hub counts on at normal speed */
        s_dirty = 1;
    d->now = d->next;
    d->shown = 1;
    d->hold = 0;
    d->behind = 0;
    d->tries = 0;
    if (d->down) s_soon = plg_mono_ms() + REPORT_MS;
    d->down = DOWN_NO;
}

/* ---- Volume ----
 * Kodi can pass the volume and mute keys on, over HDMI-CEC to a soundbar or receiver, and with passthrough audio a
 * volume key does nothing. Its own volume then stays as it is, mostly 100, and its mute only counts the keys: neither
 * is what is heard. Kodi says OnVolumeChanged for every key it handles itself, also one at the limit (19 to 22). So a
 * key after which nothing is heard, and nothing moved, worked on something else: both are unknown until a key does
 * work on Kodi. At 100 they are unknown until then too: nothing tells whether that is Kodi's own choice. */

static int volume_known(const dev_t_ *d) {
    return d->vol_by == BY_KODI || (d->vol_by == BY_UNSEEN && d->now.volume != 100);
}

static int mute_known(const dev_t_ *d) {
    return d->mute_by == BY_KODI || (d->mute_by == BY_UNSEEN && volume_known(d));
}

static void key_judge(dev_t_ *d, int by) {
    int vol = d->vol_by, mute = d->mute_by;
    if (by == BY_OTHER || d->key_wait & 1) d->vol_by = by; /* Kodi can mute passthrough audio: no proof for the volume */
    d->mute_by = by;
    d->key_wait = 0;
    d->key_at = 0;
    if (vol == d->vol_by && mute == d->mute_by) return;
    s_dirty = 1;
    printf("[*] " ID ": %s:%d: the volume or mute key worked on %s\n", d->c.host, d->c.port,
           by == BY_KODI ? "Kodi itself" : "something else: volume and mute are unknown");
}

/* ---- Connection ---- */

static void scroll_end(dev_t_ *d) {
    d->scroll = d->scroll_msg = 0;
    d->scroll_to = 0;
}

static void off(dev_t_ *d) {
    ws_close(&d->ws);
    d->st = ST_OFF;
    d->ask = ASK_NONE;
    d->msg = d->again = d->tries = 0;
    d->play_at = d->read_at = d->key_at = d->saver_at = d->load_at = d->av_at = 0;
    d->key_wait = d->saver = d->saver_next = 0;
    d->vol_key = 0;
    scroll_end(d);
}

/* The connection is gone, or there is none, and Kodi did not say why */
static void lost_by(dev_t_ *d, const char *why, int refused) {
    uint64_t now = plg_mono_ms();
    int was = d->st == ST_READY;
    if (strcmp(d->why, why) != 0) d->said = 0;
    snprintf(d->why, sizeof(d->why), "%s", why);
    if (!d->said || was) printf("[-] " ID ": %s:%d: %s\n", d->c.host, d->c.port, why); /* not at every try */
    d->said = 1;
    if (was && now - d->up_at >= STABLE_MS) d->retry = 0;
    off(d);
    if (!refused) d->refused_at = 0;
    else if (!d->refused_at) d->refused_at = now;
    int eager = now < d->eager_until || (refused && now - d->refused_at < EAGER_FOR_MS);
    d->retry_at = now + (uint64_t)(eager ? EAGER_MS : s_retry[d->retry]);
    if (d->retry + 1 < (int)(sizeof(s_retry) / sizeof(s_retry[0]))) d->retry++;
    if (was && d->shown && !d->hold) d->hold = now + GRACE_MS;
    jobs_fail(&d->c, d->why);
}

static void lost(dev_t_ *d, const char *why) {
    lost_by(d, why, 0);
}

/* ---- Shutdown ----
 * Kodi says that it shuts the system down (exit code 64) before that happens, and nothing tells that it did.
 * When the system can shut down at all (canshutdown), it is reported as off at once. After SHUTDOWN_MS that is
 * checked. When the box still answers it can be slow: it is checked again every RECHECK_MS, and is unknown when it
 * still answers after SLOW_MS. When the router does not answer, the silence says nothing: unknown.
 * Whatever answers at the box's address later makes it unknown too, until Kodi was read again.
 * A guess, not a proof: a firewall that drops everything, or a cable pulled out meanwhile, look like off. */

/* The router's address from the kernel's list of routes, 0.0.0.0 when there is none */
PLG_FN struct in_addr gateway(const char *path) {
    struct in_addr ip = {0};
    char line[256];
    unsigned dst, gw, flags, mask;
    FILE *f = fopen(path, "r");
    while (f && !ip.s_addr && fgets(line, sizeof(line), f)) /* the header line has no numbers */
        if (sscanf(line, "%*s %x %x %x %*d %*d %*d %x", &dst, &gw, &flags, &mask) == 4 && !dst && !mask &&
            (flags & RTF_GATEWAY)) ip.s_addr = gw;
    if (f) fclose(f);
    return ip;
}

PLG_FN int ping_open(void) {
    int fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP);
    return fd >= 0 ? fd : socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_ICMP); /* not root: not on the Hub */
}
#ifndef GATEWAY /* a test puts its own here */
#define GATEWAY() gateway("/proc/net/route")
#define PING_OPEN ping_open
#define PING_PORT 0
#endif

static const uint8_t s_mark[4] = {'k', 'o', 'd', 'i'};

/* An echo request: the answer brings the mark and the number back */
static void ping(struct in_addr ip, unsigned gen) {
    uint8_t p[16] = {8};
    uint32_t sum = 0;
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(PING_PORT);
    to.sin_addr = ip;
    memcpy(p + 8, s_mark, 4);
    for (int i = 0; i < 4; i++) p[12 + i] = (uint8_t)(gen >> (24 - 8 * i));
    for (int i = 0; i < 16; i += 2) sum += (uint32_t)(p[i] << 8 | p[i + 1]);
    sum = ~((sum & 0xFFFF) + (sum >> 16));
    p[2] = (uint8_t)(sum >> 8);
    p[3] = (uint8_t)sum;
    if (s_ping >= 0 && ip.s_addr) sendto(s_ping, p, sizeof(p), MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&to, sizeof(to));
}

/* The next answer: 1 and who sent it to which number, 0 when it is something else, -1 when there is none */
static int ping_answer(struct in_addr *from, unsigned *gen) {
    uint8_t b[256], *p = b;
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    ssize_t n = recvfrom(s_ping, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr *)&sin, &len);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? -1 : 0; /* else an error for an earlier request */
    if (n > 20 && p[0] >> 4 == 4) { /* a raw socket gives the IP header too */
        int h = (p[0] & 15) * 4;
        p += h;
        n -= h;
    }
    if (n < 16 || p[0] != 0 || memcmp(p + 8, s_mark, 4) != 0) return 0;
    *from = sin.sin_addr;
    *gen = (unsigned)p[12] << 24 | (unsigned)p[13] << 16 | (unsigned)p[14] << 8 | p[15];
    return 1;
}

static void down_begin(dev_t_ *d) {
    uint64_t now = plg_mono_ms();
    d->down = DOWN_WAIT;
    d->gen = ++s_gen;
    d->down_at = now + SHUTDOWN_MS;
    d->down_limit = now + SLOW_MS;
    d->slow = 0;
    d->down_ip = d->look.ip;
    s_dirty = 1;
    s_soon = now + REPORT_MS;
    printf("[*] " ID ": %s:%d: shuts the system down: off (%u)\n", d->c.host, d->c.port, d->gen);
}

/* It is not known to be off after all */
static void down_end(dev_t_ *d, const char *why) {
    if (!d->down) return;
    d->down = DOWN_NO;
    s_dirty = 1;
    s_soon = plg_mono_ms() + REPORT_MS;
    printf("[*] " ID ": %s:%d: no longer taken as off (%u): %s\n", d->c.host, d->c.port, d->gen, why);
}

/* The box answers while it should go down */
static void down_runs(dev_t_ *d, const char *why) {
    uint64_t now = plg_mono_ms();
    if (now >= d->down_limit) {
        down_end(d, why);
    } else if (d->down == DOWN_CHECK) {
        d->down = DOWN_WAIT;
        d->down_at = now + RECHECK_MS < d->down_limit ? now + RECHECK_MS : d->down_limit;
        if (!d->slow) printf("[*] " ID ": %s:%d: still on its way down (%u): %s\n", d->c.host, d->c.port, d->gen, why);
        d->slow = 1;
    }
}

static void pings_read(void) {
    struct in_addr from;
    unsigned gen;
    int r;
    for (int i = 0; i < 64 && (r = ping_answer(&from, &gen)) >= 0; i++) {
        for (int k = 0; r && k < s_ndev; k++) {
            dev_t_ *d = &s_dev[k];
            if (d->down != DOWN_CHECK || d->gen != gen) continue;
            if (from.s_addr == d->down_ip.s_addr) down_runs(d, "the box still answers");
            else if (from.s_addr == d->gw.s_addr) d->net = 1;
        }
    }
}

static void down_work(dev_t_ *d, uint64_t now) {
    if (d->down == DOWN_BACK && now >= d->down_at) down_end(d, "the box runs, but Kodi was not read in time");
    if (d->down == DOWN_WAIT && now >= d->down_at) {
        if (s_ping < 0) s_ping = PING_OPEN();
        d->down = DOWN_CHECK;
        d->down_at = now + CHECK_MS;
        d->ping_at = now;
        d->net = 0;
        d->gw = GATEWAY();
    }
    if (d->down != DOWN_CHECK) return;
    if (now >= d->down_at) {
        if (!d->net) {
            down_end(d, "the router does not answer either, so the silence says nothing");
            return;
        }
        d->down = DOWN_KEPT;
        printf("[*] " ID ": %s:%d: silent, and the network works: stays off (%u)\n", d->c.host, d->c.port, d->gen);
    } else if (now >= d->ping_at) {
        ping(d->down_ip, d->gen);
        ping(d->gw, d->gen);
        d->ping_at = now + CHECK_PING_MS;
    }
}

/* Kodi said that it goes: nothing is known from now on. A box on its way down may still take a connection. */
static void leaves(dev_t_ *d, const char *method, const char *data) {
    long code = -1;
    int down = num(data, "exitcode", &code) && code == 64 && d->can && strcmp(method, "System.OnQuit") == 0;
    if (code >= 0) printf("[*] " ID ": %s:%d: %s, exit code %ld\n", d->c.host, d->c.port, method, code);
    else printf("[*] " ID ": %s:%d: %s\n", d->c.host, d->c.port, method);
    if (!down) down_end(d, "Kodi runs, and goes");
    off(d);
    forget(d);
    snprintf(d->why, sizeof(d->why), down ? "Kodi is shutting the system down" : "Kodi has quit, restarted or gone to sleep");
    d->said = 1;
    d->retry = 0;
    d->refused_at = d->eager_until = 0;
    d->stay = d->retry_at = plg_mono_ms() + (down ? SHUTDOWN_MS : LEAVING_MS);
    jobs_fail(&d->c, d->why);
    if (down) down_begin(d);
}

/* Connects without waiting: a box that does not answer must not hold up the others */
static void tcp_start(dev_t_ *d) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)d->c.port);
    sin.sin_addr = d->look.ip;
    d->ws = (ws_t){.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    if (d->ws.fd < 0) {
        lost(d, "no socket");
        return;
    }
    int one = 1;
    setsockopt(d->ws.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(d->ws.fd, F_SETFL, fcntl(d->ws.fd, F_GETFL, 0) | O_NONBLOCK);
    d->st = ST_TCP;
    d->until = plg_mono_ms() + CONNECT_MS;
    if (connect(d->ws.fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) {
        lookup_doubt(&d->look);
        lost(d, "The Hub cannot reach this address");
    }
}

static void tcp_done(dev_t_ *d) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(d->ws.fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) err = errno;
    /* connected or refused: something is running there */
    int runs = !err || err == ECONNREFUSED;
    if (runs && d->down == DOWN_KEPT) { /* it starts, and Kodi mostly follows soon: no "unknown" for that long */
        d->down = DOWN_BACK;
        d->down_at = plg_mono_ms() + BACK_MS;
        printf("[*] " ID ": %s:%d: was off (%u), and %s a connection\n", d->c.host, d->c.port, d->gen, err ? "refuses" : "takes");
    } else if (runs && d->down != DOWN_BACK) {
        down_runs(d, err ? "the box refuses the connection, so it runs" : "the box takes a connection");
    }
    if (err) {
        lookup_doubt(&d->look);
        lost_by(d, err == ECONNREFUSED ? "The port is closed: Kodi does not run, or does not allow remote control from applications on other systems"
                                       : "The Hub cannot reach this address", err == ECONNREFUSED);
        return;
    }
    unsigned char nonce[16];
    char key[32], req[300];
    plg_random(nonce, sizeof(nonce));
    plg_base64(nonce, sizeof(nonce), key, sizeof(key));
    int n = snprintf(req, sizeof(req), "GET /jsonrpc HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", d->c.host, d->c.port, key);
    if (n <= 0 || (size_t)n >= sizeof(req) || plg_send_all(d->ws.fd, req, (size_t)n) != 0) { /* fits the empty buffer */
        lost(d, "The connection closed at once");
        return;
    }
    d->st = ST_UPGRADE;
    d->until = plg_mono_ms() + CONNECT_MS;
    d->hdr_len = 0;
    memset(d->hdr, 0, sizeof(d->hdr));
}

/* Asks Kodi something: only the answer with this id counts from now on */
static void ask(dev_t_ *d, int what, const char *method, const char *params) {
    char req[600];
    d->ask = what;
    d->msg = ++s_msg;
    d->ask_until = plg_mono_ms() + (what == ASK_PING ? PONG_MS : ANSWER_MS);
    snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\",\"params\":%s}", d->msg, method, params);
    if (ws_send_text(&d->ws, req) != 0) lost(d, "Kodi closed the connection");
}

/* The answer's headers, up to the blank line: messages may follow at once */
static void upgrade_step(dev_t_ *d) {
    char c;
    ssize_t n;
    while ((n = recv(d->ws.fd, &c, 1, 0)) == 1) {
        if (d->hdr_len < sizeof(d->hdr) - 1) d->hdr[d->hdr_len] = c;
        memmove(d->tail, d->tail + 1, 3);
        d->tail[3] = c;
        if (++d->hdr_len >= 4 && memcmp(d->tail, "\r\n\r\n", 4) == 0) break;
        if (d->hdr_len > 4096) break;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n != 1 || d->hdr_len > 4096 || strncmp(d->hdr, "HTTP/1.1 101", 12) != 0) {
        lost(d, "This port is not Kodi's WebSocket (9090 by default; 8080 is its web server)");
        return;
    }
    struct timeval tv = {.tv_sec = IO_MS / 1000, .tv_usec = (IO_MS % 1000) * 1000};
    fcntl(d->ws.fd, F_SETFL, fcntl(d->ws.fd, F_GETFL, 0) & ~O_NONBLOCK);
    setsockopt(d->ws.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(d->ws.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    d->st = ST_READY;
    d->up_at = d->ws.last_rx_ms = d->behind = plg_mono_ms();
    d->said = d->can = 0;
    d->saver_at = d->up_at; /* Kodi does not repeat what it said before */
    d->saver = d->saver_next = SAVER_MAYBE;
    if (d->vol_by == BY_KODI) d->vol_by = BY_UNSEEN; /* a soundbar can be there since */
    if (d->mute_by == BY_KODI) d->mute_by = BY_UNSEEN;
    /* Each one named: Kodi takes a missing "Application" from "Other" */
    ask(d, ASK_CONFIG, "JSONRPC.SetConfiguration",
        "{\"notifications\":{\"Player\":true,\"Application\":true,\"System\":true,\"Playlist\":false,\"GUI\":true,"
        "\"AudioLibrary\":false,\"VideoLibrary\":false,\"Input\":false,\"Other\":false}}");
}

/* ---- Reading Kodi's state ---- */

static void read_start(dev_t_ *d) {
    d->again = 0;
    d->read_at = 0;
    memset(&d->next, 0, sizeof(d->next));
    d->next.elapsed = d->next.duration = -1;
    ask(d, ASK_APP, "Application.GetProperties", "{\"properties\":[\"volume\",\"muted\",\"version\"]}");
}

static void read_in(dev_t_ *d, int ms) {
    uint64_t at = plg_mono_ms() + (uint64_t)ms;
    if (!d->read_at || at < d->read_at) d->read_at = at;
}

/* This read is worth nothing. What was known stays, but not for ever (behind). */
static void read_drop(dev_t_ *d) {
    d->ask = ASK_NONE;
    d->msg = 0;
    if (!d->behind) d->behind = plg_mono_ms();
}

/* Kodi answered with an error or not as expected, as it does when a player ends meanwhile */
static void read_failed(dev_t_ *d) {
    read_drop(d);
    d->read_at = 0;
    read_in(d, ++d->tries % MAX_TRIES ? AGAIN_MS : 5000);
}

/* A screensaver can play videos with Kodi's own player, as any other. Only what has no title, no show, no artist and no
 * place in Kodi's library is taken for one: everything else that starts at that moment is what somebody plays. */
static void saver_check(dev_t_ *d) {
    snap_t *s = &d->next;
    int maybe = d->saver >= SAVER_MAYBE;
    if (s->player != P_VIDEO || !s->bare || (maybe && !s->speed)) { /* paused: somebody did that */
        d->saver = SAVER_NO;
        return;
    }
    if (d->saver == SAVER_YES || d->saver == SAVER_MAYBE)
        printf("[*] " ID ": %s:%d: a video of the screensaver: %s\n", d->c.host, d->c.port, maybe ? "maybe, so what plays is unknown" : "idle");
    d->saver = maybe ? SAVER_MAYBE_SAID : SAVER_SAID;
    s->unsure = maybe;
    if (!maybe) {
        s->player = P_NONE;
        s->speed = 0;
    }
    s->title[0] = s->artist[0] = s->album[0] = '\0';
    s->elapsed = s->duration = -1;
}

static void read_done(dev_t_ *d) {
    uint64_t now = plg_mono_ms();
    d->ask = ASK_NONE;
    if (d->again == 2) {
        read_drop(d);
        read_in(d, SOON_MS);
        return;
    }
    if (!d->next.player && d->play_at && now - d->play_at < STARTING_MS) { /* announced, and not there yet */
        read_drop(d);
        read_in(d, AGAIN_MS);
        return;
    }
    d->play_at = 0;
    if (d->saver && d->next.player) saver_check(d);
    if (d->key_wait & 1 && d->key_vol >= 0 && d->next.volume != d->key_vol) key_judge(d, BY_KODI);
    if (!d->shown || d->hold) printf("[*] " ID ": %s:%d: connected, Kodi %s\n", d->c.host, d->c.port, d->version);
    show(d);
    int s = d->now.speed;
    if (d->load_at && d->now.player) read_in(d, d->load_at + LOADING_MS > now ? (int)(d->load_at + LOADING_MS - now) : SOON_MS);
    read_in(d, d->again ? SOON_MS : !d->now.player ? READ_IDLE_MS : s < 0 || s > 1 ? READ_WIND_MS : READ_PLAYER_MS);
    if (s_held_until && s_held_read && strcmp(s_held.device_id, d->c.id) == 0) held_end(1, NULL);
}

static void settle(dev_t_ *d) {
    d->ask = ASK_SETTLE;
    d->msg = 0;
    d->ask_until = plg_mono_ms() + SETTLE_MS;
}

/* The player that counts: video, then audio, then pictures, paused or not. By its type: the number is the
 * playlist's, and a video can have the music's. */
static int pick_player(const char *list, int *playerid) {
    int best = P_NONE, depth = 0;
    for (const char *p = list; *p; p++) {
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
            if (!*p) break;
        } else if (*p == '{' && ++depth == 1) {
            char type[16] = "";
            long id;
            const char *t = top(p, "type");
            if (t) plg_json_str(t, "type", type, sizeof(type));
            int k = strcmp(type, "video") == 0 ? P_VIDEO : strcmp(type, "audio") == 0 ? P_AUDIO : strcmp(type, "picture") == 0 ? P_PICTURE : P_NONE;
            if (k > best && num(p, "playerid", &id)) {
                best = k;
                *playerid = (int)id;
            }
        } else if (*p == '}') {
            depth--;
        } else if (*p == ']' && depth == 0) {
            break;
        }
    }
    return best;
}

/* A label can be a file's whole address, with a password in it: that is no title */
static int is_address(const char *s) {
    return strstr(s, "://") || strchr(s, '\\') || s[0] == '/';
}

static void read_item(snap_t *s, const char *item) {
    char show_[HUB_MEDIA_TEXT + 1], channel[HUB_MEDIA_TEXT + 1], type[16] = "";
    const char *t = top(item, "type");
    if (t) plg_json_str(t, "type", type, sizeof(type));
    text(item, "title", s->title);
    text(item, "artist", s->artist);
    text(item, "album", s->album);
    text(item, "showtitle", show_);
    text(item, "channel", channel);
    long id;
    s->bare = !num(item, "id", &id) && !s->title[0] && !s->artist[0] && !show_[0] && !channel[0];
    if (strstr(s->title, "://")) s->title[0] = '\0';
    if (strcmp(type, "channel") == 0) { /* the programme on the channel, or the channel without a guide */
        if (!s->title[0]) snprintf(s->title, sizeof(s->title), "%s", channel);
        else if (strcmp(s->title, channel) != 0) snprintf(s->artist, sizeof(s->artist), "%s", channel);
    } else if (show_[0]) {
        snprintf(s->artist, sizeof(s->artist), "%s", show_);
    }
    if (!s->title[0]) {
        text(item, "label", s->title);
        if (is_address(s->title)) s->title[0] = '\0';
    }
}

static void on_answer(dev_t_ *d, const char *msg) {
    const char *r = val_of(msg, "result", '{');
    char params[200];
    long v;
    switch (d->ask) {
    case ASK_CONFIG: /* refused: then Kodi sends all its notifications, which does no harm */
        ask(d, ASK_CAN, "System.GetProperties", "{\"properties\":[\"canshutdown\"]}");
        return;
    case ASK_CAN:
        d->can = is_true(r, "canshutdown");
        printf("[*] " ID ": %s:%d: canshutdown %s\n", d->c.host, d->c.port, d->can ? "true" : val(r, "canshutdown") ? "false" : "not given");
        read_start(d);
        return;
    case ASK_PING:
        d->ask = ASK_NONE;
        return;
    case ASK_APP: {
        if (!num(r, "volume", &v) || v < 0 || v > 100 || !val(r, "muted")) break;
        d->next.volume = (int)v;
        d->next.muted = is_true(r, "muted");
        const char *ver = val_of(r, "version", '{');
        long major = 0, minor = 0;
        if (num(ver, "major", &major) && num(ver, "minor", &minor)) snprintf(d->version, sizeof(d->version), "%ld.%ld", major, minor);
        ask(d, ASK_PLAYERS, "Player.GetActivePlayers", "{}");
        return;
    }
    case ASK_PLAYERS: {
        const char *list = val_of(msg, "result", '[');
        if (!list) break;
        d->next.player = pick_player(list, &d->playerid);
        if (!d->next.player) {
            settle(d);
            return;
        }
        if (d->next.player != P_PICTURE) {
            snprintf(params, sizeof(params), "{\"playerid\":%d,\"properties\":[\"title\",\"artist\",\"album\",\"showtitle\",\"channel\"]}", d->playerid);
            ask(d, ASK_ITEM, "Player.GetItem", params);
            return;
        }
        snprintf(params, sizeof(params), "{\"playerid\":%d,\"properties\":[\"speed\"]}", d->playerid); /* pictures have no title here */
        ask(d, ASK_PLAYER, "Player.GetProperties", params);
        return;
    }
    case ASK_ITEM: {
        const char *item = val_of(r, "item", '{');
        if (!item) break;
        read_item(&d->next, item);
        snprintf(params, sizeof(params), "{\"playerid\":%d,\"properties\":[\"speed\",\"time\",\"totaltime\",\"live\"]}", d->playerid);
        ask(d, ASK_PLAYER, "Player.GetProperties", params);
        return;
    }
    case ASK_PLAYER:
        if (!num(r, "speed", &v) || v < -1000 || v > 1000) break;
        d->next.speed = (int)v;
        d->next.at = plg_mono_ms();
        if (d->load_at && d->next.at - d->load_at >= LOADING_MS) d->load_at = 0;
        /* until the new one runs Kodi gives its title with the position and the length of the one before it */
        if (d->next.player != P_PICTURE && !d->load_at && !is_true(r, "live")) { /* a TV channel has the programme's times */
            d->next.elapsed = seconds(r, "time");
            d->next.duration = seconds(r, "totaltime");
            if (d->next.duration <= 0) d->next.duration = -1; /* a stream */
        }
        settle(d);
        return;
    default:
        return;
    }
    read_failed(d);
}

/* Something changed: what it says is not used, it is read. Kodi's OnAVChange for one always says speed 1. */
static void on_notification(dev_t_ *d, const char *method, const char *msg) {
    int reading = d->ask >= ASK_APP && d->ask <= ASK_SETTLE;
    if (strcmp(method, "System.OnQuit") == 0 || strcmp(method, "System.OnRestart") == 0 || strcmp(method, "System.OnSleep") == 0) {
        leaves(d, method, val_of(val_of(msg, "params", '{'), "data", '{'));
    } else if (strcmp(method, "GUI.OnScreensaverActivated") == 0) {
        d->saver_at = plg_mono_ms();
        d->saver_next = SAVER_YES;
    } else if (strcmp(method, "Player.OnStop") == 0) { /* also between two tracks, and of one player out of two */
        if (d->saver) { /* at its end the screensaver's next one can follow */
            d->saver_at = is_true(val_of(val_of(msg, "params", '{'), "data", '{'), "end") ? plg_mono_ms() : 0;
            d->saver_next = d->saver >= SAVER_MAYBE ? SAVER_MAYBE : SAVER_YES;
        }
        d->saver = SAVER_NO;
        d->play_at = d->load_at = 0;
        if (reading) read_drop(d);
        d->read_at = 0;
        read_in(d, STOP_MS);
    } else if (plg_prefix(method, "Player.")) {
        int starts = strcmp(method, "Player.OnPlay") == 0 || strcmp(method, "Player.OnAVStart") == 0;
        int whole = starts || strcmp(method, "Player.OnPause") == 0 || strcmp(method, "Player.OnResume") == 0;
        if (starts) d->play_at = plg_mono_ms();
        if (strcmp(method, "Player.OnAVStart") == 0) {
            d->av_at = plg_mono_ms();
            d->load_at = 0;
        }
        if (strcmp(method, "Player.OnPlay") == 0) {
            if (!d->av_at || plg_mono_ms() - d->av_at >= SAME_MS) d->load_at = plg_mono_ms();
            d->saver = d->saver_at && plg_mono_ms() - d->saver_at < SAVER_MS ? d->saver_next : SAVER_NO;
            d->saver_at = 0;
        } else if (d->saver >= SAVER_MAYBE && (strcmp(method, "Player.OnPause") == 0 || strcmp(method, "Player.OnResume") == 0)) {
            d->saver = SAVER_NO; /* somebody is there */
        }
        if (reading) d->again = whole ? 2 : d->again ? d->again : 1;
        else read_in(d, SOON_MS);
    } else if (strcmp(method, "Application.OnVolumeChanged") == 0 || strcmp(method, "System.OnWake") == 0) {
        if (method[0] == 'A' && d->key_wait) key_judge(d, BY_KODI);
        if (reading) d->again = d->again ? d->again : 1;
        else read_in(d, SOON_MS);
    }
}

static void on_message(dev_t_ *d, const char *msg) {
    char v[64] = "";
    long id;
    const char *m = top(msg, "method");
    if (m) {
        plg_json_str(m, "method", v, sizeof(v));
        on_notification(d, v, msg);
    } else if (num(msg, "id", &id) && d->msg && id == d->msg) {
        d->msg = 0;
        on_answer(d, msg);
    } else if (num(msg, "id", &id) && d->scroll_msg && id == d->scroll_msg) {
        d->scroll_msg = 0;
    } else if (num(msg, "id", &id)) {
        for (int i = 0; i < s_njob; i++) {
            if (!s_job[i].msg || s_job[i].msg != id) continue;
            const char *e = val_of(msg, "error", '{'), *t = top(e, "message");
            if (t) plg_json_str(t, "message", v, sizeof(v));
            if (key_sound(s_job[i].key)) { /* read, whether Kodi tells of a change or not */
                if (e) d->key_wait = 0;
                if (d->key_wait) d->key_at = plg_mono_ms() + HEARD_MS;
                if (d->ask >= ASK_APP && d->ask <= ASK_SETTLE) d->again = d->again ? d->again : 1;
                else read_in(d, SOON_MS);
            }
            job_end(i, !e, !e ? NULL : v[0] ? v : "Kodi refused it");
            return;
        }
    }
}

/* Sends the keys that wait for this connection, in their order: Kodi takes several at once, one after the other */
static void jobs_send(dev_t_ *d) {
    for (int i = 0; i < s_njob && d->st == ST_READY; i++) {
        job_t *j = &s_job[i];
        char req[300];
        if (j->msg || !job_of(j, &d->c)) continue;
        j->msg = ++s_msg;
        j->sent = plg_mono_ms();
        d->saver_at = 0; /* somebody is there: what starts now is no screensaver */
        if (d->saver >= SAVER_MAYBE) { /* and what plays is none either, if it is still there after this key */
            d->saver = SAVER_NO;
            read_in(d, STOP_MS);
        }
        if (key_sound(j->key)) {
            if (!d->key_wait) d->key_vol = d->shown ? d->now.volume : -1;
            d->key_wait |= key_sound(j->key);
            d->key_at = 0;
        }
        const char *params = s_key[j->key].params;
        snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\"%s%s}", j->msg, s_key[j->key].method,
                 params ? ",\"params\":" : "", params ? params : "");
        if (ws_send_text(&d->ws, req) != 0) lost(d, "Kodi closed the connection"); /* ends its jobs */
    }
}

/* A held arrow. Kodi has to be told how long it is down, again and again: its lists then scroll by themselves, faster
 * and faster, as with a remote of its own (GUIBaseContainer.cpp, 19 to 22). One message at a time, and none while its
 * press is on the way: nothing is left to scroll after the release. While a video plays, or nothing is known, single
 * steps: each can be a jump in the film. */
static void scroll_work(dev_t_ *d, int *timeout) {
    static const char *const arrow[] = {"up", "down", "left", "right"}; /* the first of s_key */
    uint64_t now = plg_mono_ms();
    if (!d->scroll || !d->scroll_to) return;
    if (now >= d->scroll_to) { /* not heard of any more; its next word goes on with it */
        d->scroll_to = 0;
        return;
    }
    sooner(timeout, d->scroll_to, now);
    for (int i = 0; i < s_njob; i++) if (job_of(&s_job[i], &d->c)) return;
    if (d->scroll_msg) {
        if (now - d->scroll_sent >= JOB_MS) scroll_end(d);
        return;
    }
    if (now >= d->scroll_at) {
        char req[200], held[40] = "";
        int film = !d->shown || d->now.player == P_VIDEO;
        if (!film) snprintf(held, sizeof(held), ",\"holdtime\":%d", (int)(now - d->scroll_from));
        d->scroll_msg = ++s_msg;
        d->scroll_sent = now;
        d->scroll_at = now + (film ? SCROLL_FILM_MS : SCROLL_MS);
        snprintf(req, sizeof(req), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"Input.ButtonEvent\",\"params\":{\"button\":\"%s\",\"keymap\":\"R1\"%s}}",
                 d->scroll_msg, arrow[d->scroll - 1], held);
        if (ws_send_text(&d->ws, req) != 0) lost(d, "Kodi closed the connection");
        return;
    }
    sooner(timeout, d->scroll_at, now);
}

static void jobs_late(uint64_t now) {
    while (s_njob && now >= s_job[0].until) { /* all wait equally long */
        const job_t *j = &s_job[0];
        int n = s_njob;
        for (int i = 0; i < s_ndev; i++) { /* not a word since the key: that connection is dead */
            dev_t_ *d = &s_dev[i];
            if (job_of(j, &d->c)) d->key_wait = d->vol_key = 0; /* not answered: it proves nothing, and a hold ends */
            if (j->msg && d->st == ST_READY && job_of(j, &d->c) && d->ws.last_rx_ms < j->sent) {
                lost(d, "Kodi does not answer any more");
                break;
            }
        }
        if (s_njob == n) job_end(0, 0, j->msg ? "Kodi did not answer in time" : "no connection to Kodi");
    }
}

/* ---- The Hub's device list ---- */

static inv_t s_inv = {.fd = -1};
static cfg_t s_found[MAX_DEVS];
static int s_nfound;

static void inv_device(const char *dev, const char *cfg) {
    char v[16];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0 || s_nfound == MAX_DEVS) return;
    cfg_t *c = &s_found[s_nfound];
    memset(c, 0, sizeof(*c));
    plg_json_str(dev, "id", c->id, sizeof(c->id));
    plg_json_str(cfg, "host", c->host, sizeof(c->host));
    c->port = (int)plg_json_num(cfg, "port", 9090, 1, 65535);
    plg_json_str(dev, "stateSource", v, sizeof(v));
    c->report = strcmp(v, "plugin") == 0;
    if (c->id[0] && c->host[0]) s_nfound++;
}

static void dev_end(dev_t_ *d) {
    off(d);
    jobs_fail(&d->c, "the device was changed or removed");
    lookup_stop(&d->look);
}

static int listed(const char *id) {
    for (int i = 0; i < s_nfound; i++) if (strcmp(s_found[i].id, id) == 0) return 1;
    return 0;
}

static void inv_done(void) {
    static dev_t_ old[MAX_DEVS];
    int n = s_ndev, own = s_nfound;
    uint64_t now = plg_mono_ms();
    for (int k = 0; k < n && s_nfound < MAX_DEVS; k++)
        if (s_dev[k].guest && now - s_dev[k].guest < GUEST_MS && !listed(s_dev[k].c.id)) s_found[s_nfound++] = s_dev[k].c;
    memcpy(old, s_dev, sizeof(old));
    memset(s_dev, 0, sizeof(s_dev));
    for (int i = 0; i < s_nfound; i++) {
        dev_t_ *d = &s_dev[i];
        int k = 0;
        while (k < n && (strcmp(old[k].c.id, s_found[i].id) != 0 || strcmp(old[k].c.host, s_found[i].host) != 0 || old[k].c.port != s_found[i].port)) k++;
        if (k < n) { /* the same one: its connection stays */
            *d = old[k];
            old[k] = old[--n];
            if (d->c.report != s_found[i].report) s_dirty = 1;
        } else {
            d->ws.fd = -1;
            snprintf(d->look.host, sizeof(d->look.host), "%s", s_found[i].host);
            s_dirty = 1;
        }
        d->c = s_found[i];
        if (i < own) d->guest = 0;
        if (s_pair_until && s_pair_list && !s_list_again && d->st == ST_OFF && now >= d->stay) d->retry = 0, d->retry_at = 0;
    }
    if (n) s_dirty = 1;
    for (int k = 0; k < n; k++) dev_end(&old[k]);
    s_ndev = s_nfound;
    if (s_list_again) return; /* changed meanwhile: the next list counts for the button */
    if (s_pair_until && s_pair_list && !s_ndev) pair_end(0, "Save the device with Kodi's address first, then check again");
    s_pair_list = 0;
}

/* The button's answer: once every Kodi was read, or when the time is over */
static void pair_check(uint64_t now) {
    int bad = -1, plain = -1;
    if (!s_pair_until || s_pair_list) {
        if (s_pair_until && now >= s_pair_until) pair_end(0, "The Hub did not give its device list: try again");
        return;
    }
    for (int i = 0; i < s_ndev; i++) {
        if (!s_dev[i].shown || s_dev[i].hold) bad = i;
        if (!s_dev[i].c.report) plain = i;
    }
    char m[400];
    if (bad >= 0) {
        const dev_t_ *d = &s_dev[bad];
        if (now < s_pair_until) return;
        snprintf(m, sizeof(m), "%s:%d: %s", d->c.host, d->c.port, d->st == ST_READY ? "Kodi answers, but its state could not be read" : d->why[0] ? d->why : "no answer yet");
        pair_end(0, m);
    } else if (plain >= 0) {
        snprintf(m, sizeof(m), "Connected to Kodi %s, but the Hub does not use its state: set the device's State source to the plugin", s_dev[plain].version);
        pair_end(0, m);
    } else if (s_ndev == 1) {
        snprintf(m, sizeof(m), "Connected to Kodi %s", s_dev[0].version);
        pair_end(1, m);
    } else {
        snprintf(m, sizeof(m), "Connected to all %d Kodis", s_ndev);
        pair_end(1, m);
    }
}

/* ---- Datagrams ---- */

/* The Kodi a key is for. One that is not in the plugin's list (the plugin is not the device's first one, or
 * the list was not read yet) is added as a guest, with the address the key came with. NULL: no room, no address. */
static dev_t_ *dev_for(const plg_msg_t *m, int port) {
    dev_t_ *d = NULL;
    for (int i = 0; i < s_ndev && !d; i++) if (strcmp(s_dev[i].c.id, m->device_id) == 0) d = &s_dev[i];
    int same = d && (!m->host[0] || (strcmp(d->c.host, m->host) == 0 && d->c.port == port));
    if (d && !d->guest) {
        if (!same) s_list_again = 1; /* its address was changed just now */
        return d;
    }
    if (!same) {
        if (!m->host[0] || !m->device_id[0] || (!d && s_ndev == MAX_DEVS)) return NULL;
        if (d) dev_end(d);
        else d = &s_dev[s_ndev++];
        memset(d, 0, sizeof(*d));
        d->ws.fd = -1;
        snprintf(d->c.id, sizeof(d->c.id), "%s", m->device_id);
        snprintf(d->c.host, sizeof(d->c.host), "%s", m->host);
        snprintf(d->look.host, sizeof(d->look.host), "%s", m->host);
        d->c.port = port;
    }
    d->guest = plg_mono_ms();
    return d;
}

/* The Hub sent a command past this plugin, by infrared say. A PowerOn of a Kodi here: it may be there soon. Only
 * that: "power" is "toggle" when the Hub cannot tell where a toggle goes, and "on" also for one that it expects to
 * switch on, so the command's name has to say it too. It changes when is tried, never what is reported. */
static void power_event(const char *buf) {
    char id[64], cmd[64], power[16];
    uint64_t now = plg_mono_ms();
    plg_json_str(buf, "device", id, sizeof(id));
    plg_json_str(buf, "command", cmd, sizeof(cmd));
    plg_json_str(buf, "power", power, sizeof(power));
    if (strcmp(power, "on") != 0 || strcmp(cmd, "PowerOn") != 0) return;
    for (int i = 0; i < s_ndev; i++) {
        dev_t_ *d = &s_dev[i];
        if (strcmp(d->c.id, id) != 0 || d->st == ST_READY) continue;
        d->eager_until = now + EAGER_FOR_MS;
        if (d->st == ST_OFF) d->retry_at = now < d->stay ? d->stay : now;
    }
}

/* A volume key is let go, or another key came: a step that was not sent yet is dropped */
static void vol_end(dev_t_ *d) {
    d->vol_key = 0;
    for (int i = s_njob - 1; i >= 0; i--)
        if (s_job[i].step && !s_job[i].msg && strcmp(s_job[i].dev, d->c.id) == 0) job_end(i, 1, NULL);
}

/* A held volume key: does this word of the Hub make a step? Only while nothing else waits for this Kodi, and never
 * without a connection: no step is left to send after the release. */
static int vol_step(const dev_t_ *d, const plg_msg_t *m, int key, int port) {
    if (!m->is_repeat || m->stale || d->vol_key != key + 1 || d->st != ST_READY || s_njob == MAX_JOBS) return 0;
    if (m->host[0] && (strcmp(m->host, d->c.host) != 0 || port != d->c.port)) return 0; /* its address was changed just now */
    for (int i = 0; i < s_njob; i++) if (strcmp(s_job[i].dev, d->c.id) == 0) return 0;
    return 1;
}

static void handle(const char *buf) {
    char event[32];
    plg_msg_t m;
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_list_again = 1;
        if (strcmp(event, "command_sent") == 0) power_event(buf);
        return;
    }
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        s_pair_until = plg_mono_ms() + PAIR_MS;
        s_pair_list = s_list_again = 1;
        return;
    }
    int key = key_find(m.command), refresh = plg_streq(m.command, "Refresh");
    if (key < 0 && !refresh) {
        plg_reply(s_sock, &m, 0, "the plugin has no such command");
        return;
    }
    int port = (int)plg_json_num(buf, "port", 9090, 1, 65535), step = 0;
    if (!plg_once(&m)) { /* each press counts once, but a held arrow scrolls, and a held volume key goes on */
        for (int i = 0; i < s_ndev; i++) {
            dev_t_ *d = &s_dev[i];
            if (refresh || strcmp(d->c.id, m.device_id) != 0) continue;
            if (m.is_release && d->vol_key == key + 1) vol_end(d);
            if (vol_step(d, &m, key, port)) step = 1;
            if (d->scroll != key + 1) continue;
            if (m.is_release) scroll_end(d);
            else if (m.is_repeat && !m.stale) d->scroll_to = plg_mono_ms() + SCROLL_END_MS;
        }
        if (!step) {
            plg_reply(s_sock, &m, 1, NULL);
            return;
        }
    }
    uint64_t now = plg_mono_ms();
    dev_t_ *d = dev_for(&m, port);
    if (d && !refresh && !step) vol_end(d);
    if (!d || s_njob == MAX_JOBS || now < d->stay) {
        plg_reply(s_sock, &m, 0, !d ? "the device needs Kodi's address, or there are too many" : now < d->stay ? d->why : "too many keys at once");
        return;
    }
    if (d->st == ST_OFF) d->retry_at = 0;
    if (!refresh) { /* any other key ends a hold */
        scroll_end(d);
        if (m.is_press && key < SCROLL_KEYS) {
            d->scroll = key + 1;
            d->scroll_from = d->scroll_at = now;
        }
        if (m.is_press && key_sound(key) == 1) d->vol_key = key + 1;
    }
    if (refresh) {
        held_end(0, "asked again");
        s_held = m;
        s_held_until = now + REFRESH_MS;
        s_held_read = 0;
        return;
    }
    job_t *j = &s_job[s_njob++];
    memset(j, 0, sizeof(*j));
    memcpy(j->id, m.id, sizeof(j->id));
    memcpy(j->dev, d->c.id, sizeof(j->dev));
    memcpy(j->host, m.host[0] ? m.host : d->c.host, sizeof(j->host));
    j->port = m.host[0] ? port : d->c.port;
    j->key = key;
    j->step = step;
    j->until = now + JOB_MS;
}

/* ---- State reports ---- */

/* Every device in one report: the Hub takes one left out as unknown */
static void state_report(void) {
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        const snap_t *s = &d->now;
        if (!d->c.report) continue;
        if (d->down) {
            hub_state_add(&(hub_state_t){d->c.id, 1, "off", -1, -1, NULL, NULL});
            continue;
        }
        hub_state_t st = {d->c.id, d->shown, "on", volume_known(d) ? s->volume : -1, mute_known(d) ? s->muted : -1, s->unsure ? NULL : !s->player ? "idle" : s->speed ? "playing" : "paused", NULL};
        if (s_media != 1 || !d->shown || !s->player) {
            hub_state_add(&st); /* the Hub clears what an entry leaves out */
            continue;
        }
        size_t keep = 0; /* an entry of this plugin is less than 160 bytes and its id, escaped */
        for (int j = i + 1; j < s_ndev; j++) keep += 160 + 2 * strlen(s_dev[j].c.id);
        hub_state_add_media(&st, &(hub_media_t){s->title, s->artist, s->album, position(s), s->duration}, keep);
    }
    s_reported = plg_mono_ms();
    s_dirty = 0;
    hub_state_send(s_sock, ID);
}

/* ---- Main loop ---- */

/* What is due for one Kodi; when there is more goes to timeout */
static void dev_work(dev_t_ *d, int *timeout) {
    uint64_t now = plg_mono_ms();
    if (d->hold && now >= d->hold) forget(d);
    down_work(d, now);
    if (d->st == ST_OFF && now >= d->retry_at) d->st = ST_LOOKUP;
    if (d->st == ST_LOOKUP) {
        int r = lookup_ip(&d->look);
        if (r > 0) tcp_start(d);
        else if (r < 0) lost(d, "The Hub cannot find this name: set Kodi's IP address");
    }
    if ((d->st == ST_TCP || d->st == ST_UPGRADE) && now >= d->until) {
        int tcp = d->st == ST_TCP;
        if (tcp) lookup_doubt(&d->look);
        lost(d, tcp ? "No answer: the box is off or asleep, the address is wrong, or a firewall blocks the port"
                    : "This port does not answer as Kodi's WebSocket (9090 by default)");
    }
    if (d->st == ST_READY) {
        if (d->ask == ASK_SETTLE && now >= d->ask_until) read_done(d);
        else if (d->ask != ASK_NONE && now >= d->ask_until) lost(d, "Kodi does not answer any more");
        /* connected, and yet nothing could be read for too long: what was known is no longer true. behind can be later
         * than now: read_done() may just have set it */
        if (d->shown && !d->hold && d->behind && now >= d->behind + GRACE_MS) forget(d);
    }
    if (d->key_at && now >= d->key_at) key_judge(d, BY_OTHER);
    if (d->st == ST_READY) jobs_send(d);
    if (d->st == ST_READY) scroll_work(d, timeout);
    if (d->st == ST_READY && d->ask == ASK_NONE) {
        if (s_held_until && !s_held_read && strcmp(s_held.device_id, d->c.id) == 0) {
            s_held_read = 1;
            d->read_at = now;
        }
        if (d->read_at && now >= d->read_at) read_start(d);
        else if (now - d->ws.last_rx_ms >= SILENT_MS) ask(d, ASK_PING, "JSONRPC.Ping", "{}");
    }
    now = plg_mono_ms();
    if (d->hold) sooner(timeout, d->hold, now);
    if (d->down && d->down != DOWN_KEPT) sooner(timeout, d->down_at, now);
    if (d->down == DOWN_CHECK) sooner(timeout, d->ping_at, now);
    if (d->key_at) sooner(timeout, d->key_at, now);
    if (d->st == ST_OFF) sooner(timeout, d->retry_at, now);
    if (d->st == ST_LOOKUP) sooner(timeout, lookup_due(&d->look), now);
    if (d->st == ST_TCP || d->st == ST_UPGRADE) sooner(timeout, d->until, now);
    if (d->st == ST_READY) {
        if (d->ask != ASK_NONE) sooner(timeout, d->ask_until, now);
        else sooner(timeout, d->ws.last_rx_ms + SILENT_MS, now);
        if (d->ask == ASK_NONE && d->read_at) sooner(timeout, d->read_at, now);
        if (d->shown && !d->hold && d->behind) sooner(timeout, d->behind + GRACE_MS, now);
    }
}

static int work(int state_on) {
    static int reported_some; /* after the last device goes: one empty report */
    int timeout = -1, reports = 0, checks = 0;
    if (s_inv.fd < 0 && (s_list_again || plg_mono_ms() >= s_inv.next)) {
        s_nfound = s_list_again = 0;
        inv_start(&s_inv);
    }
    jobs_late(plg_mono_ms());
    for (int i = 0; i < s_ndev; i++) {
        dev_work(&s_dev[i], &timeout);
        reports |= s_dev[i].c.report;
        checks |= s_dev[i].down == DOWN_CHECK;
    }
    if (!checks && s_ping >= 0) {
        close(s_ping);
        s_ping = -1;
    }
    uint64_t now = plg_mono_ms();
    pair_check(now);
    if (s_held_until && now >= s_held_until) held_end(0, "no connection to Kodi");
    if (state_on && reports && s_media < 0 && now >= s_media_next) {
        s_media = hub_capability("device_state_media");
        now = plg_mono_ms();
        s_media_next = now + 5000;
        if (s_media == 1) s_dirty = 1;
    }
    if (state_on && reports && s_media < 0) sooner(&timeout, s_media_next, now); /* the Hub is starting */
    if (state_on && (reports || reported_some)) {
        uint64_t at = s_reported + (!s_dirty ? HEARTBEAT_MS : now < s_soon ? REPORT_SOON_MS : REPORT_MS);
        if (!s_reported || now >= at) {
            state_report();
            reported_some = reports;
            at = now + HEARTBEAT_MS;
        }
        sooner(&timeout, at, now);
    }
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    if (s_pair_until) sooner(&timeout, s_pair_until, now);
    if (s_held_until) sooner(&timeout, s_held_until, now);
    if (s_njob) sooner(&timeout, s_job[0].until, now);
    return timeout;
}

static void dev_read(dev_t_ *d, short revents) {
    if (d->st == ST_TCP) {
        tcp_done(d);
    } else if (d->st == ST_UPGRADE) {
        upgrade_step(d);
    } else if (d->st == ST_READY && revents) {
        int n = ws_recv(&d->ws, s_in, sizeof(s_in));
        if (n < 0) lost(d, "Kodi closed the connection");
        else if (n > 0 && n < (int)sizeof(s_in) - 1) on_message(d, s_in); /* a longer one was cut: no use */
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    static char buf[8192];
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    while (plg_running) {
        int timeout = work(hub && hub[0]);
        struct pollfd p[3 + 2 * MAX_DEVS] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT},
                                             {.fd = s_ping, .events = POLLIN}};
        int n = s_ndev;
        for (int i = 0; i < n; i++) {
            p[3 + 2 * i] = (struct pollfd){.fd = s_dev[i].ws.fd, .events = s_dev[i].st == ST_TCP ? POLLOUT : POLLIN};
            p[4 + 2 * i] = (struct pollfd){.fd = lookup_fd(&s_dev[i].look), .events = POLLIN};
        }
        if (poll(p, (nfds_t)(3 + 2 * n), timeout) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        for (int i = 0; i < n; i++) {
            if (p[3 + 2 * i].revents) dev_read(&s_dev[i], p[3 + 2 * i].revents);
            lookup_step(&s_dev[i].look, p[4 + 2 * i].revents);
        }
        if (p[2].revents) pings_read();
        if (p[0].revents & POLLIN) {
            ssize_t got;
            while ((got = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[got] = '\0';
                handle(buf);
            }
        }
        /* last: it moves the devices */
        if (p[1].fd >= 0 && inv_step(&s_inv, p[1].revents, inv_device)) inv_done();
    }
    for (int i = 0; i < s_ndev; i++) dev_end(&s_dev[i]);
    if (s_inv.fd >= 0) close(s_inv.fd);
    if (s_ping >= 0) close(s_ping);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
