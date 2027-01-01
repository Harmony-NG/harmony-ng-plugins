#ifndef EP_H
#define EP_H

#define MAX_DEVS 4
#define MAX_ADHOC 5
#define MAX_SLOTS (MAX_DEVS + MAX_ADHOC)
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
#define FAIL_MAX 3
/* How long an ESC/VP21 command may take before its ":" (ESC/VP21 Command User's Guide, section 4.2:
 * https://www.epson.co.nz/d/pub/epson/techtips/escvp21%20command%20guide.pdf) */
#ifndef ESC_PWR_ON_MS
#define ESC_PWR_ON_MS 40000
#endif
#ifndef ESC_PWR_OFF_MS
#define ESC_PWR_OFF_MS 10000
#endif
#ifndef ESC_SOURCE_MS
#define ESC_SOURCE_MS 5000
#endif
#ifndef ESC_OTHER_MS
#define ESC_OTHER_MS 3000
#endif
/* A PowerOn after a magic packet is tried again for this long, every WAKE_RETRY_MS, while the projector's network starts */
#ifndef WAKE_WAIT_MS
#define WAKE_WAIT_MS 30000
#endif
#ifndef WAKE_RETRY_MS
#define WAKE_RETRY_MS 1000
#endif
/* A report waits this long for the reply of a command that is still open */
#ifndef CMD_HOLD_MS
#define CMD_HOLD_MS 3000
#endif
#ifndef EP_WOL_BCAST
#define EP_WOL_BCAST ""
#endif
#ifndef EP_WOL_PORT
#define EP_WOL_PORT 0
#endif

enum { XP_PJLINK, XP_ESCVP, XP_WEB };
enum { PW_UNKNOWN, PW_OFF, PW_ON, PW_WARM, PW_COOL };
enum { OP_POLL, OP_POWER_ON, OP_POWER_OFF, OP_INPUT, OP_MUTE, OP_RAW, OP_TOGGLE };
enum { ER_NONE, ER_CONNECT, ER_SILENT, ER_AUTH, ER_PROTO, ER_REFUSED, ER_BUSY };
enum { XS_IDLE, XS_CONNECT, XS_GREET, XS_SEND, XS_REPLY };

typedef struct {
    const char *cmd, *label, *pj, *esc;
} input_t;

/* Each code is one that Epson publishes; an input without a code on a protocol is NULL there.
 * PJLink (INPT): "Input ports and corresponding input source number" of the L895E, 994F and W56S+:
 *   https://files.support.epson.com/docid/cpd6/cpd65465/EN/Monitoring/Concepts/pjlink.html
 *   https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Concepts/pjlink.html
 *   https://files.support.epson.com/docid/cpd6/cpd65395/EN/Monitoring/Concepts/pjlink.html
 *   (11 Computer 1, 12 Computer 2, 21 Video, 32 HDMI 1, 33 HDMI 2, 41 USB, 52 LAN, 56 HDBaseT, 57 Miracast, 53 USB Display)
 * ESC/VP21 (SOURCE): the command list of the 994F
 *   https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Reference/esc_vp21_command_list.html
 *   (10 Computer 1, 20 Computer 2, 30 HDMI 1, A0 HDMI 2, 41 Video, 52 USB, 53 LAN, 56 Miracast), and for S-Video the guide of
 *   the home projectors https://www.epson.com.au/d/pub/epson/drivers/h_escvp21_e_h.pdf (40 steps through the video inputs, 41 RCA, 42 S-Video).
 * HDBaseT: SOURCE 80 is in the ESC/VP21 command list of the EB-G6750WU (page 150 of its manual, marked "EB-G6750WU only"):
 *   https://fitness.manualsonline.com/manuals/mfg/epson/ebg6150.html?p=150
 * Left out, no single code in Epson's documents: Component (14 or 15, or 23 or 24, by model), HDMI 3 and 4, SDI, WirelessHD. */
static const input_t s_inputs[] = {
    {"InputHdmi1", "HDMI 1", "32", "30"},
    {"InputHdmi2", "HDMI 2", "33", "A0"},
    {"InputComputer1", "Computer 1", "11", "10"},
    {"InputComputer2", "Computer 2", "12", "20"},
    {"InputVideo", "Video", "21", "41"},
    {"InputSVideo", "S-Video", NULL, "42"},
    {"InputUsb", "USB", "41", "52"},
    {"InputLan", "LAN", "52", "53"},
    {"InputScreenMirroring", "Screen Mirroring", "57", "56"},
    {"InputHdbaset", "HDBaseT", "56", "80"},
};
#define N_INPUTS ((int)(sizeof(s_inputs) / sizeof(s_inputs[0])))

typedef struct {
    int op, arg, step, pair;
    int detect, detected;       /* a poll that finds the protocol before a command; a command that had one */
    int wake, prev_power;       /* a PowerOn after a magic packet; the power state before an open power command, plus 1 */
    int decided;                /* a PowerOn that was judged at the front of the queue: held or sent */
    uint64_t since, retry_at, wake_until;
    char id[32], text[48];
} job_t;

typedef struct {
    int fd, stage, after, events, sent, err, code, reused, stale, tries, xp, exch_ms;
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
    int power, reach, fails, muted, mac_learned, auth_logged, in_idx, warned_idx, bad_proto, auth_seen, model_done, pair_only;
    char model[40];
    unsigned w_nc;
    int w_have;
    char w_realm[64], w_nonce[96], w_opaque[64], w_qop[16], w_alg[16];
    uint64_t next_poll, burst_until, still_at, pend_until, last_cmd, seen_at;
    int pend_on, pend_in, pend_in_idx;
    uint64_t pend_in_until;
    int rep_power, rep_avail, rep_muted;
    char rep_in[64];
} ep_dev_t;

static const input_t *input_by_cmd(const char *cmd) {
    for (int i = 0; i < N_INPUTS; i++)
        if (plg_streq(s_inputs[i].cmd, cmd)) return &s_inputs[i];
    return NULL;
}

static int input_by_pj(const char *code) {
    for (int i = 0; i < N_INPUTS; i++)
        if (s_inputs[i].pj && plg_streq(s_inputs[i].pj, code)) return i;
    return -1;
}

static int input_by_esc(const char *code) {
    for (int i = 0; i < N_INPUTS; i++)
        if (s_inputs[i].esc && plg_streq(s_inputs[i].esc, code)) return i;
    return -1;
}

#endif
