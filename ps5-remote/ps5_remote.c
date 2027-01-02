/* PS5 Remote Play plugin for Harmony-NG.
 *
 * Controls PlayStation 5 consoles over the local network via Sony's Remote Play
 * protocol (discovery, LAN registration pairing, ctrl channel, Takion UDP +
 * DualSense feedback) and runs a configurable liberation navigation macro.
 *
 * Protocol specification attributed to:
 * - reactor (https://gitlab.com/psreactor/core, AGPL-3.0)
 * - chiaki / chiaki-ng (https://github.com/streetpea/chiaki-ng, AGPL-3.0)
 * Independent C implementation on BearSSL (libbearssl.so.0); no upstream code copied. */
#include "ps5_session.h"
#include "hub_devices.h"
#include "events.h"
#include <signal.h>
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#ifndef PS5_MAX_DEVS
#define PS5_MAX_DEVS        8
#endif
#ifndef PS5_STATE_INTERVAL_MS
#define PS5_STATE_INTERVAL_MS 10000
#endif
#ifndef PS5_OFFLINE_MAX_MS
#define PS5_OFFLINE_MAX_MS  120000
#endif
#define PS5_BURST_MS        15000
#define PS5_BURST_STEP_MS   500
#define PS5_STILL_MS        2500
static int g_disc_port = PS5_DISCOVERY_PORT;

typedef struct {
    char device_id[64];
    char host[128];
} ps5_inv_dev_t;

static ps5_inv_dev_t g_devs[PS5_MAX_DEVS], g_listed[PS5_MAX_DEVS];
static int g_ndevs, g_nlisted;
static int g_misses[PS5_MAX_DEVS];
static uint64_t g_skip_until[PS5_MAX_DEVS];
static uint64_t g_burst_end[PS5_MAX_DEVS];
static uint64_t g_burst_still[PS5_MAX_DEVS];
static char g_last_sig[PS5_MAX_DEVS][160];
static inv_t *g_inv;
static uint64_t g_inv_next;
static uint64_t g_last_state_ms;

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, PS5_PLUGIN_ID) != 0 || strcmp(source, "plugin") != 0 || g_nlisted >= PS5_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    ps5_inv_dev_t *d = &g_listed[g_nlisted];
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(from, "host", d->host, sizeof(d->host));
    if (d->device_id[0] && d->host[0]) g_nlisted++;
}

static void inv_done(void) {
    if (g_nlisted != g_ndevs || memcmp(g_listed, g_devs, sizeof(g_devs)) != 0) {
        g_last_state_ms = 0;
        memset(g_misses, 0, sizeof(g_misses));
        memset(g_skip_until, 0, sizeof(g_skip_until));
        memset(g_burst_end, 0, sizeof(g_burst_end));
        memset(g_burst_still, 0, sizeof(g_burst_still));
        memset(g_last_sig, 0, sizeof(g_last_sig));
    }
    memcpy(g_devs, g_listed, sizeof(g_devs));
    g_ndevs = g_nlisted;
}

static void kick_burst(const char *device_id, const char *host, int with_still) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < g_ndevs; i++) {
        if ((device_id && device_id[0] && strcmp(g_devs[i].device_id, device_id) == 0) ||
            (host && host[0] && plg_streq(g_devs[i].host, host))) {
            g_misses[i] = 0;
            g_skip_until[i] = 0;
            g_burst_end[i] = now + PS5_BURST_MS;
            if (with_still) g_burst_still[i] = now + PS5_STILL_MS;
        }
    }
}

static void report_states(int sock) {
    if (g_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (g_last_state_ms && now - g_last_state_ms < 1100) return;
    int changed = 0;
    for (int i = 0; i < g_ndevs; i++) {
        int avail = 0;
        const char *power = "unknown";
        char app[40] = "";
        if (now >= g_skip_until[i]) {
            ps5_disc_info_t info;
            ps5_disc_state_t st = ps5_discover(g_devs[i].host, g_disc_port, 200, &info);
            if (st == PS5_DISC_AWAKE) {
                avail = 1;
                power = "on";
                hub_audio_text(info.running_app_name, 32, app, sizeof(app));
                if (!app[0]) hub_audio_text(info.running_app, 32, app, sizeof(app));
                g_misses[i] = 0;
                g_skip_until[i] = 0;
            } else if (st == PS5_DISC_STANDBY) {
                avail = 1;
                power = "off";
                g_misses[i] = 0;
                g_skip_until[i] = 0;
            } else {
                uint64_t gap = (uint64_t)PS5_STATE_INTERVAL_MS << (g_misses[i] < 6 ? g_misses[i] + 1 : 7);
                if (g_misses[i] < 100) g_misses[i]++;
                g_skip_until[i] = plg_mono_ms() + (gap < PS5_OFFLINE_MAX_MS ? gap : PS5_OFFLINE_MAX_MS);
            }
        }
        char sig[160];
        snprintf(sig, sizeof(sig), "%d|%s|%s", avail, power, app);
        if (strcmp(sig, g_last_sig[i]) != 0) {
            changed = 1;
            snprintf(g_last_sig[i], sizeof(g_last_sig[i]), "%s", sig);
        }
        if (g_burst_still[i] && now >= g_burst_still[i]) {
            changed = 1;
            g_burst_still[i] = 0;
        }
        hub_state_t hs = {
            .id = g_devs[i].device_id,
            .available = avail,
            .power = power,
            .volume = -1,
            .muted = -1,
            .app = app[0] ? app : NULL,
        };
        hub_state_add(&hs);
    }
    if (changed || !g_last_state_ms || now - g_last_state_ms >= PS5_STATE_INTERVAL_MS) {
        hub_state_send(sock, PS5_PLUGIN_ID);
        g_last_state_ms = plg_mono_ms();
    } else {
        s_states_len = 0;
    }
}

#ifndef PS5_WAKE_POLL_MS
#define PS5_WAKE_POLL_MS    500
#endif
#ifndef PS5_WAKE_TIMEOUT_MS
#define PS5_WAKE_TIMEOUT_MS 15000
#endif
#ifndef PS5_TAP_RELEASE_MS
#define PS5_TAP_RELEASE_MS  50
#endif
#ifndef PS5_HOLD_DEADLINE_MS
#define PS5_HOLD_DEADLINE_MS 750
#endif
#ifndef PS5_MIN_PRESS_MS
#define PS5_MIN_PRESS_MS    40
#endif
#ifndef PS5_DEFAULT_IDLE_S
#define PS5_DEFAULT_IDLE_S  300
#endif
#ifndef PS5_PROBE_TIMEOUT_MS
#define PS5_PROBE_TIMEOUT_MS 700
#endif
#ifndef PS5_PEND_MAX
#define PS5_PEND_MAX        32
#endif
#ifndef PS5_PEND_MAX_GAP_MS
#define PS5_PEND_MAX_GAP_MS 10000
#endif
/* Connect tries again for this long: a PS5 that wakes up refuses or ignores the first attempts */
#ifndef PS5_CONNECT_WINDOW_MS
#define PS5_CONNECT_WINDOW_MS 30000
#endif
#ifndef PS5_CONNECT_RETRY_MS
#define PS5_CONNECT_RETRY_MS 1000
#endif

typedef enum {
    PS5_PEND_NONE = 0,
    PS5_PEND_TAP,
    PS5_PEND_GO_HOME,
    PS5_PEND_POWER_OFF,
    PS5_PEND_TEXT
} ps5_pend_kind_t;

typedef struct {
    ps5_pend_kind_t kind;
    uint32_t btn;
    uint64_t gap_ms;
    char *text;
} ps5_pending_t;

typedef struct {
    int active;
    char host[128];
    ps5_creds_t creds;
    uint64_t next_poll_ms;
    uint64_t deadline_ms;
} ps5_wake_runner_t;

/* A Connect that is not done: armed until the session is up or the time is over */
typedef struct {
    int armed;
    int waiting; /* between two attempts */
    char host[128];
    ps5_creds_t creds;
    uint64_t next_ms;
    uint64_t deadline_ms;
} ps5_connect_t;

static ps5_session_t g_sess;
static ps5_connect_t g_conn;
static ps5_wake_runner_t g_wake;
static ps5_pending_t g_pend_q[PS5_PEND_MAX];
static int g_pend_head = 0;
static int g_pend_count = 0;
static uint64_t g_pend_last_ms = 0;
static uint64_t g_pend_next_ms = 0;
static uint64_t g_msg_ms = 0;  /* when the Hub sent the command that is handled now */
/* After a Connect the commands keep the times between them that the Hub sent them with, also when
 * the session came up late: g_pend_last_ms is when the last one was sent, g_exec_ms when it ran */
static int g_paced = 0;
static uint64_t g_exec_ms = 0;
static plg_msg_t g_connect_reply;
static int g_sock = -1;
static uint32_t g_held_btn = 0;
static int g_held_sent = 0;
static uint64_t g_held_start_ms = 0;
static uint64_t g_held_deadline_ms = 0;
static uint32_t g_tap_btn = 0;
static uint64_t g_tap_release_ms = 0;
static long g_idle_timeout_s = PS5_DEFAULT_IDLE_S;
static int g_sess_port = PS5_SESSION_PORT;
static int g_stream_port = PS5_STREAM_PORT;

static void clear_pending(void) {
    for (int i = 0; i < PS5_PEND_MAX; i++) {
        free(g_pend_q[i].text);
        g_pend_q[i].text = NULL;
    }
    memset(g_pend_q, 0, sizeof(g_pend_q));
    g_pend_head = 0;
    g_pend_count = 0;
    g_pend_last_ms = 0;
    g_pend_next_ms = 0;
    g_paced = 0;
}

static void reply_connect_waiter(int sock, int ok, const char *reason) {
    if (g_connect_reply.id[0]) {
        plg_reply(sock, &g_connect_reply, ok, reason);
        memset(&g_connect_reply, 0, sizeof(g_connect_reply));
    }
}

/* The Hub's "ts" (CLOCK_MONOTONIC ms). The time of the read is later when a connection attempt held
 * up the loop: commands that came meanwhile would lose the waits between them. */
static uint64_t sent_ms(const char *buf) {
    char ts[24] = "";
    plg_json_str(buf, "ts", ts, sizeof(ts));
    uint64_t now = plg_mono_ms(), t = strtoull(ts, NULL, 10);
    return t && t < now ? t : now;
}

/* 1 when the command that is handled now is due later, so that the wait before it stays whole */
static int paced_early(uint64_t now) {
    if (!g_paced || g_msg_ms <= g_pend_last_ms) return 0;
    uint64_t gap = g_msg_ms - g_pend_last_ms;
    if (gap > PS5_PEND_MAX_GAP_MS) {
        g_paced = 0;
        return 0;
    }
    return g_exec_ms + gap > now;
}

/* The command that is handled now runs at once */
static void paced_note(uint64_t now) {
    if (!g_paced) return;
    g_pend_last_ms = g_msg_ms;
    g_exec_ms = now;
}

static void enqueue_pending(ps5_pend_kind_t kind, uint32_t btn, const char *text) {
    uint64_t gap = 0;
    if ((g_pend_count > 0 || g_paced) && g_msg_ms >= g_pend_last_ms) {
        gap = g_msg_ms - g_pend_last_ms;
        if (gap > PS5_PEND_MAX_GAP_MS) gap = PS5_PEND_MAX_GAP_MS;
    }
    g_pend_last_ms = g_msg_ms;
    if (g_pend_count == 0) g_pend_next_ms = g_paced ? g_exec_ms + gap : 0;

    if (g_pend_count >= PS5_PEND_MAX) {
        /* Queue full: drop oldest item so the newest command still runs. */
        printf("[-] %s: command queue full, dropping oldest queued command\n", PS5_PLUGIN_ID);
        free(g_pend_q[g_pend_head].text);
        g_pend_q[g_pend_head].text = NULL;
        g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
        g_pend_count--;
    }
    int idx = (g_pend_head + g_pend_count) % PS5_PEND_MAX;
    memset(&g_pend_q[idx], 0, sizeof(g_pend_q[idx]));
    g_pend_q[idx].kind = kind;
    g_pend_q[idx].btn = btn;
    g_pend_q[idx].gap_ms = gap;
    if (text && text[0]) {
        g_pend_q[idx].text = strndup(text, 511);
    }
    g_pend_count++;
}

static void cancel_tasks(void) {
    memset(&g_wake, 0, sizeof(g_wake));
    memset(&g_conn, 0, sizeof(g_conn));
    clear_pending();
}

static void release_active_keys(void) {
    if (g_held_btn) {
        if (g_held_sent && g_sess.state == PS5_SESS_CONNECTED) {
            (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
        }
        g_held_btn = 0;
        g_held_sent = 0;
        g_held_start_ms = 0;
        g_held_deadline_ms = 0;
    }
    if (g_tap_btn) {
        if (g_sess.state == PS5_SESS_CONNECTED) {
            (void)ps5_session_set_button(&g_sess, g_tap_btn, 0);
        }
        g_tap_btn = 0;
        g_tap_release_ms = 0;
    }
}

static int pair_with_pin_str(const char *host, const char *acct_str, const char *pin_str,
                             const char *login_pin, ps5_creds_t *out, char *err, size_t err_sz) {
    uint8_t acct_bytes[8];
    if (!acct_str || !acct_str[0] || ps5_parse_account_id(acct_str, acct_bytes) != 0) {
        snprintf(err, err_sz, "Missing or invalid PSN Account ID (base64, 0x-hex, or decimal)");
        return -1;
    }

    char clean_pin[16] = "";
    size_t pn = 0;
    for (const char *p = pin_str ? pin_str : ""; *p && pn + 1 < sizeof(clean_pin); p++) {
        if (*p >= '0' && *p <= '9') clean_pin[pn++] = *p;
        else if (*p != ' ' && *p != '\t' && *p != '-') { pn = 99; break; }
    }
    clean_pin[pn < sizeof(clean_pin) ? pn : 0] = '\0';
    if (pn != 8) {
        snprintf(err, err_sz, "PIN must be 8 digits from PS5 Link Device screen");
        return -1;
    }
    uint32_t pin_val = (uint32_t)strtoul(clean_pin, NULL, 10);

    if (ps5_register_console(host, g_sess_port, acct_bytes, pin_val, 8000, out, err, err_sz) != 0) {
        return -1;
    }

    char use_login[16] = "";
    if (login_pin && login_pin[0]) {
        snprintf(use_login, sizeof(use_login), "%s", login_pin);
    } else {
        ps5_creds_t prev;
        if (ps5_load_creds(host, &prev) == 0 && prev.login_pin[0]) {
            snprintf(use_login, sizeof(use_login), "%s", prev.login_pin);
        }
    }
    if (ps5_valid_login_pin(use_login)) {
        memcpy(out->login_pin, use_login, 5);
    }

    if (ps5_save_creds(host, out) != 0) {
        snprintf(err, err_sz, "Failed saving PS5 pairing credentials");
        return -1;
    }
    (void)ps5_save_account_id(host, acct_str);

    char cfg_json[256];
    snprintf(cfg_json, sizeof(cfg_json), "\"regist_key\":\"%s\",\"morning\":\"%s\"",
             out->regist_key, out->morning_hex);
    printf("[+] %s: paired with PS5 %s (%s)\n", PS5_PLUGIN_ID, host,
           out->nickname[0] ? out->nickname : "console");
    plg_status(PS5_PLUGIN_ID, 1, "finish_pair", "done", "Paired with PS5.", cfg_json);
    return 0;
}

static void resolve_account_id(const char *host, const char *msg_acct, char *out, size_t out_sz) {
    out[0] = '\0';
    uint8_t dummy[8];
    if (msg_acct && msg_acct[0]) {
        snprintf(out, out_sz, "%s", msg_acct);
        if (ps5_parse_account_id(out, dummy) == 0) {
            (void)ps5_save_account_id(host, out);
        }
        return;
    }
    if (host && host[0] && ps5_lookup_hub_account_id(host, out, out_sz) == 0) {
        if (ps5_parse_account_id(out, dummy) == 0) {
            (void)ps5_save_account_id(host, out);
        }
        return;
    }
    if (host && host[0]) {
        (void)ps5_load_account_id(host, out, out_sz);
    }
}

static int resolve_creds(const char *host, const char *buf, ps5_creds_t *out, char *err, size_t err_sz) {
    char rk[32] = "", morning[48] = "", login_pin[16] = "", msg_acct[96] = "", acct[96] = "", link_pin[32] = "";
    plg_json_str(buf, "regist_key", rk, sizeof(rk));
    plg_json_str(buf, "morning", morning, sizeof(morning));
    plg_json_str(buf, "login_pin", login_pin, sizeof(login_pin));
    plg_json_str(buf, "account_id", msg_acct, sizeof(msg_acct));
    plg_json_str(buf, "link_pin", link_pin, sizeof(link_pin));

    resolve_account_id(host, msg_acct, acct, sizeof(acct));

    if (rk[0] && morning[0]) {
        return ps5_parse_creds_values(rk, morning, login_pin, out, err, err_sz);
    }

    if (host && host[0] && ps5_load_creds(host, out) == 0) {
        if (login_pin[0]) {
            if (!ps5_valid_login_pin(login_pin)) {
                snprintf(err, err_sz, "login_pin must be 4 digits");
                return -1;
            }
            memcpy(out->login_pin, login_pin, 5);
        }
        return 0;
    }

    if (host && host[0] && link_pin[0]) {
        return pair_with_pin_str(host, acct, link_pin, login_pin, out, err, err_sz);
    }

    snprintf(err, err_sz, "Not paired with PS5 (set link_pin + account_id, run pairing, or set regist_key & morning)");
    return -1;
}

static int session_is_connecting(const ps5_session_t *s) {
    return s->state >= PS5_SESS_WAIT_CTRL && s->state <= PS5_SESS_TK_STREAMINFO;
}

static int session_matches(const ps5_session_t *s, const char *host, const ps5_creds_t *creds) {
    return plg_streq(s->host, host) &&
           strcmp(s->creds.regist_key, creds->regist_key) == 0 &&
           strcmp(s->creds.morning_hex, creds->morning_hex) == 0;
}

/* Returns 1 when already connected, 0 when asynchronous handshake is in progress, -1 on error. */
static int ensure_session_async(const char *host, const ps5_creds_t *creds, char *err, size_t err_sz) {
    if (g_sess.state == PS5_SESS_CONNECTED && session_matches(&g_sess, host, creds)) {
        g_sess.creds = *creds;
        return 1;
    }
    if (session_is_connecting(&g_sess) && session_matches(&g_sess, host, creds)) {
        g_sess.creds = *creds;
        return 0;
    }
    if (g_conn.waiting && plg_streq(g_conn.host, host)) return 0; /* step_connect() tries again */
    memset(&g_conn, 0, sizeof(g_conn));
    /* A new session replaces the one a Connect may still be waiting on */
    reply_connect_waiter(g_sock, 0, "superseded");
    release_active_keys();
    clear_pending();
    if (ps5_session_open(&g_sess, host, g_sess_port, g_stream_port, creds, 4000, err, err_sz) != 0) {
        return -1;
    }
    return 0;
}

/* Another attempt helps, unless the PS5 refuses this Hub or has to be set up first */
static int connect_may_retry(const char *why) {
    static const char *const final[] = {"0x80108b09", "0x80108b02", "0x80108b11", "0x80108bff", "login_pin",
                                        "credentials"};
    for (size_t i = 0; i < sizeof(final) / sizeof(final[0]); i++)
        if (strstr(why, final[i])) return 0;
    return 1;
}

/* A Connect's attempt failed: 1 when there is another one */
static int connect_again(const char *why) {
    uint64_t now = plg_mono_ms();
    if (!g_conn.armed || !connect_may_retry(why) || now + PS5_CONNECT_RETRY_MS >= g_conn.deadline_ms) return 0;
    printf("[*] %s: Connect tries again: %s\n", PS5_PLUGIN_ID, why);
    g_conn.waiting = 1;
    g_conn.next_ms = now + PS5_CONNECT_RETRY_MS;
    return 1;
}

static void step_connect(void) {
    if (!g_conn.waiting || plg_mono_ms() < g_conn.next_ms) return;
    g_conn.waiting = 0;
    char err[256];
    if (ps5_session_open(&g_sess, g_conn.host, g_sess_port, g_stream_port, &g_conn.creds, 4000, err, sizeof(err)) == 0 ||
        connect_again(err)) return;
    printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
    reply_connect_waiter(g_sock, 0, err);
    cancel_tasks();
}

static void exec_pending_item(const ps5_pending_t *p, uint64_t now) {
    if (p->kind == PS5_PEND_TAP && p->btn) {
        (void)ps5_session_set_button(&g_sess, p->btn, 1);
        g_tap_btn = p->btn;
        g_tap_release_ms = now + PS5_TAP_RELEASE_MS;
    } else if (p->kind == PS5_PEND_GO_HOME) {
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, g_sess.host);
        }
    } else if (p->kind == PS5_PEND_POWER_OFF) {
        if (ps5_session_goto_bed(&g_sess) == 0) {
            printf("[+] %s: sent goto_bed to %s\n", PS5_PLUGIN_ID, g_sess.host);
            usleep(120000);
            kick_burst(NULL, g_sess.host, 0);
        }
        ps5_session_close(&g_sess);
    } else if (p->kind == PS5_PEND_TEXT && p->text && p->text[0]) {
        (void)ps5_session_send_text(&g_sess, p->text, 1);
    }
}

static void schedule_next_pending(uint64_t now) {
    g_exec_ms = now;
    if (g_pend_count > 0) {
        g_pend_next_ms = now + g_pend_q[g_pend_head].gap_ms;
    } else {
        g_pend_next_ms = 0;
        if (!g_paced) g_pend_last_ms = 0;
    }
}

/* A hold that arrived while commands were queued is pressed once the queue has drained */
static void send_deferred_hold(uint64_t now) {
    if (g_sess.state != PS5_SESS_CONNECTED || !g_held_btn || g_held_sent) return;
    if (g_pend_count > 0 || g_tap_btn) return;
    if (now >= g_held_deadline_ms) {
        g_held_btn = 0;
        g_held_deadline_ms = 0;
        return;
    }
    (void)ps5_session_set_button(&g_sess, g_held_btn, 1);
    g_held_sent = 1;
    g_held_start_ms = now;
    g_sess.last_cmd_ms = now;
}

/* The queue waits while a tap or a sent hold is down */
static int pending_queue_blocked(void) {
    return g_tap_btn || (g_held_btn && g_held_sent);
}

static void step_pending_queue(void) {
    if (g_sess.state != PS5_SESS_CONNECTED) return;
    uint64_t now = plg_mono_ms();
    if (g_pend_count == 0) {
        send_deferred_hold(now);
        return;
    }
    if (pending_queue_blocked()) return;
    if (now < g_pend_next_ms) return;

    ps5_pending_t p = g_pend_q[g_pend_head];
    g_pend_q[g_pend_head].text = NULL;
    g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
    g_pend_count--;
    g_sess.last_cmd_ms = now;
    exec_pending_item(&p, now);
    free(p.text);
    schedule_next_pending(now);
}

static void flush_pending_on_connect(void) {
    if (g_sess.state != PS5_SESS_CONNECTED) return;
    uint64_t now = plg_mono_ms();
    g_sess.last_cmd_ms = now;

    /* Commands queued during the handshake go first, in order; a hold waits behind them */
    if (g_pend_count == 0) {
        g_pend_last_ms = now;
        g_exec_ms = now;
        send_deferred_hold(now);
        return;
    }
    if (g_paced) { /* the wait after the Connect counts from now */
        g_pend_next_ms = now + g_pend_q[g_pend_head].gap_ms;
        return;
    }
    if (!pending_queue_blocked()) {
        ps5_pending_t p = g_pend_q[g_pend_head];
        g_pend_q[g_pend_head].text = NULL;
        g_pend_head = (g_pend_head + 1) % PS5_PEND_MAX;
        g_pend_count--;
        exec_pending_item(&p, now);
        free(p.text);
        schedule_next_pending(now);
    }
}

static int probe_port_open(const char *host, int port) {
    if (port <= 0) return 0;
    int fd = plg_tcp_connect(host, port, PS5_PROBE_TIMEOUT_MS);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    return 0;
}

static void start_power_on(const char *host, const ps5_creds_t *creds) {
    cancel_tasks();
    ps5_disc_info_t info;
    ps5_disc_state_t st = ps5_discover(host, g_disc_port, 350, &info);
    if (st == PS5_DISC_AWAKE) {
        printf("[+] %s: PS5 %s is already awake\n", PS5_PLUGIN_ID, host);
        char err[256];
        if (ensure_session_async(host, creds, err, sizeof(err)) < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        }
        return;
    }

    if (ps5_send_wake(host, g_disc_port, creds->regist_key) != 0) {
        printf("[-] %s: failed sending WAKEUP packets to %s:%d\n", PS5_PLUGIN_ID, host, g_disc_port);
        return;
    }
    printf("[*] %s: sent WAKEUP packets to %s:%d\n", PS5_PLUGIN_ID, host, g_disc_port);

    uint64_t now = plg_mono_ms();
    g_wake.active = 1;
    snprintf(g_wake.host, sizeof(g_wake.host), "%s", host);
    g_wake.creds = *creds;
    g_wake.next_poll_ms = now + PS5_WAKE_POLL_MS;
    g_wake.deadline_ms = now + PS5_WAKE_TIMEOUT_MS;
}

static void step_wake_runner(void) {
    if (!g_wake.active) return;
    uint64_t now = plg_mono_ms();
    if (now < g_wake.next_poll_ms) return;

    ps5_disc_info_t info;
    ps5_disc_state_t st = ps5_discover(g_wake.host, g_disc_port, 250, &info);
    if (st == PS5_DISC_AWAKE) {
        ps5_wake_runner_t w = g_wake;
        memset(&g_wake, 0, sizeof(g_wake));
        printf("[+] %s: PS5 %s woke up\n", PS5_PLUGIN_ID, w.host);
        char err[256];
        if (ensure_session_async(w.host, &w.creds, err, sizeof(err)) < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        }
        return;
    }

    if (now >= g_wake.deadline_ms) {
        printf("[-] %s: PS5 %s did not wake within %d ms\n", PS5_PLUGIN_ID, g_wake.host, PS5_WAKE_TIMEOUT_MS);
        memset(&g_wake, 0, sizeof(g_wake));
        return;
    }
    g_wake.next_poll_ms = plg_mono_ms() + PS5_WAKE_POLL_MS;
}

static void handle_pair(const char *buf, const plg_msg_t *m) {
    if (!m->host[0]) {
        plg_status(PS5_PLUGIN_ID, 0, m->action, "error", "PS5 IP address or hostname is required.", "");
        return;
    }
    char msg_acct[96] = "", acct_str[96] = "";
    plg_json_str(buf, "account_id", msg_acct, sizeof(msg_acct));
    resolve_account_id(m->host, msg_acct, acct_str, sizeof(acct_str));

    if (strcmp(m->action, "start_pair") == 0) {
        uint8_t dummy[8];
        int acct_ok = acct_str[0] && ps5_parse_account_id(acct_str, dummy) == 0;
        const char *prompt = acct_ok
            ? "On PS5 open Settings > System > Remote Play > Link Device and enter the 8-digit PIN."
            : "On PS5 open Settings > System > Remote Play > Link Device and enter <PSN Account ID>:<8-digit PIN> (or set a valid PSN Account ID in device settings first).";
        plg_status(PS5_PLUGIN_ID, 1, "start_pair", "pin", prompt, "");
        return;
    }

    char pin_input[96] = "";
    plg_json_str(buf, "pin", pin_input, sizeof(pin_input));
    if (!pin_input[0]) {
        plg_status(PS5_PLUGIN_ID, 0, "finish_pair", "error", "PIN is required.", "");
        return;
    }

    const char *pin_str = pin_input;
    char *colon = strchr(pin_input, ':');
    if (colon) {
        *colon = '\0';
        snprintf(acct_str, sizeof(acct_str), "%s", pin_input);
        pin_str = colon + 1;
    }

    ps5_creds_t creds;
    char login_pin[16] = "", err[256] = "";
    plg_json_str(buf, "login_pin", login_pin, sizeof(login_pin));
    if (pair_with_pin_str(m->host, acct_str, pin_str, login_pin, &creds, err, sizeof(err)) != 0) {
        plg_status(PS5_PLUGIN_ID, 0, "finish_pair", "error", err, "");
    }
}

static void setup_reply_checked(int sock, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (plg_setup_reply(sock, req_id, ok, reason, data_json) != 0)
        plg_setup_reply(sock, req_id, 0, "Setup reply too large", NULL);
}

static void handle_setup(int sock, const char *buf) {
    char req_id[64], action[64], pobj[1536];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    int has_params = plg_setup_params_copy(buf, pobj, sizeof(pobj)) == 0;
    if (plg_streq(action, "get_config")) {
        setup_reply_checked(sock, req_id, 1, NULL,
                            "{\"message\":\"Enter PS5 IP address and PSN Account ID to check reachability or pair with an 8-digit Link Device PIN.\"}");
        return;
    }
    if (!plg_streq(action, "probe") && !plg_streq(action, "pair") && !plg_streq(action, "apply_config")) {
        setup_reply_checked(sock, req_id, 0, "unknown setup action", NULL);
        return;
    }
    char host[128] = "", acct[96] = "", login_pin[16] = "", link_pin[32] = "", rk[32] = "", morning[48] = "";
    long idle_s = PS5_DEFAULT_IDLE_S, probe_port = 9021;
    if (has_params) {
        plg_json_str(pobj, "host", host, sizeof(host));
        plg_json_str(pobj, "account_id", acct, sizeof(acct));
        plg_json_str(pobj, "login_pin", login_pin, sizeof(login_pin));
        plg_json_str(pobj, "link_pin", link_pin, sizeof(link_pin));
        plg_json_str(pobj, "regist_key", rk, sizeof(rk));
        plg_json_str(pobj, "morning", morning, sizeof(morning));
        idle_s = plg_json_int(pobj, "idle_timeout_s", PS5_DEFAULT_IDLE_S);
        probe_port = plg_json_int(pobj, "probe_port", 9021);
    }
    if (idle_s < 0) idle_s = 0;
    if (probe_port < 0 || probe_port > 65535) probe_port = 9021;
    if (!host[0] || !plg_host_name_ok(host)) {
        setup_reply_checked(sock, req_id, 0, "Valid PS5 IP address or hostname is required", NULL);
        return;
    }
    char h_esc[256], a_esc[192], rk_esc[64], m_esc[96], msg[512], msg_esc[1024], data[2600];
    plg_json_escape(host, h_esc, sizeof(h_esc));
    plg_json_escape(acct, a_esc, sizeof(a_esc));
    if (plg_streq(action, "probe")) {
        ps5_disc_info_t info;
        ps5_disc_state_t st = ps5_discover(host, g_disc_port, 500, &info);
        int port_open = probe_port > 0 ? probe_port_open(host, (int)probe_port) : 0;
        ps5_creds_t saved;
        int has_cred = ps5_load_creds(host, &saved) == 0;
        if (!acct[0]) (void)ps5_load_account_id(host, acct, sizeof(acct));
        plg_json_escape(acct, a_esc, sizeof(a_esc));
        /* Do not return stored morning_hex secret on a read-only probe. */
        plg_json_escape(rk[0] ? rk : (has_cred ? saved.regist_key : ""), rk_esc, sizeof(rk_esc));
        plg_json_escape(morning, m_esc, sizeof(m_esc));
        const char *st_txt = st == PS5_DISC_AWAKE ? "awake" : st == PS5_DISC_STANDBY ? "standby" : "no discovery reply";
        snprintf(msg, sizeof(msg), "PS5 %s: %s%s%s%s%s%s; %s%s%s; probe port %ld: %s",
                 info.host_name[0] ? info.host_name : host,
                 st_txt,
                 info.running_app[0] ? ", app " : "", info.running_app[0] ? info.running_app : "",
                 info.running_app_name[0] ? " (" : "", info.running_app_name[0] ? info.running_app_name : "",
                 info.running_app_name[0] ? ")" : "",
                 has_cred ? "paired" : "not paired",
                 has_cred && saved.nickname[0] ? " as " : "",
                 has_cred && saved.nickname[0] ? saved.nickname : "",
                 probe_port,
                 probe_port > 0 ? (port_open ? "open" : "closed") : "disabled");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        snprintf(data, sizeof(data),
                 "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"account_id\":\"%s\","
                 "\"regist_key\":\"%s\",\"idle_timeout_s\":%ld,\"probe_port\":%ld},"
                 "\"device_config\":{\"host\":\"%s\",\"idle_timeout_s\":%ld,\"probe_port\":%ld%s%s%s%s%s%s%s%s%s}}",
                 msg_esc, h_esc, a_esc, rk_esc, idle_s, probe_port,
                 h_esc, idle_s, probe_port,
                 a_esc[0] ? ",\"account_id\":\"" : "", a_esc[0] ? a_esc : "", a_esc[0] ? "\"" : "",
                 rk_esc[0] ? ",\"regist_key\":\"" : "", rk_esc[0] ? rk_esc : "", rk_esc[0] ? "\"" : "",
                 m_esc[0] ? ",\"morning\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
        setup_reply_checked(sock, req_id, 1, NULL, data);
        return;
    }
    if (plg_streq(action, "pair")) {
        char acct_use[96] = "", err[256] = "";
        resolve_account_id(host, acct, acct_use, sizeof(acct_use));
        ps5_creds_t creds;
        if (pair_with_pin_str(host, acct_use, link_pin, login_pin, &creds, err, sizeof(err)) != 0) {
            setup_reply_checked(sock, req_id, 0, err, NULL);
            return;
        }
        plg_json_escape(acct_use, a_esc, sizeof(a_esc));
        plg_json_escape(creds.regist_key, rk_esc, sizeof(rk_esc));
        plg_json_escape(creds.morning_hex, m_esc, sizeof(m_esc));
        snprintf(data, sizeof(data),
                 "{\"message\":\"Paired with PS5. Credentials saved; click Add Device to continue.\","
                 "\"values\":{\"host\":\"%s\",\"account_id\":\"%s\",\"link_pin\":\"\","
                 "\"regist_key\":\"%s\",\"morning\":\"%s\",\"idle_timeout_s\":%ld,\"probe_port\":%ld},"
                 "\"device_config\":{\"host\":\"%s\",\"account_id\":\"%s\",\"regist_key\":\"%s\","
                 "\"morning\":\"%s\",\"idle_timeout_s\":%ld,\"probe_port\":%ld}}",
                 h_esc, a_esc, rk_esc, m_esc, idle_s, probe_port,
                 h_esc, a_esc, rk_esc, m_esc, idle_s, probe_port);
        setup_reply_checked(sock, req_id, 1, NULL, data);
        return;
    }
    /* apply_config: validate everything before persisting anything */
    if (acct[0]) {
        uint8_t dummy[8];
        if (ps5_parse_account_id(acct, dummy) != 0) {
            setup_reply_checked(sock, req_id, 0, "Invalid PSN Account ID (use base64, 0x-hex, or decimal)", NULL);
            return;
        }
    }
    if (login_pin[0] && !ps5_valid_login_pin(login_pin)) {
        setup_reply_checked(sock, req_id, 0, "Console login passcode must be 4 digits", NULL);
        return;
    }
    ps5_creds_t tmp;
    int save_creds = 0;
    if (rk[0] || morning[0]) {
        char err[256] = "";
        if (ps5_parse_creds_values(rk, morning, login_pin, &tmp, err, sizeof(err)) != 0) {
            setup_reply_checked(sock, req_id, 0, err, NULL);
            return;
        }
        save_creds = 1;
    } else if (login_pin[0]) {
        if (ps5_load_creds(host, &tmp) != 0) {
            setup_reply_checked(sock, req_id, 0, "Pair or supply regist_key and morning before saving login_pin", NULL);
            return;
        }
        memcpy(tmp.login_pin, login_pin, 5);
        save_creds = 1;
    }
    if (acct[0] && ps5_save_account_id(host, acct) != 0) {
        setup_reply_checked(sock, req_id, 0, "Failed saving PSN Account ID", NULL);
        return;
    }
    if (save_creds && ps5_save_creds(host, &tmp) != 0) {
        setup_reply_checked(sock, req_id, 0, "Failed saving PS5 pairing credentials", NULL);
        return;
    }
    plg_json_escape(save_creds ? tmp.regist_key : "", rk_esc, sizeof(rk_esc));
    plg_json_escape(save_creds ? tmp.morning_hex : "", m_esc, sizeof(m_esc));
    snprintf(data, sizeof(data),
             "{\"message\":\"Settings validated and ready for the Add Device wizard.\","
             "\"device_config\":{\"host\":\"%s\",\"idle_timeout_s\":%ld,\"probe_port\":%ld%s%s%s%s%s%s%s%s%s}}",
             h_esc, idle_s, probe_port,
             a_esc[0] ? ",\"account_id\":\"" : "", a_esc[0] ? a_esc : "", a_esc[0] ? "\"" : "",
             rk_esc[0] ? ",\"regist_key\":\"" : "", rk_esc[0] ? rk_esc : "", rk_esc[0] ? "\"" : "",
             m_esc[0] ? ",\"morning\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
    setup_reply_checked(sock, req_id, 1, NULL, data);
}

static void on_event(const char *name, const char *buf) {
    if (strcmp(name, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices")) {
            if (g_inv) g_inv->next = 0;
            g_inv_next = 0;
        }
        return;
    }
    if (strcmp(name, "command_sent") == 0) {
        char dev[64], pwr[16];
        plg_json_str(buf, "device", dev, sizeof(dev));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        if (pwr[0]) kick_burst(dev, NULL, 1);
    }
}

static void handle_command(int sock, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(sock, buf);
        return;
    }
    if (!m.command[0] || m.stale) return;

    if (plg_streq(m.command, "pair")) {
        handle_pair(buf, &m);
        return;
    }
    if (!m.host[0]) {
        printf("[-] %s: command \"%s\" missing host\n", PS5_PLUGIN_ID, m.command);
        if (plg_streq(m.command, "Connect")) {
            plg_reply(sock, &m, 0, "missing host");
        }
        return;
    }

    g_msg_ms = sent_ms(buf);
    long idle_s = plg_json_int(buf, "idle_timeout_s", PS5_DEFAULT_IDLE_S);
    g_idle_timeout_s = idle_s < 0 ? 0 : idle_s;
    long probe_port = plg_json_int(buf, "probe_port", 9021);

    if (plg_streq(m.command, "PortCheck")) {
        if (!plg_once(&m)) return;
        if (probe_port > 0 && probe_port_open(m.host, (int)probe_port)) {
            printf("[+] %s: port %ld already open on %s (skipping sequence)\n",
                   PS5_PLUGIN_ID, probe_port, m.host);
            plg_reply(sock, &m, 0, "already_liberated");
        } else {
            plg_reply(sock, &m, 1, NULL);
        }
        return;
    }

    if (plg_streq(m.command, "Liberate")) {
        if (plg_once(&m)) {
            printf("[*] %s: Liberate is now a Hub device sequence; add PortCheck and Liberate (or LiberateMedia2) from optional_commands\n",
                   PS5_PLUGIN_ID);
        }
        return;
    }

    if (plg_streq(m.command, "Disconnect")) {
        reply_connect_waiter(sock, 0, "disconnected");
        cancel_tasks();
        release_active_keys();
        ps5_session_close(&g_sess);
        return;
    }

    ps5_creds_t creds;
    char err[256];
    if (resolve_creds(m.host, buf, &creds, err, sizeof(err)) != 0) {
        printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        if (plg_streq(m.command, "Connect")) {
            plg_reply(sock, &m, 0, err);
        }
        return;
    }

    if (plg_streq(m.command, "Connect")) {
        if (!plg_once(&m)) return;
        /* Keep the command queue: Connect in the middle of a sequence must not drop its steps */
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret <= 0) {
            snprintf(g_conn.host, sizeof(g_conn.host), "%s", m.host);
            g_conn.creds = creds;
            g_conn.armed = 1;
            g_conn.deadline_ms = plg_mono_ms() + PS5_CONNECT_WINDOW_MS;
            if (sret < 0 && connect_again(err)) sret = 0;
        }
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            memset(&g_conn, 0, sizeof(g_conn));
            plg_reply(sock, &m, 0, err);
        } else if (sret > 0) {
            plg_reply(sock, &m, 1, NULL);
        } else {
            g_paced = 1;
            if (g_pend_count == 0) g_pend_last_ms = g_msg_ms;
            reply_connect_waiter(sock, 0, "superseded");
            if (m.id[0]) g_connect_reply = m;
        }
        return;
    }

    if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "Wake")) {
        if (plg_once(&m)) {
            reply_connect_waiter(sock, 0, "cancelled");
            start_power_on(m.host, &creds);
            kick_burst(m.device_id, m.host, 0);
        }
        return;
    }

    if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Rest") || plg_streq(m.command, "Standby")) {
        if (!plg_once(&m)) return;
        reply_connect_waiter(sock, 0, "cancelled");
        cancel_tasks();
        release_active_keys();
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: PowerOff connect failed: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0) {
            enqueue_pending(PS5_PEND_POWER_OFF, 0, NULL);
            return;
        }
        if (ps5_session_goto_bed(&g_sess) == 0) {
            printf("[+] %s: sent goto_bed to %s\n", PS5_PLUGIN_ID, m.host);
            usleep(120000);
            kick_burst(m.device_id, m.host, 0);
        }
        ps5_session_close(&g_sess);
        return;
    }

    if (plg_streq(m.command, "PowerToggle")) {
        if (!plg_once(&m)) return;
        reply_connect_waiter(sock, 0, "cancelled");
        ps5_disc_info_t info;
        if (ps5_discover(m.host, g_disc_port, 350, &info) == PS5_DISC_AWAKE) {
            cancel_tasks();
            release_active_keys();
            int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
            if (sret == 0) {
                enqueue_pending(PS5_PEND_POWER_OFF, 0, NULL);
            } else if (sret > 0) {
                (void)ps5_session_goto_bed(&g_sess);
                usleep(120000);
                kick_burst(m.device_id, m.host, 0);
                ps5_session_close(&g_sess);
            }
        } else {
            start_power_on(m.host, &creds);
            kick_burst(m.device_id, m.host, 0);
        }
        return;
    }

    if (plg_streq(m.command, "GoHome") || plg_streq(m.command, "Home")) {
        if (!plg_once(&m)) return;
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0 || g_pend_count > 0 || paced_early(plg_mono_ms())) {
            enqueue_pending(PS5_PEND_GO_HOME, 0, NULL);
            return;
        }
        paced_note(plg_mono_ms());
        if (ps5_session_go_home(&g_sess) != 0) {
            printf("[-] %s: GoHome failed on %s\n", PS5_PLUGIN_ID, m.host);
        }
        return;
    }

    if (plg_prefix(m.command, "text:")) {
        if (!plg_once(&m)) return;
        memset(&g_wake, 0, sizeof(g_wake));
        int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
        if (sret < 0) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
            return;
        }
        if (sret == 0 || g_pend_count > 0 || paced_early(plg_mono_ms())) {
            enqueue_pending(PS5_PEND_TEXT, 0, m.command + 5);
            return;
        }
        paced_note(plg_mono_ms());
        (void)ps5_session_send_text(&g_sess, m.command + 5, 1);
        return;
    }

    uint32_t btn = ps5_parse_button(m.command);
    if (!btn) {
        printf("[-] %s: unknown command \"%s\"\n", PS5_PLUGIN_ID, m.command);
        return;
    }

    if (m.is_release && g_sess.state != PS5_SESS_CONNECTED && !session_is_connecting(&g_sess)) {
        if (g_held_btn == btn) {
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
        }
        return;
    }

    int sret = ensure_session_async(m.host, &creds, err, sizeof(err));
    if (sret < 0) {
        printf("[-] %s: %s\n", PS5_PLUGIN_ID, err);
        return;
    }

    uint64_t now = plg_mono_ms();
    if (sret == 0) {
        /* Handshake in progress: track press/hold/release or queue a crisp tap once ready. */
        if (m.is_press) {
            g_held_btn = btn;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        } else if (m.is_repeat) {
            if (g_held_btn == btn) {
                g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
            } else {
                g_held_btn = btn;
                g_held_sent = 0;
                g_held_start_ms = 0;
                g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
            }
        } else if (m.is_release) {
            if (g_held_btn == btn) {
                g_held_btn = 0;
                g_held_sent = 0;
                g_held_deadline_ms = 0;
                enqueue_pending(PS5_PEND_TAP, btn, NULL);
            }
        } else {
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_deadline_ms = 0;
            enqueue_pending(PS5_PEND_TAP, btn, NULL);
        }
        return;
    }

    g_sess.last_cmd_ms = now;
    if ((m.is_press || m.is_repeat) && g_pend_count == 0) g_paced = 0; /* a person's key: at once */
    if ((m.is_press || m.is_repeat) && g_pend_count > 0) {
        /* Commands are still queued: the hold waits for them (send_deferred_hold) */
        if (g_held_btn != btn) {
            if (g_held_btn && g_held_sent) (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
            g_held_btn = btn;
            g_held_sent = 0;
            g_held_start_ms = 0;
        }
        g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
    } else if (m.is_release && g_held_btn == btn && !g_held_sent) {
        /* Released before the queue drained: it becomes a tap behind the queued commands */
        g_held_btn = 0;
        g_held_deadline_ms = 0;
        enqueue_pending(PS5_PEND_TAP, btn, NULL);
    } else if (m.is_press) {
        release_active_keys();
        (void)ps5_session_set_button(&g_sess, btn, 1);
        g_held_btn = btn;
        g_held_sent = 1;
        g_held_start_ms = now;
        g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
    } else if (m.is_repeat) {
        if (g_held_btn == btn) {
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        } else {
            release_active_keys();
            (void)ps5_session_set_button(&g_sess, btn, 1);
            g_held_btn = btn;
            g_held_sent = 1;
            g_held_start_ms = now;
            g_held_deadline_ms = now + PS5_HOLD_DEADLINE_MS;
        }
    } else if (m.is_release) {
        if (g_held_btn == btn) {
            uint64_t held_ms = (g_held_start_ms && now >= g_held_start_ms) ? (now - g_held_start_ms) : PS5_MIN_PRESS_MS;
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_deadline_ms = 0;
            if (held_ms < PS5_MIN_PRESS_MS) {
                g_tap_btn = btn;
                g_tap_release_ms = g_held_start_ms + PS5_MIN_PRESS_MS;
            } else {
                (void)ps5_session_set_button(&g_sess, btn, 0);
            }
            g_held_start_ms = 0;
        }
    } else if (g_pend_count > 0 || paced_early(now)) {
        enqueue_pending(PS5_PEND_TAP, btn, NULL);
    } else {
        paced_note(now);
        /* Tap: release any prior tap/hold, press now, schedule release in PS5_TAP_RELEASE_MS */
        release_active_keys();
        (void)ps5_session_set_button(&g_sess, btn, 1);
        g_tap_btn = btn;
        g_tap_release_ms = now + PS5_TAP_RELEASE_MS;
    }
}

static int next_loop_timeout_ms(void) {
    int timeout = 500;
    uint64_t now = plg_mono_ms();

    int st = ps5_session_next_timeout_ms(&g_sess);
    if (st >= 0 && st < timeout) timeout = st;

    if (g_held_btn) {
        int rem = g_held_deadline_ms > now ? (int)(g_held_deadline_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_tap_btn) {
        int rem = g_tap_release_ms > now ? (int)(g_tap_release_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_conn.waiting) {
        int rem = g_conn.next_ms > now ? (int)(g_conn.next_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_wake.active) {
        int rem = g_wake.next_poll_ms > now ? (int)(g_wake.next_poll_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    if (g_sess.state == PS5_SESS_CONNECTED && g_pend_count > 0 && !pending_queue_blocked()) {
        int rem = g_pend_next_ms > now ? (int)(g_pend_next_ms - now) : 0;
        if (rem < timeout) timeout = rem;
    }
    return timeout < 0 ? 0 : timeout;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* plg_open() installs the SIGINT/SIGTERM handlers that clear plg_running */
    signal(SIGPIPE, SIG_IGN);

    ps5_session_init(&g_sess);
    char sock_path[256];
    int sock = plg_open(argc, argv, PS5_PLUGIN_ID, sock_path, sizeof(sock_path));
    g_sock = sock;
    if (sock < 0) return 1;

    int has_cfg_ev = plg_event_on("config_changed");
    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if ((!g_inv || g_inv->fd < 0) && now >= g_inv_next) {
            g_nlisted = 0;
            memset(g_listed, 0, sizeof(g_listed));
            if (!g_inv) g_inv = tmp_alloc(sizeof(*g_inv));
            if (g_inv) {
                inv_start(g_inv);
                if (has_cfg_ev && g_inv->fd >= 0) g_inv->next = now + (uint64_t)INVENTORY_MS * 10ULL;
                g_inv_next = g_inv->next;
                if (g_inv->fd < 0) { tmp_free(g_inv, sizeof(*g_inv)); g_inv = NULL; }
            } else {
                g_inv_next = now + 5000;
            }
        }
        struct pollfd pfds[4];
        int nfds = 0;
        int sock_i = nfds;
        pfds[nfds++] = (struct pollfd){ .fd = sock, .events = POLLIN };
        int ctrl_i = -1, udp_i = -1, inv_i = -1;
        if (g_sess.ctrl_fd >= 0) { ctrl_i = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sess.ctrl_fd, .events = POLLIN }; }
        if (g_sess.udp_fd >= 0)  { udp_i  = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_sess.udp_fd,  .events = POLLIN }; }
        if (g_inv && g_inv->fd >= 0) { inv_i = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_inv->fd, .events = g_inv->sent ? POLLIN : POLLOUT }; }

        int wait_ms = next_loop_timeout_ms();
        for (int i = 0; i < g_ndevs; i++) {
            if (g_burst_end[i] > now && wait_ms > PS5_BURST_STEP_MS) wait_ms = PS5_BURST_STEP_MS;
        }
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pr > 0 && (pfds[sock_i].revents & POLLIN)) {
            for (int iter = 0; iter < 32 && plg_running; iter++) {
                ssize_t rn = recv(sock, buf, sizeof(buf) - 1, MSG_DONTWAIT);
                if (rn < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                buf[rn] = '\0';
                handle_command(sock, buf);
            }
        }
        if (inv_i >= 0) {
            if (inv_step(g_inv, pr > 0 ? pfds[inv_i].revents : 0, inv_device)) inv_done();
            if (g_inv->fd < 0) {
                g_inv_next = g_inv->next;
                tmp_free(g_inv, sizeof(*g_inv)); g_inv = NULL;
            }
        }
        (void)ctrl_i;
        (void)udp_i;

        ps5_sess_state_t prev_state = g_sess.state;
        ps5_session_pump(&g_sess);
        if (prev_state != PS5_SESS_CONNECTED && g_sess.state == PS5_SESS_CONNECTED) {
            printf("[+] %s: Remote Play session connected to %s\n", PS5_PLUGIN_ID, g_sess.host);
            memset(&g_conn, 0, sizeof(g_conn));
            reply_connect_waiter(sock, 1, NULL);
            flush_pending_on_connect();
        }
        if (g_sess.state == PS5_SESS_ERROR) {
            printf("[-] %s: %s\n", PS5_PLUGIN_ID, g_sess.last_err);
            if (!connect_again(g_sess.last_err)) {
                reply_connect_waiter(sock, 0, g_sess.last_err[0] ? g_sess.last_err : "connect_failed");
                cancel_tasks();
            }
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
            g_tap_btn = 0;
            ps5_session_close(&g_sess);
        }

        now = plg_mono_ms();
        if (g_tap_btn && now >= g_tap_release_ms) {
            if (g_sess.state == PS5_SESS_CONNECTED) {
                (void)ps5_session_set_button(&g_sess, g_tap_btn, 0);
            }
            g_tap_btn = 0;
            g_tap_release_ms = 0;
        }
        if (g_held_btn && now >= g_held_deadline_ms) {
            if (g_held_sent && g_sess.state == PS5_SESS_CONNECTED) {
                (void)ps5_session_set_button(&g_sess, g_held_btn, 0);
            }
            g_held_btn = 0;
            g_held_sent = 0;
            g_held_start_ms = 0;
            g_held_deadline_ms = 0;
        }

        step_pending_queue();
        step_wake_runner();
        step_connect();

        now = plg_mono_ms();
        int burst_due = 0;
        for (int i = 0; i < g_ndevs; i++) {
            if (g_burst_end[i] && now >= g_burst_end[i]) g_burst_end[i] = 0;
            if (g_burst_end[i] && now - g_last_state_ms >= 1100) burst_due = 1;
            if (g_burst_still[i] && now >= g_burst_still[i] && now - g_last_state_ms >= 1100) burst_due = 1;
        }
        if (g_ndevs > 0 && (burst_due || !g_last_state_ms || now - g_last_state_ms >= PS5_STATE_INTERVAL_MS)) {
            report_states(sock);
        }

        if (g_idle_timeout_s > 0 && g_sess.state == PS5_SESS_CONNECTED &&
            !g_held_btn && !g_tap_btn && !g_pend_count && !g_wake.active &&
            now >= g_sess.last_cmd_ms + (uint64_t)g_idle_timeout_s * 1000ULL) {
            printf("[*] %s: closing idle session to %s\n", PS5_PLUGIN_ID, g_sess.host);
            ps5_session_close(&g_sess);
        }
    }

    if (g_inv && g_inv->fd >= 0) close(g_inv->fd);
    tmp_free(g_inv, sizeof(*g_inv));
    release_active_keys();
    ps5_session_close(&g_sess);
    unlink(sock_path);
    return 0;
}
