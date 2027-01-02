#!/usr/bin/env python3
"""Fake hdfury device, built from tests/spec.json (hng-spec/1): a text-line TCP server, or for a spec with a url an HTTP(S) server,
that keeps the state fields of the spec, answers the poll queries from the parse rules and takes the commands. Replies go through fake_net.deliver(), so
FAKE_CHUNK=bytes cuts every line into single bytes and FAKE_TERMINATOR_DELAY_MS delays the terminator.

  python3 tests/fake_hdfury.py [port]      serve on 0.0.0.0 (a Hub rehearsal with a device that is not at hand)
"""
import base64, json, os, queue, re, socket, ssl, struct, subprocess, sys, tempfile, threading, time, urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fake_net  # noqa: E402

SPEC = json.load(open(os.path.join(HERE, 'spec.json'), encoding='utf-8'))
TERM = SPEC.get('terminator', '\r')
FAULTS = ['truncate', 'duplicate', 'delay', 'garbage', 'slow', 'drop']
STRIP = SPEC.get('strip', '')
URL = SPEC.get('url', '')
TLS = bool(SPEC.get('tls_any'))
REQUEST = bool(URL) or SPEC.get('mode', 'push') == 'request'
ERRORS = SPEC.get('errors', [])
PLACEHOLDER = re.compile(r'\{(!?)([a-z][a-z0-9_]*)([+-]\d+)?\}')
CONFIG = [c['key'] for c in SPEC.get('config', [])]
HTTP_FAULTS = ['truncate', 'garbage', 'oversize', 'drop', 'slow']


def wires(cmd):
    return cmd['wire'] if isinstance(cmd['wire'], list) else [cmd['wire']]


def url_path():
    rest = URL.split('://', 1)[1]
    cut = re.search(r'[/?]', rest)
    return rest[cut.start():] if cut else ''


def match(template, text):
    """[(mark, name, received)] when text is template with its placeholders filled, else None"""
    marks = PLACEHOLDER.findall(template)
    pattern = '(.*?)'.join(re.escape(x) for x in PLACEHOLDER.split(template)[::4])
    m = re.fullmatch(pattern, text)
    return None if m is None else [(op or step[:1], name, got) for (op, name, step), got in zip(marks, m.groups())]


def headers_for(values):
    """The headers a request has to carry with these settings"""
    out = {n: PLACEHOLDER.sub(lambda m: values[m.group(2)], v) for n, v in SPEC.get('headers', {}).items()
           if all(values[m.group(2)] for m in PLACEHOLDER.finditer(v))}
    basic = SPEC.get('basic_auth')
    if basic and values[basic['password']]:
        pair = '%s:%s' % (values.get(basic.get('user'), ''), values[basic['password']])
        out['Authorization'] = 'Basic ' + base64.b64encode(pair.encode()).decode()
    return out


def certificate():
    d = tempfile.mkdtemp(prefix='hng-cert-')
    key, crt = os.path.join(d, 'key.pem'), os.path.join(d, 'cert.pem')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=fake', '-keyout', key, '-out', crt],
                   check=True, capture_output=True)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(crt, key)
    return context


def poll_wires():
    return [p if isinstance(p, str) else p['wire'] for p in SPEC.get('poll', [])]


def rule_line(rule, value):
    """The line a device sends for this rule when its field holds value, None when the rule cannot say it"""
    prefix = rule['line'].split('{')[0]
    if 'map' in rule:
        for wire, canon in rule['map'].items():
            if canon == value:
                return prefix + wire
        return None
    return prefix + str(value)


class FakeDevice:
    def __init__(self, port=0, host='127.0.0.1', delivery=None, state=None):
        self.rules = SPEC.get('parse', [])
        self.state = {}
        for r in self.rules:
            if r['field'] in self.state:
                continue
            number = r.get('number') or r.get('line', '').endswith('{n}')
            self.state[r['field']] = (list(r['map'].values())[0] if 'map' in r else 0 if number else 'test')
        self.state.update((SPEC.get('fake') or {}).get('initial', {}))
        self.state.update(state or {})
        self.lock = threading.Lock()
        self.clients, self.send_locks = [], {}
        self.wires = fake_net.WireLog()
        self.cmds = queue.Queue()
        self.cmd_log = []
        self.silent = set()
        self.refuse = False
        # how the unit is talked to: it hangs (stops answering for good) when a request comes sooner than hang_gap after its last reply, or on a second connection
        self.hang_gap, self.hung, self.min_gap, self.max_conns = 0.0, False, 1e9, 0
        self.reply_delay, self.rst, self.accepts, self.done_at = 0.0, False, 0, None
        self.error_word = 0  # which of the spec's error words a refusing fake answers with
        self.ignore_first = 0  # lines at the start of each session that get no answer
        self.single, self.turned_away = False, 0  # single: a unit with one session, a second connection is closed at once
        _st = SPEC.get('safe_toggle')
        self.toggle = 'on' if _st and _st['restore'] == _st['on'] else 'off'
        self.fault = None
        self.mute = False
        self.delivery = delivery
        self.commands = {w: c for c in SPEC['commands'] for w in wires(c)}
        self.cert = certificate() if TLS else None
        self.status, self.refused, self.requests, self.answers = 0, set(), 0, 0
        self.expect, self.denied = {}, 0  # header: value every request has to carry, and how many did not
        self.says_goodbye = False  # ends each TLS session after its answer, with the TLS close message first
        self.drops_reused = False  # closes a kept session when a further request arrives on it, without an answer
        self.srv = fake_net.tcp_server(host, port, self._http if URL else self._conn, delivery)
        self.port = self.srv.getsockname()[1]

    def _conn(self, conn, addr, d):
        with self.lock:
            self.clients.append(conn)
            self.accepts += 1
            self.max_conns = max(self.max_conns, len(self.clients))
            if self.hang_gap and len(self.clients) > 1:
                self.hung = True
            if self.single and len(self.clients) > 1:
                self.turned_away += 1
                self.clients.remove(conn)
                conn.close()
                return
        if self.rst:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            with self.lock:
                self.clients.remove(conn)
            conn.close()
            return
        buf, heard = b'', 0
        try:
            while True:
                data = conn.recv(1024)
                if not data:
                    return
                buf += data
                while True:
                    cut = buf.find(TERM.encode())
                    if cut < 0:
                        break
                    line, buf = buf[:cut].decode('latin-1'), buf[cut + len(TERM):]
                    if line.strip():
                        heard += 1
                        if heard > self.ignore_first:
                            self.handle(conn, line.strip())
        finally:
            with self.lock:
                if conn in self.clients:
                    self.clients.remove(conn)

    def _http(self, conn, addr, d):
        with self.lock:
            self.accepts += 1
        if self.rst:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            conn.close()
            return
        try:
            if self.cert:
                conn = self.cert.wrap_socket(conn, server_side=True)
        except (OSError, ssl.SSLError):
            return  # the client refused the certificate
        with self.lock:
            self.clients.append(conn)
            self.max_conns = max(self.max_conns, len(self.clients))
        buf, asked = b'', 0
        try:
            while True:
                while b'\r\n\r\n' not in buf:
                    data = conn.recv(2048)
                    if not data:
                        return
                    buf += data
                head, buf = buf.split(b'\r\n\r\n', 1)
                lines = head.decode('latin-1').split('\r\n')
                method, target = lines[0].split(' ', 2)[:2]
                sent = {k.strip().lower(): v.strip() for k, v in (x.split(':', 1) for x in lines[1:])}
                length = int(sent.get('content-length', 0))
                while len(buf) < length:
                    data = conn.recv(2048)
                    if not data:
                        return
                    buf += data
                body, buf = buf[:length].decode('utf-8'), buf[length:]
                asked += 1
                if self.drops_reused and asked > 1:
                    if self.cert:
                        conn.settimeout(0.05)
                        conn.unwrap()
                    return
                if any(sent.get(k.lower()) != v for k, v in self.expect.items()):
                    self.denied += 1
                    if not self.respond(conn, 401, b'unauthorized'):
                        return
                elif not self._request(conn, method, target, body):
                    return
                if self.says_goodbye and self.cert:
                    time.sleep(0.05)
                    conn.settimeout(0.05)
                    conn.unwrap()  # sends close_notify; the client does not answer it, so this ends in the except below
                    return
        except (OSError, ssl.SSLError):
            pass
        finally:
            with self.lock:
                if conn in self.clients:
                    self.clients.remove(conn)
            conn.close()

    def rekey(self):
        """The device gets another certificate, as after a factory reset"""
        self.cert = certificate()
        self.drop_clients()

    def _request(self, conn, method, target, body):
        """One request: False ends the connection"""
        path = url_path()
        now = time.monotonic()
        if self.done_at is not None:
            self.min_gap = min(self.min_gap, now - self.done_at)
        self.requests += 1
        if PLACEHOLDER.search(path):  # a filled setting is one value: it holds no separator until it is decoded
            rest = re.sub('^' + '[^&/?]*'.join(re.escape(x) for x in PLACEHOLDER.split(path)[::4]), '', target)
        else:
            rest = target[len(path):]
        wire = urllib.parse.unquote(rest)
        if method != 'GET':
            wire += '\t%s %s' % (method, body)
        self.wires.record(wire.encode())
        try:
            return self._answer_http(conn, wire, method)
        finally:
            self.done_at = time.monotonic()

    def _answer_http(self, conn, wire, method):
        polls = [p if isinstance(p, str) else p['wire'] for p in SPEC.get('poll', [])]
        poll = next((w for w in polls if match(w, wire) is not None), None)
        with self.lock:
            if poll is not None:
                status, body = 200, self.json_for(poll)
            else:
                status, body = 404, 'unknown command'
                for template, cmd in self.commands.items():
                    got = match(template, wire)
                    if got is not None:
                        status, body = 200, 'OK'
                        self.cmd_log.append(wire)
                        self.cmds.put(wire)
                        if not (self.refuse or template in self.refused or self.mute):
                            self.apply(cmd, got)
                        break
                if self.refuse or wire in self.refused:
                    status, body = 500, 'refused'
        if self.mute:
            time.sleep(30)
            return False
        if self.reply_delay:
            time.sleep(self.reply_delay)
        status = self.status or status
        if method != 'GET' and status == 200 and poll is None and not self.fault:
            conn.sendall(b'HTTP/1.1 204 No Content\r\n\r\n')  # as many devices answer a command
            return True
        return self.respond(conn, status, body.encode())

    def apply(self, cmd, got):
        for f, v in (cmd.get('sets') or {}).items():
            self.state[f] = v
        volume = (SPEC.get('hub') or {}).get('volume')
        for op, name, value in got:
            if name == 'value' and volume:
                self.state[volume] = int(value)
            elif op == '!':
                rule = next(r for r in self.rules if r['field'] == name and 'map' in r)
                self.state[name] = rule['map'].get(value)
            elif op:
                self.state[name] = int(value)

    def json_for(self, poll):
        root = {}
        for r in (x for x in self.rules if x.get('from') == poll):
            value = self.state.get(r['field'])
            if value is None or value == '':
                continue
            if 'map' in r:
                value = next((k for k, v in r['map'].items() if v == value and k != '*'), 'something else')
            elif r.get('number'):
                value = str(value * r.get('div', 1))
            node, parts = root, r['json'].split('.')
            for i, part in enumerate(parts):
                last = i == len(parts) - 1
                child = value if last else {}
                if isinstance(node, list):
                    part = int(part)
                    node += [None] * (part + 1 - len(node))
                    if last or node[part] is None:
                        node[part] = child if last or not parts[i + 1].isdigit() else []
                    node = node[part]
                else:
                    if last or part not in node:
                        node[part] = child if last or not parts[i + 1].isdigit() else []
                    node = node[part]
        return json.dumps(root, ensure_ascii=False)

    def respond(self, conn, status, body):
        f, self.answers = self.fault, self.answers + 1
        head = 'HTTP/1.1 %d X\r\nContent-Type: application/json\r\n' % status
        if self.answers % 2:
            data = (head + 'Content-Length: %d\r\n\r\n' % len(body)).encode() + body
        else:  # every other answer in chunks
            cut = len(body) // 2
            parts = [x for x in (body[:cut], body[cut:]) if x]
            data = (head + 'Transfer-Encoding: chunked\r\n\r\n').encode() + b''.join(b'%x\r\n%s\r\n' % (len(x), x) for x in parts) + b'0\r\n\r\n'
        if f == 'drop':
            return False
        if f == 'slow':
            time.sleep(4)
        if f == 'truncate':
            conn.sendall(data[:len(data) // 2])
            return False
        if f == 'garbage':
            conn.sendall(os.urandom(64) + b'\r\n\r\n')
            return False
        if f == 'oversize':
            conn.sendall((head + 'Content-Length: 100000\r\n\r\n').encode() + b'x' * 100000)
            return False
        fake_net.deliver(conn, data, b'', self.delivery)
        return True

    def _send(self, conn, lines):
        with self.send_locks.setdefault(conn, threading.Lock()):
            for line in lines:
                data, term, f = line.encode(), TERM.encode(), self.fault
                if f == 'truncate':
                    fake_net.deliver(conn, data[:max(1, len(data) // 2)], b'', self.delivery)
                elif f == 'duplicate':
                    fake_net.deliver(conn, data, term, self.delivery)
                    fake_net.deliver(conn, data, term, self.delivery)
                elif f == 'delay':
                    time.sleep(1.3)
                    fake_net.deliver(conn, data, term, self.delivery)
                elif f == 'garbage':
                    conn.sendall(os.urandom(24) + b'\xff\xfe' + b'x' * 300 + term)
                elif f == 'slow':
                    for ch in data:
                        conn.sendall(bytes([ch]))
                        time.sleep(0.05)
                    conn.sendall(term)
                elif f == 'drop':
                    conn.shutdown(2)
                    return
                else:
                    fake_net.deliver(conn, data, term, self.delivery)

    def lines_for_query(self, q):
        out = []
        for r in (self.rules[i] for i in SPEC['x-answers'].get(q, [])):
            line = rule_line(r, self.state.get(r['field']))
            if line:
                out.append(line)
        return out

    def lines_for_field(self, field):
        for r in self.rules:
            if r['field'] == field:
                line = rule_line(r, self.state.get(field))
                if line:
                    return [line]
        return []

    def handle(self, conn, line):
        self.wires.record(line.encode())
        now = time.monotonic()
        if self.done_at is not None:
            self.min_gap = min(self.min_gap, now - self.done_at)
            if self.hang_gap and now - self.done_at < self.hang_gap:
                self.hung = True
        if self.hung:
            return
        if self.reply_delay and (REQUEST or line in poll_wires()):  # a pushing device owes a command no reply
            time.sleep(self.reply_delay)
        try:
            self._answer(conn, line)
        finally:
            self.done_at = time.monotonic()

    def _answer(self, conn, line):
        polls = [p if isinstance(p, str) else p['wire'] for p in SPEC.get('poll', [])]
        st = SPEC.get('safe_toggle')
        if st and line == st['read']:
            if not self.mute:
                self._send(conn, [st['on_reply'] if self.toggle == 'on' else st['off_reply']] + ([STRIP[0]] if STRIP and REQUEST else []))
            return
        if line in polls:
            if line in self.silent or self.mute:
                return
            with self.lock:
                lines = self.lines_for_query(line)
            self._send(conn, lines + ([STRIP[0]] if STRIP and REQUEST else []))
            return
        with self.lock:
            cmd = self.commands.get(line)
            if st and cmd is not None and cmd['name'] in (st['on'], st['off']):
                self.toggle = 'on' if cmd['name'] == st['on'] else 'off'
            self.cmd_log.append(line)
            self.cmds.put(line)
            echo = []
            if self.mute:
                return
            if self.refuse or cmd is None:
                reply = [ERRORS[self.error_word % len(ERRORS)]] if ERRORS else []
            else:
                changed = []
                for f, v in (cmd.get('sets') or {}).items():
                    self.state[f] = v
                    changed.append(f)
                if 'input' in cmd and (SPEC.get('hub') or {}).get('input'):
                    self.state[SPEC['hub']['input']] = cmd['input']
                    changed.append(SPEC['hub']['input'])
                for f in changed:
                    echo += self.lines_for_field(f)
                reply = [] if REQUEST else echo
            clients = list(self.clients)
        if REQUEST:
            self._send(conn, reply + ([STRIP[0]] if STRIP else []))
        else:
            for c in clients:
                try:
                    self._send(c, reply)
                except OSError:
                    pass

    def push(self, *lines):
        with self.lock:
            clients = list(self.clients)
        for c in clients:
            try:
                self._send(c, lines)
            except OSError:
                pass

    def set(self, field, value, push=True):
        with self.lock:
            self.state[field] = value
        if push and not REQUEST:
            self.push(*self.lines_for_field(field))

    def next_cmd(self, timeout=1.0):
        try:
            return self.cmds.get(timeout=timeout)
        except queue.Empty:
            return None

    def drain(self):
        out = []
        while True:
            try:
                out.append(self.cmds.get_nowait())
            except queue.Empty:
                return out

    def drop_clients(self):
        with self.lock:
            for c in self.clients:
                try:
                    c.shutdown(2)
                except OSError:
                    pass
                c.close()
            self.clients = []

    def down(self):
        try:
            self.srv.shutdown(2)
        except OSError:
            pass
        self.srv.close()
        self.drop_clients()

    def up(self):
        self.srv = fake_net.tcp_server('127.0.0.1', self.port, self._http if URL else self._conn, self.delivery)

    def n_clients(self):
        with self.lock:
            return len(self.clients)


if __name__ == '__main__':
    d = FakeDevice(int(sys.argv[1]) if len(sys.argv) > 1 else 0, '0.0.0.0')
    print('fake hdfury on port %d' % d.port)
    threading.Event().wait()
