/* Roku ECP Controller plugin: controls Roku players and Roku TVs over HTTP (port 8060).
 * Reports live device state (available, power, input, playing, app, and optional media/audio
 * fields when the Hub supports them) for devices with stateSource "plugin", and handles
 * setup RPCs for connection checks and installed app/input discovery. */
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

#define ID "roku-ecp"
#define HTTP_MS 800
#define QUERY_MS 800
#ifndef ROKU_MAX_DEVS
#define ROKU_MAX_DEVS 8
#endif
#ifndef ROKU_STATE_INTERVAL_MS
#define ROKU_STATE_INTERVAL_MS 10000
#endif
#ifndef ROKU_OFFLINE_MAX_MS
#define ROKU_OFFLINE_MAX_MS 120000
#endif
#ifndef ROKU_REPORT_GAP_MS
#define ROKU_REPORT_GAP_MS 1100
#endif
#define BURST_MS 15000
#define BURST_STEP_MS 500
#define STILL_REPORT_MS 2500

static const char *s_data;
static int s_media = -1; /* 1: Hub accepts device_state_media */
static int s_audio = -1; /* 1: Hub accepts device_state_audio */

typedef struct {
    char device_id[64];
    char host[64];
    char mac[32];
    int port;
    int n_in;
    struct { char name[64], cmd[64]; } in[16];
} roku_dev_t;

static roku_dev_t *s_devs, *s_listed;
static int s_ndevs, s_nlisted;
static int s_misses[ROKU_MAX_DEVS];
static uint64_t s_skip_until[ROKU_MAX_DEVS];
static uint64_t s_burst_end[ROKU_MAX_DEVS];
static uint64_t s_burst_still[ROKU_MAX_DEVS];
static char s_last_sig[ROKU_MAX_DEVS][512];
static inv_t *s_inv;
static uint64_t s_inv_next;
static int s_inv_dirty;
static uint64_t s_last_state_ms;

static int is_input_cmd(const char *cmd) {
    return plg_prefix(cmd, "InputHDMI") || plg_streq(cmd, "InputAV1") ||
           plg_streq(cmd, "InputTuner") || plg_prefix(cmd, "Launch:tvinput.") ||
           plg_prefix(cmd, "App:tvinput.");
}

static const char *map_roku_key(const char *cmd) {
    if (!cmd || !cmd[0]) return "Select";
    if (plg_streq(cmd, "Home")) return "Home";
    if (plg_streq(cmd, "Back") || plg_streq(cmd, "Return")) return "Back";
    if (plg_streq(cmd, "Select") || plg_streq(cmd, "OK") || plg_streq(cmd, "Enter")) return "Select";
    if (plg_streq(cmd, "Up") || plg_streq(cmd, "DirectionUp")) return "Up";
    if (plg_streq(cmd, "Down") || plg_streq(cmd, "DirectionDown")) return "Down";
    if (plg_streq(cmd, "Left") || plg_streq(cmd, "DirectionLeft")) return "Left";
    if (plg_streq(cmd, "Right") || plg_streq(cmd, "DirectionRight")) return "Right";
    if (plg_streq(cmd, "Play") || plg_streq(cmd, "Pause") || plg_streq(cmd, "PlayPause")) return "Play";
    if (plg_streq(cmd, "Rev") || plg_streq(cmd, "Rewind")) return "Rev";
    if (plg_streq(cmd, "Fwd") || plg_streq(cmd, "FastForward")) return "Fwd";
    if (plg_streq(cmd, "VolumeUp")) return "VolumeUp";
    if (plg_streq(cmd, "VolumeDown")) return "VolumeDown";
    if (plg_streq(cmd, "VolumeMute") || plg_streq(cmd, "Mute")) return "VolumeMute";
    if (plg_streq(cmd, "PowerOff")) return "PowerOff";
    if (plg_streq(cmd, "PowerOn")) return "PowerOn";
    if (plg_streq(cmd, "Power") || plg_streq(cmd, "PowerToggle")) return "Power";
    if (plg_streq(cmd, "InstantReplay") || plg_streq(cmd, "Replay")) return "InstantReplay";
    if (plg_streq(cmd, "Info") || plg_streq(cmd, "Guide")) return "Info";
    if (plg_streq(cmd, "Search")) return "Search";
    if (plg_streq(cmd, "Backspace")) return "Backspace";
    if (plg_streq(cmd, "ChannelUp")) return "ChannelUp";
    if (plg_streq(cmd, "ChannelDown")) return "ChannelDown";
    if (plg_streq(cmd, "InputHDMI1") || plg_streq(cmd, "HDMI 1") || plg_streq(cmd, "HDMI1")) return "InputHDMI1";
    if (plg_streq(cmd, "InputHDMI2") || plg_streq(cmd, "HDMI 2") || plg_streq(cmd, "HDMI2")) return "InputHDMI2";
    if (plg_streq(cmd, "InputHDMI3") || plg_streq(cmd, "HDMI 3") || plg_streq(cmd, "HDMI3")) return "InputHDMI3";
    if (plg_streq(cmd, "InputHDMI4") || plg_streq(cmd, "HDMI 4") || plg_streq(cmd, "HDMI4")) return "InputHDMI4";
    if (plg_streq(cmd, "InputAV1") || plg_streq(cmd, "AV 1") || plg_streq(cmd, "AV1")) return "InputAV1";
    if (plg_streq(cmd, "InputTuner") || plg_streq(cmd, "TV") || plg_streq(cmd, "Tuner")) return "InputTuner";
    return cmd;
}

static void url_append(char *out, size_t out_sz, const char *s, const char *keep) {
    static const char hex[] = "0123456789ABCDEF";
    size_t i = strlen(out);
    for (; *s && i + 4 < out_sz; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || strchr("-._~", c) ||
            (keep && strchr(keep, c))) {
            out[i++] = (char)c;
        } else {
            out[i++] = '%';
            out[i++] = hex[c >> 4];
            out[i++] = hex[c & 15];
        }
    }
    out[i] = '\0';
}

/* Decode minimal XML entities in place */
static void xml_unescape(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '&') {
            if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 5; continue; }
            if (strncmp(r, "&lt;", 4) == 0) { *w++ = '<'; r += 4; continue; }
            if (strncmp(r, "&gt;", 4) == 0) { *w++ = '>'; r += 4; continue; }
            if (strncmp(r, "&quot;", 6) == 0) { *w++ = '"'; r += 6; continue; }
            if (strncmp(r, "&apos;", 6) == 0) { *w++ = '\''; r += 6; continue; }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/* Extract inner text of <tag ...>text</tag> from XML. 1 when found. */
static int xml_tag(const char *xml, const char *tag, char *out, size_t out_sz) {
    out[0] = '\0';
    char open[64], close[64];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    const char *p = xml;
    size_t tlen = strlen(tag);
    while ((p = strstr(p, open)) != NULL) {
        char after = p[1 + tlen];
        if (after == '>' || after == ' ' || after == '\t' || after == '\r' || after == '\n' || after == '/') {
            const char *gt = strchr(p, '>');
            if (!gt) return 0;
            if (gt[-1] == '/') { p = gt + 1; continue; }
            const char *end = strstr(gt + 1, close);
            if (!end) return 0;
            size_t n = (size_t)(end - (gt + 1));
            if (n >= out_sz) n = out_sz - 1;
            memcpy(out, gt + 1, n);
            out[n] = '\0';
            xml_unescape(out);
            n = strlen(out);
            while (n && (out[n - 1] == ' ' || out[n - 1] == '\t' || out[n - 1] == '\r' || out[n - 1] == '\n')) out[--n] = '\0';
            char *s = out;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            if (s != out) memmove(out, s, strlen(s) + 1);
            return 1;
        }
        p += 1 + tlen;
    }
    return 0;
}

/* Extract attribute value attr="val" from a single opening tag span [tag_start, tag_end). */
static int xml_attr(const char *tag_start, const char *tag_end, const char *attr, char *out, size_t out_sz) {
    out[0] = '\0';
    char key[48];
    snprintf(key, sizeof(key), "%s=\"", attr);
    size_t klen = strlen(key);
    const char *p = tag_start;
    while (p < tag_end && (p = strstr(p, key)) != NULL && p < tag_end) {
        if (p > tag_start && (p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r' || p[-1] == '\n')) break;
        p += klen;
    }
    if (!p || p >= tag_end) return 0;
    p += klen;
    const char *q = memchr(p, '"', (size_t)(tag_end - p));
    if (!q) return 0;
    size_t n = (size_t)(q - p);
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    xml_unescape(out);
    return 1;
}

static int send_roku_http_post(const char *ip, int port, const char *path) {
    if (!ip || !ip[0] || !path || !path[0]) return -1;
    int s = plg_tcp_connect(ip, port, HTTP_MS);
    if (s < 0) {
        printf("[-] " ID ": connect to %s:%d failed\n", ip, port);
        return -1;
    }
    char req[1280];
    int len = snprintf(req, sizeof(req),
                       "POST /%s HTTP/1.1\r\n"
                       "Host: %s:%d\r\n"
                       "User-Agent: Harmony-Hub-Plugin\r\n"
                       "Content-Length: 0\r\n"
                       "Connection: close\r\n\r\n",
                       path, ip, port);
    if (len <= 0 || (size_t)len >= sizeof(req) || plg_send_all(s, req, (size_t)len) != 0) {
        printf("[-] " ID ": POST /%s to %s:%d not sent\n", path, ip, port);
        close(s);
        return -1;
    }
    char resp[64];
    ssize_t n = recv(s, resp, sizeof(resp) - 1, 0);
    close(s);
    if (n <= 0) {
        printf("[-] " ID ": no answer to POST /%s from %s:%d\n", path, ip, port);
        return -1;
    }
    resp[n] = '\0';
    const char *code = strchr(resp, ' ');
    if (!code || code[1] != '2') {
        char *eol = strpbrk(resp, "\r\n");
        if (eol) *eol = '\0';
        printf("[-] " ID ": POST /%s answered '%s'\n", path, resp);
        return -1;
    }
    return 0;
}

static int send_roku_key(const char *ip, int port, const char *endpoint, const char *key) {
    char path[512];
    snprintf(path, sizeof(path), "%s/", endpoint);
    url_append(path, sizeof(path), key, NULL);
    return send_roku_http_post(ip, port, path);
}

static int send_roku_text(const char *ip, int port, const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        size_t len = 1;
        if (*p >= 0xF0) len = 4;
        else if (*p >= 0xE0) len = 3;
        else if (*p >= 0xC0) len = 2;
        char ch[5] = {0};
        size_t k = 0;
        for (; k < len && p[k]; k++) ch[k] = (char)p[k];
        p += k;
        char path[64] = "keypress/Lit_";
        url_append(path, sizeof(path), ch, NULL);
        if (send_roku_http_post(ip, port, path) != 0) return -1;
        usleep(30000);
    }
    return 0;
}

/* Format a Roku MAC strictly via wol_parse_mac() (rejects empty, all-zero, broadcast, trailing junk). */
static void fmt_mac(const char *in, char *out, size_t out_sz) {
    out[0] = '\0';
    unsigned char raw[6];
    char norm[18];
    if (wol_parse_mac(in, raw) != 0) return;
    wol_format_mac(raw, norm);
    snprintf(out, out_sz, "%s", norm);
}

/* Try <ethernet-mac> then <wifi-mac>, returning the first valid non-zero/non-broadcast MAC. */
static void xml_roku_mac(const char *xml, char *out, size_t out_sz) {
    char raw[32];
    out[0] = '\0';
    if (xml_tag(xml, "ethernet-mac", raw, sizeof(raw))) fmt_mac(raw, out, out_sz);
    if (!out[0] && xml_tag(xml, "wifi-mac", raw, sizeof(raw))) fmt_mac(raw, out, out_sz);
}

/* Map Roku tvinput.* ID to canonical ECP key name and fallback display name */
static void tvinput_map(const char *id, const char **ecp_cmd, const char **dflt_name) {
    *ecp_cmd = NULL;
    *dflt_name = NULL;
    if (plg_streq(id, "tvinput.hdmi1")) { *ecp_cmd = "InputHDMI1"; *dflt_name = "HDMI 1"; }
    else if (plg_streq(id, "tvinput.hdmi2")) { *ecp_cmd = "InputHDMI2"; *dflt_name = "HDMI 2"; }
    else if (plg_streq(id, "tvinput.hdmi3")) { *ecp_cmd = "InputHDMI3"; *dflt_name = "HDMI 3"; }
    else if (plg_streq(id, "tvinput.hdmi4")) { *ecp_cmd = "InputHDMI4"; *dflt_name = "HDMI 4"; }
    else if (plg_streq(id, "tvinput.cvbs")) { *ecp_cmd = "InputAV1"; *dflt_name = "AV 1"; }
    else if (plg_streq(id, "tvinput.dtv")) { *ecp_cmd = "InputTuner"; *dflt_name = "Live TV"; }
}

static const char *match_input(const roku_dev_t *d, const char *app_id, const char *app_name) {
    const char *ecp_cmd = NULL, *dflt_name = NULL;
    tvinput_map(app_id, &ecp_cmd, &dflt_name);
    if (d->n_in == 0) return dflt_name ? dflt_name : (app_name[0] ? app_name : NULL);
    for (int i = 0; i < d->n_in; i++) {
        const char *c = d->in[i].cmd;
        if (ecp_cmd && (plg_streq(c, ecp_cmd) || plg_streq(d->in[i].name, dflt_name))) return d->in[i].name;
        if (app_id[0] && ((plg_prefix(c, "Launch:") && plg_streq(c + 7, app_id)) ||
                          (plg_prefix(c, "App:") && plg_streq(c + 4, app_id)))) return d->in[i].name;
        if (app_name[0] && plg_streq(d->in[i].name, app_name)) return d->in[i].name;
    }
    return NULL;
}

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, ID) != 0 || strcmp(source, "plugin") != 0 || s_nlisted >= ROKU_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    roku_dev_t *d = &s_listed[s_nlisted];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(from, "ip_address", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(from, "host", d->host, sizeof(d->host));
    plg_json_str(from, "mac", d->mac, sizeof(d->mac));
    d->port = (int)plg_json_num(from, "port", 8060, 1, 65535);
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
        memset(s_last_sig, 0, sizeof(s_last_sig));
    }
    roku_dev_t *next = s_nlisted ? malloc((size_t)s_nlisted * sizeof(*s_devs)) : NULL;
    if (!s_nlisted || next) {
        if (next) memcpy(next, s_listed, (size_t)s_nlisted * sizeof(*s_devs));
        free(s_devs);
        s_devs = next;
        s_ndevs = s_nlisted;
    }
    tmp_free(s_listed, ROKU_MAX_DEVS * sizeof(*s_listed));
    s_listed = NULL;
}

static void answered(const char *host, int port) {
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].host, host) == 0 && s_devs[i].port == port) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
        }
    }
}

static void kick_burst(const char *device_id, const char *host, int port, int with_still) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        if ((device_id && device_id[0] && strcmp(s_devs[i].device_id, device_id) == 0) ||
            (host && host[0] && strcmp(s_devs[i].host, host) == 0 && s_devs[i].port == port)) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
            s_burst_end[i] = now + BURST_MS;
            if (with_still) s_burst_still[i] = now + STILL_REPORT_MS;
        }
    }
}

/* Query Roku device state into fields; returns 1 if reachable, 0 if offline. */
static int poll_roku(const roku_dev_t *d, const char **power_out, char *input_out, size_t in_sz,
                     char *app_out, size_t app_sz, const char **playing_out,
                     char *title_out, size_t title_sz, long *elapsed_out, long *dur_out,
                     char *signal_out, size_t sig_sz) {
    char xml[4096];
    *power_out = "unknown";
    input_out[0] = app_out[0] = title_out[0] = signal_out[0] = '\0';
    *playing_out = NULL;
    *elapsed_out = *dur_out = -1;

    int code = plg_http_buf(d->host, d->port, "GET", "/query/device-info", "", NULL, xml, sizeof(xml), QUERY_MS);
    if (code != 200) return 0;
    wol_learn(s_data, d->host);

    char pmode[32], fmt_m[32];
    if (xml_tag(xml, "power-mode", pmode, sizeof(pmode))) {
        if (plg_streq(pmode, "PowerOn")) *power_out = "on";
        else if (plg_streq(pmode, "DisplayOff") || plg_streq(pmode, "Ready") || plg_streq(pmode, "Headless")) *power_out = "off";
        else *power_out = "on";
    } else {
        *power_out = "on"; /* older Roku players respond 200 without power-mode */
    }
    xml_roku_mac(xml, fmt_m, sizeof(fmt_m));
    if (fmt_m[0]) {
        /* Only fall back to XML MAC when ARP/saved MAC is absent to avoid flash ping-ponging. */
        char arp_m[18] = "", mpath[220], saved_m[32] = "";
        snprintf(mpath, sizeof(mpath), "%s/mac-%s", s_data, d->host);
        if (wol_arp_lookup(d->host, arp_m) != 0 &&
            (plg_read_file(mpath, saved_m, sizeof(saved_m)) <= 0 || strcmp(saved_m, fmt_m) != 0)) {
            plg_write_file(mpath, fmt_m, 0644);
        }
    }
    if (strcmp(*power_out, "on") != 0) return 1;

    if (plg_http_buf(d->host, d->port, "GET", "/query/active-app", "", NULL, xml, sizeof(xml), QUERY_MS) == 200) {
        char app_id[64] = "", app_type[24] = "", app_name[64] = "";
        const char *tag = strstr(xml, "<app");
        const char *gt = tag ? strchr(tag, '>') : NULL;
        if (tag && gt) {
            xml_attr(tag, gt, "id", app_id, sizeof(app_id));
            xml_attr(tag, gt, "type", app_type, sizeof(app_type));
            xml_tag(xml, "app", app_name, sizeof(app_name));
        }
        int is_tvinput = plg_streq(app_type, "tvin") || plg_prefix(app_id, "tvinput.");
        if (is_tvinput || d->n_in > 0) {
            const char *mapped = match_input(d, app_id, app_name);
            if (mapped) snprintf(input_out, in_sz, "%s", mapped);
        }
        if (!is_tvinput && app_name[0]) {
            /* Roku Home reports "Roku" with no id */
            snprintf(app_out, app_sz, "%.32s", app_name);
        }
        if (plg_streq(app_id, "tvinput.dtv")) {
            char chxml[4096];
            if (plg_http_buf(d->host, d->port, "GET", "/query/tv-active-channel", "", NULL,
                             chxml, sizeof(chxml), QUERY_MS) == 200) {
                char ptitle[128] = "";
                if (!xml_tag(chxml, "program-title", ptitle, sizeof(ptitle)))
                    xml_tag(chxml, "name", ptitle, sizeof(ptitle));
                if (ptitle[0]) hub_media_text(ptitle, title_out, title_sz);
            }
        }
    }

    if (plg_http_buf(d->host, d->port, "GET", "/query/media-player", "", NULL, xml, sizeof(xml), QUERY_MS) == 200) {
        const char *pl = strstr(xml, "<player");
        const char *gt = pl ? strchr(pl, '>') : NULL;
        if (pl && gt) {
            char pst[24] = "";
            if (xml_attr(pl, gt, "state", pst, sizeof(pst))) {
                if (plg_streq(pst, "play") || plg_streq(pst, "buffer") || plg_streq(pst, "open")) *playing_out = "playing";
                else if (plg_streq(pst, "pause")) *playing_out = "paused";
                else if (plg_streq(pst, "stop") || plg_streq(pst, "none") || plg_streq(pst, "close") || plg_streq(pst, "startup")) *playing_out = "idle";
            }
        }
        char pos_s[32] = "", dur_s[32] = "";
        if (xml_tag(xml, "position", pos_s, sizeof(pos_s))) {
            char *end = NULL;
            errno = 0;
            long ms = strtol(pos_s, &end, 10);
            if (end && end != pos_s && errno != ERANGE && ms >= 0) *elapsed_out = ms / 1000;
        }
        if (xml_tag(xml, "duration", dur_s, sizeof(dur_s))) {
            char *end = NULL;
            errno = 0;
            long ms = strtol(dur_s, &end, 10);
            if (end && end != dur_s && errno != ERANGE && ms >= 0) *dur_out = ms / 1000;
        }
        const char *fm = strstr(xml, "<format");
        const char *fgt = fm ? strchr(fm, '>') : NULL;
        if (fm && fgt) {
            char af[32] = "";
            if (xml_attr(fm, fgt, "audio", af, sizeof(af)) && af[0] && !plg_streq(af, "none"))
                hub_audio_text(af, HUB_AUDIO_TEXT_MAX, signal_out, sig_sz);
        }
    }
    return 1;
}

static void report_states(int fd, int force) {
    if (s_ndevs <= 0) return;
    uint64_t now = plg_mono_ms();
    if (s_last_state_ms && now - s_last_state_ms < ROKU_REPORT_GAP_MS) return;
    if (s_media < 0) s_media = hub_capability("device_state_media");
    if (s_audio < 0) s_audio = hub_capability("device_state_audio");

    int changed = force;
    for (int i = 0; i < s_ndevs; i++) {
        const char *power = "unknown", *playing = NULL;
        char input[64] = "", app[40] = "", title[HUB_MEDIA_TEXT + 1] = "", signal[HUB_AUDIO_TEXT_MAX + 1] = "";
        long elapsed = -1, duration = -1;
        int avail = 0;
        if (now >= s_skip_until[i]) {
            avail = poll_roku(&s_devs[i], &power, input, sizeof(input), app, sizeof(app),
                              &playing, title, sizeof(title), &elapsed, &duration, signal, sizeof(signal));
            if (avail) {
                s_misses[i] = 0;
                s_skip_until[i] = 0;
            } else {
                uint64_t gap = (uint64_t)ROKU_STATE_INTERVAL_MS << (s_misses[i] < 6 ? s_misses[i] + 1 : 7);
                if (s_misses[i] < 100) s_misses[i]++;
                s_skip_until[i] = plg_mono_ms() + (gap < ROKU_OFFLINE_MAX_MS ? gap : ROKU_OFFLINE_MAX_MS);
            }
        }
        char sig[512];
        snprintf(sig, sizeof(sig), "%d|%s|%s|%s|%s|%s|%ld|%s",
                 avail, power, input, playing ? playing : "", app, title, duration, signal);
        if (strcmp(sig, s_last_sig[i]) != 0) {
            changed = 1;
            snprintf(s_last_sig[i], sizeof(s_last_sig[i]), "%s", sig);
        }
        if (s_burst_still[i] && now >= s_burst_still[i]) {
            changed = 1;
            s_burst_still[i] = 0;
        }
        size_t reserve = (size_t)(s_ndevs - 1 - i) * 320;
        size_t at = s_states_len;
        hub_state_t st = {
            .id = s_devs[i].device_id,
            .available = avail,
            .power = power,
            .volume = -1,
            .muted = -1,
            .playing = playing,
            .app = app[0] ? app : NULL,
            .input = input[0] ? input : NULL,
        };
        if (s_media == 1) {
            hub_media_t md = {.title = title[0] ? title : NULL, .elapsed = elapsed, .duration = duration};
            hub_state_add_media(&st, &md, reserve);
        } else {
            hub_state_add(&st);
        }
        if (s_audio == 1) {
            hub_audio_t ad = {.signal = signal[0] ? signal : NULL};
            hub_state_append_audio_after(at, avail, &ad, reserve);
        }
    }
    if (changed || !s_last_state_ms || now - s_last_state_ms >= ROKU_STATE_INTERVAL_MS) {
        hub_state_send(fd, ID);
        s_last_state_ms = plg_mono_ms();
    } else {
        s_states_len = 0;
    }
}

static struct { char key[256]; char ip[64]; int port; uint64_t last_ms; } s_held;

static void release_held(void) {
    if (!s_held.key[0]) return;
    send_roku_key(s_held.ip, s_held.port, "keyup", s_held.key);
    s_held.key[0] = '\0';
}

static void setup_reply_checked(int fd, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (plg_setup_reply(fd, req_id, ok, reason, data_json) != 0)
        plg_setup_reply(fd, req_id, 0, "Setup reply too large", NULL);
}

static void handle_setup(int fd, const char *buf) {
    char req_id[64], action[64], pobj[1024];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    int has_params = plg_setup_params_copy(buf, pobj, sizeof(pobj)) == 0;
    if (plg_streq(action, "get_config")) {
        setup_reply_checked(fd, req_id, 1, NULL,
                            "{\"message\":\"Enter your Roku IP address or hostname and select Test & Apply or Discover Apps & Inputs.\"}");
        return;
    }
    char host[64] = "", mac_cfg[32] = "";
    int port = 8060;
    if (has_params) {
        plg_json_str(pobj, "ip_address", host, sizeof(host));
        if (!host[0]) plg_json_str(pobj, "host", host, sizeof(host));
        plg_json_str(pobj, "mac", mac_cfg, sizeof(mac_cfg));
        port = (int)plg_json_num(pobj, "port", 8060, 1, 65535);
    }
    if (!host[0]) {
        setup_reply_checked(fd, req_id, 0, "Enter an IP address or hostname first", NULL);
        return;
    }
    if (plg_streq(action, "test_connection")) {
        char xml[4096];
        int code = plg_http_buf(host, port, "GET", "/query/device-info", "", NULL, xml, sizeof(xml), 2500);
        if (code != 200) {
            setup_reply_checked(fd, req_id, 0, code < 0 ? "Could not reach Roku device" : "Roku returned HTTP error", NULL);
            return;
        }
        if (!strstr(xml, "<device-info")) {
            setup_reply_checked(fd, req_id, 0, "Response is not a Roku device-info document", NULL);
            return;
        }
        char name[96] = "", model[96] = "", pmode[32] = "", is_tv[16] = "", mac[32] = "", ver[32] = "";
        xml_tag(xml, "user-device-name", name, sizeof(name));
        xml_tag(xml, "model-name", model, sizeof(model));
        xml_tag(xml, "power-mode", pmode, sizeof(pmode));
        xml_tag(xml, "is-tv", is_tv, sizeof(is_tv));
        xml_tag(xml, "software-version", ver, sizeof(ver));
        xml_roku_mac(xml, mac, sizeof(mac));
        if (!mac[0] && mac_cfg[0]) {
            fmt_mac(mac_cfg, mac, sizeof(mac));
            if (!mac[0]) {
                setup_reply_checked(fd, req_id, 0, "Invalid MAC address", NULL);
                return;
            }
        }
        char msg[512], msg_esc[1024], h_esc[128], m_esc[64], data[1600];
        snprintf(msg, sizeof(msg), "Connected: %s (%s%s), power: %s%s%s%s%s",
                 name[0] ? name : "Roku",
                 model[0] ? model : "Roku",
                 plg_streq(is_tv, "true") ? ", TV" : "",
                 pmode[0] ? pmode : "unknown",
                 ver[0] ? ", OS " : "", ver[0] ? ver : "",
                 mac[0] ? ", MAC " : "", mac[0] ? mac : "");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        plg_json_escape(host, h_esc, sizeof(h_esc));
        plg_json_escape(mac, m_esc, sizeof(m_esc));
        snprintf(data, sizeof(data),
                 "{\"message\":\"%s\",\"values\":{\"ip_address\":\"%s\",\"port\":%d,\"mac\":\"%s\"},"
                 "\"device_config\":{\"ip_address\":\"%s\",\"port\":%d%s%s%s}}",
                 msg_esc, h_esc, port, m_esc, h_esc, port,
                 m_esc[0] ? ",\"mac\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
        setup_reply_checked(fd, req_id, 1, NULL, data);
        return;
    }
    if (plg_streq(action, "discover_apps")) {
        char *xml = tmp_alloc(16384);
        if (!xml) {
            setup_reply_checked(fd, req_id, 0, "Out of memory", NULL);
            return;
        }
        int code = plg_http_buf(host, port, "GET", "/query/apps", "", NULL, xml, 16384, 3000);
        if (code != 200) {
            tmp_free(xml, 16384);
            setup_reply_checked(fd, req_id, 0, "Could not read /query/apps from Roku", NULL);
            return;
        }
        char list[4096];
        list[0] = '\0';
        size_t pos = 0;
        int count = 0, truncated = 0;
        const char *p = xml;
        while ((p = strstr(p, "<app ")) != NULL) {
            const char *gt = strchr(p, '>');
            if (!gt) break;
            if (gt[-1] == '/') { p = gt + 1; continue; }
            const char *end = strstr(gt + 1, "</app>");
            if (!end) break;
            char aid[64] = "", atype[24] = "", aname[96] = "";
            xml_attr(p, gt, "id", aid, sizeof(aid));
            xml_attr(p, gt, "type", atype, sizeof(atype));
            size_t n = (size_t)(end - (gt + 1));
            if (n >= sizeof(aname)) n = sizeof(aname) - 1;
            memcpy(aname, gt + 1, n);
            aname[n] = '\0';
            xml_unescape(aname);
            if (aid[0]) {
                int w = snprintf(list + pos, sizeof(list) - pos,
                                 "%s%s: Launch:%s%s",
                                 count ? "; " : "", aname[0] ? aname : aid, aid,
                                 plg_streq(atype, "tvin") ? " [input]" : "");
                if (w < 0 || (size_t)w >= sizeof(list) - pos) {
                    list[pos] = '\0';
                    truncated = 1;
                    break;
                }
                pos += (size_t)w;
                count++;
            }
            p = end + 6;
        }
        tmp_free(xml, 16384);
        char summary[4400], esc[7600], data[7900];
        snprintf(summary, sizeof(summary),
                 count ? "Found %d apps/inputs%s — %s" : "No apps returned.",
                 count, truncated ? " (truncated)" : "", list);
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
        if (pwr[0] || inp[0]) kick_burst(dev, NULL, 0, 1);
    }
}

static void handle_message(int fd, const char *buf) {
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
    int port = (int)plg_json_num(buf, "port", 8060, 1, 65535);
    if (!m.command[0] || !m.host[0]) {
        if (m.id[0] && !m.host[0]) plg_reply(fd, &m, 0, "no host configured");
        return;
    }
    if (m.stale) return;
    if (!m.is_repeat) printf("[*] " ID ": Executing command '%s' (action: %s) on %s:%d\n", m.command, m.action, m.host, port);

    if (plg_streq(m.command, "WakeOnLan")) {
        if (!plg_once(&m)) return;
        char mac[32];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        int rc = wol_wake(s_data, m.host, mac, "", 0);
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : "Wake-on-LAN send failed");
        if (rc == 0) kick_burst(m.device_id, m.host, port, 0);
        return;
    }

    int is_launch = plg_prefix(m.command, "Launch:") || plg_prefix(m.command, "App:");
    int is_text = plg_prefix(m.command, "Text:");
    if (is_launch || is_text) {
        if (!plg_once(&m)) return;
        release_held();
        int rc;
        if (is_launch) {
            char path[512] = "launch/";
            url_append(path, sizeof(path), strchr(m.command, ':') + 1, "?&=%+");
            rc = send_roku_http_post(m.host, port, path);
        } else {
            rc = send_roku_text(m.host, port, m.command + 5);
        }
        if (rc == 0) {
            wol_learn(s_data, m.host);
            answered(m.host, port);
            if (is_launch) kick_burst(m.device_id, m.host, port, 0);
        }
        plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : "Roku ECP request failed");
        return;
    }

    const char *key = map_roku_key(m.command);
    int same = s_held.key[0] && strcmp(s_held.key, key) == 0 && strcmp(s_held.ip, m.host) == 0 &&
               s_held.port == port;

    if (m.is_release) {
        if (same) release_held();
        plg_reply(fd, &m, 1, NULL);
        return;
    }
    if (m.is_repeat && same) {
        s_held.last_ms = plg_mono_ms();
        return;
    }
    release_held();
    int rc;
    if (m.is_press || m.is_repeat) {
        rc = send_roku_key(m.host, port, "keydown", key);
        if (rc == 0) {
            snprintf(s_held.key, sizeof(s_held.key), "%.255s", key);
            snprintf(s_held.ip, sizeof(s_held.ip), "%s", m.host);
            s_held.port = port;
            s_held.last_ms = plg_mono_ms();
        }
    } else {
        rc = send_roku_key(m.host, port, "keypress", key);
        if (rc != 0 && plg_streq(key, "PowerOn")) {
            char mac[32];
            plg_json_str(buf, "mac", mac, sizeof(mac));
            rc = wol_wake(s_data, m.host, mac, "", 0);
        }
    }
    if (rc == 0) {
        wol_learn(s_data, m.host);
        answered(m.host, port);
        if (plg_streq(key, "PowerOn") || plg_streq(key, "PowerOff") || plg_streq(key, "Power") || is_input_cmd(key))
            kick_burst(m.device_id, m.host, port, 0);
    }
    plg_reply(fd, &m, rc == 0, rc == 0 ? NULL : "Roku ECP request failed");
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
            if (!s_listed) s_listed = tmp_alloc(ROKU_MAX_DEVS * sizeof(*s_listed));
            else memset(s_listed, 0, ROKU_MAX_DEVS * sizeof(*s_listed));
            if (!s_inv) s_inv = tmp_alloc(sizeof(*s_inv));
            if (s_listed && s_inv) {
                inv_start(s_inv);
                if (has_cfg_ev && s_inv->fd >= 0) s_inv->next = now + (uint64_t)INVENTORY_MS * 10ULL;
                s_inv_next = s_inv->next;
                if (s_inv->fd < 0) { tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL; tmp_free(s_listed, ROKU_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL; }
            } else {
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
                tmp_free(s_listed, ROKU_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                s_inv_next = now + 5000;
            }
        }
        int wait = 1000;
        if (s_held.key[0]) wait = 100;
        else {
            for (int i = 0; i < s_ndevs; i++) {
                if (s_burst_end[i] > now && wait > BURST_STEP_MS) wait = BURST_STEP_MS;
            }
        }
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN},
                              {.fd = s_inv ? s_inv->fd : -1, .events = s_inv && s_inv->sent ? POLLIN : POLLOUT}};
        int r = poll(p, 2, wait);
        if (r < 0 && errno != EINTR) break;

        if (s_held.key[0] && plg_mono_ms() - s_held.last_ms > PLG_HOLD_DEADLINE_MS) {
            printf("[-] " ID ": key %s had no repeat or release for %d ms, releasing it\n",
                   s_held.key, PLG_HOLD_DEADLINE_MS);
            release_held();
        }
        if (r > 0 && p[0].revents) {
            int got = plg_recv(fd, buf, sizeof(buf), 0);
            if (got < 0) break;
            if (got > 0) handle_message(fd, buf);
        }
        if (s_inv && s_inv->fd >= 0) {
            if (inv_step(s_inv, r > 0 ? p[1].revents : 0, inv_device)) inv_done();
            if (s_inv->fd < 0) {
                s_inv_next = s_inv_dirty ? plg_mono_ms() : s_inv->next;
                s_inv_dirty = 0;
                tmp_free(s_listed, ROKU_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
            }
        }

        now = plg_mono_ms();
        int burst_due = 0;
        for (int i = 0; i < s_ndevs; i++) {
            if (s_burst_end[i] && now >= s_burst_end[i]) s_burst_end[i] = 0;
            if (s_burst_end[i] && now - s_last_state_ms >= ROKU_REPORT_GAP_MS) burst_due = 1;
            if (s_burst_still[i] && now >= s_burst_still[i]) burst_due = 1;
        }
        if (s_ndevs > 0 && (burst_due || !s_last_state_ms || now - s_last_state_ms >= ROKU_STATE_INTERVAL_MS)) {
            report_states(fd, 0);
        }
    }
    release_held();
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    tmp_free(s_inv, sizeof(*s_inv));
    tmp_free(s_listed, ROKU_MAX_DEVS * sizeof(*s_listed));
    free(s_devs);
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
