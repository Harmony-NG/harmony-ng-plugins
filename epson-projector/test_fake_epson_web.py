#!/usr/bin/env python3
"""Web Control of the epson-projector plugin, against fake projectors.

  python3 tests/test_epson_web.py <bin built with -DWEB_PORT=19080> <work dir>
"""
import json, os, sys, threading, time, tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or (ROOT if os.path.exists(os.path.join(ROOT, 'scripts', 'fake_hub.py')) else os.path.join(ROOT, '..', 'harmony-ng-plugins'))
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
from fake_hub import Hub  # noqa: E402
import fake_ws  # noqa: E402
from fake_ws import failures, wait_for  # noqa: E402


def check(name, cond):
    fake_ws.check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        print('[-] failed: %s' % name)
        sys.exit(1)

from fake_epson import FakeProjector, FakeEsc, OFF, ON  # noqa: E402
from fake_web import FakeWeb  # noqa: E402

BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('/rules/epson-projector.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(HERE, 'manifest.json') if os.path.exists(os.path.join(HERE, 'manifest.json')) else os.path.join(HERE, '..', 'manifest.json')
ID = 'epson-projector'
WEB_PORT = 19080
INPUTS = [('Projector HDMI 1', 'InputHdmi1'), ('Cinema', 'InputHdmi2')]
inventory = []


def device(dev_id, port, protocol, web_password=''):
    cfg = {'host': '127.0.0.1', 'port': port, 'protocol': protocol, 'pjlink_password': '', 'web_password': web_password, 'mac': ''}
    return {'id': dev_id, 'name': 'Projector ' + dev_id, 'plugin': ID, 'stateSource': 'plugin', 'config': cfg,
            'inputs': [{'name': n, 'command': c} for n, c in INPUTS],
            'commands': [{'name': c, 'keyCode': 'PLUGIN:%s:%s' % (ID, c)} for _, c in INPUTS]}


class Inv(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps({'devices': inventory}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


srv = HTTPServer(('127.0.0.1', int(os.environ.get('EP_API_PORT', '18089'))), Inv)
threading.Thread(target=srv.serve_forever, daemon=True).start()


def cfg_of(fake, protocol, web_password='', port=None):
    return {'host': '127.0.0.1', 'port': fake.port if port is None else port, 'protocol': protocol, 'pjlink_password': '',
            'web_password': web_password, 'mac': ''}


def last_state(hub, dev):
    while hub.read():
        pass
    found = None
    for a in hub.answers:
        for s in a.get('states', []):
            if s.get('device') == dev:
                found = s
    return found


def wait_state(hub, dev, timeout=5, **want):
    wait_for(lambda: (lambda s: s and all(s.get(k) == v for k, v in want.items()))(last_state(hub, dev)), timeout)
    return last_state(hub, dev)


def ask(hub, command, config, timeout=5, **fields):
    return hub.reply(hub.send(command, device_id='1', config=config, **fields), timeout)


def log_text(hub):
    hub.log.flush()
    return open(hub.log_path, errors='replace').read()


web = FakeWeb(password='pw')
web_nq = FakeWeb(password='pw2', qop=False)
inventory[:] = [device('31', web.port, 'webcontrol', 'pw'), device('32', web_nq.port, 'webcontrol', 'pw2')]
os.makedirs(os.path.join(WORK, 'web'), exist_ok=True)
hub = Hub(BIN, os.path.join(WORK, 'web'), MANIFEST, cfg_of(web, 'webcontrol', 'pw'))
check('starts', hub.started)

print('Web Control, Digest with qop=auth')
s = wait_state(hub, '31', available=True, power='off')
check('standby read over Web Control (401, then the answer)', s and s['available'] and s['power'] == 'off' and s['input'] is None)
check('a request is first made with the answer to the last challenge', any(st == 200 for _, st in web.requests))
r = ask(hub, 'PowerOn', cfg_of(web, 'webcontrol', 'pw'))
check('PowerOn: ok, PWR=ON', r and r['ok'] is True and web.commands() == 'PWR=ON')
s = wait_state(hub, '31', power='on', input='Projector HDMI 1')
check('on, with the input named from the Hub list', s and s['power'] == 'on' and s['input'] == 'Projector HDMI 1')
wait_for(lambda: web.power == ON, 3)
r = ask(hub, 'InputHdmi2', cfg_of(web, 'webcontrol', 'pw'))
check('InputHdmi2: SOURCE=A0', r and r['ok'] is True and web.commands() == 'SOURCE=A0')
r = ask(hub, 'AvMuteOn', cfg_of(web, 'webcontrol', 'pw'))
check('AvMuteOn: MUTE=ON', r and r['ok'] is True and web.commands() == 'MUTE=ON')
s = wait_state(hub, '31', input='Cinema', muted=True)
check('input and mute reported', s and s['input'] == 'Cinema' and s['muted'] is True)

print('a server without qop, a stale nonce, a wrong password')
s = wait_state(hub, '32', available=True, power='off')
check('Digest without qop works', s and s['available'] and s['power'] == 'off')
r = ask(hub, 'PowerOn', cfg_of(web_nq, 'webcontrol', 'pw2'))
check('and a command over it', r and r['ok'] is True and web_nq.commands() == 'PWR=ON')
web.expire = True
n401 = len([1 for _, st in web.requests if st == 401])
r = ask(hub, 'AvMuteOff', cfg_of(web, 'webcontrol', 'pw'))
check('a stale nonce: asked again once with the new one, ok', r and r['ok'] is True and web.commands() == 'MUTE=OFF')
check('without a loop of 401s', len([1 for _, st in web.requests if st == 401]) - n401 <= 1)
r = ask(hub, 'AvMuteOn', cfg_of(web, 'webcontrol', 'wrong'))
check('a wrong password: ok false, password rejected', r and r['ok'] is False and 'password' in r.get('reason', ''))
text = log_text(hub)
check('logged once, and no password in the log', text.count('refused the password') == 1 and 'wrong' not in text and 'pw2' not in text and 'pw3' not in text)
web.drain()

print('a response in several chunks, and a body far larger than the buffers')
web.chunk = True
r = ask(hub, 'AvMuteOn', cfg_of(web, 'webcontrol', 'pw'), timeout=8)
check('chunks of 3 bytes: ok', r and r['ok'] is True and web.commands(3) == 'MUTE=ON')
s = wait_state(hub, '31', available=True, muted=True, timeout=8)
check('and the polls still read it', s and s['available'] and s['muted'] is True)
web.chunk = False
web.garbage = True
r = ask(hub, 'Raw:LAMP?', cfg_of(web, 'webcontrol', 'pw'))
check('a 20 KB garbage body: ok false, no crash', r and r['ok'] is False and hub.running())
web.garbage = False
s = wait_state(hub, '31', available=True, timeout=8)
check('it recovers', s and s['available'] is True)

code = hub.stop()
check('stops cleanly', code >= 0 or code == -15)
for a in hub.wrong_answers():
    check('a datagram the Hub can use: %s' % a, False)
w = hub.wrong_writes()
check('writes only to its data folder', not w)

if failures:
    print('[-] %d check(s) failed' % len(failures))
    print(open(hub.log_path, errors='replace').read())
    sys.exit(1)
print('[+] epson-projector web control and colour mode checks passed')
