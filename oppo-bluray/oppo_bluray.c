/* OPPO Digital (BDP-83, BDP-93/95, BDP-103/105, UDP-203/205) and Magnetar
 * (UDP800/UDP900) Blu-ray IP control plugin for Harmony-NG.
 *
 * Protocol: ASCII commands over persistent TCP (`#<CODE>\r`), replies `@...` (`\r`/`\n`).
 * Default ports: 23 (UDP-20X), 48360 (BDP-9X/10X), 19999 (BDP-83), 8102 (Magnetar). */
#include "plugin.h"
#include <ctype.h>
#include <netdb.h>
#include <netinet/tcp.h>

#define ID "oppo-bluray"
#define CONNECT_TIMEOUT_MS 2000
#define INITIAL_SETTLE_MS 150
#define KEEPALIVE_INTERVAL_MS 15000

typedef struct {
    const char *name;
    const char *code;
} oppo_cmd_t;

static const oppo_cmd_t COMMANDS[] = {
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
    {"DirectionUp",    "NUP"},
    {"DirectionDown",  "NDN"},
    {"DirectionLeft",  "NLT"},
    {"DirectionRight", "NRT"},
    {"Select",         "SEL"},
    {"Return",         "RET"},
    {"Info",           "OSD"},
    {"Subtitle",       "SUB"},
    {"Audio",          "AUD"},
    {"Source",         "SRC"},
    {"Resolution",     "HDM"},
    {"HDR",            "HDR"},
    {"PureAudio",      "PUR"},
    {"Dimmer",         "DIM"},
    {"Setup",          "SET"},
    {"Red",            "RED"},
    {"Green",          "GRN"},
    {"Blue",           "BLU"},
    {"Yellow",         "YEL"},
    {"VolumeUp",       "VUP"},
    {"VolumeDown",     "VDN"},
    {"Mute",           "MUT"},
    {"Number0",        "NU0"},
    {"Number1",        "NU1"},
    {"Number2",        "NU2"},
    {"Number3",        "NU3"},
    {"Number4",        "NU4"},
    {"Number5",        "NU5"},
    {"Number6",        "NU6"},
    {"Number7",        "NU7"},
    {"Number8",        "NU8"},
    {"Number9",        "NU9"}
};

#define COMMAND_COUNT (sizeof(COMMANDS) / sizeof(COMMANDS[0]))

static char s_host[128];
static int s_port = 23;
static int s_tcp_fd = -1;
static uint64_t s_last_activity_ms;

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static const char *lookup_code(const char *cmd) {
    if (!cmd || !cmd[0]) return NULL;
    for (size_t i = 0; i < COMMAND_COUNT; i++) {
        if (plg_streq(cmd, COMMANDS[i].name)) return COMMANDS[i].code;
    }
    if (strlen(cmd) == 3 && isupper((unsigned char)cmd[0]) &&
        isupper((unsigned char)cmd[1]) && isalnum((unsigned char)cmd[2])) {
        return cmd;
    }
    return NULL;
}

static int repeats(const char *cmd) {
    return plg_streq(cmd, "DirectionUp") || plg_streq(cmd, "DirectionDown") ||
           plg_streq(cmd, "DirectionLeft") || plg_streq(cmd, "DirectionRight") ||
           plg_streq(cmd, "VolumeUp") || plg_streq(cmd, "VolumeDown") ||
           plg_streq(cmd, "FastForward") || plg_streq(cmd, "Rewind");
}

static void tcp_close(void) {
    if (s_tcp_fd >= 0) {
        close(s_tcp_fd);
        s_tcp_fd = -1;
    }
}

static int tcp_ensure(void) {
    if (!s_host[0]) return -1;
    if (s_port <= 0) s_port = 23;

    if (s_tcp_fd >= 0) {
        struct pollfd pfd;
        pfd.fd = s_tcp_fd;
        pfd.events = POLLIN | POLLERR | POLLHUP;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 0);
        if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            tcp_close();
        } else if (rc > 0 && (pfd.revents & POLLIN)) {
            char probe;
            ssize_t r = recv(s_tcp_fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                tcp_close();
            }
        }
    }

    if (s_tcp_fd >= 0) return 0;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", s_port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(s_host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            fcntl(fd, F_SETFL, flags);
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, CONNECT_TIMEOUT_MS) > 0 && (pfd.revents & POLLOUT)) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    fcntl(fd, F_SETFL, flags);
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) return -1;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    s_tcp_fd = fd;
    s_last_activity_ms = plg_mono_ms();
    sleep_ms(INITIAL_SETTLE_MS);
    return 0;
}

static void tcp_drain(void) {
    if (s_tcp_fd < 0) return;
    char buf[256];
    for (;;) {
        ssize_t r = recv(s_tcp_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (r == 0) {
            tcp_close();
            return;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            tcp_close();
            return;
        }
        s_last_activity_ms = plg_mono_ms();
    }
}

static int tcp_send_cmd(const char *code) {
    char wire[32];
    int n = snprintf(wire, sizeof(wire), "#%s\r", code);
    if (n <= 0 || (size_t)n >= sizeof(wire)) return -1;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (tcp_ensure() != 0) return -1;
        tcp_drain();
        if (s_tcp_fd < 0 && tcp_ensure() != 0) return -1;

        size_t sent = 0;
        int failed = 0;
        while (sent < (size_t)n) {
            ssize_t w = send(s_tcp_fd, wire + sent, (size_t)n - sent, MSG_NOSIGNAL);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                failed = 1;
                break;
            }
            sent += (size_t)w;
        }
        if (!failed && sent == (size_t)n) {
            s_last_activity_ms = plg_mono_ms();
            return 0;
        }
        tcp_close();
    }
    return -1;
}

static void handle(const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale || !m.command[0]) return;

    char host[128] = {0};
    if (m.host[0]) {
        snprintf(host, sizeof(host), "%s", m.host);
    } else {
        plg_json_str(buf, "ip_address", host, sizeof(host));
    }
    if (!host[0]) return;

    int port = (int)plg_json_int(buf, "port", 23);
    if (port <= 0) port = 23;

    if (strcmp(s_host, host) != 0 || s_port != port) {
        snprintf(s_host, sizeof(s_host), "%s", host);
        s_port = port;
        tcp_close();
    }

    if (m.is_release || (m.is_repeat && !repeats(m.command))) return;
    if (!repeats(m.command) && !plg_once(&m)) return;

    const char *code = lookup_code(m.command);
    if (!code) {
        printf("[-] " ID ": unknown command %s\n", m.command);
        return;
    }

    if (tcp_send_cmd(code) != 0) {
        printf("[-] " ID ": failed to send #%s to %s:%d\n", code, s_host, s_port);
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;

    char buf[4096];
    while (plg_running) {
        int r = plg_recv(fd, buf, sizeof(buf), 1000);
        if (r < 0) break;
        if (r > 0) handle(buf);
        tcp_drain();
        if (s_tcp_fd >= 0 && plg_mono_ms() - s_last_activity_ms >= KEEPALIVE_INTERVAL_MS) {
            tcp_send_cmd("QPW");
        }
    }

    tcp_close();
    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
