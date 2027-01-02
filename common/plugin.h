/* Shared code of the Harmony-NG plugins: socket, datagram fields, status file, plain TCP and HTTP.
 * Header only: #include "plugin.h" (build_plugins.sh passes -I common). Every function is static,
 * so a plugin carries only what it calls (-ffunction-sections -Wl,--gc-sections).
 *
 * The plugins run on the Linux 6.18 Hub system (Harmony-NG 4, shared uClibc-ng): <ctype.h>,
 * threads and blocking waits work. One poll() loop per plugin is still the smallest design. */
#ifndef HNG_PLUGIN_H
#define HNG_PLUGIN_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>

#define PLG_FN static __attribute__((unused))

/* A held key with no repeat or release for this long is released by the plugin (a lost
 * release); the Hub's deadline for held IR keys is the same */
#define PLG_HOLD_DEADLINE_MS 600
/* A repeat that waited this long in the queue is dropped: replayed late, it overshoots */
#define PLG_STALE_REPEAT_MS 1000

static volatile int plg_running = 1;

PLG_FN void plg_on_signal(int sig) {
    (void)sig;
    plg_running = 0;
}

PLG_FN uint64_t plg_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

PLG_FN int plg_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Value of the first "key": in buf, as text (a string with its escapes undone, else the bare
 * token). Empty when the key is missing. The Hub's commands have unique keys, a "config" key
 * included, so the first match is the one meant (events: see events.h). */
PLG_FN void plg_json_str(const char *buf, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    char search[72];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(buf, search);
    if (!p) return;
    p += strlen(search);
    while (*p == ' ') p++;
    size_t i = 0;
    if (*p != '"') {
        while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && i + 1 < out_sz) {
            out[i++] = *p++;
        }
        out[i] = '\0';
        return;
    }
    p++;
    while (*p && *p != '"' && i + 1 < out_sz) {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'b') c = '\b';
            else if (e == 'f') c = '\f';
            else if (e == 'u') {
                unsigned int cp = 0;
                int k = 0;
                for (; k < 4 && plg_hex_nibble(p[k]) >= 0; k++) cp = cp * 16 + (unsigned)plg_hex_nibble(p[k]);
                p += k;
                if (cp < 0x80) c = (char)cp;
                else if (cp < 0x800 && i + 2 < out_sz) {
                    out[i++] = (char)(0xC0 | (cp >> 6));
                    c = (char)(0x80 | (cp & 0x3F));
                } else if (i + 3 < out_sz) {
                    out[i++] = (char)(0xE0 | (cp >> 12));
                    out[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    c = (char)(0x80 | (cp & 0x3F));
                } else {
                    break;
                }
            } else {
                c = e; /* \" \\ \/ */
            }
        }
        out[i++] = c;
    }
    out[i] = '\0';
}

PLG_FN long plg_json_int(const char *buf, const char *key, long dflt) {
    char v[32];
    plg_json_str(buf, key, v, sizeof(v));
    if (!v[0]) return dflt;
    char *end;
    long n = strtol(v, &end, 10);
    return end == v ? dflt : n;
}

/* s as the inside of a JSON string (quotes, backslashes and control characters escaped) */
PLG_FN void plg_json_escape(const char *s, char *out, size_t out_sz) {
    size_t i = 0;
    for (; *s && i + 7 < out_sz; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[i++] = '\\';
            out[i++] = (char)c;
        } else if (c < 0x20) {
            i += (size_t)snprintf(out + i, out_sz - i, "\\u%04x", c);
        } else {
            out[i++] = (char)c;
        }
    }
    out[i] = '\0';
}

PLG_FN int plg_streq(const char *a, const char *b) {
    return strcasecmp(a, b) == 0;
}

PLG_FN int plg_prefix(const char *s, const char *prefix) {
    return strncasecmp(s, prefix, strlen(prefix)) == 0;
}

/* The Hub's command datagram, the fields every plugin reads */
typedef struct {
    char id[32];      /* optional request id for reply datagram */
    char device_id[64];
    char command[512];
    char action[24];  /* tap, press, repeat, release; start_pair, finish_pair for pairing */
    char host[64];    /* config "host" (or "ip_address") */
    long value;
    int is_press, is_repeat, is_release, is_tap;
    int stale;        /* a repeat that waited too long: drop it */
} plg_msg_t;

PLG_FN void plg_parse(const char *buf, plg_msg_t *m) {
    memset(m, 0, sizeof(*m));
    plg_json_str(buf, "id", m->id, sizeof(m->id));
    plg_json_str(buf, "device_id", m->device_id, sizeof(m->device_id));
    plg_json_str(buf, "command", m->command, sizeof(m->command));
    plg_json_str(buf, "action", m->action, sizeof(m->action));
    if (!m->action[0]) strcpy(m->action, "tap");
    plg_json_str(buf, "host", m->host, sizeof(m->host));
    if (!m->host[0]) plg_json_str(buf, "ip_address", m->host, sizeof(m->host));
    m->value = plg_json_int(buf, "value", 0);
    m->is_press = strcmp(m->action, "press") == 0;
    m->is_repeat = strcmp(m->action, "repeat") == 0;
    m->is_release = strcmp(m->action, "release") == 0;
    m->is_tap = !m->is_press && !m->is_repeat && !m->is_release;
    char ts[24];
    plg_json_str(buf, "ts", ts, sizeof(ts));
    uint64_t t = strtoull(ts, NULL, 10);
    m->stale = m->is_repeat && t && plg_mono_ms() > t + PLG_STALE_REPEAT_MS;
}

/* A one-shot command (wake, launch, text) runs on tap or press: a remote button also sends
 * repeats and a release */
PLG_FN int plg_once(const plg_msg_t *m) {
    return m->is_tap || m->is_press;
}

/* 1 when the Hub started this plugin on demand for a single command or pairing session */
PLG_FN int plg_is_on_demand(void) {
    const char *v = getenv("HARMONY_ON_DEMAND");
    return v && strcmp(v, "1") == 0;
}

/* Signals, line-buffered stdout, and the bound datagram socket (argv[1], else HARMONY_SOCKET,
 * else /tmp/plugins/<id>.sock). -1 on error. */
PLG_FN int plg_open(int argc, char **argv, const char *id, char *path, size_t path_sz) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, plg_on_signal);
    signal(SIGTERM, plg_on_signal);
    signal(SIGPIPE, SIG_IGN);
    const char *p = argc > 1 && argv[1][0] ? argv[1] : getenv("HARMONY_SOCKET");
    if (p && p[0]) snprintf(path, path_sz, "%s", p);
    else snprintf(path, path_sz, "/tmp/plugins/%s.sock", id);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket AF_UNIX");
        return -1;
    }
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, path, sizeof(sun.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        perror("bind AF_UNIX");
        close(fd);
        return -1;
    }
    printf("[*] %s: listening on %s\n", id, path);
    return fd;
}

/* One datagram into buf (NUL-terminated). 1 read, 0 nothing (timeout, EINTR), -1 error. */
PLG_FN int plg_recv(int fd, char *buf, size_t sz, int timeout_ms) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0 || !(pfd.revents & POLLIN)) return 0;
    ssize_t n = recv(fd, buf, sz - 1, 0);
    if (n < 0) return errno == EINTR ? 0 : -1;
    buf[n] = '\0';
    return 1;
}

/* HARMONY_PLUGIN_DATA (kept across updates), created when missing */
PLG_FN const char *plg_data_dir(const char *id) {
    static char dir[160];
    const char *d = getenv("HARMONY_PLUGIN_DATA");
    if (d && d[0]) snprintf(dir, sizeof(dir), "%s", d);
    else snprintf(dir, sizeof(dir), "/data/harmony/plugin-data/%s", id);
    mkdir(dir, 0700);
    return dir;
}

/* Whole small file into buf (NUL-terminated, trailing CR/LF dropped). Length, -1 when missing. */
PLG_FN int plg_read_file(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return (int)n;
}

/* Written whole then renamed (readers never see half a file). Unchanged content is not
 * written again: /data is flash. */
PLG_FN int plg_write_file(const char *path, const char *text, mode_t mode) {
    char old[1024];
    if (strlen(text) < sizeof(old) && plg_read_file(path, old, sizeof(old)) >= 0 && strcmp(old, text) == 0) return 0;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    size_t len = strlen(text);
    int ok = write(fd, text, len) == (ssize_t)len;
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* The pairing answer the Hub polls (/tmp/plugins/<id>.status). config_json: "" or the inside
 * of the "config" object, e.g. "\"mac\": \"AA:BB:CC:DD:EE:FF\"". */
PLG_FN void plg_status(const char *id, int ok, const char *action, const char *stage, const char *msg,
                       const char *config_json) {
    char path[128], esc[512], text[1200];
    mkdir("/tmp/plugins", 0755);
    snprintf(path, sizeof(path), "/tmp/plugins/%s.status", id);
    plg_json_escape(msg, esc, sizeof(esc));
    snprintf(text, sizeof(text),
             "{\"ok\": %s, \"action\": \"%s\", \"stage\": \"%s\", \"message\": \"%s\"%s%s%s}\n",
             ok ? "true" : "false", action, stage, esc,
             config_json && config_json[0] ? ", \"config\": {" : "", config_json ? config_json : "",
             config_json && config_json[0] ? "}" : "");
    plg_write_file(path, text, 0644);
}

/* Send a JSON datagram to HARMONY_HUB_SOCKET (non-blocking). Returns 0 if sent or if
 * HARMONY_HUB_SOCKET is unset (older firmware), -1 on socket/send error. */
PLG_FN int plg_hub_sendto(int fd, const char *json) {
    const char *hub_sock = getenv("HARMONY_HUB_SOCKET");
    if (!hub_sock || !hub_sock[0] || !json || !json[0]) return 0;
    int own = 0;
    if (fd < 0) {
        fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        if (fd < 0) return -1;
        own = 1;
    }
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    if (strlen(hub_sock) >= sizeof(sun.sun_path)) {
        if (own) close(fd);
        return -1;
    }
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", hub_sock);
    ssize_t n = sendto(fd, json, strlen(json), MSG_DONTWAIT, (struct sockaddr *)&sun, sizeof(sun));
    if (own) close(fd);
    return n >= 0 ? 0 : -1;
}

/* Optional command reply datagram (roadmap 1.4). No-op when m->id is empty. */
PLG_FN int plg_reply(int fd, const plg_msg_t *m, int ok, const char *reason) {
    if (!m || !m->id[0]) return 0;
    char id_esc[64], rsn_esc[256], buf[384];
    plg_json_escape(m->id, id_esc, sizeof(id_esc));
    plg_json_escape(reason ? reason : "", rsn_esc, sizeof(rsn_esc));
    if (rsn_esc[0]) {
        snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"reason\":\"%s\"}",
                 id_esc, ok ? "true" : "false", rsn_esc);
    } else {
        snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s}", id_esc, ok ? "true" : "false");
    }
    return plg_hub_sendto(fd, buf);
}

/* Return pointer to the JSON object value of top-level "params": in a setup RPC datagram, or NULL.
 * Note: the returned pointer is an unterminated slice into buf; use plg_setup_params_copy() before
 * calling plg_json_str()/plg_json_num() so missing keys cannot scan past '}' into trailing fields. */
PLG_FN const char *plg_setup_params(const char *buf) {
    if (!buf) return NULL;
    int depth = 0;
    for (const char *p = buf; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') {
            if (--depth < 0) return NULL;
        } else if (*p == '"') {
            const char *key = p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
            const char *v = p + 1;
            while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
            if (depth == 1 && *v == ':' && p - key == 7 && strncmp(key, "\"params\"", 8) == 0) {
                for (v++; *v == ' ' || *v == '\t' || *v == '\r' || *v == '\n'; v++) {}
                return *v == '{' ? v : NULL;
            }
        }
    }
    return NULL;
}

/* Copy the top-level "params": {...} object into out (NUL-terminated).
 * Returns 0 on success, -1 if missing, malformed, or larger than out_sz - 1. */
PLG_FN int plg_setup_params_copy(const char *buf, char *out, size_t out_sz) {
    if (out && out_sz) out[0] = '\0';
    const char *start = plg_setup_params(buf);
    if (!start || !out || out_sz < 3) return -1;
    int depth = 0;
    for (const char *p = start; *p; p++) {
        if (*p == '"') {
            p++;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return -1;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            if (--depth == 0) {
                size_t len = (size_t)(p - start + 1);
                if (len >= out_sz) return -1;
                memcpy(out, start, len);
                out[len] = '\0';
                return 0;
            }
        }
    }
    return -1;
}

/* Setup RPC reply datagram (POST /api/plugins/:id/setup, up to 8192 B).
 * Matches {"id":"<req_id>","ok":true|false,"reason?":"...","data?":{...}}.
 * data_json is interpolated verbatim and must be valid JSON.
 * Returns -1 without sending if req_id cannot be escaped without truncation or the reply >= 8192 B;
 * callers should check the return value and send a short error reply when -1.
 * No-op (returns 0) when req_id is NULL or empty. */
PLG_FN int plg_setup_reply(int fd, const char *req_id, int ok, const char *reason, const char *data_json) {
    if (!req_id || !req_id[0]) return 0;
    char id_esc[392], rsn_esc[256], buf[8192];
    size_t id_need = 0;
    for (const char *s = req_id; *s; s++) {
        unsigned char c = (unsigned char)*s;
        id_need += (c == '"' || c == '\\') ? 2 : (c < 0x20) ? 6 : 1;
        if (id_need + 7 >= sizeof(id_esc)) return -1;
    }
    plg_json_escape(req_id, id_esc, sizeof(id_esc));
    plg_json_escape(reason ? reason : "", rsn_esc, sizeof(rsn_esc));
    int n;
    if (rsn_esc[0] && data_json && data_json[0]) {
        n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"reason\":\"%s\",\"data\":%s}",
                     id_esc, ok ? "true" : "false", rsn_esc, data_json);
    } else if (rsn_esc[0]) {
        n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"reason\":\"%s\"}",
                     id_esc, ok ? "true" : "false", rsn_esc);
    } else if (data_json && data_json[0]) {
        n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s,\"data\":%s}",
                     id_esc, ok ? "true" : "false", data_json);
    } else {
        n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s}",
                     id_esc, ok ? "true" : "false");
    }
    if (n < 0 || (size_t)n >= sizeof(buf)) return -1;
    return plg_hub_sendto(fd, buf);
}

/* Optional device state datagram (roadmap 1.5, docs/API.md 13.4). */
PLG_FN int plg_state_send(int fd, const char *plugin_id, uint64_t session, uint64_t seq, const char *states_json) {
    if (!plugin_id || !plugin_id[0] || !states_json || !states_json[0]) return -1;
    char pid_esc[96], buf[4096];
    plg_json_escape(plugin_id, pid_esc, sizeof(pid_esc));
    int n = snprintf(buf, sizeof(buf), "{\"reporter\":\"%s\",\"session\":%llu,\"seq\":%llu,\"states\":%s}",
                     pid_esc, (unsigned long long)session, (unsigned long long)seq, states_json);
    if (n < 0 || (size_t)n >= sizeof(buf)) return -1;
    return plg_hub_sendto(fd, buf);
}

PLG_FN int plg_parse_ipv4(const char *host, struct in_addr *out) {
    return host && inet_pton(AF_INET, host, out) == 1 ? 0 : -1;
}

/* A host name as a device address may be written: letters, digits, '-' and '.', 1 to 253
 * characters, not starting with '-' or '.' (also keeps it safe as part of a file name) */
PLG_FN int plg_host_name_ok(const char *host) {
    if (!host || !host[0] || host[0] == '-' || host[0] == '.') return 0;
    size_t n = 0;
    for (const char *p = host; *p; p++, n++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) return 0;
    }
    return n <= 253;
}

/* The IPv4 address of a device's host as configured: an address ("192.168.1.70") or a host
 * name ("tv.home.lan", resolved by the Hub's resolver: hosts file, then DNS). 0 when found.
 * A lookup can take a few seconds when the DNS server does not answer. */
PLG_FN int plg_resolve_ipv4(const char *host, struct in_addr *out) {
    if (plg_parse_ipv4(host, out) == 0) return 0;
    if (!plg_host_name_ok(host)) return -1;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    int rc = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET && ai->ai_addr) {
            *out = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
            rc = 0;
            break;
        }
    }
    freeaddrinfo(res);
    return rc;
}

/* plg_resolve_ipv4 as dotted text in out (16 bytes) */
PLG_FN int plg_resolve_ipv4_text(const char *host, char out[16]) {
    struct in_addr a;
    out[0] = '\0';
    if (plg_resolve_ipv4(host, &a) != 0) return -1;
    return inet_ntop(AF_INET, &a, out, 16) ? 0 : -1;
}

/* plg_resolve_ipv4_text for a poll() loop: a name is looked up in a child process and given up
 * after timeout_ms. The C library can wait many seconds for a DNS server that does not answer. */
#ifndef PLG_RESOLVE
#define PLG_RESOLVE plg_resolve_ipv4_text /* a test puts a slow one here */
#endif
PLG_FN int plg_lookup(const char *host, char out[16], int timeout_ms) {
    struct in_addr a;
    out[0] = '\0';
    if (plg_parse_ipv4(host, &a) == 0) return inet_ntop(AF_INET, &a, out, 16) ? 0 : -1;
    int p[2];
    if (!plg_host_name_ok(host) || pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        char ip[16] = "";
        _exit(PLG_RESOLVE(host, ip) == 0 && write(p[1], ip, sizeof(ip)) == (ssize_t)sizeof(ip) ? 0 : 1);
    }
    close(p[1]); /* a child that fails closes the pipe: read() then gives 0 */
    struct pollfd pfd = { .fd = p[0], .events = POLLIN };
    int ok = pid > 0 && poll(&pfd, 1, timeout_ms) == 1 && read(p[0], out, 16) == 16;
    close(p[0]);
    if (pid > 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (!ok) out[0] = '\0';
    return ok ? 0 : -1;
}

/* TCP connection to host:port (IPv4 address or host name), connect bounded by timeout_ms, then reads and
 * writes bounded by the same time. -1 on error. */
PLG_FN int plg_tcp_connect(const char *host, int port, int timeout_ms) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    if (plg_resolve_ipv4(host, &sin.sin_addr) != 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
    if (r != 0 && errno == EINPROGRESS) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int err = 0;
        socklen_t len = sizeof(err);
        if (poll(&pfd, 1, timeout_ms) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) r = 0;
    }
    if (r != 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags);
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

PLG_FN int plg_send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Plain HTTP/1.1 request, Connection: close. headers: "" or lines each ending in "\r\n".
 * The body of the answer goes to resp (NUL-terminated, cut at resp_sz). Returns the status
 * code, -1 when there was no answer. */
PLG_FN int plg_http(const char *host, int port, const char *method, const char *path, const char *headers,
                    const char *body, char *resp, size_t resp_sz, int timeout_ms) {
    if (resp && resp_sz) resp[0] = '\0';
    int fd = plg_tcp_connect(host, port, timeout_ms);
    if (fd < 0) return -1;
    size_t blen = body ? strlen(body) : 0;
    char req[1024];
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n%sContent-Length: %u\r\nConnection: close\r\n\r\n",
                     method, path, host, port, headers ? headers : "", (unsigned)blen);
    if (n <= 0 || (size_t)n >= sizeof(req) || plg_send_all(fd, req, (size_t)n) != 0 ||
        (blen && plg_send_all(fd, body, blen) != 0)) {
        close(fd);
        return -1;
    }
    char buf[4096];
    size_t got = 0;
    for (;;) {
        ssize_t r = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
        if (got == sizeof(buf) - 1) break;
    }
    close(fd);
    buf[got] = '\0';
    if (strncmp(buf, "HTTP/", 5) != 0) return -1;
    const char *sp = strchr(buf, ' ');
    int code = sp ? atoi(sp + 1) : -1;
    const char *b = strstr(buf, "\r\n\r\n");
    if (resp && resp_sz && b) snprintf(resp, resp_sz, "%s", b + 4);
    return code;
}

/* Strict HTTP/1.1 Transfer-Encoding: chunked scanner/in-place decoder.
 * Returns 1 if complete (writing decoded length to *out_len), 0 if incomplete, -1 if malformed. */
PLG_FN int plg_http_chunked(char *buf, size_t len, int decode, size_t *out_len) {
    size_t src = 0, dst = 0;
    while (src < len) {
        size_t sz = 0, ndig = 0;
        while (src < len) {
            int d = plg_hex_nibble(buf[src]);
            if (d < 0) break;
            if (sz > (SIZE_MAX >> 4)) return -1;
            sz = (sz << 4) | (size_t)d;
            ndig++;
            src++;
        }
        if (ndig == 0) return -1;
        if (src >= len) return 0;
        char delim = buf[src];
        if (delim != '\r' && delim != '\n' && delim != ';' && delim != ' ' && delim != '\t') return -1;
        while (src < len && buf[src] != '\n') src++;
        if (src >= len) return 0;
        src++;
        if (sz == 0) {
            while (src < len) {
                if (buf[src] == '\n') {
                    if (decode) buf[dst] = '\0';
                    if (out_len) *out_len = dst;
                    return 1;
                }
                if (buf[src] == '\r') {
                    if (src + 1 >= len) return 0;
                    if (buf[src + 1] == '\n') {
                        if (decode) buf[dst] = '\0';
                        if (out_len) *out_len = dst;
                        return 1;
                    }
                    return -1;
                }
                while (src < len && buf[src] != '\n') src++;
                if (src >= len) return 0;
                src++;
            }
            return 0;
        }
        if (sz > len - src) return decode ? -1 : 0;
        if (decode) memmove(buf + dst, buf + src, sz);
        dst += sz;
        src += sz;
        if (src >= len) return 0;
        if (buf[src] == '\r') {
            if (src + 1 >= len) return 0;
            if (buf[src + 1] != '\n') return -1;
            src += 2;
        } else if (buf[src] == '\n') {
            src++;
        } else {
            return -1;
        }
    }
    return 0;
}

/* Match a comma-separated token (case-insensitive) inside an HTTP header value ending at line end. */
PLG_FN int plg_http_hdr_has_token(const char *v, const char *end, const char *tok) {
    size_t tlen = strlen(tok);
    while (v < end && *v != '\r' && *v != '\n') {
        while (v < end && (*v == ' ' || *v == '\t' || *v == ',')) v++;
        const char *s = v;
        while (v < end && *v != ',' && *v != '\r' && *v != '\n') v++;
        const char *e = v;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        if ((size_t)(e - s) == tlen && strncasecmp(s, tok, tlen) == 0) return 1;
    }
    return 0;
}

/* Like plg_http(), but reads body directly into caller's buffer (up to resp_sz - 1 bytes)
 * and decodes Transfer-Encoding: chunked in place. headers: "" or lines ending in "\r\n"
 * (must not include Host:, Content-Length:, or Connection:). Returns HTTP status code, or -1
 * on connect/send/header error, recv timeout/error, truncated Content-Length, or corrupt/incomplete chunked body. */
PLG_FN int plg_http_buf(const char *host, int port, const char *method, const char *path, const char *headers,
                        const char *body, char *resp, size_t resp_sz, int timeout_ms) {
    if (resp && resp_sz) resp[0] = '\0';
    int eff_ms = timeout_ms > 0 ? timeout_ms : 1000;
    int fd = plg_tcp_connect(host, port, eff_ms);
    if (fd < 0) return -1;
    size_t blen = body ? strlen(body) : 0;
    int is_head = strcasecmp(method, "HEAD") == 0;
    int omit_cl = (blen == 0) && (strcasecmp(method, "GET") == 0 || is_head ||
                                  strcasecmp(method, "DELETE") == 0);
    char req[1024];
    int n;
    if (omit_cl) {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n%sConnection: close\r\n\r\n",
                     method, path, host, port, headers ? headers : "");
    } else {
        n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n%sContent-Length: %u\r\nConnection: close\r\n\r\n",
                     method, path, host, port, headers ? headers : "", (unsigned)blen);
    }
    if (n <= 0 || (size_t)n >= sizeof(req) || plg_send_all(fd, req, (size_t)n) != 0 ||
        (blen && plg_send_all(fd, body, blen) != 0)) {
        close(fd);
        return -1;
    }
    char hdr[4096];
    size_t hlen = 0, body_got = 0, content_len = 0;
    int hdr_done = 0, code = -1, chunked = 0, has_cl = 0, body_err = 0;
    char *sep = NULL;
    uint64_t deadline = plg_mono_ms() + (uint64_t)eff_ms * 2ULL;
    while (!hdr_done && hlen + 1 < sizeof(hdr)) {
        uint64_t now = plg_mono_ms();
        if (now >= deadline) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;
        ssize_t r = recv(fd, hdr + hlen, sizeof(hdr) - 1 - hlen, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        hlen += (size_t)r;
        hdr[hlen] = '\0';
        sep = strstr(hdr, "\r\n\r\n");
        if (sep) {
            hdr_done = 1;
            if (strncmp(hdr, "HTTP/", 5) == 0) {
                const char *sp = strchr(hdr, ' ');
                code = sp ? atoi(sp + 1) : -1;
            }
            for (const char *p = hdr; p < sep; p++) {
                if (p != hdr && p[-1] != '\n') continue;
                if (strncasecmp(p, "Transfer-Encoding:", 18) == 0) {
                    if (plg_http_hdr_has_token(p + 18, sep, "chunked")) chunked = 1;
                } else if (strncasecmp(p, "Content-Length:", 15) == 0) {
                    const char *v = p + 15;
                    while (v < sep && (*v == ' ' || *v == '\t')) v++;
                    size_t val = 0, digits = 0;
                    int bad = 0;
                    while (v < sep && *v >= '0' && *v <= '9') {
                        size_t d = (size_t)(*v++ - '0');
                        if (val > (SIZE_MAX - d) / 10) { bad = 1; break; }
                        val = val * 10 + d;
                        digits++;
                    }
                    while (v < sep && (*v == ' ' || *v == '\t')) v++;
                    if (!bad && digits > 0 && (v == sep || *v == '\r' || *v == '\n')) {
                        has_cl = 1;
                        content_len = val;
                    }
                }
            }
            if (resp && resp_sz > 1) {
                size_t extra = hlen - (size_t)((sep + 4) - hdr);
                if (extra >= resp_sz) {
                    extra = resp_sz - 1;
                    if (has_cl && !chunked && content_len > resp_sz - 1) body_err = 1;
                }
                memcpy(resp, sep + 4, extra);
                body_got = extra;
                resp[body_got] = '\0';
            }
        }
    }
    if (hdr_done && !is_head && resp && resp_sz > 1) {
        if (has_cl && !chunked && content_len > resp_sz - 1) body_err = 1;
        while (!body_err && body_got + 1 < resp_sz) {
            if (!chunked && has_cl && body_got >= content_len) break;
            if (chunked) {
                int sc = plg_http_chunked(resp, body_got, 0, NULL);
                if (sc == 1) break;
                if (sc < 0) { body_err = 1; break; }
            }
            uint64_t now = plg_mono_ms();
            if (now >= deadline) {
                if (chunked || has_cl) body_err = 1;
                break;
            }
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int pr = poll(&pfd, 1, (int)(deadline - now));
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) {
                if (chunked || has_cl) body_err = 1;
                break;
            }
            ssize_t r = recv(fd, resp + body_got, resp_sz - 1 - body_got, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { body_err = 1; break; }
            if (r == 0) break;
            body_got += (size_t)r;
            resp[body_got] = '\0';
        }
        if (!chunked && has_cl && body_got < content_len) body_err = 1;
        if (!chunked && has_cl && body_got > content_len) body_got = content_len;
        resp[body_got] = '\0';
        if (chunked && !body_err) {
            size_t decoded = 0;
            if (plg_http_chunked(resp, body_got, 1, &decoded) != 1) {
                resp[0] = '\0';
                body_err = 1;
            }
        } else if (chunked && body_err) {
            resp[0] = '\0';
        }
    }
    close(fd);
    return (hdr_done && !body_err) ? code : -1;
}

PLG_FN size_t plg_base64(const unsigned char *in, size_t len, char *out, size_t out_sz) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len && o + 5 < out_sz; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

PLG_FN int plg_random(void *buf, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, len);
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
}

#endif
