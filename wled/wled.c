/* WLED plugin for Harmony-NG: power, brightness, white and colour, presets and effects of WLED
 * controllers over their own WebSocket (ws://<host>/ws), which also tells what was changed elsewhere
 * (the WLED app, a wall button, Home Assistant). No Home Assistant needed.
 *
 * One poll() loop: the Hub's datagrams, the Hub's device list, one connection per light and one
 * HTTP request at a time for a light's lists. A connection is made without waiting, so a light
 * without power never holds up the others. The log names lights by their Hub device id. */
#include "plugin.h"
#include "ws.h"
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"

#define ID "wled"
#define LIGHTS 16
#define QUEUE_LEN 8
#define SENT_LEN 16   /* a held key sends some before WLED answers the first */
#define PRESETS 250   /* WLED's highest preset id */
#define CONNECT_MS 3000
#define STATE_MS 4000 /* a new connection has to bring the light's state by then */
#ifndef FIRST_MS
#define FIRST_MS 1200 /* but one that hangs is made again after so long, once */
#endif
#ifndef SOON_MS
#define SOON_MS 1000  /* a key press tries a lost connection again, but not more often */
#endif
#ifndef STEADY_MS
#define STEADY_MS 30000
#endif
#ifndef LIST_MS
#define LIST_MS 3000
#endif
#ifndef LIST_QUIET_MS
#define LIST_QUIET_MS 1000 /* a list of which nothing comes for so long is asked for on a new connection, once */
#endif
#ifndef FLAGS_MS
#define FLAGS_MS 5000 /* flags of the effects that did not come whole are read again after so long */
#endif
#define FLAGS_WAIT_MS 1000 /* and hold up a command for another list no longer than this */
#ifndef PRESETS_MS
#define PRESETS_MS 10000 /* WLED does not say when a preset is saved: an older list is read again */
#endif
#ifndef QUIET_MS
#define QUIET_MS 2000 /* a light not heard from for so long is asked for a sign of life before a command */
#endif
#ifndef RETRY_MS
#define RETRY_MS 1000 /* then doubled up to RETRY_MAX_MS */
#endif
#ifndef RETRY_MAX_MS
#define RETRY_MAX_MS 30000
#endif
#ifndef PING_MS
#define PING_MS 10000 /* a light that said nothing for so long is asked for a sign of life */
#endif
#ifndef PING_WAIT_MS
#define PING_WAIT_MS 1200 /* WLED sends a lost packet again after 1.5 s, and after 3 s more: a new connection is sooner */
#endif
#ifndef JOB_TTL_MS
#define JOB_TTL_MS 3500 /* a command waits so long for its light, */
#endif
#ifndef REPLY_MS
#define REPLY_MS 4700   /* and has its answer by then: an activity step waits 5 s */
#endif
#ifndef AWAY_MS
#define AWAY_MS 5000 /* the Hub is told of an outage that lasts so long */
#endif
#ifndef ASK_MS
#define ASK_MS 500 /* after a command the light is asked for its state */
#endif
#ifndef CROSS_MS
#define CROSS_MS 200 /* a state that comes sooner after a command can be from before it (on_message() has more) */
#endif
#define PRESET_CROSS_MS 1500 /* WLED loads a preset from its flash, after it answered */
#ifndef HOLD_MS
#define HOLD_MS 2500 /* a command waits so long for the preset before it, */
#endif
/* so that a new connection can still tell the brightness of the preset, for a step from it */
_Static_assert(HOLD_MS >= ASK_MS + PING_WAIT_MS + 300 && HOLD_MS <= JOB_TTL_MS, "HOLD_MS");
#define AGAIN_MS 1500 /* after a change the light is asked once more, when its fade is over */
#ifndef STATE_OLD_MS
#define STATE_OLD_MS 60000 /* a quiet light is asked how it is, instead of only for a sign of life */
#endif
#ifndef IDLE_MS
#define IDLE_MS 3600000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#define REPORT_GAP_MS 1100 /* the Hub refuses a second report within 1 s */
#define GATHER_MS 150      /* lights that change together go into one report */

typedef enum { DO_ON, DO_OFF, DO_TOGGLE, DO_SET, DO_STEP, DO_COLOUR, DO_PRESET, DO_PRESET_BY, DO_EFFECT_BY } what_t;
typedef struct {
    what_t what;
    int arg;
    uint64_t at;
    int refused; /* sent, but WLED did not do it */
    char id[32], name[24]; /* of the Hub's command, for the reply and the log */
} job_t;

typedef enum { ST_OFF, ST_CONNECT, ST_UPGRADE, ST_STATE, ST_READY } state_t; /* ST_STATE: the light has yet to say how it is */
typedef struct {
    enum { LIST_NONE, LIST_WANTED, LIST_READ, LIST_FAILED } st;
    uint64_t at; /* read, or given up */
} list_t;

typedef struct {
    int used, report;
    char id[64];
    int port;
    lookup_t look; /* with the host */
    ws_t ws;
    state_t st;
    uint64_t added, pushed_at, retry_at, tried_at, up_at, gone_at;
    uint64_t deadline; /* of every state from ST_CONNECT to ST_STATE */
    int retry_ms, again; /* again: the connection before this one hung */
    const char *said; /* why there is no connection, as in the log. NULL while there is one */
    char hdr[600]; /* the answer to the upgrade */
    size_t hdr_len;
    int known, on, bri, rgb; /* as commands left it, for the next step */
    int seen_on, seen_bri, seen_rgb; /* as the light said, for the Hub. rgb: 0xRRGGBB, -1 not known */
    int preset;            /* the last one, 0 none yet */
    int seen_preset, ps;   /* as the light said, -1 none. ps: of a playlist the preset it shows */
    int colours;                /* it has red, green and blue LEDs */
    int effect, seen_effect, segment; /* of the first selected segment. None selected: of the main one, segment is its id. Else -1 */
    uint64_t told_at, preset_at, ask_at, ping_at, state_at;
    uint64_t hold; /* a preset is being loaded: other commands wait until then */
    int shown; /* available, as last reported. -1: nothing was said yet */
    list_t presets, effects;
    uint32_t has[PRESETS / 32 + 1], skip[8]; /* bits: the presets there are, the effects there are not */
    int n_effects, matrix; /* matrix: of LEDs, else a strip */
    int flags_left;        /* so often the flags of the effects are still read again, */
    uint64_t flags_at;     /* next at this time */
    job_t q[QUEUE_LEN];
    int marks, passed, need; /* marks sent to WLED, those it came to, and the one behind the last command */
    int qlen, n_sent, lost; /* lost: WLED may not have taken the sent ones, its next state shows it */
    unsigned char *part;    /* the start of a message */
    size_t n_part;
    job_t sent[SENT_LEN]; /* on their way, answered when the light says something */
} light_t;

static light_t s_l[LIGHTS];
static int s_fd, s_listed, s_dirty;
static uint64_t s_dirty_at, s_due;

static int bit(const uint32_t *m, int i) { return (int)(m[i / 32] >> (i % 32) & 1); }
static void set_bit(uint32_t *m, int i) { m[i / 32] |= (uint32_t)1 << (i % 32); }

/* The loop has to come by at this time */
static void due(uint64_t t) {
    if (t < s_due) s_due = t;
}

static void changed(void) {
    if (!s_dirty) s_dirty_at = plg_mono_ms();
    s_dirty = 1;
}

/* ---- JSON ---- */

/* The value of a key of the object at p itself, not of one inside it (a segment has "on" and "bri"
 * too, and its name is the user's). NULL when it has none, or the text ends before. */
static const char *of(const char *p, const char *key) {
    size_t n = strlen(key);
    int depth = 0;
    if (!p || *p != '{') return NULL;
    for (; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') {
            if (--depth == 0) return NULL;
        } else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
            if (depth == 1 && p[1] == ':' && (size_t)(p - s) == n && memcmp(s, key, n) == 0) return p + 2;
        }
    }
    return NULL;
}

/* The object after this one in a list, NULL at its end */
static const char *next_object(const char *p) {
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') {
            for (p++; *p && *p != '"';) p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
        } else if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && --depth == 0) return p[1] == ',' && p[2] == '{' ? p + 2 : NULL;
    }
    return NULL;
}

static int num(const char *v, int dflt) {
    return v && (*v == '-' || (*v >= '0' && *v <= '9')) ? atoi(v) : dflt;
}

/* ---- Colours ----
 * WLED has no white of its own on an RGB strip: it mixes one from a number of kelvin. The plugin mixes it
 * the same way, so that it knows a white again when WLED or Home Assistant says its colour. */

#define WARMEST 2000 /* the range of White in the manifest */
#define COLDEST 6500
#define WHITE_STEP 250
#define WHITE_OFF 8 /* so far off is a colour still that white */

/* The green and blue of a white, every 250 K. Its red is 255 */
static const unsigned char WHITES[][2] = {
    {137, 14}, {149, 45}, {159, 70}, {169, 91}, {177, 110}, {185, 126}, {193, 141},
    {199, 154}, {206, 166}, {212, 177}, {218, 187}, {223, 197}, {228, 206}, {233, 214},
    {237, 222}, {242, 230}, {246, 237}, {250, 244}, {254, 250},
};
_Static_assert(sizeof(WHITES) / sizeof(WHITES[0]) == (COLDEST - WARMEST) / WHITE_STEP + 1, "WHITES");

static int white(int kelvin) {
    int i = (kelvin - WARMEST) / WHITE_STEP, part = (kelvin - WARMEST) % WHITE_STEP, c[2];
    for (int k = 0; k < 2; k++) c[k] = WHITES[i][k] + (part ? ((WHITES[i + 1][k] - WHITES[i][k]) * part + WHITE_STEP / 2) / WHITE_STEP : 0);
    return 255 << 16 | c[0] << 8 | c[1];
}

/* A colour of the wheel, 0 to 360 degrees from red over green and blue to red again */
static int hue(int degrees) {
    int up = (degrees % 60 * 255 + 30) / 60, c[3] = {0, 0, 0}, sixth = degrees / 60 % 6;
    int full = (sixth + 1) / 2 % 3, other = (sixth % 2 ? full + 2 : full + 1) % 3;
    c[full] = 255;
    c[other] = sixth % 2 ? 255 - up : up;
    return c[0] << 16 | c[1] << 8 | c[2];
}

/* What the Hub's White and Color show for a colour, in thousandths. -1: not that one, or neither */
static void shown_as(int rgb, int *warmth, int *wheel) {
    int c[3] = {rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255}, full[3], best = 3 * WHITE_OFF + 1, max, min;
    *warmth = *wheel = -1;
    max = c[0] > c[1] ? c[0] : c[1];
    max = c[2] > max ? c[2] : max;
    min = c[0] < c[1] ? c[0] : c[1];
    min = c[2] < min ? c[2] : min;
    if (rgb <= 0) return;
    for (int i = 0; i < 3; i++) full[i] = (c[i] * 255 + max / 2) / max; /* a colour can be told darker, too */
    for (int k = WARMEST; k <= COLDEST; k += 10) {
        int w = white(k), off = 0, far = 0;
        for (int i = 0; i < 3; i++) {
            int d = abs(full[i] - (w >> (16 - 8 * i) & 255));
            off += d;
            if (d > WHITE_OFF) far = 1;
        }
        if (far || off >= best) continue;
        best = off;
        *warmth = ((k - WARMEST) * 1000 + (COLDEST - WARMEST) / 2) / (COLDEST - WARMEST);
    }
    if (*warmth >= 0 || max == min) return;
    int i = c[0] == max ? 0 : c[1] == max ? 1 : 2;
    int sixths = 2000 * i + (c[(i + 1) % 3] - c[(i + 2) % 3]) * 1000 / (max - min); /* thousandths of a sixth of the wheel */
    *wheel = (sixths < 0 ? sixths + 6000 : sixths) / 6;
}

/* ---- Lists of a light ----
 * GET /presets.json (an object, the ids are its keys), /json/eff (a list of names) and, for a light
 * that is no matrix, /json/fxdata (of each effect "<sliders>;<colours>;<palette>;<flags>;<defaults>",
 * a 2 without a 1 in its flags: shows only one colour on a strip). Read as they come: a file of presets
 * can be far larger than any buffer here. One at a time, asked for by the first command that needs it. */

static struct {
    int fd, sent, nl, depth, in_str, esc, len, id, n, done, again, renewed;
    light_t *l; /* NULL: the light went away meanwhile */
    enum { GET_PRESETS, GET_EFFECTS, GET_FLAGS } what;
    int field, flat, matrix; /* of the flags: the field, and whether a strip and a matrix are in it */
    char head[13], text[8];
    size_t head_len;
    uint64_t deadline, heard;
} s_get = {.fd = -1};

static void get_start(light_t *l, int what);

static void get_end(int ok) {
    light_t *l = s_get.l;
    int what = s_get.what;
    close(s_get.fd);
    s_get.fd = -1;
    if (!l) return;
    list_t *st = what == GET_PRESETS ? &l->presets : &l->effects;
    if (l->st != ST_READY || (st->st != LIST_WANTED && what != GET_FLAGS)) return;
    if (what == GET_EFFECTS) {
        l->n_effects = s_get.n;
        l->flags_left = 5;
    }
    /* WLED 16 often leaves out the end of the flags. A command waits: all the reads have one time limit */
    if ((what == GET_EFFECTS && ok && !l->matrix) || (what == GET_FLAGS && !ok && s_get.n && s_get.again < 4)) {
        int again = what == GET_FLAGS ? s_get.again + 1 : 0;
        uint64_t deadline = s_get.deadline;
        get_start(l, GET_FLAGS);
        s_get.again = again;
        s_get.deadline = deadline;
        return;
    }
    if (what == GET_FLAGS) {
        if (!ok && !s_get.done && l->flags_left-- > 0) l->flags_at = plg_mono_ms() + FLAGS_MS;
        ok = 1; /* without them more effects are offered than show something */
    }
    st->st = ok ? LIST_READ : LIST_FAILED;
    st->at = plg_mono_ms();
    if (!ok) printf("[-] " ID ": device %s: could not read its %s\n", l->id, what == GET_PRESETS ? "presets" : "effects");
}

static void get_char(char c) {
    if (s_get.head_len < sizeof(s_get.head) - 1) s_get.head[s_get.head_len++] = c;
    if (s_get.nl < 2) {
        if (c != '\r') s_get.nl = c == '\n' ? s_get.nl + 1 : 0;
        return;
    }
    if (s_get.in_str) {
        if (s_get.esc) s_get.esc = 0;
        else if (c == '\\') s_get.esc = 1;
        else if (c == '"') {
            s_get.in_str = 0;
            s_get.text[s_get.len] = '\0';
            if (s_get.depth != 1) return;
            if (s_get.what == GET_PRESETS) {
                s_get.id = atoi(s_get.text);
            } else if (s_get.what == GET_FLAGS) {
                if (s_get.n < s_get.l->n_effects && s_get.matrix && !s_get.flat) set_bit(s_get.l->skip, s_get.n);
                s_get.n++;
            } else if (s_get.n < 256) {
                /* a place kept free for an effect that was removed */
                if (strcmp(s_get.text, "RSVD") == 0 || strcmp(s_get.text, "-") == 0) set_bit(s_get.l->skip, s_get.n);
                s_get.n++;
            }
            return;
        }
        if (s_get.len < (int)sizeof(s_get.text) - 1) s_get.text[s_get.len++] = c;
        if (c == ';') s_get.field++;
        else if (s_get.field == 3 && c == '1') s_get.flat = 1;
        else if (s_get.field == 3 && c == '2') s_get.matrix = 1;
    } else if (c == '"') {
        s_get.in_str = 1;
        s_get.len = s_get.field = s_get.flat = s_get.matrix = 0;
        /* a preset with something in it: WLED keeps an empty 0 */
        if (s_get.what == GET_PRESETS && s_get.depth == 2 && s_get.id >= 1 && s_get.id <= PRESETS) set_bit(s_get.l->has, s_get.id);
    } else if (c == '{' || c == '[') {
        s_get.depth++;
    } else if ((c == '}' || c == ']') && --s_get.depth == 0) {
        s_get.done = 1; /* the light may leave the connection open */
    }
}

static void get_step(short revents) {
    if (s_get.fd < 0) return;
    if (plg_mono_ms() >= s_get.deadline || !s_get.l) {
        get_end(0);
        return;
    }
    if (!revents) {
        if (plg_mono_ms() - s_get.heard < LIST_QUIET_MS || s_get.renewed) return;
        light_t *l = s_get.l;
        int again = s_get.again;
        uint64_t deadline = s_get.deadline;
        close(s_get.fd); /* only this connection may hang, as with renew() */
        get_start(l, s_get.what);
        s_get.again = again;
        s_get.deadline = deadline;
        s_get.renewed = 1;
        return;
    }
    s_get.heard = plg_mono_ms();
    static const char *const paths[] = {"/presets.json", "/json/eff", "/json/fxdata"};
    char buf[1024];
    if (!s_get.sent) {
        /* HTTP/1.0: the answer is then never chunked */
        int n = snprintf(buf, sizeof(buf), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                         paths[s_get.what], s_get.l->look.host);
        s_get.sent = send(s_get.fd, buf, (size_t)n, MSG_NOSIGNAL) == n;
        if (!s_get.sent) get_end(0);
        return;
    }
    ssize_t n = recv(s_get.fd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    for (ssize_t i = 0; i < n && !s_get.done; i++) get_char(buf[i]);
    if (n > 0 && !s_get.done) return;
    get_end(s_get.done && strncmp(s_get.head, "HTTP/1.", 7) == 0 && strncmp(s_get.head + 8, " 200", 4) == 0);
}

/* A TCP connection that is being made. -1 on error. */
static int dial(struct in_addr ip, int port) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = ip;
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0) return -1;
    /* a command that got no answer must not arrive later, after a newer one, when the network is back */
    struct linger none = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &none, sizeof(none));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 || errno == EINPROGRESS) return fd;
    close(fd);
    return -1;
}

static void get_start(light_t *l, int what) {
    memset(&s_get, 0, sizeof(s_get));
    s_get.l = l;
    s_get.what = what;
    s_get.heard = plg_mono_ms();
    s_get.deadline = s_get.heard + LIST_MS;
    if (what == GET_PRESETS) memset(l->has, 0, sizeof(l->has));
    if (what == GET_EFFECTS) memset(l->skip, 0, sizeof(l->skip));
    s_get.fd = dial(l->look.ip, l->port);
    if (s_get.fd >= 0) return;
    *(what == GET_PRESETS ? &l->presets : &l->effects) = (list_t){what == GET_FLAGS ? LIST_READ : LIST_FAILED, plg_mono_ms()};
    due(0);
}

static void get_next(void) {
    for (int i = 0; i < LIGHTS && s_get.fd < 0; i++) {
        light_t *l = &s_l[i];
        if (!l->used || l->st != ST_READY) continue;
        if (l->presets.st == LIST_WANTED) get_start(l, GET_PRESETS);
        else if (l->effects.st == LIST_WANTED) get_start(l, GET_EFFECTS);
        else if (l->flags_at && plg_mono_ms() >= l->flags_at) {
            l->flags_at = 0;
            get_start(l, GET_FLAGS);
            s_get.again = 4; /* once */
            s_get.deadline = plg_mono_ms() + FLAGS_WAIT_MS;
        }
    }
}

/* ---- Connections ---- */

static void answer(const char *device, const job_t *j, const char *why) {
    static plg_msg_t m;
    if (why) printf("[-] " ID ": device %s: %s: %s\n", device, j->name, why);
    strcpy(m.id, j->id);
    plg_reply(s_fd, &m, !why, why);
}

/* The commands on their way got there, or all of them did not. After a preset that did not, the next one
 * follows the one before it. */
static void settle(light_t *l, const char *why) {
    int back = -1;
    for (int i = 0; i < l->n_sent; i++) {
        job_t *j = &l->sent[i];
        const char *w = why ? why : j->refused ? "WLED could not take the command" : NULL;
        if (w && back < 0 && (j->what == DO_PRESET || j->what == DO_PRESET_BY)) back = j->arg;
        answer(l->id, j, w);
    }
    if (back >= 0) l->preset = back;
    l->n_sent = l->lost = 0;
}

/* A command waits for this connection */
static void soon(light_t *l) {
    if (l->retry_at > l->tried_at + SOON_MS) l->retry_at = l->tried_at + SOON_MS;
}

static void no_part(light_t *l) {
    free(l->part);
    l->part = NULL;
    l->n_part = 0;
}

static void drop(light_t *l, const char *why) {
    uint64_t now = plg_mono_ms();
    if (l->st == ST_READY) l->gone_at = now;
    if (l->st >= ST_STATE) {
        /* one that is closed again and again (more clients than WLED takes) is not made every second */
        if (now - l->up_at >= STEADY_MS) l->retry_ms = RETRY_MS;
    } else {
        lookup_doubt(&l->look); /* the name may have a new address */
    }
    if (!l->said || strcmp(l->said, why) != 0) printf("[-] " ID ": device %s: %s\n", l->id, why);
    l->said = why;
    settle(l, why);
    no_part(l);
    ws_close(&l->ws);
    l->st = ST_OFF;
    l->tried_at = now;
    l->retry_at = now + (uint64_t)l->retry_ms;
    l->retry_ms = l->retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : l->retry_ms * 2;
    if (l->qlen) soon(l);
    l->ask_at = l->ping_at = l->hold = 0;
    l->again = 0;
    l->marks = l->passed = l->need = 0;
    if (s_get.fd >= 0 && s_get.l == l) get_end(0);
    l->presets.st = l->effects.st = LIST_NONE; /* it may come back with others */
    l->flags_at = 0;
}

/* Nothing is heard any more. Often only this connection hangs, and a new one tells at once how the light
 * is, and so whether it took the commands that were sent. */
static void renew(light_t *l) {
    printf("[*] " ID ": device %s: silent, trying a new connection\n", l->id);
    no_part(l);
    ws_close(&l->ws);
    l->tried_at = l->retry_at = plg_mono_ms();
    if (l->st == ST_READY) l->gone_at = l->tried_at;
    l->st = ST_OFF;
    l->ask_at = l->ping_at = 0;
    l->marks = l->passed = l->need = 0;
    l->lost = l->n_sent > 0;
}

static void dial_light(light_t *l) {
    int r = lookup_ip(&l->look);
    if (r == 0) return; /* the lookup runs */
    if (r < 0) {
        drop(l, "the host name of WLED has no address");
        return;
    }
    l->ws.fd = dial(l->look.ip, l->port);
    l->st = ST_CONNECT;
    l->deadline = plg_mono_ms() + CONNECT_MS;
    if (l->ws.fd < 0) drop(l, "WLED cannot be reached");
}

/* The connection is there, or not */
static void upgrade(light_t *l) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(l->ws.fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) {
        drop(l, "WLED cannot be reached");
        return;
    }
    unsigned char nonce[16];
    char key[32], req[400];
    plg_random(nonce, sizeof(nonce));
    plg_base64(nonce, sizeof(nonce), key, sizeof(key));
    int n = snprintf(req, sizeof(req),
                     "GET /ws HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", l->look.host, key);
    if (send(l->ws.fd, req, (size_t)n, MSG_NOSIGNAL) != n) {
        drop(l, "WLED cannot be reached");
        return;
    }
    l->st = ST_UPGRADE;
    l->hdr_len = 0;
    l->deadline = plg_mono_ms() + (l->again ? CONNECT_MS : FIRST_MS);
}

/* The answer to the upgrade, up to its blank line: the first message can follow at once */
static void upgraded(light_t *l) {
    for (;;) {
        ssize_t n = recv(l->ws.fd, l->hdr + l->hdr_len, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n <= 0) {
            drop(l, "WLED closed the connection");
            return;
        }
        l->hdr[++l->hdr_len] = '\0';
        if (l->hdr_len >= 4 && strcmp(l->hdr + l->hdr_len - 4, "\r\n\r\n") == 0) break;
        if (l->hdr_len == sizeof(l->hdr) - 1) break;
    }
    if (strncmp(l->hdr, "HTTP/1.1 101", 12) != 0) {
        drop(l, "no WLED WebSocket at this address");
        return;
    }
    lookup_stop(&l->look); /* one that was to renew the address: nobody waits for it now */
    l->st = ST_STATE;
    l->up_at = l->ws.last_rx_ms = plg_mono_ms();
    l->deadline = l->up_at + (l->again ? STATE_MS : FIRST_MS);
}

/* The first message in the n bytes at p, joined from its frames (WLED sends a long one in several).
 * 1: a whole one of *used bytes, *text is NULL when it has no meaning here. 0: the rest is still on
 * its way, -1: the light closes the connection, or this is no WebSocket. */
static int message_in(light_t *l, unsigned char *p, size_t n, size_t *used, char **text) {
    size_t at = 0, len = 0;
    int op = 0, fin = 0;
    while (!fin) {
        unsigned char *h = p + at;
        size_t head = 2;
        uint64_t size = 0;
        if (n - at < head) return 0;
        head += (h[1] & 0x7F) == 126 ? 2 : (h[1] & 0x7F) == 127 ? 8 : 0;
        if (n - at < head) return 0;
        if (h[1] & 0x80) return -1; /* a server does not mask */
        if (head == 2) size = h[1];
        for (size_t i = 2; i < head; i++) size = size << 8 | h[i];
        if (size > n - at - head) return 0;
        if ((h[0] & 0x0F) >= 8) { /* alone, or between the frames of a message */
            if (size > 125 || (h[0] & 0x0F) == 8) return -1;
            fin = !op;
            /* a long message is looked at again when more of it is there: the frame then counts as a pong */
            if ((h[0] & 0x0F) == 9 && ws_send_frame(&l->ws, 10, h + head, (size_t)size) != 0) return -1;
            h[0] = 0x8A;
        } else {
            fin = h[0] & 0x80;
            if (!op) op = h[0] & 0x0F ? h[0] & 0x0F : 2;
        }
        at += head + (size_t)size;
    }
    *used = at;
    *text = op == 1 ? (char *)p : NULL;
    for (at = 0; op == 1 && at < *used;) { /* only now, as nothing is missing */
        unsigned char *h = p + at;
        size_t head = (h[1] & 0x7F) == 126 ? 4 : (h[1] & 0x7F) == 127 ? 10 : 2, size = head == 2 ? h[1] : 0;
        for (size_t i = 2; i < head; i++) size = size << 8 | h[i];
        at += head + size;
        if ((h[0] & 0x0F) >= 8) continue;
        memmove(p + len, h + head, size);
        len += size;
    }
    if (op == 1) p[len] = '\0'; /* there was a header: this is not the next message yet */
    return 1;
}

static void on_message(light_t *l, const char *msg);

/* What the socket has now. The start of a message waits in l->part, so that a slow light holds up nobody. */
static void receive(light_t *l) {
    static unsigned char raw[32768];
    size_t have = l->n_part, from = 0, used;
    uint64_t now = plg_mono_ms();
    char *text;
    int n;
    if (have) memcpy(raw, l->part, have);
    ssize_t r = recv(l->ws.fd, raw + have, sizeof(raw) - 1 - have, MSG_DONTWAIT);
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (r <= 0) {
        drop(l, "WLED closed the connection");
        return;
    }
    have += (size_t)r;
    while ((n = message_in(l, raw + from, have - from, &used, &text)) > 0) {
        from += used;
        l->ws.last_rx_ms = now;
        l->ping_at = 0;
        if (text) on_message(l, text);
    }
    if (l->n_sent && !l->ask_at) l->ask_at = now + ASK_MS; /* a WLED that is busy can leave a question for its state unanswered */
    no_part(l);
    have -= from;
    if (n == 0 && have && have < sizeof(raw) - 1) l->part = malloc(have);
    if (l->part) memcpy(l->part, raw + from, l->n_part = have);
    else if (n < 0 || have) drop(l, n < 0 ? "WLED closed the connection" : "WLED sends more than the plugin takes");
}

/* ---- What a light says ---- */

/* The first selected segment: WLED gives a new effect or colour to those. None selected: the main one,
 * and *segment is its id, else -1. *place is its place among them. */
static const char *segment_in(const char *st, int *segment, int *place) {
    int main_id = num(of(st, "mainseg"), 0), i = 0;
    const char *seg = of(st, "seg"), *found = NULL;
    *segment = main_id;
    *place = 0;
    for (seg = seg && seg[0] == '[' && seg[1] == '{' ? seg + 1 : NULL; seg; seg = next_object(seg), i++) {
        const char *sel = of(seg, "sel");
        int selected = sel && strncmp(sel, "true", 4) == 0;
        if (selected || num(of(seg, "id"), -1) == main_id) {
            found = seg;
            *place = i;
        }
        if (!selected) continue;
        *segment = -1;
        break;
    }
    return found;
}

/* The first of a segment's colours, "col":[[255,160,0],...]. A white LED of its own comes fourth and is
 * neither a colour nor a white in kelvin: without red, green and blue this is 0. -1 when there is none. */
static int colour_in(const char *seg) {
    const char *v = of(seg, "col");
    int r, g, b;
    if (!v || sscanf(v, "[[%d,%d,%d", &r, &g, &b) != 3) return -1;
    return (r & 255) << 16 | (g & 255) << 8 | (b & 255);
}

/* Whether a segment has red, green and blue: bit 0 of its "lc". To 0.15 that stands in "info" only, one
 * number per segment. */
static int coloured(const char *seg, int place, const char *leds) {
    const char *v = of(seg, "lc");
    if (v) return num(v, 1) & 1;
    v = of(leds, "seglc");
    if (!v || *v++ != '[') return 1;
    while (place-- > 0) {
        v += strspn(v, "0123456789");
        if (*v++ != ',') return 1;
    }
    return *v < '0' || *v > '9' || (atoi(v) & 1);
}

/* {"state":{...},"info":{...}}, sent when a connection is made, on every change and when asked */
static void on_message(light_t *l, const char *msg) {
    const char *st = of(msg, "state"), *v = of(st, "on");
    uint64_t now = plg_mono_ms();
    int error = num(of(msg, "error"), 0);
    if (strcmp(msg, "pong") == 0) {
        l->passed++;
        return;
    }
    if (!st) {
        if (error) printf("[-] " ID ": device %s: WLED error %d\n", l->id, error);
        if (error == 3) { /* no memory for the command, for its answer or for the first state: ask again */
            l->lost = l->n_sent > 0;
            l->ask_at = now + ASK_MS;
            if (l->st == ST_STATE && !l->again) { /* busy, but this connection does not hang */
                l->again = 1;
                l->deadline = l->up_at + STATE_MS;
            }
        } else if (!l->lost) {
            /* {"success":true}: nothing changed, or not yet. A colour or an effect then went to no segment
             * when none is selected any more, which WLED does not tell: its state will show it. */
            int open = 0;
            for (int i = 0; i < l->n_sent; i++)
                open |= l->sent[i].what == DO_COLOUR ? l->rgb != l->seen_rgb :
                        l->sent[i].what == DO_EFFECT_BY && l->effect != l->seen_effect;
            if (error || !open) settle(l, error ? "WLED refused the command" : NULL);
        }
        return;
    }
    if (!v) return;
    int on = strncmp(v, "true", 4) == 0, bri = num(of(st, "bri"), l->bri), segment, place;
    const char *seg = segment_in(st, &segment, &place);
    int effect = num(of(seg, "fx"), l->effect), rgb = colour_in(seg), other = 0;
    if (effect < 0 || effect > 255) effect = 0;
    bri = bri < 1 ? 1 : bri > 255 ? 255 : bri;
    /* A playlist is a preset too, "ps" is then the one it shows. -1 once anything was changed by hand. */
    int preset = num(of(st, "pl"), -1);
    if (preset < 1) preset = num(of(st, "ps"), -1);
    const char *leds = of(of(msg, "info"), "leds");
    if (leds) l->matrix = of(leds, "matrix") != NULL;

    /* From before the last command: one that shows the light as it was can come a second late. It is
     * believed once WLED came to the mark behind the command, as WLED sends all its texts in order. */
    int as_before = on == l->seen_on && bri == l->seen_bri, sure = l->passed >= l->need;
    for (int i = 0; i < l->n_sent; i++) /* another colour or effect than told, until WLED came to the mark */
        other |= l->sent[i].what == DO_COLOUR ? rgb != l->rgb : l->sent[i].what == DO_EFFECT_BY && effect != l->effect;
    int crossed = l->st != ST_STATE && (now - l->told_at < CROSS_MS || (l->n_sent && (as_before || other) && !sure));
    if (l->hold && ((preset == l->preset && preset != l->seen_preset) || (now - l->preset_at >= ASK_MS && sure))) {
        l->hold = 0; /* loaded: this is how it left the light */
        crossed = 0;
        /* Else the commands before it are lost, too. One lost alone passes for done here: the preset may
         * have changed what it did. */
        if (!l->lost || preset == l->preset) {
            l->on = on;
            l->bri = bri;
            l->rgb = rgb;
            l->effect = effect;
        }
    }
    if (!crossed || (on == l->on && bri == l->bri && !other)) {
        for (int i = 0; i < l->n_sent; i++) {
            what_t what = l->sent[i].what;
            /* 0.14 does not say that it had no memory: then the light is as before. Another brightness than
             * told can be one of the app, a fade or another light it follows. */
            int done = what == DO_EFFECT_BY ? effect == l->effect || (!l->lost && effect != l->seen_effect) :
                       what == DO_COLOUR ? on == l->on && (rgb == l->rgb || (!l->lost && rgb != l->seen_rgb)) :
                       what == DO_PRESET || what == DO_PRESET_BY ? !l->lost || preset == l->preset :
                       what != DO_SET && what != DO_STEP ? on == l->on :
                       (on == l->on && (!on || bri == l->bri)) || (!l->lost && !as_before);
            l->sent[i].refused = !done;
        }
        settle(l, NULL);
        if (!l->known || !as_before || rgb != l->seen_rgb) {
            changed();
            /* one that is set back within WLED's fade is not told */
            if (!l->ask_at) l->ask_at = now + AGAIN_MS;
        }
        l->seen_on = l->on = on;
        l->seen_bri = l->bri = bri;
        l->seen_rgb = l->rgb = rgb;
        l->seen_effect = l->effect = effect;
    }
    if (!crossed) {
        int colours = coloured(seg, place, leds);
        if (colours != l->colours) changed();
        l->colours = colours;
        l->segment = segment;
    }
    /* The next preset follows the last one, also when that one is not shown because it changed nothing */
    if (preset > 0 && preset <= PRESETS && preset != l->seen_preset && preset != l->preset && now - l->preset_at < PRESET_CROSS_MS) {
        if (!l->ask_at) l->ask_at = l->preset_at + PRESET_CROSS_MS;
    } else {
        if (preset > 0 && preset <= PRESETS && preset != l->seen_preset) l->preset = preset;
        l->seen_preset = preset;
    }
    l->ps = num(of(st, "ps"), -1);
    l->state_at = now;
    if (l->st == ST_STATE) {
        l->st = ST_READY;
        l->known = 1;
        l->again = 0;
        l->said = NULL;
        printf("[+] " ID ": device %s: connected\n", l->id);
    }
}

/* ---- Commands ---- */

static int percent(int bri) {
    int p = (bri * 100 + 127) / 255;
    return p ? p : 1;
}

/* A step from the brightness now, never to 0: Down does not switch the light off */
static int stepped(int bri, int by) {
    int d = (abs(by) * 255 + 50) / 100, low = bri < 3 ? bri : 3;
    if (by > 0) return bri + d > 255 ? 255 : bri + d;
    return bri - d < low ? low : bri - d;
}

/* The next (by 1) or previous (by -1) of the places 0 to n - 1 whose bit is want, round the end.
 * -1 when there is none. */
static int neighbour(const uint32_t *m, int want, int from, int by, int n) {
    for (int k = 0; k < n; k++) {
        from = ((from + by) % n + n) % n;
        if (bit(m, from) == want) return from;
    }
    return -1;
}

static const char WAIT[] = "wait";

/* Whether the job has to wait for the list. One that failed before the job came is tried again. */
static int listing(list_t *list, const job_t *j) {
    if (list->st == LIST_NONE || (list->st == LIST_FAILED && list->at < j->at)) list->st = LIST_WANTED;
    return list->st == LIST_WANTED;
}

/* A job's message for WLED, or why there is none. WAIT: a list has to be read first. */
static const char *message(light_t *l, const job_t *j, char *out, size_t sz) {
    int n;
    out[0] = '\0';
    switch (j->what) {
    case DO_ON:
    case DO_OFF:
        l->on = j->what == DO_ON;
        snprintf(out, sz, "{\"on\":%s}", l->on ? "true" : "false");
        return NULL;
    case DO_TOGGLE:
        l->on = !l->on;
        snprintf(out, sz, "{\"on\":\"t\"}");
        return NULL;
    case DO_SET:
        l->on = j->arg > 0;
        if (l->on) l->bri = (j->arg * 255 + 50) / 100;
        break;
    case DO_STEP:
        if (!l->on && j->arg < 0) return NULL; /* dark already */
        if (l->on) l->bri = stepped(l->bri, j->arg); /* else on, as bright as it was */
        l->on = 1;
        break;
    case DO_COLOUR:
        if (!l->colours) return "this WLED has no colours"; /* one with only white LEDs would go dark */
        l->on = 1; /* as a light of Home Assistant that is given a colour */
        l->rgb = j->arg;
        n = snprintf(out, sz, "{\"on\":true,\"seg\":{");
        if (l->segment >= 0) n += snprintf(out + n, sz - (size_t)n, "\"id\":%d,", l->segment);
        snprintf(out + n, sz - (size_t)n, "\"col\":[[%d,%d,%d]]}}", j->arg >> 16, j->arg >> 8 & 255, j->arg & 255);
        return NULL;
    case DO_PRESET:
    case DO_PRESET_BY:
        if (l->presets.st == LIST_READ && l->presets.at + PRESETS_MS < j->at) l->presets.st = LIST_NONE;
        if (listing(&l->presets, j)) return WAIT;
        n = j->arg;
        if (l->presets.st == LIST_READ) {
            if (j->what == DO_PRESET_BY) n = neighbour(l->has, 1, l->preset, j->arg, PRESETS + 1);
            if (n < 1) return "this WLED has no presets";
            if (!bit(l->has, n) && l->presets.at < j->at) { /* perhaps saved since then */
                l->presets.st = LIST_WANTED;
                return WAIT;
            }
            if (!bit(l->has, n)) return "this WLED has no such preset";
        } else {
            if (j->what == DO_PRESET_BY) return "the list of presets could not be read";
        }
        l->preset = n;
        l->preset_at = plg_mono_ms();
        l->hold = l->preset_at + HOLD_MS;
        /* WLED ignores "ps" for the one it still counts as active: to 0.15 also after its brightness was
         * changed, and the one a playlist shows. Not in its older form. */
        snprintf(out, sz, n == l->ps ? "{\"win\":\"PL=%d\"}" : "{\"ps\":%d}", n);
        return NULL;
    case DO_EFFECT_BY:
        if (listing(&l->effects, j)) return WAIT;
        n = l->effects.st == LIST_READ ? neighbour(l->skip, 0, l->effect, j->arg, l->n_effects) : -1;
        if (n < 0) return "the list of effects could not be read";
        l->effect = n;
        if (l->segment < 0) snprintf(out, sz, "{\"seg\":{\"fx\":%d}}", n);
        else snprintf(out, sz, "{\"seg\":{\"id\":%d,\"fx\":%d}}", l->segment, n);
        return NULL;
    }
    /* "nl" changes nothing. WLED 16 would leave its brightness as told before when one is set that the
     * light had when a fade began. */
    if (l->on) snprintf(out, sz, "{\"on\":true,\"bri\":%d,\"nl\":{}}", l->bri);
    else snprintf(out, sz, "{\"on\":false}");
    return NULL;
}

/* Asks for a sign of life: anything the light sends is one */
static void alive(light_t *l) {
    if (l->ping_at) return;
    if (ws_send_frame(&l->ws, 9, "hng", 3) != 0) drop(l, "the connection was lost");
    else l->ping_at = plg_mono_ms();
}

/* Two values of a slider that is dragged, the newest counts. White and Color set the same thing */
static int same_slider(const job_t *a, const job_t *b) {
    return a->what == b->what && (a->what == DO_SET || a->what == DO_COLOUR);
}

/* The waiting commands, in order, while the light answers */
static void flush(light_t *l) {
    int done = 0;
    uint64_t now = plg_mono_ms();
    for (; done < l->qlen; done++) {
        job_t *j = &l->q[done];
        if (now - j->at >= JOB_TTL_MS) {
            answer(l->id, j, l->said ? l->said : "WLED does not answer");
            continue;
        }
        if (l->st != ST_READY || l->n_sent == SENT_LEN) break;
        if (now < l->hold && j->what != DO_PRESET && j->what != DO_PRESET_BY) break;
        if (now - l->ws.last_rx_ms >= QUIET_MS) { /* one that lost its power still takes what is sent */
            alive(l);
            break;
        }
        char out[80];
        int preset = l->preset;
        const char *why = message(l, j, out, sizeof(out));
        if (why == WAIT) break;
        if (out[0]) {
            if (ws_send_text(&l->ws, out) != 0) {
                l->preset = preset;
                drop(l, "the connection was lost");
                break; /* goes out on the next one, from the state it brings */
            }
            l->told_at = now = plg_mono_ms();
            l->ask_at = l->told_at + ASK_MS;
            l->need = l->marks + 1;
            printf("[+] " ID ": device %s: %s\n", l->id, out);
            /* a WLED that is silent for a while still does the newest */
            if (l->n_sent && same_slider(j, &l->sent[l->n_sent - 1])) answer(l->id, &l->sent[--l->n_sent], NULL);
            l->sent[l->n_sent] = *j;
            if (j->what == DO_PRESET || j->what == DO_PRESET_BY) l->sent[l->n_sent].arg = preset; /* to go back to */
            else l->hold = 0;
            l->n_sent++;
            continue;
        }
        answer(l->id, j, why);
    }
    if (!done) return;
    l->qlen -= done;
    memmove(l->q, l->q + done, (size_t)l->qlen * sizeof(l->q[0]));
}

static void push(light_t *l, const job_t *j) {
    job_t *last = l->qlen ? &l->q[l->qlen - 1] : NULL;
    if (last && same_slider(j, last)) {
        answer(l->id, last, NULL);
    } else if (l->qlen == QUEUE_LEN) {
        answer(l->id, j, "too many commands are waiting");
        return;
    } else {
        last = &l->q[l->qlen++];
    }
    *last = *j;
    last->at = l->pushed_at = plg_mono_ms();
    if (l->st == ST_OFF) soon(l);
}

/* ---- Lights ---- */

static void forget(light_t *l, const char *why) {
    settle(l, why);
    for (int i = 0; i < l->qlen; i++) answer(l->id, &l->q[i], why);
    if (s_get.l == l) s_get.l = NULL;
    no_part(l);
    lookup_stop(&l->look);
    ws_close(&l->ws);
    memset(l, 0, sizeof(*l));
    changed();
}

/* The light of a device of the Hub, a new one when its address is new. NULL when all places are taken. */
static light_t *light_for(const char *id, const char *host, int port) {
    light_t *l = NULL;
    for (int i = 0; i < LIGHTS; i++) if (s_l[i].used && strcmp(s_l[i].id, id) == 0) l = &s_l[i];
    if (l && l->port == port && strcmp(l->look.host, host) == 0) return l;
    int report = l && l->report;
    if (l) forget(l, "the device was removed or changed");
    for (int i = 0; i < LIGHTS && !l; i++) if (!s_l[i].used) l = &s_l[i];
    if (!l) return NULL;
    l->used = 1;
    l->report = report;
    snprintf(l->id, sizeof(l->id), "%s", id);
    snprintf(l->look.host, sizeof(l->look.host), "%s", host);
    l->port = port;
    l->ws.fd = -1;
    l->retry_ms = RETRY_MS;
    l->added = l->gone_at = plg_mono_ms();
    return l;
}

static int s_seen, s_left; /* of the list being read: the lights (bits), and whether one found no room */
static uint64_t s_list_at; /* when the last reading of the list began. 0: read it again at once */

static int cfg_port(const char *cfg) {
    return (int)plg_json_num(cfg, "port", 80, 1, 65535);
}

static void on_device(const char *dev, const char *cfg) {
    char v[32], id[64], host[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    plg_json_str(dev, "id", id, sizeof(id));
    plg_json_str(cfg, "host", host, sizeof(host));
    if (!host[0]) plg_json_str(cfg, "ip_address", host, sizeof(host)); /* as plg_parse() */
    if (strcmp(v, ID) != 0 && strstr(dev, "\"plugins\":{")) {
        /* Combined, with another main plugin: the list does not say whether this one is still a part of
         * it. Its light came with a command, and goes some time after the last one. */
        for (int i = 0; i < LIGHTS; i++) {
            if (!s_l[i].used || strcmp(s_l[i].id, id) != 0 || plg_mono_ms() - s_l[i].pushed_at >= IDLE_MS) continue;
            s_seen |= 1 << i;
            s_l[i].report = 0;
        }
    }
    if (strcmp(v, ID) != 0 || !id[0] || !host[0]) return;
    light_t *l = light_for(id, host, cfg_port(cfg));
    if (!l) {
        s_left = 1;
        return;
    }
    s_seen |= 1 << (l - s_l);
    plg_json_str(dev, "stateSource", v, sizeof(v));
    int report = strcmp(v, "plugin") == 0;
    if (report != l->report) changed();
    l->report = report;
}

static void listed(void) {
    static int said;
    int gone = 0;
    s_listed = 1;
    /* not one that a command brought while the list was on its way */
    for (int i = 0; i < LIGHTS; i++)
        if (s_l[i].used && !(s_seen >> i & 1) && s_l[i].added < s_list_at) {
            forget(&s_l[i], "the device was removed or changed");
            gone = 1;
        }
    if (s_left && gone) s_list_at = 0; /* there is room now */
    else if (s_left && !said) printf("[-] " ID ": more than %d WLED devices: the others are left out\n", LIGHTS);
    if (s_left && !gone) said = 1;
}

static void light_step(light_t *l, short revents) {
    uint64_t now = plg_mono_ms();
    if (l->st == ST_OFF) {
        lookup_step(&l->look, revents);
        if (now >= l->retry_at) dial_light(l);
    } else if (l->st == ST_CONNECT && revents) {
        upgrade(l);
    } else if (l->st == ST_UPGRADE && revents) {
        upgraded(l);
    } else if (l->st >= ST_STATE && revents) {
        receive(l);
    }
    now = plg_mono_ms();
    if (l->n_sent && now - l->sent[0].at >= REPLY_MS) settle(l, "WLED does not answer");
    if (l->st != ST_OFF && l->st != ST_READY && now >= l->deadline) {
        if (l->st == ST_CONNECT || l->again) {
            drop(l, "WLED does not answer");
        } else {
            renew(l);
            l->again = 1;
        }
    }
    if (l->st == ST_READY && l->ping_at && now - l->ping_at >= PING_WAIT_MS) renew(l);
    flush(l);
    now = plg_mono_ms();
    if (l->st == ST_READY && !l->ask_at && now - l->ws.last_rx_ms >= PING_MS && now - l->state_at >= STATE_OLD_MS) l->ask_at = now;
    if (l->st >= ST_STATE && !l->ping_at) {
        if (l->ask_at && now >= l->ask_at) {
            l->ask_at = 0;
            l->ping_at = now;
            /* "p" is WLED's own question for a sign of life, its answer "pong" */
            int bad = l->passed < l->need && ws_send_text(&l->ws, "p") != 0;
            if (l->passed < l->need) l->marks++;
            if (bad || ws_send_text(&l->ws, "{\"v\":true}") != 0) drop(l, "the connection was lost");
        } else if (l->st == ST_READY && now - l->ws.last_rx_ms >= PING_MS) {
            alive(l);
        }
    }
    now = plg_mono_ms();
    /* The Hub is told of an outage only when it lasts, and nothing of a light not reached yet */
    int away = l->st != ST_READY;
    int shown = l->known && !(away && now - l->gone_at >= AWAY_MS) ? 1 : !l->known && now - l->gone_at < AWAY_MS ? -1 : 0;
    if (shown != l->shown) changed();
    l->shown = shown;

    if (l->st == ST_OFF) due(l->look.pid > 0 ? lookup_due(&l->look) : l->retry_at);
    else if (l->st != ST_READY) due(l->deadline);
    if (l->st == ST_STATE && l->ask_at && !l->ping_at) due(l->ask_at);
    if (l->st == ST_READY) due(l->ping_at ? l->ping_at + PING_WAIT_MS : l->ask_at ? l->ask_at : l->ws.last_rx_ms + PING_MS);
    if (l->qlen) due(l->q[0].at + JOB_TTL_MS);
    if (l->qlen && l->hold > now) due(l->hold);
    if (l->flags_at && s_get.fd < 0) due(l->flags_at);
    if (l->n_sent) due(l->sent[0].at + REPLY_MS);
    if (away && shown) due(l->gone_at + AWAY_MS);
}

/* ---- The Hub ---- */

/* 0 when the Hub has it */
static int report(void) {
    static uint64_t session, seq;
    static char all[3500];
    size_t n = 1;
    if (!session) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        session = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    strcpy(all, "[");
    for (int i = 0; i < LIGHTS; i++) {
        light_t *l = &s_l[i];
        char id[140], one[300], level[16] = "null", colour[2][16] = {"null", "null"};
        int part[2];
        if (!l->used || !l->report || l->shown < 0) continue;
        plg_json_escape(l->id, id, sizeof(id));
        int on = l->shown && l->seen_on, p = percent(l->seen_bri);
        if (on) snprintf(level, sizeof(level), "%d.%02d", p / 100, p % 100); /* off: none, as a light of Home Assistant */
        shown_as(on && l->colours ? l->seen_rgb : -1, &part[0], &part[1]);
        for (int c = 0; c < 2; c++)
            if (part[c] >= 0) snprintf(colour[c], sizeof(colour[c]), "%d.%03d", part[c] / 1000, part[c] % 1000);
        int k = snprintf(one, sizeof(one), "%s{\"device\":\"%s\",\"available\":%s,\"power\":\"%s\",\"level\":%s,\"color_temp\":%s,\"hue\":%s}",
                         n > 1 ? "," : "", id, l->shown ? "true" : "false", !l->shown ? "unknown" : on ? "on" : "off", level,
                         colour[0], colour[1]);
        if (n + (size_t)k + 2 > sizeof(all)) break;
        memcpy(all + n, one, (size_t)k + 1);
        n += (size_t)k;
    }
    if (n == 1) return 0;
    strcpy(all + n, "]");
    return plg_state_send(s_fd, ID, session, ++seq, all);
}

/* The number at the end of "Preset 3", "Preset3" or "Preset:3". 0 when there is none. */
static int number_in(const char *text) {
    const char *p = text + strcspn(text, "0123456789");
    int n = *p ? atoi(p) : 0;
    return n >= 1 && n <= PRESETS ? n : 0;
}

static const char *command(const char *buf, const plg_msg_t *m, what_t *what, int *arg) {
    const char *c = m->command;
    if (plg_streq(c, "PowerOn")) *what = DO_ON;
    else if (plg_streq(c, "PowerOff")) *what = DO_OFF;
    else if (plg_streq(c, "PowerToggle")) *what = DO_TOGGLE;
    else if (plg_streq(c, "BrightnessUp") || plg_streq(c, "BrightnessDown")) {
        *what = DO_STEP;
        *arg = (int)plg_json_num(buf, "brightness_step", 5, 1, 100);
        if (plg_streq(c, "BrightnessDown")) *arg = -*arg;
    } else if (plg_streq(c, "Brightness")) {
        *what = DO_SET;
        *arg = (int)plg_json_num(buf, "value", -1, 0, 100);
        if (*arg < 0) return "Brightness needs a value from 0 to 100";
    } else if (plg_streq(c, "White")) {
        *what = DO_COLOUR;
        *arg = (int)plg_json_num(buf, "value", -1, WARMEST, COLDEST);
        if (*arg < 0) return "White needs a value from 2000 to 6500 kelvin";
        *arg = white(*arg);
    } else if (plg_streq(c, "Color")) {
        *what = DO_COLOUR;
        *arg = (int)plg_json_num(buf, "value", -1, 0, 360);
        if (*arg < 0) return "Color needs a value from 0 to 360 degrees";
        *arg = hue(*arg);
    } else if (plg_streq(c, "PresetNext") || plg_streq(c, "PresetPrevious")) {
        *what = DO_PRESET_BY;
        *arg = plg_streq(c, "PresetNext") ? 1 : -1;
    } else if (plg_streq(c, "EffectNext") || plg_streq(c, "EffectPrevious")) {
        *what = DO_EFFECT_BY;
        *arg = plg_streq(c, "EffectNext") ? 1 : -1;
    } else if (plg_prefix(c, "Preset")) {
        char option[32];
        plg_json_str(buf, "option", option, sizeof(option));
        *what = DO_PRESET;
        *arg = number_in(c[6] ? c + 6 : option);
        if (!*arg) return "no preset from 1 to 250 was named";
    } else {
        return "the plugin has no such command";
    }
    return NULL;
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_list_at = 0;
        return;
    }
    static plg_msg_t msg;
    plg_msg_t *m = &msg;
    job_t j = {.arg = 0};
    plg_parse(buf, m);
    memcpy(j.id, m->id, sizeof(j.id));
    snprintf(j.name, sizeof(j.name), "%.23s", m->command);
    const char *why = command(buf, m, &j.what, &j.arg);
    if (!why && m->stale) why = "the repeat waited too long";
    if (!why && (!m->host[0] || !m->device_id[0])) why = "the device needs the address of its WLED";
    if (why) {
        answer(m->device_id, &j, why);
        return;
    }
    if (m->is_release || (m->is_repeat && j.what != DO_STEP)) {
        answer(m->device_id, &j, NULL);
        return;
    }
    light_t *l = light_for(m->device_id, m->host, cfg_port(buf));
    if (!l) {
        answer(m->device_id, &j, "more WLED devices than the plugin has room for");
        return;
    }
    if (m->is_repeat && l->qlen) { /* sent late, the steps of a held key go too far */
        answer(m->device_id, &j, "the light has not answered yet");
        return;
    }
    if (l->added >= s_list_at) s_list_at = 0; /* new: whether to report it is in the Hub's list */
    push(l, &j);
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    static inv_t inv = {.fd = -1};
    uint64_t sent = 0;
    s_fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_fd < 0) return 1;
    struct pollfd p[3 + LIGHTS];
    memset(p, 0, sizeof(p));
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        s_due = now + 1000;
        if (inv.fd < 0 && (now >= inv.next || !s_list_at)) {
            inv_start(&inv);
            s_seen = s_left = 0;
            s_list_at = now ? now : 1;
        }
        for (int i = 0; i < LIGHTS; i++) if (s_l[i].used) light_step(&s_l[i], p[3 + i].revents);
        get_next();
        now = plg_mono_ms();
        if (s_listed) {
            uint64_t at = s_dirty ? s_dirty_at + GATHER_MS : sent + HEARTBEAT_MS;
            if (at < sent + REPORT_GAP_MS) at = sent + REPORT_GAP_MS;
            if (now >= at) {
                s_dirty = report() != 0; /* not taken: again after the gap */
                sent = now;
            } else {
                due(at);
            }
        }
        if (s_get.fd >= 0) due(s_get.deadline);
        if (s_get.fd >= 0 && !s_get.renewed) due(s_get.heard + LIST_QUIET_MS);

        p[0] = (struct pollfd){.fd = s_fd, .events = POLLIN};
        p[1] = (struct pollfd){.fd = inv.fd, .events = inv.sent ? POLLIN : POLLOUT};
        p[2] = (struct pollfd){.fd = s_get.fd, .events = s_get.sent ? POLLIN : POLLOUT};
        for (int i = 0; i < LIGHTS; i++) {
            light_t *l = &s_l[i];
            int fd = !l->used ? -1 : l->st == ST_OFF ? lookup_fd(&l->look) : l->ws.fd;
            p[3 + i] = (struct pollfd){.fd = fd, .events = l->st == ST_CONNECT ? POLLOUT : POLLIN};
        }
        now = plg_mono_ms();
        int r = poll(p, 3 + LIGHTS, s_due > now ? (int)(s_due - now) : 0);
        if (r < 0 && errno != EINTR) break;
        if (r < 0) for (int i = 0; i < 3 + LIGHTS; i++) p[i].revents = 0;
        get_step(p[2].revents);
        if (inv.fd >= 0 && inv_step(&inv, p[1].revents, on_device)) listed();
        if ((p[0].revents & POLLIN) && plg_recv(s_fd, buf, sizeof(buf), 0) > 0) handle(buf);
    }
    for (int i = 0; i < LIGHTS; i++) {
        if (s_l[i].used) forget(&s_l[i], "the plugin was stopped");
    }
    close(s_fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
