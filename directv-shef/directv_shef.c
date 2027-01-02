/* DIRECTV IP Control (SHEF) plugin for Harmony-NG.
 *
 * Controls DIRECTV Genie servers (HS17, HR34/44/54), Genie Mini/Gemini clients (C31-C71KW),
 * and standalone HD/DVR receivers (H21-H25, HR2x) over HTTP port 8080 via SHEF.
 *
 * - Remote keys via /remote/processKey (always hold=keyPress: single press for one-shot
 *   keys; repeatable nav/channel/ffwd/rew keys send keyPress per Hub repeat; release ignored)
 *   and direct tuning via /tv/tune.
 * - Pairing discovery via /info/getVersion and /info/getLocations.
 * - Abortable background metadata polling (/info/mode + /tv/getTuned) for devices with
 *   stateSource == "plugin", reporting Harmony-NG device_state_media datagrams. */
#include "plugin.h"
#include "events.h"
#include "net_up.h"

static uint16_t dtv_hub_api_port(void) {
    const char *env = getenv("HARMONY_HUB_API_PORT");
    if (env && env[0]) {
        long p = strtol(env, NULL, 10);
        if (p >= 1 && p <= 65535) return (uint16_t)p;
    }
    return 8089;
}

#define HUB_API_PORT dtv_hub_api_port()
#define INVENTORY_MS (plg_event_on("config_changed") ? 60000 : 30000)
#include "hub_devices.h"

#define PLG_ID           "directv-shef"
#define DTV_DEFAULT_PORT 8080
#define DTV_CMD_MS       1500
#define DTV_POLL_MS      1500
#define DTV_PAIR_MS      2500
#define DTV_RETRY_MS     250
#define DTV_QUICK_MS     1200
#define REPORT_GAP_MS    1200
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS     20000
#endif
#define CAP_RETRY_MS     10000ULL
#ifndef WATCH_EXPIRY_MS
#define WATCH_EXPIRY_MS  150000ULL
#endif
#define DTV_PWR_POLL_MS  1000ULL
#define DTV_PWR_WATCH_MS 15000ULL
#define DTV_STALE_CMD_MS 1500ULL
#define DTV_Q_MAX        8
#define MAX_DEVS         16
#define DTV_UNCERTAIN    (-3)
#define DTV_ABORTED      (-2)
#define DTV_ERR          (-1)

/* ---- UTF-8 and JSON helpers ---- */

/* Copy src to dst with UTF-8 safe truncation (never splits a multi-byte sequence). */
static void dtv_utf8_copy(char *dst, size_t dst_sz, const char *src) {
    if (!dst_sz) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_sz) {
        len = dst_sz - 1;
        while (len > 0 && (((unsigned char)src[len] & 0xC0) == 0x80)) {
            len--;
        }
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* Append src to dst with UTF-8 safe truncation. */
static void dtv_utf8_append(char *dst, size_t dst_sz, const char *src) {
    if (!dst_sz || !src || !src[0]) return;
    size_t cur = strlen(dst);
    if (cur + 1 >= dst_sz) return;
    dtv_utf8_copy(dst + cur, dst_sz - cur, src);
}

static const char *dtv_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static int dtv_parse_u4(const char *p, unsigned int *cp_out) {
    unsigned int v = 0;
    for (int i = 0; i < 4; i++) {
        int nib = plg_hex_nibble(p[i]);
        if (nib < 0) return -1;
        v = (v << 4) | (unsigned int)nib;
    }
    *cp_out = v;
    return 0;
}

/* Encode Unicode codepoint as UTF-8, stripping ASCII control chars (< 0x20 and 0x7F). */
static size_t dtv_emit_cp(uint32_t cp, char *out, size_t avail) {
    if (cp < 0x20 || cp == 0x7F) return 0;
    if (cp < 0x80) {
        if (avail < 1) return 0;
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (avail < 2) return 0;
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (avail < 3) return 0;
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF) {
        if (avail < 4) return 0;
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

/* Decode a JSON string literal (starting at '"') or bare token into out, stripping control
 * chars and truncating at whole UTF-8 boundaries. Advances *end_out past the value. */
static void dtv_json_decode_val(const char *p, char *out, size_t out_sz, const char **end_out) {
    if (out_sz) out[0] = '\0';
    p = dtv_skip_ws(p);
    size_t i = 0;
    if (*p != '"') {
        while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) {
            if (out_sz && i + 1 < out_sz) {
                unsigned char uc = (unsigned char)*p;
                if (uc >= 0x20 && uc != 0x7F) out[i++] = *p;
            }
            p++;
        }
        if (out_sz) out[i] = '\0';
        if (end_out) *end_out = p;
        return;
    }
    p++;
    int full = 0;
    while (*p && *p != '"') {
        unsigned char uc = (unsigned char)*p++;
        if (uc == '\\' && *p) {
            char e = *p++;
            if (e == 'n' || e == 'r' || e == 't' || e == 'b' || e == 'f') continue;
            if (e == 'u') {
                unsigned int cp = 0;
                if (dtv_parse_u4(p, &cp) == 0) {
                    p += 4;
                    uint32_t ucp = cp;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        unsigned int lo = 0;
                        if (dtv_parse_u4(p + 2, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            p += 6;
                            ucp = 0x10000U + (((uint32_t)(cp - 0xD800) << 10) | (uint32_t)(lo - 0xDC00));
                        }
                    }
                    if (!full && out_sz && i + 1 < out_sz) {
                        size_t wrote = dtv_emit_cp(ucp, out + i, out_sz - 1 - i);
                        if (wrote == 0 && ucp >= 0x20 && ucp != 0x7F && ucp <= 0x10FFFF) full = 1;
                        else i += wrote;
                    }
                }
                continue;
            }
            uc = (unsigned char)e; /* \" \\ \/ */
        }
        if (uc < 0x20 || uc == 0x7F) continue;
        if (!full && out_sz && i + 1 < out_sz) {
            if (uc >= 0xC0) {
                size_t need = (uc >= 0xF0) ? 4 : (uc >= 0xE0) ? 3 : 2;
                if (i + need >= out_sz) {
                    full = 1;
                    continue;
                }
            }
            out[i++] = (char)uc;
        }
    }
    if (*p == '"') p++;
    if (out_sz) {
        out[i] = '\0';
        size_t cont = 0;
        while (cont < i && (((unsigned char)out[i - 1 - cont] & 0xC0) == 0x80)) {
            cont++;
        }
        if (cont < i) {
            unsigned char lead = (unsigned char)out[i - 1 - cont];
            if (lead >= 0xC0) {
                size_t expect = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : 2;
                if (1 + cont < expect) {
                    i = i - 1 - cont;
                    out[i] = '\0';
                }
            } else if (cont > 0) {
                i = i - cont;
                out[i] = '\0';
            }
        } else if (cont > 0) {
            i = 0;
            out[0] = '\0';
        }
    }
    if (end_out) *end_out = p;
}

static const char *dtv_json_skip_val(const char *p) {
    p = dtv_skip_ws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p += 2;
            else p++;
        }
        return *p == '"' ? p + 1 : p;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0, in_str = 0;
        while (*p) {
            if (in_str) {
                if (*p == '\\' && p[1]) p += 2;
                else {
                    if (*p == '"') in_str = 0;
                    p++;
                }
            } else {
                if (*p == '"') in_str = 1;
                else if (*p == '{' || *p == '[') depth++;
                else if (*p == '}' || *p == ']') {
                    depth--;
                    if (depth == 0) return p + 1;
                }
                p++;
            }
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) p++;
    return p;
}

/* Locate top-level "key": value inside a JSON object, ignoring nested objects/arrays. */
static const char *dtv_json_top_find(const char *json, const char *key) {
    if (!json || !key) return NULL;
    const char *p = dtv_skip_ws(json);
    if (*p != '{') return NULL;
    p++;
    for (;;) {
        p = dtv_skip_ws(p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}' || !*p) return NULL;
        if (*p != '"') return NULL;
        char kbuf[64];
        dtv_json_decode_val(p, kbuf, sizeof(kbuf), &p);
        p = dtv_skip_ws(p);
        if (*p != ':') return NULL;
        p = dtv_skip_ws(p + 1);
        if (strcmp(kbuf, key) == 0) return p;
        p = dtv_json_skip_val(p);
    }
}

static int dtv_json_top_str(const char *json, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    const char *v = dtv_json_top_find(json, key);
    if (!v) return 0;
    if (strncmp(v, "null", 4) == 0 && (v[4] == ',' || v[4] == '}' || isspace((unsigned char)v[4]))) return 0;
    dtv_json_decode_val(v, out, out_sz, NULL);
    return 1;
}

static int64_t dtv_json_top_int64(const char *json, const char *key, int64_t dflt, int *found) {
    if (found) *found = 0;
    const char *v = dtv_json_top_find(json, key);
    if (!v) return dflt;
    char buf[32];
    dtv_json_decode_val(v, buf, sizeof(buf), NULL);
    if (!buf[0]) return dflt;
    char *end = NULL;
    long long n = strtoll(buf, &end, 10);
    if (end == buf || *end != '\0') return dflt;
    if (found) *found = 1;
    return (int64_t)n;
}

static int dtv_json_top_bool(const char *json, const char *key, int dflt, int *found) {
    if (found) *found = 0;
    const char *v = dtv_json_top_find(json, key);
    if (!v) return dflt;
    char buf[16];
    dtv_json_decode_val(v, buf, sizeof(buf), NULL);
    if (strcmp(buf, "true") == 0 || strcmp(buf, "1") == 0) {
        if (found) *found = 1;
        return 1;
    }
    if (strcmp(buf, "false") == 0 || strcmp(buf, "0") == 0) {
        if (found) *found = 1;
        return 0;
    }
    return dflt;
}

/* Validate SHEF JSON status ("commandResult": 0 and/or "code": 200). Returns 0 if OK, -1 on error. */
static int dtv_json_status_check(const char *json, char *err_msg, size_t err_sz) {
    if (err_msg && err_sz) err_msg[0] = '\0';
    const char *st = dtv_json_top_find(json, "status");
    const char *obj = (st && *st == '{') ? st : json;
    int has_cr = 0, has_code = 0;
    int64_t cr = dtv_json_top_int64(obj, "commandResult", -1, &has_cr);
    int64_t code = dtv_json_top_int64(obj, "code", -1, &has_code);
    if ((has_cr || has_code) && (!has_cr || cr == 0) && (!has_code || code == 200)) return 0;
    if (err_msg && err_sz) {
        char raw_msg[192] = "";
        dtv_json_top_str(obj, "msg", raw_msg, sizeof(raw_msg));
        hub_media_text(raw_msg, err_msg, err_sz);
        if (!err_msg[0]) snprintf(err_msg, err_sz, "SHEF command failed");
    }
    return -1;
}

/* ---- Abortable non-blocking HTTP client ---- */

static int dtv_wait_fd(int fd, short events, uint64_t end_ms, int abort_fd) {
    for (;;) {
        uint64_t now = plg_mono_ms();
        if (now >= end_ms) return 0;
        uint64_t diff = end_ms - now;
        int timeout_ms = diff > 60000ULL ? 60000 : (int)diff;
        struct pollfd pfd[2] = {
            {.fd = fd, .events = events},
            {.fd = abort_fd, .events = POLLIN}
        };
        int r = poll(pfd, abort_fd >= 0 ? 2 : 1, timeout_ms);
        if (r < 0) return DTV_ERR;
        if (r == 0) return 0;
        if (abort_fd >= 0 && (pfd[1].revents & POLLIN)) return DTV_ABORTED;
        if (pfd[0].revents) return 1;
    }
}

/* Resolve host to IPv4 without blocking indefinitely; abortable on abort_fd. */
static int dtv_resolve_abortable(const char *host, struct in_addr *out, uint64_t end_ms, int abort_fd) {
    if (plg_parse_ipv4(host, out) == 0) return 0;
    if (!plg_host_name_ok(host)) return DTV_ERR;
    int p[2];
    if (pipe(p) != 0) return DTV_ERR;
    pid_t pid = fork();
    if (pid == 0) {
        struct in_addr a;
        int rc = plg_resolve_ipv4(host, &a) == 0 && write(p[1], &a, sizeof(a)) == (ssize_t)sizeof(a) ? 0 : 1;
        _exit(rc);
    }
    close(p[1]);
    int rc = DTV_ERR;
    if (pid > 0) {
        int w = dtv_wait_fd(p[0], POLLIN, end_ms, abort_fd);
        if (w == DTV_ABORTED) {
            rc = DTV_ABORTED;
        } else if (w == 1 && read(p[0], out, sizeof(*out)) == (ssize_t)sizeof(*out)) {
            rc = 0;
        }
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    close(p[0]);
    return rc;
}

static int dtv_tcp_connect(const char *host, int port, uint64_t end_ms, int abort_fd) {
    if (!host || !host[0] || port < 1 || port > 65535) return DTV_ERR;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    int rrc = dtv_resolve_abortable(host, &sin.sin_addr, end_ms, abort_fd);
    if (rrc != 0) return rrc;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return DTV_ERR;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        int w = (errno == EINPROGRESS) ? dtv_wait_fd(fd, POLLOUT, end_ms, abort_fd) : DTV_ERR;
        int err = 0;
        socklen_t elen = sizeof(err);
        if (w != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return (w == DTV_ABORTED) ? DTV_ABORTED : DTV_ERR;
        }
    }
    return fd;
}

static int dtv_send_all(int fd, const void *buf, size_t len, uint64_t end_ms, int abort_fd) {
    const char *p = (const char *)buf;
    int sent_any = 0;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) {
            sent_any = 1;
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            int w = dtv_wait_fd(fd, POLLOUT, end_ms, abort_fd);
            if (w == 1) continue;
            if (w == DTV_ABORTED) return DTV_ABORTED;
            return sent_any ? DTV_UNCERTAIN : DTV_ERR;
        }
        return sent_any ? DTV_UNCERTAIN : DTV_ERR;
    }
    return 0;
}

static const char *dtv_find_ci(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (!nlen || hay_len < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        if (strncasecmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

/* Tiny HTTP/1.1 chunked transfer decoder. Returns 1 when terminating 0-chunk seen, 0 otherwise. */
static int dtv_decode_chunked(const char *in, size_t in_len, char *out, size_t out_sz) {
    size_t pos = 0, opos = 0;
    int done = 0;
    while (pos < in_len) {
        size_t chunk_sz = 0;
        int digits = 0;
        while (pos < in_len) {
            int nib = plg_hex_nibble(in[pos]);
            if (nib < 0) break;
            chunk_sz = (chunk_sz << 4) | (size_t)nib;
            digits = 1;
            pos++;
        }
        if (!digits) break;
        while (pos < in_len && in[pos] != '\n') pos++;
        if (pos >= in_len) break;
        pos++; /* skip '\n' */
        if (chunk_sz == 0) {
            done = 1;
            break;
        }
        size_t avail = in_len - pos;
        size_t take = chunk_sz < avail ? chunk_sz : avail;
        if (out && out_sz && opos + 1 < out_sz) {
            size_t room = out_sz - 1 - opos;
            size_t copy = take < room ? take : room;
            memcpy(out + opos, in + pos, copy);
            opos += copy;
        }
        pos += take;
        if (take < chunk_sz) break;
        if (pos < in_len && in[pos] == '\r') pos++;
        if (pos < in_len && in[pos] == '\n') pos++;
    }
    if (out && out_sz) out[opos] = '\0';
    return done;
}

/* Non-blocking, abortable HTTP/1.1 GET. Returns HTTP status code (>= 100), DTV_ABORTED (-2),
 * DTV_UNCERTAIN (-3) if the request was sent without a complete response, or DTV_ERR (-1). */
static int dtv_http_get(const char *host, int port, const char *path, char *resp_buf, size_t resp_sz,
                        int timeout_ms, int abort_fd) {
    if (resp_buf && resp_sz) resp_buf[0] = '\0';
    if (!path || path[0] != '/') return DTV_ERR;

    uint64_t end_ms = plg_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 1500);
    int fd = dtv_tcp_connect(host, port, end_ms, abort_fd);
    if (fd < 0) return fd;

    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: Harmony-NG\r\n"
                        "Accept: application/json\r\nConnection: close\r\n\r\n",
                        path, host, port);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        close(fd);
        return DTV_ERR;
    }
    int sret = dtv_send_all(fd, req, (size_t)rlen, end_ms, abort_fd);
    if (sret != 0) {
        close(fd);
        return sret;
    }

    char raw[8192];
    raw[0] = '\0';
    size_t got = 0;
    const char *hdr_end = NULL;
    int is_chunked = 0;
    long content_len = -1;
    int rc = 0;

    while (got < sizeof(raw) - 1) {
        ssize_t n = recv(fd, raw + got, sizeof(raw) - 1 - got, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                int w = dtv_wait_fd(fd, POLLIN, end_ms, abort_fd);
                if (w == DTV_ABORTED) {
                    rc = DTV_ABORTED;
                    break;
                }
                if (w != 1) {
                    if (got == 0) rc = DTV_UNCERTAIN;
                    break;
                }
                continue;
            }
            if (got == 0) rc = DTV_UNCERTAIN;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
        raw[got] = '\0';

        if (!hdr_end) {
            hdr_end = strstr(raw, "\r\n\r\n");
            if (hdr_end) {
                size_t hlen = (size_t)(hdr_end - raw);
                const char *te = dtv_find_ci(raw, hlen, "Transfer-Encoding:");
                if (te) {
                    const char *eol = strchr(te, '\n');
                    size_t line_len = eol ? (size_t)(eol - te) : (size_t)(hdr_end - te);
                    if (dtv_find_ci(te, line_len, "chunked")) is_chunked = 1;
                }
                const char *cl = dtv_find_ci(raw, hlen, "Content-Length:");
                if (cl) {
                    cl += 15;
                    while (*cl == ' ' || *cl == '\t') cl++;
                    if (isdigit((unsigned char)*cl)) content_len = strtol(cl, NULL, 10);
                }
            }
        }
        if (hdr_end) {
            const char *body = hdr_end + 4;
            size_t blen = got - (size_t)(body - raw);
            if (!is_chunked && content_len >= 0 && blen >= (size_t)content_len) break;
            if (is_chunked && dtv_decode_chunked(body, blen, NULL, 0)) break;
        }
    }
    close(fd);

    if (rc == DTV_ABORTED) return DTV_ABORTED;
    if (rc == DTV_UNCERTAIN || strncmp(raw, "HTTP/", 5) != 0 || !hdr_end) return DTV_UNCERTAIN;

    const char *sp = strchr(raw, ' ');
    int code = sp ? atoi(sp + 1) : -1;
    if (code < 100) return DTV_UNCERTAIN;

    const char *body = hdr_end + 4;
    size_t blen = got - (size_t)(body - raw);
    if (resp_buf && resp_sz) {
        if (is_chunked) {
            dtv_decode_chunked(body, blen, resp_buf, resp_sz);
        } else {
            if (content_len >= 0 && (size_t)content_len < blen) blen = (size_t)content_len;
            size_t copy = blen < resp_sz - 1 ? blen : resp_sz - 1;
            memcpy(resp_buf, body, copy);
            resp_buf[copy] = '\0';
        }
    }
    return code;
}

/* ---- SHEF command mapping and clientAddr normalization ---- */

typedef struct {
    const char *name;
    const char *shef;
    int repeatable;
} dtv_key_map_t;

static const dtv_key_map_t KEY_MAP[] = {
    /* Power */
    {"PowerOn", "poweron", 0}, {"PowerOff", "poweroff", 0}, {"PowerToggle", "power", 0},
    {"Power", "power", 0},
    /* Navigation (arrows repeat while held; menus/select/back act once per press) */
    {"DirectionUp", "up", 1}, {"DirectionDown", "down", 1},
    {"DirectionLeft", "left", 1}, {"DirectionRight", "right", 1},
    {"Select", "select", 0}, {"Back", "back", 0}, {"Exit", "exit", 0},
    {"Menu", "menu", 0}, {"Guide", "guide", 0}, {"Info", "info", 0},
    {"List", "list", 0}, {"Active", "active", 0}, {"Format", "format", 0},
    /* Channel */
    {"ChannelUp", "chanup", 1}, {"ChannelDown", "chandown", 1}, {"ChannelPrev", "prev", 0},
    /* DVR / Transport */
    {"Play", "play", 0}, {"Pause", "pause", 0}, {"Stop", "stop", 0},
    {"Rewind", "rew", 1}, {"FastForward", "ffwd", 1}, {"Record", "record", 0},
    {"Replay", "replay", 0}, {"Advance", "advance", 0},
    /* Colors */
    {"Red", "red", 0}, {"Green", "green", 0}, {"Yellow", "yellow", 0}, {"Blue", "blue", 0},
    /* Digits & Entry */
    {"Number0", "0", 0}, {"Number1", "1", 0}, {"Number2", "2", 0}, {"Number3", "3", 0},
    {"Number4", "4", 0}, {"Number5", "5", 0}, {"Number6", "6", 0}, {"Number7", "7", 0},
    {"Number8", "8", 0}, {"Number9", "9", 0}, {"Dash", "dash", 0}, {"Enter", "enter", 0},
    /* Harmony / common aliases & raw SHEF names */
    {"OK", "select", 0}, {"DVR", "list", 0}, {"SkipBack", "replay", 0},
    {"InstantReplay", "replay", 0}, {"SkipForward", "advance", 0},
    {"PrevChannel", "prev", 0}, {"PreviousChannel", "prev", 0}, {"Aspect", "format", 0},
    {"Up", "up", 1}, {"Down", "down", 1}, {"Left", "left", 1}, {"Right", "right", 1},
    {"ChanUp", "chanup", 1}, {"ChanDown", "chandown", 1}, {"PlayPause", "pause", 0},
    {"prev", "prev", 0}, {"rew", "rew", 1}, {"ffwd", "ffwd", 1},
    {"0", "0", 0}, {"1", "1", 0}, {"2", "2", 0}, {"3", "3", 0}, {"4", "4", 0},
    {"5", "5", 0}, {"6", "6", 0}, {"7", "7", 0}, {"8", "8", 0}, {"9", "9", 0},
    {NULL, NULL, 0}
};

/* Normalize client_addr: strip whitespace/':'/'-', uppercase hex, max 16 chars.
 * Empty or "0" normalizes to "" (omitted from query strings). Returns 0 if valid, -1 if invalid. */
static int dtv_norm_client_addr(const char *in, char *out, size_t out_sz) {
    if (!out_sz) return -1;
    out[0] = '\0';
    if (!in || !in[0]) return 0;
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ':' || c == '-') continue;
        if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return -1;
        if (n >= 16 || n + 1 >= out_sz) return -1;
        out[n++] = c;
    }
    out[n] = '\0';
    if (n == 1 && out[0] == '0') out[0] = '\0';
    return 0;
}

static int dtv_map_key(const char *cmd, char *key_out, size_t key_sz, int *repeatable) {
    if (!cmd || !cmd[0] || !key_sz) return -1;
    for (const dtv_key_map_t *k = KEY_MAP; k->name; k++) {
        if (strcasecmp(k->name, cmd) == 0) {
            snprintf(key_out, key_sz, "%s", k->shef);
            *repeatable = k->repeatable;
            return 0;
        }
    }
    if (strncasecmp(cmd, "Key:", 4) == 0) {
        const char *raw = cmd + 4;
        size_t n = strlen(raw);
        if (n == 0 || n >= key_sz || n > 32) return -1;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)raw[i];
            if (!isalnum(c) && c != '_' && c != '-') return -1;
        }
        memcpy(key_out, raw, n + 1);
        *repeatable = (strcasecmp(raw, "up") == 0 || strcasecmp(raw, "down") == 0 ||
                       strcasecmp(raw, "left") == 0 || strcasecmp(raw, "right") == 0 ||
                       strcasecmp(raw, "chanup") == 0 || strcasecmp(raw, "chandown") == 0 ||
                       strcasecmp(raw, "rew") == 0 || strcasecmp(raw, "ffwd") == 0);
        return 0;
    }
    return -1;
}

static int dtv_parse_tune(const char *cmd, int *major_out, int *minor_out, int *has_minor) {
    if (!cmd || strncasecmp(cmd, "Tune:", 5) != 0) return -1;
    const char *p = cmd + 5;
    if (!isdigit((unsigned char)*p)) return -1;
    char *end = NULL;
    long maj = strtol(p, &end, 10);
    if (end == p || maj <= 0 || maj > 65535) return -1;
    *major_out = (int)maj;
    *minor_out = 0;
    *has_minor = 0;
    if (*end == '\0') return 0;
    if (*end != '-' && *end != '.') return -1;
    const char *mp = end + 1;
    if (!isdigit((unsigned char)*mp)) return -1;
    long min = strtol(mp, &end, 10);
    if (end == mp || *end != '\0' || min < 0 || min > 65535) return -1;
    *minor_out = (int)min;
    *has_minor = 1;
    return 0;
}

static void dtv_build_path_ca(char *path, size_t path_sz, const char *base, const char *ca) {
    if (ca && ca[0]) {
        char sep = strchr(base, '?') ? '&' : '?';
        int n = snprintf(path, path_sz, "%s%cclientAddr=%s", base, sep, ca);
        if (n < 0 || (size_t)n >= path_sz) path[path_sz - 1] = '\0';
    } else {
        int n = snprintf(path, path_sz, "%s", base);
        if (n < 0 || (size_t)n >= path_sz) path[path_sz - 1] = '\0';
    }
}

/* ---- Tracked device state and Hub inventory ---- */

typedef struct {
    char device_id[64];
    char host[64];
    int port;
    char client_addr[17];
    int poll_interval_s; /* 0 = disabled, else 2..60 */
    int known;
    int available;
    int watched;
    int has_controls;
    int fail_count;
    char power[16];
    char playing[16];
    char app[33];
    char title[128];
    char artist[128];
    char album[128];
    int elapsed;
    int duration;
    uint64_t elapsed_at_ms;
    int prev_offset;
    uint64_t prev_offset_ms;
    char prev_prog_key[168];
    uint64_t next_poll_ms;
    uint64_t force_report_ms;
    uint64_t pwr_watch_until_ms;
    char pwr_watch_from[16];
    char pwr_watch_want[16];
} dtv_dev_t;

typedef struct {
    char data[4096];
} dtv_qitem_t;

static dtv_qitem_t s_q[DTV_Q_MAX];
static int s_q_head;
static int s_q_count;

static dtv_dev_t s_devs[MAX_DEVS];
static int s_ndevs;
static int s_dirty;
static int s_reported;
static int s_has_hub_sock;
static int s_cap_media = -1;
static int s_cap_np = -1;
static uint64_t s_cap_next_ms;
static int s_watch_active;
static int s_watch_has_msg;
static char s_watch_buf[4096];
static uint64_t s_watch_seen_ms;
static int s_inv_reload;
static uint64_t s_last_report_ms;

static inv_t s_inv = {.fd = -1};
static dtv_dev_t s_found[MAX_DEVS];
static int s_nfound;
static uint64_t s_last_inv_done_ms;

static void dtv_clear_media(dtv_dev_t *d, const char *playing) {
    snprintf(d->playing, sizeof(d->playing), "%s", playing ? playing : "");
    d->app[0] = '\0';
    d->title[0] = '\0';
    d->artist[0] = '\0';
    d->album[0] = '\0';
    d->elapsed = -1;
    d->duration = -1;
    d->elapsed_at_ms = 0;
    d->prev_offset = -1;
    d->prev_offset_ms = 0;
    d->prev_prog_key[0] = '\0';
    d->has_controls = 0;
}

static void dtv_init_dev(dtv_dev_t *d) {
    d->known = 0;
    d->available = 0;
    d->watched = 0;
    d->fail_count = 0;
    snprintf(d->power, sizeof(d->power), "unknown");
    dtv_clear_media(d, "");
    d->next_poll_ms = 0;
    d->force_report_ms = 0;
    d->pwr_watch_until_ms = 0;
    d->pwr_watch_from[0] = '\0';
    d->pwr_watch_want[0] = '\0';
}

static void dtv_apply_watch(void) {
    if (!s_watch_has_msg) return;
    for (int i = 0; i < s_ndevs; i++) {
        dtv_dev_t *d = &s_devs[i];
        int now_watched = s_watch_active && plg_json_has(s_watch_buf, "devices", d->device_id);
        if (!d->watched && now_watched) {
            d->watched = 1;
            d->next_poll_ms = 0;
        } else if (d->watched && !now_watched) {
            d->watched = 0;
            dtv_clear_media(d, "");
            s_dirty = 1;
        }
    }
}

static void dtv_expire_watch(void);

static dtv_dev_t *dtv_find_dev(const char *id) {
    if (!id || !id[0]) return NULL;
    for (int i = 0; i < s_ndevs; i++) {
        if (strcmp(s_devs[i].device_id, id) == 0) return &s_devs[i];
    }
    return NULL;
}

static int dtv_dev_changed(const dtv_dev_t *a, const dtv_dev_t *b, uint64_t now_ms) {
    if (a->known != b->known || a->available != b->available ||
        a->duration != b->duration || a->has_controls != b->has_controls ||
        strcmp(a->power, b->power) != 0 || strcmp(a->playing, b->playing) != 0 ||
        strcmp(a->app, b->app) != 0 || strcmp(a->title, b->title) != 0 ||
        strcmp(a->artist, b->artist) != 0 || strcmp(a->album, b->album) != 0) {
        return 1;
    }
    if ((a->elapsed < 0) != (b->elapsed < 0)) return 1;
    if (a->elapsed >= 0 && b->elapsed >= 0) {
        if (strcmp(a->playing, "playing") == 0 && strcmp(b->playing, "playing") == 0) {
            int64_t adv = (now_ms >= a->elapsed_at_ms) ? (int64_t)((now_ms - a->elapsed_at_ms) / 1000ULL) : 0;
            int64_t expected = (int64_t)a->elapsed + adv;
            long long diff = (long long)b->elapsed - (long long)expected;
            if (diff < 0) diff = -diff;
            if (diff > 2) return 1;
        } else if (a->elapsed != b->elapsed) {
            return 1;
        }
    }
    return 0;
}

static void dtv_inv_device(const char *dev, const char *cfg) {
    char v[64];
    if (s_nfound >= MAX_DEVS) return;
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, PLG_ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;

    dtv_dev_t *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(cfg, "host", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(cfg, "ip_address", d->host, sizeof(d->host));
    if (!d->device_id[0] || !d->host[0]) return;

    d->port = (int)plg_json_num(cfg, "port", DTV_DEFAULT_PORT, 1, 65535);
    char ca_raw[32];
    plg_json_str(cfg, "client_addr", ca_raw, sizeof(ca_raw));
    if (!ca_raw[0]) plg_json_str(cfg, "clientAddr", ca_raw, sizeof(ca_raw));
    if (dtv_norm_client_addr(ca_raw, d->client_addr, sizeof(d->client_addr)) != 0) {
        d->client_addr[0] = '\0';
    }

    long pi = plg_json_int(cfg, "poll_interval", 5);
    if (pi < 0) pi = 5;
    if (pi > 0) {
        if (pi < 2) pi = 2;
        if (pi > 60) pi = 60;
    }
    d->poll_interval_s = (int)pi;
    dtv_init_dev(d);
    s_nfound++;
}

static void dtv_inv_done(void) {
    s_last_inv_done_ms = plg_mono_ms();
    int changed = (s_nfound != s_ndevs);
    int removed = 0;
    for (int i = 0; i < s_ndevs; i++) {
        int still_there = 0;
        for (int j = 0; j < s_nfound; j++) {
            if (strcmp(s_devs[i].device_id, s_found[j].device_id) == 0) {
                still_there = 1;
                break;
            }
        }
        if (!still_there) removed = 1;
    }
    for (int i = 0; i < s_nfound; i++) {
        dtv_dev_t *f = &s_found[i];
        dtv_dev_t *old = dtv_find_dev(f->device_id);
        if (old && strcmp(old->host, f->host) == 0 && old->port == f->port &&
            strcmp(old->client_addr, f->client_addr) == 0 &&
            old->poll_interval_s == f->poll_interval_s) {
            *f = *old;
        } else {
            changed = 1;
        }
    }
    if (!changed) return;
    memcpy(s_devs, s_found, sizeof(s_devs));
    s_ndevs = s_nfound;
    dtv_expire_watch();
    dtv_apply_watch();
    if (removed) s_dirty = 1;
    printf("[*] " PLG_ID ": tracking %d device(s)\n", s_ndevs);
}

/* ---- State serialization and reporting ---- */

static void dtv_report_states(int sock_fd) {
    if (!s_has_hub_sock) return;
    uint64_t now = plg_mono_ms();
    if (s_ndevs == 0) {
        if (!s_reported) return;
        s_states_len = 0;
        hub_state_send(sock_fd, PLG_ID);
        s_last_report_ms = now;
        s_dirty = 0;
        s_reported = 0;
        return;
    }

    s_states_len = 0;
    for (int i = 0; i < s_ndevs; i++) {
        dtv_dev_t *d = &s_devs[i];
        long cur_elapsed = -1;
        if (d->available && d->elapsed >= 0) {
            cur_elapsed = d->elapsed;
            if (strcmp(d->playing, "playing") == 0 && d->elapsed_at_ms > 0 && now >= d->elapsed_at_ms) {
                uint64_t adv = (now - d->elapsed_at_ms) / 1000ULL;
                if (adv > 86400ULL) adv = 86400ULL;
                cur_elapsed += (long)adv;
                if (d->duration > 0 && cur_elapsed > d->duration) cur_elapsed = d->duration;
            }
        }

        hub_state_t st = {
            .id = d->device_id,
            .available = d->available,
            .power = d->power,
            .volume = -1,
            .muted = -1,
            .playing = d->playing,
            .app = d->app
        };
        hub_media_t hm = {
            .title = d->title,
            .artist = d->artist,
            .album = d->album,
            .elapsed = cur_elapsed,
            .duration = d->duration > 0 ? d->duration : -1
        };
        size_t tail = (s_cap_np == 1 ? 98 : 0);
        for (int j = i + 1; j < s_ndevs; j++) {
            tail += 132 + strlen(s_devs[j].device_id) + strlen(s_devs[j].app) + (s_cap_np == 1 ? 96 : 0);
        }
        size_t before = s_states_len;
        if (s_cap_media == 0) {
            hub_state_add(&st);
        } else {
            hub_state_add_media(&st, &hm, tail);
        }
        if (s_cap_np == 1 && s_states_len > before && s_states[s_states_len - 1] == '}') {
            const char *ctrls = (d->available && d->has_controls)
                                ? "[\"Play\",\"Pause\",\"PlayPause\",\"Stop\",\"Previous\",\"Next\"]"
                                : "null";
            char extra[128];
            int cn = snprintf(extra, sizeof(extra),
                              ",\"controls\":%s,\"shuffle\":null,\"repeat\":null}", ctrls);
            if (cn > 0 && (size_t)cn < sizeof(extra) &&
                s_states_len - 1 + (size_t)cn + 1 <= sizeof(s_states)) {
                memcpy(s_states + s_states_len - 1, extra, (size_t)cn + 1);
                s_states_len += (size_t)cn - 1;
            }
        }
        if (d->force_report_ms > 0 && now >= d->force_report_ms) {
            d->force_report_ms = 0;
        }
    }

    hub_state_send(sock_fd, PLG_ID);
    s_last_report_ms = now;
    s_dirty = 0;
    s_reported = 1;
}

static void dtv_flush_states(int sock_fd) {
    if (!s_has_hub_sock) return;
    uint64_t now = plg_mono_ms();
    uint64_t since = s_reported ? (now - s_last_report_ms) : REPORT_GAP_MS;
    int force_due = 0;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].force_report_ms > 0 && now >= s_devs[i].force_report_ms) {
            force_due = 1;
            break;
        }
    }
    if ((force_due && since >= REPORT_GAP_MS) ||
        (s_dirty && (since >= REPORT_GAP_MS || (s_ndevs == 0 && s_reported))) ||
        (s_ndevs > 0 && since >= HEARTBEAT_MS)) {
        dtv_report_states(sock_fd);
    }
}

/* ---- Live metadata polling ---- */

static void dtv_apply_tuned(dtv_dev_t *d, const char *resp) {
    char raw_title[128], ep_title[128], callsign[32], rating[32], prog_id[48];
    dtv_json_top_str(resp, "title", raw_title, sizeof(raw_title));
    dtv_json_top_str(resp, "episodeTitle", ep_title, sizeof(ep_title));
    dtv_json_top_str(resp, "callsign", callsign, sizeof(callsign));
    dtv_json_top_str(resp, "rating", rating, sizeof(rating));
    dtv_json_top_str(resp, "programId", prog_id, sizeof(prog_id));

    int has_maj = 0, has_min = 0, has_dur = 0, has_start = 0, has_off = 0;
    int64_t major = dtv_json_top_int64(resp, "major", 0, &has_maj);
    int64_t minor = dtv_json_top_int64(resp, "minor", 0, &has_min);
    int64_t raw_dur = dtv_json_top_int64(resp, "duration", 0, &has_dur);
    int64_t raw_start = dtv_json_top_int64(resp, "startTime", 0, &has_start);
    int64_t raw_off = dtv_json_top_int64(resp, "offset", -1, &has_off);

    int is_rec = dtv_json_top_bool(resp, "isRecording", 0, NULL);
    int is_vod = dtv_json_top_bool(resp, "isVod", 0, NULL);
    int is_ppv = dtv_json_top_bool(resp, "isPpv", 0, NULL);
    int is_off_air = dtv_json_top_bool(resp, "isOffAir", 0, NULL);

    char ch_label[32] = "";
    if (has_maj && major > 0 && major <= 99999) {
        if (has_min && minor > 0 && minor != 65535 && minor <= 99999) {
            snprintf(ch_label, sizeof(ch_label), "%ld-%ld", (long)major, (long)minor);
        } else {
            snprintf(ch_label, sizeof(ch_label), "%ld", (long)major);
        }
    }

    char tmp_app[80];
    if (ch_label[0] && callsign[0]) snprintf(tmp_app, sizeof(tmp_app), "%s %s", ch_label, callsign);
    else if (ch_label[0]) snprintf(tmp_app, sizeof(tmp_app), "%s", ch_label);
    else snprintf(tmp_app, sizeof(tmp_app), "DIRECTV");
    hub_media_text(tmp_app, d->app, sizeof(d->app));

    hub_media_text(raw_title, d->title, sizeof(d->title));

    char tmp_album[192] = "";
    if (ch_label[0] && callsign[0]) {
        snprintf(tmp_album, sizeof(tmp_album), "%s \xC2\xB7 %s", ch_label, callsign);
    } else if (ch_label[0]) {
        snprintf(tmp_album, sizeof(tmp_album), "%s", ch_label);
    } else if (callsign[0]) {
        snprintf(tmp_album, sizeof(tmp_album), "%s", callsign);
    }
    if (rating[0] && strcasecmp(rating, "No Rating") != 0) {
        if (tmp_album[0]) dtv_utf8_append(tmp_album, sizeof(tmp_album), " \xC2\xB7 ");
        dtv_utf8_append(tmp_album, sizeof(tmp_album), rating);
    }
    if (is_rec) dtv_utf8_append(tmp_album, sizeof(tmp_album), tmp_album[0] ? " [REC]" : "[REC]");
    if (is_vod) dtv_utf8_append(tmp_album, sizeof(tmp_album), tmp_album[0] ? " [VOD]" : "[VOD]");
    if (is_ppv) dtv_utf8_append(tmp_album, sizeof(tmp_album), tmp_album[0] ? " [PPV]" : "[PPV]");
    hub_media_text(tmp_album, d->album, sizeof(d->album));

    char clean_ep[128];
    hub_media_text(ep_title, clean_ep, sizeof(clean_ep));
    hub_media_text(clean_ep[0] ? clean_ep : d->album, d->artist, sizeof(d->artist));

    if (has_dur && raw_dur > 0 && raw_dur <= 2147483647LL) d->duration = (int)raw_dur;
    else d->duration = -1;

    int valid_off = has_off && raw_off >= 0 && (d->duration <= 0 || raw_off <= (int64_t)d->duration);
    char prog_key[168];
    if (prog_id[0]) snprintf(prog_key, sizeof(prog_key), "p:%s|%s", prog_id, ch_label);
    else snprintf(prog_key, sizeof(prog_key), "t:%s|%s", ch_label, d->title);

    uint64_t now_ms = plg_mono_ms();
    int is_paused = 0;
    if (!is_off_air && valid_off) {
        if (d->prev_offset >= 0 && raw_off == (int64_t)d->prev_offset &&
            strcmp(prog_key, d->prev_prog_key) == 0) {
            if (now_ms >= d->prev_offset_ms && now_ms - d->prev_offset_ms >= 1000ULL) {
                is_paused = 1;
            }
        } else {
            d->prev_offset = (int)raw_off;
            d->prev_offset_ms = now_ms;
            snprintf(d->prev_prog_key, sizeof(d->prev_prog_key), "%s", prog_key);
        }
    } else {
        d->prev_offset = -1;
        d->prev_offset_ms = 0;
        d->prev_prog_key[0] = '\0';
    }
    snprintf(d->playing, sizeof(d->playing), "%s",
             is_off_air ? "idle" : (is_paused ? "paused" : "playing"));

    int64_t now_unix = (int64_t)time(NULL);
    if (valid_off) {
        d->elapsed = (int)raw_off;
        d->elapsed_at_ms = now_ms;
    } else if (has_start && raw_start > 0 && now_unix >= raw_start &&
               (d->duration <= 0 || now_unix - raw_start <= (int64_t)d->duration)) {
        d->elapsed = (int)(now_unix - raw_start);
        d->elapsed_at_ms = now_ms;
    } else {
        d->elapsed = -1;
        d->elapsed_at_ms = 0;
    }
    d->has_controls = is_off_air ? 0 : 1;
}

static int dtv_net_up(const char *host, int port, int abort_fd) {
    struct in_addr addr;
    int rrc = dtv_resolve_abortable(host, &addr, plg_mono_ms() + 500, abort_fd);
    if (rrc == DTV_ABORTED) return DTV_ABORTED;
    if (rrc != 0) {
        if (inet_pton(AF_INET, "192.0.2.1", &addr) != 1) return 1;
    }
    int pfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (pfd < 0) return 1;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)(port > 0 ? port : DTV_DEFAULT_PORT));
    sin.sin_addr = addr;
    int up = 1;
    if (connect(pfd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
        up = NET_UP(pfd);
    } else if (errno == ENETUNREACH || errno == EHOSTUNREACH) {
        up = 0;
    }
    close(pfd);
    return up;
}

static void dtv_probe_caps(void) {
    if (s_ndevs <= 0 || !s_has_hub_sock) return;
    if (s_cap_media >= 0 && s_cap_np >= 0) return;
    uint64_t now = plg_mono_ms();
    if (now < s_cap_next_ms) return;
    int prev_media = s_cap_media;
    int prev_np = s_cap_np;
    if (s_cap_media < 0) s_cap_media = hub_capability("device_state_media");
    if (s_cap_np < 0) s_cap_np = hub_capability("now_playing");
    if (s_cap_media < 0 || s_cap_np < 0) {
        s_cap_next_ms = plg_mono_ms() + CAP_RETRY_MS;
    }
    if (prev_np != 1 && s_cap_np == 1 && !s_watch_active) {
        for (int i = 0; i < s_ndevs; i++) {
            if (!s_devs[i].watched) {
                dtv_clear_media(&s_devs[i], "");
                s_dirty = 1;
            }
        }
    }
    if (s_reported && (s_cap_media != prev_media || s_cap_np != prev_np)) {
        s_dirty = 1;
    }
}

static void dtv_expire_watch(void) {
    if (s_cap_np != 1 || !s_watch_active) return;
    if (plg_mono_ms() - s_watch_seen_ms < WATCH_EXPIRY_MS) return;
    s_watch_active = 0;
    s_watch_has_msg = 0;
    s_watch_buf[0] = '\0';
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].watched) {
            s_devs[i].watched = 0;
            dtv_clear_media(&s_devs[i], "");
            s_dirty = 1;
        }
    }
}

static void dtv_start_pwr_watch(dtv_dev_t *d, const char *want) {
    if (!d || d->poll_interval_s <= 0) return;
    uint64_t now = plg_mono_ms();
    d->pwr_watch_until_ms = now + DTV_PWR_WATCH_MS;
    snprintf(d->pwr_watch_from, sizeof(d->pwr_watch_from), "%s", d->power);
    snprintf(d->pwr_watch_want, sizeof(d->pwr_watch_want), "%s", want ? want : "");
    uint64_t soon = now + DTV_PWR_POLL_MS;
    if (d->next_poll_ms == 0 || d->next_poll_ms > soon) d->next_poll_ms = soon;
}

static int dtv_poll_device(int abort_fd, dtv_dev_t *d) {
    char path[96], resp[4096];
    dtv_dev_t next = *d;
    uint64_t poll_ms = (uint64_t)next.poll_interval_s * 1000ULL;
    if (s_cap_np == 1 && !next.watched && poll_ms < 25000ULL) {
        poll_ms = 25000ULL;
    }

    dtv_build_path_ca(path, sizeof(path), "/info/mode", d->client_addr);
    int code = dtv_http_get(d->host, d->port, path, resp, sizeof(resp), DTV_POLL_MS, abort_fd);
    if (code == DTV_ABORTED) {
        d->next_poll_ms = plg_mono_ms() + DTV_RETRY_MS;
        return DTV_ABORTED;
    }
    if (code < 0) {
        int up = dtv_net_up(d->host, d->port, abort_fd);
        if (up == DTV_ABORTED) {
            d->next_poll_ms = plg_mono_ms() + DTV_RETRY_MS;
            return DTV_ABORTED;
        }
        if (!up) {
            d->next_poll_ms = plg_mono_ms() + poll_ms;
            return 0;
        }
    }

    int failed = 0;
    int has_mode = 0;
    int64_t mode = (code >= 200 && code < 300) ? dtv_json_top_int64(resp, "mode", -1, &has_mode) : -1;
    if (!has_mode || (mode != 0 && mode != 1)) {
        failed = 1;
    } else if (mode == 1) {
        next.available = 1;
        snprintf(next.power, sizeof(next.power), "off");
        dtv_clear_media(&next, (s_cap_np == 1 && !next.watched) ? "" : "idle");
    } else {
        next.available = 1;
        snprintf(next.power, sizeof(next.power), "on");
        if (s_cap_np == 1 && !next.watched) {
            dtv_clear_media(&next, "");
        } else {
            dtv_build_path_ca(path, sizeof(path), "/tv/getTuned", d->client_addr);
            int tcode = dtv_http_get(d->host, d->port, path, resp, sizeof(resp), DTV_POLL_MS, abort_fd);
            if (tcode == DTV_ABORTED) {
                d->next_poll_ms = plg_mono_ms() + DTV_RETRY_MS;
                return DTV_ABORTED;
            }
            if (tcode < 0) {
                int up = dtv_net_up(d->host, d->port, abort_fd);
                if (up == DTV_ABORTED) {
                    d->next_poll_ms = plg_mono_ms() + DTV_RETRY_MS;
                    return DTV_ABORTED;
                }
                if (!up) {
                    d->next_poll_ms = plg_mono_ms() + poll_ms;
                    return 0;
                }
                failed = 1;
            } else if (tcode != 200) {
                dtv_clear_media(&next, "idle");
            } else {
                dtv_apply_tuned(&next, resp);
            }
        }
    }

    uint64_t now = plg_mono_ms();
    if (failed) {
        if (d->known && d->available && d->fail_count == 0) {
            d->fail_count = 1;
            d->next_poll_ms = now + 1000ULL;
            return 0;
        }
        next.available = 0;
        next.fail_count = (d->fail_count < 2) ? d->fail_count + 1 : 2;
        next.pwr_watch_until_ms = 0;
        next.pwr_watch_want[0] = '\0';
        snprintf(next.power, sizeof(next.power), "unknown");
        dtv_clear_media(&next, "");
        next.next_poll_ms = now + poll_ms;
    } else {
        next.fail_count = 0;
        if (next.pwr_watch_until_ms > 0) {
            int done = 0;
            if (next.pwr_watch_want[0] && strcmp(next.power, next.pwr_watch_want) == 0) {
                done = 1;
            } else if ((strcmp(next.pwr_watch_from, "on") == 0 || strcmp(next.pwr_watch_from, "off") == 0) &&
                       strcmp(next.power, next.pwr_watch_from) != 0 && strcmp(next.power, "unknown") != 0) {
                done = 1;
            } else if (strcmp(next.pwr_watch_from, "unknown") == 0 && !next.pwr_watch_want[0] &&
                       strcmp(next.power, "unknown") != 0) {
                done = 1;
            }
            if (done || now >= next.pwr_watch_until_ms) {
                next.pwr_watch_until_ms = 0;
                next.pwr_watch_want[0] = '\0';
                next.next_poll_ms = now + poll_ms;
            } else {
                next.next_poll_ms = now + DTV_PWR_POLL_MS;
            }
        } else {
            next.next_poll_ms = now + poll_ms;
        }
    }

    next.known = 1;
    if (dtv_dev_changed(d, &next, now)) s_dirty = 1;
    *d = next;
    return 0;
}

static void dtv_poll_next(int sock_fd) {
    uint64_t now = plg_mono_ms();
    int pick = -1;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].poll_interval_s <= 0) continue;
        if (now < s_devs[i].next_poll_ms) continue;
        if (pick < 0 || s_devs[i].next_poll_ms < s_devs[pick].next_poll_ms) pick = i;
    }
    if (pick >= 0) dtv_poll_device(sock_fd, &s_devs[pick]);
}

/* ---- SHEF command execution ---- */

static int dtv_send_shef_cmd(const char *host, int port, const char *path, char *err_msg, size_t err_sz) {
    char resp[2048];
    int code = dtv_http_get(host, port, path, resp, sizeof(resp), DTV_CMD_MS, -1);
    if (code == DTV_UNCERTAIN) return DTV_UNCERTAIN;
    if (code < 0) {
        if (err_msg && err_sz) snprintf(err_msg, err_sz, "receiver unreachable");
        return DTV_ERR;
    }
    if (code < 200 || code >= 300) {
        if (err_msg && err_sz) snprintf(err_msg, err_sz, "HTTP %d", code);
        return DTV_ERR;
    }
    return dtv_json_status_check(resp, err_msg, err_sz);
}

/* ---- Pairing / discovery ---- */

static void dtv_parse_locations(const char *json, char *summary, size_t sum_sz) {
    summary[0] = '\0';
    const char *arr = dtv_json_top_find(json, "locations");
    if (!arr || *arr != '[') return;

    const size_t reserve = 20;
    size_t slen = 0;
    int total = 0, shown = 0, full = 0;
    const char *p = arr + 1;
    for (;;) {
        p = dtv_skip_ws(p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == ']' || !*p) break;
        if (*p != '{') {
            p = dtv_json_skip_val(p);
            continue;
        }
        const char *obj_end = dtv_json_skip_val(p);
        size_t olen = (size_t)(obj_end - p);
        if (olen < 512) {
            char obj[512], loc_name[64], ca_raw[32], ca_norm[17];
            memcpy(obj, p, olen);
            obj[olen] = '\0';
            dtv_json_top_str(obj, "locationName", loc_name, sizeof(loc_name));
            dtv_json_top_str(obj, "clientAddr", ca_raw, sizeof(ca_raw));
            if (dtv_norm_client_addr(ca_raw, ca_norm, sizeof(ca_norm)) == 0) {
                const char *disp_ca = ca_norm[0] ? ca_norm : "0";
                char item[96];
                if (loc_name[0]) snprintf(item, sizeof(item), "%s = %s", loc_name, disp_ca);
                else snprintf(item, sizeof(item), "%s", disp_ca);
                total++;
                if (!full) {
                    size_t need = (shown ? 2 : 0) + strlen(item);
                    if (slen + need + reserve < sum_sz) {
                        if (shown) {
                            memcpy(summary + slen, ", ", 2);
                            slen += 2;
                        }
                        size_t ilen = strlen(item);
                        memcpy(summary + slen, item, ilen);
                        slen += ilen;
                        summary[slen] = '\0';
                        shown++;
                    } else {
                        full = 1;
                    }
                }
            }
        }
        p = obj_end;
    }
    if (total > shown && sum_sz > slen + 1) {
        snprintf(summary + slen, sum_sz - slen, " (+%d more)", total - shown);
    }
}

static void dtv_reply(int sock_fd, const plg_msg_t *m, int ok, const char *reason) {
    if (!m || !m->id[0]) return;
    char short_rsn[128] = "";
    if (reason && reason[0]) {
        dtv_utf8_copy(short_rsn, sizeof(short_rsn), reason);
    }
    plg_reply(sock_fd, m, ok, short_rsn);
}

static void dtv_handle_pair(int sock_fd, const plg_msg_t *m, int port) {
    if (!m->host[0]) {
        const char *msg = "Enter the DIRECTV receiver or Genie server IP address first.";
        plg_status(PLG_ID, 0, m->action, "error", msg, "");
        dtv_reply(sock_fd, m, 0, msg);
        return;
    }

    char ver_resp[2048], loc_resp[4096], ver[32] = "";
    int vcode = dtv_http_get(m->host, port, "/info/getVersion", ver_resp, sizeof(ver_resp), DTV_PAIR_MS, -1);
    if (vcode < 0) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "No answer from %s:%d. Check the IP address, port, and that the receiver is powered on.",
                 m->host, port);
        plg_status(PLG_ID, 0, m->action, "error", msg, "");
        dtv_reply(sock_fd, m, 0, msg);
        return;
    }
    if (vcode < 200 || vcode >= 300 || dtv_json_status_check(ver_resp, NULL, 0) != 0) {
        char msg[320];
        snprintf(msg, sizeof(msg),
                 "SHEF check failed on %s:%d (HTTP %d). On your receiver, enable: "
                 "Menu -> Settings -> Whole-Home -> External Device -> Allow.",
                 m->host, port, vcode);
        plg_status(PLG_ID, 0, m->action, "error", msg, "");
        dtv_reply(sock_fd, m, 0, msg);
        return;
    }
    dtv_json_top_str(ver_resp, "version", ver, sizeof(ver));

    int lcode = dtv_http_get(m->host, port, "/info/getLocations", loc_resp, sizeof(loc_resp), DTV_PAIR_MS, -1);
    if (lcode < 0) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "No answer from %s:%d. Check the IP address, port, and that the receiver is powered on.",
                 m->host, port);
        plg_status(PLG_ID, 0, m->action, "error", msg, "");
        dtv_reply(sock_fd, m, 0, msg);
        return;
    }
    if (lcode < 200 || lcode >= 300 || dtv_json_status_check(loc_resp, NULL, 0) != 0) {
        char msg[320];
        snprintf(msg, sizeof(msg),
                 "SHEF /info/getLocations failed on %s:%d (HTTP %d). On your receiver, enable: "
                 "Menu -> Settings -> Whole-Home -> External Device -> Allow.",
                 m->host, port, lcode);
        plg_status(PLG_ID, 0, m->action, "error", msg, "");
        dtv_reply(sock_fd, m, 0, msg);
        return;
    }

    char locs[280];
    dtv_parse_locations(loc_resp, locs, sizeof(locs));

    char msg[448];
    if (ver[0] && locs[0]) {
        snprintf(msg, sizeof(msg), "Connected (SHEF v%s). Clients: %s", ver, locs);
    } else if (ver[0]) {
        snprintf(msg, sizeof(msg), "Connected (SHEF v%s). No client locations reported.", ver);
    } else if (locs[0]) {
        snprintf(msg, sizeof(msg), "Connected to SHEF. Clients: %s", locs);
    } else {
        snprintf(msg, sizeof(msg), "Connected to DIRECTV SHEF on %s:%d.", m->host, port);
    }

    char host_esc[140], cfg[240];
    plg_json_escape(m->host, host_esc, sizeof(host_esc));
    snprintf(cfg, sizeof(cfg), "\"host\": \"%s\", \"port\": %d", host_esc, port);

    plg_status(PLG_ID, 1, m->action, "done", msg, cfg);
    dtv_reply(sock_fd, m, 1, msg);
}

/* ---- Message queue (cancel queued repeats on release) ---- */

static void dtv_q_drain(int fd) {
    while (s_q_count < DTV_Q_MAX) {
        int idx = (s_q_head + s_q_count) % DTV_Q_MAX;
        ssize_t n = recv(fd, s_q[idx].data, sizeof(s_q[idx].data) - 1, MSG_DONTWAIT);
        if (n < 0) break;
        if (n == 0) continue;
        s_q[idx].data[n] = '\0';
        s_q_count++;
    }
}

static int dtv_q_pop(char *out, size_t out_sz) {
    if (s_q_count <= 0) return 0;
    dtv_qitem_t *it = &s_q[s_q_head];
    size_t len = strlen(it->data);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, it->data, len);
    out[len] = '\0';
    s_q_head = (s_q_head + 1) % DTV_Q_MAX;
    s_q_count--;
    return 1;
}

static int dtv_q_has_release(const char *dev_id, const char *cmd) {
    for (int i = 0; i < s_q_count; i++) {
        const char *q = s_q[(s_q_head + i) % DTV_Q_MAX].data;
        char ev[32], type_b[32];
        if (plg_event(q, ev, sizeof(ev))) continue;
        if (dtv_json_top_str(q, "type", type_b, sizeof(type_b)) && strcmp(type_b, "media_watch") == 0) continue;
        char q_dev[64], q_cmd[64], q_act[24];
        plg_json_str(q, "device_id", q_dev, sizeof(q_dev));
        plg_json_str(q, "command", q_cmd, sizeof(q_cmd));
        plg_json_str(q, "action", q_act, sizeof(q_act));
        if (strcmp(q_dev, dev_id) == 0 && strcasecmp(q_cmd, cmd) == 0) {
            if (strcmp(q_act, "release") == 0) return 1;
            if (strcmp(q_act, "press") == 0 || strcmp(q_act, "tap") == 0 || !q_act[0]) return 0;
        }
    }
    return 0;
}

/* ---- Message dispatch ---- */

static int dtv_should_quick_repoll(const char *shef_key, int is_tune) {
    if (is_tune) return 1;
    return strcmp(shef_key, "chanup") == 0 || strcmp(shef_key, "chandown") == 0 ||
           strcmp(shef_key, "prev") == 0 || strcmp(shef_key, "poweron") == 0 ||
           strcmp(shef_key, "poweroff") == 0 || strcmp(shef_key, "power") == 0 ||
           strcmp(shef_key, "play") == 0 || strcmp(shef_key, "pause") == 0 ||
           strcmp(shef_key, "stop") == 0 || strcmp(shef_key, "select") == 0;
}

static int dtv_is_event_repoll_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return 0;
    if (strncasecmp(cmd, "Tune:", 5) == 0) return 1;
    char key[36];
    int oneshot = 0;
    if (dtv_map_key(cmd, key, sizeof(key), &oneshot) != 0) return 0;
    return dtv_should_quick_repoll(key, 0) ||
           strcmp(key, "rew") == 0 || strcmp(key, "ffwd") == 0 ||
           strcmp(key, "replay") == 0 || strcmp(key, "advance") == 0 ||
           strcmp(key, "record") == 0;
}

static void dtv_handle_event(const char *buf, const char *ev) {
    if (strcmp(ev, "config_changed") == 0) {
        if (plg_json_has(buf, "files", "devices")) {
            if (s_inv.fd < 0) s_inv.next = 0;
            else s_inv_reload = 1;
        }
        return;
    }
    if (strcmp(ev, "command_sent") == 0) {
        char dev_id[64] = "", pwr[16] = "", cmd[64] = "";
        plg_json_str(buf, "device", dev_id, sizeof(dev_id));
        plg_json_str(buf, "power", pwr, sizeof(pwr));
        plg_json_str(buf, "command", cmd, sizeof(cmd));

        int is_pwr_on_off = (strcmp(pwr, "on") == 0 || strcmp(pwr, "off") == 0);
        int is_pwr_toggle = (strcmp(pwr, "toggle") == 0);
        int is_pwr_evt = is_pwr_on_off || is_pwr_toggle;
        int is_own_cmd = dtv_is_event_repoll_cmd(cmd);
        char mapped_key[36] = "";
        int oneshot = 0;
        int cmd_is_pwr = 0;
        if (cmd[0] && dtv_map_key(cmd, mapped_key, sizeof(mapped_key), &oneshot) == 0) {
            if (strcmp(mapped_key, "poweron") == 0 || strcmp(mapped_key, "poweroff") == 0 ||
                strcmp(mapped_key, "power") == 0) {
                cmd_is_pwr = 1;
            }
        }
        uint64_t now = plg_mono_ms();

        for (int i = 0; i < s_ndevs; i++) {
            dtv_dev_t *d = &s_devs[i];
            int is_own = (dev_id[0] && strcmp(dev_id, d->device_id) == 0);
            int is_linked = (!is_own && plg_json_has(buf, "linkedTo", d->device_id));
            if (!is_own && !is_linked) continue;

            if (is_pwr_evt || (is_own && cmd_is_pwr)) {
                /* Reading after a toggle only polls and never sends a command. */
                const char *want = is_pwr_on_off ? pwr
                                 : (strcmp(mapped_key, "poweron") == 0 ? "on"
                                 : (strcmp(mapped_key, "poweroff") == 0 ? "off" : ""));
                dtv_start_pwr_watch(d, want);
            } else if (is_own && is_own_cmd && d->poll_interval_s > 0) {
                d->next_poll_ms = now + DTV_QUICK_MS;
            }
            if (is_own && is_pwr_on_off) {
                d->force_report_ms = now + 2300ULL;
            }
        }
        return;
    }
}

static void dtv_handle_media_watch(const char *buf) {
    int active = dtv_json_top_bool(buf, "active", 0, NULL);
    s_watch_seen_ms = plg_mono_ms();
    s_watch_active = active;
    s_watch_has_msg = 1;
    if (active) {
        snprintf(s_watch_buf, sizeof(s_watch_buf), "%s", buf);
    } else {
        s_watch_buf[0] = '\0';
    }
    dtv_apply_watch();
}

static void dtv_handle_control(int sock_fd, const char *buf, const plg_msg_t *m, const char *ctrl, int port) {
    dtv_dev_t *tracked = dtv_find_dev(m->device_id);
    const char *shef_key = NULL;
    if (strcmp(ctrl, "Play") == 0) shef_key = "play";
    else if (strcmp(ctrl, "Pause") == 0) shef_key = "pause";
    else if (strcmp(ctrl, "PlayPause") == 0) {
        shef_key = (tracked && strcmp(tracked->playing, "paused") == 0) ? "play" : "pause";
    } else if (strcmp(ctrl, "Stop") == 0) shef_key = "stop";
    else if (strcmp(ctrl, "Previous") == 0) shef_key = "replay";
    else if (strcmp(ctrl, "Next") == 0) shef_key = "advance";
    else {
        dtv_reply(sock_fd, m, 0, "unsupported control");
        return;
    }

    const char *host = m->host[0] ? m->host : (tracked ? tracked->host : "");
    if (!m->host[0] && tracked) port = tracked->port;
    if (!host[0]) {
        if (plg_once(m)) dtv_reply(sock_fd, m, 0, "no host configured");
        return;
    }

    char ca_raw[32], ca[17];
    plg_json_str(buf, "client_addr", ca_raw, sizeof(ca_raw));
    if (!ca_raw[0]) plg_json_str(buf, "clientAddr", ca_raw, sizeof(ca_raw));
    if (ca_raw[0]) {
        if (dtv_norm_client_addr(ca_raw, ca, sizeof(ca)) != 0) {
            if (plg_once(m)) dtv_reply(sock_fd, m, 0, "invalid client_addr");
            return;
        }
    } else if (!m->host[0] && tracked) {
        snprintf(ca, sizeof(ca), "%s", tracked->client_addr);
    } else {
        ca[0] = '\0';
    }

    if (!plg_once(m)) {
        dtv_reply(sock_fd, m, 1, "");
        return;
    }

    char base[96], path[128], err[128] = "";
    snprintf(base, sizeof(base), "/remote/processKey?key=%s&hold=keyPress", shef_key);
    dtv_build_path_ca(path, sizeof(path), base, ca);
    int rc = dtv_send_shef_cmd(host, port, path, err, sizeof(err));
    if ((rc == 0 || rc == DTV_UNCERTAIN) && tracked && tracked->poll_interval_s > 0) {
        tracked->next_poll_ms = plg_mono_ms() + DTV_QUICK_MS;
    }
    if (rc == DTV_UNCERTAIN) return;
    int ok = (rc == 0);
    dtv_reply(sock_fd, m, ok, ok ? "" : err);
}

static void dtv_handle_msg(int sock_fd, const char *buf) {
    /* Step A: Hub events before plg_parse() */
    char ev[64];
    if (plg_event(buf, ev, sizeof(ev))) {
        dtv_handle_event(buf, ev);
        return;
    }

    /* Step B: media_watch before plg_parse() */
    char type_buf[32];
    if (dtv_json_top_str(buf, "type", type_buf, sizeof(type_buf)) &&
        strcmp(type_buf, "media_watch") == 0) {
        dtv_handle_media_watch(buf);
        return;
    }

    /* Step C: app/setup safely rejected without scanning params */
    char top_cmd[32];
    if (dtv_json_top_str(buf, "command", top_cmd, sizeof(top_cmd)) &&
        (strcmp(top_cmd, "app") == 0 || strcmp(top_cmd, "setup") == 0)) {
        plg_msg_t m;
        memset(&m, 0, sizeof(m));
        dtv_json_top_str(buf, "id", m.id, sizeof(m.id));
        if (!m.id[0]) dtv_json_top_str(buf, "request_id", m.id, sizeof(m.id));
        dtv_reply(sock_fd, &m, 0, "unsupported");
        return;
    }

    plg_msg_t m;
    plg_parse(buf, &m);
    if (!m.id[0]) dtv_json_top_str(buf, "request_id", m.id, sizeof(m.id));

    int port = (int)plg_json_num(buf, "port", DTV_DEFAULT_PORT, 1, 65535);

    if (plg_streq(m.action, "start_pair") || plg_streq(m.action, "finish_pair")) {
        if (!m.command[0] || plg_streq(m.command, "pair")) {
            dtv_handle_pair(sock_fd, &m, port);
        } else {
            dtv_reply(sock_fd, &m, 0, "unknown command");
        }
        return;
    }

    if (m.stale) return;

    char ts_s[24];
    plg_json_str(buf, "ts", ts_s, sizeof(ts_s));
    uint64_t ts_ms = strtoull(ts_s, NULL, 10);
    if (!m.is_release && ts_ms > 0 && plg_mono_ms() > ts_ms + DTV_STALE_CMD_MS) {
        if (plg_once(&m)) dtv_reply(sock_fd, &m, 0, "command expired");
        return;
    }

    char ctrl[32] = "";
    dtv_json_top_str(buf, "control", ctrl, sizeof(ctrl));
    if (ctrl[0]) {
        dtv_handle_control(sock_fd, buf, &m, ctrl, port);
        return;
    }

    if (!m.command[0]) {
        dtv_reply(sock_fd, &m, 0, "unknown command");
        return;
    }
    if (!m.host[0]) {
        if (plg_once(&m)) dtv_reply(sock_fd, &m, 0, "no host configured");
        return;
    }

    /* Unknown device_id triggers immediate inventory refresh (rate-limited). */
    dtv_dev_t *tracked = dtv_find_dev(m.device_id);
    if (m.device_id[0] && !tracked && s_inv.fd < 0 && !m.is_repeat) {
        if (s_last_inv_done_ms == 0 || plg_mono_ms() - s_last_inv_done_ms >= 2000) {
            s_inv.next = 0;
        }
    }

    char ca_raw[32], ca[17];
    plg_json_str(buf, "client_addr", ca_raw, sizeof(ca_raw));
    if (!ca_raw[0]) plg_json_str(buf, "clientAddr", ca_raw, sizeof(ca_raw));
    if (dtv_norm_client_addr(ca_raw, ca, sizeof(ca)) != 0) {
        if (plg_once(&m)) dtv_reply(sock_fd, &m, 0, "invalid client_addr");
        return;
    }

    int major = 0, minor = 0, has_minor = 0;
    if (dtv_parse_tune(m.command, &major, &minor, &has_minor) == 0) {
        if (!plg_once(&m)) {
            dtv_reply(sock_fd, &m, 1, "");
            return;
        }
        char base[64], path[96], err[128] = "";
        if (has_minor) snprintf(base, sizeof(base), "/tv/tune?major=%d&minor=%d", major, minor);
        else snprintf(base, sizeof(base), "/tv/tune?major=%d", major);
        dtv_build_path_ca(path, sizeof(path), base, ca);
        int rc = dtv_send_shef_cmd(m.host, port, path, err, sizeof(err));
        if ((rc == 0 || rc == DTV_UNCERTAIN) && tracked && tracked->poll_interval_s > 0) {
            tracked->next_poll_ms = plg_mono_ms() + DTV_QUICK_MS;
        }
        if (rc == DTV_UNCERTAIN) return;
        int ok = (rc == 0);
        dtv_reply(sock_fd, &m, ok, ok ? "" : err);
        return;
    }

    char shef_key[36];
    int repeatable = 0;
    if (dtv_map_key(m.command, shef_key, sizeof(shef_key), &repeatable) != 0) {
        printf("[-] " PLG_ID ": unknown command %s\n", m.command);
        dtv_reply(sock_fd, &m, 0, "unknown command");
        return;
    }

    if (strcasecmp(m.command, "PlayPause") == 0 && tracked && strcmp(tracked->playing, "paused") == 0) {
        snprintf(shef_key, sizeof(shef_key), "play");
    }

    /* Always use hold=keyPress: DIRECTV HS17 / Gemini clients auto-repeat or double-trigger
     * on keyDown/keyUp during a single tap. Repeatable nav/channel/ffwd/rew keys repeat via
     * Hub repeat datagrams; all other keys act once per press and ignore repeat/release. */
    if (m.is_release || (m.is_repeat && !repeatable)) {
        dtv_reply(sock_fd, &m, 1, "");
        return;
    }

    if (m.is_repeat && repeatable) {
        dtv_q_drain(sock_fd);
        if (dtv_q_has_release(m.device_id, m.command)) return;
    }

    char base[96], path[128], err[128] = "";
    snprintf(base, sizeof(base), "/remote/processKey?key=%s&hold=keyPress", shef_key);
    dtv_build_path_ca(path, sizeof(path), base, ca);
    int rc = dtv_send_shef_cmd(m.host, port, path, err, sizeof(err));
    if (tracked && (rc == 0 || rc == DTV_UNCERTAIN)) {
        if (strcmp(shef_key, "poweron") == 0) dtv_start_pwr_watch(tracked, "on");
        else if (strcmp(shef_key, "poweroff") == 0) dtv_start_pwr_watch(tracked, "off");
        else if (strcmp(shef_key, "power") == 0) dtv_start_pwr_watch(tracked, "");
        else if (tracked->poll_interval_s > 0 && dtv_should_quick_repoll(shef_key, 0)) {
            tracked->next_poll_ms = plg_mono_ms() + DTV_QUICK_MS;
        }
    }
    if (rc == DTV_UNCERTAIN) return;
    int ok = (rc == 0);
    if (plg_once(&m)) dtv_reply(sock_fd, &m, ok, ok ? "" : err);
}

/* ---- Main loop ---- */

static void dtv_min_deadline(int *timeout_ms, uint64_t now, uint64_t deadline) {
    if (now >= deadline) {
        *timeout_ms = 0;
        return;
    }
    uint64_t rem = deadline - now;
    if (rem < (uint64_t)*timeout_ms) *timeout_ms = (int)rem;
}

static int dtv_calc_poll_timeout(void) {
    if (s_q_count > 0) return 0;
    uint64_t now = plg_mono_ms();
    int timeout_ms = 60000;

    if (s_inv.fd < 0) dtv_min_deadline(&timeout_ms, now, s_inv.next);
    else dtv_min_deadline(&timeout_ms, now, s_inv.deadline);

    if (s_ndevs > 0 && s_has_hub_sock) {
        if (s_cap_media < 0 || s_cap_np < 0) dtv_min_deadline(&timeout_ms, now, s_cap_next_ms);
        if (s_cap_np == 1 && s_watch_active) dtv_min_deadline(&timeout_ms, now, s_watch_seen_ms + WATCH_EXPIRY_MS);
        if (s_reported) dtv_min_deadline(&timeout_ms, now, s_last_report_ms + HEARTBEAT_MS);
    }

    uint64_t gap_at = s_reported ? (s_last_report_ms + REPORT_GAP_MS) : 0;
    for (int i = 0; i < s_ndevs; i++) {
        if (s_devs[i].force_report_ms > 0) {
            uint64_t due = s_devs[i].force_report_ms > gap_at ? s_devs[i].force_report_ms : gap_at;
            dtv_min_deadline(&timeout_ms, now, due);
        }
        if (s_devs[i].poll_interval_s > 0) dtv_min_deadline(&timeout_ms, now, s_devs[i].next_poll_ms);
    }

    if (s_dirty && s_has_hub_sock) {
        if (s_ndevs == 0 && s_reported) return 0;
        dtv_min_deadline(&timeout_ms, now, gap_at);
    }
    return timeout_ms;
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, PLG_ID, path, sizeof(path));
    if (fd < 0) return 1;

    const char *hs = getenv("HARMONY_HUB_SOCKET");
    s_has_hub_sock = (hs && hs[0]);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = plg_on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    char buf[4096];
    while (plg_running) {
        if (s_inv.fd < 0 && plg_mono_ms() >= s_inv.next) {
            s_nfound = 0;
            inv_start(&s_inv);
        }

        int timeout_ms = dtv_calc_poll_timeout();
        struct pollfd p[2] = {
            {.fd = fd, .events = POLLIN},
            {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}
        };
        int r = poll(p, s_inv.fd >= 0 ? 2 : 1, timeout_ms);
        if (r < 0 && errno != EINTR) break;

        if (r > 0 && (p[0].revents & POLLIN)) {
            dtv_q_drain(fd);
        }
        while (plg_running && dtv_q_pop(buf, sizeof(buf))) {
            dtv_handle_msg(fd, buf);
            if (s_q_count == 0) dtv_q_drain(fd);
        }

        if (s_inv.fd >= 0 && inv_step(&s_inv, r > 0 ? p[1].revents : 0, dtv_inv_device)) {
            dtv_inv_done();
            if (s_inv_reload) {
                s_inv_reload = 0;
                s_inv.next = 0;
            } else {
                s_inv.next = plg_mono_ms() + (plg_event_on("config_changed") ? 60000ULL : 30000ULL);
            }
        } else if (s_inv.fd < 0 && s_inv_reload) {
            s_inv_reload = 0;
            s_inv.next = 0;
        }
        if (plg_running) dtv_probe_caps();
        if (plg_running) dtv_expire_watch();
        if (plg_running) dtv_poll_next(fd);
        if (plg_running) dtv_flush_states(fd);
    }

    if (s_inv.fd >= 0) close(s_inv.fd);
    close(fd);
    unlink(path);
    printf("[*] " PLG_ID ": stopped\n");
    return 0;
}
