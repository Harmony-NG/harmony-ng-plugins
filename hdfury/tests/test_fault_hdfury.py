#!/usr/bin/env python3
"""Fault injection for the hdfury plugin: the fake device answers truncated, duplicated, late, garbled and slow, and drops the connection.
After each fault the plugin must still run, use almost no CPU, and when the fault stops the state and a command must work again.

  python3 tests/test_fault_hdfury.py <bin> <work dir>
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
CMDS = [c for c in SPEC['commands'] if not c.get('unsafe')]


def check(name, cond):
    _check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        sys.exit(1)


def cpu_seconds(pid):
    with open('/proc/%d/stat' % pid) as f:
        fields = f.read().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


dev = fk.FakeDevice()
cfg = {'host': '127.0.0.1', 'port': dev.port}
inventory = {'devices': [{'id': '5', 'name': 'Listed', 'plugin': ID, 'stateSource': 'plugin', 'config': cfg, 'inputs': [], 'commands': []}]}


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


def latest(dev_id='5'):
    while p.read(0.0):
        pass
    for a in reversed(p.answers):
        if a.get('reporter') == ID:
            for s in a['states']:
                if s['device'] == dev_id:
                    return s
    return None


def wait_state(pred, timeout=8.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        s = latest()
        if s and pred(s):
            return True
        p.read(0.05)
    s = latest()
    return bool(s and pred(s))


def ask(command, timeout=6):
    return p.reply(p.send(command, device_id='5'), timeout)


first = CMDS[0]
try:
    check('the plugin is running and the device is reported', wait_state(lambda s: s['available'], 10))
    for fault in fk.FAULTS:
        dev.fault = fault
        dev.drop_clients() if fault == 'drop' else None
        cpu0 = cpu_seconds(p.proc.pid)
        t0 = time.monotonic()
        while time.monotonic() - t0 < 3.0:
            p.send(first['name'], device_id='5')
            for r_ in SPEC.get('parse', [])[:2]:
                dev.set(r_['field'], list(r_['map'].values())[-1] if 'map' in r_ else 'x')
            p.read(0.3)
        check('%s: the plugin still runs' % fault, p.running())
        check('%s: it did not spin (cpu %.2f s in 3 s)' % (fault, cpu_seconds(p.proc.pid) - cpu0), cpu_seconds(p.proc.pid) - cpu0 < 1.5)
        dev.fault = None
        dev.drain()
        ok = wait_state(lambda s: s['available'], 15)
        check('%s: the device is reported available again once the fault stops' % fault, ok)
        time.sleep(1.0)
        dev.drain()
        r = ask(first['name'])
        got = dev.next_cmd(2.0)
        check('%s: a command works again: ok reply, its wire text' % fault, bool(r and r['ok']) and got == first['wire'])
        if not (r and r['ok']) or got != first['wire']:
            print('    reply %s, wire %r, expected %r' % (r, got, first['wire']))
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
check('no datagram the Hub cannot use', not p.wrong_answers())
print('hdfury faults: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
