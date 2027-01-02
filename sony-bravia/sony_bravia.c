/* Sony Bravia TV (2013 and later) over its IP control API: plain HTTP with the TV's
 * pre-shared key (TV: Settings > Network > Home network > IP control: Authentication
 * "Normal and Pre-Shared Key", and a key). Remote keys as IRCC codes (SOAP), power, volume,
 * inputs, tuner info, apps and text as JSON-RPC (/sony/system, /sony/audio, /sony/avContent,
 * /sony/appControl). Wake-on-LAN for PowerOn while the TV is off the network. */
static int is_input_cmd(const char *cmd);
#define HUB_INPUTS is_input_cmd
#include "hub_devices.h"
#include "events.h"
#include "wol.h"
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#define ID "sony-bravia"
#define HTTP_MS 1500
#ifndef BRAVIA_PORT
#define BRAVIA_PORT 80
#endif

static const char *s_data;
static int s_media = -1;

#define BRAVIA_MAX_DEVS 8
#ifndef BRAVIA_STATE_INTERVAL_MS
#define BRAVIA_STATE_INTERVAL_MS 15000
#endif
#ifndef BRAVIA_OFFLINE_MAX_MS
#define BRAVIA_OFFLINE_MAX_MS 120000
#endif
#define BURST_MS 15000
#define BURST_STEP_MS 500
#define STILL_REPORT_MS 2500

typedef struct {
    char device_id[64];
    char host[64];
    char psk[96];
    char mac[32];
    int n_in;
    struct { char name[64], cmd[64]; } in[16];
} bravia_dev_t;

static bravia_dev_t *s_devs, *s_listed;
static int s_ndevs, s_nlisted;
static int s_misses[BRAVIA_MAX_DEVS];
static uint64_t s_skip_until[BRAVIA_MAX_DEVS];
static uint64_t s_burst_end[BRAVIA_MAX_DEVS];
static uint64_t s_burst_still[BRAVIA_MAX_DEVS];
static inv_t *s_inv;
static uint64_t s_inv_next;
static int s_inv_dirty;
static int s_quiet;
static int s_last_http;
static uint64_t s_last_state_ms;

static int is_input_cmd(const char *cmd) {
    return plg_prefix(cmd, "HDMI") || plg_streq(cmd, "TV") || plg_streq(cmd, "InputTV") ||
           plg_streq(cmd, "Tuner") || plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:");
}

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, ID) != 0 || strcmp(source, "plugin") != 0 || s_nlisted >= BRAVIA_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    bravia_dev_t *d = &s_listed[s_nlisted];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(from, "host", d->host, sizeof(d->host));
    plg_json_str(from, "psk", d->psk, sizeof(d->psk));
    plg_json_str(from, "mac", d->mac, sizeof(d->mac));
    d->n_in = 0;
    for (int i = 0; i < 16; i++) {
        const char *cmd = NULL;
        const char *name = inv_input(s_inv, i, &cmd);
        if (!name) break;
        snprintf(d->in[d->n_in].name, sizeof(d->in[0].name), "%s", name);
        snprintf(d->in[d->n_in].cmd, sizeof(d->in[0].cmd), "%s", cmd ? cmd : "");
        d->n_in++;
    }
    if (d->device_id[0] && d->host[0]) s_nlisted++;
}

static void inv_done(void) {
    if (s_nlisted != s_ndevs || (s_ndevs && memcmp(s_listed, s_devs, (size_t)s_ndevs * sizeof(*s_devs)) != 0)) {
        s_last_state_ms = 0;
        memset(s_misses, 0, sizeof(s_misses));
        memset(s_skip_until, 0, sizeof(s_skip_until));
    }
    bravia_dev_t *next = s_nlisted ? malloc((size_t)s_nlisted * sizeof(*s_devs)) : NULL;
    if (!s_nlisted || next) {
        if (next) memcpy(next, s_listed, (size_t)s_nlisted * sizeof(*s_devs));
        free(s_devs);
        s_devs = next;
        s_ndevs = s_nlisted;
    }
    tmp_free(s_listed, BRAVIA_MAX_DEVS * sizeof(*s_listed));
    s_listed = NULL;
}

typedef struct { const char *name; unsigned char sys, cmd; } ircc_t;
static const ircc_t s_ircc[] = {
    {"1", 1, 0x00}, {"2", 1, 0x01}, {"3", 1, 0x02}, {"4", 1, 0x03}, {"5", 1, 0x04}, {"6", 1, 0x05},
    {"7", 1, 0x06}, {"8", 1, 0x07}, {"9", 1, 0x08}, {"0", 1, 0x09}, {"ChannelUp", 1, 0x10},
    {"ChannelDown", 1, 0x11}, {"VolumeUp", 1, 0x12}, {"VolumeDown", 1, 0x13}, {"VolumeMute", 1, 0x14},
    {"Mute", 1, 0x14}, {"PowerToggle", 1, 0x15}, {"Power", 1, 0x15}, {"Input", 1, 0x25},
    {"Info", 1, 0x3A}, {"Display", 1, 0x3A}, {"Home", 1, 0x60}, {"Menu", 1, 0x60}, {"Exit", 1, 0x63},
    {"Select", 1, 0x65}, {"OK", 1, 0x65}, {"Enter", 1, 0x65}, {"Right", 1, 0x33}, {"DirectionRight", 1, 0x33},
    {"Left", 1, 0x34}, {"DirectionLeft", 1, 0x34}, {"Up", 1, 0x74}, {"DirectionUp", 1, 0x74},
    {"Down", 1, 0x75}, {"DirectionDown", 1, 0x75}, {"LastChannel", 1, 0x3B}, {"Jump", 1, 0x3B},
    {"Back", 0x97, 0x23}, {"Return", 0x97, 0x23}, {"Play", 0x97, 0x1A}, {"Pause", 0x97, 0x19},
    {"Stop", 0x97, 0x18}, {"FastForward", 0x97, 0x1C}, {"Fwd", 0x97, 0x1C}, {"Rewind", 0x97, 0x1B},
    {"Rev", 0x97, 0x1B}, {"Next", 0x97, 0x3D}, {"Previous", 0x97, 0x3C}, {"Prev", 0x97, 0x3C},
    {"Record", 0x97, 0x20}, {"Options", 0x97, 0x36}, {"Red", 0x97, 0x25}, {"Green", 0x97, 0x26},
    {"Yellow", 0x97, 0x27}, {"Blue", 0x97, 0x24}, {"Captions", 0x97, 0x28}, {"Subtitles", 0x97, 0x28},
    {"TV", 1, 0x24}, {"InputTV", 1, 0x24}, {"Tuner", 1, 0x24},
    {"Netflix", 0x1A, 0x7C}, {"Guide", 0xA4, 0x5B}, {"ActionMenu", 0xC4, 0x4B},
    {NULL, 0, 0}
};

static const ircc_t *find_ircc(const char *name) {
    for (const ircc_t *k = s_ircc; k->name; k++) if (plg_streq(k->name, name)) return k;
    return NULL;
}

static void ircc_code(const ircc_t *k, char *out, size_t sz) {
    unsigned char b[13] = {0, 0, 0, (unsigned char)(k->sys == 1 ? 1 : 2), 0, 0, 0, k->sys, 0, 0, 0, k->cmd, 3};
    plg_base64(b, sizeof(b), out, sz);
}

static int post(const char *host, const char *psk, const char *path, const char *extra_headers,
                const char *body, char *resp, size_t resp_sz) {
    char hdr[512], esc[128];
    size_t i = 0;
    for (; psk[i] && psk[i] != '\r' && psk[i] != '\n' && i + 1 < sizeof(esc); i++) esc[i] = psk[i];
    esc[i] = '\0';
    snprintf(hdr, sizeof(hdr), "X-Auth-PSK: %s\r\n%s", esc, extra_headers);
    int code = resp && resp_sz > 4096
        ? plg_http_buf(host, BRAVIA_PORT, "POST", path, hdr, body, resp, resp_sz, 2500)
        : plg_http(host, BRAVIA_PORT, "POST", path, hdr, body, resp, resp_sz, HTTP_MS);
    s_last_http = code;
    if (code == 403) printf("[-] " ID ": %s refused the pre-shared key (set the same key on the TV)\n", host);
    else if (code < 0 && s_quiet) return -1;
    else if (code < 0) printf("[-] " ID ": %s does not answer\n", host);
    else if (code != 200) printf("[-] " ID ": %s answered HTTP %d to %s\n", host, code, path);
    return code == 200 ? 0 : -1;
}

static int send_ircc(const char *host, const char *psk, const char *code) {
    char body[600];
    snprintf(body, sizeof(body),
             "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
             "<u:X_SendIRCC xmlns:u=\"urn:schemas-sony-com:service:IRCC:1\"><IRCCCode>%s</IRCCCode>"
             "</u:X_SendIRCC></s:Body></s:Envelope>", code);
    return post(host, psk, "/sony/IRCC",
                "Content-Type: text/xml; charset=UTF-8\r\n"
                "SOAPACTION: \"urn:schemas-sony-com:service:IRCC:1#X_SendIRCC\"\r\n", body, NULL, 0);
}

static int rpc(const char *host, const char *psk, const char *service, const char *method, const char *version,
               const char *params, char *resp, size_t resp_sz) {
    char body[700], path[64];
    snprintf(path, sizeof(path), "/sony/%s", service);
    snprintf(body, sizeof(body), "{\"method\":\"%s\",\"id\":1,\"params\":[%s],\"version\":\"%s\"}", method,
             params, version);
    static char local[2048];
    if (!resp) {
        resp = local;
        resp_sz = sizeof(local);
    }
    if (post(host, psk, path, "Content-Type: application/json\r\n", body, resp, resp_sz) != 0) return -1;
    if (strstr(resp, "\"error\"")) {
        if (!s_quiet) printf("[-] " ID ": %s %s: %s\n", service, method, resp);
        return -1;
    }
    return 0;
}

static void power_status(const char *host, const char *psk, char *out, size_t sz) {
    char resp[512];
    out[0] = '\0';
    if (rpc(host, psk, "system", "getPowerStatus", "1.0", "", resp, sizeof(resp)) == 0) {
        plg_json_str(resp, "status", out, sz);
    }
}

static int do_power(const char *host, const char *psk, const char *cmd, const char *mac) {
    char st[16];
    power_status(host, psk, st, sizeof(st));
    int on = strcmp(st, "active") == 0;
    if (plg_streq(cmd, "PowerToggle")) cmd = on ? "PowerOff" : "PowerOn";
    if (plg_streq(cmd, "PowerOff")) {
        if (!on) return 0;
        return rpc(host, psk, "system", "setPowerStatus", "1.0", "{\"status\":false}", NULL, 0);
    }
    if (on) return 0;
    if (st[0]) {
        return rpc(host, psk, "system", "setPowerStatus", "1.0", "{\"status\":true}", NULL, 0);
    }
    if (wol_wake(s_data, host, mac, "", 0) != 0) {
        printf("[-] " ID ": %s is off and its MAC is not known: set the MAC Address, or turn the TV on once "
               "while the plugin runs\n", host);
        return -1;
    }
    return 0;
}

static void answered(const char *host) {
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].host, host) == 0) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
        }
    }
}

static void kick_burst(const char *device_id, const char *host, int with_still) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        if ((device_id && device_id[0] && strcmp(s_devs[i].device_id, device_id) == 0) ||
            (host && host[0] && strcmp(s_devs[i].host, host) == 0)) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
            s_burst_end[i] = now + BURST_MS;
            if (with_still) s_burst_still[i] = now + STILL_REPORT_MS;
        }
    }
}

static const char *match_bravia_input(const bravia_dev_t *d, const char *uri, const char *title) {
    char cmd_guess[32] = "", dflt[32] = "";
    if (plg_prefix(uri, "extInput:hdmi?port=")) {
        char port = uri[19];
        if (port >= '1' && port <= '9') {
            snprintf(cmd_guess, sizeof(cmd_guess), "HDMI %c", port);
            snprintf(dflt, sizeof(dflt), "HDMI %c", port);
        }
    } else if (plg_prefix(uri, "tv:")) {
        strcpy(cmd_guess, "TV");
        strcpy(dflt, "TV");
    } else if (plg_prefix(uri, "extInput:composite")) {
        strcpy(dflt, "Composite");
    } else if (plg_prefix(uri, "extInput:component")) {
        strcpy(dflt, "Component");
    }
    if (d->n_in == 0) return dflt[0] ? dflt : (title[0] ? title : NULL);
    if (cmd_guess[0]) {
        for (int i = 0; i < d->n_in; i++) {
            const char *c = d->in[i].cmd;
            int hit = plg_streq(c, cmd_guess) || plg_streq(d->in[i].name, cmd_guess);
            if (!hit && strncmp(cmd_guess, "HDMI ", 5) == 0 && plg_prefix(c, "HDMI")) {
                const char *n = c + 4;
                while (*n == ' ' || *n == '_') n++;
                hit = (n[0] == cmd_guess[5] && n[1] == '\0');
            }
            if (hit) return d->in[i].name;
        }
    }
    if (dflt[0]) {
        for (int i = 0; i < d->n_in; i++) {
            if (plg_streq(d->in[i].name, dflt)) return d->in[i].name;
        }
    }
    if (title[0] && !plg_prefix(uri, "tv:")) {
        for (int i = 0; i < d->n_in; i++) {
            if (plg_streq(d->in[i].name, title)) return d->in[i].name;
        }
    }
    return NULL;
}

static void poll_volume(const char *host, const char *psk, int *vol_out, int *muted_out) {
    char resp[1536];
    *vol_out = -1;
    *muted_out = -1;
    if (rpc(host, psk, "audio", "getVolumeInformation", "1.0", "", resp, sizeof(resp)) != 0) return;
    /* Prefer target "speaker" object; fallback to first object in result array */
    const char *obj = strstr(resp, "\"target\":\"speaker\"");
    if (!obj) obj = strstr(resp, "\"target\": \"speaker\"");
    if (!obj) obj = strstr(resp, "\"volume\":");
    if (!obj) return;
    const char *open = obj;
    while (open > resp && *open != '{') open--;
    obj = open;
    char vbuf[16] = "", mbuf[16] = "";
    plg_json_str(obj, "volume", vbuf, sizeof(vbuf));
    if (vbuf[0] && (vbuf[0] >= '0' && vbuf[0] <= '9')) {
        int v = atoi(vbuf);
        if (v >= 0 && v <= 100) *vol_out = v;
    }
    plg_json_str(obj, "mute", mbuf, sizeof(mbuf));
    if (plg_streq(mbuf, "true")) *muted_out = 1;
    else if (plg_streq(mbuf, "false")) *muted_out = 0;
}

static void poll_content(const bravia_dev_t *d, char *input_out, size_t in_sz,
                         char *title_out, size_t title_sz, long *dur_out) {
    char resp[2048];
    input_out[0] = title_out[0] = '\0';
    *dur_out = -1;
    if (rpc(d->host, d->psk, "avContent", "getPlayingContentInfo", "1.0", "", resp, sizeof(resp)) != 0) return;
    char uri[128] = "", title[128] = "", prog[128] = "";
    plg_json_str(resp, "uri", uri, sizeof(uri));
    plg_json_str(resp, "title", title, sizeof(title));
    plg_json_str(resp, "programTitle", prog, sizeof(prog));
    if (uri[0]) {
        const char *m = match_bravia_input(d, uri, title);
        if (m) snprintf(input_out, in_sz, "%.63s", m);
    }
    const char *show = prog[0] ? prog : (plg_prefix(uri, "tv:") ? title : "");
    if (show[0]) hub_media_text(show, title_out, title_sz);
    long dur = plg_json_int(resp, "durationSec", -1);
    if (dur >= 0) *dur_out = dur;
}

static void report_states(int fd) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (s_last_state_ms && now - s_last_state_ms < 1100) return;
    if (s_media < 0) s_media = hub_capability("device_state_media");
    for (int i = 0; i < s_ndevs; i++) {
        char st[16] = "", input[64] = "", title[HUB_MEDIA_TEXT + 1] = "";
        int vol = -1, muted = -1;
        long dur = -1;
        if (now >= s_skip_until[i]) {
            s_quiet = 1;
            power_status(s_devs[i].host, s_devs[i].psk, st, sizeof(st));
            if (strcmp(st, "active") == 0) {
                poll_volume(s_devs[i].host, s_devs[i].psk, &vol, &muted);
                poll_content(&s_devs[i], input, sizeof(input), title, sizeof(title), &dur);
            }
            s_quiet = 0;
            if (st[0]) {
                s_misses[i] = 0;
                s_skip_until[i] = 0;
            } else {
                uint64_t tnow = plg_mono_ms();
                if (s_burst_end[i] && tnow < s_burst_end[i]) {
                    s_skip_until[i] = tnow + 2000;
                } else {
                    uint64_t gap = (uint64_t)BRAVIA_STATE_INTERVAL_MS << (s_misses[i] < 6 ? s_misses[i] + 1 : 7);
                    if (s_misses[i] < 100) s_misses[i]++;
                    s_skip_until[i] = tnow + (gap < BRAVIA_OFFLINE_MAX_MS ? gap : BRAVIA_OFFLINE_MAX_MS);
                }
            }
        }
        const char *pwr = strcmp(st, "active") == 0 ? "on" : strcmp(st, "standby") == 0 ? "off" : "unknown";
        int avail = st[0] ? 1 : 0;
        hub_state_t hs = {
            .id = s_devs[i].device_id,
            .available = avail,
            .power = pwr,
            .volume = vol,
            .muted = muted,
            .input = input[0] ? input : NULL,
        };
        size_t reserve = (size_t)(s_ndevs - 1 - i) * 560;
        if (s_media == 1 && (title[0] || dur >= 0)) {
            hub_media_t md = {.title = title[0] ? title : NULL, .elapsed = -1, .duration = dur};
            hub_state_add_media(&hs, &md, reserve);
        } else {
            hub_state_add(&hs);
        }
        if (s_burst_still[i] && now >= s_burst_still[i]) s_burst_still[i] = 0;
    }
    hub_state_send(fd, ID);
    s_last_state_ms = plg_mono_ms();
}

static int repeats(const ircc_t *k) {
    static const char *const r[] = {"VolumeUp", "VolumeDown", "ChannelUp", "ChannelDown", "Up", "Down",
                                    "Left", "Right", "DirectionUp", "DirectionDown", "DirectionLeft",
                                    "DirectionRight", "FastForward", "Rewind", "Fwd", "Rev", NULL};
    for (int i = 0; r[i]; i++) if (plg_streq(k->name, r[i])) return 1;
    return 0;
}

static void setup_reply_checked(int fd, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (plg_setup_reply(fd, req_id, ok, reason, data_json) != 0)
        plg_setup_reply(fd, req_id, 0, "Setup reply too large", NULL);
}

/* Advance to the next balanced JSON object starting at/after *pp, respecting strings/escapes. */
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

static void handle_setup(int fd, const char *buf) {
    char req_id[64], action[64], pobj[1024];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    int has_params = plg_setup_params_copy(buf, pobj, sizeof(pobj)) == 0;
    if (plg_streq(action, "get_config")) {
        setup_reply_checked(fd, req_id, 1, NULL,
                            "{\"message\":\"Enter TV address and Pre-Shared Key, then click Test & Apply.\"}");
        return;
    }
    char host[64] = "", psk[96] = "", mac_cfg[32] = "";
    if (has_params) {
        plg_json_str(pobj, "host", host, sizeof(host));
        plg_json_str(pobj, "psk", psk, sizeof(psk));
        plg_json_str(pobj, "mac", mac_cfg, sizeof(mac_cfg));
    }
    if (!host[0]) {
        setup_reply_checked(fd, req_id, 0, "Enter a hostname or IP address first", NULL);
        return;
    }
    if (plg_streq(action, "test_connection")) {
        char resp[2048], pwr[16] = "", model[64] = "", name[64] = "", mac[32] = "";
        s_quiet = 1;
        s_last_http = 0;
        power_status(host, psk, pwr, sizeof(pwr));
        int pwr_http = s_last_http;
        s_last_http = 0;
        int sys_ok = rpc(host, psk, "system", "getSystemInformation", "1.0", "", resp, sizeof(resp)) == 0;
        int sys_http = s_last_http;
        s_quiet = 0;
        if (pwr_http == 403 || sys_http == 403) {
            setup_reply_checked(fd, req_id, 0, "Pre-Shared Key was refused (HTTP 403)", NULL);
            return;
        }
        if (!pwr[0] && !sys_ok) {
            setup_reply_checked(fd, req_id, 0, "Could not reach TV or Pre-Shared Key was refused", NULL);
            return;
        }
        if (sys_ok) {
            plg_json_str(resp, "model", model, sizeof(model));
            plg_json_str(resp, "name", name, sizeof(name));
            plg_json_str(resp, "macAddr", mac, sizeof(mac));
        }
        if (!mac[0] && mac_cfg[0]) {
            unsigned char mraw[6];
            char mfmt[18];
            if (wol_parse_mac(mac_cfg, mraw) != 0) {
                setup_reply_checked(fd, req_id, 0, "Invalid MAC address", NULL);
                return;
            }
            wol_format_mac(mraw, mfmt);
            snprintf(mac, sizeof(mac), "%s", mfmt);
        }
        char msg[448], msg_esc[900], h_esc[384], p_esc[576], m_esc[192], data[2800];
        snprintf(msg, sizeof(msg), "Connected: %s%s%s%s, power: %s%s%s",
                 name[0] ? name : (model[0] ? model : "Sony Bravia"),
                 model[0] && name[0] ? " (" : "", model[0] && name[0] ? model : "",
                 model[0] && name[0] ? ")" : "",
                 pwr[0] ? pwr : "unknown",
                 mac[0] ? ", MAC " : "", mac[0] ? mac : "");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        plg_json_escape(host, h_esc, sizeof(h_esc));
        plg_json_escape(psk, p_esc, sizeof(p_esc));
        plg_json_escape(mac, m_esc, sizeof(m_esc));
        int dn = snprintf(data, sizeof(data),
                          "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"mac\":\"%s\"},"
                          "\"device_config\":{\"host\":\"%s\",\"psk\":\"%s\"%s%s%s}}",
                          msg_esc, h_esc, m_esc, h_esc, p_esc,
                          m_esc[0] ? ",\"mac\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
        if (dn < 0 || (size_t)dn >= sizeof(data)) {
            setup_reply_checked(fd, req_id, 0, "Setup reply too large", NULL);
            return;
        }
        setup_reply_checked(fd, req_id, 1, NULL, data);
        return;
    }
    if (plg_streq(action, "list_inputs") || plg_streq(action, "list_apps")) {
        char *resp = tmp_alloc(16384);
        if (!resp) {
            setup_reply_checked(fd, req_id, 0, "Out of memory", NULL);
            return;
        }
        int is_apps = plg_streq(action, "list_apps");
        s_quiet = 1;
        int ok = is_apps
            ? rpc(host, psk, "appControl", "getApplicationList", "1.0", "", resp, 16384) == 0
            : rpc(host, psk, "avContent", "getCurrentExternalInputsStatus", "1.1", "", resp, 16384) == 0;
        s_quiet = 0;
        if (!ok) {
            tmp_free(resp, 16384);
            setup_reply_checked(fd, req_id, 0, is_apps ? "Failed to read installed apps (TV must be on)" : "Failed to read external inputs", NULL);
            return;
        }
        char list[4096];
        list[0] = '\0';
        size_t pos = 0;
        int count = 0, truncated = 0;
        const char *p = strstr(resp, "\"result\"");
        if (p) {
            const char *end = NULL;
            while ((p = next_json_obj(p, &end)) != NULL) {
                char obj[512], title[96] = "", label[96] = "", uri[160] = "", conn[16] = "";
                size_t n = (size_t)(end - p);
                if (n >= sizeof(obj)) n = sizeof(obj) - 1;
                memcpy(obj, p, n);
                obj[n] = '\0';
                plg_json_str(obj, "title", title, sizeof(title));
                plg_json_str(obj, "label", label, sizeof(label));
                plg_json_str(obj, "uri", uri, sizeof(uri));
                plg_json_str(obj, "connection", conn, sizeof(conn));
                if (uri[0]) {
                    int w;
                    if (is_apps) {
                        w = snprintf(list + pos, sizeof(list) - pos, "%s%s: app:%s",
                                     count ? "; " : "", title[0] ? title : uri, uri);
                    } else {
                        w = snprintf(list + pos, sizeof(list) - pos, "%s%s%s%s%s (%s%s)",
                                     count ? "; " : "", title[0] ? title : uri,
                                     label[0] ? " [" : "", label[0] ? label : "", label[0] ? "]" : "",
                                     uri, plg_streq(conn, "true") ? ", connected" : "");
                    }
                    if (w < 0 || (size_t)w >= sizeof(list) - pos) {
                        list[pos] = '\0';
                        truncated = 1;
                        break;
                    }
                    pos += (size_t)w;
                    count++;
                }
                p = end;
            }
        }
        tmp_free(resp, 16384);
        char summary[4400], esc[7600], data[7900];
        snprintf(summary, sizeof(summary), count ? "%s (%d%s): %s" : "%s: none returned.",
                 is_apps ? "Apps" : "Inputs", count, truncated ? ", truncated" : "", list);
        plg_json_escape(summary, esc, sizeof(esc));
        snprintf(data, sizeof(data), "{\"message\":\"%s\"}", esc);
        setup_reply_checked(fd, req_id, 1, NULL, data);
        return;
    }
    setup_reply_checked(fd, req_id, 0, "unknown setup action", NULL);
}

static void on_event(const char *name, const char *buf) {
    if (strcmp(name, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices")) {
            if (s_inv && s_inv->fd >= 0) s_inv_dirty = 1;
            s_inv_next = plg_mono_ms();
        }
        return;
    }
    if (strcmp(name, "command_sent") == 0) {
        char dev[64], pwr[16], inp[64];
        plg_json_str(buf, "device", dev, sizeof(dev));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        plg_json_str(buf, "input", inp, sizeof(inp));
        if (pwr[0] || inp[0]) kick_burst(dev, NULL, 1);
    }
}

static void handle(int fd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(fd, buf);
        return;
    }
    if (m.stale || !m.command[0] || !m.host[0]) {
        if (m.id[0] && !m.host[0]) plg_reply(fd, &m, 0, "no host configured");
        return;
    }
    char psk[96], mac[32], esc[512], params[600];
    plg_json_str(buf, "psk", psk, sizeof(psk));
    const char *cmd = m.command;

    const ircc_t *k = find_ircc(cmd);
    if (k && !plg_streq(cmd, "PowerToggle") && !plg_streq(cmd, "Power")) {
        if (m.is_release || (m.is_repeat && !repeats(k))) return;
        char code[32];
        ircc_code(k, code, sizeof(code));
        int rc = send_ircc(m.host, psk, code);
        if (rc == 0) {
            wol_learn(s_data, m.host);
            answered(m.host);
            if (plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown") || plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "Mute"))
                kick_burst(m.device_id, m.host, 0);
        }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : "TV did not accept IRCC command");
        return;
    }
    if (!plg_once(&m)) return;

    int rc = -1;
    const char *err = "TV command failed";
    if (plg_streq(cmd, "PowerOn") || plg_streq(cmd, "PowerOff") || plg_streq(cmd, "PowerToggle") ||
        plg_streq(cmd, "Power") || plg_streq(cmd, "WakeOnLan")) {
        plg_json_str(buf, "mac", mac, sizeof(mac));
        if (plg_streq(cmd, "WakeOnLan")) {
            rc = wol_wake(s_data, m.host, mac, "", 0);
            err = "Wake-on-LAN send failed";
        } else {
            rc = do_power(m.host, psk, plg_streq(cmd, "Power") ? "PowerToggle" : cmd, mac);
        }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
        if (rc == 0) {
            answered(m.host);
            kick_burst(m.device_id, m.host, 0);
        }
    } else if (plg_prefix(cmd, "ircc:")) {
        plg_json_escape(cmd + 5, esc, sizeof(esc));
        rc = send_ircc(m.host, psk, esc);
        if (rc == 0) { wol_learn(s_data, m.host); answered(m.host); }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
    } else if (plg_prefix(cmd, "HDMI")) {
        const char *n = cmd + 4;
        while (*n == ' ' || *n == '_') n++;
        snprintf(params, sizeof(params), "{\"uri\":\"extInput:hdmi?port=%c\"}", *n >= '1' && *n <= '9' ? *n : '1');
        rc = rpc(m.host, psk, "avContent", "setPlayContent", "1.0", params, NULL, 0);
        if (rc == 0) { wol_learn(s_data, m.host); answered(m.host); kick_burst(m.device_id, m.host, 0); }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
    } else if (plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:")) {
        plg_json_escape(strchr(cmd, ':') + 1, esc, sizeof(esc));
        snprintf(params, sizeof(params), "{\"uri\":\"%s\"}", esc);
        rc = rpc(m.host, psk, "appControl", "setActiveApp", "1.0", params, NULL, 0);
        if (rc == 0) { wol_learn(s_data, m.host); answered(m.host); kick_burst(m.device_id, m.host, 0); }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
    } else if (plg_prefix(cmd, "text:")) {
        plg_json_escape(cmd + 5, esc, sizeof(esc));
        snprintf(params, sizeof(params), "{\"text\":\"%s\"}", esc);
        rc = rpc(m.host, psk, "appControl", "setTextForm", "1.0", params, NULL, 0);
        if (rc == 0) { wol_learn(s_data, m.host); answered(m.host); }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
    } else if (plg_streq(cmd, "Volume")) {
        snprintf(params, sizeof(params), "{\"target\":\"speaker\",\"volume\":\"%ld\"}",
                 m.value < 0 ? 0 : m.value > 100 ? 100 : m.value);
        rc = rpc(m.host, psk, "audio", "setAudioVolume", "1.0", params, NULL, 0);
        if (rc == 0) { wol_learn(s_data, m.host); answered(m.host); kick_burst(m.device_id, m.host, 0); }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : err);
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
    int has_cfg_ev = plg_event_on("config_changed");
    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if ((!s_inv || s_inv->fd < 0) && now >= s_inv_next) {
            s_nlisted = 0;
            if (!s_listed) s_listed = tmp_alloc(BRAVIA_MAX_DEVS * sizeof(*s_listed));
            else memset(s_listed, 0, BRAVIA_MAX_DEVS * sizeof(*s_listed));
            if (!s_inv) s_inv = tmp_alloc(sizeof(*s_inv));
            if (s_listed && s_inv) {
                inv_start(s_inv);
                if (has_cfg_ev && s_inv->fd >= 0) s_inv->next = now + (uint64_t)INVENTORY_MS * 10ULL;
                s_inv_next = s_inv->next;
                if (s_inv->fd < 0) { tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL; tmp_free(s_listed, BRAVIA_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL; }
            } else {
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
                tmp_free(s_listed, BRAVIA_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                s_inv_next = now + 5000;
            }
        }
        int wait = 1000;
        if (s_ndevs > 0 && s_last_state_ms) {
            uint64_t next = s_last_state_ms + BRAVIA_STATE_INTERVAL_MS;
            if (next <= now) wait = 0;
            else if (next - now < (uint64_t)wait) wait = (int)(next - now);
        }
        for (int i = 0; i < s_ndevs; i++) {
            if (s_burst_end[i] > now && wait > BURST_STEP_MS) wait = BURST_STEP_MS;
        }
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN},
                              {.fd = s_inv ? s_inv->fd : -1, .events = s_inv && s_inv->sent ? POLLIN : POLLOUT}};
        int r = poll(p, 2, wait);
        if (r < 0 && errno != EINTR) break;
        if (r > 0 && p[0].revents) {
            int got = plg_recv(fd, buf, sizeof(buf), 0);
            if (got < 0) break;
            if (got > 0) handle(fd, buf);
        }
        if (s_inv && s_inv->fd >= 0) {
            if (inv_step(s_inv, r > 0 ? p[1].revents : 0, inv_device)) inv_done();
            if (s_inv->fd < 0) {
                s_inv_next = s_inv_dirty ? plg_mono_ms() : s_inv->next;
                s_inv_dirty = 0;
                tmp_free(s_listed, BRAVIA_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
            }
        }
        now = plg_mono_ms();
        int burst_due = 0;
        for (int i = 0; i < s_ndevs; i++) {
            if (s_burst_end[i] && now >= s_burst_end[i]) s_burst_end[i] = 0;
            if (s_burst_end[i] && now - s_last_state_ms >= 1100) burst_due = 1;
            if (s_burst_still[i] && now >= s_burst_still[i]) burst_due = 1;
        }
        if (s_ndevs > 0 && (burst_due || !s_last_state_ms || now - s_last_state_ms >= BRAVIA_STATE_INTERVAL_MS)) {
            report_states(fd);
        }
    }
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    tmp_free(s_inv, sizeof(*s_inv));
    tmp_free(s_listed, BRAVIA_MAX_DEVS * sizeof(*s_listed));
    free(s_devs);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
