/*
 * Nintendo Switch / Switch 2 Pro Controller Classic HID Plugin for Harmony-NG
 *
 * Implements the Nintendo Switch Pro Controller Bluetooth Classic HID protocol over
 * Harmony-NG's generic `classic-hid-device-v1` transport (AF_UNIX SOCK_SEQPACKET).
 *
 * The plugin listens on HARMONY_HID_SOCKET (/tmp/plugins/switch-pro.hid.sock); each
 * hub_btstack adapter instance connects as a client. Per-console protocol state is
 * keyed by (client_fd, cid) so multiple adapters and consoles operate independently.
 *
 * Protocol reference: dekuNukem/Nintendo_Switch_Reverse_Engineering
 * (bluetooth_hid_notes.md, bluetooth_hid_subcommands_notes.md).
 * Clean-room C99 implementation, endian-independent (MIPS32 / ARM / x86_64).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ---- classic-hid-device-v1 wire contract ---- */
#define HID_IPC_VERSION         1u
#define HID_IPC_HDR_LEN         8u
#define HID_IPC_MAX_PAYLOAD     64u

#define HID_MSG_CONNECTED       0x01u /* core -> plugin: host_bdaddr[6] || local_bdaddr[6] */
#define HID_MSG_DISCONNECTED    0x02u /* core -> plugin: empty */
#define HID_MSG_OUTPUT_REPORT   0x03u /* core -> plugin: raw HID 0xA2 packet */
/* 0x04 reserved */
#define HID_MSG_COMMAND         0x05u /* core -> plugin: action[1] || key_name (UTF-8) */
#define HID_MSG_INPUT_REPORT    0x10u /* plugin -> core: raw HID 0xA1 packet */

#define HID_ACTION_TAP          0u
#define HID_ACTION_PRESS        1u
#define HID_ACTION_RELEASE      2u

/* ---- Switch Pro Controller protocol constants ---- */
#define SWITCH_REPORT_LEN       50u   /* 0xA1, report_id, 48 bytes */

#define SWITCH_BTN_RIGHT        0u    /* Y, X, B, A, RSR, RSL, R, ZR */
#define SWITCH_BTN_SHARED       1u    /* Minus, Plus, RStick, LStick, Home, Capture */
#define SWITCH_BTN_LEFT         2u    /* Down, Up, Right, Left, LSR, LSL, L, ZL */

#ifndef SWITCH_REPORT_INTERVAL_MS
#define SWITCH_REPORT_INTERVAL_MS     20u
#endif
#ifndef SWITCH_HANDSHAKE_INTERVAL_MS
#define SWITCH_HANDSHAKE_INTERVAL_MS  50u
#endif
#ifndef SWITCH_TAP_HOLD_MS
#define SWITCH_TAP_HOLD_MS            60u
#endif
#ifndef SWITCH_LR_TAP_HOLD_MS
#define SWITCH_LR_TAP_HOLD_MS         300u
#endif
#ifndef SWITCH_SLEEP_HOLD_HOME_MS
#define SWITCH_SLEEP_HOLD_HOME_MS     1200u
#endif
#ifndef SWITCH_SLEEP_WAIT_MENU_MS
#define SWITCH_SLEEP_WAIT_MENU_MS     400u
#endif
#ifndef SWITCH_SLEEP_TAP_A_MS
#define SWITCH_SLEEP_TAP_A_MS         80u
#endif

#define MAX_CLIENTS 8
#define MAX_LINKS   16
#define DEFAULT_HID_SOCK "/tmp/plugins/switch-pro.hid.sock"

typedef struct {
    const char *name;
    uint8_t byte;
    uint8_t mask;
} switch_key_t;

typedef struct {
    uint8_t timer;
    uint8_t report_mode;    /* 0x30 (full) or 0x3F (simple); default 0x30 */
    uint8_t player_leds;    /* subcommand 0x30 argument */
    bool imu_enabled;       /* subcommand 0x40 */
    bool rumble_enabled;    /* subcommand 0x48 */
    bool device_info_seen;  /* subcommand 0x02 received */
    uint8_t held_buttons[3];
    uint8_t tap_buttons[3];
    uint8_t macro_buttons[3];
    uint8_t local_addr[6];  /* controller BD_ADDR in big-endian reading order */
} switch_state_t;

typedef struct {
    bool used;
    int client_fd;
    uint16_t cid;
    switch_state_t st;
    uint64_t next_report_ms;
    bool tap_active;
    uint64_t tap_release_ms;
    uint8_t sleep_step;     /* 0=idle, 1=holding Home, 2=waiting menu, 3=tapping A */
    uint64_t sleep_next_ms;
} switch_link_t;

static const switch_key_t s_switch_keys[] = {
    /* Right byte (report[4]) */
    { "Y",       SWITCH_BTN_RIGHT,  0x01u },
    { "X",       SWITCH_BTN_RIGHT,  0x02u },
    { "B",       SWITCH_BTN_RIGHT,  0x04u },
    { "A",       SWITCH_BTN_RIGHT,  0x08u },
    { "RSR",     SWITCH_BTN_RIGHT,  0x10u },
    { "RSL",     SWITCH_BTN_RIGHT,  0x20u },
    { "R",       SWITCH_BTN_RIGHT,  0x40u },
    { "ZR",      SWITCH_BTN_RIGHT,  0x80u },
    /* Shared byte (report[5]) */
    { "Minus",   SWITCH_BTN_SHARED, 0x01u },
    { "Plus",    SWITCH_BTN_SHARED, 0x02u },
    { "RStick",  SWITCH_BTN_SHARED, 0x04u },
    { "LStick",  SWITCH_BTN_SHARED, 0x08u },
    { "Home",    SWITCH_BTN_SHARED, 0x10u },
    { "Capture", SWITCH_BTN_SHARED, 0x20u },
    /* Left byte (report[6]) */
    { "Down",    SWITCH_BTN_LEFT,   0x01u },
    { "Up",      SWITCH_BTN_LEFT,   0x02u },
    { "Right",   SWITCH_BTN_LEFT,   0x04u },
    { "Left",    SWITCH_BTN_LEFT,   0x08u },
    { "LSR",     SWITCH_BTN_LEFT,   0x10u },
    { "LSL",     SWITCH_BTN_LEFT,   0x20u },
    { "L",       SWITCH_BTN_LEFT,   0x40u },
    { "ZL",      SWITCH_BTN_LEFT,   0x80u },
};

static const struct {
    const char *alias;
    const char *name;
} s_switch_aliases[] = {
    { "Select",         "A" },
    { "Enter",          "A" },
    { "OK",             "A" },
    { "Cross",          "A" },
    { "Back",           "B" },
    { "Return",         "B" },
    { "Exit",           "B" },
    { "DirectionUp",    "Up" },
    { "DirectionDown",  "Down" },
    { "DirectionLeft",  "Left" },
    { "DirectionRight", "Right" },
    { "Menu",           "Home" },
    { "Guide",          "Home" },
    { "Options",        "Plus" },
    { "Start",          "Plus" },
    { "Info",           "Minus" },
    { "Screenshot",     "Capture" },
    { "L1",             "L" },
    { "R1",             "R" },
    { "L2",             "ZL" },
    { "R2",             "ZR" },
    { "L3",             "LStick" },
    { "R3",             "RStick" },
};

static volatile sig_atomic_t s_running = 1;
static int s_clients[MAX_CLIENTS];
static switch_link_t s_links[MAX_LINKS];

static void sig_handler(int sig) {
    (void)sig;
    s_running = 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void pack_hdr(uint8_t out[HID_IPC_HDR_LEN], uint8_t version, uint8_t type,
                     uint16_t cid, uint16_t flags, uint16_t len) {
    out[0] = version;
    out[1] = type;
    out[2] = (uint8_t)(cid & 0xFFu);
    out[3] = (uint8_t)((cid >> 8) & 0xFFu);
    out[4] = (uint8_t)(flags & 0xFFu);
    out[5] = (uint8_t)((flags >> 8) & 0xFFu);
    out[6] = (uint8_t)(len & 0xFFu);
    out[7] = (uint8_t)((len >> 8) & 0xFFu);
}

static void unpack_hdr(const uint8_t in[HID_IPC_HDR_LEN], uint8_t *version, uint8_t *type,
                       uint16_t *cid, uint16_t *flags, uint16_t *len) {
    if (version) *version = in[0];
    if (type) *type = in[1];
    if (cid) *cid = (uint16_t)in[2] | (uint16_t)((uint16_t)in[3] << 8);
    if (flags) *flags = (uint16_t)in[4] | (uint16_t)((uint16_t)in[5] << 8);
    if (len) *len = (uint16_t)in[6] | (uint16_t)((uint16_t)in[7] << 8);
}

static const switch_key_t *switch_find_exact(const char *name) {
    for (size_t i = 0; i < sizeof(s_switch_keys) / sizeof(s_switch_keys[0]); i++) {
        if (strcasecmp(s_switch_keys[i].name, name) == 0) return &s_switch_keys[i];
    }
    return NULL;
}

static const switch_key_t *switch_key_by_name(const char *name) {
    if (!name || !name[0]) return NULL;
    const switch_key_t *k = switch_find_exact(name);
    if (k) return k;
    for (size_t i = 0; i < sizeof(s_switch_aliases) / sizeof(s_switch_aliases[0]); i++) {
        if (strcasecmp(s_switch_aliases[i].alias, name) == 0) {
            return switch_find_exact(s_switch_aliases[i].name);
        }
    }
    return NULL;
}

/* Neutral 12-bit stick axes: X = 0x800, Y = 0x800 -> [0x00, 0x08, 0x80] */
static void write_neutral_sticks(uint8_t out[SWITCH_REPORT_LEN]) {
    out[7]  = 0x00u;
    out[8]  = 0x08u;
    out[9]  = 0x80u;
    out[10] = 0x00u;
    out[11] = 0x08u;
    out[12] = 0x80u;
}

static void fill_header(switch_state_t *st, uint8_t report_id, uint8_t out[SWITCH_REPORT_LEN]) {
    memset(out, 0, SWITCH_REPORT_LEN);
    out[0] = 0xa1u;
    out[1] = report_id;
    out[2] = st->timer++;
    out[3] = 0x90u; /* battery level full (0x80 | 0x10) | Pro Controller connection info (0x00) */
    out[4] = (uint8_t)(st->held_buttons[0] | st->tap_buttons[0] | st->macro_buttons[0]);
    out[5] = (uint8_t)(st->held_buttons[1] | st->tap_buttons[1] | st->macro_buttons[1]);
    out[6] = (uint8_t)(st->held_buttons[2] | st->tap_buttons[2] | st->macro_buttons[2]);
    write_neutral_sticks(out);
    out[13] = 0x00u; /* vibrator */
}

static void switch_state_init(switch_state_t *st, const uint8_t local_addr[6]) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->report_mode = 0x30u;
    if (local_addr) memcpy(st->local_addr, local_addr, 6);
}

static void switch_build_report_30(switch_state_t *st, uint8_t out[SWITCH_REPORT_LEN]) {
    fill_header(st, 0x30u, out);
    if (st->imu_enabled) {
        /* Resting 1g gravity along Z, zero gyro */
        static const uint8_t rest_imu[36] = {
            0x75, 0xfd, 0xfd, 0xff, 0x09, 0x10, 0x21, 0x00, 0xd5, 0xff, 0xe0, 0xff,
            0x72, 0xfd, 0xf9, 0xff, 0x0a, 0x10, 0x22, 0x00, 0xd5, 0xff, 0xe0, 0xff,
            0x76, 0xfd, 0xfc, 0xff, 0x09, 0x10, 0x23, 0x00, 0xd5, 0xff, 0xe0, 0xff,
        };
        memcpy(out + 14, rest_imu, sizeof(rest_imu));
    }
}

/* Factory SPI flash values for a standard Nintendo Switch Pro Controller */
static uint8_t spi_byte(uint32_t addr) {
    /* 0x6020..0x6037: 6-axis sensor calibration (zero offsets, default sensitivity) */
    static const uint8_t imu_cal[24] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x40, 0x00, 0x40, 0x00, 0x40,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x3b, 0x34, 0x3b, 0x34, 0x3b, 0x34,
    };
    /* 0x603D..0x604E: factory left & right stick calibration (neutral 2048) */
    static const uint8_t stick_cal[18] = {
        0xba, 0xf5, 0x62, 0x6f, 0xc8, 0x77, 0xed, 0x95, 0x5b, /* L stick */
        0x16, 0xd8, 0x7d, 0xf2, 0xb5, 0x5f, 0x86, 0x65, 0x5e, /* R stick */
    };
    /* 0x6050..0x605B: Pro Controller colors (charcoal body, light buttons, dark grips) */
    static const uint8_t colors[12] = {
        0x32, 0x32, 0x32, /* body */
        0xe6, 0xe6, 0xe6, /* buttons */
        0x32, 0x32, 0x32, /* left grip */
        0x32, 0x32, 0x32, /* right grip */
    };
    /* 0x6080..0x6085: 6-axis horizontal offsets */
    static const uint8_t six_axis[6] = { 0x50, 0xfd, 0x00, 0x00, 0xc6, 0x0f };
    /* 0x6086..0x6097 & 0x6098..0x60A9: stick parameters (15% Pro Controller deadzone) */
    static const uint8_t stick_params[18] = {
        0x0f, 0x30, 0x61, 0x96, 0x30, 0xf3, 0xd4, 0x14, 0x54,
        0x41, 0x15, 0x54, 0xc7, 0x79, 0x9c, 0x33, 0x36, 0x63,
    };

    if (addr >= 0x6020u && addr < 0x6020u + sizeof(imu_cal)) return imu_cal[addr - 0x6020u];
    if (addr >= 0x603du && addr < 0x603du + sizeof(stick_cal)) return stick_cal[addr - 0x603du];
    if (addr >= 0x6050u && addr < 0x6050u + sizeof(colors)) return colors[addr - 0x6050u];
    if (addr >= 0x6080u && addr < 0x6080u + sizeof(six_axis)) return six_axis[addr - 0x6080u];
    if (addr >= 0x6086u && addr < 0x6086u + sizeof(stick_params)) return stick_params[addr - 0x6086u];
    if (addr >= 0x6098u && addr < 0x6098u + sizeof(stick_params)) return stick_params[addr - 0x6098u];
    /* 0x6000 serial, 0x8010 user calibration, everything else: 0xFF (unprogrammed) */
    return 0xffu;
}

static bool switch_handle_output(switch_state_t *st, const uint8_t *pkt, size_t len,
                                 uint8_t reply_out[SWITCH_REPORT_LEN]) {
    if (!st || !pkt || !reply_out || len < 2 || pkt[0] != 0xa2u) return false;
    uint8_t report_id = pkt[1];
    /* 0x10 is rumble-only; 0x01 carries timer (2) + rumble (3..10) + subcommand (11) + args (12..) */
    if (report_id != 0x01u || len < 12) return false;

    uint8_t subcmd = pkt[11];
    const uint8_t *args = pkt + 12;
    size_t args_len = len - 12;

    fill_header(st, 0x21u, reply_out);
    reply_out[14] = 0x80u; /* default simple ACK */
    reply_out[15] = subcmd;

    switch (subcmd) {
        case 0x01u: /* Bluetooth manual pairing */
            reply_out[14] = 0x81u;
            reply_out[16] = 0x03u; /* pairing step complete */
            break;

        case 0x02u: /* Request device info */
            st->device_info_seen = true;
            reply_out[14] = 0x82u;
            reply_out[16] = 0x03u; /* firmware 3.8B */
            reply_out[17] = 0x8bu;
            reply_out[18] = 0x03u; /* Pro Controller */
            reply_out[19] = 0x02u; /* unknown, always 2 */
            memcpy(reply_out + 20, st->local_addr, 6);
            reply_out[26] = 0x01u; /* unknown, always 1 */
            reply_out[27] = 0x01u; /* use SPI colors */
            break;

        case 0x03u: /* Set input report mode */
            if (args_len >= 1) st->report_mode = args[0];
            reply_out[14] = 0x80u;
            break;

        case 0x04u: /* Trigger buttons elapsed time */
            reply_out[14] = 0x83u;
            break;

        case 0x08u: /* Set shipment low power state */
            reply_out[14] = 0x80u;
            break;

        case 0x10u: { /* SPI flash read */
            if (args_len < 5) {
                reply_out[14] = 0x80u;
                break;
            }
            uint32_t addr = (uint32_t)args[0] |
                            ((uint32_t)args[1] << 8) |
                            ((uint32_t)args[2] << 16) |
                            ((uint32_t)args[3] << 24);
            uint8_t rlen = args[4];
            if (rlen > 0x1du) rlen = 0x1du; /* fits inside bytes 21..49 */
            reply_out[14] = 0x90u;
            reply_out[16] = args[0];
            reply_out[17] = args[1];
            reply_out[18] = args[2];
            reply_out[19] = args[3];
            reply_out[20] = rlen;
            for (uint8_t i = 0; i < rlen; i++) {
                reply_out[21 + i] = spi_byte(addr + i);
            }
            break;
        }

        case 0x11u: /* SPI flash write (accept without storing) */
            reply_out[14] = 0x80u;
            break;

        case 0x21u: { /* Set NFC/IR MCU config (CRC-8 poly 0x07 over bytes 16..48) */
            reply_out[14] = 0xa0u;
            reply_out[16] = 0x01u; /* MCU state reply */
            reply_out[20] = 0x01u; /* FW major */
            reply_out[22] = 0x04u; /* FW minor */
            reply_out[24] = 0x01u; /* state: stand-by */
            uint8_t crc = 0;
            for (int i = 16; i < 49; i++) {
                crc ^= reply_out[i];
                for (int b = 0; b < 8; b++) {
                    crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
                }
            }
            reply_out[49] = crc;
            break;
        }

        case 0x22u: /* Set NFC/IR MCU state */
            reply_out[14] = 0x80u;
            break;

        case 0x30u: /* Set player lights */
            if (args_len >= 1) st->player_leds = args[0];
            reply_out[14] = 0x80u;
            break;

        case 0x38u: /* Set HOME light */
            reply_out[14] = 0x80u;
            break;

        case 0x40u: /* Enable IMU */
            if (args_len >= 1) st->imu_enabled = (args[0] != 0);
            reply_out[14] = 0x80u;
            break;

        case 0x48u: /* Enable vibration */
            if (args_len >= 1) st->rumble_enabled = (args[0] != 0);
            reply_out[14] = 0x80u;
            break;

        case 0x50u: /* Get regulated voltage */
            reply_out[14] = 0xd0u;
            reply_out[16] = 0x00u;
            reply_out[17] = 0x10u; /* ~4.0V */
            break;

        default: /* Acknowledge unknown subcommands cleanly so handshake never stalls */
            reply_out[14] = 0x80u;
            break;
    }

    return true;
}

/* ---- Link & client management ---- */

static switch_link_t *find_link(int client_fd, uint16_t cid) {
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].client_fd == client_fd && s_links[i].cid == cid) {
            return &s_links[i];
        }
    }
    return NULL;
}

static switch_link_t *alloc_link(int client_fd, uint16_t cid) {
    switch_link_t *lk = find_link(client_fd, cid);
    if (lk) return lk;
    for (int i = 0; i < MAX_LINKS; i++) {
        if (!s_links[i].used) {
            memset(&s_links[i], 0, sizeof(s_links[i]));
            s_links[i].used = true;
            s_links[i].client_fd = client_fd;
            s_links[i].cid = cid;
            return &s_links[i];
        }
    }
    return NULL;
}

static void free_link(switch_link_t *lk) {
    if (!lk) return;
    memset(lk, 0, sizeof(*lk));
}

static void drop_client(int idx) {
    if (idx < 0 || idx >= MAX_CLIENTS || s_clients[idx] < 0) return;
    int fd = s_clients[idx];
    s_clients[idx] = -1;
    close(fd);
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].client_fd == fd) {
            free_link(&s_links[i]);
        }
    }
}

static int find_client_idx(int fd) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (s_clients[i] == fd) return i;
    }
    return -1;
}

/* Send one 0x10 INPUT_REPORT frame. Returns false if the client socket died. */
static bool send_input_report(int client_fd, uint16_t cid, const uint8_t report[SWITCH_REPORT_LEN]) {
    uint8_t frame[HID_IPC_HDR_LEN + SWITCH_REPORT_LEN];
    pack_hdr(frame, HID_IPC_VERSION, HID_MSG_INPUT_REPORT, cid, 0u, (uint16_t)SWITCH_REPORT_LEN);
    memcpy(frame + HID_IPC_HDR_LEN, report, SWITCH_REPORT_LEN);
    int sflags = 0;
#ifdef MSG_DONTWAIT
    sflags |= MSG_DONTWAIT;
#endif
#ifdef MSG_NOSIGNAL
    sflags |= MSG_NOSIGNAL;
#endif
    ssize_t n = send(client_fd, frame, sizeof(frame), sflags);
    if (n == (ssize_t)sizeof(frame)) return true;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        /* Transient backpressure: skip this tick without dropping the client */
        return true;
    }
    int cidx = find_client_idx(client_fd);
    if (cidx >= 0) drop_client(cidx);
    return false;
}

static bool send_state_30(switch_link_t *lk) {
    uint8_t rep[SWITCH_REPORT_LEN];
    switch_build_report_30(&lk->st, rep);
    return send_input_report(lk->client_fd, lk->cid, rep);
}

static void stop_sleep_macro(switch_link_t *lk) {
    lk->sleep_step = 0;
    lk->sleep_next_ms = 0;
    memset(lk->st.macro_buttons, 0, sizeof(lk->st.macro_buttons));
}

static void handle_command(switch_link_t *lk, uint8_t action, const char *key_name, uint64_t now) {
    if (!lk || !key_name || !key_name[0]) return;

    if (strcasecmp(key_name, "Sleep") == 0 || strcasecmp(key_name, "PowerOff") == 0) {
        if (action == HID_ACTION_RELEASE) return;
        stop_sleep_macro(lk);
        memset(lk->st.held_buttons, 0, sizeof(lk->st.held_buttons));
        memset(lk->st.tap_buttons, 0, sizeof(lk->st.tap_buttons));
        lk->tap_active = false;
        const switch_key_t *home = switch_find_exact("Home");
        if (home) lk->st.macro_buttons[home->byte] |= home->mask;
        lk->sleep_step = 1;
        lk->sleep_next_ms = now + SWITCH_SLEEP_HOLD_HOME_MS;
        send_state_30(lk);
        return;
    }

    if (strcasecmp(key_name, "LR") == 0 || strcasecmp(key_name, "L+R") == 0) {
        const switch_key_t *kl = switch_find_exact("L");
        const switch_key_t *kr = switch_find_exact("R");
        if (!kl || !kr) return;
        if (action == HID_ACTION_RELEASE) {
            lk->st.held_buttons[kl->byte] &= (uint8_t)~kl->mask;
            lk->st.held_buttons[kr->byte] &= (uint8_t)~kr->mask;
            lk->st.tap_buttons[kl->byte]  &= (uint8_t)~kl->mask;
            lk->st.tap_buttons[kr->byte]  &= (uint8_t)~kr->mask;
            if ((lk->st.tap_buttons[0] | lk->st.tap_buttons[1] | lk->st.tap_buttons[2]) == 0) {
                lk->tap_active = false;
            }
            send_state_30(lk);
            return;
        }
        stop_sleep_macro(lk);
        if (action == HID_ACTION_PRESS) {
            lk->st.held_buttons[kl->byte] |= kl->mask;
            lk->st.held_buttons[kr->byte] |= kr->mask;
        } else {
            memset(lk->st.tap_buttons, 0, sizeof(lk->st.tap_buttons));
            lk->st.tap_buttons[kl->byte] |= kl->mask;
            lk->st.tap_buttons[kr->byte] |= kr->mask;
            lk->tap_active = true;
            lk->tap_release_ms = now + SWITCH_LR_TAP_HOLD_MS;
        }
        send_state_30(lk);
        return;
    }

    const switch_key_t *k = switch_key_by_name(key_name);
    if (!k) return;

    if (action == HID_ACTION_RELEASE) {
        lk->st.held_buttons[k->byte] &= (uint8_t)~k->mask;
        lk->st.tap_buttons[k->byte]  &= (uint8_t)~k->mask;
        if ((lk->st.tap_buttons[0] | lk->st.tap_buttons[1] | lk->st.tap_buttons[2]) == 0) {
            lk->tap_active = false;
        }
        send_state_30(lk);
        return;
    }

    stop_sleep_macro(lk);
    if (action == HID_ACTION_PRESS) {
        lk->st.held_buttons[k->byte] |= k->mask;
    } else {
        lk->st.tap_buttons[k->byte] |= k->mask;
        lk->tap_active = true;
        lk->tap_release_ms = now + SWITCH_TAP_HOLD_MS;
    }
    send_state_30(lk);
}

static void handle_ipc_packet(int client_fd, const uint8_t *buf, size_t n, uint64_t now) {
    if (!buf || n < HID_IPC_HDR_LEN) return;
    uint8_t ver = 0, type = 0;
    uint16_t cid = 0, flags = 0, len = 0;
    unpack_hdr(buf, &ver, &type, &cid, &flags, &len);
    (void)flags;
    if (ver != HID_IPC_VERSION) return;
    if (n != (size_t)HID_IPC_HDR_LEN + (size_t)len) return;
    if (len > HID_IPC_MAX_PAYLOAD || cid == 0) return;

    const uint8_t *payload = buf + HID_IPC_HDR_LEN;

    switch (type) {
        case HID_MSG_CONNECTED: {
            if (len != 12) return;
            switch_link_t *lk = alloc_link(client_fd, cid);
            if (!lk) return;
            switch_state_init(&lk->st, payload + 6);
            lk->tap_active = false;
            lk->tap_release_ms = 0;
            lk->sleep_step = 0;
            lk->sleep_next_ms = 0;
            lk->next_report_ms = now + SWITCH_REPORT_INTERVAL_MS;
            break;
        }

        case HID_MSG_DISCONNECTED: {
            if (len != 0) return;
            switch_link_t *lk = find_link(client_fd, cid);
            if (lk) free_link(lk);
            break;
        }

        case HID_MSG_OUTPUT_REPORT: {
            if (len < 2) return;
            switch_link_t *lk = find_link(client_fd, cid);
            if (!lk) return;
            uint8_t reply[SWITCH_REPORT_LEN];
            if (switch_handle_output(&lk->st, payload, len, reply)) {
                send_input_report(client_fd, cid, reply);
            }
            break;
        }

        case HID_MSG_COMMAND: {
            if (len < 2) return;
            switch_link_t *lk = find_link(client_fd, cid);
            if (!lk) return;
            uint8_t action = payload[0];
            if (action > HID_ACTION_RELEASE) return;
            size_t klen = (size_t)(len - 1);
            if (klen == 0 || klen >= 32) return;
            char key_name[32];
            memcpy(key_name, payload + 1, klen);
            key_name[klen] = '\0';
            handle_command(lk, action, key_name, now);
            break;
        }

        default:
            /* Unknown or reserved opcodes (0x04, 0x11) ignored */
            break;
    }
}

static void tick_timers(uint64_t now) {
    for (int i = 0; i < MAX_LINKS; i++) {
        switch_link_t *lk = &s_links[i];
        if (!lk->used) continue;

        bool sent_now = false;

        /* 1. Tap release deadline */
        if (lk->tap_active && now >= lk->tap_release_ms) {
            memset(lk->st.tap_buttons, 0, sizeof(lk->st.tap_buttons));
            lk->tap_active = false;
            if (!send_state_30(lk)) continue; /* client dropped */
            sent_now = true;
        }

        /* 2. Sleep macro state machine */
        if (lk->used && lk->sleep_step != 0 && now >= lk->sleep_next_ms) {
            if (lk->sleep_step == 1) {
                /* Release Home; wait for Quick Menu with Sleep Mode focused */
                memset(lk->st.macro_buttons, 0, sizeof(lk->st.macro_buttons));
                lk->sleep_step = 2;
                lk->sleep_next_ms = now + SWITCH_SLEEP_WAIT_MENU_MS;
            } else if (lk->sleep_step == 2) {
                /* Press A to confirm Sleep Mode */
                const switch_key_t *ka = switch_find_exact("A");
                if (ka) lk->st.macro_buttons[ka->byte] |= ka->mask;
                lk->sleep_step = 3;
                lk->sleep_next_ms = now + SWITCH_SLEEP_TAP_A_MS;
            } else {
                /* Release A and finish */
                stop_sleep_macro(lk);
            }
            if (!send_state_30(lk)) continue;
            sent_now = true;
        }

        /* 3. Periodic 0x30 input report stream */
        if (lk->used && now >= lk->next_report_ms) {
            uint32_t interval = lk->st.device_info_seen
                                    ? SWITCH_REPORT_INTERVAL_MS
                                    : SWITCH_HANDSHAKE_INTERVAL_MS;
            if (now >= lk->next_report_ms + interval * 4u) {
                lk->next_report_ms = now + interval;
            } else {
                lk->next_report_ms += interval;
            }
            if (!sent_now) {
                send_state_30(lk);
            }
        }
    }
}

static int compute_poll_timeout_ms(uint64_t now) {
    uint64_t best = 0;
    bool have = false;
    for (int i = 0; i < MAX_LINKS; i++) {
        const switch_link_t *lk = &s_links[i];
        if (!lk->used) continue;
        uint64_t d = lk->next_report_ms;
        if (!have || d < best) { best = d; have = true; }
        if (lk->tap_active && lk->tap_release_ms < best) best = lk->tap_release_ms;
        if (lk->sleep_step != 0 && lk->sleep_next_ms < best) best = lk->sleep_next_ms;
    }
    if (!have) return 1000;
    if (best <= now) return 0;
    uint64_t diff = best - now;
    if (diff > 1000u) diff = 1000u;
    return (int)diff;
}

#ifndef SWITCH_PRO_NO_MAIN

static int set_nonblock_cloexec(int fd) {
    int fdf = fcntl(fd, F_GETFD);
    if (fdf >= 0) (void)fcntl(fd, F_SETFD, fdf | FD_CLOEXEC);
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    return 0;
}

int main(int argc, char **argv) {
    const char *sock_path = getenv("HARMONY_HID_SOCKET");
    if (!sock_path || !sock_path[0]) {
        sock_path = (argc > 1 && argv[1] && argv[1][0]) ? argv[1] : DEFAULT_HID_SOCK;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    for (int i = 0; i < MAX_CLIENTS; i++) s_clients[i] = -1;
    memset(s_links, 0, sizeof(s_links));

    int lfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (lfd < 0) {
        fprintf(stderr, "switch_pro: socket(AF_UNIX, SOCK_SEQPACKET) failed: %s\n", strerror(errno));
        return 1;
    }
    set_nonblock_cloexec(lfd);

    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(sun.sun_path)) {
        fprintf(stderr, "switch_pro: socket path too long: %s\n", sock_path);
        close(lfd);
        return 1;
    }
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);

    unlink(sock_path);
    if (bind(lfd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        fprintf(stderr, "switch_pro: bind(%s) failed: %s\n", sock_path, strerror(errno));
        close(lfd);
        return 1;
    }
    if (listen(lfd, MAX_CLIENTS) != 0) {
        fprintf(stderr, "switch_pro: listen(%s) failed: %s\n", sock_path, strerror(errno));
        close(lfd);
        unlink(sock_path);
        return 1;
    }

    while (s_running) {
        struct pollfd pfds[1 + MAX_CLIENTS];
        int pmap[1 + MAX_CLIENTS];
        nfds_t nfds = 0;

        pfds[nfds].fd = lfd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        pmap[nfds] = -1;
        nfds++;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (s_clients[i] < 0) continue;
            pfds[nfds].fd = s_clients[i];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            pmap[nfds] = i;
            nfds++;
        }

        int timeout = compute_poll_timeout_ms(now_ms());
        int prc = poll(pfds, nfds, timeout);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        uint64_t now = now_ms();

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = accept(lfd, NULL, NULL);
                if (cfd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                    break;
                }
                set_nonblock_cloexec(cfd);
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (s_clients[i] < 0) { slot = i; break; }
                }
                if (slot < 0) {
                    close(cfd);
                } else {
                    s_clients[slot] = cfd;
                }
            }
        }

        for (nfds_t p = 1; p < nfds; p++) {
            int cidx = pmap[p];
            if (cidx < 0 || s_clients[cidx] < 0) continue;
            short rev = pfds[p].revents;
            if (!(rev & (POLLIN | POLLHUP | POLLERR))) continue;

            uint8_t buf[HID_IPC_HDR_LEN + HID_IPC_MAX_PAYLOAD + 16];
            int rflags = 0;
#ifdef MSG_DONTWAIT
            rflags |= MSG_DONTWAIT;
#endif
            for (int batch = 0; batch < 32 && s_clients[cidx] >= 0; batch++) {
                ssize_t n = recv(s_clients[cidx], buf, sizeof(buf), rflags);
                if (n == 0) {
                    drop_client(cidx);
                    break;
                }
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    drop_client(cidx);
                    break;
                }
                handle_ipc_packet(s_clients[cidx], buf, (size_t)n, now);
            }
            if (s_clients[cidx] >= 0 && (rev & (POLLHUP | POLLERR))) {
                drop_client(cidx);
            }
        }

        tick_timers(now_ms());
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (s_clients[i] >= 0) drop_client(i);
    }
    close(lfd);
    unlink(sock_path);
    return 0;
}

#endif /* SWITCH_PRO_NO_MAIN */
