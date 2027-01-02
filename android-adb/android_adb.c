/* Android ADB plugin: Android TV, Google TV, Fire TV and other Android devices over ADB on TCP
 * (port 5555), with the Hub's BearSSL for the RSA authentication. One connection is kept open;
 * each command is one "shell:" stream. A command the device has taken is never sent again.
 *
 * Keys go through a virtual remote when the device has Android's "hid" tool (Android 7 and
 * later): one long-lived "shell:hid -" stream registers a consumer-control HID device over
 * /dev/uhid, and each key is then a small report with a real key-down and key-up. "input keyevent"
 * starts a Java VM for every key (about 0.3 s before the key lands, 0.7 s busy); a report lands in
 * about 20 ms, and a held button repeats on the device as a real remote does. A device without the
 * tool, or where it fails, gets "input keyevent", and the remote is tried again later. */
static int is_input_cmd(const char *cmd);
#define HUB_INPUTS is_input_cmd
#include "hub_devices.h"
#include "events.h"
#include "wol.h"
#include "adb_proto.h"
#include <sys/mman.h>

static void *tmp_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void tmp_free(void *p, size_t n) { if (p) munmap(p, n); }

#define ID "android-adb"
#ifndef ADB_MAX_DEVS
#define ADB_MAX_DEVS 8
#endif
#ifndef ADB_STATE_INTERVAL_MS
#define ADB_STATE_INTERVAL_MS 15000
#endif
#ifndef ADB_OFFLINE_MAX_MS
#define ADB_OFFLINE_MAX_MS 120000
#endif
#define ADB_BURST_MS 15000
#define ADB_BURST_STEP_MS 500
#define ADB_STILL_MS 2500
#define ADB_DEFAULT_PORT 5555
/* Connect, and the device's answer that it took a command */
#ifndef REPLY_MS
#define REPLY_MS 3500
#endif
/* A command that still runs after this is stopped: the plugin has other buttons to serve */
#ifndef RUN_MS
#define RUN_MS 10000
#endif
/* The user accepts the key on the screen */
#ifndef PAIR_MS
#define PAIR_MS 45000
#endif
/* Printed after the command with its exit status */
#define EXIT_MARK "HNG_EXIT="
/* A key held down on the virtual remote with no repeat or release from the Hub for this long is
 * released (a lost release must not leave it repeating on the device) */
#ifndef HOLD_MS
#define HOLD_MS 600
#endif
/* A device where the virtual remote failed gets "input keyevent" for this long */
#ifndef HID_RETRY_MS
#define HID_RETRY_MS 600000
#endif

/* The virtual remote: one Consumer Control collection with a single 16-bit usage, so the device
 * sees a remote (a keyboard without letters: the on-screen keyboard stays). vid 0x1209 has no key
 * layout file on Android, so Generic.kl maps the keys. 0x1209:0x0001 is the pid.codes test ID:
 * no product of its own, chosen for having no key layout file (see the README). */
#define HID_NAME "Harmony-NG Remote"
#define HID_SVC "shell:hid -"
#define HID_REGISTER_FMT "{\"id\":1,\"command\":\"register\",\"name\":\"%s\",\"vid\":4617,\"pid\":1," \
    "\"bus\":\"usb\",\"descriptor\":[5,12,9,1,161,1,21,0,38,255,3,25,0,42,255,3,117,16,149,1,129,0,192]}\n"
#define HID_REPORT "{\"id\":1,\"command\":\"report\",\"report\":[%d,%d]}\n"
/* The remote is usable once Android's input reader lists it (0.3-0.9 s after registering).
 * The last test sets the exit status. */
#define HID_LISTED_FMT "n=0; until dumpsys input | grep -q '%s'; do n=$((n+1)); " \
    "[ $n -lt 10 ] || break; sleep 0.2; done; [ $n -lt 10 ]"

static const char *data_dir;
static int is_input_cmd(const char *cmd) {
    return plg_prefix(cmd, "app:") || plg_prefix(cmd, "launch:") || plg_prefix(cmd, "HDMI") ||
           plg_prefix(cmd, "Input") || plg_streq(cmd, "TV");
}
static adb_key_t g_key;
static int g_key_ready;
static int g_fd = -1;
static char g_host[64];
static int g_port;
static uint32_t g_next_id = 1;
static const char *g_err = ""; /* why the last call failed */

/* The virtual remote on the kept connection. local 0: none. */
static struct {
    uint32_t local, remote;
    int ready;        /* registered and listed on the device */
    int await_okay;   /* a packet went out on the stream, the device has not taken it yet */
    int down;         /* the usage held down, 0 none */
    uint64_t held_ms; /* the last press or repeat of it */
} g_hid;
/* Devices where the virtual remote failed, until when they get "input keyevent" */
static struct { char host[64]; int port; uint64_t until; } g_nohid[8];

static int fail(const char *why) {
    g_err = why;
    return -1;
}

/* Closing the connection ends the hid tool on the device, which releases a held key */
static void adb_close_conn(void) {
    if (g_fd >= 0) close(g_fd);
    g_fd = -1;
    memset(&g_hid, 0, sizeof(g_hid));
}

/* A packet of the virtual remote's stream: handled here, 1. Its output is taken and dropped. */
static int hid_packet(const adb_hdr_t *h) {
    if (!g_hid.local || h->arg1 != g_hid.local) return 0;
    if (h->command == A_OKAY) {
        if (!g_hid.remote) g_hid.remote = h->arg0;
        g_hid.await_okay = 0;
    } else if (h->command == A_WRTE && g_hid.remote) {
        adb_send_msg(g_fd, A_OKAY, g_hid.local, g_hid.remote, NULL, 0);
    } else if (h->command == A_CLSE) {
        if (g_hid.remote) adb_send_msg(g_fd, A_CLSE, g_hid.local, g_hid.remote, NULL, 0);
        if (g_hid.ready) printf("[-] " ID ": the virtual remote ended on the device\n");
        memset(&g_hid, 0, sizeof(g_hid));
    }
    return 1;
}

static int adb_ensure_key(void) {
    if (g_key_ready) return 0;
    char path[256];
    snprintf(path, sizeof(path), "%s/adbkey", data_dir);
    if (adb_init_key(path, &g_key) != 0) return -1;
    g_key_ready = 1;
    return 0;
}

/* 1 when fd has data (or its end) before until_ms, 0 at the deadline or when the plugin stops */
static int adb_wait(int fd, uint64_t until_ms) {
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (now >= until_ms) return 0;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, (int)(until_ms - now));
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return 0;
    }
    return 0;
}

/* The kept connection is of this device and not closed by it */
static int adb_conn_alive(const char *host, int port) {
    char c;
    if (g_fd < 0 || strcmp(g_host, host) != 0 || g_port != port) return 0;
    ssize_t n = recv(g_fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

/* The authentication on a new connection. The public key, which makes the device ask the user,
 * goes out only when pairing: a button press must not bring up the question. */
static int adb_handshake(int fd, int pairing) {
    const char banner[] = "host::";
    unsigned char buf[4096];
    adb_hdr_t h;
    int sent_sig = 0, sent_pub = 0;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    if (adb_send_msg(fd, A_CNXN, ADB_VERSION, ADB_MAXDATA, banner, sizeof(banner)) != 0) return fail("no answer from the device");
    for (;;) {
        if (!adb_wait(fd, until)) return fail(sent_pub ? "not accepted on the device in time" : "no answer from the device");
        if (adb_recv_msg(fd, &h, buf, sizeof(buf)) != 0) return fail(sent_pub ? "refused on the device" : "no answer from the device");
        if (h.command == A_CNXN) return 0;
        if (h.command != A_AUTH || h.arg0 != ADB_AUTH_TOKEN) continue;
        if (!sent_sig) {
            unsigned char sig[ADB_RSA_BYTES];
            if (h.data_length != 20 || adb_sign_token(&g_key, buf, 20, sig) != 0 ||
                adb_send_msg(fd, A_AUTH, ADB_AUTH_SIGNATURE, 0, sig, sizeof(sig)) != 0) return fail("authentication failed");
            sent_sig = 1;
            until = plg_mono_ms() + REPLY_MS;
        } else if (!pairing) {
            return fail("not paired: pair with the device first");
        } else if (!sent_pub) {
            if (adb_send_msg(fd, A_AUTH, ADB_AUTH_RSAPUBLICKEY, 0, g_key.pubkey_b64,
                             (uint32_t)strlen(g_key.pubkey_b64) + 1) != 0) return fail("authentication failed");
            sent_pub = 1;
            until = plg_mono_ms() + PAIR_MS;
        } else {
            return fail("refused on the device");
        }
    }
}

static int adb_connect(const char *host, int port, int pairing) {
    if (!pairing && adb_conn_alive(host, port)) return 0;
    adb_close_conn();
    if (adb_ensure_key() != 0) return fail("no ADB key: could not be made or saved");
    int fd = plg_tcp_connect(host, port, REPLY_MS);
    if (fd < 0) return fail("no connection to the device");
    if (adb_handshake(fd, pairing) != 0) {
        close(fd);
        return -1;
    }
    /* A device that went away without closing: the kernel finds out, and the next command
     * opens a new connection instead of waiting on this one */
    int on = 1, idle = 15, intvl = 5, cnt = 2;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    g_fd = fd;
    snprintf(g_host, sizeof(g_host), "%s", host);
    g_port = port;
    wol_learn(data_dir, host);
    return 0;
}

/* Runs one service and waits for its end. tail: the last bytes of its output. 0 when the device
 * took it and it ended. The service goes out once, whatever happens after. */
static int adb_run(const char *host, int port, const char *service, char *tail, size_t tail_sz) {
    size_t used = 0;
    tail[0] = '\0';
    if (adb_connect(host, port, 0) != 0) return -1;
    uint32_t id = g_next_id++, remote = 0;
    if (!g_next_id) g_next_id = 1;
    int taken = 0;
    unsigned char buf[ADB_MAXDATA];
    adb_hdr_t h;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    if (adb_send_msg(g_fd, A_OPEN, id, 0, service, (uint32_t)strlen(service) + 1) != 0) {
        adb_close_conn();
        return fail("connection lost");
    }
    for (;;) {
        if (!adb_wait(g_fd, until)) {
            adb_close_conn(); /* also ends the command on the device */
            return fail(taken ? "still running: stopped" : "no answer from the device");
        }
        if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
            adb_close_conn();
            return fail("connection lost");
        }
        if (hid_packet(&h) || h.arg1 != id) continue; /* the remote, or the end of an earlier stream */
        if (h.command == A_OKAY && !taken) {
            taken = 1;
            remote = h.arg0;
            until = plg_mono_ms() + RUN_MS;
        } else if (h.command == A_WRTE) {
            size_t n = h.data_length, cap = tail_sz - 1;
            const unsigned char *d = buf;
            if (n > cap) {
                d += n - cap;
                n = cap;
            }
            if (used + n > cap) {
                size_t drop = used + n - cap;
                memmove(tail, tail + drop, used - drop);
                used -= drop;
            }
            memcpy(tail + used, d, n);
            used += n;
            tail[used] = '\0';
            if (adb_send_msg(g_fd, A_OKAY, id, remote, NULL, 0) != 0) {
                adb_close_conn();
                return fail("connection lost");
            }
        } else if (h.command == A_CLSE) {
            if (!taken) return fail("refused by the device");
            adb_send_msg(g_fd, A_CLSE, id, remote, NULL, 0);
            return 0;
        }
    }
}

/* The exit status printed after EXIT_MARK, 0 when there is none */
static int adb_exit_status(const char *tail) {
    const char *p = NULL;
    for (const char *q = tail; (q = strstr(q, EXIT_MARK)) != NULL; q += sizeof(EXIT_MARK) - 1) p = q;
    return p ? atoi(p + sizeof(EXIT_MARK) - 1) : 0;
}

/* The plain shell service gives no exit status: the shell prints it. On a line of its own, so a
 * command that ends in "&" stays valid. */
static int adb_shell(const char *host, int port, const char *cmd) {
    char svc[3000], tail[64];
    int n = snprintf(svc, sizeof(svc), "shell:%s\necho " EXIT_MARK "$?", cmd);
    if (n < 0 || (size_t)n >= sizeof(svc)) return fail("command too long");
    if (adb_run(host, port, svc, tail, sizeof(tail)) != 0) return -1;
    return adb_exit_status(tail) == 0 ? 0 : fail("the command failed on the device");
}

/* src in single quotes. With spaces_pct a space becomes %s, which "input text" types as a space
 * on every Android version. -1 when it does not fit. */
static int adb_shell_quote(const char *src, char *dst, size_t sz, int spaces_pct) {
    size_t o = 0;
    if (sz < 3) return -1;
    dst[o++] = '\'';
    for (const char *p = src; *p; p++) {
        if (o + 6 > sz) return -1;
        if (*p == '\'') {
            memcpy(dst + o, "'\\''", 4);
            o += 4;
        } else if (*p == ' ' && spaces_pct) {
            dst[o++] = '%';
            dst[o++] = 's';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o++] = '\'';
    dst[o] = '\0';
    return 0;
}

/* repeat: a held button sends the key again */
static const struct { const char *name; int code, repeat; } keymap[] = {
    {"Home", 3, 0},          {"Back", 4, 0},           {"Menu", 82, 0},
    {"Select", 23, 0},       {"Enter", 23, 0},         {"OK", 23, 0},
    {"Up", 19, 1},           {"DirectionUp", 19, 1},
    {"Down", 20, 1},         {"DirectionDown", 20, 1},
    {"Left", 21, 1},         {"DirectionLeft", 21, 1},
    {"Right", 22, 1},        {"DirectionRight", 22, 1},
    {"VolumeUp", 24, 1},     {"VolumeDown", 25, 1},    {"Mute", 164, 0},
    {"Play", 126, 0},        {"Pause", 127, 0},        {"PlayPause", 85, 0},
    {"Stop", 86, 0},         {"Rewind", 89, 1},        {"FastForward", 90, 1},
    {"Next", 87, 0},         {"Previous", 88, 0},
    {"PowerToggle", 26, 0},  {"Wake", 224, 0},
    {"PowerOff", 223, 0},    {"Sleep", 223, 0},
};

static int adb_map_keycode(const char *cmd, int *repeat) {
    *repeat = 0;
    for (size_t i = 0; i < sizeof(keymap) / sizeof(keymap[0]); i++) {
        if (plg_streq(cmd, keymap[i].name)) {
            *repeat = keymap[i].repeat;
            return keymap[i].code;
        }
    }
    return cmd[0] >= '0' && cmd[0] <= '9' && !cmd[1] ? 7 + (cmd[0] - '0') : -1;
}

/* The Consumer page usage of a key on the virtual remote, 0 for none. Pause stays on input
 * keyevent: Linux maps Consumer Pause (0xB1) to KEY_PAUSE, which is BREAK in Generic.kl, and no
 * usage gives KEY_PAUSECD. Digits have no usage; the power keys stay on input keyevent, so that
 * PowerOn can tell a device that did not answer (Wake-on-LAN) from one that did. */
static int adb_map_usage(const char *cmd) {
    static const struct { const char *name; int usage; } usages[] = {
        {"Menu", 0x40},        {"Select", 0x41},      {"Enter", 0x41},       {"OK", 0x41},
        {"Up", 0x42},          {"DirectionUp", 0x42}, {"Down", 0x43},        {"DirectionDown", 0x43},
        {"Left", 0x44},        {"DirectionLeft", 0x44}, {"Right", 0x45},     {"DirectionRight", 0x45},
        {"Play", 0xB0},        {"FastForward", 0xB3}, {"Rewind", 0xB4},      {"Next", 0xB5},
        {"Previous", 0xB6},    {"Stop", 0xB7},        {"PlayPause", 0xCD},   {"Mute", 0xE2},
        {"VolumeUp", 0xE9},    {"VolumeDown", 0xEA},  {"Home", 0x223},       {"Back", 0x224},
    };
    for (size_t i = 0; i < sizeof(usages) / sizeof(usages[0]); i++)
        if (plg_streq(cmd, usages[i].name)) return usages[i].usage;
    return 0;
}

/* Waits until the device took what went out on the remote's stream. -1 when the stream or the
 * connection ended. */
static int hid_await(void) {
    unsigned char buf[ADB_MAXDATA];
    adb_hdr_t h;
    uint32_t id = g_hid.local;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    while (g_hid.local == id && g_hid.await_okay) {
        if (!adb_wait(g_fd, until)) {
            adb_close_conn();
            return fail("no answer from the device");
        }
        if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
            adb_close_conn();
            return fail("connection lost");
        }
        hid_packet(&h);
    }
    return g_hid.local == id && id ? 0 : fail("the virtual remote ended on the device");
}

static int hid_write(const char *json) {
    if (!g_hid.local || !g_hid.remote) return fail("the virtual remote ended on the device");
    if (adb_send_msg(g_fd, A_WRTE, g_hid.local, g_hid.remote, json, (uint32_t)strlen(json)) != 0) {
        adb_close_conn();
        return fail("connection lost");
    }
    g_hid.await_okay = 1;
    return hid_await();
}

/* A key-down of usage (0: none), then a key-up (all keys up) when up */
static int hid_send(int usage, int up) {
    char js[160];
    size_t o = 0;
    if (usage) o += (size_t)snprintf(js, sizeof(js), HID_REPORT, usage & 0xFF, usage >> 8);
    if (up) snprintf(js + o, sizeof(js) - o, HID_REPORT, 0, 0);
    int rc = hid_write(js);
    g_hid.down = up || rc != 0 ? 0 : usage;
    g_hid.held_ms = plg_mono_ms();
    return rc;
}

static uint64_t *hid_retry_at(const char *host, int port, int add) {
    size_t pick = 0;
    for (size_t i = 0; i < sizeof(g_nohid) / sizeof(g_nohid[0]); i++) {
        if (g_nohid[i].port == port && strcmp(g_nohid[i].host, host) == 0) return &g_nohid[i].until;
        if (g_nohid[i].until < g_nohid[pick].until) pick = i;
    }
    if (!add) return NULL;
    snprintf(g_nohid[pick].host, sizeof(g_nohid[pick].host), "%s", host);
    g_nohid[pick].port = port;
    return &g_nohid[pick].until;
}

static int hid_unusable(const char *host, int port, const char *why) {
    printf("[-] " ID ": no virtual remote on the device (%s): keys go through input keyevent\n", why);
    *hid_retry_at(host, port, 1) = plg_mono_ms() + HID_RETRY_MS;
    if (g_hid.local && g_hid.remote && g_fd >= 0) adb_send_msg(g_fd, A_CLSE, g_hid.local, g_hid.remote, NULL, 0);
    memset(&g_hid, 0, sizeof(g_hid));
    return 0;
}

/* A name of its own for each registration: a remote an earlier connection left listed on the
 * device (it has not noticed yet that the connection is gone) must not pass for this one */
static void hid_name_new(uint32_t id, char *out, size_t sz) {
    unsigned char r[2] = {0, 0};
    plg_random(r, sizeof(r));
    snprintf(out, sz, HID_NAME " %04x", (unsigned)((r[0] << 8 | r[1]) ^ (id & 0xFFFF)));
}

/* The virtual remote on the device: 1 ready, 0 not usable there (keys go through input keyevent),
 * -1 no connection to the device (g_err says why) */
static int hid_start(const char *host, int port) {
    uint64_t *retry = hid_retry_at(host, port, 0);
    if (adb_connect(host, port, 0) != 0) return -1;
    if (g_hid.ready) return 1;
    if (retry && plg_mono_ms() < *retry) return 0;
    uint32_t id = g_next_id++;
    if (!g_next_id) g_next_id = 1;
    memset(&g_hid, 0, sizeof(g_hid));
    g_hid.local = id;
    g_hid.await_okay = 1;
    if (adb_send_msg(g_fd, A_OPEN, id, 0, HID_SVC, sizeof(HID_SVC)) != 0) {
        adb_close_conn();
        return fail("connection lost");
    }
    if (hid_await() != 0) return g_fd < 0 ? -1 : hid_unusable(host, port, "refused");
    char name[40], reg[256], listed[160];
    hid_name_new(id, name, sizeof(name));
    snprintf(reg, sizeof(reg), HID_REGISTER_FMT, name);
    snprintf(listed, sizeof(listed), HID_LISTED_FMT, name);
    if (hid_write(reg) != 0) return g_fd < 0 ? -1 : hid_unusable(host, port, "no hid tool");
    if (adb_shell(host, port, listed) != 0) {
        /* a check that ran too long closed the connection: input keyevent opens a new one */
        int slow = plg_streq(g_err, "still running: stopped");
        if (g_fd < 0 && !slow) return -1;
        return hid_unusable(host, port, slow ? "dumpsys input too slow" :
                            g_hid.local == id ? "not listed in time" : "no hid tool");
    }
    if (g_hid.local != id) return hid_unusable(host, port, "no hid tool");
    g_hid.ready = 1;
    printf("[+] " ID ": virtual remote ready on %s\n", host);
    return 1;
}

/* A key on the virtual remote: 1 sent, 0 for input keyevent instead, -1 failed (g_err).
 * tap: down and up. press: down, until the release, the next key or the hold deadline. */
static int hid_key(const plg_msg_t *m, int port, int usage) {
    int r = hid_start(m->host, port);
    if (r <= 0) return r;
    if (m->is_press && g_hid.down == usage) {
        g_hid.held_ms = plg_mono_ms();
        return 1;
    }
    return hid_send(usage, !m->is_press) == 0 ? 1 : -1;
}

/* The key held on the virtual remote has had no repeat or release in time */
static void hid_hold_check(void) {
    if (!g_hid.down || plg_mono_ms() - g_hid.held_ms <= HOLD_MS) return;
    int rc = hid_send(0, 1);
    printf("[-] " ID ": key had no repeat or release for %d ms, released it%s\n", HOLD_MS, rc ? ": key-up lost" : "");
}

/* Data on the kept connection between commands: the remote's stream, or the end of the connection */
static void adb_idle_read(void) {
    unsigned char buf[ADB_MAXDATA];
    adb_hdr_t h;
    if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
        if (g_hid.ready) printf("[-] " ID ": connection to the device lost\n");
        adb_close_conn();
        return;
    }
    hid_packet(&h);
}

/* Like adb_run(), but keeps the first cap_sz - 1 bytes (for query stdout parsing). */
static int adb_run_capture(const char *host, int port, const char *service, char *out, size_t out_sz) {
    size_t used = 0;
    out[0] = '\0';
    if (adb_connect(host, port, 0) != 0) return -1;
    uint32_t id = g_next_id++, remote = 0;
    if (!g_next_id) g_next_id = 1;
    int taken = 0;
    unsigned char buf[ADB_MAXDATA];
    adb_hdr_t h;
    uint64_t until = plg_mono_ms() + REPLY_MS;
    if (adb_send_msg(g_fd, A_OPEN, id, 0, service, (uint32_t)strlen(service) + 1) != 0) {
        adb_close_conn();
        return fail("connection lost");
    }
    for (;;) {
        if (!adb_wait(g_fd, until)) {
            adb_close_conn();
            return fail(taken ? "still running: stopped" : "no answer from the device");
        }
        if (adb_recv_msg(g_fd, &h, buf, sizeof(buf)) != 0) {
            adb_close_conn();
            return fail("connection lost");
        }
        if (hid_packet(&h) || h.arg1 != id) continue;
        if (h.command == A_OKAY && !taken) {
            taken = 1;
            remote = h.arg0;
            until = plg_mono_ms() + RUN_MS;
        } else if (h.command == A_WRTE) {
            if (used + 1 < out_sz) {
                size_t room = out_sz - 1 - used;
                size_t n = h.data_length < room ? h.data_length : room;
                memcpy(out + used, buf, n);
                used += n;
                out[used] = '\0';
            }
            if (adb_send_msg(g_fd, A_OKAY, id, remote, NULL, 0) != 0) {
                adb_close_conn();
                return fail("connection lost");
            }
        } else if (h.command == A_CLSE) {
            if (!taken) return fail("refused by the device");
            adb_send_msg(g_fd, A_CLSE, id, remote, NULL, 0);
            return 0;
        }
    }
}

#ifndef ADB_NO_MAIN
typedef struct {
    char device_id[64];
    char host[64];
    int port;
    int poll_s;
    int n_in;
    struct { char name[64], cmd[64]; } in[16];
} adb_dev_t;

static adb_dev_t *s_devs, *s_listed;
static int s_ndevs, s_nlisted;
static int s_misses[ADB_MAX_DEVS];
static uint64_t s_skip_until[ADB_MAX_DEVS];
static uint64_t s_burst_end[ADB_MAX_DEVS];
static uint64_t s_burst_still[ADB_MAX_DEVS];
static char s_last_sig[ADB_MAX_DEVS][512];
static inv_t *s_inv;
static uint64_t s_inv_next;
static uint64_t s_last_state_ms;
static int s_media = -1;

static void inv_device(const char *dev, const char *cfg) {
    char plugin[64], source[16];
    plg_json_str(dev, "plugin", plugin, sizeof(plugin));
    plg_json_str(dev, "stateSource", source, sizeof(source));
    if (strcmp(plugin, ID) != 0 || strcmp(source, "plugin") != 0 || s_nlisted >= ADB_MAX_DEVS) return;
    const char *from = cfg[0] ? cfg : dev;
    adb_dev_t *d = &s_listed[s_nlisted];
    plg_json_str(dev, "id", d->device_id, sizeof(d->device_id));
    plg_json_str(from, "host", d->host, sizeof(d->host));
    d->port = (int)plg_json_num(from, "port", ADB_DEFAULT_PORT, 1, 65535);
    d->poll_s = (int)plg_json_num(from, "state_poll_s", ADB_STATE_INTERVAL_MS / 1000, 0, 300);
    d->n_in = 0;
    for (int i = 0; i < 16; i++) {
        const char *cmd = NULL;
        const char *name = inv_input(s_inv, i, &cmd);
        if (!name) break;
        snprintf(d->in[d->n_in].name, sizeof(d->in[0].name), "%s", name);
        snprintf(d->in[d->n_in].cmd, sizeof(d->in[0].cmd), "%s", cmd ? cmd : "");
        d->n_in++;
    }
    if (d->device_id[0] && d->host[0]) s_nlisted++;
}

static void inv_done(void) {
    if (s_nlisted != s_ndevs || (s_ndevs && memcmp(s_listed, s_devs, (size_t)s_ndevs * sizeof(*s_devs)) != 0)) {
        s_last_state_ms = 0;
        memset(s_misses, 0, sizeof(s_misses));
        memset(s_skip_until, 0, sizeof(s_skip_until));
        memset(s_last_sig, 0, sizeof(s_last_sig));
    }
    adb_dev_t *next = s_nlisted ? malloc((size_t)s_nlisted * sizeof(*s_devs)) : NULL;
    if (!s_nlisted || next) {
        if (next) memcpy(next, s_listed, (size_t)s_nlisted * sizeof(*s_devs));
        free(s_devs);
        s_devs = next;
        s_ndevs = s_nlisted;
    }
    tmp_free(s_listed, ADB_MAX_DEVS * sizeof(*s_listed));
    s_listed = NULL;
}

static void kick_burst(const char *device_id, const char *host, int port, int with_still) {
    uint64_t now = plg_mono_ms();
    for (int i = 0; i < s_ndevs; i++) {
        if ((device_id && device_id[0] && strcmp(s_devs[i].device_id, device_id) == 0) ||
            (host && host[0] && strcmp(s_devs[i].host, host) == 0 && s_devs[i].port == port)) {
            s_misses[i] = 0;
            s_skip_until[i] = 0;
            s_burst_end[i] = now + ADB_BURST_MS;
            if (with_still) s_burst_still[i] = now + ADB_STILL_MS;
        }
    }
}

static void friendly_pkg(const char *pkg, char *out, size_t out_sz) {
    static const struct { const char *pkg, *name; } map[] = {
        {"com.netflix.ninja", "Netflix"},
        {"com.google.android.youtube.tv", "YouTube"},
        {"com.amazon.firetv.youtube", "YouTube"},
        {"com.amazon.amazonvideo.livingroom", "Prime Video"},
        {"com.amazon.avod", "Prime Video"},
        {"com.disney.disneyplus", "Disney+"},
        {"com.spotify.tv.android", "Spotify"},
        {"com.plexapp.android", "Plex"},
        {"org.xbmc.kodi", "Kodi"},
        {"tv.twitch.android.app", "Twitch"},
        {"com.hulu.plus", "Hulu"},
        {"com.wbd.stream", "Max"},
        {"com.google.android.tvlauncher", "Home"},
        {"com.google.android.apps.tv.launcherx", "Home"},
        {"com.amazon.tv.launcher", "Home"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (plg_streq(pkg, map[i].pkg)) {
            snprintf(out, out_sz, "%s", map[i].name);
            return;
        }
    }
    const char *dot = strrchr(pkg, '.');
    snprintf(out, out_sz, "%.32s", dot && dot[1] ? dot + 1 : pkg);
}

static const char *match_adb_input(const adb_dev_t *d, const char *pkg, const char *app_name, const char *tif_line) {
    if (d->n_in == 0) {
        if (tif_line && tif_line[0]) {
            if (strstr(tif_line, "HW1") || strstr(tif_line, "hdmi1")) return "HDMI 1";
            if (strstr(tif_line, "HW2") || strstr(tif_line, "hdmi2")) return "HDMI 2";
            if (strstr(tif_line, "HW3") || strstr(tif_line, "hdmi3")) return "HDMI 3";
            if (strstr(tif_line, "HW4") || strstr(tif_line, "hdmi4")) return "HDMI 4";
        }
        return NULL;
    }
    for (int i = 0; i < d->n_in; i++) {
        const char *c = d->in[i].cmd;
        if (tif_line && tif_line[0]) {
            if ((strstr(tif_line, "HW1") || strstr(tif_line, "hdmi1")) && (plg_streq(c, "HDMI 1") || plg_streq(d->in[i].name, "HDMI 1"))) return d->in[i].name;
            if ((strstr(tif_line, "HW2") || strstr(tif_line, "hdmi2")) && (plg_streq(c, "HDMI 2") || plg_streq(d->in[i].name, "HDMI 2"))) return d->in[i].name;
            if ((strstr(tif_line, "HW3") || strstr(tif_line, "hdmi3")) && (plg_streq(c, "HDMI 3") || plg_streq(d->in[i].name, "HDMI 3"))) return d->in[i].name;
            if ((strstr(tif_line, "HW4") || strstr(tif_line, "hdmi4")) && (plg_streq(c, "HDMI 4") || plg_streq(d->in[i].name, "HDMI 4"))) return d->in[i].name;
        }
        if (pkg && pkg[0] && ((plg_prefix(c, "app:") && plg_streq(c + 4, pkg)) ||
                              (plg_prefix(c, "launch:") && plg_streq(c + 7, pkg)))) return d->in[i].name;
        if (app_name && app_name[0] && plg_streq(d->in[i].name, app_name)) return d->in[i].name;
    }
    return NULL;
}

typedef struct {
    int avail;
    const char *power;
    int volume;
    int muted;
    const char *playing;
    char app[40];
    char input[64];
    char title[HUB_MEDIA_TEXT + 1];
    char artist[HUB_MEDIA_TEXT + 1];
    char album[HUB_MEDIA_TEXT + 1];
    long elapsed;
    long duration;
} adb_probe_t;

static void parse_kv_after(const char *s, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    const char *p = strstr(s, key);
    if (!p) return;
    p += strlen(key);
    while (*p == ' ' || *p == '=') p++;
    size_t i = 0;
    while (*p && *p != ',' && *p != '\n' && *p != '\r' && i + 1 < out_sz) out[i++] = *p++;
    while (i && (out[i - 1] == ' ' || out[i - 1] == '\t')) i--;
    out[i] = '\0';
}

static int probe_adb_state(const adb_dev_t *d, adb_probe_t *pr) {
    static const char cmd[] =
        "shell:echo ===PWR===;dumpsys power 2>/dev/null|grep -m2 -E 'mWakefulness=|Display Power:';"
        "echo ===AUD===;dumpsys audio 2>/dev/null|awk '/^- STREAM_MUSIC:/{f=1}f{print;if(++n>=7)exit}';"
        "echo ===APP===;dumpsys window 2>/dev/null|grep -m2 -E 'mCurrentFocus=|mFocusedApp=';"
        "echo ===MED===;dumpsys media_session 2>/dev/null|grep -m8 -E 'state=PlaybackState|description=';"
        "echo ===INP===;dumpsys tv_input 2>/dev/null|grep -m4 -iE 'current|hdmi|tuner|HW[1-4]'";
    char *out = tmp_alloc(8192);
    memset(pr, 0, sizeof(*pr));
    pr->power = "unknown";
    pr->volume = -1;
    pr->muted = -1;
    pr->elapsed = -1;
    pr->duration = -1;
    if (!out) return 0;
    if (adb_run_capture(d->host, d->port, cmd, out, 8192) != 0) {
        tmp_free(out, 8192);
        return 0;
    }
    pr->avail = 1;

    const char *pwr = strstr(out, "===PWR===");
    const char *aud = strstr(out, "===AUD===");
    const char *app = strstr(out, "===APP===");
    const char *med = strstr(out, "===MED===");
    const char *inp = strstr(out, "===INP===");

    if (pwr) {
        if (strstr(pwr, "mWakefulness=Awake") || strstr(pwr, "state=ON")) pr->power = "on";
        else if (strstr(pwr, "mWakefulness=Asleep") || strstr(pwr, "mWakefulness=Dozing") ||
                 strstr(pwr, "state=OFF")) pr->power = "off";
    }
    if (aud && (!app || aud < app)) {
        const char *m = strstr(aud, "Muted: ");
        if (m && (!app || m < app)) {
            if (plg_prefix(m + 7, "true")) pr->muted = 1;
            else if (plg_prefix(m + 7, "false")) pr->muted = 0;
        }
        const char *mn = strstr(aud, "Min: "), *mx = strstr(aud, "Max: ");
        long lo = mn ? strtol(mn + 5, NULL, 10) : 0;
        long hi = mx ? strtol(mx + 5, NULL, 10) : 15;
        const char *cur = strstr(aud, "Current:");
        if (cur && hi > lo && (!app || cur < app)) {
            const char *dig = cur + 8;
            while (*dig && (*dig < '0' || *dig > '9')) dig++;
            if (*dig) {
                long v = strtol(dig, NULL, 10);
                long pct = ((v - lo) * 100) / (hi - lo);
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                pr->volume = (int)pct;
            }
        }
    }
    char pkg[96] = "";
    if (app && (!med || app < med)) {
        const char *sl = strchr(app, '/');
        if (sl && (!med || sl < med)) {
            const char *s = sl;
            while (s > app && s[-1] != ' ' && s[-1] != '{' && s[-1] != '=') s--;
            size_t len = (size_t)(sl - s);
            if (len > 0 && len < sizeof(pkg) && memchr(s, '.', len)) {
                memcpy(pkg, s, len);
                pkg[len] = '\0';
                friendly_pkg(pkg, pr->app, sizeof(pr->app));
            }
        }
    }
    if (med && (!inp || med < inp)) {
        const char *st = strstr(med, "state=PlaybackState");
        if (st && (!inp || st < inp)) {
            const char *sv = strstr(st, "state=");
            char sval[32] = "";
            if (sv) {
                sv += 6;
                if (plg_prefix(sv, "PLAYING") || plg_prefix(sv, "3")) pr->playing = "playing";
                else if (plg_prefix(sv, "PAUSED") || plg_prefix(sv, "2")) pr->playing = "paused";
                else if (plg_prefix(sv, "STOPPED") || plg_prefix(sv, "NONE") ||
                         plg_prefix(sv, "1") || plg_prefix(sv, "0")) pr->playing = "idle";
                parse_kv_after(st, "position=", sval, sizeof(sval));
                if (sval[0]) {
                    long ms = strtol(sval, NULL, 10);
                    if (ms >= 0) pr->elapsed = ms / 1000;
                }
            }
        }
        const char *desc = strstr(med, "description=");
        if (desc && (!inp || desc < inp)) {
            desc += 12;
            char line[384] = "";
            size_t i = 0;
            while (desc[i] && desc[i] != '\n' && desc[i] != '\r' && i + 1 < sizeof(line)) {
                line[i] = desc[i];
                i++;
            }
            line[i] = '\0';
            char *c1 = strstr(line, ", ");
            if (c1) {
                *c1 = '\0';
                char *c2 = strstr(c1 + 2, ", ");
                if (c2) {
                    *c2 = '\0';
                    if (strcmp(c2 + 2, "null") != 0) hub_media_text(c2 + 2, pr->album, sizeof(pr->album));
                }
                if (strcmp(c1 + 2, "null") != 0) hub_media_text(c1 + 2, pr->artist, sizeof(pr->artist));
            }
            if (line[0] && strcmp(line, "null") != 0) hub_media_text(line, pr->title, sizeof(pr->title));
        }
    }
    const char *in_mapped = match_adb_input(d, pkg, pr->app, inp ? inp : "");
    if (in_mapped) snprintf(pr->input, sizeof(pr->input), "%s", in_mapped);
    tmp_free(out, 8192);
    return 1;
}

static void report_states(int sock) {
    if (s_ndevs <= 0 || g_hid.down) return;
    uint64_t now = plg_mono_ms();
    if (s_last_state_ms && now - s_last_state_ms < 1100) return;
    if (s_media < 0) s_media = hub_capability("device_state_media");
    int changed = 0;
    for (int i = 0; i < s_ndevs; i++) {
        adb_probe_t pr;
        memset(&pr, 0, sizeof(pr));
        pr.power = "unknown";
        pr.volume = pr.muted = -1;
        pr.elapsed = pr.duration = -1;
        if (s_devs[i].poll_s > 0 && now >= s_skip_until[i]) {
            if (probe_adb_state(&s_devs[i], &pr)) {
                s_misses[i] = 0;
                s_skip_until[i] = 0;
            } else {
                uint64_t base = (uint64_t)s_devs[i].poll_s * 1000ULL;
                uint64_t gap = base << (s_misses[i] < 6 ? s_misses[i] + 1 : 7);
                if (s_misses[i] < 100) s_misses[i]++;
                s_skip_until[i] = plg_mono_ms() + (gap < ADB_OFFLINE_MAX_MS ? gap : ADB_OFFLINE_MAX_MS);
            }
        }
        char sig[512];
        snprintf(sig, sizeof(sig), "%d|%s|%s|%d|%d|%s|%s|%s|%s|%s",
                 pr.avail, pr.power, pr.input, pr.volume, pr.muted,
                 pr.playing ? pr.playing : "", pr.app, pr.title, pr.artist, pr.album);
        if (strcmp(sig, s_last_sig[i]) != 0) {
            changed = 1;
            snprintf(s_last_sig[i], sizeof(s_last_sig[i]), "%s", sig);
        }
        if (s_burst_still[i] && now >= s_burst_still[i]) {
            changed = 1;
            s_burst_still[i] = 0;
        }
        hub_state_t hs = {
            .id = s_devs[i].device_id,
            .available = pr.avail,
            .power = pr.power,
            .volume = pr.volume,
            .muted = pr.muted,
            .playing = pr.playing,
            .app = pr.app[0] ? pr.app : NULL,
            .input = pr.input[0] ? pr.input : NULL,
        };
        size_t reserve = (size_t)(s_ndevs - 1 - i) * 560;
        if (s_media == 1) {
            hub_media_t md = {
                .title = pr.title[0] ? pr.title : NULL,
                .artist = pr.artist[0] ? pr.artist : NULL,
                .album = pr.album[0] ? pr.album : NULL,
                .elapsed = pr.elapsed,
                .duration = pr.duration,
            };
            hub_state_add_media(&hs, &md, reserve);
        } else {
            hub_state_add(&hs);
        }
    }
    if (changed || !s_last_state_ms || now - s_last_state_ms >= ADB_STATE_INTERVAL_MS) {
        hub_state_send(sock, ID);
        s_last_state_ms = now;
    } else {
        s_states_len = 0;
    }
}

static void handle_setup(int sock, const char *buf) {
    char req_id[64], action[64];
    plg_json_str(buf, "request_id", req_id, sizeof(req_id));
    plg_json_str(buf, "action", action, sizeof(action));
    const char *params = plg_setup_params(buf);
    if (plg_streq(action, "get_config")) {
        plg_setup_reply(sock, req_id, 1, NULL,
                        "{\"message\":\"Enter ADB host/port (5555) to verify connection, preview live state, reset virtual remote, or list installed apps.\"}");
        return;
    }
    char host[64] = "", mac[32] = "";
    int port = ADB_DEFAULT_PORT;
    long poll_s = ADB_STATE_INTERVAL_MS / 1000;
    if (params) {
        plg_json_str(params, "host", host, sizeof(host));
        plg_json_str(params, "mac", mac, sizeof(mac));
        port = (int)plg_json_num(params, "port", ADB_DEFAULT_PORT, 1, 65535);
        poll_s = plg_json_num(params, "state_poll_s", ADB_STATE_INTERVAL_MS / 1000, 0, 300);
    }
    if (!plg_host_name_ok(host)) {
        plg_setup_reply(sock, req_id, 0, "Enter a valid hostname or IPv4 address", NULL);
        return;
    }
    if (plg_streq(action, "reset_hid")) {
        uint64_t *retry = hid_retry_at(host, port, 0);
        if (retry) *retry = 0;
        plg_setup_reply(sock, req_id, 1, NULL, "{\"message\":\"Virtual remote backoff cleared; next key will retry hid.\"}");
        return;
    }
    if (plg_streq(action, "probe_device")) {
        char out[512];
        if (adb_run_capture(host, port, "shell:getprop ro.product.model; getprop ro.build.version.release", out, sizeof(out)) != 0) {
            plg_setup_reply(sock, req_id, 0, g_err, NULL);
            return;
        }
        for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        char msg[600], msg_esc[1200], h_esc[128], m_esc[64], data[1800];
        snprintf(msg, sizeof(msg), "Connected (paired): %s", out[0] ? out : "Android device");
        plg_json_escape(msg, msg_esc, sizeof(msg_esc));
        plg_json_escape(host, h_esc, sizeof(h_esc));
        plg_json_escape(mac, m_esc, sizeof(m_esc));
        snprintf(data, sizeof(data),
                 "{\"message\":\"%s\",\"values\":{\"host\":\"%s\",\"port\":%d,\"mac\":\"%s\",\"state_poll_s\":%ld},"
                 "\"device_config\":{\"host\":\"%s\",\"port\":%d,\"state_poll_s\":%ld%s%s%s}}",
                 msg_esc, h_esc, port, m_esc, poll_s, h_esc, port, poll_s,
                 m_esc[0] ? ",\"mac\":\"" : "", m_esc[0] ? m_esc : "", m_esc[0] ? "\"" : "");
        plg_setup_reply(sock, req_id, 1, NULL, data);
        return;
    }
    if (plg_streq(action, "probe_state")) {
        adb_dev_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        snprintf(tmp.host, sizeof(tmp.host), "%s", host);
        tmp.port = port;
        adb_probe_t pr;
        if (!probe_adb_state(&tmp, &pr)) {
            plg_setup_reply(sock, req_id, 0, g_err, NULL);
            return;
        }
        char msg[768], esc[1536], data[1700];
        snprintf(msg, sizeof(msg),
                 "power=%s, input=%s, vol=%d, muted=%d, app=%s, playing=%s, title=%s",
                 pr.power, pr.input[0] ? pr.input : "-", pr.volume, pr.muted,
                 pr.app[0] ? pr.app : "-", pr.playing ? pr.playing : "-",
                 pr.title[0] ? pr.title : "-");
        plg_json_escape(msg, esc, sizeof(esc));
        snprintf(data, sizeof(data), "{\"message\":\"%s\"}", esc);
        plg_setup_reply(sock, req_id, 1, NULL, data);
        return;
    }
    if (plg_streq(action, "list_apps")) {
        char *out = tmp_alloc(16384);
        if (!out) {
            plg_setup_reply(sock, req_id, 0, "Out of memory", NULL);
            return;
        }
        if (adb_run_capture(host, port, "shell:pm list packages -3", out, 16384) != 0) {
            tmp_free(out, 16384);
            plg_setup_reply(sock, req_id, 0, g_err, NULL);
            return;
        }
        char list[4096];
        size_t pos = 0;
        int count = 0;
        char *line = out;
        while (line && *line && pos + 80 < sizeof(list)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl++ = '\0';
            if (plg_prefix(line, "package:") && line[8]) {
                pos += (size_t)snprintf(list + pos, sizeof(list) - pos, "%sapp:%s", count ? "; " : "", line + 8);
                count++;
            }
            line = nl;
            while (line && (*line == '\r' || *line == '\n')) line++;
        }
        tmp_free(out, 16384);
        char summary[4400], esc[7600], data[7900];
        snprintf(summary, sizeof(summary), count ? "Packages (%d): %s" : "No third-party packages returned.", count, list);
        plg_json_escape(summary, esc, sizeof(esc));
        snprintf(data, sizeof(data), "{\"message\":\"%s\"}", esc);
        plg_setup_reply(sock, req_id, 1, NULL, data);
        return;
    }
    plg_setup_reply(sock, req_id, 0, "unknown setup action", NULL);
}

static void adb_pair(const plg_msg_t *m, int port) {
    /* The Hub shows this while it polls for "done" or "error" */
    plg_status(ID, 1, "start_pair", "confirm_on_device",
               "Choose Always allow from this computer on the device", "");
    int ok = adb_connect(m->host, port, 1) == 0;
    char msg[160];
    snprintf(msg, sizeof(msg), "Pairing failed: %s", g_err);
    plg_status(ID, ok, "start_pair", ok ? "done" : "error", ok ? "Paired with the device" : msg, "");
}

static int adb_launch(const plg_msg_t *m, int port, const char *arg) {
    char quoted[2100], sh[2300];
    if (!arg[0] || adb_shell_quote(arg, quoted, sizeof(quoted), 0) != 0) return fail("bad app name");
    if (strstr(arg, "://")) snprintf(sh, sizeof(sh), "am start -a android.intent.action.VIEW -d %s", quoted);
    /* TV apps often have only the leanback launcher entry */
    else snprintf(sh, sizeof(sh), "monkey -p %s -c android.intent.category.LEANBACK_LAUNCHER"
                                  " -c android.intent.category.LAUNCHER 1", quoted);
    return adb_shell(m->host, port, sh);
}

static int adb_key(const plg_msg_t *m, int port, int code, int longpress) {
    char sh[64];
    snprintf(sh, sizeof(sh), "input keyevent %s%d", longpress ? "--longpress " : "", code);
    return adb_shell(m->host, port, sh);
}

static int adb_command(const plg_msg_t *m, int port, const char *mac) {
    const char *c = m->command;
    int repeat, code;
    if (plg_streq(c, "WakeOnLan")) return wol_wake(data_dir, m->host, mac, NULL, 0) == 0 ? 0 : fail("no MAC address known");
    if (plg_streq(c, "PowerOn")) {
        if (adb_key(m, port, 224, 0) == 0) return 0;
        /* on the network, but it did not take the key: a magic packet would not help */
        if (g_fd >= 0 || plg_prefix(g_err, "not paired")) return -1;
        return wol_wake(data_dir, m->host, mac, NULL, 0) == 0 ? 0 : fail("no answer from the device, and no MAC address for Wake-on-LAN");
    }
    if (plg_streq(c, "Reboot")) {
        char tail[64];
        int rc = adb_run(m->host, port, "reboot:", tail, sizeof(tail));
        /* the device goes down with the connection: that is the reboot, not a failure */
        if (rc != 0 && g_fd < 0 && plg_streq(g_err, "connection lost")) rc = 0;
        adb_close_conn();
        return rc;
    }
    if ((code = adb_map_keycode(c, &repeat)) >= 0) return adb_key(m, port, code, 0);
    if (plg_prefix(c, "longpress:")) {
        if ((code = adb_map_keycode(c + 10, &repeat)) < 0) return fail("unknown key");
        return adb_key(m, port, code, 1);
    }
    if (plg_prefix(c, "text:")) {
        char quoted[2100], sh[2200];
        if (!c[5] || adb_shell_quote(c + 5, quoted, sizeof(quoted), 1) != 0) return fail("bad text");
        snprintf(sh, sizeof(sh), "input text %s", quoted);
        return adb_shell(m->host, port, sh);
    }
    if (plg_prefix(c, "app:") || plg_prefix(c, "launch:")) return adb_launch(m, port, strchr(c, ':') + 1);
    if (plg_prefix(c, "shell:")) return adb_shell(m->host, port, c + 6);
    return fail("unknown command");
}

static void handle(int sock, const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        if (strcmp(event, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) {
            s_inv_next = plg_mono_ms();
        } else if (strcmp(event, "command_sent") == 0) {
            char dev[64], pwr[16], inp[64];
            plg_json_str(buf, "device", dev, sizeof(dev));
            plg_json_str(buf, "power", pwr, sizeof(pwr));
            plg_json_str(buf, "input", inp, sizeof(inp));
            if (pwr[0] || inp[0]) kick_burst(dev, NULL, 0, 1);
        }
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.command, "setup")) {
        handle_setup(sock, buf);
        return;
    }
    int pairing = plg_streq(m.action, "start_pair");
    if (!plg_host_name_ok(m.host)) {
        if (pairing) plg_status(ID, 0, "start_pair", "error", "Enter the device's address (IPv4 or a host name the Hub can resolve)", "");
        else if (plg_once(&m)) plg_reply(sock, &m, 0, "no valid host configured");
        return;
    }
    int port = (int)plg_json_int(buf, "port", ADB_DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = ADB_DEFAULT_PORT;
    if (pairing) {
        adb_pair(&m, port);
        return;
    }
    int repeat, usage = adb_map_usage(m.command), rc = 0;
    /* A key held on the virtual remote: the device repeats it, the Hub's repeats keep it down */
    if (usage && g_hid.down == usage && g_fd >= 0 && strcmp(g_host, m.host) == 0 && g_port == port) {
        if (m.is_release) hid_send(0, 1);
        else if (m.is_repeat) g_hid.held_ms = plg_mono_ms();
        if (m.is_release || m.is_repeat) return;
    }
    if (m.is_release || m.stale) return;
    if (m.is_repeat && (adb_map_keycode(m.command, &repeat) < 0 || !repeat)) return;
    if (usage) rc = hid_key(&m, port, usage);
    char mac[32];
    plg_json_str(buf, "mac", mac, sizeof(mac));
    int ok = rc ? rc > 0 : adb_command(&m, port, mac) == 0;
    /* text and shell commands may hold a secret: only their kind goes to the log */
    if (!ok) printf("[-] " ID ": %.*s: %s\n", (int)strcspn(m.command, ":"), m.command, g_err);
    else if (plg_streq(m.command, "PowerOn") || plg_streq(m.command, "PowerOff") ||
             plg_streq(m.command, "PowerToggle") || plg_streq(m.command, "Wake") ||
             plg_streq(m.command, "Sleep") || plg_streq(m.command, "VolumeUp") ||
             plg_streq(m.command, "VolumeDown") || plg_streq(m.command, "Mute") ||
             plg_prefix(m.command, "app:") || plg_prefix(m.command, "launch:")) {
        kick_burst(m.device_id, m.host, port, 0);
    }
    plg_reply(sock, &m, ok, ok ? NULL : g_err);
}

int main(int argc, char **argv) {
    char path[128], buf[4096];
    int sock = plg_open(argc, argv, ID, path, sizeof(path));
    if (sock < 0) return 1;
    data_dir = plg_data_dir(ID);
    adb_ensure_key();
    int has_cfg_ev = plg_event_on("config_changed");
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if ((!s_inv || s_inv->fd < 0) && now >= s_inv_next) {
            s_nlisted = 0;
            if (!s_listed) s_listed = tmp_alloc(ADB_MAX_DEVS * sizeof(*s_listed));
            else memset(s_listed, 0, ADB_MAX_DEVS * sizeof(*s_listed));
            if (!s_inv) s_inv = tmp_alloc(sizeof(*s_inv));
            if (s_listed && s_inv) {
                inv_start(s_inv);
                if (has_cfg_ev) s_inv->next = now + (uint64_t)INVENTORY_MS * 10ULL;
                s_inv_next = s_inv->next;
                if (s_inv->fd < 0) { tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL; tmp_free(s_listed, ADB_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL; }
            } else {
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
                tmp_free(s_listed, ADB_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                s_inv_next = now + 5000;
            }
        }
        struct pollfd pfd[3] = {
            { .fd = sock, .events = POLLIN },
            { .fd = g_fd, .events = POLLIN },
            { .fd = s_inv ? s_inv->fd : -1, .events = s_inv && s_inv->sent ? POLLIN : POLLOUT },
        };
        int wait = g_hid.down ? 100 : 500;
        int pr = poll(pfd, 3, wait);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0 && g_fd >= 0 && g_fd == pfd[1].fd && (pfd[1].revents & (POLLIN | POLLERR | POLLHUP))) adb_idle_read();
        if (pr > 0 && (pfd[0].revents & POLLIN)) {
            int r = plg_recv(sock, buf, sizeof(buf), 0);
            if (r < 0) break;
            if (r > 0) handle(sock, buf);
        }
        if (s_inv && s_inv->fd >= 0) {
            if (inv_step(s_inv, pr > 0 ? pfd[2].revents : 0, inv_device)) inv_done();
            if (s_inv->fd < 0) {
                s_inv_next = s_inv->next;
                tmp_free(s_listed, ADB_MAX_DEVS * sizeof(*s_listed)); s_listed = NULL;
                tmp_free(s_inv, sizeof(*s_inv)); s_inv = NULL;
            }
        }
        hid_hold_check();
        now = plg_mono_ms();
        int burst_due = 0;
        for (int i = 0; i < s_ndevs; i++) {
            if (s_burst_end[i] && now >= s_burst_end[i]) s_burst_end[i] = 0;
            if (s_burst_end[i] && now - s_last_state_ms >= 1100) burst_due = 1;
            if (s_burst_still[i] && now >= s_burst_still[i]) burst_due = 1;
        }
        if (s_ndevs > 0 && !g_hid.down &&
            (burst_due || !s_last_state_ms || now - s_last_state_ms >= ADB_STATE_INTERVAL_MS)) {
            report_states(sock);
        }
    }
    if (s_inv && s_inv->fd >= 0) close(s_inv->fd);
    tmp_free(s_inv, sizeof(*s_inv));
    tmp_free(s_listed, ADB_MAX_DEVS * sizeof(*s_listed));
    free(s_devs);
    adb_close_conn();
    close(sock);
    unlink(path);
    return 0;
}
#endif
