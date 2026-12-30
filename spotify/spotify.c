/* What plays on a Spotify Connect speaker, over Spotify's Web API:
 * https://developer.spotify.com/documentation/web-api
 *
 * The Hub signs in once to the user's account, with the user's own Client ID (OAuth with PKCE: no secret).
 * An account has one player, on one speaker at a time; a device names its speaker. A speaker is in Spotify's
 * list only after it was used, and may leave it when it is off.
 *
 * Every question goes through the Hub's hub_fetch, one process each: it checks the server's certificate. The
 * sign-in goes to it in files, not on its command line. Spotify allows an account a number of questions
 * that it does not tell, for all of the user's apps together: so nothing is asked unless an activity with such a
 * device runs, an app is open or a key was pressed, and never more than DAY_MAX a day, commands aside.
 *
 * There is no volume, mute or power here: a speaker's level can be that of an amplifier.
 * What an app on a remote asks is in app.h. */
#include "../common/plugin.h"
#include "../common/hub_devices.h"
#include "../common/events.h"
#include "bearssl.h"
#include "json.h"

#define ID "spotify"
#ifndef API
#define API "https://api.spotify.com"
#define ACCOUNTS "https://accounts.spotify.com"
#endif
#ifndef HUB_FETCH
#define HUB_FETCH "/data/harmony/bin/hub_fetch"
#endif
#define RETURN_TO "http%3A%2F%2F127.0.0.1%3A8898%2F" /* where the browser goes after signing in: nothing is there */
#define SCOPES "user-read-playback-state%20user-modify-playback-state%20user-read-recently-played%20user-top-read%20" \
               "user-library-read%20user-follow-read%20playlist-read-private"
#define SCOPE_WAKE "%20streaming" /* only with a speaker's address: see wake_next() */
#ifndef DAY_MAX
#define DAY_MAX 4000              /* questions a day that no key asked for; from half of it on they come slowly */
#endif
#ifndef POLL_APP_MS
#define POLL_APP_MS 5000          /* what plays is asked for this often while an app shows it, */
#define POLL_PLAY_MS 15000        /* while music plays, */
#define POLL_IDLE_MS 60000        /* and otherwise */
#endif
#ifndef MISSING_MS
#define MISSING_MS 10000          /* a speaker that is not in the list may still be starting: ask again, */
#endif
#define MISSING_FOR_MS 180000     /* for this long, then as often as POLL_IDLE_MS */
#ifndef WAKE_LOOK_MS
#define WAKE_LOOK_MS 1000         /* a speaker that was signed in: is it in the list now? */
#endif
#define WAKE_LOOKS 5
#define WAKE_TRIES 3              /* sign-ins that did not bring it into the list */
#ifndef SETTLE_MS
#define SETTLE_MS 700             /* after a command: the first look at what it did, */
#define SETTLED_MS 2500           /* until then Spotify may still tell the state before it; then a second look */
#endif
#ifndef ANSWER_MS
#define ANSWER_MS 12000
#endif
#ifndef JOB_TTL_MS
#define JOB_TTL_MS 8000           /* a command that waited this long is dropped, */
#endif
#define OFF_TTL_MS 30000          /* but not the pause at the end of an activity */
#ifndef RETRY_MS
#define RETRY_MS 5000             /* no answer: ask again after this, doubled up to RETRY_MAX_MS */
#endif
#define RETRY_MAX_MS 60000
#ifndef BREAK_MS
#define BREAK_MS 30000            /* Spotify asks for a break; hub_fetch does not tell for how long. Doubled with each one in a row, */
#define QUOTA_MS 900000           /* and when the quota is used up, */
#endif
#define BREAK_MAX_MS 7200000      /* up to this */
#ifndef TOGGLE_OLD_MS
#define TOGGLE_OLD_MS 5000        /* what a key turns around may be known for this long, or else it looks first */
#endif
#ifndef KEEP_MS
#define KEEP_MS 300000            /* a sign-in that could not be saved: try again */
#endif
#ifndef STATE_HEARTBEAT_MS
#define STATE_HEARTBEAT_MS 25000  /* a report at least this often: the Hub wants one every 30 s */
#endif
#define STATE_COALESCE_MS 2000    /* at most one report in this time: the Hub refuses a second one within 1 s */
#define PLAY_SEEN_MS 10000        /* Spotify may need this long to say that a Play plays */
#ifndef PAIR_MS
#define PAIR_MS 27000             /* less than the manifest's timeout_s */
#endif
#ifndef KEY_MS
#define KEY_MS 30000              /* what plays is asked for this long after a key without an activity, */
#define APP_MS 10000              /* and after a question of an app */
#endif
#define JUMP_S 3                  /* a position this far from where it would have run to is a seek */
#define RESTART_S 5               /* Previous later than this in a song goes to its start */
#define SIGN_IN_S (180 * 86400L)  /* how long a sign-in lasts */
#define MAX_DEVS 16
#define MAX_SPEAKERS 24
#define QUEUE_LEN 16
#define BODY_MAX (512 * 1024)     /* the most bytes of an answer */

typedef struct { char id[64], name[HUB_MEDIA_TEXT + 1]; } speaker_t;
enum { STOPPED, PAUSED, PLAYING };

/* The account's one player */
typedef struct {
    speaker_t on;             /* the speaker it is on, id empty: none */
    int state, shuffle, repeat; /* repeat: 0 off, 1 all, 2 one */
    char title[HUB_MEDIA_TEXT + 1], artist[HUB_MEDIA_TEXT + 1], album[HUB_MEDIA_TEXT + 1], img[200];
    long elapsed, duration;   /* seconds, -1 not known; elapsed as of at */
    uint64_t at;
} now_t;

typedef struct {
    char id[64], want[128], addr[128];
    int report;
} dev_t_;

enum { J_PLAY, J_TOGGLE, J_PAUSE, J_OFF, J_NEXT, J_PREVIOUS, J_SHUFFLE, J_REPEAT, J_SEEK };
static const char *const JOBS[] = {"Play", "PlayPause", "Pause", "PowerOff", "Next", "Previous", "Shuffle", "Repeat", "Seek"};
typedef struct {
    int what, arg, again;     /* arg -1: turn it around */
    char want[128];           /* the speaker's name, or its id after a choice in an app */
    uint64_t at, due;         /* due: not before this */
} job_t;

/* A question on its way: a hub_fetch */
enum { F_CMD, F_POLL, F_WAKE, F_ASK, FETCHES = F_ASK + 3 };
enum { P_CODE, P_TOKEN, P_SPEAKERS, P_NOW, P_COMMAND, P_APP, P_ME, P_INFO, P_ADD };
typedef struct {
    int fd, what;             /* fd -1: free */
    pid_t pid;
    char *buf;
    size_t n, room;
    uint64_t at;
} fetch_t;

static fetch_t s_fetch[FETCHES];
static char s_tmp[64];        /* the folder of its files */
static now_t s_now;
static uint64_t s_now_got;    /* when s_now came, 0: not known */
static speaker_t s_sp[MAX_SPEAKERS];
static int s_nsp;
static uint64_t s_sp_got, s_sp_due, s_now_due, s_look_at; /* s_look_at: the second look after a command, 0 none */
static uint64_t s_missing_at; /* since when the speaker in use is not in the list, 0: it is */
static uint64_t s_cmd_at, s_play_at; /* the last command; the last Play, 0 after a Pause, */
static char s_play_on[64];    /* and its speaker */
static dev_t_ s_dev[MAX_DEVS];
static int s_ndev;
static job_t s_q[QUEUE_LEN], s_sent;
static int s_qlen;
static long s_seek;           /* seconds not sent yet; one seek is on its way at a time */
static char s_seek_want[128];
static uint64_t s_seek_at, s_seek_since; /* since: the press that they began with, 0: it was told that nothing plays */

static char s_client[40];     /* the Client ID in use */
static char s_refresh[1200], s_access[1200]; /* the sign-in, empty: none; and what it gives for an hour */
static uint64_t s_access_until;
static int s_streams;         /* it has the right to sign a speaker in */
static int s_barred;          /* answers 401 in a row */
static long s_signed_at;
static char s_verifier[48];   /* the secret behind the link that was given */
static char s_code[1024];     /* what the browser brought back, until it was exchanged */
static uint32_t s_code_used;  /* the last one that was tried */
static int s_refused;         /* Spotify did not take it, and nobody was told */
static uint64_t s_keep_at;    /* the sign-in is not saved: try again then, 0: it is */
static char s_trouble[200];   /* why Spotify does not do what it should, empty: it does */
static uint64_t s_retry_at, s_rest_until;
static int s_retry_ms = RETRY_MS, s_rest_quota, s_rest_n; /* s_rest_n: breaks in a row */
static uint64_t s_day_at;
static long s_day_n;
static uint64_t s_key_until, s_app_until;

static dev_t_ s_waking;       /* the speaker being signed in */
static int s_wake_due, s_wake_play, s_wake_looks, s_wake_n;
static char s_wake_why[300];  /* why that failed */

static int s_sock = -1;       /* the plugin's datagram socket, for the answers to commands */
static int s_state_on, s_dirty;
static int s_media = -1;      /* the Hub takes the media fields: 1, 0, -1 not known yet */
static uint64_t s_media_next, s_reported;
static uint64_t s_pair_until, s_pair_at; /* the Connect button waits for an answer */
static int s_pair_check;
static struct { char want[128]; int fwd, active, scanned; uint64_t last; } s_scan;

/* ---- The Connect button ---- */

/* plg_status() has no room for the link */
static void pair_end(int ok, const char *msg) {
    static char esc[1600], text[1800];
    if (!s_pair_until) return;
    s_pair_until = 0;
    mkdir("/tmp/plugins", 0755);
    plg_json_escape(msg, esc, sizeof(esc));
    snprintf(text, sizeof(text), "{\"ok\": %s, \"action\": \"start_pair\", \"stage\": \"%s\", \"message\": \"%s\"}\n", ok ? "true" : "false", ok ? "done" : "error", esc);
    plg_write_file("/tmp/plugins/" ID ".status", text, 0644);
}

/* ---- What Spotify allows ---- */

static uint32_t sum_of(uint32_t sum, const char *p) {
    for (; *p; p++) sum = (sum ^ (unsigned char)*p) * 16777619u;
    return sum;
}
#define SUM_START 2166136261u

static const char *clock_at(uint64_t at) {
    static char s[16];
    uint64_t now = plg_mono_ms();
    time_t t = time(NULL) + (time_t)(at > now ? (at - now + 59999) / 1000 : 0);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(s, sizeof(s), "%d:%02d %s", tm.tm_hour % 12 ? tm.tm_hour % 12 : 12, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
    return s;
}

static int resting(void) {
    return plg_mono_ms() < s_rest_until;
}

/* Questions that no key asked for */
static int day_over(void) {
    uint64_t now = plg_mono_ms();
    if (!s_day_at || now - s_day_at >= 86400000) {
        s_day_at = now;
        s_day_n = 0;
    }
    return s_day_n >= DAY_MAX;
}

/* Why Spotify cannot be asked anything now, NULL: it can */
static const char *why_not(void) {
    static char s[160];
    if (!s_ndev) return "Add a Spotify Speaker device on the Hub first";
    if (!s_client[0]) return "Set the Client ID in the device's settings";
    if (!s_refresh[0]) return s_signed_at ? "Sign in to Spotify again: Connect, in the device's settings" : "Sign in to Spotify first: Connect, in the device's settings";
    if (resting()) {
        snprintf(s, sizeof(s), s_rest_quota ? "Spotify's limit is used up. Next try at %s" : "Spotify asks for a break. Next try at %s", clock_at(s_rest_until));
        return s;
    }
    return NULL;
}

/* ---- Files that stay: the sign-in, and the secret behind a link ---- */

static const char *data_file(const char *name) {
    static char p[220];
    snprintf(p, sizeof(p), "%s/%s", plg_data_dir(ID), name);
    return p;
}

/* Line i of text, empty when missing or too long */
static void line_of(const char *text, int i, char *out, size_t sz) {
    out[0] = '\0';
    while (i-- > 0 && text) text = strchr(text, '\n') ? strchr(text, '\n') + 1 : NULL;
    size_t n = text ? strcspn(text, "\n") : 0;
    if (n && n < sz) snprintf(out, sz, "%.*s", (int)n, text);
}

static void sign_in_keep(void) {
    char text[1400];
    snprintf(text, sizeof(text), "%s\n%s\n%ld\n%lu\n", s_client, s_refresh, s_signed_at, (unsigned long)s_code_used);
    int bad = plg_write_file(data_file("sign-in"), text, 0600) != 0;
    if (bad && !s_keep_at) printf("[-] " ID ": cannot keep the sign-in: %s\n", strerror(errno));
    if (!bad && s_keep_at) printf("[+] " ID ": the sign-in is kept now\n");
    s_keep_at = bad ? plg_mono_ms() + KEEP_MS : 0;
}

/* The sign-in and the link of the Client ID in use */
static void sign_in_load(void) {
    char text[1400], one[40], n[24];
    s_refresh[0] = s_access[0] = s_verifier[0] = '\0';
    s_signed_at = 0;
    s_code_used = 0;
    if (plg_read_file(data_file("sign-in"), text, sizeof(text)) > 0) {
        line_of(text, 0, one, sizeof(one));
        if (strcmp(one, s_client) == 0) {
            line_of(text, 1, s_refresh, sizeof(s_refresh));
            line_of(text, 2, n, sizeof(n));
            s_signed_at = atol(n);
            line_of(text, 3, n, sizeof(n));
            s_code_used = (uint32_t)strtoul(n, NULL, 10);
        }
    }
    if (plg_read_file(data_file("link"), text, sizeof(text)) > 0) {
        line_of(text, 0, one, sizeof(one));
        if (strcmp(one, s_client) == 0) line_of(text, 1, s_verifier, sizeof(s_verifier));
    }
}

/* n bytes as base64 for an address: without padding */
static void base64_url(const unsigned char *in, size_t n, char *out, size_t sz) {
    plg_base64(in, n, out, sz);
    for (char *c = out; *c; c++) {
        if (*c == '+') *c = '-';
        else if (*c == '/') *c = '_';
        else if (*c == '=') *c = '\0';
    }
}

/* The link to sign in with; the same one until it was used */
static const char *link_text(void) {
    static char s[1000];
    unsigned char raw[32];
    int wake = 0;
    for (int i = 0; i < s_ndev; i++) wake |= s_dev[i].addr[0] != 0;
    char text[100], sum[48];
    if (!s_verifier[0]) {
        if (plg_random(raw, sizeof(raw)) != 0) return "The Hub has no random numbers yet: try again";
        base64_url(raw, sizeof(raw), s_verifier, sizeof(s_verifier));
        snprintf(text, sizeof(text), "%s\n%s\n", s_client, s_verifier);
        if (plg_write_file(data_file("link"), text, 0600) != 0) printf("[-] " ID ": cannot keep the link: %s\n", strerror(errno));
    }
    br_sha256_context sha;
    br_sha256_init(&sha);
    br_sha256_update(&sha, s_verifier, strlen(s_verifier));
    br_sha256_out(&sha, raw);
    base64_url(raw, sizeof(raw), sum, sizeof(sum));
    snprintf(s, sizeof(s), "%s 1. Open this link in a browser and agree: " ACCOUNTS "/authorize?response_type=code&client_id=%s&redirect_uri=%s"
             "&code_challenge_method=S256&code_challenge=%s&scope=%s%s 2. The browser ends on a page that does not load. That is right: copy its address. "
             "3. Put it into \"Address after signing in\", save the device, and press Connect again within 10 minutes.", s_refresh[0] ? "To sign the speaker in, the Hub needs one more right." : "Not signed in yet.",
             s_client, RETURN_TO, sum, SCOPES, wake ? SCOPE_WAKE : "");
    return s;
}

/* ---- Questions to Spotify ---- */

static const char *tmp_file(char kind, int i) {
    static char p[3][80];
    static int k;
    k = (k + 1) % 3;
    snprintf(p[k], sizeof(p[k]), "%s/%c%d", s_tmp, kind, i);
    return p[k];
}

static void fetch_close(int i) {
    fetch_t *f = &s_fetch[i];
    if (f->fd >= 0) close(f->fd);
    if (f->pid > 0) {
        kill(f->pid, SIGKILL);
        while (waitpid(f->pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    free(f->buf);
    *f = (fetch_t){.fd = -1};
    unlink(tmp_file('h', i)); /* the sign-in is in them */
    unlink(tmp_file('d', i));
}

/* 0 when it is on its way. data NULL: none. signed_in: with the access token */
static int fetch_start(int i, int what, const char *method, const char *url, const char *data, int signed_in) {
    char head[1400], *arg[24];
    const char *hf = tmp_file('h', i), *df = tmp_file('d', i), *sf = tmp_file('s', i);
    int p[2], n = 0;
    fetch_close(i);
    unlink(sf);
    snprintf(head, sizeof(head), "User-Agent: Harmony-NG\n%s%s%s%s%s", signed_in ? "Authorization: Bearer " : "", signed_in ? s_access : "", signed_in ? "\n" : "",
             data ? "Content-Type: " : "", !data ? "" : data[0] == '{' ? "application/json\n" : "application/x-www-form-urlencoded\n");
    if (plg_write_file(hf, head, 0600) != 0 || (data && plg_write_file(df, data, 0600) != 0) || pipe(p) != 0) return -1;
    static const char *const fixed[] = {HUB_FETCH, "--ca", "/data/harmony/cacert.pem", "--max", "524287", "--no-redirect", "-o", "-"};
    for (size_t k = 0; k < sizeof(fixed) / sizeof(fixed[0]); k++) arg[n++] = (char *)fixed[k];
    arg[n++] = "-T", arg[n++] = what == P_INFO || what == P_ADD ? "4" : "10";
    arg[n++] = "-X", arg[n++] = (char *)method;
    arg[n++] = "--header-file", arg[n++] = (char *)hf;
    if (data) arg[n++] = "--data-file", arg[n++] = (char *)df;
    arg[n++] = "--status-file", arg[n++] = (char *)sf;
    arg[n++] = (char *)url;
    arg[n] = NULL;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        dup2(p[1], 1);
        int none = open("/dev/null", O_RDWR);
        dup2(none, 0);
        dup2(none, 2);
        for (int fd = 3; fd < 64; fd++) close(fd);
        setenv("LD_LIBRARY_PATH", "/data/harmony/lib", 1);
        execv(arg[0], arg);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return -1;
    }
    s_fetch[i] = (fetch_t){.fd = p[0], .what = what, .pid = pid, .at = plg_mono_ms()};
    if (signed_in) {
        day_over();
        s_day_n++;
    }
    return 0;
}

/* path of the Web API */
static int api_start(int i, int what, const char *method, const char *path, const char *data) {
    char url[900];
    int n = snprintf(url, sizeof(url), API "%s", path);
    return n > 0 && (size_t)n < sizeof(url) ? fetch_start(i, what, method, url, data, 1) : -1;
}

static void fetch_done(int i, int what, uint64_t at, int code, const char *body, size_t len);

/* After poll(): the answer is over when hub_fetch ends */
static void fetch_read(int i) {
    fetch_t *f = &s_fetch[i];
    if (f->room - f->n < 4096) {
        char *more = f->room < BODY_MAX ? realloc(f->buf, f->room + 16384) : NULL;
        if (!more) {
            uint64_t at = f->at;
            int what = f->what;
            fetch_close(i);
            fetch_done(i, what, at, 0, "", 0);
            return;
        }
        f->buf = more;
        f->room += 16384;
    }
    ssize_t n = read(f->fd, f->buf + f->n, f->room - f->n - 1);
    if (n < 0 && errno == EINTR) return;
    if (n > 0) {
        f->n += (size_t)n;
        return;
    }
    fetch_t done = *f;
    char st[400];
    const char *p;
    f->buf = NULL;
    f->pid = 0;
    fetch_close(i);
    done.buf[done.n] = '\0';
    while (waitpid(done.pid, NULL, 0) < 0 && errno == EINTR) {}
    int code = plg_read_file(tmp_file('s', i), st, sizeof(st)) > 0 && (p = strstr(st, "status=")) ? atoi(p + 7) : 0;
    if (code / 100 == 2 && (p = strstr(st, "error=")) && p[6] && p[6] != '\n') code = 0; /* the answer was cut */
    fetch_done(i, done.what, done.at, code, done.buf, done.n);
    free(done.buf);
}

/* ---- Speakers ---- */

static const char *follow(const char *want);
static const char *push(const char *want, int what, int arg);
static void command_out(void);
static void play_sent(uint64_t now);
static int have_access(void);
static int common_answer(int code, const char *body);

static int is_it(const speaker_t *s, const char *want) {
    return want[0] && s->id[0] && (strcmp(s->id, want) == 0 || strcasecmp(s->name, want) == 0);
}

/* The speaker a device names. NULL: Spotify does not list it */
static const speaker_t *speaker(const char *want) {
    if (is_it(&s_now.on, want)) return &s_now.on;
    for (int i = 0; i < s_nsp; i++) if (is_it(&s_sp[i], want)) return &s_sp[i];
    return NULL;
}

/* The player is on this speaker */
static int ours(const char *want) {
    return s_now_got && is_it(&s_now.on, want);
}

static long elapsed_now(void) {
    if (s_now.elapsed < 0) return -1;
    long s = s_now.elapsed + (s_now.state == PLAYING ? (long)((plg_mono_ms() - s_now.at) / 1000) : 0);
    return s_now.duration >= 0 && s > s_now.duration ? s_now.duration : s;
}

/* An id as Spotify writes it: it goes into addresses as it is */
static int id_ok(const char *id) {
    return id[0] && !id[strspn(id, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")];
}

static int speaker_read(const char *o, speaker_t *s) {
    memset(s, 0, sizeof(*s));
    str(o, "id", s->id, sizeof(s->id));
    text_of(o, "name", s->name, sizeof(s->name));
    if (strlen(s->name) == 40 && strspn(s->name, "0123456789abcdef") == 40) snprintf(s->name, sizeof(s->name), "Unnamed Speaker %.4s", s->id); /* that is its id */
    if (!id_ok(s->id)) s->id[0] = '\0';
    return s->id[0] != 0;
}

static void on_speakers(const char *body) {
    const char *arr = val(body, "devices");
    speaker_t s;
    s_nsp = 0;
    for (const char *o = item(arr, NULL); o && s_nsp < MAX_SPEAKERS; o = item(arr, o)) if (speaker_read(o, &s)) s_sp[s_nsp++] = s;
    s_sp_got = plg_mono_ms();
    s_dirty = 1;
    s_wake_due = s_fetch[F_WAKE].fd < 0;
}

/* ---- What plays ---- */

/* The names of an array of artists, with commas */
static void names_of(const char *arr, char *out, size_t sz) {
    char all[600] = "", one[HUB_MEDIA_TEXT + 1];
    size_t n = 0;
    for (const char *o = item(arr, NULL); o && n + sizeof(one) + 4 < sizeof(all); o = item(arr, o)) {
        text_of(o, "name", one, sizeof(one));
        if (one[0]) n += (size_t)snprintf(all + n, sizeof(all) - n, "%s%s", n ? ", " : "", one);
    }
    hub_media_text(all, out, sz);
}

/* The smallest of the pictures that is not smaller than the app's cover */
static void picture_of(const char *arr, char *out, size_t sz) {
    char url[200];
    long best = 0;
    out[0] = '\0';
    for (const char *o = item(arr, NULL); o; o = item(arr, o)) {
        long w = num(o, "width", 0);
        str(o, "url", url, sizeof(url));
        if (strncmp(url, "https://", 8) != 0 || url[strspn(url, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ:/._-%?=&")]) continue;
        if (out[0] && (w < 92 || (best >= 92 && w >= best))) continue;
        snprintf(out, sz, "%s", url);
        best = w;
    }
}

static void on_now(const char *body, uint64_t asked) {
    now_t n = {.elapsed = -1, .duration = -1};
    const char *o = val(body, "item");
    char mode[16];
    if (asked < s_cmd_at) { /* from before a command */
        s_now_due = plg_mono_ms();
        return;
    }
    n.at = plg_mono_ms();
    if (speaker_read(val(body, "device"), &n.on)) {
        long at = num(body, "progress_ms", -1), len = num(o, "duration_ms", -1);
        n.state = yes(body, "is_playing") ? PLAYING : o ? PAUSED : STOPPED;
        n.shuffle = yes(body, "shuffle_state");
        str(body, "repeat_state", mode, sizeof(mode));
        n.repeat = strcmp(mode, "context") == 0 ? 1 : strcmp(mode, "track") == 0 ? 2 : 0;
        n.duration = len > 0 ? len / 1000 : -1;
        n.elapsed = at >= 0 && len > 0 ? at / 1000 : -1;
        const char *show = val(o, "show"), *album = val(o, "album"); /* a podcast has a show */
        text_of(o, "name", n.title, sizeof(n.title));
        if (show) text_of(show, "publisher", n.artist, sizeof(n.artist));
        else names_of(val(o, "artists"), n.artist, sizeof(n.artist));
        text_of(show ? show : album, "name", n.album, sizeof(n.album));
        picture_of(val(show ? o : album, "images"), n.img, sizeof(n.img));
    }
    if (n.at < s_cmd_at + SETTLED_MS && strcmp(n.on.id, s_now.on.id) == 0) { /* it may not know the command yet */
        n.state = s_now.state;
        n.shuffle = s_now.shuffle;
        n.repeat = s_now.repeat;
    }
    long was = elapsed_now(), is = n.elapsed;
    if (!s_now_got || strcmp(n.on.id, s_now.on.id) != 0 || n.state != s_now.state || n.duration != s_now.duration || strcmp(n.title, s_now.title) != 0 ||
        strcmp(n.artist, s_now.artist) != 0 || strcmp(n.album, s_now.album) != 0 || (is < 0) != (was < 0) || is > was + JUMP_S || is < was - JUMP_S) s_dirty = 1;
    s_now = n;
    s_now_got = n.at;
}

static void forget_now(void) {
    memset(&s_now, 0, sizeof(s_now));
    s_now.elapsed = s_now.duration = -1;
    s_now_got = s_sp_got = 0;
    s_nsp = 0;
    s_dirty = 1;
}

#include "app.h"

/* ---- Signing in ---- */

static void trouble(const char *why) {
    if (strcmp(why, s_trouble) != 0) printf("[-] " ID ": %s\n", why); /* once, not at every try */
    snprintf(s_trouble, sizeof(s_trouble), "%s", why);
    s_retry_at = plg_mono_ms() + (uint64_t)s_retry_ms;
    s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
}

static void fine(void) {
    if (s_trouble[0]) printf("[+] " ID ": Spotify answers again\n");
    s_trouble[0] = '\0';
    s_retry_ms = RETRY_MS;
    s_retry_at = 0;
}

/* The code in the address that the browser ended on; also the code alone */
static void code_of(const char *typed, char *out, size_t sz) {
    const char *p = strstr(typed, "code=");
    p = p ? p + 5 : typed;
    size_t n = strspn(p, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-.~%");
    out[0] = '\0';
    if (n > 20 && n < sz && (p != typed || !typed[n])) snprintf(out, sz, "%.*s", (int)n, p);
}

static void use_client(const char *client, const char *typed) {
    if (strcmp(client, s_client) != 0) {
        snprintf(s_client, sizeof(s_client), "%s", client);
        for (int i = 0; i < FETCHES; i++) fetch_close(i);
        s_qlen = 0;
        s_seek = 0;
        s_rest_until = s_keep_at = 0;
        s_rest_n = s_refused = 0;
        s_code[0] = s_trouble[0] = '\0';
        asks_drop("The settings changed");
        forget_now();
        sign_in_load();
    }
    char code[sizeof(s_code)];
    code_of(typed, code, sizeof(code));
    if (code[0] && s_verifier[0] && sum_of(SUM_START, code) != s_code_used) snprintf(s_code, sizeof(s_code), "%s", code);
}

static const char *refused_text(void) {
    static char m[1100];
    snprintf(m, sizeof(m), "Spotify did not take that address: it works once, and for 10 minutes. %s", link_text());
    return m;
}

/* The answer to a code or to the refresh token: tokens, or why not */
static void on_token(int what, int code, const char *body) {
    char access[sizeof(s_access)], refresh[sizeof(s_refresh)], err[40], scope[400];
    str(body, "access_token", access, sizeof(access));
    str(body, "refresh_token", refresh, sizeof(refresh));
    str(body, "error", err, sizeof(err));
    if (what == P_CODE) {
        if (code == 0) {
            trouble("The Hub cannot reach accounts.spotify.com");
            pair_end(0, s_trouble);
            return; /* the code is still good */
        }
        s_code_used = sum_of(SUM_START, s_code);
        s_code[0] = '\0';
    }
    if (code == 200 && access[0] && (refresh[0] || what == P_TOKEN)) {
        long left = num(body, "expires_in", 3600);
        snprintf(s_access, sizeof(s_access), "%s", access);
        str(body, "scope", scope, sizeof(scope));
        s_streams = strstr(scope, "streaming") != NULL;
        s_access_until = plg_mono_ms() + (uint64_t)(left > 120 ? left - 60 : left / 2) * 1000;
        if (what == P_CODE) {
            s_signed_at = (long)time(NULL);
            s_verifier[0] = '\0';
            s_refused = 0;
            unlink(data_file("link"));
            printf("[+] " ID ": signed in to Spotify\n");
        }
        if (refresh[0] && strcmp(refresh, s_refresh) != 0) { /* the one before may no longer work */
            snprintf(s_refresh, sizeof(s_refresh), "%s", refresh);
            sign_in_keep();
        }
        if (!s_barred) fine();
        s_now_due = s_sp_due = 0;
        return;
    }
    if (what == P_CODE) {
        printf("[-] " ID ": Spotify did not take the code (%d %s)\n", code, err);
        s_refused = !s_pair_until; /* a save tries the code at once: the next Connect tells */
        pair_end(0, refused_text());
    } else if (strcmp(err, "invalid_grant") == 0) {
        printf("[-] " ID ": the sign-in has ended\n");
        s_refresh[0] = s_access[0] = '\0';
        if (!s_signed_at) s_signed_at = 1;
        sign_in_keep();
        s_qlen = 0;
        asks_drop(why_not());
        forget_now();
    } else {
        trouble(code ? "Spotify refuses the sign-in: is the Client ID right?" : "The Hub cannot reach accounts.spotify.com");
    }
}

/* ---- What is asked without a key ---- */

static int app_open(void) {
    return plg_mono_ms() < s_app_until;
}

static int wanted(void) {
    return s_act_dev[0] || app_open() || plg_mono_ms() < s_key_until || s_pair_until;
}

static uint64_t now_every(void) {
    if (app_open()) return s_day_n < DAY_MAX / 2 ? POLL_APP_MS : POLL_PLAY_MS;
    return s_now.state == PLAYING && s_day_n < DAY_MAX / 2 ? POLL_PLAY_MS : POLL_IDLE_MS;
}

static int have_access(void) {
    return s_access[0] && plg_mono_ms() < s_access_until;
}

/* The speaker that the running activity, or the app, is about; empty: none */
static const char *in_use(void) {
    const dev_t_ *d = app_dev();
    return s_pick[0] ? s_pick : d ? d->want : "";
}

/* Sees to it that the list of speakers is no older than since. 1: it is */
static int speakers_since(uint64_t since) {
    if (s_sp_got >= since && s_sp_got) return 1;
    s_sp_due = 0;
    return 0;
}

static void poll_next(void) {
    uint64_t now = plg_mono_ms();
    char data[2600];
    if (s_fetch[F_POLL].fd >= 0 || resting() || now < s_retry_at || !s_client[0]) return;
    if (s_code[0]) {
        snprintf(data, sizeof(data), "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s", s_code, RETURN_TO, s_client, s_verifier);
        if (fetch_start(F_POLL, P_CODE, "POST", ACCOUNTS "/api/token", data, 0) != 0) trouble("The Hub cannot start hub_fetch");
        return;
    }
    if (!s_refresh[0] || (!wanted() && !s_qlen)) return;
    if (!have_access()) {
        snprintf(data, sizeof(data), "grant_type=refresh_token&refresh_token=%s&client_id=%s", s_refresh, s_client);
        if (fetch_start(F_POLL, P_TOKEN, "POST", ACCOUNTS "/api/token", data, 0) != 0) trouble("The Hub cannot start hub_fetch");
        return;
    }
    if (day_over() && !s_qlen && !s_seek) return;
    const char *want = s_qlen && s_q[0].what <= J_TOGGLE ? s_q[0].want : in_use();
    int missing = want[0] && s_sp_got && !speaker(want);
    if (!missing) s_missing_at = 0;
    else if (!s_missing_at) s_missing_at = now;
    if (missing && now >= s_sp_got + (now - s_missing_at < MISSING_FOR_MS ? MISSING_MS : POLL_IDLE_MS)) s_sp_due = 0;
    if (want[0] && !missing && !ours(want) && now >= s_sp_got + POLL_IDLE_MS) s_sp_due = 0; /* is it still there? */
    if (now >= s_sp_due && s_now_got) { /* what plays comes first */
        s_sp_due = UINT64_MAX;
        api_start(F_POLL, P_SPEAKERS, "GET", "/v1/me/player/devices", NULL);
        return;
    }
    if (s_look_at && now >= s_look_at) {
        s_look_at = 0;
        s_now_due = now;
    }
    if (s_now_due > now + now_every()) s_now_due = now + now_every(); /* an app was opened */
    if (now < s_now_due) return;
    s_now_due = now + now_every();
    api_start(F_POLL, P_NOW, "GET", "/v1/me/player?additional_types=track,episode", NULL);
}

/* After an answer about what plays: a song's end comes before the next turn */
static void now_at_end(void) {
    long at = elapsed_now();
    if (s_now.state != PLAYING || s_now.duration <= 0 || at < 0) return;
    uint64_t end = plg_mono_ms() + (uint64_t)(s_now.duration - at + 1) * 1000;
    if (end < s_now_due) s_now_due = end;
}

/* ---- Signing a speaker in ----
 * A speaker that was off may be unknown to Spotify until somebody picks it in Spotify's app. The app then gives it a
 * sign-in over the home's network (Spotify's ZeroConf API), and so does this. It starts no music. */

/* host:port, and maybe a path */
static int addr_ok(const char *a) {
    size_t host = strcspn(a, ":/"), port = a[host] == ':' ? strspn(a + host + 1, "0123456789") : 0;
    const char *path = a + host + 1 + port;
    return host && port && port < 6 && (!*path || *path == '/') && !a[strspn(a, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ._-:/")];
}

static void wake_end(const char *why) {
    if (strcmp(why, s_wake_why) != 0) printf("[-] " ID ": %s is not signed in: %s\n", s_waking.want, why);
    snprintf(s_wake_why, sizeof(s_wake_why), "%s", why);
}

/* A field of a form */
static size_t form_add(char *out, size_t n, size_t sz, const char *key, const char *v) {
    n += (size_t)snprintf(out + n, sz - n, "%s%s=", n ? "&" : "", key);
    for (; *v && n + 4 < sz; v++) n += (size_t)snprintf(out + n, sz - n, isalnum((unsigned char)*v) || strchr("-_.", *v) ? "%c" : "%%%02X", (unsigned char)*v);
    return n;
}

static void wake_ask(void) {
    char url[200];
    snprintf(url, sizeof(url), "http://%s?action=getInfo&version=2.10.0", s_waking.addr);
    if (fetch_start(F_WAKE, P_INFO, "GET", url, NULL, 0) != 0) wake_end("the Hub cannot start hub_fetch");
}

/* After each list of speakers without the one that is wanted */
static void wake_next(void) {
    if (!s_wake_due) return;
    s_wake_due = 0;
    int play = s_qlen && s_q[0].what <= J_TOGGLE;
    const char *want = play ? s_q[0].want : in_use();
    const dev_t_ *d = NULL;
    for (int i = 0; i < s_ndev && !d; i++) {
        const dev_t_ *e = &s_dev[i];
        if (e->want[0] && addr_ok(e->addr) && !speaker(e->want) && (s_pair_until || strcasecmp(e->want, want) == 0)) d = e;
    }
    if (!d) {
        s_wake_looks = s_wake_n = 0;
        return;
    }
    if (!s_streams || !have_access() || resting()) return;
    if (s_wake_looks && strcmp(s_waking.addr, d->addr) == 0) {
        if (--s_wake_looks) {
            s_sp_due = plg_mono_ms() + WAKE_LOOK_MS;
        } else {
            s_wake_n++;
            wake_end("it took the sign-in, but Spotify does not list it");
        }
        return;
    }
    s_wake_looks = 0;
    if (s_wake_n >= WAKE_TRIES && !play) return;
    s_waking = *d;
    s_wake_play = play;
    if (s_me[0]) wake_ask();
    else if (api_start(F_WAKE, P_ME, "GET", "/v1/me", NULL) != 0) wake_end("the Hub cannot start hub_fetch");
}

static void wake_answer(int what, int code, const char *body) {
    char m[300], v[HUB_MEDIA_TEXT + 1], client[80], user[80], busy[24];
    static char data[4200];
    if (what == P_ME) {
        if (code == 200) str(body, "id", s_me, sizeof(s_me));
        else common_answer(code, body);
        if (s_me[0]) wake_ask();
        else wake_end("Spotify does not tell whose account this is");
        return;
    }
    if (code != 200) {
        snprintf(m, sizeof(m), code ? "at %s is no Spotify speaker" : "it does not answer at %s", s_waking.addr);
        wake_end(m);
        return;
    }
    if (what == P_ADD) {
        if (num(body, "status", 0) != 101) {
            text_of(body, "statusString", v, sizeof(v));
            snprintf(m, sizeof(m), "it says %s", v[0] ? v : "no");
            wake_end(m);
            return;
        }
        printf("[+] " ID ": %s is signed in\n", s_waking.want);
        s_wake_why[0] = '\0';
        s_wake_looks = WAKE_LOOKS;
        s_sp_due = plg_mono_ms() + WAKE_LOOK_MS;
        return;
    }
    text_of(body, "remoteName", v, sizeof(v));
    if (strcasecmp(v, s_waking.want) != 0) {
        snprintf(m, sizeof(m), "at %s is '%s'", s_waking.addr, v);
        wake_end(m);
        return;
    }
    str(body, "tokenType", v, sizeof(v));
    str(body, "clientID", client, sizeof(client));
    if (strcmp(v, "accesstoken") != 0 || !id_ok(client)) {
        wake_end("it takes a sign-in from Spotify's own apps only");
        return;
    }
    str(body, "activeUser", user, sizeof(user));
    str(body, "availability", busy, sizeof(busy));
    if (!s_wake_play && strcmp(user, s_me) != 0 && (user[0] || strcmp(busy, "BUSY") == 0)) {
        wake_end("somebody else uses it. Play takes it over");
        return;
    }
    size_t n = form_add(data, 0, sizeof(data), "action", "addUser");
    n = form_add(data, n, sizeof(data), "version", "2.10.0");
    n = form_add(data, n, sizeof(data), "tokenType", "accesstoken");
    n = form_add(data, n, sizeof(data), "clientKey", client);
    n = form_add(data, n, sizeof(data), "loginId", s_me);
    n = form_add(data, n, sizeof(data), "userName", s_me);
    form_add(data, n, sizeof(data), "blob", s_access);
    snprintf(m, sizeof(m), "http://%s", s_waking.addr);
    if (fetch_start(F_WAKE, P_ADD, "POST", m, data, 0) != 0) wake_end("the Hub cannot start hub_fetch");
}

/* Answers the Connect button, once what it needs is there */
static void pair_next(void) {
    static char m[1400];
    char names[600] = "";
    size_t n = 0;
    if (!s_pair_until || s_pair_check) return;
    if (!s_ndev) {
        pair_end(0, "Save the device with your Client ID first, then press Connect again");
    } else if (!s_client[0]) {
        pair_end(0, "Set the Client ID in the device's settings: 32 letters and digits, from your app on developer.spotify.com");
    } else if (s_code[0]) {
        return; /* it is on its way */
    } else if (s_refused) {
        s_refused = 0;
        pair_end(0, refused_text());
    } else if (!s_refresh[0]) {
        pair_end(1, link_text());
    } else if (resting()) {
        pair_end(0, why_not());
    } else if (s_trouble[0] && !s_access[0]) {
        pair_end(0, s_trouble);
    } else if (speakers_since(s_pair_at)) {
        for (int i = 0; i < s_ndev; i++) {
            if (!s_dev[i].addr[0]) continue;
            if (!addr_ok(s_dev[i].addr)) pair_end(0, "The speaker's address needs its port, such as 192.168.1.20:9590/zc");
            else if (!s_streams) pair_end(1, link_text());
            if (!s_pair_until) return;
        }
        for (int i = 0; i < s_nsp && n + HUB_MEDIA_TEXT + 4 < sizeof(names); i++) n += (size_t)snprintf(names + n, sizeof(names) - n, "%s%s", n ? ", " : "", s_sp[i].name);
        char until[240] = "";
        if (s_signed_at > 1000000000) {
            time_t end = s_signed_at + SIGN_IN_S;
            struct tm tm;
            localtime_r(&end, &tm);
            strftime(until, sizeof(until), " Spotify ends the sign-in on %B %e, %Y.", &tm);
        }
        if (s_keep_at) snprintf(until + strlen(until), sizeof(until) - strlen(until), " But the Hub cannot save the sign-in, and loses it at its next restart: is its storage full? See the plugin's log.");
        for (int i = 0; i < s_ndev; i++) {
            const dev_t_ *d = &s_dev[i];
            if (speaker(d->want)) continue;
            if (d->want[0] && d->addr[0]) {
                if (!s_wake_why[0]) return; /* it is being signed in */
                snprintf(m, sizeof(m), "The Hub is signed in, but Spotify does not list '%s', and the Hub could not sign it in: %s. Spotify lists: %s.%s", d->want, s_wake_why, n ? names : "nothing", until);
            } else if (d->want[0]) snprintf(m, sizeof(m), "Signed in, but Spotify does not list '%s' now. Is it on? If it is, play something on it once from the Spotify app. Spotify lists: %s.%s", d->want, n ? names : "nothing", until);
            else snprintf(m, sizeof(m), "Signed in. Now set the speaker in the device's settings. Spotify lists: %s.%s", n ? names : "nothing, play something on it once from the Spotify app", until);
            pair_end(0, m);
            return;
        }
        snprintf(m, sizeof(m), "Signed in, and %s found.%s", s_ndev == 1 ? "the speaker was" : "all speakers were", until);
        pair_end(!s_keep_at, m);
    }
}

/* ---- Commands ---- */

/* What a command changed is asked for soon, and once more when Spotify has settled */
static void command_out(void) {
    s_cmd_at = plg_mono_ms();
    s_now_due = s_cmd_at + SETTLE_MS;
    s_look_at = s_cmd_at + SETTLED_MS + 200;
    s_dirty = 1;
}

static int command(const char *method, const char *path, const char *data) {
    if (api_start(F_CMD, P_COMMAND, method, path, data) != 0) return -1;
    command_out();
    return 0;
}

static void play_sent(uint64_t now) {
    s_now.state = PLAYING;
    s_play_at = now;
    snprintf(s_play_on, sizeof(s_play_on), "%s", s_now.on.id);
}

static void job_drop(const char *why) {
    if (why) printf("[-] " ID ": %s dropped: %s\n", JOBS[s_q[0].what], why);
    memmove(s_q, s_q + 1, sizeof(job_t) * (size_t)--s_qlen);
}

/* A key that seems to have nothing to do, or that turns something around, may come from an old look: somebody can have
 * used another remote or a phone since. 1: a new look comes first */
static int look_first(uint64_t at, int nothing, int turns) {
    uint64_t now = plg_mono_ms(), age = now - s_now_got;
    int old = s_now_got < at && (nothing || (turns && age > TOGGLE_OLD_MS));
    if (s_now_got && age <= POLL_IDLE_MS + ANSWER_MS && !old) return 0;
    if (s_fetch[F_POLL].fd < 0) s_now_due = now;
    return 1;
}

/* The next command that can go out, or else a seek */
static void flush_out(void) {
    uint64_t now = plg_mono_ms();
    char path[200], data[120];
    while (s_qlen && now - s_q[0].at > (s_q[0].what == J_OFF ? OFF_TTL_MS : JOB_TTL_MS)) job_drop(speaker(s_q[0].want) ? "it waited too long" : "Spotify does not list the speaker");
    if (s_seek && now - s_seek_at > JOB_TTL_MS) s_seek = 0;
    if (s_fetch[F_CMD].fd >= 0 || !have_access() || resting()) return;
    while (s_qlen) {
        job_t *j = &s_q[0];
        if (now < j->due) return;
        int mine = ours(j->want), what = j->what, played = mine && now - s_play_at < PLAY_SEEN_MS && s_play_at && strcmp(s_play_on, s_now.on.id) == 0;
        const speaker_t *sp = speaker(j->want);
        if (what == J_TOGGLE) what = mine && s_now.state == PLAYING ? J_PAUSE : J_PLAY;
        int nothing = what == J_PLAY ? mine && s_now.state == PLAYING : !mine || ((what == J_PAUSE || what == J_OFF) && s_now.state != PLAYING && !played);
        if (look_first(j->at, nothing, j->what == J_TOGGLE || j->arg < 0)) return;
        if (what == J_PLAY && mine) {
            if (nothing) {
                job_drop(NULL);
                continue;
            }
            snprintf(path, sizeof(path), "/v1/me/player/play?device_id=%s", sp->id);
            s_sent = *j;
            if (command("PUT", path, NULL) != 0) return;
            play_sent(now);
        } else if (what == J_PLAY) { /* the music comes to this speaker, and plays */
            if (!sp) { /* it may be starting: see poll_next() */
                speakers_since(j->at);
                return;
            }
            snprintf(data, sizeof(data), "{\"device_ids\":[\"%s\"],\"play\":true}", sp->id);
            speaker_t to = *sp;
            s_sent = *j;
            if (command("PUT", "/v1/me/player", data) != 0) return;
            s_now.on = to;
            play_sent(now);
        } else if (!mine) {
            job_drop(what == J_OFF || what == J_PAUSE ? NULL : "nothing plays on this speaker");
            continue;
        } else if (what == J_PAUSE || what == J_OFF) {
            if (nothing) {
                job_drop(NULL);
                continue;
            }
            snprintf(path, sizeof(path), "/v1/me/player/pause?device_id=%s", sp->id);
            s_sent = *j;
            if (command("PUT", path, NULL) != 0) return;
            s_now.elapsed = elapsed_now();
            s_now.at = now;
            s_now.state = PAUSED;
            s_play_at = 0;
        } else {
            static const char *const modes[] = {"off", "context", "track"};
            const char *method = "PUT";
            int arg = j->arg >= 0 ? j->arg : what == J_SHUFFLE ? !s_now.shuffle : (s_now.repeat + 1) % 3;
            if (what == J_PREVIOUS && elapsed_now() > RESTART_S) snprintf(path, sizeof(path), "/v1/me/player/seek?position_ms=0&device_id=%s", sp->id);
            else if (what == J_SHUFFLE) snprintf(path, sizeof(path), "/v1/me/player/shuffle?state=%s&device_id=%s", arg ? "true" : "false", sp->id);
            else if (what == J_REPEAT) snprintf(path, sizeof(path), "/v1/me/player/repeat?state=%s&device_id=%s", modes[arg], sp->id);
            else snprintf(path, sizeof(path), "/v1/me/player/%s?device_id=%s", what == J_NEXT ? "next" : "previous", sp->id), method = "POST";
            s_sent = *j;
            if (command(method, path, NULL) != 0) return;
            if (what == J_NEXT || what == J_PREVIOUS) { /* a second press at once goes to the song before */
                s_now.elapsed = s_now.elapsed < 0 ? -1 : 0;
                s_now.at = now;
                s_seek = 0; /* seconds not sent yet were meant for the song before this */
            }
            if (what == J_SHUFFLE) s_now.shuffle = arg;
            if (what == J_REPEAT) s_now.repeat = arg;
        }
        printf("[+] " ID ": %s\n", JOBS[s_sent.what]);
        job_drop(NULL);
        return;
    }
    if (!s_seek) return;
    long at = elapsed_now(), to = at + s_seek;
    int nothing = !ours(s_seek_want) || at < 0;
    if (look_first(s_seek_since, nothing, 0)) return;
    s_seek = 0;
    if (nothing) {
        if (s_seek_since) printf("[-] " ID ": Seek dropped: nothing plays on this speaker\n"); /* once for a held key */
        s_seek_since = 0;
        return;
    }
    if (to < 0) to = 0;
    if (s_now.duration > 1 && to > s_now.duration - 1) to = s_now.duration - 1;
    snprintf(path, sizeof(path), "/v1/me/player/seek?position_ms=%ld&device_id=%s", to * 1000, s_now.on.id);
    s_sent = (job_t){.what = J_SEEK, .again = 1};
    if (command("PUT", path, NULL) != 0) return;
    s_now.elapsed = to;
    s_now.at = now;
}

/* This and the functions below that take a command: NULL when it was taken, else why not */
static const char *push(const char *want, int what, int arg) {
    if (what == J_PAUSE || what == J_OFF) { /* a Play that still waits is over */
        int n = 0;
        for (int k = 0; k < s_qlen; k++) if (strcmp(s_q[k].want, want) != 0 || (s_q[k].what != J_PLAY && s_q[k].what != J_TOGGLE)) s_q[n++] = s_q[k];
        s_qlen = n;
    }
    if (s_qlen == QUEUE_LEN) return "too many commands waiting";
    job_t *j = &s_q[s_qlen++];
    *j = (job_t){.what = what, .arg = arg, .at = plg_mono_ms()};
    snprintf(j->want, sizeof(j->want), "%s", want);
    return NULL;
}

static const char *seek_step(const char *want, long seconds, int repeat) {
    uint64_t now = plg_mono_ms();
    if (!repeat || now - s_seek_at > PLG_STALE_REPEAT_MS) s_seek_since = now;
    if (strcmp(s_seek_want, want) != 0) s_seek = 0;
    snprintf(s_seek_want, sizeof(s_seek_want), "%s", want);
    s_seek += seconds;
    s_seek_at = now;
    return NULL;
}

/* ---- The Hub's device list ---- */

static inv_t s_inv = {.fd = -1};
static dev_t_ s_found[MAX_DEVS]; /* the devices of the list being read */
static int s_nfound;
static char s_found_client[40], s_found_typed[1500];

static void inv_device(const char *dev, const char *cfg) {
    char v[64], client[40];
    static char typed[1500];
    if (s_nfound == MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    dev_t_ *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    if (!d->id[0]) return;
    plg_json_str(cfg, "speaker", d->want, sizeof(d->want));
    char addr[160];
    plg_json_str(cfg, "address", addr, sizeof(addr));
    snprintf(d->addr, sizeof(d->addr), "%s", addr + (strncmp(addr, "http://", 7) == 0 ? 7 : 0));
    plg_json_str(dev, "stateSource", v, sizeof(v));
    d->report = strcmp(v, "plugin") == 0;
    s_nfound++;
    plg_json_str(cfg, "client_id", client, sizeof(client));
    plg_json_str(cfg, "sign_in", typed, sizeof(typed));
    if (strlen(client) != 32 || !id_ok(client)) return;
    if (!s_found_client[0]) strcpy(s_found_client, client); /* shortcut: one account, that of the first device */
    if (typed[0] && strcmp(client, s_found_client) == 0) {
        char code[sizeof(s_code)];
        code_of(typed, code, sizeof(code));
        if (!s_found_typed[0] || (code[0] && sum_of(SUM_START, code) != s_code_used)) strcpy(s_found_typed, typed);
    }
}

static void inv_done(void) {
    if (s_nfound != s_ndev || memcmp(s_dev, s_found, sizeof(dev_t_) * (size_t)s_ndev) != 0) {
        s_dirty = 1;
        s_sp_due = 0;
    }
    memcpy(s_dev, s_found, sizeof(s_dev));
    s_ndev = s_nfound;
    s_act_stale = 1;
    use_client(s_found_client, s_found_typed);
    if (s_pair_until && s_pair_check) {
        s_pair_check = 0;
        s_retry_at = 0;
        s_retry_ms = RETRY_MS;
    }
}

/* ---- Datagrams ---- */

static const char *scan_end(void) {
    int skipped = s_scan.active && !s_scan.scanned;
    s_scan.active = 0;
    return skipped ? push(s_scan.want, s_scan.fwd ? J_NEXT : J_PREVIOUS, 0) : NULL;
}

static const char *run_command(const char *buf, const plg_msg_t *m) {
    char want[128], own[128];
    if (m->stale) return "the repeat waited too long";
    if (!m->command[0]) return "no command";
    plg_json_str(buf, "speaker", own, sizeof(own));
    if (!own[0]) return "the device needs a speaker";
    int off = plg_streq(m->command, "PowerOff");
    const char *why = why_not();
    if (!s_ndev || !s_client[0]) s_inv.next = 0; /* the device may be new */
    if (why && off && !s_refresh[0]) return NULL; /* signed out: there is nothing that could be paused */
    if (why && !(off && resting())) return why;
    snprintf(want, sizeof(want), "%s", follow(own));
    s_key_until = plg_mono_ms() + KEY_MS;

    long seek = plg_json_num(buf, "seek_step", 10, 1, 3600);
    int fwd = plg_streq(m->command, "SeekForward");
    if (fwd || plg_streq(m->command, "SeekBack")) return m->is_release ? NULL : seek_step(want, fwd ? seek : -seek, m->is_repeat);
    fwd = plg_streq(m->command, "FastForward");
    if (fwd || plg_streq(m->command, "Rewind")) { /* tapped: next or previous. Held: seek */
        if (m->is_tap) return push(want, fwd ? J_NEXT : J_PREVIOUS, 0);
        if (m->is_release) return scan_end();
        if (m->is_press || !s_scan.active) { /* a repeat with no press: its press was lost */
            scan_end();
            snprintf(s_scan.want, sizeof(s_scan.want), "%s", want);
            s_scan.fwd = fwd;
            s_scan.active = 1;
            s_scan.scanned = 0;
        }
        s_scan.last = plg_mono_ms();
        if (!m->is_repeat) return NULL;
        s_scan.scanned = 1;
        return seek_step(want, fwd ? seek : -seek, 1);
    }
    if (!plg_once(m)) return NULL; /* everything else acts once per button */
    if (off) { /* the end of an activity: only what plays is paused. The next one starts with the device's own speaker */
        if (strcmp(want, own) != 0) {
            pick_end();
            push(own, J_OFF, 0);
        }
        return push(want, J_OFF, 0);
    }
    if (plg_streq(m->command, "ShuffleToggle")) return push(want, J_SHUFFLE, -1);
    if (plg_streq(m->command, "RepeatToggle")) return push(want, J_REPEAT, -1);
    static const struct { const char *name; int what; } names[] = {{"PlayPause", J_TOGGLE}, {"Play", J_PLAY}, {"Pause", J_PAUSE}, {"Next", J_NEXT}, {"Previous", J_PREVIOUS}};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) if (plg_streq(m->command, names[k].name)) return push(want, names[k].what, 0);
    return "unknown command";
}

/* One datagram. Every command is answered, for a sequence step with stopOnError: ok once it is queued. */
static void handle(const char *buf) {
    plg_msg_t m;
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_inv.next = 0;
        s_act_at = 0; /* another activity may run, or this one have other devices */
        s_act_stale = 1;
        return;
    }
    plg_parse(buf, &m);
    if (plg_streq(m.command, "app")) { /* a question of a remote's app: before all else */
        app_ask(buf, &m);
        return;
    }
    if (plg_streq(m.action, "start_pair")) { /* the Connect button */
        s_pair_at = plg_mono_ms();
        s_pair_until = s_pair_at + PAIR_MS;
        fetch_close(F_WAKE);
        s_wake_why[0] = '\0';
        s_wake_looks = s_wake_n = 0;
        s_pair_check = 1; /* once the device list was read: the settings may be a moment old */
        s_inv.next = 0;
        return;
    }
    const char *why = run_command(buf, &m);
    if (why && plg_once(&m)) printf("[-] " ID ": %s refused: %s\n", m.command, why);
    plg_reply(s_sock, &m, !why, why);
}

/* ---- Answers ---- */

#define REFUSES "Spotify refuses. Is the account Premium, and in your app's User Management on developer.spotify.com?"

/* What every answer can say. 1: it was dealt with here */
static int common_answer(int code, const char *body) {
    char m[200], why[100];
    if (code == 401) { /* the access token ended early */
        if (s_barred++) trouble("Spotify does not take its own sign-in"); /* not even a new one */
        s_access[0] = '\0';
    } else if (code == 429) {
        if (!resting()) s_rest_n++; /* and not for each of several questions that were on their way */
        int quota = strstr(body, "QUOTA_EXCEEDED") != NULL;
        uint64_t ms = (uint64_t)(quota ? QUOTA_MS : BREAK_MS) << (s_rest_n > 9 ? 8 : s_rest_n < 1 ? 0 : s_rest_n - 1), until = plg_mono_ms() + (ms > BREAK_MAX_MS ? BREAK_MAX_MS : ms);
        if (until > s_rest_until) {
            s_rest_until = until;
            s_rest_quota = quota;
        }
        printf("[-] " ID ": %s\n", why_not());
        s_dirty = 1;
    } else if (code == 0 || code >= 500) {
        trouble(code ? "Spotify has trouble" : "The Hub cannot reach api.spotify.com");
    } else if (code == 403) {
        text_of(val(body, "error"), "message", why, sizeof(why));
        snprintf(m, sizeof(m), "Spotify refuses: %s", why[0] ? why : "is the account Premium, and in your app's User Management?");
        printf("[-] " ID ": %s\n", m);
    } else {
        return 0;
    }
    return 1;
}

static void fetch_done(int i, int what, uint64_t at, int code, const char *body, size_t len) {
    if (what == P_CODE || what == P_TOKEN) {
        on_token(what, code, body);
        return;
    }
    if (i == F_WAKE) {
        wake_answer(what, code, body);
        return;
    }
    if (i >= F_ASK) {
        if (code != 200 && code != 403) common_answer(code, body);
        ask_answer(i - F_ASK, code, body, len);
        return;
    }
    int bad = common_answer(code, body);
    if (code >= 200 && code < 300) {
        fine();
        s_barred = s_rest_n = 0;
    }
    if (what == P_COMMAND) {
        int gone = code == 404 && s_sent.what <= J_TOGGLE; /* a Play to a speaker that has left the list */
        if ((code == 401 || gone) && !s_sent.again && s_qlen < QUEUE_LEN) { /* once more, before the others */
            memmove(s_q + 1, s_q, sizeof(job_t) * (size_t)s_qlen++);
            s_q[0] = s_sent;
            s_q[0].again = 1;
            s_cmd_at = 0;
            s_now_got = 0;
            if (gone) {
                s_nsp = 0;
                s_sp_got = s_play_at = s_now_due = 0;
            }
        } else if (code < 200 || code >= 300) {
            if (!bad) printf("[-] " ID ": Spotify did not take %s (%d)\n", JOBS[s_sent.what], code);
            if (code == 404) s_sp_due = 0;
            s_cmd_at = 0; /* nothing changed */
            s_play_at = 0;
            s_now_due = plg_mono_ms();
        }
        return;
    }
    if (what == P_SPEAKERS) {
        if (code == 200) on_speakers(body);
        else if (code != 401) s_sp_due = plg_mono_ms() + MISSING_MS;
        else s_sp_due = 0;
        if (code == 403) pair_end(0, REFUSES);
        return;
    }
    if (code == 200 || code == 204) {
        on_now(code == 200 ? body : "{}", at);
        now_at_end();
    } else if (bad) { /* again as soon as that is allowed: with a new token, after the break, or see trouble() */
        if (code == 403) {
            trouble(REFUSES);
            pair_end(0, REFUSES);
        }
        s_now_due = 0;
    }
}

/* ---- State reports ---- */

/* Every reported device in one report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    static const char *const words[] = {"idle", "paused", "playing"};
    /* while nothing is asked, a speaker counts as there: nobody said that it is not */
    int left = 0, known = s_refresh[0] && !resting() && (!wanted() || (s_now_got && plg_mono_ms() - s_now_got < 2 * POLL_IDLE_MS));
    for (int i = 0; i < s_ndev; i++) left += s_dev[i].report;
    for (int i = 0; i < s_ndev; i++) {
        const dev_t_ *d = &s_dev[i];
        if (!d->report) continue;
        left--;
        const char *want = follow(d->want);
        int mine = ours(want);
        hub_state_t st = {d->id, known && (!wanted() || speaker(want)), "on", -1, -1, words[mine && wanted() ? s_now.state : STOPPED], NULL};
        hub_media_t none = {.elapsed = -1, .duration = -1}, m = {s_now.title, s_now.artist, s_now.album, elapsed_now(), s_now.duration};
        if (s_media == 1) hub_state_add_media(&st, mine && wanted() ? &m : &none, (size_t)left * 420);
        else hub_state_add(&st);
    }
    s_reported = plg_mono_ms();
    s_dirty = 0;
    hub_state_send(fd, ID);
}

/* ---- Main loop ---- */

static void sooner(int *timeout, uint64_t at, uint64_t now) {
    int left = at > now ? (int)(at - now > 60000 ? 60000 : at - now) : 0;
    if (*timeout < 0 || left < *timeout) *timeout = left;
}

/* Work that is due; the time until there is more, in ms */
static int work(int fd) {
    static int was_wanted;
    static char was_act[64];
    uint64_t now = plg_mono_ms();
    if (s_scan.active && now - s_scan.last > PLG_HOLD_DEADLINE_MS) scan_end();
    if (s_inv.fd < 0 && now >= s_inv.next) {
        s_nfound = 0;
        s_found_client[0] = s_found_typed[0] = '\0';
        inv_start(&s_inv);
    }
    if (s_keep_at && now >= s_keep_at) sign_in_keep();
    if (s_pair_until && now >= s_pair_until) pair_end(0, s_trouble[0] ? s_trouble : "No answer from Spotify");
    for (int i = 0; i < FETCHES; i++) {
        if (s_fetch[i].fd < 0 || now - s_fetch[i].at <= ANSWER_MS) continue;
        int what = s_fetch[i].what;
        fetch_close(i);
        fetch_done(i, what, now, 0, "", 0);
    }
    if (s_ndev) act_look(s_pick[0] ? ACT_LOOK_MS : plg_event_on("activity_state") ? ACT_IDLE_MS : ACT_POLL_MS);
    if (strcmp(was_act, s_act_dev) != 0) { /* another activity: its speaker may be new in the list */
        snprintf(was_act, sizeof(was_act), "%s", s_act_dev);
        s_sp_due = s_now_due = 0;
        s_missing_at = 0;
        s_wake_n = 0;
        s_dirty = 1;
    }
    int is_wanted = wanted();
    if (is_wanted != was_wanted) {
        was_wanted = is_wanted;
        if (is_wanted) s_now_due = 0;
        s_dirty = 1;
    }
    pair_next();
    poll_next();
    wake_next();
    flush_out();
    asks_work();
    poll_next(); /* a command or question may have found out that it needs something */

    now = plg_mono_ms();
    int timeout = -1;
    sooner(&timeout, s_inv.fd >= 0 ? s_inv.deadline : s_inv.next, now);
    int reports = 0;
    for (int i = 0; i < s_ndev; i++) reports |= s_dev[i].report;
    static int reported_some; /* after the last device goes: one empty report */
    if (s_state_on && reports && s_media < 0 && now >= s_media_next) {
        s_media = hub_capability("device_state_media");
        now = plg_mono_ms();
        if (s_media < 0) s_media_next = now + 10000; /* the Hub is starting */
        else s_dirty = 1;
    }
    if (s_state_on && (reports || reported_some)) {
        uint64_t at = s_reported + (s_dirty ? STATE_COALESCE_MS : STATE_HEARTBEAT_MS);
        if (!s_reported || now >= at) {
            state_report(fd);
            reported_some = reports;
            at = now + STATE_HEARTBEAT_MS;
        }
        sooner(&timeout, at, now);
        if (reports && s_media < 0) sooner(&timeout, s_media_next, now);
    }
    if (s_ndev) sooner(&timeout, s_act_at + (s_pick[0] ? ACT_LOOK_MS : plg_event_on("activity_state") ? ACT_IDLE_MS : ACT_POLL_MS), now);
    if (s_keep_at) sooner(&timeout, s_keep_at, now);
    if (s_scan.active) sooner(&timeout, s_scan.last + PLG_HOLD_DEADLINE_MS + 1, now);
    if (s_pair_until) sooner(&timeout, s_pair_until, now);
    if (is_wanted || s_qlen || s_seek || s_code[0]) sooner(&timeout, now + 200, now); /* what is due, see poll_next() and flush_out() */
    for (int i = 0; i < FETCHES; i++) if (s_fetch[i].fd >= 0) sooner(&timeout, s_fetch[i].at + ANSWER_MS + 1, now);
    return timeout;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;
    s_sock = fd;
    for (int i = 0; i < FETCHES; i++) s_fetch[i].fd = -1;
    s_now.elapsed = s_now.duration = -1;
    mkdir("/tmp/plugins", 0755);
    snprintf(s_tmp, sizeof(s_tmp), "/tmp/plugins/" ID ".XXXXXX"); /* only this user can look into it */
    if (!mkdtemp(s_tmp)) {
        perror("mkdtemp");
        return 1;
    }
    static char buf[8192];
    const char *hub = getenv("HARMONY_HUB_SOCKET"); /* older firmware takes no reports */
    s_state_on = hub && hub[0];
    while (plg_running) {
        int timeout = work(fd);
        struct pollfd p[2 + FETCHES] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        for (int i = 0; i < FETCHES; i++) p[2 + i] = (struct pollfd){.fd = s_fetch[i].fd, .events = POLLIN};
        if (poll(p, 2 + FETCHES, timeout) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        /* the answers first: what comes after may close one, and its number then belongs to another */
        for (int i = 0; i < FETCHES; i++) if (p[2 + i].fd >= 0 && s_fetch[i].fd == p[2 + i].fd && p[2 + i].revents) fetch_read(i);
        if (p[0].revents & POLLIN) {
            ssize_t n;
            while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) >= 0) {
                buf[n] = '\0';
                handle(buf);
            }
        }
        if (p[1].fd >= 0 && s_inv.fd == p[1].fd && inv_step(&s_inv, p[1].revents, inv_device)) inv_done();
    }
    for (int i = 0; i < FETCHES; i++) {
        fetch_close(i);
        unlink(tmp_file('s', i));
    }
    rmdir(s_tmp);
    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
