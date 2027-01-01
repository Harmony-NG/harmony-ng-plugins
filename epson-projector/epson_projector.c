/* Epson projectors over IP: power, input and AV mute, with the state reported to the Hub. One poll() loop,
 * no threads: each projector has at most one exchange in flight, and nothing here waits for a projector.
 *
 * ep.h: devices, jobs, input table. ep_net.h: the non-blocking connection of an exchange. ep_pjlink.h: PJLink class 1 and 2, one
 * connection per command. ep_escvp.h: ESC/VP.net, one connection kept open. ep_web.h: Web Control over HTTP. */
#define _GNU_SOURCE
#define ID "epson-projector"
#define PRIVATE_LOG
#define HUB_INPUTS input_command
#include <bearssl_hash.h>
#include "events.h"
#include "hub_devices.h"
#include "lookup.h"
#include "wol.h"
#include "ep.h"
#include "ep_net.h"
#include "ep_pjlink.h"
#include "ep_escvp.h"
#include "ep_web.h"

static const char *s_data;
static int s_hub_fd = -1;
static ep_dev_t s_dev[MAX_SLOTS];
static dev_cfg_t s_new[MAX_DEVS];
static int s_nnew, s_over, s_over_said, s_dirty;
static uint64_t s_reported;
static inv_t s_inv = {.fd = -1};

static int input_command(const char *cmd) {
    return plg_prefix(cmd, "Input");
}

static void reply(const char *id, int ok, const char *reason) {
    plg_msg_t m;
    if (!id[0]) return;
    memset(&m, 0, sizeof(m));
    snprintf(m.id, sizeof(m.id), "%s", id);
    plg_reply(s_hub_fd, &m, ok, reason);
}

/* ---- Settings ---- */

static void cfg_read(dev_cfg_t *c, const char *json) {
    plg_json_str(json, "host", c->host, sizeof(c->host));
    if (!c->host[0]) plg_json_str(json, "ip_address", c->host, sizeof(c->host));
    c->port = (int)plg_json_num(json, "port", 0, 0, 65535);
    plg_json_str(json, "protocol", c->proto, sizeof(c->proto));
    plg_json_str(json, "pjlink_password", c->pj_pass, sizeof(c->pj_pass));
    plg_json_str(json, "web_password", c->web_pass, sizeof(c->web_pass));
    plg_json_str(json, "mac", c->mac, sizeof(c->mac));
}

static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    dev_cfg_t *c = &s_new[s_nnew];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (strcmp(v, ID) != 0) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (strcmp(v, "plugin") != 0) return;
    if (s_nnew == MAX_DEVS) {
        s_over++;
        return;
    }
    if (!cfg[0]) cfg = dev;
    memset(c, 0, sizeof(*c));
    plg_json_str(dev, "id", c->id, sizeof(c->id));
    cfg_read(c, cfg);
    for (int i = 0; i < s_nnew; i++)
        if (strcmp(s_new[i].id, c->id) == 0) return;
    const char *name, *cmd;
    for (int i = 0; c->n_in < MAX_IN && (name = inv_input(&s_inv, i, &cmd)); i++) {
        snprintf(c->in[c->n_in].name, sizeof(c->in[0].name), "%s", name);
        snprintf(c->in[c->n_in++].cmd, sizeof(c->in[0].cmd), "%s", cmd);
    }
    if (c->id[0] && c->host[0]) s_nnew++;
}

/* ---- Devices ---- */

static void dev_free(ep_dev_t *d) {
    ex_close(&d->ex);
    esc_drop(d);
    lookup_stop(&d->lk);
    memset(d, 0, sizeof(*d));
    d->ex.fd = d->cfd = -1;
    d->in_idx = d->warned_idx = -1;
}

static void proto_set(ep_dev_t *d, const char *proto) {
    int fixed = plg_streq(proto, "pjlink") ? XP_PJLINK : plg_streq(proto, "escvpnet") ? XP_ESCVP : plg_streq(proto, "webcontrol") ? XP_WEB : -1;
    int known = !proto[0] || plg_streq(proto, "auto") || fixed >= 0;
    if (!known && !d->bad_proto) printf("[-] " ID ": unknown protocol \"%.16s\", detecting it\n", proto);
    d->bad_proto = !known;
    int ncand = fixed >= 0 ? 1 : 3, first = fixed >= 0 ? fixed : XP_PJLINK;
    if (d->ncand == ncand && d->cands[0] == first) return;
    d->ncand = ncand;
    d->cands[0] = first;
    d->cands[1] = XP_ESCVP;
    d->cands[2] = XP_WEB;
    d->cand = d->tried = d->locked = 0;
    esc_drop(d);
}

static void dev_set(ep_dev_t *d, const dev_cfg_t *c, int inputs) {
    int moved = !d->used;
    if (moved) {
        dev_free(d);
        d->used = 1;
        d->power = PW_UNKNOWN;
        d->muted = -1;
        d->rep_muted = -1;
        snprintf(d->lk.host, sizeof(d->lk.host), "%s", c->host);
    }
    dev_cfg_t old = d->c;
    d->c = *c;
    proto_set(d, c->proto);
    if (strcmp(old.web_pass, c->web_pass) != 0) {
        esc_drop(d);
    }
    if (!inputs) {
        memcpy(d->c.in, old.in, sizeof(old.in));
        d->c.n_in = old.n_in;
        snprintf(d->c.id, sizeof(d->c.id), "%s", old.id);
    }
}

static ep_dev_t *dev_find(const char *host, int port) {
    for (int i = 0; i < MAX_SLOTS; i++)
        if (s_dev[i].used && strcmp(s_dev[i].c.host, host) == 0 && s_dev[i].c.port == port) return &s_dev[i];
    return NULL;
}

/* A projector outside the list that has nothing to do: no job, nothing held, no open exchange */
static int adhoc_idle(const ep_dev_t *d) {
    return d->used && !d->reported && !d->nq && !d->pend_on && !d->pend_in && !d->ex.stage;
}

/* The projectors of the Hub's list have MAX_DEVS places; a Check or a command for one that is not in the list has MAX_ADHOC more.
 * When both are taken, the one that was used longest ago and has nothing to do gives its place up. */
static ep_dev_t *dev_alloc(int listed) {
    int adhoc = 0;
    ep_dev_t *old = NULL;
    for (int i = 0; i < MAX_SLOTS; i++) {
        adhoc += s_dev[i].used && !s_dev[i].reported;
        if (adhoc_idle(&s_dev[i]) && (!old || s_dev[i].last_cmd < old->last_cmd)) old = &s_dev[i];
    }
    if (!listed && adhoc >= MAX_ADHOC) {
        if (!old) return NULL;
        dev_free(old);
        return old;
    }
    for (int i = 0; i < MAX_SLOTS; i++)
        if (!s_dev[i].used) return &s_dev[i];
    return NULL;
}

static int n_reported(void) {
    int n = 0;
    for (int i = 0; i < MAX_SLOTS; i++) n += s_dev[i].used && s_dev[i].reported;
    return n;
}

static int same_inputs(const dev_cfg_t *a, const dev_cfg_t *b) {
    if (strcmp(a->id, b->id) != 0 || a->n_in != b->n_in) return 0;
    for (int i = 0; i < a->n_in; i++)
        if (strcmp(a->in[i].name, b->in[i].name) != 0 || strcmp(a->in[i].cmd, b->in[i].cmd) != 0) return 0;
    return 1;
}

/* The whole list was read: the devices of the Hub replace those known until now */
static void inv_done(void) {
    int changed = 0;
    if (s_over != s_over_said) printf("[!] " ID ": the Hub lists more than %d projectors, only the first %d are served\n", MAX_DEVS, MAX_DEVS);
    s_over_said = s_over;
    for (int i = 0; i < MAX_SLOTS; i++) {
        ep_dev_t *d = &s_dev[i];
        int keep = 0;
        for (int k = 0; k < s_nnew && d->used && d->reported; k++) keep |= strcmp(s_new[k].host, d->c.host) == 0 && s_new[k].port == d->c.port;
        if (d->used && d->reported && !keep) {
            dev_free(d);
            changed = 1;
        }
    }
    for (int k = 0; k < s_nnew; k++) {
        ep_dev_t *d = dev_find(s_new[k].host, s_new[k].port);
        if (!d && !(d = dev_alloc(1))) continue;
        changed |= !d->used || !d->reported || !same_inputs(&d->c, &s_new[k]);
        dev_set(d, &s_new[k], 1);
        d->reported = 1;
    }
    if (!changed) return;
    s_dirty = 1;
    printf("[*] " ID ": reporting the state of %d device(s) to the Hub\n", n_reported());
}

static ep_dev_t *dev_for_cmd(const char *buf, const plg_msg_t *m) {
    dev_cfg_t c;
    memset(&c, 0, sizeof(c));
    cfg_read(&c, buf);
    snprintf(c.host, sizeof(c.host), "%s", m->host);
    ep_dev_t *d = dev_find(c.host, c.port);
    if (!d) {
        if (!(d = dev_alloc(0))) return NULL;
        printf("[*] " ID ": a command for a projector that is not in the Hub's list\n");
    }
    dev_set(d, &c, 0);
    d->pair_only = 0;
    d->last_cmd = plg_mono_ms();
    return d;
}

static void dev_learn(ep_dev_t *d) {
    char ip[16];
    if (d->mac_learned || !d->lk.ip.s_addr) return;
    d->mac_learned = 1;
    if (inet_ntop(AF_INET, &d->lk.ip, ip, sizeof(ip))) wol_learn_at(s_data, d->c.host, ip);
}

/* ---- State ---- */

static int power_class(const ep_dev_t *d) {
    if (!d->reach) return 0;
    return d->power == PW_ON || d->power == PW_WARM ? 2 : d->power == PW_OFF || d->power == PW_COOL ? 1 : 0;
}

/* The name of the Hub's input list that stands for the projector's input */
static const char *input_name(ep_dev_t *d) {
    if (power_class(d) != 2 || d->in_idx < 0 || !d->c.n_in) return NULL;
    const input_t *in = &s_inputs[d->in_idx];
    for (int i = 0; i < d->c.n_in; i++)
        if (d->c.in[i].cmd[0] && plg_streq(d->c.in[i].cmd, in->cmd)) return d->c.in[i].name;
    for (int i = 0; i < d->c.n_in; i++)
        if (plg_streq(d->c.in[i].name, in->label) || plg_streq(d->c.in[i].name, in->cmd)) return d->c.in[i].name;
    if (d->warned_idx != d->in_idx) {
        d->warned_idx = d->in_idx;
        printf("[-] " ID ": input %s is not in the device's input list\n", in->label);
    }
    return NULL;
}

static void note_state(ep_dev_t *d) {
    const char *in = input_name(d);
    int mute = power_class(d) == 2 ? d->muted : -1;
    if (!d->reported) return;
    if (d->rep_avail != d->reach || d->rep_power != power_class(d) || d->rep_muted != mute || strcmp(d->rep_in, in ? in : "") != 0)
        s_dirty = 1;
}

/* A command that waits for the end of a warm-up or a cool-down */
static int pending(const ep_dev_t *d) {
    return d->pend_on || d->pend_in;
}

/* The device is polled: its state is reported, a command started a burst of polls, or a command waits for a state */
static int polled(const ep_dev_t *d, uint64_t now) {
    return d->reported || pending(d) || now < d->burst_until;
}

static void report(void) {
    errno = 0;
    for (int i = 0; i < MAX_SLOTS; i++) {
        ep_dev_t *d = &s_dev[i];
        if (!d->used || !d->reported) continue;
        int pc = power_class(d);
        hub_state_t h = {.id = d->c.id, .volume = -1, .muted = -1, .available = d->reach};
        h.power = pc == 2 ? "on" : pc == 1 ? "off" : "unknown";
        h.input = input_name(d);
        if (pc == 2) h.muted = d->muted;
        hub_state_add(&h);
        d->rep_avail = d->reach;
        d->rep_power = pc;
        d->rep_muted = h.muted;
        snprintf(d->rep_in, sizeof(d->rep_in), "%s", h.input ? h.input : "");
        if (d->still_at <= plg_mono_ms()) d->still_at = 0;
    }
    hub_state_send(s_hub_fd, ID);
    s_dirty = errno != 0;
    s_reported = plg_mono_ms();
}

static uint64_t report_at(void) {
    if (!s_dirty && !n_reported()) return UINT64_MAX;
    uint64_t at = s_dirty ? 0 : s_reported + HEARTBEAT_MS;
    for (int i = 0; i < MAX_SLOTS; i++) {
        const ep_dev_t *d = &s_dev[i];
        if (!d->used || !d->reported) continue;
        /* the reply of a command comes first; one that stays open (a power command of ESC/VP.net takes up to 40 s) does not hold the report back for long */
        if (d->nq && d->q[0].op != OP_POLL && d->q[0].since + CMD_HOLD_MS > at) at = d->q[0].since + CMD_HOLD_MS;
        if (d->still_at && !s_dirty && d->still_at < at) at = d->still_at;
    }
    return s_reported && at < s_reported + REPORT_GAP_MS ? s_reported + REPORT_GAP_MS : at;
}

/* ---- Jobs ---- */

static const char *input_code(int xp, int idx) {
    return xp == XP_PJLINK ? s_inputs[idx].pj : s_inputs[idx].esc;
}

/* 1 and the command in ex.cmd, 0 when the job is over; steps a transport has nothing for are skipped */
static int plan_job(ep_dev_t *d, job_t *j) {
    for (int guard = 0; guard < 8; guard++) {
        int xp = cur_xp(d), r;
        d->ex.xp = xp;
        d->ex.exch_ms = 0;
        r = xp == XP_ESCVP ? esc_plan(d, j) : xp == XP_WEB ? web_plan(d, j) : pj_plan(d, j);
        if (r >= 0) return r;
        j->step++;
    }
    return 0;
}

static int xp_begin(ep_dev_t *d, uint64_t now) {
    return d->ex.xp == XP_ESCVP ? esc_begin(d, now) : d->ex.xp == XP_WEB ? web_begin(d, now) : pj_begin(d, now);
}

static int xp_step(ep_dev_t *d, short rev, uint64_t now) {
    return d->ex.xp == XP_ESCVP ? esc_step(d, rev, now) : d->ex.xp == XP_WEB ? web_step(d, rev, now) : pj_step(d, rev, now);
}

static int xp_apply(ep_dev_t *d, const job_t *j) {
    return d->ex.xp == XP_ESCVP ? esc_apply(d, j, d->ex.rx) : d->ex.xp == XP_WEB ? web_apply(d, j) : pj_apply(d, j, d->ex.rx);
}

static void job_pop(ep_dev_t *d) {
    memmove(&d->q[0], &d->q[1], (size_t)(d->nq - 1) * sizeof(d->q[0]));
    d->nq--;
}

static int job_add(ep_dev_t *d, int op, int arg, const char *text, const char *id, uint64_t now) {
    if (d->nq && d->q[0].op == OP_POLL && !d->q[0].detect && !d->q[0].pair) {
        ex_close(&d->ex);
        job_pop(d);
    }
    if (d->nq == MAX_Q) return 0;
    job_t *j = &d->q[d->nq++];
    memset(j, 0, sizeof(*j));
    j->op = op;
    j->arg = arg;
    j->since = now;
    snprintf(j->text, sizeof(j->text), "%s", text ? text : "");
    snprintf(j->id, sizeof(j->id), "%s", id ? id : "");
    if (op != OP_POLL) {
        d->burst_until = now + BURST_MS;
        if (d->next_poll > now + 500) d->next_poll = now + 500;
    }
    return 1;
}

/* The answer to the pairing button: what was found, read only */
static void pair_done(ep_dev_t *d, int err, const char *note) {
    static const char *const names[] = {"PJLink", "ESC/VP.net", "Web Control"};
    char msg[160], ip[16] = "", mac[18] = "", cfg[48] = "";
    if (err != ER_NONE) {
        const char *why = "No answer from the projector";
        if (err == ER_AUTH)
            why = d->c.pj_pass[0] || d->c.web_pass[0] ? "The projector refused the password"
                                                       : "The projector asks for a password. Save the device with it, then press Check again.";
        plg_status(ID, 0, "start_pair", "error", why, "");
        return;
    }
    if (d->lk.ip.s_addr && inet_ntop(AF_INET, &d->lk.ip, ip, sizeof(ip)) && wol_arp_lookup(ip, mac) == 0)
        snprintf(cfg, sizeof(cfg), "\"mac\": \"%s\"", mac);
    if (d->model[0]) snprintf(msg, sizeof(msg), "Found %.60s over %s%s", d->model, names[cur_xp(d)], note);
    else snprintf(msg, sizeof(msg), "Found a projector over %s%s", names[cur_xp(d)], note);
    plg_status(ID, 1, "start_pair", "done", msg, cfg);
}

static void job_finish(ep_dev_t *d, int err, uint64_t now) {
    job_t *j = &d->q[0];
    int ok = err == ER_NONE;
    if (j->pair) pair_done(d, err, "");
    if (err != ER_SILENT) reply(j->id, ok, ok ? NULL : pj_reason(err, d->ex.code));
    if (!ok && d->reach && j->prev_power && (j->op == OP_POWER_ON || j->op == OP_POWER_OFF)) d->power = j->prev_power - 1;
    if (j->op == OP_POLL) {
        int busy = now < d->burst_until || d->power == PW_WARM || d->power == PW_COOL || pending(d);
        d->next_poll = now + (busy ? BURST_POLL_MS : POLL_MS);
    } else if (ok && (j->op == OP_POWER_ON || j->op == OP_POWER_OFF || j->op == OP_INPUT)) {
        d->still_at = now + STILL_MS;
    }
    int detect_failed = j->detect && !ok && err != ER_SILENT;
    job_pop(d);
    note_state(d);
    /* The poll that was to find the protocol found none: the command that waited for it fails the same way */
    if (detect_failed && d->nq && d->q[0].detected && !d->q[0].wake) job_finish(d, err, now);
}

/* PowerToggle and AvMuteToggle: the job becomes the command for the state that was read (arg 1 is the mute) */
static void toggle_resolve(ep_dev_t *d, job_t *j) {
    if (j->arg) {
        j->op = OP_MUTE;
        j->arg = d->muted != 1;
    } else {
        j->op = d->power != PW_ON && d->power != PW_WARM ? OP_POWER_ON : OP_POWER_OFF;
    }
    j->step = 0;
    j->prev_power = j->decided = 0;
}

static void exchange_failed(ep_dev_t *d, uint64_t now) {
    if (d->ex.stale) {
        d->ex.stale = 0;
        if (xp_begin(d, now) == 0) return;
    }
    int err = d->ex.err;
    if (err == ER_AUTH) d->auth_seen = 1;
    if (!d->locked && !(d->q[0].op != OP_POLL && d->ex.sent) && ++d->tried < d->ncand) {
        d->cand = (d->cand + 1) % d->ncand;
        d->q[0].step = 0;
        return;
    }
    if (d->q[0].wake && !d->ex.sent && (err == ER_CONNECT || err == ER_BUSY)) {
        /* The magic packet went out: the projector's network takes a while to start */
        d->tried = 0;
        if (now < d->q[0].wake_until) {
            d->q[0].step = 0;
            d->q[0].retry_at = now + WAKE_RETRY_MS;
            return;
        }
        err = ER_SILENT;
    }
    if (d->auth_seen) err = ER_AUTH;
    d->auth_seen = d->tried = 0;
    /* A command that sets something, went out and got an answer that makes no sense may have worked: no claim either way */
    if (err == ER_PROTO && d->q[0].op != OP_POLL && d->q[0].op != OP_TOGGLE && d->ex.sent && !strchr(d->ex.cmd, '?')) err = ER_SILENT;
    if (err == ER_AUTH && !d->auth_logged) {
        d->auth_logged = 1;
        printf("[-] " ID ": %s refused the password\n", d->c.id[0] ? d->c.id : "a projector");
    }
    if (++d->fails >= FAIL_MAX) {
        d->reach = 0;
        d->power = PW_UNKNOWN;
        d->locked = 0;
        d->cand = 0;
        esc_drop(d);
    }
    lookup_doubt(&d->lk);
    job_finish(d, err, now);
}

static void exchange_done(ep_dev_t *d, uint64_t now) {
    job_t *j = &d->q[0];
    int err = xp_apply(d, j);
    if (err == ER_PROTO) {
        d->ex.err = err;
        exchange_failed(d, now);
        return;
    }
    d->fails = d->tried = d->auth_seen = 0;
    d->locked = 1;
    d->reach = 1;
    d->seen_at = now;
    d->auth_logged = 0;
    dev_learn(d);
    /* A refused question ends the poll only when it is the power state: the others are still asked */
    if (err != ER_NONE && !(err == ER_REFUSED && j->op == OP_POLL && j->step)) {
        job_finish(d, err, now);
        return;
    }
    if (j->op == OP_TOGGLE) {
        toggle_resolve(d, j);
        note_state(d);
        return;
    }
    if (j->detect && d->locked) {
        job_finish(d, ER_NONE, now);
        return;
    }
    j->step++;
    note_state(d);
}

/* Whether the text of a Raw: command is one for this transport */
static int raw_valid(int xp, const char *text) {
    char tmp[64];
    if (xp == XP_PJLINK) return pj_raw_ok(text);
    return esc_raw_ok(text) && (xp != XP_WEB || web_raw(text, tmp, sizeof(tmp)));
}

static int state_trusted(const ep_dev_t *d, uint64_t now);
static int wake_up(ep_dev_t *d, uint64_t now);
static void cancel_held(ep_dev_t *d);

/* An input that waits for the end of a warm-up; the reply is ok now, as for a PowerOn that waits for a cool-down */
static void hold_input(ep_dev_t *d, int idx, const char *id, uint64_t now) {
    d->pend_in = 1;
    d->pend_in_idx = idx;
    d->pend_in_until = now + COOL_WAIT_MS;
    d->burst_until = now + BURST_MS;
    reply(id, 1, NULL);
}

static void dev_go(ep_dev_t *d, uint64_t now) {
    d->waiting = 0;
    if (d->ex.stage) return;
    if (!d->reported && !d->nq && !pending(d) && (d->pair_only || now >= d->last_cmd + ADHOC_IDLE_MS)) {
        dev_free(d);
        return;
    }
    if (d->pend_on) {
        if (d->power == PW_OFF || d->power == PW_UNKNOWN) {
            d->pend_on = 0;
            job_add(d, OP_POWER_ON, 0, NULL, NULL, now);
        } else if (d->power == PW_ON || d->power == PW_WARM || now >= d->pend_until) {
            if (now >= d->pend_until) printf("[-] " ID ": the projector did not finish cooling down, power on dropped\n");
            d->pend_on = 0;
        }
    }
    if (d->pend_in) {
        if (d->power == PW_ON) {
            d->pend_in = 0;
            job_add(d, OP_INPUT, d->pend_in_idx, NULL, NULL, now);
        } else if (now >= d->pend_in_until || (d->power == PW_OFF && !d->pend_on && !d->nq)) {
            d->pend_in = 0;
            printf("[-] " ID ": the input was not set, the projector did not switch on\n");
        }
    }
    if (!d->nq && now >= d->next_poll && polled(d, now)) job_add(d, OP_POLL, 0, NULL, NULL, now);
    for (int guard = 0; d->nq && !d->ex.stage && guard < 8; guard++) {
        job_t *j = &d->q[0];
        if (j->retry_at > now) {
            d->waiting = 1;
            return;
        }
        j->retry_at = 0;
        /* A toggle of a projector that is polled is decided with the state it has now */
        if (j->op == OP_TOGGLE && d->reported) toggle_resolve(d, j);
        if (j->op == OP_POWER_OFF) cancel_held(d);
        if (j->op == OP_POWER_ON && !j->decided) {
            j->decided = 1;
            if (d->power == PW_COOL) {
                /* A projector that cools down refuses a PowerOn: it waits for the end of the cool-down, whenever the PowerOn came */
                d->pend_on = 1;
                d->pend_until = now + COOL_WAIT_MS;
                d->next_poll = now;
                d->burst_until = now + BURST_MS;
                reply(j->id, 1, NULL);
                job_pop(d);
                continue;
            }
            if (!state_trusted(d, now)) j->wake = wake_up(d, now), j->wake_until = now + WAKE_WAIT_MS;
        }
        /* Before the first command of a projector whose protocol is not known: a poll finds it, so that the command is checked and sent for it */
        if (j->op != OP_POLL && !j->detected && !d->locked && d->ncand > 1 && d->nq < MAX_Q) {
            memmove(&d->q[1], &d->q[0], (size_t)d->nq * sizeof(d->q[0]));
            d->nq++;
            d->q[1].detected = 1;
            j = &d->q[0];
            memset(j, 0, sizeof(*j));
            j->op = OP_POLL;
            j->detect = 1;
            j->since = now;
        }
        int r = lookup_ip(&d->lk);
        if (r == 0) {
            d->waiting = 1;
            return;
        }
        if (r < 0) {
            d->ex.err = ER_CONNECT;
            exchange_failed(d, now);
            continue;
        }
        if (j->op == OP_INPUT && !input_code(cur_xp(d), j->arg)) {
            if (!j->id[0]) printf("[-] " ID ": the input was not set, the projector has no code for it\n");
            d->ex.code = 2;
            job_finish(d, ER_REFUSED, now);
            continue;
        }
        if (j->op == OP_RAW && !raw_valid(cur_xp(d), j->text)) {
            d->ex.code = cur_xp(d) == XP_WEB && esc_raw_ok(j->text) ? 7 : 6;
            job_finish(d, ER_REFUSED, now);
            continue;
        }
        /* A projector that warms up refuses an input: it waits for the end of the warm-up, however close to the PowerOn it came */
        if (j->op == OP_INPUT && (d->power == PW_WARM || d->pend_on)) {
            hold_input(d, j->arg, j->id, now);
            job_pop(d);
            continue;
        }
        if ((j->op == OP_POWER_ON || j->op == OP_POWER_OFF) && !j->prev_power) j->prev_power = d->power + 1;
        if (!plan_job(d, j)) {
            job_finish(d, ER_NONE, now);
            continue;
        }
        if (xp_begin(d, now) != 0) exchange_failed(d, now);
    }
}

static void dev_step(ep_dev_t *d, short rev, uint64_t now) {
    if (!d->ex.stage) return;
    int r = xp_step(d, rev, now);
    if (r > 0) exchange_done(d, now);
    else if (r < 0) exchange_failed(d, now);
}

static uint64_t dev_due(const ep_dev_t *d) {
    uint64_t w = UINT64_MAX, now = plg_mono_ms();
    if (d->ex.stage) {
        w = d->ex.deadline;
    } else if (d->nq) {
        w = d->q[0].retry_at > now ? d->q[0].retry_at : d->waiting ? UINT64_MAX : 0;
    } else {
        if (!d->reported && d->pair_only && !pending(d)) {
            w = 0;
        } else if (polled(d, now)) {
            w = d->next_poll;
        } else if (!d->reported) {
            w = d->last_cmd + ADHOC_IDLE_MS;
        }
    }
    if (lookup_due(&d->lk) < w) w = lookup_due(&d->lk);
    return w;
}

/* ---- Commands ---- */

/* The state of a projector counts for a command only while it is read now and then: the answers of a projector that is polled, or
 * of one that a command has just made busy, are no older than two poll times */
static int state_trusted(const ep_dev_t *d, uint64_t now) {
    return d->reach && now < d->seen_at + 2 * POLL_MS && (d->power == PW_ON || d->power == PW_WARM);
}

/* The magic packet of a PowerOn for a projector that is not known to be on; 1 when it went out */
static int wake_up(ep_dev_t *d, uint64_t now) {
    char ip[16] = "", learned[200];
    (void)now;
    if (d->lk.ip.s_addr) inet_ntop(AF_INET, &d->lk.ip, ip, sizeof(ip));
    wol_mac_path(s_data, d->c.host, learned, sizeof(learned));
    if (!d->c.mac[0] && access(learned, F_OK) != 0) wol_learn_at(s_data, d->c.host, ip);
    return (d->c.mac[0] || access(learned, F_OK) == 0) && wol_wake(s_data, d->c.host, d->c.mac, EP_WOL_BCAST, EP_WOL_PORT) == 0;
}

/* A PowerOff after a PowerOn that is not on the wire yet: the last button wins. The PowerOn was answered ok, the log says why it is gone */
static void cancel_held(ep_dev_t *d) {
    if (d->pend_on) printf("[*] " ID ": power on dropped, a power off came after it\n");
    if (d->pend_in) printf("[*] " ID ": the input was not set, a power off came after it\n");
    d->pend_on = d->pend_in = 0;
}

static void power_off_wins(ep_dev_t *d) {
    cancel_held(d);
    for (int i = d->nq - 1; i >= 0; i--) {
        if (d->q[i].op != OP_POWER_ON || (i == 0 && d->ex.stage)) continue;
        reply(d->q[i].id, 1, NULL);
        printf("[*] " ID ": power on dropped, a power off came after it\n");
        memmove(&d->q[i], &d->q[i + 1], (size_t)(d->nq - i - 1) * sizeof(d->q[0]));
        d->nq--;
    }
}

/* The power commands are judged when they are at the front of the queue (dev_go): the state may have changed by then */
static void cmd_power(ep_dev_t *d, const plg_msg_t *m, int on, uint64_t now) {
    if (!on) power_off_wins(d);
    if (!job_add(d, on ? OP_POWER_ON : OP_POWER_OFF, 0, NULL, m->id, now)) reply(m->id, 0, "busy");
}

static int input_known(const ep_dev_t *d, const input_t *in) {
    for (int i = 0; i < d->ncand; i++)
        if (input_code(d->cands[i], (int)(in - s_inputs))) return 1;
    return 0;
}

static void command(ep_dev_t *d, const plg_msg_t *m) {
    uint64_t now = plg_mono_ms();
    const char *c = m->command;
    const input_t *in;
    if (plg_streq(c, "PowerOn")) cmd_power(d, m, 1, now);
    else if (plg_streq(c, "PowerOff")) cmd_power(d, m, 0, now);
    else if (plg_streq(c, "PowerToggle") || plg_streq(c, "AvMuteToggle")) {
        /* The state of a device that is not polled is the last one known, however old: ask first. One that is polled is read at the front. */
        if (!job_add(d, OP_TOGGLE, plg_streq(c, "AvMuteToggle"), NULL, m->id, now)) reply(m->id, 0, "busy");
    } else if (plg_streq(c, "AvMuteOn") || plg_streq(c, "AvMuteOff")) {
        if (!job_add(d, OP_MUTE, plg_streq(c, "AvMuteOn"), NULL, m->id, now)) reply(m->id, 0, "busy");
    } else if ((in = input_by_cmd(c)) != NULL) {
        if (!input_known(d, in)) {
            reply(m->id, 0, "input not available on this connection");
        } else if (d->locked && !input_code(cur_xp(d), (int)(in - s_inputs))) {
            reply(m->id, 0, pj_reason(ER_REFUSED, 2));
        } else if (!d->nq && (d->power == PW_WARM || d->pend_on)) {
            hold_input(d, (int)(in - s_inputs), m->id, now);
        } else if (!job_add(d, OP_INPUT, (int)(in - s_inputs), NULL, m->id, now)) reply(m->id, 0, "busy");
    } else if (plg_prefix(c, "Raw:")) {
        int fits = 0;
        for (int i = 0; i < d->ncand; i++) fits |= raw_valid(d->cands[i], c + 4);
        if (!fits) reply(m->id, 0, "not a command of this projector's protocol");
        else if (!job_add(d, OP_RAW, 0, c + 4, m->id, now)) reply(m->id, 0, "busy");
    } else {
        reply(m->id, 0, "unknown command");
    }
}

/* The device of a Check: the Hub's message has only the host and the port. A device the plugin knows keeps its settings (passwords, protocol). */
static ep_dev_t *dev_for_pair(const char *buf, const plg_msg_t *m) {
    int port = (int)plg_json_num(buf, "port", 0, 0, 65535);
    ep_dev_t *d = NULL;
    for (int i = 0; i < MAX_SLOTS && !d; i++)
        if (s_dev[i].used && strcmp(s_dev[i].c.host, m->host) == 0 && (!port || s_dev[i].c.port == port)) d = &s_dev[i];
    if (!d) {
        dev_cfg_t c;
        if (!(d = dev_alloc(0))) return NULL;
        memset(&c, 0, sizeof(c));
        snprintf(c.host, sizeof(c.host), "%s", m->host);
        c.port = port;
        dev_set(d, &c, 0);
        d->pair_only = 1;
    }
    d->last_cmd = plg_mono_ms();
    return d;
}

static void pair(const char *buf, const plg_msg_t *m) {
    uint64_t now = plg_mono_ms();
    ep_dev_t *d;
    if (!m->host[0]) {
        plg_status(ID, 0, "start_pair", "error", "Enter the projector's address first", "");
        return;
    }
    if ((d = dev_for_pair(buf, m)) && d->nq && d->q[0].op == OP_POWER_ON && (d->ex.stage || d->q[0].wake)) {
        /* The projector is starting: its answer to a poll is behind the PowerOn, longer than the Hub waits for a Check */
        if (d->locked || d->ex.sent) pair_done(d, ER_NONE, ", the projector is starting");
        else plg_status(ID, 0, "start_pair", "error", "The projector is starting, try again in a minute", "");
        return;
    }
    if (!d || !job_add(d, OP_POLL, 0, NULL, NULL, now)) {
        plg_status(ID, 0, "start_pair", "error", "The plugin is busy, try again", "");
        return;
    }
    d->model_done = 0;
    d->q[d->nq - 1].pair = 1;
}

static void on_event(const char *name, const char *buf) {
    char id[64];
    uint64_t now = plg_mono_ms();
    if (strcmp(name, "config_changed") == 0 && plg_json_has(buf, "files", "devices")) s_inv.next = now;
    if (strcmp(name, "command_sent") != 0) return;
    plg_json_str(buf, "device", id, sizeof(id));
    for (int i = 0; i < MAX_SLOTS; i++) {
        ep_dev_t *d = &s_dev[i];
        if (!d->used || !d->reported || strcmp(d->c.id, id) != 0) continue;
        d->burst_until = now + BURST_MS;
        d->next_poll = now;
        d->still_at = now + STILL_MS;
    }
}

static void handle(const char *buf) {
    char event[32];
    if (plg_event(buf, event, sizeof(event))) {
        on_event(event, buf);
        return;
    }
    plg_msg_t m;
    plg_parse(buf, &m);
    if (plg_streq(m.action, "start_pair")) {
        pair(buf, &m);
        return;
    }
    if (m.stale || !m.command[0] || !plg_once(&m)) return;
    if (!m.host[0]) {
        reply(m.id, 0, "Enter the projector's address in the device settings");
        return;
    }
    ep_dev_t *d = dev_for_cmd(buf, &m);
    if (!d) {
        reply(m.id, 0, "too many projectors");
        return;
    }
    command(d, &m);
}

int main(int argc, char **argv) {
    char path[128];
    s_hub_fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (s_hub_fd < 0) return 1;
    s_data = plg_data_dir(ID);
    for (int i = 0; i < MAX_SLOTS; i++) s_dev[i].ex.fd = s_dev[i].cfd = -1, s_dev[i].in_idx = s_dev[i].warned_idx = -1;
    const char *hub = getenv("HARMONY_HUB_SOCKET");
    int reports = hub && hub[0];
    if (reports) inv_start(&s_inv);
    static char buf[8192];
    while (plg_running) {
        struct pollfd pfd[2 + 2 * MAX_SLOTS];
        uint64_t now = plg_mono_ms(), wake = now + 1000;
        pfd[0] = (struct pollfd){.fd = s_hub_fd, .events = POLLIN};
        pfd[1] = (struct pollfd){.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT};
        for (int i = 0; i < MAX_SLOTS; i++) {
            const ep_dev_t *d = &s_dev[i];
            pfd[2 + 2 * i] = (struct pollfd){.fd = d->used ? d->ex.fd : -1, .events = (short)d->ex.events};
            pfd[3 + 2 * i] = (struct pollfd){.fd = d->used ? lookup_fd(&d->lk) : -1, .events = POLLIN};
            if (d->used && dev_due(d) < wake) wake = dev_due(d);
        }
        if (reports && report_at() < wake) wake = report_at();
        if (reports && s_inv.fd < 0 && s_inv.next < wake) wake = s_inv.next;
        int pr = poll(pfd, 2 + 2 * MAX_SLOTS, wake > now ? (int)(wake - now) : 0);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) for (int i = 0; i < 2 + 2 * MAX_SLOTS; i++) pfd[i].revents = 0;
        now = plg_mono_ms();
        for (int i = 0; i < MAX_SLOTS; i++) {
            ep_dev_t *d = &s_dev[i];
            if (!d->used) continue;
            lookup_step(&d->lk, pfd[3 + 2 * i].revents);
            dev_step(d, pfd[2 + 2 * i].revents, now);
        }
        if (s_inv.fd >= 0 && inv_step(&s_inv, pfd[1].revents, inv_device)) inv_done();
        if (reports && s_inv.fd < 0 && now >= s_inv.next) {
            s_nnew = s_over = 0;
            inv_start(&s_inv);
        }
        int got = (pfd[0].revents & POLLIN) && plg_recv(s_hub_fd, buf, sizeof(buf), 0) > 0;
        if (got) handle(buf);
        now = plg_mono_ms();
        for (int i = 0; i < MAX_SLOTS; i++)
            if (s_dev[i].used) dev_go(&s_dev[i], now);
        if (reports && !got && plg_mono_ms() >= report_at()) report();
    }
    if (s_inv.fd >= 0) close(s_inv.fd);
    for (int i = 0; i < MAX_SLOTS; i++) dev_free(&s_dev[i]);
    close(s_hub_fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
