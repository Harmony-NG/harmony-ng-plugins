#ifndef EP_WEB_H
#define EP_WEB_H

#ifndef WEB_PORT
#define WEB_PORT 80
#endif
#define WEB_USER "EPSONWEB"

/* Epson Web Control: GET /cgi-bin/json_query?jsoncallback=<KEY>%3F reads a property, GET /cgi-bin/directsend?<KEY>=<value> sets
 * one, with the ESC/VP21 vocabulary. Digest authentication for the user EPSONWEB. HTTP/1.0, one request per connection. */
static void md5_hex(const char *s, char out[33]) {
    br_md5_context c;
    unsigned char h[16];
    br_md5_init(&c);
    br_md5_update(&c, s, strlen(s));
    br_md5_out(&c, h);
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

/* The value of name in a Digest challenge, name="x" or name=x. 1 when it is there. */
static int digest_param(const char *h, const char *name, char *out, size_t sz) {
    size_t n = strlen(name);
    out[0] = '\0';
    for (const char *p = h; (p = strcasestr(p, name)) != NULL; p += n) {
        size_t len;
        if ((p > h && p[-1] != ' ' && p[-1] != ',') || p[n] != '=') continue;
        p += n + 1;
        if (*p == '"') {
            p++;
            len = strcspn(p, "\"");
        } else {
            len = strcspn(p, ", \r\n");
        }
        if (len >= sz) return 0;
        memcpy(out, p, len);
        out[len] = '\0';
        return 1;
    }
    return 0;
}

/* Keeps the challenge of a 401 answer in rx. 0 when there is none or it is not Digest. */
static int web_challenge(ep_dev_t *d) {
    static const char key[] = "\nWWW-Authenticate:";
    char line[360], alg[16];
    char *p = strcasestr(d->ex.rx, key);
    if (!p) return 0;
    p += sizeof(key) - 1;
    size_t len = strcspn(p, "\r\n");
    if (len >= sizeof(line)) return 0;
    memcpy(line, p, len);
    line[len] = '\0';
    if (!strcasestr(line, "Digest")) return 0;
    if (!digest_param(line, "nonce", d->w_nonce, sizeof(d->w_nonce)) || !d->w_nonce[0]) return 0;
    digest_param(line, "realm", d->w_realm, sizeof(d->w_realm));
    digest_param(line, "opaque", d->w_opaque, sizeof(d->w_opaque));
    digest_param(line, "qop", d->w_qop, sizeof(d->w_qop));
    snprintf(d->w_alg, sizeof(d->w_alg), "%s", digest_param(line, "algorithm", alg, sizeof(alg)) ? alg : "MD5");
    d->w_nc = 0;
    d->w_have = 1;
    return 1;
}

static int web_auth_header(ep_dev_t *d, const char *uri, char *out, size_t sz) {
    char a1[33], a2[33], cn[33], nc[9], resp[33], buf[420];
    int qop = strstr(d->w_qop, "auth") != NULL;
    snprintf(buf, sizeof(buf), "%s:%s:%s", WEB_USER, d->w_realm, d->c.web_pass);
    md5_hex(buf, a1);
    snprintf(buf, sizeof(buf), "GET:%s", uri);
    md5_hex(buf, a2);
    snprintf(nc, sizeof(nc), "%08x", ++d->w_nc);
    snprintf(buf, sizeof(buf), "%s:%s", d->w_nonce, nc);
    md5_hex(buf, cn);
    cn[16] = '\0';
    if (strcasecmp(d->w_alg, "MD5-sess") == 0) {
        snprintf(buf, sizeof(buf), "%s:%s:%s", a1, d->w_nonce, cn);
        md5_hex(buf, a1);
    }
    if (qop) snprintf(buf, sizeof(buf), "%s:%s:%s:%s:auth:%s", a1, d->w_nonce, nc, cn, a2);
    else snprintf(buf, sizeof(buf), "%s:%s:%s", a1, d->w_nonce, a2);
    md5_hex(buf, resp);
    int n = snprintf(out, sz, "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\"", WEB_USER, d->w_realm, d->w_nonce, uri, resp);
    if (n > 0 && (size_t)n < sz && qop) n += snprintf(out + n, sz - (size_t)n, ", qop=auth, nc=%s, cnonce=\"%s\"", nc, cn);
    if (n > 0 && (size_t)n < sz && d->w_opaque[0]) n += snprintf(out + n, sz - (size_t)n, ", opaque=\"%s\"", d->w_opaque);
    if (n > 0 && (size_t)n < sz) n += snprintf(out + n, sz - (size_t)n, ", algorithm=%s", d->w_alg);
    return n > 0 && (size_t)n < sz;
}

static int web_build(ep_dev_t *d) {
    ex_t *x = &d->ex;
    char path[200], auth[400] = "", head[360];
    const char *q = strchr(x->cmd, '?');
    int n;
    if (q) n = snprintf(path, sizeof(path), "/cgi-bin/json_query?jsoncallback=%.*s%%3F", (int)(q - x->cmd), x->cmd);
    else n = snprintf(path, sizeof(path), "/cgi-bin/directsend?%s", x->cmd);
    if (n <= 0 || (size_t)n >= sizeof(path)) return 0;
    if (d->w_have && web_auth_header(d, path, head, sizeof(head))) snprintf(auth, sizeof(auth), "Authorization: %s\r\n", head);
    /* the projector answers 403 to a request without the Referer of its own web page */
    n = snprintf(x->tx, sizeof(x->tx), "GET %s HTTP/1.0\r\nHost: %s\r\nReferer: http://%s/cgi-bin/webconf\r\nConnection: close\r\n%s\r\n",
                 path, d->c.host, d->c.host, auth);
    if (n <= 0 || (size_t)n >= sizeof(x->tx)) return 0;
    x->tx_len = (size_t)n;
    x->tx_off = 0;
    return 1;
}

static int web_port(const ep_dev_t *d) {
    return cur_xp(d) == XP_WEB && d->ncand == 1 && d->c.port > 0 ? d->c.port : WEB_PORT;
}

static int web_begin(ep_dev_t *d, uint64_t now) {
    d->ex.tries = 0;
    return ex_connect(d, web_port(d), now);
}

/* The status of "HTTP/1.x NNN": 0 when the line has no three digits */
static int web_status(const ex_t *x) {
    if (x->rx_len < 12 || !isdigit((unsigned char)x->rx[9]) || !isdigit((unsigned char)x->rx[10]) || !isdigit((unsigned char)x->rx[11])) return 0;
    return (x->rx[9] - '0') * 100 + (x->rx[10] - '0') * 10 + (x->rx[11] - '0');
}

/* Whether the answer in rx is whole: its headers, and for a read the body that goes with them */
static int web_complete(const ex_t *x, const char *he, int eof) {
    const char *cl = strcasestr(x->rx, "\nContent-Length:");
    const char *body = he + 4;
    if (eof || x->rx_len >= sizeof(x->rx) - 1 || web_status(x) != 200 || x->cmd[strlen(x->cmd) - 1] != '?') return 1;
    if (cl && cl < he) {
        char *end;
        unsigned long want = strtoul(cl + 16, &end, 10);
        return end == cl + 16 || want > sizeof(x->rx) || x->rx_len - (size_t)(body - x->rx) >= want;
    }
    return strstr(body, "\"reply\"") && strchr(strstr(body, "\"reply\""), '}');
}

static int web_step(ep_dev_t *d, short rev, uint64_t now) {
    ex_t *x = &d->ex;
    if (x->stage == XS_IDLE) return 0;
    if (now >= x->deadline && !(rev & x->events)) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (rev & POLLNVAL) return ex_fail(x, x->sent ? ER_SILENT : ER_CONNECT);
    if (x->stage == XS_CONNECT) {
        int e = 0;
        socklen_t l = sizeof(e);
        if (!(rev & (POLLOUT | POLLERR | POLLHUP))) return 0;
        if (getsockopt(x->fd, SOL_SOCKET, SO_ERROR, &e, &l) != 0 || e) return ex_fail(x, ER_CONNECT);
        if (!web_build(d)) return ex_fail(x, ER_PROTO);
        return ex_send(x, XS_REPLY, now);
    }
    if (x->stage == XS_SEND) return (rev & (POLLOUT | POLLERR | POLLHUP)) ? ex_send(x, x->after, now) : 0;
    if (!(rev & (POLLIN | POLLHUP | POLLERR))) return 0;
    ssize_t n = recv(x->fd, x->rx + x->rx_len, sizeof(x->rx) - 1 - x->rx_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n > 0) x->rx_len += (size_t)n;
    x->rx[x->rx_len] = '\0';
    const char *he = strstr(x->rx, "\r\n\r\n");
    int eof = n <= 0;
    if (!he) {
        if (!eof && x->rx_len < sizeof(x->rx) - 1) return 0;
        return ex_fail(x, x->rx_len ? ER_PROTO : ER_SILENT);
    }
    if (!web_complete(x, he, eof)) return 0;
    if (strncmp(x->rx, "HTTP/1.", 7) != 0) return ex_fail(x, ER_PROTO);
    int status = web_status(x);
    if (status == 401) {
        if (x->tries++ >= 1 || !web_challenge(d)) {
            d->w_have = 0;
            return ex_fail(x, ER_AUTH);
        }
        ex_close(x);
        return ex_connect(d, web_port(d), now);
    }
    if (status != 200) return ex_fail(x, ER_PROTO);
    ex_close(x);
    return 1;
}

/* "VERB arg" of a raw command as the query string "VERB=arg", the argument percent-encoded. 0 when it does not fit in sz. */
static int web_raw(const char *raw, char *out, size_t sz) {
    size_t o = 0, v = strcspn(raw, " ");
    if (v >= sz) return 0;
    memcpy(out, raw, v);
    o = v;
    if (raw[v] == ' ') {
        if (o + 1 >= sz) return 0;
        out[o++] = '=';
        for (const char *p = raw + v + 1; *p; p++) {
            if (isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.') {
                if (o + 1 >= sz) return 0;
                out[o++] = *p;
            } else {
                if (o + 3 >= sz) return 0;
                o += (size_t)snprintf(out + o, 4, "%%%02X", (unsigned char)*p);
            }
        }
    }
    out[o] = '\0';
    return 1;
}

static int web_plan(ep_dev_t *d, const job_t *j) {
    char *c = d->ex.cmd;
    size_t n = sizeof(d->ex.cmd);
    int on = d->power == PW_ON || d->power == PW_WARM;
    switch (j->op) {
    case OP_TOGGLE:
        if (j->step) return 0;
        snprintf(c, n, j->arg ? "MUTE?" : "PWR?");
        return 1;
    case OP_POLL:
        if (j->step == 0) snprintf(c, n, "PWR?");
        else if (j->step > 2) return 0;
        else if (!on) return -1;
        else if (j->step == 1) snprintf(c, n, "SOURCE?");
        else snprintf(c, n, "MUTE?");
        return 1;
    case OP_POWER_ON:
    case OP_POWER_OFF:
        if (j->step) return 0;
        snprintf(c, n, "PWR=%s", j->op == OP_POWER_ON ? "ON" : "OFF");
        return 1;
    case OP_INPUT:
        if (j->step || !s_inputs[j->arg].esc) return 0;
        snprintf(c, n, "SOURCE=%s", s_inputs[j->arg].esc);
        return 1;
    case OP_MUTE:
        if (j->step) return 0;
        snprintf(c, n, "MUTE=%s", j->arg ? "ON" : "OFF");
        return 1;
    case OP_RAW:
        if (j->step || !web_raw(j->text, c, n)) return 0;
        return 1;
    }
    return 0;
}

static int web_apply(ep_dev_t *d, const job_t *j) {
    const char *cmd = d->ex.cmd, *body = strstr(d->ex.rx, "\r\n\r\n"), *v;
    char key[24], val[16] = "";
    size_t n = strcspn(cmd, "?=");
    if (cmd[n] != '?') {
        /* The projector refuses with status 200 and a page "403 Forbidden" */
        if (body && strstr(body, "403 Forbidden")) {
            d->ex.code = 5;
            return ER_REFUSED;
        }
        apply_set(d, j);
        return ER_NONE;
    }
    if (!body || n >= sizeof(key)) return ER_PROTO;
    memcpy(key, cmd, n);
    key[n] = '\0';
    v = strstr(body, "\"reply\"");
    if (v) {
        v = strchr(v + 7, ':');
        v = v ? strchr(v, '"') : NULL;
        v = v ? v + 1 : NULL;
    } else {
        v = strchr(body, '(');
        if (v) v += 1 + (v[1] == '"');
    }
    if (!v) return ER_PROTO;
    snprintf(val, sizeof(val), "%.*s", (int)strcspn(v, "\")"), v);
    return apply_query(d, key, val);
}

#endif
