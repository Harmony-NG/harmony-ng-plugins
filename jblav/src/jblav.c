/* JBL MA series AV receivers (MA510, MA710, MA7100HP, MA9100HP), JBL IP control protocol, TCP port 50000,
 * as uc-intg-jblav speaks it.
 *   to the unit:    23 <command> <length> <data...> 0D          data F0 asks for the value
 *   from the unit:  02 23 <command> <status> <length> <data...> 0D          status 00: done, C1..C4: refused
 * A data byte can be 0D (the Bluetooth input), so a frame ends where its length says. */
#define _GNU_SOURCE
#define HNG_BINARY
#include "plugin.h"
#include "hng.h"

static const char *const fields[] = {"power", "input", "muted", "volume", "sound_mode", "treble", "bass", "dolby", "sent"};


static const hng_cmd_t cmds[] = {
    {.name = "PowerOn", .wire = "23 00 01 01 0D"},
    {.name = "PowerOff", .wire = "23 00 01 00 0D"},
    {.name = "PowerToggle", .wire = "23 00 01 <on or off> 0D"},
    {.name = "VolumeUp", .wire = "23 06 01 {volume+1} 0D", .repeat = 1},
    {.name = "VolumeDown", .wire = "23 06 01 {volume-1} 0D", .repeat = 1},
    {.name = "MuteOn", .wire = "23 07 01 01 0D"},
    {.name = "MuteOff", .wire = "23 07 01 00 0D"},
    {.name = "MuteToggle", .wire = "23 07 01 <not muted> 0D"},
    {.name = "InputTv", .wire = "23 05 01 01 0D", .input = "Tv"},
    {.name = "InputHdmi1", .wire = "23 05 01 02 0D", .input = "Hdmi1"},
    {.name = "InputHdmi2", .wire = "23 05 01 03 0D", .input = "Hdmi2"},
    {.name = "InputHdmi3", .wire = "23 05 01 04 0D", .input = "Hdmi3"},
    {.name = "InputHdmi4", .wire = "23 05 01 05 0D", .input = "Hdmi4"},
    {.name = "InputHdmi5", .wire = "23 05 01 06 0D", .input = "Hdmi5"},
    {.name = "InputHdmi6", .wire = "23 05 01 07 0D", .input = "Hdmi6"},
    {.name = "InputCoax", .wire = "23 05 01 08 0D", .input = "Coax"},
    {.name = "InputOptical", .wire = "23 05 01 09 0D", .input = "Optical"},
    {.name = "InputAnalog1", .wire = "23 05 01 0A 0D", .input = "Analog1"},
    {.name = "InputAnalog2", .wire = "23 05 01 0B 0D", .input = "Analog2"},
    {.name = "InputPhono", .wire = "23 05 01 0C 0D", .input = "Phono"},
    {.name = "InputBluetooth", .wire = "23 05 01 0D 0D", .input = "Bluetooth"},
    {.name = "InputNetwork", .wire = "23 05 01 0E 0D", .input = "Network"},
    {.name = "SurroundDolbySurround", .wire = "23 08 01 01 0D"},
    {.name = "SurroundDtsNeuralX", .wire = "23 08 01 02 0D"},
    {.name = "SurroundStereo20", .wire = "23 08 01 03 0D"},
    {.name = "SurroundStereo21", .wire = "23 08 01 04 0D"},
    {.name = "SurroundAllStereo", .wire = "23 08 01 05 0D"},
    {.name = "SurroundNative", .wire = "23 08 01 06 0D"},
    {.name = "SurroundDolbyProLogic2", .wire = "23 08 01 07 0D"},
    {.name = "DirectionUp", .wire = "23 04 03 01 0E 99 0D", .repeat = 1},
    {.name = "DirectionDown", .wire = "23 04 03 01 0E 59 0D", .repeat = 1},
    {.name = "DirectionLeft", .wire = "23 04 03 01 0E 83 0D", .repeat = 1},
    {.name = "DirectionRight", .wire = "23 04 03 01 0E 43 0D", .repeat = 1},
    {.name = "Select", .wire = "23 04 03 01 0E 21 0D"},
    {.name = "Menu", .wire = "23 04 03 01 0E CA 0D"},
    {.name = "Back", .wire = "23 04 03 01 0E A1 0D"},
    {.name = "DisplayDim", .wire = "23 04 03 01 0E C9 0D"},
    {.name = "TrebleUp", .wire = "23 0B 01 {treble+1} 0D"},
    {.name = "TrebleDown", .wire = "23 0B 01 {treble-1} 0D"},
    {.name = "BassUp", .wire = "23 0C 01 {bass+1} 0D"},
    {.name = "BassDown", .wire = "23 0C 01 {bass-1} 0D"},
    {.name = "RoomEqOn", .wire = "23 0D 01 01 0D"},
    {.name = "RoomEqOff", .wire = "23 0D 01 00 0D"},
    {.name = "DialogEnhancedOn", .wire = "23 0E 01 01 0D"},
    {.name = "DialogEnhancedOff", .wire = "23 0E 01 00 0D"},
    {.name = "DolbyAudioModeOn", .wire = "23 0F 01 01 0D"},
    {.name = "DolbyAudioModeOff", .wire = "23 0F 01 00 0D"},
    {.name = "DolbyAudioModeToggle", .wire = "23 0F 01 <not dolby> 0D"},
    {.name = "PartyModeOn", .wire = "23 09 01 01 0D"},
    {.name = "PartyModeOff", .wire = "23 09 01 00 0D"},
    {.name = "DrcOn", .wire = "23 10 01 01 0D"},
    {.name = "DrcOff", .wire = "23 10 01 00 0D"},
    {.name = "Reboot", .wire = "23 52 02 AA AA 0D"},
    {.name = "FactoryReset", .wire = "23 53 02 AA AA 0D"},
};

static const char *const inputs[] = {"Tv", "Hdmi1", "Hdmi2", "Hdmi3", "Hdmi4", "Hdmi5", "Hdmi6", "Coax", "Optical",
                                     "Analog1", "Analog2", "Phono", "Bluetooth", "Network"};
static const char *const surrounds[] = {"Dolby Surround", "DTS Neural:X", "Stereo 2.0", "Stereo 2.1", "All Stereo", "Native",
                                        "Dolby Pro Logic II"};

static const hng_frame_t frame = {.start = "\x02\x23", .len_at = 4, .len_bytes = 1, .tail = 1};

/* f[2] command, f[3] status, f[4] length, f[5] first data byte */
static int on_frame(hng_dev_t *d, const unsigned char *f, size_t n) {
    int answers = f[2] == hng_num(d, "sent"); /* the unit also tells changes by itself */
    if (f[3] != 0x00) return answers ? HNG_ERROR : HNG_NEWS;
    if (n >= 7) {
        int v = f[5];
        switch (f[2]) {
        case 0x00: hng_set_text(d, "power", v ? "on" : "off"); break;
        case 0x05: hng_set_text(d, "input", v >= 1 && v <= 14 ? inputs[v - 1] : ""); break;
        case 0x06: hng_set_num(d, "volume", v); break;
        case 0x07: hng_set_text(d, "muted", v ? "on" : "off"); break;
        case 0x08: hng_set_text(d, "sound_mode", v >= 1 && v <= 7 ? surrounds[v - 1] : ""); break;
        case 0x0B: if (v <= 12) hng_set_num(d, "treble", v); break;
        case 0x0C: if (v <= 12) hng_set_num(d, "bass", v); break;
        case 0x0F: hng_set_text(d, "dolby", v ? "on" : "off"); break;
        default: break;
        }
    }
    return answers ? 1 : HNG_NEWS;
}

/* The limits of the unit (volume 0..99, treble and bass 0..12), and the command on the wire is remembered */
static int before_frame(hng_dev_t *d, unsigned char *f, int n, size_t size) {
    (void)size;
    if (n == 5 && f[1] == 0x06 && f[3] != 0xF0 && f[3] > 99) f[3] = 99;
    if (n == 5 && (f[1] == 0x0B || f[1] == 0x0C) && f[3] != 0xF0 && f[3] > 12) f[3] = 12;
    hng_set_num(d, "sent", f[1]);
    return n;
}

/* The model (which the unit wants first) and the power; the rest only while it is on, as a unit in standby refuses it */
static int build_poll(hng_dev_t *d, int step, char *wire, size_t sz) {
    static const int ids[] = {0x50, 0x00, 0x06, 0x07, 0x05, 0x08, 0x0B, 0x0C, 0x0F};
    if (step >= (int)(sizeof(ids) / sizeof(ids[0]))) return 0;
    if (step > 1 && strcmp(hng_text(d, "power"), "on") != 0) return 0;
    snprintf(wire, sz, "23 %02X 01 F0 0D", ids[step]);
    return 1;
}

static int decide(hng_dev_t *d, hng_job_t *job, char *wire, size_t sz) {
    int v = hng_default_decide(d, job, wire, sz);
    char *slot = v == HNG_SEND ? strchr(wire, '<') : NULL;
    if (!slot) return v;
    const char *now = hng_text(d, strncmp(slot, "<on", 3) == 0 ? "power" : strncmp(slot, "<not muted", 10) == 0 ? "muted" : "dolby");
    if (!now[0]) {
        snprintf(wire, sz, "the unit has not told this setting");
        return HNG_REFUSE;
    }
    memcpy(slot, strcmp(now, "on") == 0 ? "00" : "01", 2);
    memmove(slot + 2, strchr(slot, '>') + 1, strlen(strchr(slot, '>') + 1) + 1);
    return HNG_SEND;
}

static const hng_plugin_t plugin = {
    .id = "jblav",
    .port = 50000,
    .request = 1,
    .frame = &frame,
    HNG_TABLE(fields),
    HNG_TABLE(cmds),
    .power = "power",
    .input = "input",
    .muted = "muted",
    .volume = "volume",
    .sound_mode = "sound_mode",
    .poll_ms = 10000,
    .gap_ms = 100,
    .ops = {.on_frame = on_frame, .before_frame = before_frame, .build_poll = build_poll, .decide = decide},
};

HNG_MAIN(plugin)
