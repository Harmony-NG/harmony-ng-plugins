"""Your device and the Hub, faked for the host tests. You write what the device answers (test_*.py); this does the rest.

The device speaks what the plugin's code says. A "line" below is: a text line; with #define HNG_WS one websocket message
(TLS with .wss = 1); with #define HNG_BINARY one frame written as hex ("23 00 01 0D"), and Bench(..., split=) then says where a
request of the plugin ends: split(bytes) returns the length of the first one, 0 while it is not complete.

Bench(sys.argv, answer, polls)   (term= the line ending of the device's replies, default: the plugin's .term; greeting= a line the device sends on every
                                 connection; connected= a function called on every connection; config= settings of the device, e.g. a password)   answer(line) returns what the device sends back: a line, a list of lines, or None
  .rules(command, hold=None)     (hold: a command with .repeat = 1: a held key repeats it) the checks every Harmony-NG plugin passes (scripts/fake_hub.py of harmony-ng-plugins); they send commands to
                                 your fake, so put your device back to its start state afterwards
  .start()                       the plugin running, with one device on the Hub's list that the plugin reports
  .commands(skip=())             every command of the cmds table of your code, in its order: answered ok, the device gets its wire
  .command(name, line, ...)      the command is answered ok and the device gets exactly these lines
  .refused(name, reason)         the plugin answers ok false with this text in the reason and sends nothing
  .failed(name, line, reason)    the device gets the line and refuses it: ok false; the Hub is told 'refused by the device' (the device's own text is not passed on)
  .state(power='on', ...)        the plugin reports these values to the Hub; a volume arrives as a fraction (volume=0.5 for 50, rounded to two places), mute as True or False, the input as the name of its command (input='SourceA')
  .off() / .on()           the device drops its connections and refuses new ones, as in deep standby; then it is back
  .woken(mac)              the plugin sent the Wake-on-LAN packet for this MAC (in tests use 00:00:5E:00:53:01)
  .push(line)                    the device says something on its own (always whole, in either delivery mode)
  .done()                        stops the plugin; exits 1 when a check failed
The lines in `polls` are the plugin's queries: they are answered but do not count as commands."""
import base64, hashlib, http.server, json, os, queue, re, socket, ssl, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or os.path.join(ROOT, '..', 'harmony-ng-plugins')
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
from fake_hub import Hub, check, check_rules, failures  # noqa: E402
import fake_net  # noqa: E402

HUB_API_PORT = 26120  # the plugin under test asks this port for the Hub's device list (tests/run.sh)
MANIFEST = os.path.join(ROOT, 'manifest.json')
DEVICE_ID = '1'
WAKE_PORT = 26122  # where the test build sends Wake-on-LAN
WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'


def hex_of(data):
    return ' '.join('%02X' % b for b in data)


def ws_frame(data, opcode=1):
    head = bytes([0x80 | opcode, len(data)]) if len(data) < 126 else bytes([0x80 | opcode, 126]) + len(data).to_bytes(2, 'big')
    return head + data


def read_exact(conn, n):
    out = b''
    while len(out) < n:
        more = conn.recv(n - len(out))
        if not more:
            raise OSError('closed')
        out += more
    return out


class Bench:
    def __init__(self, argv, answer, polls=(), term=None, greeting=None, config=None, connected=None, split=None):
        self.binary, WORK = argv[1], os.path.abspath(argv[2])
        if len(WORK) > 60:  # a unix socket path is short
            WORK = tempfile.mkdtemp(prefix='hng-')
        self.work = WORK
        self.got, self.conns, self.hub = queue.Queue(), [], None
        self.sending = threading.Lock()  # a pushed line never lands inside a reply
        self.greeting, self.connected, self.split = greeting, connected, split
        with open(MANIFEST, encoding='utf-8') as f:
            self.manifest = json.load(f)
        with open(os.path.join(ROOT, 'src', os.path.basename(self.manifest['entrypoint']) + '.c'), encoding='utf-8') as f:
            self.code = re.sub(r'/\*.*?\*/', '', f.read(), flags=re.S)  # a comment is not a setting
        self.kind = 'ws' if re.search(r'(?m)^#define HNG_WS\b', self.code) else 'binary' if re.search(r'(?m)^#define HNG_BINARY\b', self.code) else 'line'
        self.tls = self._tls() if re.search(r'\.wss\s*=\s*1', self.code) else None
        self.answer, self.polls, self.term = answer, {self._same(p) for p in polls}, (term if term is not None else self._plugin_term()).encode()
        self.server = fake_net.tcp_server('127.0.0.1', 0, self._serve)
        self.config = dict(config or {}, host='127.0.0.1', port=self.server.getsockname()[1])
        self.wol = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.wol.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.wol.bind(('127.0.0.1', WAKE_PORT))
        self._hub_api()

    def _plugin_term(self):
        """The line ending the plugin sends: its `.term` (default CR)"""
        found = re.search(r'\.term\s*=\s*"((?:[^"\\]|\\.)*)"', self.code)
        return found.group(1).encode().decode('unicode_escape') if found else '\r'

    def _tls(self):
        """The certificate of the fake unit: its own, as a real one"""
        os.makedirs(self.work, exist_ok=True)
        key, cert = os.path.join(self.work, 'key.pem'), os.path.join(self.work, 'cert.pem')
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=unit', '-keyout', key, '-out', cert],
                       check=True, capture_output=True)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(cert, key)
        return ctx

    def _same(self, line):
        """One spelling of a frame"""
        return hex_of(bytes.fromhex(line)) if self.kind == 'binary' else line

    def _send(self, conn, line, delivery=None):
        with self.sending:
            if self.kind == 'line':
                fake_net.deliver(conn, line.encode(), self.term, delivery)
            else:
                fake_net.deliver(conn, ws_frame(line.encode()) if self.kind == 'ws' else bytes.fromhex(line), b'', delivery)

    def _received(self, conn, delivery, line):
        if line not in self.polls:
            self.got.put(line)
        out = self.answer(line)
        for reply in [out] if isinstance(out, str) else out or []:
            self._send(conn, reply, delivery)

    def _hub_api(self):
        devices = json.dumps({'devices': [{'id': DEVICE_ID, 'name': 'Test device', 'plugin': self.manifest['id'], 'stateSource': 'plugin',
                                           'config': self.config}]}).encode()

        class Inventory(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header('Content-Length', str(len(devices)))
                self.end_headers()
                self.wfile.write(devices)

            def log_message(self, *a):
                pass
        http.server.ThreadingHTTPServer.allow_reuse_address = True
        server = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_API_PORT), Inventory)
        threading.Thread(target=server.serve_forever, daemon=True).start()

    def _serve(self, conn, addr, delivery):
        if self.tls:
            conn = self.tls.wrap_socket(conn, server_side=True)
        try:
            self._session(conn, delivery)
        finally:
            conn.close()

    def _upgrade(self, conn):
        head = b''
        while b'\r\n\r\n' not in head:
            head += read_exact(conn, 1)
        origin = re.search(r'\.ws_origin\s*=\s*"([^"]*)"', self.code)
        if origin and ('Origin: %s127.0.0.1\r\n' % origin.group(1)).encode() not in head:
            raise OSError('no Origin header')
        key = re.search(rb'Sec-WebSocket-Key: (\S+)', head).group(1).decode()
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        conn.sendall(('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n' % accept).encode())

    def _message(self, conn):
        """The next websocket message of the plugin, None for a close"""
        while True:
            head = read_exact(conn, 2)
            opcode, n = head[0] & 15, head[1] & 127
            if n == 126:
                n = int.from_bytes(read_exact(conn, 2), 'big')
            mask = read_exact(conn, 4)
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(read_exact(conn, n)))
            if opcode == 8:
                return None
            if opcode == 9:
                conn.sendall(ws_frame(data, 10))
            elif opcode == 1:
                return data.decode('utf-8', 'replace')

    def _session(self, conn, delivery):
        if self.kind == 'ws':
            self._upgrade(conn)
        self.conns.append(conn)
        if self.connected:
            self.connected()
        if self.greeting:
            self._send(conn, self.greeting, delivery)
        if self.kind == 'ws':
            message = self._message(conn)
            while message is not None:
                self._received(conn, delivery, message)
                message = self._message(conn)
            return
        buf = b''
        while True:
            data = conn.recv(4096)
            if not data:
                return
            buf += data
            if self.kind == 'binary':
                n = self.split(buf) if self.split else len(buf)
                while n:
                    self._received(conn, delivery, hex_of(buf[:n]))
                    buf = buf[n:]
                    n = self.split(buf) if self.split and buf else 0
                continue
            ends = buf.replace(b'\n', b'\r')
            if self.term.strip():  # a plugin that ends its wires with ';' or the like
                ends = ends.replace(self.term.strip(), b'\r')
            parts = ends.split(b'\r')
            buf = parts.pop()
            for line in (p.decode('utf-8', 'replace') for p in parts if p):
                self._received(conn, delivery, line)

    def off(self):
        for sock in [self.server] + self.conns:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()
        self.conns = []
        time.sleep(0.2)

    def on(self):
        self.server = fake_net.tcp_server('127.0.0.1', self.config['port'], self._serve)

    def woken(self, mac):
        magic = b'\xff' * 6 + bytes.fromhex(mac.replace(':', '').replace('-', '')) * 16
        self.wol.settimeout(2)
        try:
            got = self.wol.recv(200)
        except socket.timeout:
            got = None
        check('the Wake-on-LAN packet for %s was sent' % mac, got == magic)

    def next_line(self, timeout):
        try:
            return self.got.get(timeout=max(timeout, 0.001))
        except queue.Empty:
            return None

    def push(self, line):
        for conn in list(self.conns):
            try:
                self._send(conn, line)
            except OSError:
                self.conns.remove(conn)

    def rules(self, command, hold=None):
        check_rules(self.binary, self.work + '_rules', MANIFEST, self.config, command, seen=self.next_line, once=command, hold=hold)

    def start(self):
        self.hub = Hub(self.binary, self.work, MANIFEST, self.config)
        check('the listed device is reported as available', self._wait({'available': True}))
        self.pair()
        self.idle_cpu()

    def idle_cpu(self):
        """A connected plugin with nothing to do sleeps: CPU time from /proc/<pid>/stat"""
        def used():
            with open('/proc/%d/stat' % self.hub.proc.pid) as f:
                v = f.read().rsplit(') ', 1)[1].split()
            return (int(v[11]) + int(v[12])) / os.sysconf('SC_CLK_TCK')
        before = used()
        time.sleep(1.5)
        spent = used() - before
        check('an idle plugin uses almost no CPU (%.2f s in 1.5 s)' % spent, spent < 0.3)
        while self.next_line(0.05) is not None:
            pass

    def pair(self):
        """The Check button, as the Hub sends it"""
        self.hub.clear_status()
        self.hub.send_raw(json.dumps({'id': 'pair-1', 'plugin_id': self.manifest['id'], 'action': 'start_pair', 'host': '127.0.0.1',
                                      'port': self.config['port']}).encode())
        st = self.hub.status(timeout=8)
        check('pairing with the real Hub message (start_pair): answered and found', bool(st) and st['ok'] and st['stage'] == 'done')

    def _ask(self, name, **fields):
        while self.next_line(0.05) is not None:
            pass
        return self.hub.reply(self.hub.send(name, **fields))

    def command(self, name, *lines, **fields):
        reply = self._ask(name, **fields)
        lines = tuple(self._same(x) for x in lines)
        got = [self.next_line(2) for _ in lines]
        check('%s: answered ok, the device gets %s' % (name, list(lines)), bool(reply) and reply['ok'] and got == list(lines))
        if not (reply and reply['ok'] and got == list(lines)):
            print('    reply %s, the device got %s' % (reply, got))

    def refused(self, name, reason='', **fields):
        reply = self._ask(name, **fields)
        sent = self.next_line(0.7)
        check('%s: refused (%s), nothing sent' % (name, reason), bool(reply) and not reply['ok'] and reason in reply.get('reason', '') and sent is None)
        if not reply or reply['ok'] or sent:
            print('    reply %s, the device got %s' % (reply, sent))

    def failed(self, name, line, reason='', **fields):
        reply = self._ask(name, **fields)
        line = self._same(line)
        got = self.next_line(2)
        good = bool(reply) and not reply['ok'] and reason in reply.get('reason', '') and got == line
        check('%s: the device gets %r and refuses it (%s)' % (name, line, reason), good)
        if not good:
            print('    reply %s, the device got %s' % (reply, got))

    def commands(self, skip=()):
        """Every command of the cmds table of your code, in its order (a wire with a {placeholder} and the names in skip are left to you)"""
        table = re.search(r'hng_cmd_t\s+\w+\s*\[\]\s*=\s*\{(.*?)\n\};', self.code, re.S).group(1)
        for name, wire in re.findall(r'\{\s*(?:\.name\s*=\s*)?"([^"]+)"\s*,\s*(?:\.wire\s*=\s*)?"((?:[^"\\\\]|\\\\.)*)"', table):
            if name not in skip and not re.search(r'\{!?[a-z]', wire):
                self.command(name, wire.encode().decode('unicode_escape'))

    def _report(self):
        while self.hub.read(0.05):
            pass
        for answer in reversed(self.hub.answers):
            if answer.get('reporter') == self.manifest['id']:
                return next((s for s in answer['states'] if s['device'] == DEVICE_ID), {})
        return {}

    def _wait(self, want, timeout=8):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            got = self._report()
            if all(got.get(k) == v for k, v in want.items()):
                return True
        print('    last report: %s' % self._report())
        return False

    def state(self, **want):
        check('the Hub is told %s' % want, self._wait(want))

    def done(self):
        if self.hub:
            check('stops on SIGTERM', self.hub.stop() == 0)
            check('no datagram the Hub cannot use', not self.hub.wrong_answers())
        print('%s: %s' % (self.manifest['id'], '%d FAILED' % len(failures) if failures else 'all passed'))
        sys.exit(1 if failures else 0)
