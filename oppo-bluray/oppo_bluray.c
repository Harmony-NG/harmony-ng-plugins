/* oppo_bluray.c - OPPO Digital & Magnetar Blu-ray TCP/IP Control Plugin for Harmony-NG
 *
 * Protocol formats by player family (selected by TCP port):
 *   - OPPO UDP-203 / UDP-205 (port 23):           #<CODE>\r
 *   - OPPO BDP-10X / BDP-9X (port 48360):         REMOTE <CODE>  (no line end)
 *   - OPPO BDP-83 / BDP-83SE (port 19999):        REMOTE <CODE>  (no line end)
 *   - Magnetar UDP800 / UDP900 (port 8102):       #<CODE>\r\n
 *
 * Waits up to ANSWER_MS (500 ms) for the player's response after sending each command,
 * maintains a single persistent TCP socket with 15 s #QPW keep-alive, supports
 * Wake-on-LAN (common/wol.h) + PON retry for Magnetar players, and reports status
 * back via plg_reply().
 */
#include "plugin.h"
#include "wol.h"

#include <ctype.h>

#define ID "oppo-bluray"
#define CONNECT_TIMEOUT_MS 2000
#define SETTLE_DELAY_MS 150
#define ANSWER_MS 500
#define CONNECT_BACKOFF_MS 2000
#define WOL_RETRY_WINDOW_MS 60000
#define WOL_RETRY_STEP_MS 1000

#ifndef KEEPALIVE_INTERVAL_MS
#define KEEPALIVE_INTERVAL_MS 15000
#endif

typedef struct {
    const char *name;
    const char *code;
} OppoCmd;

static const OppoCmd kCommands[] = {
    {"PowerOn",        "PON"},
    {"PowerOff",       "POF"},
    {"PowerToggle",    "POW"},
    {"Play",           "PLA"},
    {"Pause",          "PAU"},
    {"Stop",           "STP"},
    {"Next",           "NXT"},
    {"Previous",       "PRE"},
    {"FastForward",    "FWD"},
    {"Rewind",         "REV"},
    {"Eject",          "EJT"},
    {"Home",           "HOM"},
    {"TopMenu",        "TTL"},
    {"PopUpMenu",      "MNU"},
    {"Return",         "RET"},
    {"DirectionUp",    "NUP"},
    {"DirectionDown",  "NDN"},
    {"DirectionLeft",  "NLT"},
    {"DirectionRight", "NRT"},
    {"Select",         "SEL"},
    {"Info",           "OSD"},
    {"Audio",          "AUD"},
    {"Subtitle",       "SUB"},
    {"Setup",          "SET"},
    {"VolumeUp",       "VUP"},
    {"VolumeDown",     "VDN"},
    {"Mute",           "MUT"},
    {"Input",          "SRC"},
    {"Resolution",     "HDM"},
    {"HDR",            "HDR"},
    {"Dimmer",         "DIM"},
    {"PureAudio",      "PUR"},
    {"Red",            "RED"},
    {"Green",          "GRN"},
    {"Yellow",         "YLW"},
    {"Blue",           "BLU"},
    {"Number0",        "NU0"},
    {"Number1",        "NU1"},
    {"Number2",        "NU2"},
    {"Number3",        "NU3"},
    {"Number4",        "NU4"},
    {"Number5",        "NU5"},
    {"Number6",        "NU6"},
    {"Number7",        "NU7"},
    {"Number8",        "NU8"},
    {"Number9",        "NU9"},
};

static const char *s_data;
static int s_tcp_fd = -1;
static char s_host[64];
static int s_port = 0;
static uint64_t s_last_tx_ms = 0;
static uint64_t s_backoff_until_ms = 0;

/* Pending Wake-on-LAN PowerOn retry state (used for Magnetar players waking via WoL) */
static int s_wol_pending = 0;
static char s_wol_host[64];
static int s_wol_port = 0;
static uint64_t s_wol_until_ms = 0;
static uint64_t s_wol_next_ms = 0;

static void tcp_close(void) {
    if (s_tcp_fd >= 0) {
        close(s_tcp_fd);
        s_tcp_fd = -1;
    }
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct pollfd pfd = { .fd = -1, .events = 0 };
    poll(&pfd, 0, ms);
}

static int wire_format(char *out, size_t size, int port, const char *code) {
    if (port == 48360 || port == 19999) {
        return snprintf(out, size, "REMOTE %s", code);
    }
    return snprintf(out, size, port == 8102 ? "#%s\r\n" : "#%s\r", code);
}

static int tcp_drain(char *rx_out, size_t rx_size) {
    if (s_tcp_fd < 0) return 0;
    char tmp[256];
    size_t used = 0;
    if (rx_out && rx_size > 0) rx_out[0] = '\0';

    for (;;) {
        ssize_t n = recv(s_tcp_fd, tmp, sizeof(tmp) - 1, MSG_DONTWAIT);
        if (n > 0) {
            tmp[n] = '\0';
            if (rx_out && rx_size > 1 && used + 1 < rx_size) {
                size_t copy = (size_t)n;
                if (used + copy >= rx_size) copy = rx_size - 1 - used;
                memcpy(rx_out + used, tmp, copy);
                used += copy;
                rx_out[used] = '\0';
            }
            continue;
        }
        if (n == 0) {
            tcp_close();
            return -1;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        tcp_close();
        return -1;
    }
}

static int tcp_ensure(const char *host, int port) {
    if (s_tcp_fd >= 0) {
        if (strcmp(s_host, host) == 0 && s_port == port) {
            if (tcp_drain(NULL, 0) == 0) return 0;
        } else {
            tcp_close();
        }
    }

    int fd = plg_tcp_connect(host, port, CONNECT_TIMEOUT_MS);
    if (fd < 0) return -1;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    s_tcp_fd = fd;
    snprintf(s_host, sizeof(s_host), "%s", host);
    s_port = port;
    s_backoff_until_ms = 0;

    wol_learn(s_data, host);
    sleep_ms(SETTLE_DELAY_MS);
    return 0;
}

static int tcp_wait_answer(char *err_out, size_t err_size) {
    if (s_tcp_fd < 0) return 0;
    struct pollfd pfd = { .fd = s_tcp_fd, .events = POLLIN };
    if (poll(&pfd, 1, ANSWER_MS) > 0) {
        char rx[256];
        tcp_drain(rx, sizeof(rx));
        if (strstr(rx, "@ER") != NULL) {
            printf("[-] " ID ": player returned error: %s\n", rx);
            if (err_out && err_size > 0) {
                snprintf(err_out, err_size, "player returned error");
            }
            return -1;
        }
    }
    return 0;
}

static int tcp_send_cmd(const char *host, int port, const char *code, int wait_reply, char *err_out, size_t err_size) {
    char wire[32];
    int len = wire_format(wire, sizeof(wire), port, code);
    if (len <= 0 || (size_t)len >= sizeof(wire)) {
        if (err_out && err_size > 0) snprintf(err_out, err_size, "invalid command");
        return -1;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        if (tcp_ensure(host, port) != 0) {
            if (err_out && err_size > 0) snprintf(err_out, err_size, "connect failed");
            return -1;
        }
        if (plg_send_all(s_tcp_fd, wire, (size_t)len) == 0) {
            s_last_tx_ms = plg_mono_ms();
            if (wait_reply) {
                return tcp_wait_answer(err_out, err_size);
            }
            return 0;
        }
        tcp_close();
    }

    if (err_out && err_size > 0) snprintf(err_out, err_size, "send failed");
    return -1;
}

static const char *lookup_code(const char *cmd, char raw_buf[4]) {
    const char *p = strrchr(cmd, ':');
    if (p && p[1]) cmd = p + 1;

    for (size_t i = 0; i < sizeof(kCommands) / sizeof(kCommands[0]); i++) {
        if (plg_streq(cmd, kCommands[i].name)) return kCommands[i].code;
    }

    /* Allow arbitrary 3-character uppercase/digit OPPO/Magnetar protocol codes (e.g. ZOM, PUP, QPW) */
    if (strlen(cmd) == 3 &&
        isalnum((unsigned char)cmd[0]) &&
        isalnum((unsigned char)cmd[1]) &&
        isalnum((unsigned char)cmd[2])) {
        raw_buf[0] = (char)toupper((unsigned char)cmd[0]);
        raw_buf[1] = (char)toupper((unsigned char)cmd[1]);
        raw_buf[2] = (char)toupper((unsigned char)cmd[2]);
        raw_buf[3] = '\0';
        return raw_buf;
    }
    return NULL;
}

static int is_repeatable(const char *code) {
    return strcmp(code, "VUP") == 0 ||
           strcmp(code, "VDN") == 0 ||
           strcmp(code, "NUP") == 0 ||
           strcmp(code, "NDN") == 0 ||
           strcmp(code, "NLT") == 0 ||
           strcmp(code, "NRT") == 0 ||
           strcmp(code, "FWD") == 0 ||
           strcmp(code, "REV") == 0;
}

static void wol_retry_step(void) {
    uint64_t now = plg_mono_ms();
    if (now >= s_wol_until_ms) {
        s_wol_pending = 0;
        return;
    }
    if (tcp_send_cmd(s_wol_host, s_wol_port, "PON", 1, NULL, 0) == 0) {
        printf("[+] " ID ": %s woke up and accepted PON\n", s_wol_host);
        s_wol_pending = 0;
        return;
    }
    s_wol_next_ms = plg_mono_ms() + WOL_RETRY_STEP_MS;
}

static void handle(int ipc_fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);

    if (m.stale || !m.command[0]) return;

    char host[64];
    host[0] = '\0';
    if (m.host[0]) {
        snprintf(host, sizeof(host), "%s", m.host);
    } else {
        plg_json_str(buf, "ip_address", host, sizeof(host));
    }
    if (!host[0]) {
        plg_reply(ipc_fd, &m, 0, "missing host");
        return;
    }

    int port = (int)plg_json_int(buf, "port", 23);
    if (port <= 0 || port > 65535) port = 23;

    char raw_code[4];
    const char *code = lookup_code(m.command, raw_code);
    if (!code) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(ipc_fd, &m, 0, "unknown command");
        return;
    }

    int is_power_on = (strcmp(code, "PON") == 0);

    if (m.is_release) {
        plg_reply(ipc_fd, &m, 1, "");
        return;
    }
    if (m.is_repeat && !is_repeatable(code)) {
        plg_reply(ipc_fd, &m, 1, "");
        return;
    }
    if (!is_repeatable(code) && !plg_once(&m)) {
        plg_reply(ipc_fd, &m, 1, "");
        return;
    }

    if (!is_power_on && s_tcp_fd < 0 && s_backoff_until_ms > plg_mono_ms()) {
        plg_reply(ipc_fd, &m, 0, "player offline");
        return;
    }

    char err[64];
    err[0] = '\0';
    if (tcp_send_cmd(host, port, code, 1, err, sizeof(err)) == 0) {
        if (is_power_on) s_wol_pending = 0;
        plg_reply(ipc_fd, &m, 1, "");
        return;
    }

    if (is_power_on) {
        char mac[32];
        mac[0] = '\0';
        plg_json_str(buf, "mac", mac, sizeof(mac));
        if (wol_wake(s_data, host, mac, "", 0) == 0) {
            snprintf(s_wol_host, sizeof(s_wol_host), "%s", host);
            s_wol_port = port;
            s_wol_pending = 1;
            s_wol_until_ms = plg_mono_ms() + WOL_RETRY_WINDOW_MS;
            s_wol_next_ms = plg_mono_ms() + WOL_RETRY_STEP_MS;
            plg_reply(ipc_fd, &m, 1, "");
            return;
        }
    } else {
        s_backoff_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;
    }

    printf("[-] " ID ": failed to send %s (%s) to %s:%d: %s\n", m.command, code, host, port, err);
    plg_reply(ipc_fd, &m, 0, err[0] ? err : "send failed");
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;

    s_data = plg_data_dir(ID);

    char buf[4096];
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        int wait = 1000;

        if (s_wol_pending) {
            wait = s_wol_next_ms > now ? (int)(s_wol_next_ms - now) : 0;
        } else if (s_tcp_fd >= 0) {
            uint64_t due = s_last_tx_ms + (uint64_t)KEEPALIVE_INTERVAL_MS;
            int ka_wait = due > now ? (int)(due - now) : 0;
            if (ka_wait < wait) wait = ka_wait;
        }

        int r = plg_recv(fd, buf, sizeof(buf), wait);
        if (r < 0) break;
        if (r > 0) handle(fd, buf);

        now = plg_mono_ms();
        if (s_wol_pending && now >= s_wol_next_ms) {
            wol_retry_step();
        }

        now = plg_mono_ms();
        if (s_tcp_fd >= 0 && now >= s_last_tx_ms + (uint64_t)KEEPALIVE_INTERVAL_MS) {
            if (tcp_drain(NULL, 0) == 0 && s_tcp_fd >= 0) {
                char wire[16];
                int len = wire_format(wire, sizeof(wire), s_port, "QPW");
                if (len > 0 && plg_send_all(s_tcp_fd, wire, (size_t)len) == 0) {
                    s_last_tx_ms = plg_mono_ms();
                    tcp_wait_answer(NULL, 0);
                } else {
                    tcp_close();
                }
            }
        }
    }

    tcp_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
