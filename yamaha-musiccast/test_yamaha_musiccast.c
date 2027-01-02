/* Unit self-check for yamaha-musiccast JSON parsing, volumeText/actual_volume,
 * soundMode, UDP events, idle state, zone normalization, and input mapping. */
#include <assert.h>
#define YAMAHA_MUSICCAST_TEST
#include "yamaha_musiccast.c"

static void init_test_dev(yxc_dev_t *d) {
    memset(d, 0, sizeof(*d));
    strcpy(d->zone, "main");
    d->power = -1;
    d->muted = -1;
    d->volume = -1;
    d->direct = -1;
    d->pure_direct = -1;
    d->max_volume = DEFAULT_MAX_VOL;
    d->vol_display = VOL_DISPLAY_AUTO;
    d->report_state = 1;
}

int main(void) {
    char z[16];
    normalize_zone(NULL, z);
    assert(strcmp(z, "main") == 0);
    normalize_zone("2", z);
    assert(strcmp(z, "zone2") == 0);
    normalize_zone("zone3", z);
    assert(strcmp(z, "zone3") == 0);
    normalize_zone("4", z);
    assert(strcmp(z, "zone4") == 0);

    /* volume_display parser */
    assert(parse_vol_display(NULL) == VOL_DISPLAY_AUTO);
    assert(parse_vol_display("") == VOL_DISPLAY_AUTO);
    assert(parse_vol_display("auto") == VOL_DISPLAY_AUTO);
    assert(parse_vol_display("device") == VOL_DISPLAY_AUTO);
    assert(parse_vol_display("scale") == VOL_DISPLAY_SCALE);
    assert(parse_vol_display("numeric") == VOL_DISPLAY_SCALE);
    assert(parse_vol_display("db") == VOL_DISPLAY_DB);
    assert(parse_vol_display("DB") == VOL_DISPLAY_DB);
    assert(parse_vol_display("percent") == VOL_DISPLAY_PERCENT);
    assert(parse_vol_display("pct") == VOL_DISPLAY_PERCENT);
    assert(parse_vol_display("%") == VOL_DISPLAY_PERCENT);
    assert(parse_vol_display("bogus") == VOL_DISPLAY_AUTO);

    /* parse_tenths */
    int t = 0;
    assert(parse_tenths("-25.5", &t) == 1 && t == -255);
    assert(parse_tenths("-0.5", &t) == 1 && t == -5);
    assert(parse_tenths("55.0", &t) == 1 && t == 550);
    assert(parse_tenths("55", &t) == 1 && t == 550);
    assert(parse_tenths("+16.5", &t) == 1 && t == 165);
    assert(parse_tenths("0.0", &t) == 1 && t == 0);
    assert(parse_tenths("-0.0", &t) == 1 && t == 0);
    assert(parse_tenths("0.5", &t) == 1 && t == 5);
    assert(parse_tenths("", &t) == 0);
    assert(parse_tenths("null", &t) == 0);
    assert(parse_tenths("abc", &t) == 0);

    /* Base status + fallback when actual_volume is absent (AVR 0.5-step scale) */
    yxc_dev_t d;
    init_test_dev(&d);
    d.n_inputs = 1;
    strcpy(d.inputs[0].name, "Apple [TV]");
    strcpy(d.inputs[0].command, "InputHDMI2");

    const char *st = "{\"response_code\":0,\"power\":\"on\",\"volume\":80,\"mute\":false,\"max_volume\":161,\"input\":\"hdmi2\"}";
    assert(apply_status_json(&d, st) == 1);
    assert(d.power == 1 && d.volume == 80 && d.max_volume == 161 && d.muted == 0);
    assert(strcmp(d.input_name, "Apple [TV]") == 0);

    char vtxt[DS_VOLUME_TEXT_MAX + 1];
    d.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "40") == 0);
    d.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "40") == 0);
    d.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-40.5 dB") == 0);
    d.vol_display = VOL_DISPLAY_PERCENT;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 0 && vtxt[0] == '\0');

    /* Half-step fallback without actual_volume (volume=101 -> 50.5 / -30 dB) */
    d.volume = 101;
    d.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "50.5") == 0);
    d.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&d, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-30 dB") == 0);

    /* Soundbar fallback without actual_volume (max_volume=60, 1.0 step) */
    yxc_dev_t sb;
    init_test_dev(&sb);
    assert(apply_status_json(&sb, "{\"response_code\":0,\"power\":\"on\",\"volume\":30,\"mute\":false,\"max_volume\":60,\"input\":\"tv\"}") == 1);
    sb.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&sb, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "30") == 0);
    sb.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&sb, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "30") == 0);
    sb.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&sb, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "30") == 0);
    sb.vol_display = VOL_DISPLAY_PERCENT;
    assert(format_volume_text(&sb, vtxt, sizeof(vtxt)) == 0);

    /* actual_volume in numeric mode (RX-S602: 55.0 at volume=110) */
    yxc_dev_t avr;
    init_test_dev(&avr);
    const char *st_num =
        "{\"response_code\":0,\"power\":\"on\",\"volume\":110,\"mute\":false,\"max_volume\":194,"
        "\"input\":\"hdmi1\",\"sound_program\":\"surr_decoder\",\"direct\":false,\"pure_direct\":false,"
        "\"actual_volume\":{\"mode\":\"numeric\",\"value\":55.0,\"unit\":\"\"}}";
    assert(apply_status_json(&avr, st_num) == 1);
    assert(avr.actual_vol_mode == ACTUAL_VOL_NUMERIC && avr.actual_vol_tenths == 550 && avr.actual_vol_step_tenths == 5);
    assert(strcmp(avr.sound_mode, "Surround Decoder") == 0);

    avr.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "55") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "55") == 0);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-25.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_PERCENT;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 0);

    /* actual_volume in db mode (RX-S602: -25.5 dB at volume=110) */
    const char *st_db =
        "{\"response_code\":0,\"power\":\"on\",\"volume\":110,\"mute\":false,\"max_volume\":194,"
        "\"input\":\"hdmi1\",\"sound_program\":\"sci-fi\",\"direct\":false,\"pure_direct\":false,"
        "\"actual_volume\":{\"mode\":\"db\",\"value\":-25.5,\"unit\":\"dB\"}}";
    assert(apply_status_json(&avr, st_db) == 1);
    assert(avr.actual_vol_mode == ACTUAL_VOL_DB && avr.actual_vol_tenths == -255 && avr.actual_vol_step_tenths == 5);
    assert(strcmp(avr.sound_mode, "Sci-Fi") == 0);

    avr.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-25.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-25.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "55") == 0);
    avr.vol_display = VOL_DISPLAY_PERCENT;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 0);

    /* Edge dB values: 0 dB, +16.5 dB, -80.0 dB, -80.5 dB */
    assert(apply_status_json(&avr, "{\"volume\":161,\"actual_volume\":{\"mode\":\"db\",\"value\":0.0,\"unit\":\"dB\"}}") == 1);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "0 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "80.5") == 0);

    assert(apply_status_json(&avr, "{\"volume\":194,\"actual_volume\":{\"mode\":\"db\",\"value\":16.5,\"unit\":\"dB\"}}") == 1);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "+16.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "97") == 0);

    assert(apply_status_json(&avr, "{\"volume\":1,\"actual_volume\":{\"mode\":\"db\",\"value\":-80.0,\"unit\":\"dB\"}}") == 1);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-80 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "0.5") == 0);

    assert(apply_status_json(&avr, "{\"volume\":0,\"actual_volume\":{\"mode\":\"db\",\"value\":-80.5,\"unit\":\"dB\"}}") == 1);
    avr.vol_display = VOL_DISPLAY_DB;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-80.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "0") == 0);

    /* UDP volume event without actual_volume tracks calibrated delta and preserves soundMode */
    assert(apply_status_json(&avr, st_db) == 1);
    assert(apply_udp_event(&avr, "{\"main\":{\"volume\":112}}") == 0);
    assert(avr.volume == 112 && avr.actual_vol_tenths == -245);
    avr.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "-24.5 dB") == 0);
    avr.vol_display = VOL_DISPLAY_SCALE;
    assert(format_volume_text(&avr, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "56") == 0);
    assert(strcmp(avr.sound_mode, "Sci-Fi") == 0);

    /* Soundbar actual_volume (1.0 step) + UDP delta */
    assert(apply_status_json(&sb, "{\"volume\":30,\"max_volume\":60,\"actual_volume\":{\"mode\":\"numeric\",\"value\":30,\"unit\":\"\"}}") == 1);
    assert(sb.actual_vol_step_tenths == 10);
    assert(apply_udp_event(&sb, "{\"main\":{\"volume\":33}}") == 0);
    sb.vol_display = VOL_DISPLAY_AUTO;
    assert(format_volume_text(&sb, vtxt, sizeof(vtxt)) == 1 && strcmp(vtxt, "33") == 0);

    /* soundMode precedence: pure_direct > direct > sound_program, plus "none" and long custom names */
    assert(apply_status_json(&avr, "{\"sound_program\":\"2ch_stereo\",\"direct\":false,\"pure_direct\":true}") == 1);
    assert(strcmp(avr.sound_mode, "Pure Direct") == 0);
    assert(apply_status_json(&avr, "{\"direct\":true,\"pure_direct\":false}") == 1);
    assert(strcmp(avr.sound_mode, "Direct") == 0);
    assert(apply_status_json(&avr, "{\"direct\":false,\"pure_direct\":false}") == 1);
    assert(strcmp(avr.sound_mode, "2ch Stereo") == 0);
    assert(apply_status_json(&avr, "{\"sound_program\":\"none\"}") == 1);
    assert(avr.sound_mode[0] == '\0');
    assert(apply_status_json(&avr, "{\"sound_program\":\"custom_super_wide_cinema_hall\"}") == 1);
    char sm_trunc[DS_SOUND_MODE_MAX + 1];
    copy_trunc(sm_trunc, sizeof(sm_trunc), avr.sound_mode);
    trim_ascii_spaces(sm_trunc);
    assert(strlen(sm_trunc) <= DS_SOUND_MODE_MAX && strncmp(sm_trunc, "Custom Super Wide", 17) == 0);

    /* UDP status_updated + netusb play_info_updated flags */
    const char *ev = "{\"main\":{\"volume\":95,\"mute\":true,\"status_updated\":true},\"netusb\":{\"play_info_updated\":true}}";
    int flags = apply_udp_event(&d, ev);
    assert(flags == 3);
    assert(d.volume == 95 && d.muted == 1);

    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"play\"}");
    assert(strcmp(d.playing, "playing") == 0);
    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"pause\"}");
    assert(strcmp(d.playing, "paused") == 0);
    /* stop MUST map to "idle" per Hub device_state.c */
    apply_playinfo_json(&d, "{\"response_code\":0,\"input\":\"spotify\",\"playback\":\"stop\"}");
    assert(strcmp(d.playing, "idle") == 0);

    /* upsert_dev preserves inventory volume_display when command omits it, and marks dirty on change */
    s_ndevs = 0;
    s_report_dirty = 0;
    yxc_dev_t *u = upsert_dev("42", "127.0.0.1", 80, "main", VOL_DISPLAY_DB, "", 1);
    assert(u && u->vol_display == VOL_DISPLAY_DB);
    u->has_state = 1;
    u->available = 1;
    u->volume = 110;
    s_report_dirty = 0;
    upsert_dev("42", "127.0.0.1", 80, "main", -1, "", 0);
    assert(u->vol_display == VOL_DISPLAY_DB && s_report_dirty == 0);
    upsert_dev("42", "127.0.0.1", 80, "main", VOL_DISPLAY_SCALE, "", 1);
    assert(u->vol_display == VOL_DISPLAY_SCALE && s_report_dirty == 1);

    printf("[+] yamaha-musiccast self-check passed\n");
    return 0;
}
