"""Fake-transport helpers for host tests: TCP and UDP servers, a delivery setting that makes the fake as awkward as a real
device, and a log of what the plugin put on the wire.

Environment (read once, by Delivery.from_env):
  FAKE_CHUNK=whole|bytes|random   how a reply is cut up (default whole); FAKE_SEED=<n> seeds random
  FAKE_TERMINATOR_DELAY_MS=<n>    the terminator goes out this long after the rest of the reply
  FAKE_REPLY_DELAY_MS=<n>         the whole reply starts this long after the request
Every send of a fake goes through deliver(), so a test gets split replies, a late terminator and slow answers for free.
"""
import os, random, socket, threading, time


class Delivery:
    def __init__(self, chunk='whole', seed=1, terminator_delay_ms=0, reply_delay_ms=0):
        if chunk not in ('whole', 'bytes', 'random'):
            raise ValueError('FAKE_CHUNK must be whole, bytes or random, not %r' % chunk)
        self.chunk, self.terminator_delay_ms, self.reply_delay_ms = chunk, terminator_delay_ms, reply_delay_ms
        self.rng = random.Random(seed)

    @classmethod
    def from_env(cls):
        e = os.environ
        return cls(e.get('FAKE_CHUNK', 'whole'), int(e.get('FAKE_SEED', '1')),
                   int(e.get('FAKE_TERMINATOR_DELAY_MS', '0')), int(e.get('FAKE_REPLY_DELAY_MS', '0')))

    def pieces(self, data):
        if self.chunk == 'whole' or len(data) < 2:
            return [data] if data else []
        if self.chunk == 'bytes':
            return [data[i:i + 1] for i in range(len(data))]
        out, i = [], 0
        while i < len(data):
            n = self.rng.randint(1, max(1, len(data) // 2))
            out.append(data[i:i + n])
            i += n
        return out

    def describe(self):
        return 'chunk=%s terminator_delay=%dms reply_delay=%dms' % (self.chunk, self.terminator_delay_ms, self.reply_delay_ms)


DEFAULT = Delivery.from_env()


def deliver(sock, data, terminator=b'', delivery=None, addr=None):
    """Send data cut up as the delivery says, then the terminator after its delay. addr is given for UDP (one datagram per piece)."""
    d = delivery or DEFAULT
    send = (lambda b: sock.sendto(b, addr)) if addr is not None else sock.sendall
    if d.reply_delay_ms:
        time.sleep(d.reply_delay_ms / 1000.0)
    pieces = d.pieces(data)
    for i, piece in enumerate(pieces):
        send(piece)
        if d.chunk != 'whole' and i + 1 < len(pieces):
            time.sleep(0.002)
    if terminator:
        if d.terminator_delay_ms:
            time.sleep(d.terminator_delay_ms / 1000.0)
        elif d.chunk != 'whole':
            time.sleep(0.002)
        send(terminator)


def tcp_server(host, port, handler, delivery=None):
    """Listen and run handler(conn, addr, delivery) per connection in a thread. Returns the listening socket (port 0 picks one)."""
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((host, port))
    srv.listen(16)

    def accept():
        while True:
            try:
                conn, addr = srv.accept()
            except OSError:
                return
            threading.Thread(target=_run, args=(handler, conn, addr, delivery or DEFAULT), daemon=True).start()
    threading.Thread(target=accept, daemon=True).start()
    return srv


def _run(handler, conn, addr, delivery):
    try:
        handler(conn, addr, delivery)
    except OSError:
        pass
    finally:
        conn.close()


def udp_server(host, port, handler, delivery=None):
    """Bind and run handler(data, addr, sock, delivery) per datagram in one thread. Reply with deliver(sock, data, addr=addr)."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((host, port))

    def loop():
        while True:
            try:
                data, addr = sock.recvfrom(65535)
            except OSError:
                return
            handler(data, addr, sock, delivery or DEFAULT)
    threading.Thread(target=loop, daemon=True).start()
    return sock


def serve_http(host, port, on_request, wirelog=None, delivery=None):
    """A minimal HTTP fake: on_request(method, path) returns the status code; the reply ends with the blank line as terminator."""
    def handle(conn, addr, d):
        buf = b''
        while b'\r\n\r\n' not in buf:
            chunk = conn.recv(4096)
            if not chunk:
                return
            buf += chunk
        if wirelog is not None:
            wirelog.record(buf)
        method, path = buf.split(b'\r\n', 1)[0].decode('latin-1').split(' ')[:2]
        status = on_request(method, path)
        head = ('HTTP/1.1 %d X\r\nContent-Length: 0\r\nConnection: close\r\n' % status).encode()
        deliver(conn, head, b'\r\n', d)
    return tcp_server(host, port, handle, delivery)


class WireLog:
    """Every byte string the plugin sent to the fake, with the time it arrived."""

    def __init__(self):
        self.items = []
        self.lock = threading.Lock()

    def record(self, data):
        with self.lock:
            self.items.append((time.monotonic(), bytes(data)))

    def since(self, t):
        with self.lock:
            return [b for ts, b in self.items if ts >= t]

    def saw(self, needle, since=0.0):
        needle = needle if isinstance(needle, bytes) else needle.encode()
        return any(needle in b for b in self.since(since))

    def wait(self, needle, timeout=1.0, since=0.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if self.saw(needle, since):
                return True
            time.sleep(0.02)
        return self.saw(needle, since)


def assert_every_ok_reached_wire(replies, wirelog, allowed_holds=(), plugin_log='', check=None, settle=0.5):
    """Each reply is a dict: command, ok, wire (the bytes the command must put on the wire, or None when it sends nothing),
    sent_at (time.monotonic() when the command was sent, default 0). An ok:true reply whose wire bytes never arrived is a lie
    unless the command is in allowed_holds and plugin_log names it. Returns the failure messages; check(name, cond) is called per reply."""
    failures = []
    for r in replies:
        if not r.get('ok') or r.get('wire') is None:
            continue
        reached = wirelog.wait(r['wire'], settle, r.get('sent_at', 0.0))
        explained = r['command'] in allowed_holds and r['command'] in plugin_log
        name = '%s answered ok:true and %r reached the wire' % (r['command'], r['wire'])
        if check:
            check(name, reached or explained)
        if not (reached or explained):
            failures.append('%s: ok:true but %r never reached the wire and the log gives no reason' % (r['command'], r['wire']))
    return failures
