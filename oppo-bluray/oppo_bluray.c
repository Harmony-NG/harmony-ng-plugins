/* OPPO Digital & Magnetar Blu-ray Disc Player TCP/IP Control Plugin for Harmony-NG
 *
 * Supported families:
 *   - OPPO UDP-203 / UDP-205                  (TCP port 23,    "#<CODE>\r")
 *   - OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95 (TCP port 48360, "REMOTE <CODE>")
 *   - OPPO BDP-83 / BDP-83SE                   (TCP port 19999, "REMOTE <CODE>")
 *   - Magnetar UDP800 / UDP900                 (TCP port 8102,  "#<CODE>\r\n" + Wake-on-LAN)
 */
#include "plugin.h"
#include "events.h"
#include "wol.h"
#include <ctype.h>

#define ID "oppo-bluray"
#define DEFAULT_PORT 23
#define TCP_CONNECT_TIMEOUT_MS 2000
#define INITIAL_SETTLE_MS 150
#define ANSWER_MS 500
#define CONNECT_BACKOFF_MS 2000
#define WOL_RETRY_INTERVAL_MS 1000
#define WOL_RETRY_MAX_MS 60000

#ifndef KEEPALIVE_INTERVAL_MS
#define KEEPALIVE_INTERVAL_MS 15000
#endif

typedef struct {
    const char *name;
    const char *code;
} CmdEntry;

static const CmdEntry kCommands[] = {
    {"PowerOn", "PON"},
    {"PowerOff", "POF"},
    {"PowerToggle", "POW"},
    {"Play", "PLA"},
    {"Pause", "PAU"},
    {"Stop", "STP"},
    {"Next", "NXT"},
    {"Previous", "PRE"},
    {"FastForward", "FWD"},
    {"Rewind", "REV"},
    {"Eject", "EJT"},
    {"Home", "HOM"},
    {"TopMenu", "TTL"},
    {"PopUpMenu", "MNU"},
    {"Return", "RET"},
    {"DirectionUp", "NUP"},
    {"DirectionDown", "NDN"},
    {"DirectionLeft", "NLT"},
    {"DirectionRight", "NRT"},
    {"Select", "SEL"},
    {"Info", "OSD"},
    {"Audio", "AUD"},
    {"Subtitle", "SUB"},
    {"Setup", "SET"},
    {"VolumeUp", "VUP"},
    {"VolumeDown", "VDN"},
    {"Mute", "MUT"},
    {"Input", "INP"},
    {"Resolution", "HDM"},
    {"HDR", "HDR"},
    {"Dimmer", "DIM"},
    {"PureAudio", "PUR"},
    {"Red", "RED"},
    {"Green", "GRN"},
    {"Yellow", "YLW"},
    {"Blue", "BLU"},
    {"Number0", "NU0"},
    {"Number1", "NU1"},
    {"Number2", "NU2"},
    {"Number3", "NU3"},
    {"Number4", "NU4"},
    {"Number5", "NU5"},
    {"Number6", "NU6"},
    {"Number7", "NU7"},
    {"Number8", "NU8"},
    {"Number9", "NU9"},
};

static const char *s_data;
static int s_tcp_fd = -1;
static char s_host[128];
static int s_port;
static uint64_t s_last_tx_ms;

static char s_fail_host[128];
static int s_fail_port;
static uint64_t s_fail_until_ms;

static int s_wol_pending;
static char s_wol_host[128];
static int s_wol_port;
static uint64_t s_wol_next_ms;
static uint64_t s_wol_end_ms;

static const char *lookup_code(const char *cmd, char raw_buf[4]) {
    size_t count = sizeof(kCommands) / sizeof(kCommands[0]);
    for (size_t i = 0; i < count; i++) {
        if (plg_streq(cmd, kCommands[i].name)) return kCommands[i].code;
    }
    if (strlen(cmd) == 3 &&
        isupper((unsigned char)cmd[0]) &&
        isupper((unsigned char)cmd[1]) &&
        isupper((unsigned char)cmd[2])) {
        raw_buf[0] = cmd[0];
        raw_buf[1] = cmd[1];
        raw_buf[2] = cmd[2];
        raw_buf[3] = '\0';
        return raw_buf;
    }
    return NULL;
}

static int is_repeating(const char *cmd) {
    return plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown") ||
           plg_streq(cmd, "DirectionUp") || plg_streq(cmd, "DirectionDown") ||
           plg_streq(cmd, "DirectionLeft") || plg_streq(cmd, "DirectionRight") ||
           plg_streq(cmd, "FastForward") || plg_streq(cmd, "Rewind");
}

static int wire_format(char *out, size_t size, int port, const char *code) {
    if (port == 48360 || port == 19999) {
        return snprintf(out, size, "REMOTE %s", code);
    }
    return snprintf(out, size, port == 8102 ? "#%s\r\n" : "#%s\r", code);
}

static void tcp_close(void) {
    if (s_tcp_fd >= 0) {
        close(s_tcp_fd);
        s_tcp_fd = -1;
    }
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int tcp_drain_and_check_err(char *err_buf, size_t err_size) {
    if (s_tcp_fd < 0) return 0;
    char rx[512];
    int got_er = 0;
    for (;;) {
        ssize_t n = recv(s_tcp_fd, rx, sizeof(rx) - 1, MSG_DONTWAIT);
        if (n > 0) {
            rx[n] = '\0';
            if (strstr(rx, "@ER") != NULL) {
                got_er = 1;
                if (err_buf && err_size > 0) {
                    char *p = strstr(rx, "@ER");
                    size_t len = strcspn(p, "\r\n");
                    if (len >= err_size) len = err_size - 1;
                    memcpy(err_buf, p, len);
                    err_buf[len] = '\0';
                }
            }
            continue;
        }
        if (n == 0) {
            tcp_close();
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) tcp_close();
        break;
    }
    return got_er;
}

static int tcp_wait_answer(char *err_buf, size_t err_size) {
    if (s_tcp_fd < 0) return 0;
    struct pollfd pfd = { .fd = s_tcp_fd, .events = POLLIN };
    if (poll(&pfd, 1, ANSWER_MS) > 0) {
        return tcp_drain_and_check_err(err_buf, err_size);
    }
    return 0;
}

static int tcp_ensure_connected(const char *host, int port) {
    if (s_tcp_fd >= 0 && strcmp(s_host, host) == 0 && s_port == port) {
        tcp_drain_and_check_err(NULL, 0);
        if (s_tcp_fd >= 0) return 0;
    }
    tcp_close();
    int fd = plg_tcp_connect(host, port, TCP_CONNECT_TIMEOUT_MS);
    if (fd < 0) return -1;
    s_tcp_fd = fd;
    snprintf(s_host, sizeof(s_host), "%s", host);
    s_port = port;
    s_last_tx_ms = plg_mono_ms();
    if (s_data) wol_learn(s_data, host);
    sleep_ms(INITIAL_SETTLE_MS);
    tcp_drain_and_check_err(NULL, 0);
    return 0;
}

/* Returns:
 *   0  on success
 *  -1  on connection/socket failure (eligible for WoL retry on PowerOn)
 *  -2  when player connected and explicitly returned @ER (do not WoL-retry) */
static int tcp_send_cmd(const char *host, int port, const char *code, char *err_buf, size_t err_size) {
    if (tcp_ensure_connected(host, port) != 0) return -1;

    char wire[32];
    int len = wire_format(wire, sizeof(wire), port, code);
    if (len <= 0 || (size_t)len >= sizeof(wire)) return -1;

    if (plg_send_all(s_tcp_fd, wire, (size_t)len) != 0) {
        tcp_close();
        if (tcp_ensure_connected(host, port) != 0) return -1;
        if (plg_send_all(s_tcp_fd, wire, (size_t)len) != 0) {
            tcp_close();
            return -1;
        }
    }
    s_last_tx_ms = plg_mono_ms();
    if (tcp_wait_answer(err_buf, err_size)) {
        return -2;
    }
    return 0;
}

static void wol_retry_step(void) {
    uint64_t now = plg_mono_ms();
    if (now >= s_wol_end_ms) {
        s_wol_pending = 0;
        return;
    }
    char err[64] = "";
    int rc = tcp_send_cmd(s_wol_host, s_wol_port, "PON", err, sizeof(err));
    if (rc == 0) {
        printf("[+] " ID ": %s woke up and accepted PON\n", s_wol_host);
        s_wol_pending = 0;
        return;
    }
    if (rc == -2) {
        printf("[-] " ID ": %s rejected PON (%s), stopping wake retries\n", s_wol_host, err[0] ? err : "@ER");
        s_wol_pending = 0;
        return;
    }
    s_wol_next_ms = plg_mono_ms() + WOL_RETRY_INTERVAL_MS;
}

static void handle(int ipc_fd, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) return;

    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.host[0]) plg_json_str(buf, "ip_address", m.host, sizeof(m.host));

    int port = (int)plg_json_int(buf, "port", DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = DEFAULT_PORT;

    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        plg_reply(ipc_fd, &m, 0, "missing player IP address");
        return;
    }

    char raw_code[4];
    const char *code = lookup_code(m.command, raw_code);
    if (!code) {
        printf("[-] " ID ": unknown command '%s'\n", m.command);
        plg_reply(ipc_fd, &m, 0, "unknown command");
        return;
    }

    int is_power_on = strcmp(code, "PON") == 0;
    if (is_power_on) {
        if (!plg_once(&m)) return;
    } else {
        if (m.is_release || (m.is_repeat && !is_repeating(m.command))) return;
        if (strcmp(code, "POF") == 0 || strcmp(code, "POW") == 0) {
            s_wol_pending = 0;
        }
    }

    uint64_t now = plg_mono_ms();
    if (!is_power_on && s_fail_until_ms > now &&
        strcmp(s_fail_host, m.host) == 0 && s_fail_port == port) {
        plg_reply(ipc_fd, &m, 0, "player offline");
        return;
    }

    char err[64] = "";
    int rc = tcp_send_cmd(m.host, port, code, err, sizeof(err));
    if (rc == 0) {
        if (strcmp(s_fail_host, m.host) == 0 && s_fail_port == port) {
            s_fail_until_ms = 0;
        }
        plg_reply(ipc_fd, &m, 1, "");
        return;
    }

    if (rc == -2) {
        printf("[-] " ID ": %s:%d rejected %s (%s)\n", m.host, port, code, err[0] ? err : "@ER");
        plg_reply(ipc_fd, &m, 0, err[0] ? err : "player rejected command");
        return;
    }

    snprintf(s_fail_host, sizeof(s_fail_host), "%s", m.host);
    s_fail_port = port;
    s_fail_until_ms = plg_mono_ms() + CONNECT_BACKOFF_MS;

    if (is_power_on) {
        char mac[32];
        plg_json_str(buf, "mac", mac, sizeof(mac));
        wol_wake(s_data, m.host, mac, "", 0);
        s_wol_pending = 1;
        snprintf(s_wol_host, sizeof(s_wol_host), "%s", m.host);
        s_wol_port = port;
        uint64_t t = plg_mono_ms();
        s_wol_next_ms = t + WOL_RETRY_INTERVAL_MS;
        s_wol_end_ms = t + WOL_RETRY_MAX_MS;
        plg_reply(ipc_fd, &m, 1, "Wake-on-LAN sent");
        return;
    }

    plg_reply(ipc_fd, &m, 0, "connection failed");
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
            int rem = s_wol_next_ms > now ? (int)(s_wol_next_ms - now) : 0;
            if (rem < wait) wait = rem;
        }
        if (s_tcp_fd >= 0) {
            uint64_t next_ka = s_last_tx_ms + KEEPALIVE_INTERVAL_MS;
            int rem = next_ka > now ? (int)(next_ka - now) : 0;
            if (rem < wait) wait = rem;
        }

        int r = plg_recv(fd, buf, sizeof(buf), wait);
        if (r < 0) break;
        if (r > 0) handle(fd, buf);

        now = plg_mono_ms();
        if (s_wol_pending && now >= s_wol_next_ms) {
            wol_retry_step();
        }
        if (s_tcp_fd >= 0 && plg_mono_ms() >= s_last_tx_ms + KEEPALIVE_INTERVAL_MS) {
            char ka[16];
            int len = wire_format(ka, sizeof(ka), s_port, "QPW");
            if (len > 0 && plg_send_all(s_tcp_fd, ka, (size_t)len) == 0) {
                s_last_tx_ms = plg_mono_ms();
                tcp_drain_and_check_err(NULL, 0);
            } else {
                tcp_close();
            }
        }
    }

    tcp_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
