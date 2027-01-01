/* What an app on a screen remote asks (docs/REMOTE_PLUGINS.md of the Hub: the gateway's plugin.call).
 * A question comes as the command "app" with "ask" and params; its answer is the reply's "data".
 * The radio brings a remote 200 to 450 bytes a second and everything else on it waits meanwhile: answers
 * are short, and what is longer comes in parts.
 *
 *   now     {"seq"}               what the chosen speaker does; only the time when nothing else changed
 *   players {"seq"|"from"}        the speakers, the chosen one first; from: the rest, when "n" says there are more
 *   pick    {"id"}                choose a speaker
 *   set     {"shuffle"|"repeat"}  shuffle 0 off, 1 on; repeat 0 off, 1 all, 2 one
 *   open    {"h","key","t","row"|"back","player","at","n"}  a step in one of the lists, with its first rows; t and
 *                                 row: the name and place of the row that was picked
 *   page    {"h","player","at","n"}  more rows of the list that is open
 *   cover   {"key","size","at"}   a part of a cover: the JPEG as Spotify made it (picture.h), in base64
 *
 * The lists (h): playlists, liked, albums, artists, recent, top, and queue (only to look at: Spotify has no
 * way to jump to a song in it). Where an app is in them is kept here, for each remote. What Spotify said about a
 * list is kept for some minutes, because every question counts.
 *
 * The speaker is that of the running activity's Spotify device: the Hub is asked which activity runs and
 * which devices it has. A choice belongs to that device, whose keys go to the chosen speaker too. With no such
 * activity the app shows the only Spotify device's speaker, or none when there are several, and a choice is the
 * app's alone. A choice moves no music: that takes a Play. It ends with the activity (PowerOff, or another one
 * runs) and when the plugin stops, because another speaker can be much louder.
 *
 * Nothing here starts music, except Play Now and Shuffle. */
#include <stdarg.h>
#include "picture.h"

#define MAX_ASKS (FETCHES - F_ASK)
#define APP_DATA 440              /* the most bytes of an answer's data, */
#define APP_PAGE 360              /* and of one that can come in parts */
#ifndef APP_WAIT_MS
#define APP_WAIT_MS 4300          /* the Hub waits 5 s for the answer */
#endif
#define COVER_SMALL 32768         /* the most bytes of a cover for the remote: a longer one is not sent, and not made smaller */
#define COVER_PART 180            /* bytes, 240 in base64 */
#define APP_TEXT 72
#define ROW_TEXT 48
#define ACT_FRESH_MS 1000         /* what the Hub said about the running activity counts this long, */
#ifndef ACT_LOOK_MS
#define ACT_LOOK_MS 2000          /* and is asked for this often while a speaker is chosen, */
#define ACT_POLL_MS 5000          /* or on a Hub that does not tell when it changes, */
#define ACT_IDLE_MS 60000         /* and on one that does */
#endif
#define ACT_MAX (256 * 1024)      /* the most bytes of the Hub's activities */
#define MAX_NAV 4
#define DEEP 8
#define KEY 48
#define CHUNK 50                  /* rows of one question to Spotify, */
#define CHUNK_ALBUMS 10           /* for an artist's albums it allows no more */
#define MAX_CHUNKS 8
#ifndef LIST_MS
#define LIST_MS 600000            /* a list is kept this long, */
#define LIST_SHORT_MS 10000       /* the queue and what was played last only this long */
#endif
#define MAX_AFTER 40              /* 2000 artists */

enum { ASK_NONE, ASK_NOW, ASK_SPEAKERS, ASK_PAGE, ASK_DO, ASK_COVER };

/* A question that Spotify has to answer first */
typedef struct {
    char id[32];
    int kind, sent, again, late;  /* late: the app was told that it takes too long, what comes is only kept */
    int head;                     /* the list's name goes before its rows */
    uint64_t at;
    long seq;
    int nav, row, rows;
    char path[400], *data;        /* PAGE: what was asked. DO: the command, data to be freed */
    char want[64];                /* DO: the speaker's id */
    int play, shuffle;            /* DO: it starts music; then shuffle off (0), on (1) or as it is (-1) */
} ask_t;

/* A level of the lists. Kinds: P playlists, T a playlist's songs, G liked songs, L albums, S an album's songs,
 * I artists, B an artist's albums, R what was played last, O top songs, Q the queue, X what can be done with an item */
typedef struct {
    char kind, id[KEY], title[ROW_TEXT + 1]; /* X: id is the item's key */
    int count, row;               /* X: the item's songs, -1 when Spotify does not show them; its row */
} level_t;

typedef struct {
    int used, slot, depth;
    uint64_t at;
    char h[12], player[12];
    level_t l[DEEP];
} nav_t;

/* The rows of one answer: k p playlist, a album, r artist, t song, e episode, x nothing to pick */
typedef struct { char k, id[KEY - 2], title[ROW_TEXT + 1], sub[ROW_TEXT + 1]; int count; } row_t;
typedef struct {
    char path[400];               /* empty: free */
    uint64_t at;
    int n, total;
    row_t r[CHUNK];
} chunk_t;

static ask_t s_ask[MAX_ASKS];
static nav_t s_nav[MAX_NAV];
static chunk_t s_chunk[MAX_CHUNKS];
static char s_after[MAX_AFTER + 1][KEY]; /* the artist after which each 50 begin; [0] is empty */
static char s_me[64];             /* the account's id */
static char s_pick[64], s_pick_name[HUB_MEDIA_TEXT + 1]; /* the speaker chosen in an app, empty: the device's own */
static char s_pick_for[128];      /* the speaker of the Spotify device it was chosen for, as configured; empty: for the app only */
static char s_act[32];            /* the running activity, empty: not known yet */
static char s_act_dev[64];        /* its Spotify device, empty: none */
static uint64_t s_act_at;         /* when the Hub was asked */
static int s_act_stale = 1;       /* the devices or activities may be others now */
static unsigned char s_cover[COVER_SMALL];
static int s_cover_len, s_cover_size, s_cover_w, s_cover_h;
static char s_cover_img[200];

/* The speaker a device's commands and state are for */
static const char *follow(const char *want) {
    return s_pick[0] && s_pick_for[0] && strcasecmp(s_pick_for, want) == 0 ? s_pick : want;
}

static void pick_end(void) {
    if (s_pick[0]) s_dirty = 1;
    s_pick[0] = s_pick_for[0] = '\0';
}

/* ---- The running activity ---- */

/* The JSON at path on the Hub itself (loopback, no token needed), to be freed; NULL: no answer within a second */
static char *hub_get(const char *path) {
    uint64_t until = plg_mono_ms() + 1000;
    char req[128], *buf = NULL, *body = NULL;
    size_t have = 0, room = 0;
    int fd = plg_tcp_connect("127.0.0.1", HUB_API_PORT, 500);
    if (fd < 0) return NULL;
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", path);
    if (plg_send_all(fd, req, (size_t)n) != 0) {
        close(fd);
        return NULL;
    }
    ssize_t got = -1;
    for (;;) {
        if (room - have < 2) {
            char *more = room < ACT_MAX ? realloc(buf, room + 8192) : NULL;
            if (!more) {
                got = -1;
                break;
            }
            buf = more;
            room += 8192;
        }
        uint64_t now = plg_mono_ms();
        struct pollfd p = {.fd = fd, .events = POLLIN};
        got = now < until && poll(&p, 1, (int)(until - now)) > 0 ? recv(fd, buf + have, room - have - 1, 0) : -1;
        if (got <= 0) break;
        have += (size_t)got;
    }
    close(fd);
    if (buf) buf[have] = '\0';
    if (got == 0 && have > 12 && strncmp(buf, "HTTP/1.", 7) == 0 && strncmp(buf + 8, " 200", 4) == 0) body = strstr(buf, "\r\n\r\n");
    if (!body) {
        free(buf);
        return NULL;
    }
    memmove(buf, body + 4, strlen(body + 4) + 1);
    return buf;
}

/* The first Spotify device of the activity: in its list of devices, or a step of its start */
static void act_device(const char *act, char *out, size_t sz) {
    const char *ids = val(act, "deviceIds"), *steps = val(act, "startSequence");
    char id[64];
    out[0] = '\0';
    for (const char *p = item(ids, NULL); p && !out[0]; p = item(ids, p)) {
        item_str(p, id, sizeof(id));
        for (int i = 0; i < s_ndev; i++) if (strcmp(s_dev[i].id, id) == 0) snprintf(out, sz, "%s", id);
    }
    for (const char *p = item(steps, NULL); p && !out[0]; p = item(steps, p)) {
        str(p, "deviceId", id, sizeof(id));
        for (int i = 0; i < s_ndev; i++) if (strcmp(s_dev[i].id, id) == 0) snprintf(out, sz, "%s", id);
    }
}

/* Asks the Hub what runs, when the last answer is older than fresh ms. Without an answer the last one counts. */
static void act_look(uint64_t fresh) {
    uint64_t now = plg_mono_ms();
    if (s_act_at && now - s_act_at < fresh) return;
    s_act_at = now;
    char id[32] = "";
    char *o = hub_get("/api/activity");
    if (o) str(o, "activity", id, sizeof(id));
    free(o);
    if (!id[0] || (strcmp(id, s_act) == 0 && !s_act_stale)) return;
    if (strcmp(id, s_act) != 0) {
        if (s_act[0]) pick_end();
        snprintf(s_act, sizeof(s_act), "%s", id);
        s_act_dev[0] = '\0';
        s_act_stale = 1;
    }
    char dev[64] = "";
    if (strcmp(id, "-1") != 0) {
        char one[32];
        o = hub_get("/api/activities");
        const char *all = val(o, "activities");
        if (!all) {
            free(o);
            return;
        }
        for (const char *p = item(all, NULL); p; p = item(all, p)) {
            str(p, "id", one, sizeof(one));
            if (strcmp(one, id) == 0) act_device(p, dev, sizeof(dev));
        }
        free(o);
    }
    if (strcmp(dev, s_act_dev) != 0) pick_end();
    snprintf(s_act_dev, sizeof(s_act_dev), "%s", dev);
    s_act_stale = 0;
}

/* The Spotify device of the running activity */
static const dev_t_ *act_dev(void) {
    for (int i = 0; s_act_dev[0] && i < s_ndev; i++) if (strcmp(s_dev[i].id, s_act_dev) == 0) return &s_dev[i];
    return NULL;
}

/* The device whose speaker an app starts with */
static const dev_t_ *app_dev(void) {
    const dev_t_ *d = act_dev();
    return d ? d : s_ndev == 1 ? &s_dev[0] : NULL;
}

/* ---- Answers ---- */

static char s_data[APP_DATA + 1];
static size_t s_data_n;

/* 0 when it does not fit: nothing is added */
static int __attribute__((format(printf, 1, 2))) add(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_data + s_data_n, sizeof(s_data) - s_data_n, fmt, ap);
    va_end(ap);
    if (n < 0 || s_data_n + (size_t)n >= sizeof(s_data)) {
        s_data[s_data_n] = '\0';
        return 0;
    }
    s_data_n += (size_t)n;
    return 1;
}

static const char *esc(const char *s) {
    static char buf[4][6 * APP_TEXT + 8];
    static int k;
    k = (k + 1) % 4;
    plg_json_escape(s, buf[k], sizeof(buf[k]));
    return buf[k];
}

static void data_start(void) {
    s_data_n = 0;
    s_data[0] = '\0';
}

static void answer(const char *id) {
    static char msg[APP_DATA + 128];
    snprintf(msg, sizeof(msg), "{\"id\":\"%s\",\"ok\":true,\"data\":%s}", id, s_data);
    plg_hub_sendto(s_sock, msg);
}

static void refuse(const char *id, const char *why) {
    plg_msg_t m = {0};
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_sock, &m, 0, why);
}

static void ask_free(ask_t *a) {
    free(a->data);
    a->data = NULL;
    a->kind = ASK_NONE;
}

static void ask_end(ask_t *a, const char *why) {
    if (!a->late) {
        if (why) refuse(a->id, why);
        else answer(a->id);
    }
    ask_free(a);
}

static void asks_drop(const char *why) {
    for (int i = 0; i < MAX_ASKS; i++) if (s_ask[i].kind) ask_end(&s_ask[i], why);
    memset(s_chunk, 0, sizeof(s_chunk)); /* perhaps it is another account now */
    memset(s_nav, 0, sizeof(s_nav));
    s_me[0] = '\0';
}

/* What a remote calls a speaker: Spotify's ids are long */
static const char *short_id(const speaker_t *s) {
    static char out[12];
    snprintf(out, sizeof(out), "%08x", s ? (unsigned)sum_of(SUM_START, s->id) : 0);
    return s ? out : "";
}

static const speaker_t *home(void) {
    const dev_t_ *d = app_dev();
    return d ? speaker(d->want) : NULL;
}

/* NULL also when it is chosen, but not in Spotify's list */
static const speaker_t *chosen(void) {
    return s_pick[0] ? speaker(s_pick) : home();
}

static void choose(const speaker_t *s) {
    const speaker_t *own = home();
    const dev_t_ *d = act_dev();
    pick_end();
    if (!own || strcmp(own->id, s->id) != 0) {
        snprintf(s_pick, sizeof(s_pick), "%s", s->id);
        snprintf(s_pick_name, sizeof(s_pick_name), "%s", s->name);
        snprintf(s_pick_for, sizeof(s_pick_for), "%s", d ? d->want : "");
    }
    s_dirty = 1;
}

/* All speakers, also the one in use when the list is from before */
static int all_speakers(const speaker_t **p) {
    int n = 0, on = !s_now.on.id[0];
    for (int i = 0; i < s_nsp; i++) {
        p[n++] = &s_sp[i];
        on |= strcmp(s_sp[i].id, s_now.on.id) == 0;
    }
    if (!on) p[n++] = &s_now.on;
    return n;
}

/* ---- What needs no question to Spotify ---- */

/* What an app calls a picture: its address is long */
static const char *img_name(const char *img) {
    static char s[20];
    snprintf(s, sizeof(s), "%08x%08x", (unsigned)sum_of(SUM_START, img), (unsigned)sum_of(~SUM_START, img));
    return img[0] ? s : "";
}

/* The answer without what did not change since the app's last one: seq tells */
static void answer_since(const char *id, long seq, long now, const char *time) {
    if (now == seq) data_start();
    else s_data_n--; /* the closing brace */
    add("%s\"seq\":%ld%s}", now == seq ? "{" : ",", now, time);
    answer(id);
}

/* Texts of up to cut bytes. 0: it does not fit */
static int now_data(const speaker_t *p, int cut) {
    char t[4][APP_TEXT + 1];
    data_start();
    int ok = add("{\"keys\":%d", act_dev() != NULL);
    if (!p && (s_pick[0] || app_dev())) {
        hub_media_text(s_pick[0] ? s_pick_name : app_dev()->want, t[0], sizeof(t[0]));
        ok &= add(",\"want\":\"%s\"", esc(t[0]));
    }
    if (p) {
        int mine = ours(p->id);
        hub_media_text(p->name, t[3], ROW_TEXT + 1);
        ok &= add(",\"pid\":\"%s\",\"player\":\"%s\",\"state\":%d,\"shuffle\":%d,\"repeat\":%d,\"len\":%ld", short_id(p), esc(t[3]), mine ? s_now.state : STOPPED,
            mine && s_now.shuffle, mine ? s_now.repeat : 0, mine ? s_now.duration : -1);
        if (mine && s_now.state != STOPPED) {
            hub_media_text(s_now.title, t[0], (size_t)cut + 1);
            hub_media_text(s_now.artist, t[1], (size_t)cut + 1);
            hub_media_text(s_now.album, t[2], (size_t)cut + 1);
            ok &= add(",\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\",\"img\":\"%s\"", esc(t[0]), esc(t[1]), esc(t[2]), img_name(s_now.img));
        } else if (!mine && s_now.state != STOPPED) { /* a Play brings it here */
            hub_media_text(s_now.on.name, t[0], ROW_TEXT + 1);
            ok &= add(",\"on\":\"%s\"", esc(t[0]));
        }
    }
    return ok & add("}");
}

static void tell_now(const char *id, long seq) {
    const speaker_t *p = chosen();
    char when[80];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(when, sizeof(when), ",\"clock\":%d,\"at\":%ld", tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec, p && ours(p->id) ? elapsed_now() : -1);
    static const int cuts[] = {APP_TEXT, 48, 36, 24, 12};
    int most = (int)sizeof(s_data) - 60; /* room for seq and when */
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        if (now_data(p, cuts[c]) && (int)s_data_n <= most) break;
    }
    answer_since(id, seq, (long)(sum_of(SUM_START, s_data) & 0x7FFFFFFF), when);
}

static const speaker_t *s_first;

static int by_name(const void *a, const void *b) {
    const speaker_t *x = *(const speaker_t *const *)a, *y = *(const speaker_t *const *)b;
    if ((x == s_first) != (y == s_first)) return x == s_first ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->id, y->id);
}

static void tell_speakers(const char *id, long seq, long from) {
    const speaker_t *p[MAX_SPEAKERS + 1];
    char one[400], name[ROW_TEXT + 1], title[33];
    uint32_t sum = sum_of(SUM_START, act_dev() ? "1" : "0");
    int count = all_speakers(p), n = 0, full = 0;
    s_first = chosen();
    for (int i = 0; s_first && i < count; i++) if (strcmp(p[i]->id, s_first->id) == 0) s_first = p[i];
    qsort(p, (size_t)count, sizeof(p[0]), by_name);
    data_start();
    add("{\"keys\":%d,\"pick\":\"%s\",\"n\":%d,\"players\":[", act_dev() != NULL, short_id(s_first), count);
    for (int i = 0; i < count; i++) {
        int state = ours(p[i]->id) ? s_now.state : STOPPED;
        hub_media_text(p[i]->name, name, sizeof(name));
        hub_media_text(state == STOPPED ? "" : s_now.title, title, sizeof(title));
        snprintf(one, sizeof(one), "{\"i\":\"%s\",\"n\":\"%s\",\"s\":%d,\"t\":\"%s\"}", short_id(p[i]), esc(name), state, esc(title));
        sum = sum_of(sum, one);
        if (i < from || full) continue;
        if (s_data_n + strlen(one) > APP_PAGE - 24 && n) full = 1; /* room for the end */
        else add("%s%s", n++ ? "," : "", one);
    }
    add("]}");
    answer_since(id, from > 0 ? -1 : seq, (long)(sum & 0x7FFFFFFF), "");
}

static void tell_cover(const char *id, long at) {
    static char b64[COVER_PART / 3 * 4 + 8];
    if (at < 0 || at >= s_cover_len) {
        refuse(id, "no such part");
        return;
    }
    size_t n = (size_t)(s_cover_len - at < COVER_PART ? s_cover_len - at : COVER_PART);
    plg_base64(s_cover + at, n, b64, sizeof(b64));
    data_start();
    add("{\"size\":%d,\"at\":%ld", s_cover_len, at);
    if (!at) add(",\"w\":%d,\"h\":%d", s_cover_w, s_cover_h);
    add(",\"d\":\"%s\"}", b64);
    answer(id);
}

/* ---- What Spotify said about a list ---- */

static const struct { const char *h, *title; char kind; } ROOTS[] = {{"playlists", "Playlists", 'P'}, {"liked", "Liked Songs", 'G'}, {"albums", "Albums", 'L'},
    {"artists", "Artists", 'I'}, {"recent", "Recently Played", 'R'}, {"top", "Top Songs", 'O'}, {"queue", "Queue", 'Q'}};

static int chunk_size(char kind) {
    return kind == 'B' ? CHUNK_ALBUMS : CHUNK;
}

/* The question that has a level's row; for artists perhaps one before it, see s_after */
static void list_path(const level_t *l, int row, char *out, size_t sz) {
    int n = chunk_size(l->kind), at = row / n * n, k = at / n;
    out[0] = '\0';
    switch (l->kind) {
    case 'P': snprintf(out, sz, "/v1/me/playlists?limit=%d&offset=%d", n, at); break;
    case 'T': snprintf(out, sz, "/v1/playlists/%s/items?limit=%d&offset=%d&additional_types=track,episode", l->id, n, at); break;
    case 'G': snprintf(out, sz, "/v1/me/tracks?limit=%d&offset=%d", n, at); break;
    case 'L': snprintf(out, sz, "/v1/me/albums?limit=%d&offset=%d", n, at); break;
    case 'S': snprintf(out, sz, "/v1/albums/%s/tracks?limit=%d&offset=%d", l->id, n, at); break;
    case 'B': snprintf(out, sz, "/v1/artists/%s/albums?include_groups=album,single&limit=%d&offset=%d", l->id, n, at); break;
    case 'O': snprintf(out, sz, "/v1/me/top/tracks?limit=%d&offset=%d", n, at); break;
    case 'R': snprintf(out, sz, "/v1/me/player/recently-played?limit=%d", n); break;
    case 'Q': snprintf(out, sz, "/v1/me/player/queue"); break;
    case 'I':
        if (k >= MAX_AFTER) k = MAX_AFTER - 1;
        while (k && !s_after[k][0]) k--;
        snprintf(out, sz, "/v1/me/following?type=artist&limit=%d%s%.47s", n, k ? "&after=" : "", s_after[k]);
        break;
    default: break;
    }
}

static chunk_t *chunk_of(const char *path) {
    for (int i = 0; i < MAX_CHUNKS; i++) if (path[0] && strcmp(s_chunk[i].path, path) == 0) return &s_chunk[i];
    return NULL;
}

/* What is kept and not too old */
static chunk_t *chunk_fresh(const char *path) {
    chunk_t *c = chunk_of(path);
    int brief = strncmp(path, "/v1/me/player/", 14) == 0;
    return c && plg_mono_ms() - c->at < (uint64_t)(brief ? LIST_SHORT_MS : LIST_MS) ? c : NULL;
}

/* An item of an answer: a playlist's, or one that is inside of what the account has */
static void row_read(char kind, const char *o, row_t *r) {
    char type[16], owner[64], own[ROW_TEXT + 1], year[12];
    memset(r, 0, sizeof(*r));
    r->k = 'x';
    r->count = -1;
    if (kind == 'T' || kind == 'G' || kind == 'R') o = val(o, "track") ? val(o, "track") : val(o, "item");
    if (kind == 'L') o = val(o, "album");
    text_of(o, "name", r->title, sizeof(r->title));
    if (!r->title[0]) snprintf(r->title, sizeof(r->title), "%s", o && *o == '{' ? "No Name" : "Not Available");
    str(o, "id", r->id, sizeof(r->id));
    str(o, "type", type, sizeof(type));
    switch (kind) {
    case 'P': {
        const char *w = val(o, "owner"), *t = val(o, "items") ? val(o, "items") : val(o, "tracks");
        r->k = 'p';
        str(w, "id", owner, sizeof(owner));
        text_of(w, "display_name", own, sizeof(own));
        long n = num(t, "total", -1);
        if ((s_me[0] && strcmp(owner, s_me) == 0) || yes(o, "collaborative")) r->count = (int)(n < 0 ? 0 : n); /* Spotify shows the songs of these only */
        if (r->count >= 0) snprintf(r->sub, sizeof(r->sub), "%d song%s", r->count, r->count == 1 ? "" : "s");
        else if (own[0]) snprintf(r->sub, sizeof(r->sub), "By %.40s", own);
        break;
    }
    case 'L': case 'B':
        r->k = 'a';
        r->count = (int)num(o, "total_tracks", 0);
        str(o, "release_date", year, sizeof(year));
        if (kind == 'L') names_of(val(o, "artists"), r->sub, sizeof(r->sub));
        else snprintf(r->sub, sizeof(r->sub), "%.4s", year);
        break;
    case 'I': r->k = 'r'; break;
    default:
        r->k = strcmp(type, "episode") == 0 ? 'e' : 't';
        if (r->k == 'e') text_of(val(o, "show"), "name", r->sub, sizeof(r->sub));
        else names_of(val(o, "artists"), r->sub, sizeof(r->sub));
        break;
    }
    if (!id_ok(r->id)) r->k = 'x'; /* a local file has none */
}

static void chunk_keep(const char *path, char kind, const char *body) {
    chunk_t *c = chunk_of(path);
    const char *arr = kind == 'Q' ? val(body, "queue") : val(kind == 'I' ? val(body, "artists") : body, "items");
    for (int i = 0; i < MAX_CHUNKS && !c; i++) if (!s_chunk[i].path[0]) c = &s_chunk[i];
    if (!c) {
        c = &s_chunk[0];
        for (int i = 1; i < MAX_CHUNKS; i++) if (s_chunk[i].at < c->at) c = &s_chunk[i];
    }
    memset(c, 0, sizeof(*c));
    snprintf(c->path, sizeof(c->path), "%s", path);
    c->at = plg_mono_ms();
    for (const char *o = item(arr, NULL); o && c->n < CHUNK; o = item(arr, o)) {
        row_t *r = &c->r[c->n];
        row_read(kind, o, r);
        int twice = 0;
        for (int i = 0; kind == 'R' && i < c->n; i++) twice |= strcmp(c->r[i].id, r->id) == 0; /* played more than once */
        c->n += !twice;
    }
    c->total = (int)num(kind == 'I' ? val(body, "artists") : body, "total", c->n);
    if (kind == 'R' || kind == 'Q') c->total = c->n;
    if (kind != 'I') return;
    char after[KEY] = "";
    str(val(val(body, "artists"), "cursors"), "after", after, sizeof(after));
    for (int k = 0; k < MAX_AFTER && after[0] && id_ok(after); k++) {
        char p[400];
        snprintf(p, sizeof(p), "/v1/me/following?type=artist&limit=%d%s%.47s", CHUNK, k ? "&after=" : "", s_after[k]);
        if ((k && !s_after[k][0]) || strcmp(p, path) != 0) continue;
        if (strcmp(s_after[k + 1], after) != 0) memset(s_after[k + 1], 0, sizeof(s_after[0]) * (size_t)(MAX_AFTER - k)); /* they are others now */
        snprintf(s_after[k + 1], sizeof(s_after[0]), "%s", after);
        break;
    }
}

/* ---- The lists ---- */

static void list_head(const nav_t *v) {
    const level_t *l = &v->l[v->depth - 1];
    add("\"title\":\"%s\",\"level\":%d,\"act\":%d,", esc(l->title), v->depth - 1, l->kind == 'X');
}

/* A row: its key (what a pick sends back), texts, and h: l a list, m a list of actions, a an action, x nothing to
 * pick. 0: the page is full, and the row is not in it */
static int put_row(int n, const char *key, const char *title, const char *sub, char h) {
    size_t was = s_data_n;
    if (add("%s{\"k\":\"%s\",\"t\":\"%s\",\"s\":\"%s\",\"h\":\"%c\"}", n ? "," : "", h == 'x' ? "" : key, esc(title), esc(sub), h) && (!n || s_data_n <= APP_PAGE - 4)) return 1;
    s_data_n = was;
    s_data[was] = '\0';
    return 0;
}

static void tell_rows(ask_t *a, const chunk_t *c, int has) {
    const nav_t *v = &s_nav[a->nav];
    char kind = v->l[v->depth - 1].kind, key[KEY];
    data_start();
    add("{");
    if (a->head) list_head(v);
    add("\"count\":%d,\"at\":%d,\"items\":[", c->total, a->row);
    int n = 0;
    for (int i = a->row % chunk_size(kind); has && i < c->n && n < a->rows; i++, n++) {
        const row_t *r = &c->r[i];
        snprintf(key, sizeof(key), "%c:%s", r->k, r->id);
        if (!put_row(n, key, r->title, r->sub, kind == 'Q' || r->k == 'x' ? 'x' : r->k == 'r' ? 'l' : 'm')) break;
    }
    add("]}");
    ask_end(a, NULL);
}

/* What can be done with an item needs no question */
static void tell_actions(const char *id, const nav_t *v) {
    const level_t *l = &v->l[v->depth - 1];
    char songs[24], from = v->depth > 1 ? v->l[v->depth - 2].kind : 0;
    int all = l->id[0] == 'p' || l->id[0] == 'a', n = 0;
    data_start();
    add("{");
    list_head(v);
    add("\"count\":%d,\"at\":0,\"items\":[", all && l->count > 0 ? 3 : 2);
    if (all) {
        put_row(n++, "x:play", "Play Now", "From the first song", 'a');
        put_row(n++, "x:shuffle", "Shuffle", "Plays in random order", 'a');
        snprintf(songs, sizeof(songs), "%d song%s", l->count, l->count == 1 ? "" : "s");
        if (l->count > 0) put_row(n++, "x:open", "Songs", songs, 'l');
    } else {
        put_row(n++, "x:play", "Play Now", from == 'T' ? "Then the rest of the playlist" : from == 'S' ? "Then the rest of the album" : "Then the songs below it", 'a');
        put_row(n++, "x:add", "Add to Queue", "", 'a');
    }
    add("]}");
    answer(id);
}

static nav_t *nav_of(int slot, int make) {
    nav_t *v = &s_nav[0];
    for (int i = 0; i < MAX_NAV; i++) if (s_nav[i].used && s_nav[i].slot == slot) return &s_nav[i];
    if (!make) return NULL;
    for (int i = 0; i < MAX_NAV; i++) if (!s_nav[i].used || (v->used && s_nav[i].at < v->at)) v = &s_nav[i];
    memset(v, 0, sizeof(*v));
    v->used = 1;
    v->slot = slot;
    return v;
}

static const char *uri_of(const char *key) {
    static char s[2][KEY + 24];
    static int k;
    k = !k;
    snprintf(s[k], sizeof(s[k]), "spotify:%s:%s", key[0] == 'p' ? "playlist" : key[0] == 'a' ? "album" : key[0] == 'e' ? "episode" : "track", key + 2);
    return s[k];
}

/* The command for an item of the level of actions. NULL when it is ready, else why not */
static const char *do_args(const nav_t *v, const char *key, ask_t *a) {
    const level_t *l = &v->l[v->depth - 1], *up = l - 1;
    const speaker_t *sp = chosen();
    size_t sz = CHUNK * (KEY + 24) + 200, n = 0;
    if (!sp) return "Speaker not found: pick it once in the Spotify app";
    snprintf(a->want, sizeof(a->want), "%s", sp->id);
    a->shuffle = -1;
    if (strcmp(key, "x:add") == 0 && (l->id[0] == 't' || l->id[0] == 'e')) {
        if (!ours(sp->id)) return "Nothing plays on this speaker yet";
        snprintf(a->path, sizeof(a->path), "/v1/me/player/queue?uri=%s&device_id=%s", uri_of(l->id), sp->id);
        return NULL;
    }
    int mix = strcmp(key, "x:shuffle") == 0, all = l->id[0] == 'p' || l->id[0] == 'a';
    if ((!mix && strcmp(key, "x:play") != 0) || (mix && !all)) return "no such action";
    a->data = malloc(sz);
    if (!a->data) return "The Hub has no memory left";
    a->play = 1;
    snprintf(a->path, sizeof(a->path), "/v1/me/player/play?device_id=%s", sp->id);
    if (all) { /* shuffle alone would always begin with the first song */
        uint32_t r = 0;
        if (mix) plg_random((unsigned char *)&r, sizeof(r));
        a->shuffle = mix;
        snprintf(a->data, sz, "{\"context_uri\":\"%s\",\"offset\":{\"position\":%d}}", uri_of(l->id), mix && l->count > 0 ? (int)(r % (uint32_t)l->count) : 0);
    } else if (up->kind == 'T' || up->kind == 'S') {
        char in[KEY];
        snprintf(in, sizeof(in), "%c:%.44s", up->kind == 'T' ? 'p' : 'a', up->id);
        snprintf(a->data, sz, "{\"context_uri\":\"%s\",\"offset\":{\"uri\":\"%s\"}}", uri_of(in), uri_of(l->id));
    } else { /* Spotify has no name for these lists: the songs themselves, as many as are here, up to 50 */
        char path[400], next[400];
        int row = l->row + 1, size = chunk_size(up->kind), songs = 1;
        list_path(up, l->row, path, sizeof(path));
        n = (size_t)snprintf(a->data, sz, "{\"uris\":[\"%s\"", uri_of(l->id));
        for (const chunk_t *c = chunk_of(path); c && songs < CHUNK; row++) {
            if (row % size == 0) { /* on with the next answer, when it is here and there is one */
                list_path(up, row, next, sizeof(next));
                c = strcmp(next, path) ? chunk_of(next) : NULL;
            }
            if (!c || row % size >= c->n) break;
            const row_t *r = &c->r[row % size];
            char k[KEY];
            if (r->k == 'x') continue;
            snprintf(k, sizeof(k), "%c:%s", r->k, r->id);
            n += (size_t)snprintf(a->data + n, sz - n, ",\"%s\"", uri_of(k));
            songs++;
        }
        snprintf(a->data + n, sz - n, "]}");
    }
    return NULL;
}

/* The row that was picked, in what is kept of the level: its place and its number of songs */
static int row_find(const level_t *l, const char *key, int near, int *count) {
    if (near < 0) near = 0;
    char path[400];
    *count = -1;
    for (int pass = 0; pass < 2; pass++) {
        list_path(l, near, path, sizeof(path));
        for (int i = 0; i < MAX_CHUNKS; i++) {
            const chunk_t *c = &s_chunk[i];
            if (!c->path[0] || (pass == 0 && strcmp(c->path, path) != 0)) continue;
            for (int j = 0; j < c->n; j++) {
                if (c->r[j].k != key[0] || strcmp(c->r[j].id, key + 2) != 0) continue;
                *count = c->r[j].count;
                return near / chunk_size(l->kind) * chunk_size(l->kind) + j;
            }
        }
    }
    return near;
}

/* A step in the lists: NULL when it was taken. a->kind stays ASK_NONE when it was answered here */
static const char *list_open(const char *p, ask_t *a, int slot, const char *player) {
    char h[12], key[KEY], title[ROW_TEXT + 1];
    str(p, "h", h, sizeof(h));
    str(p, "key", key, sizeof(key));
    text_of(p, "t", title, sizeof(title));
    nav_t *v = nav_of(slot, 1);
    v->at = a->at;
    a->nav = (int)(v - s_nav);
    a->head = 1;
    int back = !key[0] && num(p, "back", 0);
    if (!key[0] && !back) {
        size_t i = 0, all = sizeof(ROOTS) / sizeof(ROOTS[0]);
        while (i < all && strcmp(ROOTS[i].h, h) != 0) i++;
        if (i == all) return "no such list";
        snprintf(v->h, sizeof(v->h), "%s", h);
        snprintf(v->player, sizeof(v->player), "%s", player);
        v->depth = 1;
        v->l[0] = (level_t){.kind = ROOTS[i].kind};
        snprintf(v->l[0].title, sizeof(v->l[0].title), "%s", ROOTS[i].title);
    } else {
        if (!v->depth || strcmp(v->h, h) != 0 || strcmp(v->player, player) != 0) return "Open the list again";
        level_t *l = &v->l[v->depth - 1];
        if (back) {
            if (v->depth > 1) v->depth--;
        } else if (l->kind == 'X' && strcmp(key, "x:open") != 0) {
            a->kind = ASK_DO;
            return do_args(v, key, a);
        } else {
            level_t to = {0};
            if (v->depth == DEEP) return "The list ends here";
            snprintf(to.title, sizeof(to.title), "%s", title);
            if (l->kind == 'X') { /* the item's own songs */
                if (l->count <= 0) return "no such list";
                to.kind = l->id[0] == 'p' ? 'T' : 'S';
                snprintf(to.id, sizeof(to.id), "%s", l->id + 2);
                snprintf(to.title, sizeof(to.title), "%s", l->title);
            } else if (strlen(key) < 3 || key[1] != ':' || !id_ok(key + 2)) {
                return "no such row";
            } else if (key[0] == 'r' && l->kind == 'I') {
                to.kind = 'B';
                snprintf(to.id, sizeof(to.id), "%s", key + 2);
            } else if (strchr("pate", key[0]) && l->kind != 'Q') {
                to.kind = 'X';
                snprintf(to.id, sizeof(to.id), "%s", key);
                to.row = row_find(l, key, (int)num(p, "row", 0), &to.count);
            } else {
                return "no such row";
            }
            v->l[v->depth++] = to;
            a->row = 0;
        }
    }
    if (v->l[v->depth - 1].kind == 'X') {
        tell_actions(a->id, v);
        return NULL;
    }
    a->kind = ASK_PAGE;
    return NULL;
}

/* ---- What Spotify answers ---- */

/* What plays, and the speakers, are known */
static int known_now(void) {
    return s_now_got && (chosen() || s_sp_got || (!s_pick[0] && !app_dev()));
}

/* The questions that wait */
static void asks_work(void) {
    for (int i = 0; i < MAX_ASKS; i++) {
        ask_t *a = &s_ask[i];
        if (!a->kind) continue;
        if (a->kind == ASK_NOW && known_now()) {
            tell_now(a->id, a->seq);
            ask_free(a);
            continue;
        }
        if (a->kind == ASK_SPEAKERS && s_sp_got && s_now_got) {
            tell_speakers(a->id, a->seq, a->row);
            ask_free(a);
            continue;
        }
        if (a->kind == ASK_PAGE && !a->sent) {
            const nav_t *v = &s_nav[a->nav];
            const level_t *l = &v->l[v->depth ? v->depth - 1 : 0];
            if (!v->depth || l->kind == 'X') {
                ask_end(a, "Open the list again");
                continue;
            }
            char was[sizeof(a->path)];
            memcpy(was, a->path, sizeof(was));
            list_path(l, a->row, a->path, sizeof(a->path));
            const chunk_t *c = chunk_fresh(a->path);
            int k = a->row / CHUNK, has = l->kind != 'I' || (k < MAX_AFTER && (!k || s_after[k][0]));
            if (c && (has || a->row >= c->total || strcmp(was, a->path) == 0)) { /* the last: there are no artists after these */
                tell_rows(a, c, has);
                continue;
            }
            if (l->kind == 'P' && !s_me[0]) snprintf(a->path, sizeof(a->path), "/v1/me");
        }
        if (!a->late && plg_mono_ms() - a->at > APP_WAIT_MS) {
            refuse(a->id, a->kind == ASK_DO ? "Spotify is slow: it may still do it" : a->kind == ASK_NOW || a->kind == ASK_SPEAKERS ? "Asking Spotify" : "Spotify is slow: try again");
            a->late = 1;
            if (!a->sent) ask_free(a);
        } else if (!a->sent && a->kind >= ASK_PAGE && (a->kind == ASK_COVER || (have_access() && !resting()))) {
            a->sent = 1;
            int bad = a->kind == ASK_COVER ? fetch_start(F_ASK + i, P_APP, "GET", a->path, NULL, 0)
                                           : api_start(F_ASK + i, P_APP, a->kind != ASK_DO ? "GET" : a->play ? "PUT" : "POST", a->path, a->data);
            if (bad) ask_end(a, "The Hub cannot ask Spotify");
        }
    }
}

static void done_play(const ask_t *a) {
    const speaker_t *sp = speaker(a->want);
    command_out();
    if (!sp) return;
    speaker_t to = *sp;
    s_now.on = to;
    s_now_got = plg_mono_ms();
    play_sent(s_now_got);
    if (a->shuffle >= 0 && !push(to.id, J_SHUFFLE, a->shuffle)) s_q[s_qlen - 1].due = plg_mono_ms() + SETTLE_MS;
}

static void ask_answer(int i, int code, const char *body, size_t len) {
    ask_t *a = &s_ask[i];
    char why[100], m[160];
    if (!a->kind) return;
    if (code == 401 && !a->again && a->kind != ASK_COVER) { /* with a new access token */
        a->again = 1;
        a->sent = 0;
    } else if (code < 200 || code >= 300) {
        text_of(val(body, "error"), "message", why, sizeof(why));
        snprintf(m, sizeof(m), "Spotify refuses: %s", why[0] ? why : "it does not say why");
        ask_end(a, resting() ? why_not() : a->kind == ASK_COVER ? "Spotify has no such picture" : code == 0 || code >= 500 ? "Spotify does not answer"
            : a->kind == ASK_DO && code == 404 ? "Speaker not found: pick it once in the Spotify app" : a->kind == ASK_PAGE && (code == 403 || code == 404) ? "Spotify does not show this list" : m);
    } else if (a->kind == ASK_PAGE) {
        nav_t *v = &s_nav[a->nav];
        char now[400] = "";
        a->sent = 0;
        if (strcmp(a->path, "/v1/me") == 0) {
            str(body, "id", s_me, sizeof(s_me));
            if (!s_me[0]) ask_end(a, "Spotify does not answer");
        } else {
            if (v->depth) list_path(&v->l[v->depth - 1], a->row, now, sizeof(now));
            if (strcmp(now, a->path) == 0) chunk_keep(a->path, v->l[v->depth - 1].kind, body);
            else ask_end(a, "Open the list again"); /* another step came in between */
        }
        if (a->late) ask_free(a);
    } else if (a->kind == ASK_DO) {
        if (a->play) done_play(a);
        data_start();
        add("{\"done\":1}");
        ask_end(a, NULL);
    } else {
        s_cover_len = (int)picture_original((const unsigned char *)body, len, s_cover, sizeof(s_cover), &s_cover_w, &s_cover_h);
        if (!s_cover_len) {
            ask_end(a, "Spotify has no such picture");
            return;
        }
        s_cover_size = a->rows;
        snprintf(s_cover_img, sizeof(s_cover_img), "%.199s", a->path);
        if (!a->late) tell_cover(a->id, a->row);
        ask_free(a);
    }
}

/* ---- Questions ---- */

static const char *ask_new(const char *what, const char *p, const char *buf, ask_t *a) {
    char key[KEY], id[80], player[12];
    int slot = (int)num(buf, "slot", 0);
    snprintf(player, sizeof(player), "%s", short_id(chosen()));
    a->seq = num(p, "seq", -1);
    a->row = (int)num(p, "at", 0);
    a->rows = (int)num(p, "n", 12);
    if (a->row < 0) a->row = 0;
    if (a->rows < 1 || a->rows > 50) a->rows = 12;
    if (strcmp(what, "now") == 0) {
        a->kind = ASK_NOW;
        return NULL;
    }
    if (strcmp(what, "players") == 0) {
        a->row = (int)num(p, "from", 0);
        a->kind = ASK_SPEAKERS;
        if (s_sp_got && plg_mono_ms() - s_sp_got > MISSING_MS * 2) s_sp_due = 0; /* the user looks at them */
        return NULL;
    }
    if (strcmp(what, "page") == 0 || strcmp(what, "open") == 0) {
        /* what the user picked is meant for the speaker that was on the screen */
        str(p, "player", id, sizeof(id));
        if (strcmp(id, player) != 0) return "The speaker has changed";
        if (what[0] == 'o') return list_open(p, a, slot, player);
        nav_t *v = nav_of(slot, 0);
        str(p, "h", id, sizeof(id));
        if (!v || !v->depth || strcmp(v->h, id) != 0 || strcmp(v->player, player) != 0 || v->l[v->depth - 1].kind == 'X') return "Open the list again";
        a->nav = (int)(v - s_nav);
        a->kind = ASK_PAGE;
        return NULL;
    }
    if (strcmp(what, "cover") == 0) {
        long size = num(p, "size", 92);
        str(p, "key", key, sizeof(key));
        const char *img = s_cover_len && strcmp(img_name(s_cover_img), key) == 0 ? s_cover_img : s_now.img[0] && strcmp(img_name(s_now.img), key) == 0 ? s_now.img : NULL;
        if (!img || size < 16 || size > 240) return "no such picture now";
        snprintf(a->path, sizeof(a->path), "%s", img);
        a->rows = (int)size;
        a->kind = ASK_COVER;
        return NULL;
    }
    return "unknown question";
}

static const char *app_set(const char *p) {
    const speaker_t *sp = chosen();
    long sh = num(p, "shuffle", -1), rp = num(p, "repeat", -1);
    if (!sp || !ours(sp->id)) return "Nothing plays on this speaker";
    if (sh >= 0 && sh <= 1) return push(sp->id, J_SHUFFLE, (int)sh);
    return rp >= 0 && rp <= 2 ? push(sp->id, J_REPEAT, (int)rp) : "nothing to set";
}

static const char *app_pick(const char *p) {
    const speaker_t *all[MAX_SPEAKERS + 1];
    char id[16];
    str(p, "id", id, sizeof(id));
    for (int i = 0, n = all_speakers(all); i < n; i++) {
        if (strcmp(short_id(all[i]), id) != 0) continue;
        choose(all[i]);
        return NULL;
    }
    return "Spotify does not list this speaker now";
}

static void app_ask(const char *buf, const plg_msg_t *m) {
    char what[24];
    const char *p = val(buf, "params"), *why = why_not();
    str(buf, "ask", what, sizeof(what));
    int looks = strcmp(what, "now") == 0 || strcmp(what, "players") == 0 || strcmp(what, "page") == 0 || strcmp(what, "cover") == 0;
    if (!why && s_trouble[0] && plg_mono_ms() - s_now_got > 2 * RETRY_MS) why = s_trouble;
    if (!why && looks && day_over()) why = "The Hub has asked Spotify enough for today";
    s_app_until = plg_mono_ms() + APP_MS;
    if (why) {
        refuse(m->id, why);
        return;
    }
    act_look(looks ? ACT_FRESH_MS : 0);
    if (strcmp(what, "pick") == 0 || strcmp(what, "set") == 0) {
        why = what[0] == 's' ? app_set(p) : app_pick(p);
        if (why) {
            refuse(m->id, why);
            return;
        }
        data_start();
        add("{\"done\":1}");
        answer(m->id);
        return;
    }
    int i = 0;
    while (i < MAX_ASKS && s_ask[i].kind) i++;
    if (i == MAX_ASKS) {
        refuse(m->id, "too many questions at once");
        return;
    }
    ask_t a = {0};
    snprintf(a.id, sizeof(a.id), "%s", m->id);
    a.at = plg_mono_ms();
    why = ask_new(what, p, buf, &a);
    if (why) {
        free(a.data);
        refuse(m->id, why);
    } else if (a.kind == ASK_COVER && s_cover_len && strcmp(s_cover_img, a.path) == 0 && s_cover_size == a.rows) {
        tell_cover(a.id, a.row);
    } else if (a.kind) {
        s_ask[i] = a;
    }
}
