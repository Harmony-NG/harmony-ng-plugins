/* Written by hng-gen from spec.json (hng-spec/1, framework 1.9.4). Do not edit: change the spec, or put callbacks in hooks.h.
 * Sources of the tables below:
 *   vendor command reference https://www.hdfury.com/docs/HDfuryVRRoom.pdf
 */
#define _GNU_SOURCE
#include "plugin.h"
#include "hng.h"
#include "hooks.h"

static const char *const fields[] = {"firmware", "insel", "video_input", "audio_rx", "video_tx0", "sink_tx0", "audiomodetx0", "status_aud0", "video_tx1", "sink_tx1", "audiomodetx1", "status_aud1", "video_rx1", "opmode", "edid", "hdcp"};
static const hng_rule_t rules[] = {
    {"ver ", 0, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"insel ", 1, HNG_WORD, NULL, NULL, 0, 0, 0},
    {"RX0:", 2, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"AUDOUT:", 3, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"TX0:", 4, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"TX0SINK:", 5, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"audiomodetx0 ", 6, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"AUD0:", 7, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"TX1:", 8, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"TX1SINK:", 9, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"audiomodetx1 ", 10, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"AUD1:", 11, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"RX1:", 12, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"opmode ", 13, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"edidmode ", 14, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"hdcp ", 15, HNG_TEXT, NULL, NULL, 0, 0, 0},
};
static const hng_cmd_t cmds[] = {
    {"InputHdmi0", "set inseltx0 0", "0", 0},
    {"InputHdmi1", "set inseltx0 1", "1", 0},
    {"InputHdmi2", "set inseltx0 2", "2", 0},
    {"InputHdmi3", "set inseltx0 3", "3", 0},
    {"EDIDModeAutomix", "set edidmode automix", NULL, 0},
    {"EDIDModeCustom", "set edidmode custom", NULL, 0},
    {"EDIDModeFixed", "set edidmode fixed", NULL, 0},
    {"EDIDModeCopytx0", "set edidmode copytx0", NULL, 0},
    {"EDIDModeCopytx1", "set edidmode copytx1", NULL, 0},
    {"HDCPAuto", "set hdcp auto", NULL, 0},
    {"HDCP14", "set hdcp 1.4", NULL, 0},
    {"HdrcustomOn", "set hdrcustom on", NULL, 0},
    {"HdrcustomOff", "set hdrcustom off", NULL, 0},
    {"HdrdisableOn", "set hdrdisable on", NULL, 0},
    {"HdrdisableOff", "set hdrdisable off", NULL, 0},
    {"CecOn", "set cec on", NULL, 0},
    {"CecOff", "set cec off", NULL, 0},
    {"EARCForceAutoearc", "set earcforce autoearc", NULL, 0},
    {"EARCForceManualearc", "set earcforce manualearc", NULL, 0},
    {"EARCForceHdmi", "set earcforce hdmi", NULL, 0},
    {"EARCForceAutoarc", "set earcforce autoarc", NULL, 0},
    {"EARCForceManualarc", "set earcforce manualarc", NULL, 0},
    {"OledOn", "set oled on", NULL, 0},
    {"OledOff", "set oled off", NULL, 0},
    {"AutoswOn", "set autosw on", NULL, 0},
    {"AutoswOff", "set autosw off", NULL, 0},
    {"EDIDAudioStereo", "set edidaudio stereo", NULL, 0},
    {"EDIDAudio51", "set edidaudio 51", NULL, 0},
    {"EDIDAudioFull", "set edidaudio full", NULL, 0},
    {"EDIDAudioAudioout", "set edidaudio audioout", NULL, 0},
    {"EDIDAudioEarcout", "set edidaudio earcout", NULL, 0},
    {"Hotplug", "hotplug", NULL, 0},
    {"RebootDevice", "reboot", NULL, 0},
};
static const char *const polls[] = {"get ver", "get insel", "get status rx0", "get status audout", "get status tx0", "get status tx0sink", "get audiomodetx0", "get status aud0", "get status tx1", "get status tx1sink", "get audiomodetx1", "get status aud1", "get status rx1", "get opmode", "get edidmode", "get hdcp"};
static const char *const errors[] = {"unknown", "invalid", "error", "unsupported", "not found", "usage"};

static const hng_plugin_t plugin = {
    .id = "hdfury", .port = 2222, .term = "\r\n", .request = 1, .strip = ">",
    .errors = errors, .n_errors = 6, .poll = polls, .n_poll = 16,
    .rules = rules, .n_rules = 16, .fields = fields, .n_fields = 16,
    .cmds = cmds, .n_cmds = 33,
    .power = "=on",
    .input = "insel",
    .signal = "video_input",
    .sound_mode = "audio_rx",
    .poll_ms = 20000,
    .reply_ms = 800,
    .ops = HOOKS,
};

HNG_MAIN(plugin)
