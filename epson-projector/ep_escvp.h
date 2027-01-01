#ifndef EP_ESCVP_H
#define EP_ESCVP_H

#ifndef ESCVP_PORT
#define ESCVP_PORT 3629
#endif
#define ESC_STANDBY "STANDBY"

/* ESC/VP.net (specification: https://support.atlona.com/hc/en-us/article_attachments/360074216753): a 16-byte hello, then ESC/VP21
 * verbs ended by CR. Each answer ends with ":", and the next command waits for it. The connection stays open between exchanges.
 * Status of the reply to the hello: 0x20 ok, 0x41 a password is needed, 0x43 wrong password, 0x53 busy, 0x45 not allowed (a projector
 * in standby that has no command channel). */
static void esc_drop(ep_dev_t *d) {
    if (d->cfd >= 0) close(d->cfd);
    d->cfd = -1;
}

static void esc_command_tx(ex_t *x) {
    int n = snprintf(x->tx, sizeof(x->tx), "%s\r", x->cmd);
    x->tx_len = n > 0 && (size_t)n < sizeof(x->tx) ? (size_t)n : 0;
    x->tx_off = 0;
}

static int esc_begin(ep_dev_t *d, uint64_t now) {
    ex_t *x = &d->ex;
    if (d->cfd >= 0) {
        char junk[64];
        ssize_t n;
        while ((n = recv(d->cfd, junk, sizeof(junk), MSG_DONTWAIT)) > 0) {}
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) esc_drop(d);
    }
    if (d->cfd < 0) return ex_connect(d, d->c.port > 0 && d->ncand == 1 ? d->c.port : ESCVP_PORT, now);
    x->fd = d->cfd;
    d->cfd = -1;
    x->sent = x->err = x->code = x->stale = 0;
    x->reused = 1;
    x->rx_len = 0;
    esc_command_tx(x);
    return ex_send(x, XS_REPLY, now);
}

/* 1 when the reply to the command is complete in rx */
static int esc_complete(const ex_t *x) {
    const char *c = x->cmd, *e = strpbrk(c, "? "), *p;
    char key[24];
    size_t n = e ? (size_t)(e - c) : strlen(c);
    if ((p = strstr(x->rx, "ERR")) != NULL) return strchr(p, ':') != NULL;
    if (!e || *e != '?') return strchr(x->rx, ':') != NULL;
    if (n >= sizeof(key) - 1) return 1;
    memcpy(key, c, n);
    key[n] = '=';
    key[n + 1] = '\0';
    p = strstr(x->rx, key);
    return p && strchr(p, ':');
}

static int esc_finish(ep_dev_t *d) {
    ex_t *x = &d->ex;
    d->cfd = x->fd;
    x->fd = -1;
    x->stage = XS_IDLE;
    x->events = 0;
    return 1;
}

static int esc_step(ep_dev_t *d, short rev, uint64_t now) {
    ex_t *x = &d->ex;
    if (x->stage == XS_IDLE) return 0;
    if (now >= x->deadline && !(rev & x->events)) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (rev & POLLNVAL) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (x->stage == XS_CONNECT) {
        int e = 0;
        socklen_t l = sizeof(e);
        if (!(rev & (POLLOUT | POLLERR | POLLHUP))) return 0;
        if (getsockopt(x->fd, SOL_SOCKET, SO_ERROR, &e, &l) != 0 || e) return ex_fail(x, ER_CONNECT);
        /* ESC/VP.net specification, section 5: the 16-byte header (ESC/VP.net, version 0x10, type 0x03 connect, sequence 0, status 0,
         * number of headers), then 18 bytes per header: identifier 1 (password), attribute 1 (plain text), the password in 16 bytes */
        static const unsigned char hello[16] = {'E', 'S', 'C', '/', 'V', 'P', '.', 'n', 'e', 't', 0x10, 0x03, 0, 0, 0, 0};
        size_t plen = strlen(d->c.web_pass);
        if (plen > 16) return ex_fail(x, ER_AUTH);
        memcpy(x->tx, hello, sizeof(hello));
        x->tx_len = sizeof(hello);
        if (plen) {
            x->tx[15] = 1;
            x->tx[16] = 1;
            x->tx[17] = 1;
            memset(x->tx + 18, 0, 16);
            memcpy(x->tx + 18, d->c.web_pass, plen);
            x->tx_len = 34;
        }
        x->tx_off = 0;
        return ex_send(x, XS_GREET, now);
    }
    if (x->stage == XS_SEND) return (rev & (POLLOUT | POLLERR | POLLHUP)) ? ex_send(x, x->after, now) : 0;
    if (!(rev & (POLLIN | POLLHUP | POLLERR))) return 0;
    ssize_t n = recv(x->fd, x->rx + x->rx_len, sizeof(x->rx) - 1 - x->rx_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n <= 0) {
        x->stale = x->reused && x->rx_len == 0;
        return ex_fail(x, x->stage == XS_GREET || x->stale ? ER_CONNECT : ER_SILENT);
    }
    x->rx_len += (size_t)n;
    x->rx[x->rx_len] = '\0';
    if (x->stage == XS_GREET) {
        if (x->rx_len < 16) return 0;
        if (memcmp(x->rx, "ESC/VP.net", 10) != 0) return ex_fail(x, ER_PROTO);
        unsigned char status = (unsigned char)x->rx[14];
        if (status == 0x41 || status == 0x43) return ex_fail(x, ER_AUTH);
        if (status == 0x53) return ex_fail(x, ER_BUSY);
        if (status == 0x45) {
            ex_close(x);
            snprintf(x->rx, sizeof(x->rx), ESC_STANDBY);
            return 1;
        }
        if (status != 0x20) return ex_fail(x, ER_PROTO);
        x->rx_len = 0;
        x->rx[0] = '\0';
        esc_command_tx(x);
        x->sent = 1;
        return ex_send(x, XS_REPLY, now);
    }
    if (!esc_complete(x) && x->rx_len < sizeof(x->rx) - 1) return 0;
    return esc_finish(d);
}

static int esc_plan(ep_dev_t *d, const job_t *j) {
    char *c = d->ex.cmd;
    size_t n = sizeof(d->ex.cmd);
    int on = d->power == PW_ON || d->power == PW_WARM;
    d->ex.exch_ms = ESC_OTHER_MS;
    switch (j->op) {
    case OP_TOGGLE:
        if (j->step) return 0;
        snprintf(c, n, j->arg ? "MUTE?" : "PWR?");
        return 1;
    case OP_POLL:
        if (j->step == 0) snprintf(c, n, "PWR?");
        else if (j->step > 2) return 0;
        else if (!on) return -1;
        else snprintf(c, n, j->step == 1 ? "SOURCE?" : "MUTE?");
        return 1;
    case OP_POWER_ON:
    case OP_POWER_OFF:
        if (j->step) return 0;
        snprintf(c, n, "PWR %s", j->op == OP_POWER_ON ? "ON" : "OFF");
        d->ex.exch_ms = j->op == OP_POWER_ON ? ESC_PWR_ON_MS : ESC_PWR_OFF_MS;
        /* The projector answers when it is done: until then it is warming up or cooling down */
        if (j->op == OP_POWER_ON && d->power != PW_ON && d->power != PW_WARM) power_seen(d, PW_WARM);
        if (j->op == OP_POWER_OFF && d->power != PW_OFF && d->power != PW_COOL) power_seen(d, PW_COOL);
        note_state(d);
        return 1;
    case OP_INPUT:
        if (j->step || !s_inputs[j->arg].esc) return 0;
        snprintf(c, n, "SOURCE %s", s_inputs[j->arg].esc);
        d->ex.exch_ms = ESC_SOURCE_MS;
        return 1;
    case OP_MUTE:
        if (j->step) return 0;
        snprintf(c, n, "MUTE %s", j->arg ? "ON" : "OFF");
        return 1;
    case OP_RAW:
        if (j->step) return 0;
        snprintf(c, n, "%s", j->text);
        d->ex.exch_ms = plg_prefix(j->text, "PWR ON") ? ESC_PWR_ON_MS : plg_prefix(j->text, "PWR OFF") ? ESC_PWR_OFF_MS
                        : plg_prefix(j->text, "SOURCE ") ? ESC_SOURCE_MS : ESC_OTHER_MS;
        return 1;
    }
    return 0;
}

/* An ESC/VP21 verb on a user's word: capitals, digits and "_" up to 12 long, then "?" or a space and a short printable argument */
static int esc_raw_ok(const char *s) {
    size_t n = strlen(s), i = 0;
    if (n < 2 || n > 40 || s[0] < 'A' || s[0] > 'Z') return 0;
    while (i < n && ((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_')) i++;
    if (i < 2 || i > 12) return 0;
    if (i == n) return 1;
    if (s[i] == '?') return i + 1 == n;
    if (s[i] != ' ' || i + 1 == n) return 0;
    for (i++; i < n; i++)
        if (s[i] < ' ' || s[i] > '~') return 0;
    return 1;
}

static int esc_apply(ep_dev_t *d, const job_t *j, const char *reply) {
    const char *cmd = d->ex.cmd, *e = strpbrk(cmd, "? "), *v = NULL;
    int query = e && *e == '?';
    char val[16] = "";
    if (strcmp(reply, ESC_STANDBY) == 0) {
        if (!query || strcmp(cmd, "PWR?") != 0) {
            d->ex.code = 3;
            return ER_REFUSED;
        }
        power_seen(d, PW_OFF);
        return ER_NONE;
    }
    if (strstr(reply, "ERR")) {
        d->ex.code = 5;
        return ER_REFUSED;
    }
    if (!query) {
        apply_set(d, j);
        return ER_NONE;
    }
    char key[24];
    size_t n = (size_t)(e - cmd);
    if (n >= sizeof(key) - 1) return ER_PROTO;
    memcpy(key, cmd, n);
    key[n] = '=';
    key[n + 1] = '\0';
    v = strstr(reply, key);
    if (!v) return ER_PROTO;
    v += n + 1;
    snprintf(val, sizeof(val), "%.*s", (int)strcspn(v, "\r:"), v);
    key[n] = 0;
    return apply_query(d, key, val);
}

#endif
