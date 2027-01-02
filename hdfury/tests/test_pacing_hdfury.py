#!/usr/bin/env python3
"""Pacing of the hdfury plugin against a fake unit that records how it is talked to and hangs when hammered: one connection, one request
in flight, a gap before the next, no reconnect storm after a reset, fewer requests while the unit is silent.

  python3 tests/test_pacing_hdfury.py <bin> <work dir>
"""
import http.server, json, os, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or os.path.join(ROOT, '..', 'harmony-ng-plugins')
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
from fake_hub import Hub, check as _check, failures  # noqa: E402
import fake_hdfury as fk  # noqa: E402

SPEC = fk.SPEC
BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('_main/hdfury.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(ROOT, 'manifest.json')
ID = SPEC['plugin']['id']
GAP = SPEC.get('gap_ms', 100) / 1000.0
CMDS = [c for c in SPEC['commands'] if not c.get('unsafe')]


def check(name, cond):
    _check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        sys.exit(1)


dev = fk.FakeDevice()
dev.hang_gap = GAP * 0.8
dev.reply_delay = 0.15
cfg = {'host': '127.0.0.1', 'port': dev.port}
inventory = {'devices': [{'id': i, 'name': 'Twin' + i, 'plugin': ID, 'stateSource': 'plugin', 'config': cfg, 'inputs': [], 'commands': []} for i in ('5', '6')]}


class Inv(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps(inventory).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


hub_api = http.server.HTTPServer(('127.0.0.1', 26740), Inv)
threading.Thread(target=hub_api.serve_forever, daemon=True).start()
p = Hub(BIN, WORK + '_main', MANIFEST, cfg)


def latest(dev_id):
    while p.read(0.0):
        pass
    for a in reversed(p.answers):
        if a.get('reporter') == ID:
            for s in a['states']:
                if s['device'] == dev_id:
                    return s
    return None


def wait(pred, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return True
        p.read(0.05)
    return pred()


try:
    check('both devices of the one unit are reported', wait(lambda: all((latest(i) or {}).get('available') for i in ('5', '6')), 30))
    time.sleep(5)
    for k in range(8):
        p.send(CMDS[k % len(CMDS)]['name'], device_id=('5', '6')[k % 2])
    time.sleep(6)
    check('the unit was never hammered: it did not hang', not dev.hung)
    check('one connection to the unit, for both device ids (%d)' % dev.max_conns, dev.max_conns == 1)
    check('each request waits for the reply and the gap (smallest %.0f ms, required %.0f)' % (dev.min_gap * 1000, GAP * 900), dev.min_gap >= GAP * 0.9)
    r = p.reply(p.send(CMDS[0]['name'], device_id='5'), 8)
    check('a command is still answered', bool(r and r['ok']))

    dev.hung, dev.hang_gap = False, 0.0
    dev.rst = True
    dev.drop_clients()
    n = dev.accepts
    time.sleep(6)
    check('a unit that resets every session gets no reconnect storm (%d connections in 6 s)' % (dev.accepts - n), dev.accepts - n <= 6)
    dev.rst = False
    check('and is found again', wait(lambda: (latest('5') or {}).get('available'), 20))

    time.sleep(1)
    dev.mute = True
    n = len(dev.wires.items)
    time.sleep(15)
    sent = len(dev.wires.items) - n
    check('a silent unit is asked less and less often (%d requests in 15 s)' % sent, sent <= 9)
    dev.mute = False
    r = None
    wait(lambda: False, 3)
    r = p.reply(p.send(CMDS[0]['name'], device_id='5'), 20)
    check('and a command works again when it answers', bool(r and r['ok']))
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
print('hdfury pacing: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
