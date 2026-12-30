/* Unit self-check for denon-avr parsing, IAC stripping, exact mute match, zones, and input mapping. */
#include <assert.h>
#define DENON_AVR_TEST
#include "denon_avr.c"

int main(void) {
    assert(parse_vol_digits("45") == 450);
    assert(parse_vol_digits("455") == 455);
    assert(parse_vol_digits("00") == 0);
    assert(parse_vol_digits("98") == 980);
    assert(parse_vol_digits("985") == 985);
    assert(parse_vol_digits("UP") == -1);
    assert(parse_vol_digits("4") == -1);

    denon_dev_t d;
    memset(&d, 0, sizeof(d));
    d.zone = 1;
    d.sock = -1;
    d.power = -1;
    d.muted = -1;
    d.vol_tenths = -1;
    d.max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
    d.n_inputs = 2;
    strcpy(d.inputs[0].name, "Cable [Main]");
    strcpy(d.inputs[0].command, "InputCable");
    strcpy(d.inputs[1].name, "Blu-ray");
    strcpy(d.inputs[1].command, "InputBluRay");

    const unsigned char chunk1[] = { 0xFF, 0xFB, 0x01, 'P', 'W', 'O', 'N', '\r', 'Z', 'M' };
    const unsigned char chunk2[] = { 'O', 'N', '\r', 'M', 'V', 'M', 'A', 'X', ' ', '8', '0', '\r',
                                     'M', 'V', '4', '5', '5', '\r', 'M', 'U', 'O', 'N', '\r',
                                     'S', 'I', 'S', 'A', 'T', '/', 'C', 'B', 'L', '\r', '\n' };
    dev_rx_feed(&d, chunk1, sizeof(chunk1));
    dev_rx_feed(&d, chunk2, sizeof(chunk2));
    assert(d.available == 1);
    assert(d.power == 1);
    assert(d.max_vol_tenths == 800);
    assert(d.vol_tenths == 455);
    assert(d.muted == 1);
    assert(strcmp(d.input_code, "SAT/CBL") == 0);
    assert(strcmp(d.input_name, "Cable [Main]") == 0);

    /* ZMOFF turns Zone 1 off */
    dev_rx_feed(&d, (const unsigned char *)"ZMOFF\r", 6);
    assert(d.power == 0);

    /* PSMULTEQ must NOT clear a pending mute toggle */
    d.toggle_pending = 2;
    d.toggle_until_ms = plg_mono_ms() + 5000;
    dev_rx_feed(&d, (const unsigned char *)"PSMULTEQ:AUDYSSEY\r", 18);
    assert(d.toggle_pending == 2);
    dev_rx_feed(&d, (const unsigned char *)"MUOFF\r", 6);
    assert(d.toggle_pending == 0 && d.muted == 0);

    /* Exact mute helpers */
    assert(is_exact_mute_line(1, "MUON") && !is_exact_mute_line(1, "PSMULTEQ:FLAT"));
    assert(is_exact_mute_line(2, "Z2MUOFF") && !is_exact_mute_line(2, "MUOFF"));

    /* Zone 2 messages */
    denon_dev_t z2;
    memset(&z2, 0, sizeof(z2));
    z2.zone = 2;
    z2.sock = -1;
    z2.power = -1;
    z2.muted = -1;
    z2.vol_tenths = -1;
    z2.max_vol_tenths = DEFAULT_MAX_VOL_TENTHS;
    dev_rx_feed(&z2, (const unsigned char *)"Z2ON\rZ2325\rZ2MUOFF\rZ2BD\rZ2QUICK1\r", 34);
    assert(z2.power == 1 && z2.vol_tenths == 325 && z2.muted == 0);
    assert(strcmp(z2.input_code, "BD") == 0 && strcmp(z2.input_name, "InputBluRay") == 0);

    /* PowerOn -> ZMON, PowerOff -> ZMOFF, SystemStandby -> PWSTANDBY, explicit Zone2/3 On/Off, Volume 50% of 80 -> MV40 */
    char cmd[64];
    assert(build_ascii_command(1, 800, "PowerOn", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "ZMON") == 0);
    assert(build_ascii_command(1, 800, "PowerOff", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "ZMOFF") == 0);
    assert(build_ascii_command(1, 800, "SystemStandby", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "PWSTANDBY") == 0);
    assert(build_ascii_command(1, 800, "Zone2On", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2ON") == 0);
    assert(build_ascii_command(1, 800, "Zone2Off", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2OFF") == 0);
    assert(build_ascii_command(1, 800, "Zone3On", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3ON") == 0);
    assert(build_ascii_command(1, 800, "Zone3Off", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3OFF") == 0);
    assert(build_ascii_command(1, 800, "Volume", 50, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MV40") == 0);
    assert(build_ascii_command(1, 800, "Volume", 100, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MV80") == 0);
    assert(build_ascii_command(2, 980, "InputCable", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2SAT/CBL") == 0);

    /* Canonical Harmony navigation/menu commands and backward-compatible aliases */
    assert(build_ascii_command(1, 800, "DirectionUp", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCUP") == 0);
    assert(build_ascii_command(1, 800, "DirectionDown", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCDN") == 0);
    assert(build_ascii_command(1, 800, "DirectionLeft", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCLT") == 0);
    assert(build_ascii_command(1, 800, "DirectionRight", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCRT") == 0);
    assert(build_ascii_command(1, 800, "Select", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNENT") == 0);
    assert(build_ascii_command(1, 800, "OK", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNENT") == 0);
    assert(build_ascii_command(1, 800, "Back", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNRTN") == 0);
    assert(build_ascii_command(1, 800, "Exit", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNRTN") == 0);
    assert(build_ascii_command(1, 800, "Menu", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNMEN ON") == 0);
    assert(build_ascii_command(1, 800, "Setup", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNMEN ON") == 0);
    assert(build_ascii_command(1, 800, "SetupOff", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNMEN OFF") == 0);
    assert(build_ascii_command(1, 800, "Options", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNOPT") == 0);
    assert(build_ascii_command(1, 800, "Option", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNOPT") == 0);
    assert(build_ascii_command(1, 800, "Info", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNINF") == 0);
    assert(build_ascii_command(1, 800, "CursorUp", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCUP") == 0);
    assert(build_ascii_command(1, 800, "CursorDown", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCDN") == 0);
    assert(build_ascii_command(1, 800, "CursorLeft", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCLT") == 0);
    assert(build_ascii_command(1, 800, "CursorRight", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNCRT") == 0);
    assert(build_ascii_command(1, 800, "Enter", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNENT") == 0);
    assert(build_ascii_command(1, 800, "Return", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "MNRTN") == 0);

    /* Volume display formatting (scale, dB, percent) */
    char vtxt[16];
    assert(parse_vol_display("") == VOL_DISPLAY_SCALE);
    assert(parse_vol_display("scale") == VOL_DISPLAY_SCALE);
    assert(parse_vol_display("db") == VOL_DISPLAY_DB);
    assert(parse_vol_display("dB") == VOL_DISPLAY_DB);
    assert(parse_vol_display("percent") == VOL_DISPLAY_PERCENT);
    assert(format_volume_text(0, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && strcmp(vtxt, "0") == 0);
    assert(format_volume_text(300, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && strcmp(vtxt, "30") == 0);
    assert(format_volume_text(455, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && strcmp(vtxt, "45.5") == 0);
    assert(format_volume_text(980, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && strcmp(vtxt, "98") == 0);
    assert(format_volume_text(985, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && strcmp(vtxt, "98.5") == 0);
    assert(format_volume_text(0, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "-80 dB") == 0);
    assert(format_volume_text(300, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "-50 dB") == 0);
    assert(format_volume_text(455, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "-34.5 dB") == 0);
    assert(format_volume_text(800, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "0 dB") == 0);
    assert(format_volume_text(980, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "+18 dB") == 0);
    assert(format_volume_text(985, VOL_DISPLAY_DB, vtxt, sizeof(vtxt)) && strcmp(vtxt, "+18.5 dB") == 0);
    assert(!format_volume_text(300, VOL_DISPLAY_PERCENT, vtxt, sizeof(vtxt)) && vtxt[0] == '\0');
    assert(!format_volume_text(-1, VOL_DISPLAY_SCALE, vtxt, sizeof(vtxt)) && vtxt[0] == '\0');

    /* Optional Zone 2 / Zone 3 control and input selection commands from a Main Zone device */
    assert(build_ascii_command(1, 800, "Zone2VolumeUp", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2UP") == 0);
    assert(build_ascii_command(1, 800, "Zone2VolumeDown", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2DOWN") == 0);
    assert(build_ascii_command(1, 800, "Zone2MuteOn", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2MUON") == 0);
    assert(build_ascii_command(1, 800, "Zone2MuteOff", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2MUOFF") == 0);
    assert(build_ascii_command(1, 800, "Zone2InputSource", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2SOURCE") == 0);
    assert(build_ascii_command(1, 800, "Zone2InputAux1", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2AUX1") == 0);
    assert(build_ascii_command(1, 800, "Zone2InputAux2", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2AUX2") == 0);
    assert(build_ascii_command(1, 800, "Zone2InputUSB", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2USB/IPOD") == 0);
    assert(build_ascii_command(1, 800, "Zone2InputHEOS", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2HEOS") == 0);
    assert(build_ascii_command(1, 800, "Zone2Input:TUNER", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z2TUNER") == 0);
    assert(build_ascii_command(1, 800, "Zone3VolumeUp", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3UP") == 0);
    assert(build_ascii_command(1, 800, "Zone3VolumeDown", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3DOWN") == 0);
    assert(build_ascii_command(1, 800, "Zone3MuteOn", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3MUON") == 0);
    assert(build_ascii_command(1, 800, "Zone3MuteOff", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3MUOFF") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputSource", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3SOURCE") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputHEOS", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3HEOS") == 0);
    assert(build_ascii_command(1, 800, "Zone3Input:AUX1", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3AUX1") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputTV", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3TV") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputBluRay", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3BD") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputCable", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3SAT/CBL") == 0);
    assert(build_ascii_command(1, 800, "Zone3InputMediaPlayer", 0, cmd, sizeof(cmd)) == 0 && strcmp(cmd, "Z3MPLAY") == 0);

    /* MSQUICK* and MSSMART* lines must not overwrite soundMode */
    apply_line(&d, "MSSTEREO");
    assert(strcmp(d.sound_mode, "STEREO") == 0);
    apply_line(&d, "MSQUICK1");
    assert(strcmp(d.sound_mode, "STEREO") == 0);
    apply_line(&d, "MSQUICK0");
    assert(strcmp(d.sound_mode, "STEREO") == 0);
    apply_line(&d, "MSSMART2");
    assert(strcmp(d.sound_mode, "STEREO") == 0);

    /* HTTP XML parsing (including selectSurround whitespace trim) */
    const char *xml = "<item><ZonePower><value>ON</value></ZonePower><MasterVolume><value>-34.5</value></MasterVolume>"
                      "<Mute><value>off</value></Mute><InputFuncSelect><value>BD</value></InputFuncSelect>"
                      "<selectSurround><value>DOLBY DIGITAL   </value></selectSurround></item>";
    apply_http_xml(&d, xml);
    assert(d.power == 1 && d.vol_tenths == 455 && d.muted == 0 &&
           strcmp(d.input_name, "Blu-ray") == 0 && strcmp(d.sound_mode, "DOLBY DIGITAL") == 0);

    printf("[+] denon-avr self-check passed\n");
    return 0;
}
