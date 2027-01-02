/* PlayStation 5 AVA1 (ps5upload) plugin for Harmony-NG.
 *
 * Connects directly to ps5upload.elf on a jailbroken PS5 over TCP port 9120
 * using the AVA1 binary protocol (Noise_XX_25519_ChaChaPoly_BLAKE2b + 6-digit
 * CPace pairing via Monocypher) to launch/kill/suspend/resume games, launch
 * the browser, send toast notifications, and control Standby/Shutdown/Reboot. */
#include "ava1_client.h"
#include "hub_devices.h"
#include "events.h"
#include <ctype.h>
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#define ID "ps5-ava"
#ifndef PS5_AVA_MAX_DEVS
#define PS5_AVA_MAX_DEVS 4
#endif
#ifndef PS5_AVA_STATE_INTERVAL_MS
#define PS5_AVA_STATE_INTERVAL_MS 15000
#endif
#ifndef PS5_AVA_OFFLINE_MAX_MS
#define PS5_AVA_OFFLINE_MAX_MS 120000
#endif

typedef struct {
    char device_id[64];
    char host[128];
    int port;
} ava_inv_dev_t;

static ava_inv_dev_t g_devs[PS5_AVA_MAX_DEVS], g_listed[PS5_AVA_MAX_DEVS];
static int g_ndevs, g_nlisted;
static int g_misses[PS5_AVA_MAX_DEVS];
static uint64_t g_skip_until[PS5_AVA_MAX_DEVS];
static char g_last_sig[PS5_AVA_MAX_DEVS][128];
static inv_t *g_inv;
static uint64_t g_inv_next;
static uint64_t g_last_state_ms;

typedef struct {
    int active;
    ava1_conn_t conn;
    uint64_t until_ms;
} ps5_pair_state_t;

static const char *g_data_dir = NULL;
static ava1_identity_t g_id;
static ava1_conn_t g_sess;
static ps5_pair_state_t g_pair;
static long g_idle_timeout_s = 300;

/* -------------------------------------------------------------------------
 * JSON & Title Helpers
 * ------------------------------------------------------------------------- */
static int looks_like_title_id(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s);
    if (len != 9) return 0;
    for (int i = 0; i < 4; i++) {
        if (!(s[i] >= 'A' && s[i] <= 'Z') && !(s[i] >= 'a' && s[i] <= 'z')) return 0;
    }
    for (int i = 4; i < 9; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

static void normalize_title_id(const char *in, char out[16]) {
    size_t i = 0;
    for (; in[i] && i < 15; i++) {
        out[i] = (char)toupper((unsigned char)in[i]);
    }
    out[i] = '\0';
}

static int parse_pin6(const char *pin_str, uint32_t *code_out) {
    if (!pin_str) return -1;
    char digits[8];
    size_t n = 0;
    for (const char *p = pin_str; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            if (n >= 6) return -1;
            digits[n++] = *p;
        } else if (*p != ' ' && *p != '\t' && *p != '-') {
            return -1;
        }
    }
    if (n != 6) return -1;
    digits[6] = '\0';
    *code_out = (uint32_t)strtoul(digits, NULL, 10);
    return 0;
}

/* Parses focus_app_id or first non-shell app_id from proc.focus / app.lifecycle JSON */
static unsigned int extract_focus_app_id(const char *json, const char *target_tid_or_null) {
    if (!json) return 0;
    if (!target_tid_or_null) {
        long fid = plg_json_int(json, "focus_app_id", -1);
        if (fid > 0 && fid != 7) return (unsigned int)fid;
        long big = plg_json_int(json, "big_app_id", -1);
        if (big > 0 && big != 7) return (unsigned int)big;
    }
    const char *p = json;
    unsigned int fallback = 0;
    while ((p = strstr(p, "{")) != NULL) {
        const char *end = strchr(p, '}');
        if (!end) break;
        size_t span = (size_t)(end - p + 1);
        if (span < 512) {
            char obj[512];
            memcpy(obj, p, span);
            obj[span] = '\0';
            long aid = plg_json_int(obj, "app_id", 0);
            char tid[32] = "";
            plg_json_str(obj, "title_id", tid, sizeof(tid));
            if (target_tid_or_null) {
                if (aid > 0 && tid[0] && strcasecmp(tid, target_tid_or_null) == 0) {
                    return (unsigned int)aid;
                }
            } else if (aid > 0 && aid != 7 && (!tid[0] || strncasecmp(tid, "NPXS", 4) != 0)) {
                fallback = (unsigned int)aid;
                break;
            }
        }
        p = end + 1;
    }
    return fallback;
}

static void reply_capped(int sfd, const plg_msg_t *m, int ok, const char *reason) {
    if (!reason || !reason[0]) { plg_reply(sfd, m, ok, NULL); return; }
    char short_err[124];
    size_t n = strlen(reason);
    if (n > sizeof(short_err) - 1) {
        n = sizeof(short_err) - 1;
        while (n > 0 && ((unsigned char)reason[n] & 0xC0) == 0x80) n--;
    }
    memcpy(short_err, reason, n);
    short_err[n] = '\0';
    plg_reply(sfd, m, ok, short_err);
}

static const char *next_json_obj(const char *p, const char **end_out) {
    while (*p && *p != '{') p++;
    if (!*p) return NULL;
    const char *start = p;
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            if (--depth == 0) {
                *end_out = p + 1;
                return start;
            }
        }
    }
    return NULL;
}

static void extract_focus_title_id(const char *json, char out[32]) {
    out[0] = '\0';
    if (!json) return;
    long fid = plg_json_int(json, "focus_app_id", -1);
    long big = plg_json_int(json, "big_app_id", -1);
    const char *p = strstr(json, "\"apps\"");
    if (p) p = strchr(p, '[');
    if (!p) p = json;
    char big_tid[32] = "", fallback[32] = "";
    const char *end = NULL;
    while ((p = next_json_obj(p, &end)) != NULL) {
        size_t span = (size_t)(end - p);
        if (span < 1024) {
            char obj[1024];
            memcpy(obj, p, span);
            obj[span] = '\0';
            long aid = plg_json_int(obj, "app_id", 0);
            char tid[32] = "";
            plg_json_str(obj, "title_id", tid, sizeof(tid));
            if (tid[0] && aid != 7 && strncasecmp(tid, "NPXS", 4) != 0) {
                if (fid > 0 && aid == fid) {
                    snprintf(out, 32, "%s", tid);
                    return;
                }
                if (big > 0 && aid == big && !big_tid[0]) snprintf(big_tid, sizeof(big_tid), "%s", tid);
                if (!fallback[0]) snprintf(fallback, sizeof(fallback), "%s", tid);
            }
        }
        p = end;
    }
    if (fid == 7) return;
    if (big_tid[0]) snprintf(out, 32, "%s", big_tid);
    else if (fallback[0]) snprintf(out, 32, "%s", fallback);
}

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, ID) != 0 || strcmp(source, "plugin") != 0 || g_nlisted >= PS5_AVA_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    ava_inv_dev_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    plg_json_str(dev, "id", tmp.device_id, sizeof(tmp.device_id));
    plg_json_str(from, "host", tmp.host, sizeof(tmp.host));
    tmp.port = (int)plg_json_num(from, "port", AVA1_DEFAULT_PORT, 1, 65535);
    if (tmp.device_id[0] && tmp.host[0]) g_listed[g_nlisted++] = tmp;
}

static void inv_done(void) {
    if (g_nlisted != g_ndevs || (g_ndevs && memcmp(g_listed, g_devs, (size_t)g_ndevs * sizeof(g_devs[0])) != 0)) {
        g_last_state_ms = 0;
        memset(g_misses, 0, sizeof(g_misses));
        memset(g_skip_until, 0, sizeof(g_skip_until));
        memset(g_last_sig, 0, sizeof(g_last_sig));
    }
    memset(g_devs, 0, sizeof(g_devs));
    if (g_nlisted > 0) memcpy(g_devs, g_listed, (size_t)g_nlisted * sizeof(g_devs[0]));
    g_ndevs = g_nlisted;
}

static void refresh_host(const char *host, int port) {
    for (int i = 0; i < g_ndevs; i++) {
        if (plg_streq(g_devs[i].host, host) && g_devs[i].port == port) {
            g_misses[i] = 0;
            g_skip_until[i] = 0;
        }
    }
    g_last_state_ms = 0;
}

/* -------------------------------------------------------------------------
 * Session & Pairing Management
 * ------------------------------------------------------------------------- */
static void pair_close(void) {
    ava1_conn_close(&g_pair.conn);
    g_pair.active = 0;
    g_pair.until_ms = 0;
}

static void sess_close(void) {
    if (g_sess.fd >= 0 && g_sess.keyed) (void)ava1_conn_send_bye(&g_sess);
    ava1_conn_close(&g_sess);
}

static int ensure_session(const char *host, int port, char *err, size_t err_sz) {
    int use_port = port > 0 ? port : AVA1_DEFAULT_PORT;
    if (g_sess.fd >= 0 && g_sess.paired &&
        plg_streq(g_sess.host, host) && g_sess.port == use_port) {
        return 0;
    }
    uint8_t expected_pub[32];
    if (ava1_peer_load(g_data_dir, host, expected_pub) != 0) {
        snprintf(err, err_sz, "Not paired with PS5 %s (run pairing first)", host);
        return -1;
    }
    sess_close();
    if (ava1_conn_handshake(&g_sess, host, use_port, &g_id, expected_pub, err, err_sz) != 0) {
        return -1;
    }
    if (!g_sess.paired) {
        sess_close();
        snprintf(err, err_sz, "PS5 %s no longer trusts this Hub; pair again", host);
        return -1;
    }
    printf("[+] %s: connected to %s:%d (%s)\n", ID, host, use_port, g_sess.peer_name);
    return 0;
}

static void do_start_pair(const char *host, int port) {
    pair_close();
    sess_close();
    if (!host || !host[0]) {
        plg_status(ID, 0, "start_pair", "error", "PS5 IP address or hostname is required.", "");
        return;
    }
    char err[256];
    int use_port = port > 0 ? port : AVA1_DEFAULT_PORT;
    if (ava1_conn_handshake(&g_pair.conn, host, use_port, &g_id, NULL, err, sizeof(err)) != 0) {
        plg_status(ID, 0, "start_pair", "error", err, "");
        return;
    }
    if (g_pair.conn.knows_you) {
        if (ava1_peer_save(g_data_dir, host, g_pair.conn.peer_pub, g_pair.conn.peer_name) != 0) {
            pair_close();
            plg_status(ID, 0, "start_pair", "error", "Failed saving PS5 peer key.", "");
            return;
        }
        g_sess = g_pair.conn;
        ava1_conn_init(&g_pair.conn);
        g_pair.active = 0;
        printf("[+] %s: already paired with %s (%s)\n", ID, host, g_sess.peer_name);
        plg_status(ID, 1, "start_pair", "done", "Already paired with PS5.", "");
        return;
    }
    g_pair.active = 1;
    g_pair.until_ms = plg_mono_ms() + AVA1_PAIR_TIMEOUT_MS;
    printf("[*] %s: pairing started with %s:%d, awaiting 6-digit CPace code\n", ID, host, use_port);
    plg_status(ID, 1, "start_pair", "pin", "Enter the 6-digit pairing code shown on your PS5.", "");
}

static void do_finish_pair(const char *pin) {
    if (!g_pair.active || g_pair.conn.fd < 0 || plg_mono_ms() > g_pair.until_ms) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Pairing session expired; start pairing again.", "");
        return;
    }
    uint32_t code = 0;
    if (parse_pin6(pin, &code) != 0) {
        plg_status(ID, 0, "finish_pair", "error", "Pairing code must be 6 digits.", "");
        return;
    }
    char err[256];
    if (ava1_conn_pair_cpace(&g_pair.conn, code, err, sizeof(err)) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", err, "");
        return;
    }
    if (ava1_peer_save(g_data_dir, g_pair.conn.host, g_pair.conn.peer_pub, g_pair.conn.peer_name) != 0) {
        pair_close();
        plg_status(ID, 0, "finish_pair", "error", "Failed saving paired PS5 identity.", "");
        return;
    }
    g_sess = g_pair.conn;
    ava1_conn_init(&g_pair.conn);
    g_pair.active = 0;
    g_pair.until_ms = 0;
    printf("[+] %s: paired with PS5 %s (%s)\n", ID, g_sess.host, g_sess.peer_name);
    plg_status(ID, 1, "finish_pair", "done", "Paired with PS5.", "");
}

/* -------------------------------------------------------------------------
 * Command Dispatch
 * ------------------------------------------------------------------------- */
static int handle_launch(const char *host, const char *target, char *err, size_t err_sz) {
    if (!target || !target[0]) { snprintf(err, err_sz, "missing title_id"); return -1; }
    char tid[16];
    normalize_title_id(target, tid);
    char req[64], resp[512];
    snprintf(req, sizeof(req), "{\"title_id\":\"%s\"}", tid);
    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LAUNCH, req,
                           resp, sizeof(resp), NULL, NULL, err, err_sz) != 0) {
        printf("[-] %s: Launch %s failed: %s\n", ID, tid, err);
        return -1;
    }
    printf("[+] %s: launched %s on %s\n", ID, tid, host);
    return 0;
}

static int handle_lifecycle(const char *host, const char *action, const char *target, char *err, size_t err_sz) {
    unsigned int app_id = 0;
    if (target && target[0] && target[0] >= '0' && target[0] <= '9') {
        app_id = (unsigned int)strtoul(target, NULL, 10);
    } else {
        char tid_buf[16];
        const char *tid = NULL;
        if (target && target[0]) {
            normalize_title_id(target, tid_buf);
            tid = tid_buf;
        }
        char *focus_json = (char *)malloc(16384);
        if (focus_json) {
            if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_PROC_FOCUS, NULL,
                                   focus_json, 16384, NULL, NULL, err, err_sz) == 0) {
                app_id = extract_focus_app_id(focus_json, tid);
            }
            if (app_id == 0 && !tid) {
                if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIFECYCLE, "{\"action\":\"list\"}",
                                       focus_json, 16384, NULL, NULL, err, err_sz) == 0) {
                    app_id = extract_focus_app_id(focus_json, NULL);
                }
            }
            free(focus_json);
        }
    }
    if (app_id == 0) {
        snprintf(err, err_sz, "no running app found");
        printf("[-] %s: no running app found for %s on %s\n", ID, action, host);
        return -1;
    }
    char req[96], resp[256];
    snprintf(req, sizeof(req), "{\"action\":\"%s\",\"app_id\":%u}", action, app_id);
    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIFECYCLE, req,
                           resp, sizeof(resp), NULL, NULL, err, err_sz) != 0) {
        printf("[-] %s: %s app_id=%u failed: %s\n", ID, action, app_id, err);
        return -1;
    }
    printf("[+] %s: %s app_id=%u on %s\n", ID, action, app_id, host);
    return 0;
}

static void report_states(int sfd) {
    if (g_ndevs <= 0 || g_pair.active) return;
    uint64_t now = plg_mono_ms();
    if (g_last_state_ms && now - g_last_state_ms < 1100) return;
    int changed = 0;
    for (int i = 0; i < g_ndevs; i++) {
        int avail = 0;
        const char *power = "unknown";
        char app[32] = "";
        if (now >= g_skip_until[i]) {
            char err[256];
            int connected = (g_sess.fd >= 0 && g_sess.paired &&
                             plg_streq(g_sess.host, g_devs[i].host) && g_sess.port == g_devs[i].port);
            if (!connected) {
                uint8_t dummy[32];
                if (ava1_peer_load(g_data_dir, g_devs[i].host, dummy) == 0 &&
                    ensure_session(g_devs[i].host, g_devs[i].port, err, sizeof(err)) == 0) {
                    connected = 1;
                }
            }
            if (connected) {
                char *focus_buf = tmp_alloc(16384);
                if (focus_buf) {
                    uint64_t saved_last = g_sess.last_cmd_ms;
                    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_PROC_FOCUS, NULL,
                                           focus_buf, 16384, NULL, NULL, err, sizeof(err)) == 0) {
                        avail = 1;
                        power = "on";
                        extract_focus_title_id(focus_buf, app);
                        g_misses[i] = 0;
                        g_skip_until[i] = 0;
                    } else if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIFECYCLE, "{\"action\":\"list\"}",
                                                  focus_buf, 16384, NULL, NULL, err, sizeof(err)) == 0) {
                        avail = 1;
                        power = "on";
                        extract_focus_title_id(focus_buf, app);
                        g_misses[i] = 0;
                        g_skip_until[i] = 0;
                    }
                    g_sess.last_cmd_ms = saved_last;
                    tmp_free(focus_buf, 16384);
                }
            }
            if (!avail) {
                uint64_t gap = (uint64_t)PS5_AVA_STATE_INTERVAL_MS << (g_misses[i] < 6 ? g_misses[i] + 1 : 7);
                if (g_misses[i] < 100) g_misses[i]++;
                g_skip_until[i] = plg_mono_ms() + (gap < PS5_AVA_OFFLINE_MAX_MS ? gap : PS5_AVA_OFFLINE_MAX_MS);
            }
        }
        char sig[128];
        snprintf(sig, sizeof(sig), "%d|%s|%s", avail, power, app);
        if (strcmp(sig, g_last_sig[i]) != 0) {
            changed = 1;
            snprintf(g_last_sig[i], sizeof(g_last_sig[i]), "%s", sig);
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
    if (changed || !g_last_state_ms || now - g_last_state_ms >= PS5_AVA_STATE_INTERVAL_MS) {
        hub_state_send(sfd, ID);
        g_last_state_ms = plg_mono_ms();
    } else {
        s_states_len = 0;
    }
}

static void setup_reply_checked(int sfd, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (plg_setup_reply(sfd, req_id, ok, reason, data_json) != 0)
        plg_setup_reply(sfd, req_id, 0, "Setup reply too large", NULL);
}

static void handle_setup(int sfd, const char *buf) {
    char req_id[64], action[64], pobj[1024];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    int has_params = plg_setup_params_copy(buf, pobj, sizeof(pobj)) == 0;
    if (plg_streq(action, "get_config")) {
        setup_reply_checked(sfd, req_id, 1, NULL,
                            "{\"message\":\"Enter PS5 IP and AVA1 port (9120) to check connection or list installed PPSA titles.\"}");
        return;
    }
    if (!plg_streq(action, "reset_peer") && !plg_streq(action, "test_connection") && !plg_streq(action, "list_apps")) {
        setup_reply_checked(sfd, req_id, 0, "unknown setup action", NULL);
        return;
    }
    char host[128] = "", port_s[32] = "", idle_s_str[32] = "";
    int port = AVA1_DEFAULT_PORT;
    long idle_s = 300;
    int has_idle = 0;
    if (has_params) {
        plg_json_str(pobj, "host", host, sizeof(host));
        plg_json_str(pobj, "port", port_s, sizeof(port_s));
        plg_json_str(pobj, "idle_timeout_s", idle_s_str, sizeof(idle_s_str));
    }
    if (port_s[0]) {
        char *end = NULL;
        long pv = strtol(port_s, &end, 10);
        if (!end || end == port_s || *end != '\0' || pv < 1 || pv > 65535) {
            setup_reply_checked(sfd, req_id, 0, "Invalid port (must be 1-65535)", NULL);
            return;
        }
        port = (int)pv;
    }
    if (idle_s_str[0]) {
        char *end = NULL;
        long iv = strtol(idle_s_str, &end, 10);
        if (!end || end == idle_s_str || *end != '\0' || iv < 0 || iv > 86400) {
            setup_reply_checked(sfd, req_id, 0, "Invalid idle_timeout_s (must be 0-86400)", NULL);
            return;
        }
        idle_s = iv;
        has_idle = 1;
    }
    if (!host[0] || !plg_host_name_ok(host)) {
        setup_reply_checked(sfd, req_id, 0, "Valid PS5 IP address or hostname is required", NULL);
        return;
    }
    char h_esc[256];
    plg_json_escape(host, h_esc, sizeof(h_esc));
    if (plg_streq(action, "reset_peer")) {
        char safe[80], ppath[256];
        ava1_sanitize_host(host, safe, sizeof(safe));
        snprintf(ppath, sizeof(ppath), "%s/peer-%s", g_data_dir, safe);
        int rm = unlink(ppath);
        if (rm != 0 && errno != ENOENT) {
            setup_reply_checked(sfd, req_id, 0, strerror(errno), NULL);
            return;
        }
        if (g_sess.fd >= 0 && plg_streq(g_sess.host, host)) sess_close();
        if (g_pair.active && plg_streq(g_pair.conn.host, host)) pair_close();
        setup_reply_checked(sfd, req_id, 1, NULL,
                            rm == 0 ? "{\"message\":\"Saved peer pin cleared. Run pairing to pair again.\"}"
                                    : "{\"message\":\"No saved peer pin found for this host.\"}");
        return;
    }
    char err[256];
    if (ensure_session(host, port, err, sizeof(err)) != 0) {
        setup_reply_checked(sfd, req_id, 0, err, NULL);
        return;
    }
    if (plg_streq(action, "test_connection")) {
        uint8_t info_buf[512];
        size_t info_len = 0;
        char msg[384] = "Connected (paired)", msg_esc[768], data[1600];
        if (ava1_conn_rpc_raw(&g_sess, AVA1_METHOD_NODE_INFO, NULL, 0,
                              info_buf, sizeof(info_buf), &info_len, err, sizeof(err)) != 0) {
            setup_reply_checked(sfd, req_id, 0, err, NULL);
            return;
        }
        ava1_node_info_t ni;
        if (ava1_node_info_decode(info_buf, info_len, &ni) == 0) {
            snprintf(msg, sizeof(msg), "Connected: %.*s on %.*s (%.*s)",
                     (int)ni.version_len, (const char *)ni.version,
                     (int)ni.platform_len, (const char *)ni.platform,
                     (int)ni.name_len, (const char *)ni.name);
        }
        if (has_idle) g_idle_timeout_s = idle_s;
        refresh_host(host, port);
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        if (has_idle) {
            snprintf(data, sizeof(data),
                     "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"port\":%d,\"idle_timeout_s\":%ld},"
                     "\"device_config\":{\"host\":\"%s\",\"port\":%d,\"idle_timeout_s\":%ld}}",
                     msg_esc, h_esc, port, idle_s, h_esc, port, idle_s);
        } else {
            snprintf(data, sizeof(data),
                     "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"port\":%d},"
                     "\"device_config\":{\"host\":\"%s\",\"port\":%d}}",
                     msg_esc, h_esc, port, h_esc, port);
        }
        setup_reply_checked(sfd, req_id, 1, NULL, data);
        return;
    }
    /* list_apps */
    int more = 0;
    char *focus_buf = tmp_alloc(16384);
    if (!focus_buf) {
        setup_reply_checked(sfd, req_id, 0, "Out of memory", NULL);
        return;
    }
    if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LIST, NULL,
                           focus_buf, 16384, NULL, &more, err, sizeof(err)) != 0) {
        if (ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_DB_QUERY, NULL,
                               focus_buf, 16384, NULL, &more, err, sizeof(err)) != 0) {
            tmp_free(focus_buf, 16384);
            setup_reply_checked(sfd, req_id, 0, err, NULL);
            return;
        }
    }
    char list[4096];
    list[0] = '\0';
    size_t pos = 0;
    int count = 0, truncated = more || strlen(focus_buf) >= 16383;
    const char *p = strstr(focus_buf, "\"apps\"");
    if (p) p = strchr(p, '[');
    if (!p) p = focus_buf;
    const char *end = NULL;
    while ((p = next_json_obj(p, &end)) != NULL) {
        size_t span = (size_t)(end - p);
        if (span < 1024) {
            char obj[1024], tid[32] = "", tname[128] = "";
            memcpy(obj, p, span);
            obj[span] = '\0';
            plg_json_str(obj, "title_id", tid, sizeof(tid));
            plg_json_str(obj, "title_name", tname, sizeof(tname));
            if (tid[0]) {
                int w = snprintf(list + pos, sizeof(list) - pos, "%s%s: launch:%s",
                                 count ? "; " : "", tname[0] ? tname : tid, tid);
                if (w < 0 || (size_t)w >= sizeof(list) - pos) {
                    list[pos] = '\0';
                    truncated = 1;
                    break;
                }
                pos += (size_t)w;
                count++;
            }
        }
        p = end;
    }
    tmp_free(focus_buf, 16384);
    char summary[4400], esc[7600], data[7900];
    snprintf(summary, sizeof(summary), count ? "Installed apps (%d%s): %s" : "No installed apps returned.",
             count, truncated ? "+" : "", list);
    plg_json_escape(summary, esc, sizeof(esc));
    snprintf(data, sizeof(data), "{\"message\":\"%s\"}", esc);
    setup_reply_checked(sfd, req_id, 1, NULL, data);
}

static void on_event(const char *name, const char *buf) {
    if (strcmp(name, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
        if (g_inv) g_inv->next = 0;
        g_inv_next = 0;
    }
}

static void handle_command(int sfd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(sfd, buf);
        return;
    }
    if (m.stale) return;

    int cfg_port = (int)plg_json_int(buf, "port", AVA1_DEFAULT_PORT);
    long idle_s = plg_json_int(buf, "idle_timeout_s", 300);
    g_idle_timeout_s = idle_s < 0 ? 0 : idle_s;

    if (plg_streq(m.action, "finish_pair") || plg_streq(m.action, "pin")) {
        char pin[32] = "";
        plg_json_str(buf, "pin", pin, sizeof(pin));
        if (!pin[0]) plg_json_str(buf, "value", pin, sizeof(pin));
        do_finish_pair(pin);
        return;
    }
    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "start") ||
        plg_streq(m.command, "Pair")) {
        do_start_pair(m.host, cfg_port);
        return;
    }

    if (!m.command[0] || !plg_once(&m)) return;
    if (!m.host[0]) {
        printf("[-] %s: command \"%s\" missing host\n", ID, m.command);
        plg_reply(sfd, &m, 0, "missing host");
        return;
    }

    if (plg_streq(m.command, "Disconnect")) {
        sess_close();
        plg_reply(sfd, &m, 1, NULL);
        return;
    }

    char err[256];
    if (ensure_session(m.host, cfg_port, err, sizeof(err)) != 0) {
        printf("[-] %s: %s\n", ID, err);
        reply_capped(sfd, &m, 0, err);
        return;
    }
    refresh_host(m.host, cfg_port);

    if (plg_streq(m.command, "Connect")) {
        reply_capped(sfd, &m, 1, NULL);
        return;
    }

    if (plg_streq(m.command, "PowerOff") || plg_streq(m.command, "Shutdown")) {
        char resp[256];
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"shutdown\"}",
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: Shutdown failed: %s\n", ID, err);
        else printf("[+] %s: sent shutdown to %s\n", ID, m.host);
        sess_close();
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "Standby") || plg_streq(m.command, "Rest")) {
        char resp[256];
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"standby\"}",
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: Standby failed: %s\n", ID, err);
        else printf("[+] %s: sent standby to %s\n", ID, m.host);
        sess_close();
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "Reboot")) {
        char resp[256];
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"reboot\"}",
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: Reboot failed: %s\n", ID, err);
        else printf("[+] %s: sent reboot to %s\n", ID, m.host);
        sess_close();
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "PowerTick")) {
        char resp[256];
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_POWER_CONTROL, "{\"action\":\"tick\"}",
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: PowerTick failed: %s\n", ID, err);
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "Browser")) {
        char resp[256];
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_APP_LAUNCH_BROWSER, NULL,
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: Browser failed: %s\n", ID, err);
        else printf("[+] %s: launched browser on %s\n", ID, m.host);
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "Status")) {
        uint8_t info_buf[512];
        size_t info_len = 0;
        if (ava1_conn_rpc_raw(&g_sess, AVA1_METHOD_NODE_INFO, NULL, 0,
                              info_buf, sizeof(info_buf), &info_len, err, sizeof(err)) == 0) {
            ava1_node_info_t ni;
            if (ava1_node_info_decode(info_buf, info_len, &ni) == 0) {
                printf("[+] %s: %.*s on %.*s (%.*s)\n", ID,
                       (int)ni.version_len, (const char *)ni.version,
                       (int)ni.platform_len, (const char *)ni.platform,
                       (int)ni.name_len, (const char *)ni.name);
            }
            reply_capped(sfd, &m, 1, NULL);
        } else {
            printf("[-] %s: Status failed: %s\n", ID, err);
            reply_capped(sfd, &m, 0, err);
        }
        return;
    }

    if (plg_streq(m.command, "PayloadShutdown")) {
        int rc = ava1_conn_rpc_raw(&g_sess, AVA1_METHOD_NODE_SHUTDOWN, NULL, 0,
                                   NULL, 0, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: PayloadShutdown failed: %s\n", ID, err);
        else printf("[+] %s: shut down ps5upload payload on %s\n", ID, m.host);
        sess_close();
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_streq(m.command, "KillCurrent")) {
        int rc = handle_lifecycle(m.host, "kill", NULL, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (plg_streq(m.command, "SuspendCurrent")) {
        int rc = handle_lifecycle(m.host, "suspend", NULL, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (plg_streq(m.command, "ResumeCurrent")) {
        int rc = handle_lifecycle(m.host, "resume", NULL, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_prefix(m.command, "launch:")) {
        int rc = handle_launch(m.host, m.command + 7, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (plg_prefix(m.command, "app:")) {
        int rc = handle_launch(m.host, m.command + 4, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (looks_like_title_id(m.command)) {
        int rc = handle_launch(m.host, m.command, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_prefix(m.command, "kill:")) {
        int rc = handle_lifecycle(m.host, "kill", m.command + 5, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (plg_prefix(m.command, "suspend:")) {
        int rc = handle_lifecycle(m.host, "suspend", m.command + 8, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }
    if (plg_prefix(m.command, "resume:")) {
        int rc = handle_lifecycle(m.host, "resume", m.command + 7, err, sizeof(err));
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    if (plg_prefix(m.command, "toast:")) {
        char esc[1024], req[1280], resp[256];
        plg_json_escape(m.command + 6, esc, sizeof(esc));
        snprintf(req, sizeof(req),
                 "{\"messageType\":0,\"summary\":\"Harmony-NG\",\"messageBody\":\"%s\","
                 "\"imageUri\":\"\",\"actionUrl\":\"\",\"useIconImageUri\":false}",
                 esc);
        int rc = ava1_conn_rpc_text(&g_sess, AVA1_METHOD_TOAST_SEND, req,
                                    resp, sizeof(resp), NULL, NULL, err, sizeof(err));
        if (rc != 0) printf("[-] %s: Toast failed: %s\n", ID, err);
        else printf("[+] %s: sent toast to %s\n", ID, m.host);
        reply_capped(sfd, &m, rc == 0, rc == 0 ? NULL : err);
        return;
    }

    printf("[-] %s: unknown command \"%s\"\n", ID, m.command);
    reply_capped(sfd, &m, 0, "unknown command");
}

static void maintain_conn(ava1_conn_t *c, uint64_t now, int is_pair) {
    if (c->fd < 0) return;
    if (now - c->last_rx_ms > AVA1_DEAD_AFTER_MS) {
        printf("[-] %s: connection to %s timed out\n", ID, c->host);
        if (is_pair) pair_close();
        else sess_close();
        return;
    }
    if (now - c->last_ping_ms >= AVA1_PING_INTERVAL_MS) {
        if (ava1_conn_send_ping(c) != 0) {
            if (is_pair) pair_close();
            else sess_close();
            return;
        }
    }
    if (!is_pair && g_idle_timeout_s > 0 &&
        now - c->last_cmd_ms > (uint64_t)g_idle_timeout_s * 1000ULL) {
        printf("[*] %s: closing idle session to %s\n", ID, c->host);
        sess_close();
    }
}

int main(int argc, char **argv) {
    char sock_path[128];
    int sfd = plg_open(argc, argv, ID, sock_path, sizeof(sock_path));
    if (sfd < 0) return 1;

    g_data_dir = plg_data_dir(ID);
    ava1_conn_init(&g_sess);
    ava1_conn_init(&g_pair.conn);
    if (ava1_load_or_create_identity(g_data_dir, &g_id) != 0) {
        fprintf(stderr, "[-] %s: failed initializing X25519 identity\n", ID);
        close(sfd);
        unlink(sock_path);
        return 1;
    }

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
                if (g_inv->fd < 0) g_inv->next = now + 5000;
                g_inv_next = g_inv->next;
                if (g_inv->fd < 0) { tmp_free(g_inv, sizeof(*g_inv)); g_inv = NULL; }
            } else {
                g_inv_next = now + 5000;
            }
        }
        if (g_pair.active && now > g_pair.until_ms) pair_close();
        if (g_pair.active) maintain_conn(&g_pair.conn, now, 1);
        if (g_sess.fd >= 0) maintain_conn(&g_sess, now, 0);

        struct pollfd pfds[3];
        nfds_t nfds = 1;
        pfds[0].fd = sfd;
        pfds[0].events = POLLIN;
        int tcp_is_pair = 0, tcp_i = -1, inv_i = -1;
        if (g_pair.active && g_pair.conn.fd >= 0) {
            tcp_i = (int)nfds;
            pfds[nfds].fd = g_pair.conn.fd;
            pfds[nfds++].events = POLLIN;
            tcp_is_pair = 1;
        } else if (g_sess.fd >= 0) {
            tcp_i = (int)nfds;
            pfds[nfds].fd = g_sess.fd;
            pfds[nfds++].events = POLLIN;
        }
        if (g_inv && g_inv->fd >= 0) {
            inv_i = (int)nfds;
            pfds[nfds].fd = g_inv->fd;
            pfds[nfds++].events = g_inv->sent ? POLLIN : POLLOUT;
        }

        int pr = poll(pfds, nfds, tcp_i >= 0 ? 500 : 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (tcp_i >= 0 && (pfds[tcp_i].revents & (POLLIN | POLLERR | POLLHUP))) {
            ava1_conn_t *c = tcp_is_pair ? &g_pair.conn : &g_sess;
            if (ava1_conn_poll_rx(c) != 0) {
                if (tcp_is_pair) pair_close();
                else sess_close();
            }
        }
        if (pfds[0].revents & POLLIN) {
            ssize_t n = recv(sfd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                handle_command(sfd, buf);
            }
        }
        if (inv_i >= 0) {
            if (inv_step(g_inv, pr > 0 ? pfds[inv_i].revents : 0, inv_device)) inv_done();
            if (g_inv->fd < 0) {
                g_inv_next = g_inv->next;
                tmp_free(g_inv, sizeof(*g_inv)); g_inv = NULL;
            }
        }
        if (g_ndevs > 0 && !g_pair.active &&
            (!g_last_state_ms || plg_mono_ms() - g_last_state_ms >= PS5_AVA_STATE_INTERVAL_MS)) {
            report_states(sfd);
        }
    }
    if (g_inv && g_inv->fd >= 0) close(g_inv->fd);
    tmp_free(g_inv, sizeof(*g_inv));

    pair_close();
    sess_close();
    crypto_wipe(&g_id, sizeof(g_id));
    close(sfd);
    unlink(sock_path);
    return 0;
}
