#ifndef EP_H
#define EP_H

#define MAX_DEVS 4
#define MAX_IN 16
#define MAX_Q 4

#ifndef POLL_MS
#define POLL_MS 10000
#endif
#ifndef BURST_POLL_MS
#define BURST_POLL_MS 2000
#endif
#ifndef BURST_MS
#define BURST_MS 30000
#endif
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 1100
#endif
#ifndef STILL_MS
#define STILL_MS 2500
#endif
#ifndef COOL_WAIT_MS
#define COOL_WAIT_MS 120000
#endif
#ifndef CONNECT_MS
#define CONNECT_MS 1200
#endif
#ifndef EXCHANGE_MS
#define EXCHANGE_MS 1500
#endif
#ifndef ADHOC_IDLE_MS
#define ADHOC_IDLE_MS 600000
#endif
#ifndef WEB_BACKOFF_MS
#define WEB_BACKOFF_MS 300000
#endif
#define FAIL_MAX 3
#ifndef EP_WOL_BCAST
#define EP_WOL_BCAST ""
#endif
#ifndef EP_WOL_PORT
#define EP_WOL_PORT 0
#endif

enum { XP_PJLINK, XP_ESCVP, XP_WEB };
enum { PW_UNKNOWN, PW_OFF, PW_ON, PW_WARM, PW_COOL };
enum { OP_POLL, OP_POWER_ON, OP_POWER_OFF, OP_INPUT, OP_MUTE, OP_CMODE, OP_RAW };
enum { ER_NONE, ER_CONNECT, ER_SILENT, ER_AUTH, ER_PROTO, ER_REFUSED };
enum { XS_IDLE, XS_CONNECT, XS_GREET, XS_SEND, XS_REPLY };

typedef struct {
    const char *cmd, *label, *pj, *esc;
} input_t;

static const input_t s_inputs[] = {
    {"InputHdmi1", "HDMI 1", "32", "30"},
    {"InputHdmi2", "HDMI 2", "33", "A0"},
    {"InputHdmi3", "HDMI 3", "34", NULL},
    {"InputHdmi4", "HDMI 4", "35", NULL},
    {"InputHdmi", "HDMI", "31", NULL},
    {"InputComputer1", "Computer 1", "11", "10"},
    {"InputComputer2", "Computer 2", "12", "20"},
    {"InputComputer", "Computer", "13", NULL},
    {"InputVideo", "Video", "21", "40"},
    {"InputSVideo", "S-Video", "22", "41"},
    {"InputComponent", "Component", "23", "42"},
    {"InputUsb", "USB", "41", "52"},
    {"InputLan", "LAN", "51", "53"},
    {"InputScreenMirroring", "Screen Mirroring", "52", "56"},
    {"InputHdbaset", "HDBaseT", "80", "80"},
    {"InputSdi", "SDI", NULL, "B0"},
    {"InputWirelessHd", "WirelessHD", NULL, "D0"},
};
#define N_INPUTS ((int)(sizeof(s_inputs) / sizeof(s_inputs[0])))

typedef struct {
    const char *name, *code;
    int home_only;
} cmode_t;

/* The 16 modes of the select command in the manifest (a select holds at most 16) */
static const cmode_t s_cmodes[] = {
    {"Auto", "00", 0},
    {"Natural", "07", 0},
    {"Cinema", "15", 0},
    {"Theatre", "05", 1},
    {"Theatre Black 1", "09", 1},
    {"Theatre Black 2", "0A", 1},
    {"Bright Cinema", "0C", 0},
    {"Dynamic", "06", 0},
    {"Vivid", "23", 0},
    {"Game", "0D", 0},
    {"Photo", "01", 0},
    {"Presentation", "11", 0},
    {"THX", "13", 1},
    {"Digital Cinema", "22", 1},
    {"Stage", "16", 0},
    {"B&W Cinema", "20", 1},
};
#define N_CMODES ((int)(sizeof(s_cmodes) / sizeof(s_cmodes[0])))

typedef struct {
    int op, arg, step, xp, pair;
    char id[32], text[48];
} job_t;

typedef struct {
    int fd, stage, after, events, sent, err, code, reused, stale, tries, xp;
    uint64_t deadline;
    char cmd[64];
    char tx[480];
    size_t tx_len, tx_off;
    char rx[640];
    size_t rx_len;
} ex_t;

typedef struct {
    char id[64], host[64], pj_pass[48], web_pass[48], mac[24], proto[16];
    int port;
    int n_in;
    struct { char name[64], cmd[64]; } in[MAX_IN];
} dev_cfg_t;

typedef struct {
    int used, reported;
    dev_cfg_t c;
    lookup_t lk;
    ex_t ex;
    job_t q[MAX_Q];
    int nq, waiting, cfd;
    int cands[3], ncand, cand, locked, tried;
    int power, reach, fails, muted, mac_learned, auth_logged, in_idx, warned_idx, bad_proto, auth_seen, mode_idx, model_done, model_biz;
    char model[40];
    unsigned w_nc;
    int w_have;
    char w_realm[64], w_nonce[96], w_opaque[64], w_qop[16], w_alg[16];
    uint64_t next_poll, burst_until, still_at, pend_until, last_cmd, web_off_until;
    int web_logged;
    int pend_on, pend_in, pend_in_idx;
    uint64_t pend_in_until;
    int rep_power, rep_avail, rep_muted, rep_mode;
    char rep_in[64];
} ep_dev_t;

static const input_t *input_by_cmd(const char *cmd) {
    for (int i = 0; i < N_INPUTS; i++)
        if (plg_streq(s_inputs[i].cmd, cmd)) return &s_inputs[i];
    return NULL;
}

static int input_by_pj(const char *code) {
    if (plg_streq(code, "53")) code = "51";
    for (int i = 0; i < N_INPUTS; i++)
        if (s_inputs[i].pj && plg_streq(s_inputs[i].pj, code)) return i;
    return -1;
}

static int cmode_by_name(const char *name) {
    for (int i = 0; i < N_CMODES; i++)
        if (plg_streq(s_cmodes[i].name, name)) return i;
    return -1;
}

static int cmode_by_code(const char *code) {
    for (int i = 0; i < N_CMODES; i++)
        if (plg_streq(s_cmodes[i].code, code)) return i;
    return -1;
}

static int input_by_esc(const char *code) {
    for (int i = 0; i < N_INPUTS; i++)
        if (s_inputs[i].esc && plg_streq(s_inputs[i].esc, code)) return i;
    return -1;
}

#endif
