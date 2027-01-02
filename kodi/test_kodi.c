/* What test_fake_kodi.py cannot see: the times a real build has, when it tries to connect (on a clock of the test),
 * the router's address, a real echo request.
 * gcc -I../common -I$BEARSSL_DIR/inc test_kodi.c libbearssl.a && ./a.out */
#include <assert.h>
#include "plugin.h"
static uint64_t s_clock = 1000000;
static int s_tick; /* how far the clock goes on each time it is read */
static uint64_t test_clock(void) {
    uint64_t t = s_clock;
    s_clock += (uint64_t)s_tick;
    return t;
}
#define plg_mono_ms test_clock
#define main kodi_main
#include "kodi.c"
#undef main

static void test_times(void) {
    assert(SHUTDOWN_MS == 10000);
    assert(BACK_MS == 10000);
    assert(SLOW_MS == 60000);
    assert(REPORT_SOON_MS > 1000 && REPORT_MS >= REPORT_SOON_MS); /* the Hub refuses two within a second */
    assert(HEARTBEAT_MS < 30000);
    assert(JOB_MS < 5000); /* the Hub's wait for an answer */
}

/* A new device that is not connected */
static dev_t_ *fresh(int n, const char *id) {
    s_ndev = n + 1;
    memset(&s_dev[n], 0, sizeof(s_dev[n]));
    s_dev[n].ws.fd = -1;
    snprintf(s_dev[n].c.id, sizeof(s_dev[n].c.id), "%s", id);
    snprintf(s_dev[n].c.host, sizeof(s_dev[n].c.host), "192.0.2.%d", n + 1);
    return &s_dev[n];
}

/* The next try is made when it is due, and fails: how long until the one after it */
static int fails(dev_t_ *d, int refused) {
    if (s_clock < d->retry_at) s_clock = d->retry_at;
    if (!refused) s_clock += CONNECT_MS; /* silence takes as long as it may */
    lost_by(d, refused ? "refused" : "silent", refused);
    assert(!d->shown && d->st == ST_OFF); /* no try that fails says that it is on */
    return (int)(d->retry_at - s_clock);
}

static void test_retries(void) {
    static const int want[] = {1000, 2000, 5000, 5000, 5000, 5000};
    dev_t_ *d = fresh(0, "8");
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) assert(fails(d, 0) == want[i]);

    for (int round = 0; round < 2; round++) { /* refused: every second for a minute, then every 5 s */
        uint64_t first = 0;
        int tries = 0;
        while (fails(d, 1) == 1000) {
            if (!tries++) first = s_clock;
            assert(tries <= 60);
        }
        assert(tries == 60 && s_clock - first == 60000);
        for (int i = 0; i < 20; i++) assert(fails(d, 1) == 5000);
        assert(fails(d, 0) == 5000); /* silent in between: the next refusal starts a new minute */
    }

    fails(d, 1);
    leaves(d, "System.OnQuit", "{\"exitcode\":66}"); /* it goes, and is refused while it starts again */
    assert(d->retry_at == s_clock + LEAVING_MS && d->stay == d->retry_at && !d->refused_at && !d->down);
    assert(fails(d, 1) == 1000);
}

/* A read that is worth nothing, while the clock goes on between two looks at it: what was known stays */
static void test_dropped_read(void) {
    for (int tick = 0; tick < 3; tick++) {
        for (int played = 0; played < 2; played++) { /* something changed during the read; a play without a player yet */
            int timeout = -1;
            dev_t_ *d = fresh(0, "8");
            d->st = ST_READY;
            d->shown = 1;
            d->now.player = P_VIDEO;
            d->ws.last_rx_ms = d->ask_until = s_clock;
            d->ask = ASK_SETTLE;
            if (played) d->play_at = s_clock;
            else d->again = 2;
            s_tick = tick;
            dev_work(d, &timeout);
            s_tick = 0;
            assert(d->shown && d->behind && d->read_at);
            s_clock = d->behind + GRACE_MS; /* but not for ever */
            d->ws.last_rx_ms = s_clock;
            d->read_at = s_clock + 1000;
            dev_work(d, &timeout);
            assert(!d->shown);
        }
    }
}

static void sent(const char *id, const char *command, const char *more) {
    char buf[400];
    snprintf(buf, sizeof(buf), "{\"event\":\"command_sent\",\"data\":{\"device\":\"%s\",\"command\":\"%s\",\"commandId\":\"c_1\","
             "\"transport\":\"ir\",\"action\":\"tap\",\"origin\":\"ui\"%s}}", id, command, more);
    handle(buf);
}

static void test_power_on(void) {
    static const struct { const char *id, *command, *more; } no[] = {
        {"8", "PowerToggle", ",\"power\":\"toggle\""}, {"8", "Power", ",\"power\":\"toggle\""},
        {"8", "PowerToggle", ",\"power\":\"on\""}, {"8", "Power", ",\"power\":\"on\""}, /* a guess of the Hub */
        {"8", "PowerOn", ",\"power\":\"toggle\""}, {"8", "PowerOn", ""}, {"8", "PowerOff", ",\"power\":\"off\""},
        {"8", "PowerToggle", ",\"power\":\"off\""}, {"8", "Info", ""}, {"", "PowerOn", ",\"power\":\"on\""},
        {"7", "PowerOn", ",\"power\":\"on\""}, {"7", "PowerOn", ",\"power\":\"on\",\"linkedTo\":[\"8\"]"}, /* the TV's */
        {"8", "x\\\",\\\"power\\\":\\\"on", ""}};
    dev_t_ *d = fresh(0, "8"), *other = fresh(1, "9");
    for (int i = 0; i < 5; i++) fails(d, 0);
    fails(other, 0);
    dev_t_ before = *d, before2 = *other;
    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        sent(no[i].id, no[i].command, no[i].more);
        assert(memcmp(d, &before, sizeof(before)) == 0);
    }

    s_clock += 100;
    sent("8", "PowerOn", ",\"power\":\"on\"");
    assert(d->retry_at == s_clock && !d->shown && !d->down && memcmp(other, &before2, sizeof(before2)) == 0);
    uint64_t at = s_clock;
    while (fails(d, 0) == 1000) assert(s_clock < at + 60000);
    assert(s_clock >= at + 60000 && s_clock < at + 60000 + 1000 + CONNECT_MS);
    for (int i = 0; i < 5; i++) assert(fails(d, 0) == 5000);

    /* never before the time a shutdown gets, and its "off" stays */
    d->can = 1;
    leaves(d, "System.OnQuit", "{\"exitcode\":64}");
    at = s_clock;
    assert(d->down == DOWN_WAIT && d->down_at == at + 10000);
    s_clock += 500;
    sent("8", "PowerOn", ",\"power\":\"on\"");
    assert(d->retry_at == at + 10000 && d->down == DOWN_WAIT && d->down_at == at + 10000);
    assert(fails(d, 0) == 1000);

    fresh(0, "8"); /* connected: nothing to do */
    d->st = ST_READY;
    before = *d;
    sent("8", "PowerOn", ",\"power\":\"on\"");
    assert(memcmp(d, &before, sizeof(before)) == 0);
    s_ndev = 0;
}

static void test_gateway(void) {
    const char *path = "test_kodi.route";
    static const char head[] = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n";
    static const struct { const char *rows; const char *ip; } t[] = {
        {"wlan0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\nwlan0\t00000000\tFE01A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n", "192.168.1.254"},
        {"wlan0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n", "0.0.0.0"},
        {"", "0.0.0.0"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        FILE *f = fopen(path, "w");
        assert(f);
        fprintf(f, "%s%s", head, t[i].rows);
        fclose(f);
        if (htonl(1) != 1) assert(gateway(path).s_addr == inet_addr(t[i].ip)); /* the rows are little endian, as here */
    }
    unlink(path);
    assert(gateway(path).s_addr == 0);
}

static void test_ping(void) {
    struct in_addr me = {htonl(INADDR_LOOPBACK)}, from;
    unsigned gen;
    int r;
    s_ping = ping_open();
    if (s_ping < 0) {
        printf("[*] no ICMP socket for this user: echo request not tried\n");
        return;
    }
    for (unsigned want = 0xFFFFFFF0u; want != 3; want++) { /* other numbers, other checksums */
        ping(me, want);
        struct pollfd p = {.fd = s_ping, .events = POLLIN};
        while ((r = ping_answer(&from, &gen)) != 1) assert(r == 0 || poll(&p, 1, 1000) == 1); /* 0: our own question */
        assert(gen == want && from.s_addr == me.s_addr);
    }
    close(s_ping);
    printf("[*] real echo requests answered\n");
}

int main(void) {
    test_times();
    test_retries();
    test_dropped_read();
    test_power_on();
    test_gateway();
    test_ping();
    printf("[*] kodi self-check OK\n");
    return 0;
}
