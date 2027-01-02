/*
 * Self-check unit tests for switch_pro.c (runs on Linux and macOS under ASan/UBSan).
 * Exercises the Switch Pro Controller subcommand responder, SPI calibration flash,
 * CRC-8 MCU config, report 0x30 neutral sticks & IMU, button masks, and IPC framing.
 */
#define SWITCH_PRO_NO_MAIN
#include "switch_pro.c"

#include <assert.h>

static void build_subcmd(uint8_t out[64], uint8_t subcmd, const uint8_t *args, size_t args_len) {
    memset(out, 0, 64);
    out[0] = 0xa2u;
    out[1] = 0x01u;
    out[11] = subcmd;
    if (args && args_len > 0) memcpy(out + 12, args, args_len);
}

static void test_subcommands(void) {
    switch_state_t st;
    const uint8_t mac[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
    switch_state_init(&st, mac);
    assert(st.report_mode == 0x30u);
    assert(!st.device_info_seen);
    assert(!st.imu_enabled);

    uint8_t pkt[64], rep[SWITCH_REPORT_LEN];

    /* 0x10 rumble-only must not reply */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0xa2u;
    pkt[1] = 0x10u;
    assert(!switch_handle_output(&st, pkt, 12, rep));

    /* Short or wrong header ignored */
    assert(!switch_handle_output(&st, pkt, 1, rep));
    pkt[0] = 0xa1u;
    pkt[1] = 0x01u;
    assert(!switch_handle_output(&st, pkt, 16, rep));

    /* 0x01 manual pairing */
    build_subcmd(pkt, 0x01u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 13, rep));
    assert(rep[0] == 0xa1u && rep[1] == 0x21u && rep[14] == 0x81u && rep[15] == 0x01u && rep[16] == 0x03u);

    /* 0x02 device info */
    build_subcmd(pkt, 0x02u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep));
    assert(st.device_info_seen);
    assert(rep[14] == 0x82u && rep[15] == 0x02u);
    assert(rep[16] == 0x03u && rep[17] == 0x8bu && rep[18] == 0x03u && rep[19] == 0x02u);
    assert(memcmp(rep + 20, mac, 6) == 0);
    assert(rep[26] == 0x01u && rep[27] == 0x01u);

    /* 0x03 set report mode */
    uint8_t arg3[1] = { 0x3fu };
    build_subcmd(pkt, 0x03u, arg3, 1);
    assert(switch_handle_output(&st, pkt, 13, rep));
    assert(st.report_mode == 0x3fu && rep[14] == 0x80u);

    /* 0x04 trigger elapsed */
    build_subcmd(pkt, 0x04u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep));
    assert(rep[14] == 0x83u);

    /* 0x08 shipment */
    build_subcmd(pkt, 0x08u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep));
    assert(rep[14] == 0x80u);

    /* 0x10 SPI read: Pro colors at 0x6050 (12 bytes) */
    uint8_t spi_col[5] = { 0x50, 0x60, 0x00, 0x00, 12 };
    build_subcmd(pkt, 0x10u, spi_col, 5);
    assert(switch_handle_output(&st, pkt, 17, rep));
    assert(rep[14] == 0x90u && rep[15] == 0x10u && rep[20] == 12);
    assert(rep[21] == 0x32u && rep[24] == 0xe6u && rep[27] == 0x32u);

    /* 0x10 SPI read: length clamping > 0x1d and unprogrammed 0x6000 -> 0xff */
    uint8_t spi_big[5] = { 0x00, 0x60, 0x00, 0x00, 0xff };
    build_subcmd(pkt, 0x10u, spi_big, 5);
    assert(switch_handle_output(&st, pkt, 17, rep));
    assert(rep[14] == 0x90u && rep[20] == 0x1du && rep[21] == 0xffu && rep[49] == 0xffu);

    /* 0x10 SPI read: stick calibration 0x603d */
    uint8_t spi_stk[5] = { 0x3d, 0x60, 0x00, 0x00, 18 };
    build_subcmd(pkt, 0x10u, spi_stk, 5);
    assert(switch_handle_output(&st, pkt, 17, rep));
    assert(rep[21] == 0xbau && rep[22] == 0xf5u && rep[38] == 0x5eu);

    /* 0x21 NFC/IR MCU config with CRC-8 */
    build_subcmd(pkt, 0x21u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep));
    assert(rep[14] == 0xa0u && rep[16] == 0x01u && rep[20] == 0x01u && rep[22] == 0x04u);
    uint8_t crc = 0;
    for (int i = 16; i < 49; i++) {
        crc ^= rep[i];
        for (int b = 0; b < 8; b++) crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
    }
    assert(rep[49] == crc);

    /* 0x30 player LEDs, 0x40 IMU, 0x48 rumble, 0x50 voltage, unknown 0x77 */
    uint8_t one[1] = { 0x01u };
    build_subcmd(pkt, 0x30u, one, 1);
    assert(switch_handle_output(&st, pkt, 13, rep) && st.player_leds == 0x01u);

    build_subcmd(pkt, 0x40u, one, 1);
    assert(switch_handle_output(&st, pkt, 13, rep) && st.imu_enabled);

    build_subcmd(pkt, 0x48u, one, 1);
    assert(switch_handle_output(&st, pkt, 13, rep) && st.rumble_enabled);

    build_subcmd(pkt, 0x50u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep) && rep[14] == 0xd0u && rep[17] == 0x10u);

    build_subcmd(pkt, 0x77u, NULL, 0);
    assert(switch_handle_output(&st, pkt, 12, rep) && rep[14] == 0x80u && rep[15] == 0x77u);
}

static void test_reports_and_buttons(void) {
    switch_state_t st;
    uint8_t rep[SWITCH_REPORT_LEN];
    switch_state_init(&st, NULL);

    switch_build_report_30(&st, rep);
    assert(rep[0] == 0xa1u && rep[1] == 0x30u && rep[3] == 0x90u);
    assert(rep[4] == 0 && rep[5] == 0 && rep[6] == 0);
    /* Neutral sticks */
    const uint8_t neutral[6] = { 0x00, 0x08, 0x80, 0x00, 0x08, 0x80 };
    assert(memcmp(rep + 7, neutral, 6) == 0);
    assert(rep[14] == 0);

    /* IMU enabled populates bytes 14..49 */
    st.imu_enabled = true;
    switch_build_report_30(&st, rep);
    assert(rep[14] == 0x75u && rep[49] == 0xffu);

    /* Case-insensitive key lookup + all 22 hardware buttons */
    assert(switch_key_by_name("up") == switch_find_exact("Up"));
    assert(switch_key_by_name("HOME") == switch_find_exact("Home"));
    assert(switch_key_by_name("Select") == switch_find_exact("A"));
    assert(switch_key_by_name("Back") == switch_find_exact("B"));
    assert(switch_key_by_name("NoSuchKey") == NULL);

    for (size_t i = 0; i < sizeof(s_switch_keys) / sizeof(s_switch_keys[0]); i++) {
        const switch_key_t *k = &s_switch_keys[i];
        memset(st.held_buttons, 0, sizeof(st.held_buttons));
        st.held_buttons[k->byte] = k->mask;
        switch_build_report_30(&st, rep);
        assert(rep[4 + k->byte] == k->mask);
    }
}

static void test_hdr_roundtrip(void) {
    uint8_t hdr[HID_IPC_HDR_LEN];
    pack_hdr(hdr, 1u, HID_MSG_OUTPUT_REPORT, 0x1234u, 0x0001u, 50u);
    assert(hdr[0] == 1u && hdr[1] == 0x03u);
    assert(hdr[2] == 0x34u && hdr[3] == 0x12u);
    assert(hdr[4] == 0x01u && hdr[5] == 0x00u);
    assert(hdr[6] == 50u && hdr[7] == 0u);
    uint8_t ver, type;
    uint16_t cid, flags, len;
    unpack_hdr(hdr, &ver, &type, &cid, &flags, &len);
    assert(ver == 1u && type == HID_MSG_OUTPUT_REPORT && cid == 0x1234u && flags == 1u && len == 50u);
}

int main(void) {
    test_hdr_roundtrip();
    test_subcommands();
    test_reports_and_buttons();
    printf("[+] switch_pro self-check passed\n");
    return 0;
}
