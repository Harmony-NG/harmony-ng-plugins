#ifndef EP_NET_H
#define EP_NET_H

static int cur_xp(const ep_dev_t *d) {
    return d->cands[d->cand];
}

static void ex_close(ex_t *x) {
    if (x->fd >= 0) close(x->fd);
    x->fd = -1;
    x->stage = XS_IDLE;
    x->events = 0;
}

static int ex_fail(ex_t *x, int err) {
    ex_close(x);
    x->err = err;
    return -1;
}

static int ex_connect(ep_dev_t *d, int port, uint64_t now) {
    ex_t *x = &d->ex;
    struct sockaddr_in sin;
    int one = 1;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr = d->lk.ip;
    x->sent = x->err = x->code = x->reused = x->stale = 0;
    x->rx_len = x->tx_len = x->tx_off = 0;
    x->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (x->fd < 0) return ex_fail(x, ER_CONNECT);
    setsockopt(x->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    fcntl(x->fd, F_SETFL, fcntl(x->fd, F_GETFL, 0) | O_NONBLOCK);
    x->stage = XS_CONNECT;
    x->events = POLLOUT;
    x->deadline = now + CONNECT_MS;
    if (connect(x->fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 && errno != EINPROGRESS) return ex_fail(x, ER_CONNECT);
    return 0;
}

static int ex_send(ex_t *x, int after, uint64_t now) {
    while (x->tx_off < x->tx_len) {
        ssize_t n = send(x->fd, x->tx + x->tx_off, x->tx_len - x->tx_off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            x->stage = XS_SEND;
            x->after = after;
            x->events = POLLOUT;
            return 0;
        }
        if (n <= 0) {
            x->stale = x->reused && !x->sent;
            return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
        }
        if (after == XS_REPLY) x->sent = 1;
        x->tx_off += (size_t)n;
    }
    x->stage = after;
    x->events = POLLIN;
    x->rx_len = 0;
    x->deadline = now + EXCHANGE_MS;
    return 0;
}

static void power_seen(ep_dev_t *d, int power);

static void apply_set(ep_dev_t *d, const job_t *j) {
    if (j->op == OP_POWER_ON && d->power != PW_ON) power_seen(d, PW_WARM);
    if (j->op == OP_POWER_OFF && d->power != PW_OFF) power_seen(d, PW_COOL);
    if (j->op == OP_INPUT) d->in_idx = j->arg;
    if (j->op == OP_MUTE) d->muted = j->arg;
    if (j->op == OP_CMODE) d->mode_idx = j->arg;
}

static void power_seen(ep_dev_t *d, int power) {
    d->power = power;
    if (power == PW_OFF || power == PW_COOL) {
        d->in_idx = -1;
        d->muted = -1;
        d->mode_idx = -1;
    }
}

/* The answer to PWR?, SOURCE?, MUTE? or CMODE? of ESC/VP.net and Web Control. ER_NONE, or ER_PROTO for a value it does not know. */
static int apply_query(ep_dev_t *d, const char *key, const char *val) {
    if (strcmp(key, "PWR") == 0) {
        int p = !strcmp(val, "01") ? PW_ON : !strcmp(val, "02") ? PW_WARM : !strcmp(val, "03") ? PW_COOL :
                !strcmp(val, "00") || !strcmp(val, "04") || !strcmp(val, "05") || !strcmp(val, "09") ? PW_OFF : -1;
        if (p < 0) return ER_PROTO;
        power_seen(d, p);
    } else if (strcmp(key, "SOURCE") == 0) {
        d->in_idx = input_by_esc(val);
    } else if (strcmp(key, "MUTE") == 0) {
        d->muted = !strcasecmp(val, "ON");
    } else if (strcmp(key, "CMODE") == 0) {
        d->mode_idx = cmode_by_code(val);
    }
    return ER_NONE;
}

#endif
