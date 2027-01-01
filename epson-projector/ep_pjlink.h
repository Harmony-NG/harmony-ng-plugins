#ifndef EP_PJLINK_H
#define EP_PJLINK_H

#define PJLINK_PORT 4352

static int pj_begin(ep_dev_t *d, uint64_t now) {
    return ex_connect(d, d->c.port > 0 ? d->c.port : PJLINK_PORT, now);
}

static int pj_send(ex_t *x, uint64_t now) {
    while (x->tx_off < x->tx_len) {
        ssize_t n = send(x->fd, x->tx + x->tx_off, x->tx_len - x->tx_off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            x->stage = XS_SEND;
            x->events = POLLOUT;
            return 0;
        }
        if (n <= 0) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
        x->sent = 1;
        x->tx_off += (size_t)n;
    }
    x->stage = XS_REPLY;
    x->events = POLLIN;
    x->rx_len = 0;
    x->deadline = now + EXCHANGE_MS;
    return 0;
}

static void pj_digest(const char *seed, const char *pass, char out[33]) {
    br_md5_context c;
    unsigned char h[16];
    br_md5_init(&c);
    br_md5_update(&c, seed, strlen(seed));
    br_md5_update(&c, pass, strlen(pass));
    br_md5_out(&c, h);
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

/* Reads up to the CR that ends a PJLink line. 1 when the line is complete in rx, 0 to wait, -1 on a closed or full socket. */
static int pj_line(ex_t *x) {
    ssize_t n = recv(x->fd, x->rx + x->rx_len, sizeof(x->rx) - 1 - x->rx_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n > 0) x->rx_len += (size_t)n;
    x->rx[x->rx_len] = '\0';
    char *cr = memchr(x->rx, '\r', x->rx_len);
    if (cr) {
        *cr = '\0';
        return 1;
    }
    return n <= 0 || x->rx_len >= sizeof(x->rx) - 1 ? -1 : 0;
}

/* One command on its own connection, as the class 1 specification has it. 0 while it runs, 1 when the reply is in rx, -1 when it failed (err). */
static int pj_step(ep_dev_t *d, short rev, uint64_t now) {
    ex_t *x = &d->ex;
    if (x->stage == XS_IDLE) return 0;
    if (now >= x->deadline && !(rev & x->events)) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (rev & POLLNVAL) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (x->stage == XS_CONNECT) {
        int e = 0;
        socklen_t l = sizeof(e);
        if (!(rev & (POLLOUT | POLLERR | POLLHUP))) return 0;
        if (getsockopt(x->fd, SOL_SOCKET, SO_ERROR, &e, &l) != 0 || e) return ex_fail(x, ER_CONNECT);
        x->stage = XS_GREET;
        x->events = POLLIN;
        x->deadline = now + EXCHANGE_MS;
        return 0;
    }
    if (x->stage == XS_GREET) {
        if (!(rev & (POLLIN | POLLHUP | POLLERR))) return 0;
        int r = pj_line(x);
        if (r == 0) return 0;
        if (r < 0) return ex_fail(x, ER_CONNECT);
        char hex[33] = "";
        if (strncmp(x->rx, "PJLINK ERRA", 11) == 0) return ex_fail(x, ER_AUTH);
        if (strncmp(x->rx, "PJLINK 1 ", 9) == 0) {
            if (strlen(x->rx + 9) < 1 || strlen(x->rx + 9) > 16) return ex_fail(x, ER_PROTO);
            pj_digest(x->rx + 9, d->c.pj_pass, hex);
        } else if (strcmp(x->rx, "PJLINK 0") != 0) {
            return ex_fail(x, ER_PROTO);
        }
        int n = snprintf(x->tx, sizeof(x->tx), "%s%s\r", hex, x->cmd);
        if (n <= 0 || (size_t)n >= sizeof(x->tx)) return ex_fail(x, ER_PROTO);
        x->tx_len = (size_t)n;
        x->tx_off = 0;
        return pj_send(x, now);
    }
    if (x->stage == XS_SEND) return (rev & (POLLOUT | POLLERR | POLLHUP)) ? pj_send(x, now) : 0;
    if (!(rev & (POLLIN | POLLHUP | POLLERR))) return 0;
    int r = pj_line(x);
    if (r == 0) return 0;
    if (r < 0) return ex_fail(x, ER_SILENT);
    if (strncmp(x->rx, "PJLINK ERRA", 11) == 0) return ex_fail(x, ER_AUTH);
    ex_close(x);
    return 1;
}

static int pj_plan(ep_dev_t *d, const job_t *j) {
    char *c = d->ex.cmd;
    size_t n = sizeof(d->ex.cmd);
    int on = d->power == PW_ON || d->power == PW_WARM;
    switch (j->op) {
    case OP_TOGGLE:
        if (j->step) return 0;
        snprintf(c, n, j->arg ? "%%1AVMT ?" : "%%1POWR ?");
        return 1;
    case OP_POLL:
        if (j->step == 0) snprintf(c, n, "%%1POWR ?");
        else if (j->step == 1 || j->step == 2) {
            if (!on) return -1;
            snprintf(c, n, j->step == 1 ? "%%1INPT ?" : "%%1AVMT ?");
        } else if (j->step == 3) {
            if (d->model_done) return -1;
            snprintf(c, n, "%%1INF2 ?");
        } else {
            return 0;
        }
        return 1;
    case OP_POWER_ON:
    case OP_POWER_OFF:
        if (j->step) return 0;
        snprintf(c, n, "%%1POWR %d", j->op == OP_POWER_ON);
        return 1;
    case OP_INPUT:
        if (j->step || !s_inputs[j->arg].pj) return 0;
        snprintf(c, n, "%%1INPT %s", s_inputs[j->arg].pj);
        return 1;
    case OP_MUTE:
        if (j->step) return 0;
        snprintf(c, n, "%%1AVMT %d", j->arg ? 31 : 30);
        return 1;
    case OP_RAW:
        if (j->step) return 0;
        snprintf(c, n, "%s", j->text);
        return 1;
    }
    return 0;
}

/* A command the plugin sends on a user's word: %1 or %2, four capitals or digits, a space, a short printable argument */
static int pj_raw_ok(const char *s) {
    size_t n = strlen(s);
    if (n < 8 || n > 40 || s[0] != '%' || (s[1] != '1' && s[1] != '2') || s[6] != ' ') return 0;
    for (int i = 2; i < 6; i++)
        if (!((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9'))) return 0;
    for (size_t i = 7; i < n; i++)
        if (s[i] < ' ' || s[i] > '~') return 0;
    return 1;
}

static const char *pj_reason(int err, int code) {
    if (err == ER_AUTH) return "password rejected";
    if (err == ER_CONNECT) return "no answer from the projector";
    if (err == ER_PROTO) return "unexpected answer";
    if (err == ER_BUSY) return "the projector is busy";
    if (err == ER_REFUSED) {
        if (code == 1) return "command not supported";
        if (code == 2) return "not available on this projector";
        if (code == 3) return "not possible in this state";
        if (code == 5) return "refused by the projector";
        if (code == 6) return "not a command of this projector's protocol";
        if (code == 7) return "the argument is too long for Web Control";
        return "projector failure";
    }
    return "failed";
}

/* The reply to the current command of job j. ER_NONE, or why the job ended. */
static int pj_apply(ep_dev_t *d, const job_t *j, const char *reply) {
    const char *cmd = d->ex.cmd, *v = strchr(reply, '=');
    int query = cmd[7] == '?' && cmd[8] == '\0';
    if (reply[0] != '%' || !v || strncmp(reply + 2, cmd + 2, 4) != 0) return ER_PROTO;
    v++;
    if (strncmp(cmd + 2, "INF2", 4) == 0) {
        d->model_done = 1;
        if (strncmp(v, "ERR", 3) != 0) {
            snprintf(d->model, sizeof(d->model), "%s", v);
        }
        return ER_NONE;
    }
    if (strncmp(v, "ERR", 3) == 0) {
        d->ex.code = v[3] >= '1' && v[3] <= '4' ? v[3] - '0' : 4;
        return ER_REFUSED;
    }
    if (!query) {
        if (strcmp(v, "OK") != 0 && j->op != OP_RAW) return ER_PROTO;
        apply_set(d, j);
        return ER_NONE;
    }
    if (strncmp(cmd + 2, "POWR", 4) == 0) {
        power_seen(d, v[0] == '0' ? PW_OFF : v[0] == '1' ? PW_ON : v[0] == '2' ? PW_COOL : v[0] == '3' ? PW_WARM : d->power);
    } else if (strncmp(cmd + 2, "INPT", 4) == 0) {
        char code[4];
        snprintf(code, sizeof(code), "%.3s", v);
        d->in_idx = input_by_pj(code);
    } else if (strncmp(cmd + 2, "AVMT", 4) == 0) {
        if (v[0] == '3' && v[1] == '0') d->muted = 0;
        else if ((v[0] == '1' || v[0] == '2' || v[0] == '3') && v[1] == '1') d->muted = 1;
    }
    return ER_NONE;
}

#endif
