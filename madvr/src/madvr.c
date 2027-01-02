/* The madvr plugin: madVR Envy over its IP control port. hng.h (its top describes everything) does the rest.
 * Sources: madVR Labs, "Envy IP Control" revision 1.1.3; uc-intg-madvr.
 * A command is answered "OK" or ERROR "..."; a Get... query with "OK" and then its data line. Notifications come any time.
 */
#define _GNU_SOURCE
#include "plugin.h"
#include "hng.h"

static const char *const fields[] = {"power", "signal", "mac"};

static const hng_cmd_t cmds[] = {
    {.name = "PowerOn", .wire = "Heartbeat"},
    {.name = "PowerOff", .wire = "Standby"},
    {.name = "PowerToggle", .wire = "Standby"},
    {.name = "Standby", .wire = "Standby"},
    {.name = "FullPowerOff", .wire = "PowerOff"},
    {.name = "Restart", .wire = "Restart"},
    {.name = "ReloadSoftware", .wire = "ReloadSoftware"},
    {.name = "DirectionUp", .wire = "KeyPress UP"},
    {.name = "DirectionDown", .wire = "KeyPress DOWN"},
    {.name = "DirectionLeft", .wire = "KeyPress LEFT"},
    {.name = "DirectionRight", .wire = "KeyPress RIGHT"},
    {.name = "Select", .wire = "KeyPress OK"},
    {.name = "Back", .wire = "KeyPress BACK"},
    {.name = "MenuInfo", .wire = "OpenMenu Info"},
    {.name = "MenuSettings", .wire = "OpenMenu Settings"},
    {.name = "MenuConfiguration", .wire = "OpenMenu Configuration"},
    {.name = "MenuProfiles", .wire = "OpenMenu Profiles"},
    {.name = "MenuTestPatterns", .wire = "OpenMenu TestPatterns"},
    {.name = "CloseMenu", .wire = "CloseMenu"},
    {.name = "Red", .wire = "KeyPress RED"},
    {.name = "Green", .wire = "KeyPress GREEN"},
    {.name = "Blue", .wire = "KeyPress BLUE"},
    {.name = "Yellow", .wire = "KeyPress YELLOW"},
    {.name = "Magenta", .wire = "KeyPress MAGENTA"},
    {.name = "Cyan", .wire = "KeyPress CYAN"},
    {.name = "AspectAuto", .wire = "SetAspectRatioMode Auto"},
    {.name = "AspectHold", .wire = "SetAspectRatioMode Hold"},
    {.name = "Aspect4x3", .wire = "SetAspectRatioMode 4:3"},
    {.name = "Aspect16x9", .wire = "SetAspectRatioMode 16:9"},
    {.name = "Aspect185", .wire = "SetAspectRatioMode 1.85:1"},
    {.name = "Aspect200", .wire = "SetAspectRatioMode 2.00:1"},
    {.name = "Aspect220", .wire = "SetAspectRatioMode 2.20:1"},
    {.name = "Aspect235", .wire = "SetAspectRatioMode 2.35:1"},
    {.name = "Aspect240", .wire = "SetAspectRatioMode 2.40:1"},
    {.name = "Aspect255", .wire = "SetAspectRatioMode 2.55:1"},
    {.name = "Aspect276", .wire = "SetAspectRatioMode 2.76:1"},
    {.name = "ToneMapToggle", .wire = "Toggle ToneMap"},
    {.name = "ToneMapOn", .wire = "ToneMapOn"},
    {.name = "ToneMapOff", .wire = "ToneMapOff"},
    {.name = "HighlightRecoveryToggle", .wire = "Toggle HighlightRecovery"},
    {.name = "ShadowRecoveryToggle", .wire = "Toggle ShadowRecovery"},
    {.name = "ContrastRecoveryToggle", .wire = "Toggle ContrastRecovery"},
    {.name = "Lut3dToggle", .wire = "Toggle 3DLUT"},
    {.name = "ScreenBoundariesToggle", .wire = "Toggle ScreenBoundaries"},
    {.name = "HistogramToggle", .wire = "Toggle Histogram"},
    {.name = "DebugOsdToggle", .wire = "Toggle DebugOSD"},
    {.name = "GetSignalInfo", .wire = "GetIncomingSignalInfo"},
    {.name = "GetAspectRatio", .wire = "GetAspectRatio"},
    {.name = "GetMaskingRatio", .wire = "GetMaskingRatio"},
    {.name = "GetTemperatures", .wire = "GetTemperatures"},
    {.name = "GetMacAddress", .wire = "GetMacAddress"},
    {.name = "Force1080p60", .wire = "Force1080p60Output"},
    {.name = "Hotplug", .wire = "Hotplug"},
    {.name = "RefreshLicense", .wire = "RefreshLicenseInfo"},
};

static const char *const poll_wires[] = {"Heartbeat", "GetIncomingSignalInfo", "GetMacAddress"};

static int word(const char *line, const char *w) {
    size_t n = strlen(w);
    return strncmp(line, w, n) == 0 && (!line[n] || line[n] == ' ');
}

/* The words 1 to 4 of IncomingSignalInfo: resolution, frame rate, 2D/3D, colour space */
static void signal_text(const char *line, char *out, size_t sz) {
    const char *p = strchr(line, ' '), *end = NULL;
    out[0] = '\0';
    if (!p) return;
    end = ++p;
    for (int i = 0; i < 4 && *end; i++) {
        end += strcspn(end, " ");
        if (i < 3 && *end) end++;
    }
    snprintf(out, sz, "%.*s", (int)(end - p), p);
}

static int on_line(hng_dev_t *d, const char *line) {
    const char *await = hng_asked(d);
    int query = strncmp(await, "Get", 3) == 0;
    int reply = query && word(line, await + 3) ? 1 : HNG_NEWS;
    if (word(line, "OK")) return query ? HNG_NEWS : 1;
    if (word(line, "ERROR")) return HNG_ERROR;
    if (word(line, "WELCOME")) {
        hng_set_text(d, "power", "on");
        return HNG_NEWS;
    }
    if (word(line, "IncomingSignalInfo") || word(line, "NoSignal")) {
        char text[64] = "No Signal";
        if (line[0] == 'I') signal_text(line, text, sizeof(text));
        hng_set_text(d, "signal", text);
        hng_set_text(d, "power", "on");
        return query && strcmp(await + 3, "IncomingSignalInfo") == 0 ? 1 : HNG_NEWS;
    }
    if (word(line, "Standby") || word(line, "PowerOff")) {
        hng_set_text(d, "power", "off");
        hng_set_text(d, "signal", "");
    } else if (strncmp(line, "MacAddress ", 11) == 0) {
        hng_set_text(d, "mac", line + 11);
    }
    return reply;
}

static int decide(hng_dev_t *d, hng_job_t *job, char *wire, size_t sz) {
    int off = strcmp(hng_text(d, "power"), "off") == 0;
    /* in standby but still connected: only a magic packet wakes it */
    if (off && (strcmp(job->cmd, "PowerOn") == 0 || strcmp(job->cmd, "PowerToggle") == 0)) {
        const char *mac = hng_cfg(d, "mac")[0] ? hng_cfg(d, "mac") : hng_text(d, "mac");
        if (hng_wake(mac, NULL, 0) != 0) {
            snprintf(wire, sz, "no MAC address known for Wake-on-LAN");
            return HNG_REFUSE;
        }
        snprintf(wire, sz, "Heartbeat");
        return HNG_SEND;
    }
    if (off && strcmp(job->cmd, "PowerOff") == 0) {
        snprintf(wire, sz, "Heartbeat");
        return HNG_SEND;
    }
    return hng_default_decide(d, job, wire, sz);
}

static const char *const cfg[] = {"mac"};

static const hng_plugin_t plugin = {
    .id = "madvr",
    .port = 44077,
    .term = "\r\n",
    .request = 1,
    HNG_TABLE(fields),
    HNG_TABLE(cmds),
    HNG_TABLE(cfg),
    .poll = poll_wires,
    .n_poll = 3,
    .poll_ms = 20000, /* the Envy closes a connection that is quiet for 60 s */
    .reply_ms = 3000,
    .gap_ms = 100,
    .power = "power",
    .title = "signal",
    .signal = "signal",
    .wake_mac = "mac",
    .learn_mac = "mac",
    .away_is_off = 1,
    .ops = {.on_line = on_line, .decide = decide},
};

HNG_MAIN(plugin)
