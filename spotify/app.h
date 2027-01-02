/* What an app on a screen remote asks (docs/REMOTE_PLUGINS.md of the Hub: the gateway's plugin.call).
 * A question comes as the command "app" with "ask" and params; its answer is the reply's "data".
 * The radio brings a remote 200 to 450 bytes a second and everything else on it waits meanwhile: answers
 * are short, and what is longer comes in parts.
 *
 *   now     {"seq"}               what the chosen speaker does; only the time when nothing else changed
 *   players {"seq"|"from"}        the speakers, the chosen one first; from: the rest, when "n" says there are more
 *   pick    {"id"}                choose a speaker
 *   set     {"shuffle"|"repeat"}  shuffle 0 off, 1 on; repeat 0 off, 1 all, 2 one
 *   open    {"h","key"|"back","player","at","n"}  the list h, with its first rows
 *   page    {"h","player","at","n"}  more rows of the list that is open
 *   cover   {"key","size","at"}   a part of a cover: the JPEG as Spotify made it (picture.h), in base64
 *
 * The one list (h) is queue, only to look at: Spotify has no way to jump to a song in it. Which remote has it open
 * is kept here. What Spotify said about it is kept for some seconds, because every question counts.
 *
 * The speaker is that of the running activity's Spotify device: the Hub is asked which activity runs and
 * which devices it has. A choice belongs to that device, whose keys go to the chosen speaker too. With no such
 * activity the app shows the only Spotify device's speaker, or none when there are several, and a choice is the
 * app's alone. A choice moves no music: that takes a Play. It ends with the activity (PowerOff, or another one
 * runs) and when the plugin stops, because another speaker can be much louder.
 *
 * Nothing here starts music. */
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
#define QUEUE_ROWS 50
#ifndef QUEUE_MS
#define QUEUE_MS 10000            /* what Spotify said about the queue is kept this long */
#endif
#define QUEUE_PATH "/v1/me/player/queue"

enum { ASK_NONE, ASK_NOW, ASK_SPEAKERS, ASK_PAGE, ASK_COVER };

/* A question that Spotify has to answer first */
typedef struct {
    char id[32];
    int kind, sent, again, late;  /* late: the app was told that it takes too long, what comes is only kept */
    int head;                     /* the list's name goes before its rows */
    uint64_t at;
    long seq;
    int row, rows;
    char path[400];
} ask_t;

/* A remote that has the queue open */
typedef struct {
    int used, slot;
    uint64_t at;
    char player[12];
} nav_t;

typedef struct { char title[ROW_TEXT + 1], sub[ROW_TEXT + 1]; } row_t;

static ask_t s_ask[MAX_ASKS];
static nav_t s_nav[MAX_NAV];
static row_t s_queue[QUEUE_ROWS];
static int s_queue_n;
static uint64_t s_queue_at;       /* when Spotify told it, 0: nothing is kept */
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
    s_queue_at = 0; /* perhaps it is another account now */
    memset(s_nav, 0, sizeof(s_nav));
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

/* ---- The queue ---- */

static void queue_keep(const char *body) {
    const char *arr = val(body, "queue");
    s_queue_n = 0;
    s_queue_at = plg_mono_ms();
    for (const char *o = item(arr, NULL); o && s_queue_n < QUEUE_ROWS; o = item(arr, o)) {
        row_t *r = &s_queue[s_queue_n++];
        char type[16];
        memset(r, 0, sizeof(*r));
        text_of(o, "name", r->title, sizeof(r->title));
        if (!r->title[0]) snprintf(r->title, sizeof(r->title), "%s", *o == '{' ? "No Name" : "Not Available");
        str(o, "type", type, sizeof(type));
        if (strcmp(type, "episode") == 0) text_of(val(o, "show"), "name", r->sub, sizeof(r->sub));
        else names_of(val(o, "artists"), r->sub, sizeof(r->sub));
    }
}

/* A row, with nothing to pick. 0: the page is full, and the row is not in it */
static int put_row(int n, const row_t *r) {
    size_t was = s_data_n;
    if (add("%s{\"k\":\"\",\"t\":\"%s\",\"s\":\"%s\",\"h\":\"x\"}", n ? "," : "", esc(r->title), esc(r->sub)) && (!n || s_data_n <= APP_PAGE - 4)) return 1;
    s_data_n = was;
    s_data[was] = '\0';
    return 0;
}

static void tell_rows(ask_t *a) {
    data_start();
    add("{");
    if (a->head) add("\"title\":\"Queue\",\"level\":0,\"act\":0,");
    add("\"count\":%d,\"at\":%d,\"items\":[", s_queue_n, a->row);
    for (int i = a->row, n = 0; i < s_queue_n && n < a->rows; i++, n++) if (!put_row(n, &s_queue[i])) break;
    add("]}");
    ask_end(a, NULL);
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

/* Opens the queue, or goes "back" to it: NULL when it was taken */
static const char *list_open(const char *p, ask_t *a, int slot, const char *player) {
    char h[12], key[48];
    str(p, "h", h, sizeof(h));
    str(p, "key", key, sizeof(key));
    int queue = strcmp(h, "queue") == 0, again = key[0] || num(p, "back", 0);
    nav_t *v = nav_of(slot, !again && queue);
    if (again) {
        if (!v || !queue || strcmp(v->player, player) != 0) return "Open the list again";
        if (key[0]) return "no such row";
    } else if (!queue) {
        return "no such list";
    }
    v->at = a->at;
    snprintf(v->player, sizeof(v->player), "%s", player);
    a->head = 1;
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
            if (s_queue_at && plg_mono_ms() - s_queue_at < QUEUE_MS) {
                tell_rows(a);
                continue;
            }
            snprintf(a->path, sizeof(a->path), "%s", QUEUE_PATH);
        }
        if (!a->late && plg_mono_ms() - a->at > APP_WAIT_MS) {
            refuse(a->id, a->kind == ASK_NOW || a->kind == ASK_SPEAKERS ? "Asking Spotify" : "Spotify is slow: try again");
            a->late = 1;
            if (!a->sent) ask_free(a);
        } else if (!a->sent && a->kind >= ASK_PAGE && (a->kind == ASK_COVER || (have_access() && !resting()))) {
            a->sent = 1;
            int bad = a->kind == ASK_COVER ? fetch_start(F_ASK + i, P_APP, "GET", a->path, NULL, 0)
                                           : api_start(F_ASK + i, P_APP, "GET", a->path, NULL);
            if (bad) ask_end(a, "The Hub cannot ask Spotify");
        }
    }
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
            : a->kind == ASK_PAGE && (code == 403 || code == 404) ? "Spotify does not show this list" : m);
    } else if (a->kind == ASK_PAGE) {
        a->sent = 0; /* its rows go out with the next round */
        queue_keep(body);
        if (a->late) ask_free(a);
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
    char key[20], id[80], player[12];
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
        const nav_t *v = nav_of(slot, 0);
        str(p, "h", id, sizeof(id));
        if (!v || strcmp(id, "queue") != 0 || strcmp(v->player, player) != 0) return "Open the list again";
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
        refuse(m->id, why);
    } else if (a.kind == ASK_COVER && s_cover_len && strcmp(s_cover_img, a.path) == 0 && s_cover_size == a.rows) {
        tell_cover(a.id, a.row);
    } else if (a.kind) {
        s_ask[i] = a;
    }
}
