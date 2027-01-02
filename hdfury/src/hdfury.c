/* Written by hng-gen (https://github.com/mase1981/hng-framework) from spec.json (hng-spec/1, framework 1.13.1).
 * Change the spec and generate again, or put callbacks in hooks.h.
 * Sources of the tables below:
 *   HDFury's VRRooM RS232 and IP command list (vrroom-rs232-ip-251021.txt, in the firmware 0.63 package) https://hdfury.com/tools/VRRoom_FW_63.zip
 *   command names and what is reported: my Unfolded Circle integration https://github.com/mase1981/uc-intg-hdfury
 */
#define _GNU_SOURCE
#include "plugin.h"
#include "hng.h"
#include "hooks.h"

static const char *const fields[] = {"insel", "video_input", "audio_rx"};
static const hng_rule_t rules[] = {
    {"insel ", 0, HNG_WORD, NULL, NULL, 0, 0, 0},
    {"RX0:", 1, HNG_TEXT, NULL, NULL, 0, 0, 0},
    {"AUDOUT:", 2, HNG_TEXT, NULL, NULL, 0, 0, 0},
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
    {"HDCP14", "set hdcp 14", NULL, 0},
    {"HdrcustomOn", "set hdrcustom on", NULL, 0},
    {"HdrcustomOff", "set hdrcustom off", NULL, 0},
    {"HdrdisableOn", "set hdrdisable on", NULL, 0},
    {"HdrdisableOff", "set hdrdisable off", NULL, 0},
    {"CecOn", "set cec on", NULL, 0},
    {"CecOff", "set cec off", NULL, 0},
    {"EARCForceAuto", "set earcforce auto", NULL, 0},
    {"EARCForceEarc", "set earcforce earc", NULL, 0},
    {"EARCForceHdmi", "set earcforce hdmi", NULL, 0},
    {"OledOn", "set oled on", NULL, 0},
    {"OledOff", "set oled off", NULL, 0},
    {"AutoswOn", "set autosw on", NULL, 0},
    {"AutoswOff", "set autosw off", NULL, 0},
    {"EDIDAudioStereo", "set edid audio stereo", NULL, 0},
    {"EDIDAudio51", "set edid audio 51", NULL, 0},
    {"EDIDAudioFull", "set edid audio full", NULL, 0},
    {"EDIDAudioAudioout", "set edid audio audioout", NULL, 0},
    {"EDIDAudioEarcout", "set edid audio earcout", NULL, 0},
    {"Hotplug", "set hotplug", NULL, 0},
    {"RebootDevice", "set reboot", NULL, 0},
};
static const char *const polls[] = {"get insel", "get status rx0", "get status audout"};
static const char *const errors[] = {"unknown", "invalid", "error", "unsupported", "not found", "usage"};

static const hng_plugin_t plugin = {
    .id = "hdfury", .port = 2222, .term = "\r\n", .request = 1, .strip = ">",
    .errors = errors, .n_errors = 6, .poll = polls, .n_poll = 3,
    .rules = rules, .n_rules = 3, .fields = fields, .n_fields = 3,
    .cmds = cmds, .n_cmds = 31,
    .power = "=on",
    .input = "insel",
    .signal = "video_input",
    .sound_mode = "audio_rx",
    .poll_ms = 20000,
    .reply_ms = 800,
    .ops = HOOKS,
};

HNG_MAIN(plugin)
