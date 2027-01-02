#!/usr/bin/env python3
"""Host test of the epson-projector plugin against a fake projector, under the Hub's fake (fake_hub.py).

  gcc <flags> src/epson_projector.c -o <bin> && python3 test_fake_epson.py <bin> <work dir>
"""
import json, os, sys, threading, time, tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or (ROOT if os.path.exists(os.path.join(ROOT, 'scripts', 'fake_hub.py')) else os.path.join(ROOT, '..', 'harmony-ng-plugins'))
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
from fake_hub import Hub, check_rules  # noqa: E402
import fake_ws  # noqa: E402
from fake_ws import failures, wait_for  # noqa: E402


def check(name, cond):
    fake_ws.check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        print('[-] failed: %s' % name)
        sys.exit(1)

from fake_epson import FakeProjector, FakeEsc, OFF, ON, COOL, WARM  # noqa: E402

BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('/rules/epson-projector.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(HERE, 'manifest.json') if os.path.exists(os.path.join(HERE, 'manifest.json')) else os.path.join(HERE, '..', 'manifest.json')
API_PORT = int(os.environ.get('EP_API_PORT', '18089'))
ID = 'epson-projector'

INPUTS = [('Projector HDMI 1', 'InputHdmi1'), ('Cinema', 'InputHdmi2'), ('Lan', 'InputLan')]
inventory = []


def device(dev_id, port, password='', inputs=INPUTS, state_source='plugin'):
    cfg = {'host': '127.0.0.1', 'port': port, 'protocol': 'auto', 'pjlink_password': password, 'web_password': '', 'mac': ''}
    return {'id': dev_id, 'name': 'Projector ' + dev_id, 'plugin': ID, 'stateSource': state_source, 'config': cfg,
            'inputs': [{'name': n, 'command': c} for n, c in inputs],
            'commands': [{'name': c, 'keyCode': 'PLUGIN:%s:%s' % (ID, c)} for _, c in inputs]}


class Inv(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps({'devices': inventory}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


srv = HTTPServer(('127.0.0.1', API_PORT), Inv)
threading.Thread(target=srv.serve_forever, daemon=True).start()


def cfg_of(fake, password=''):
    return {'host': '127.0.0.1', 'port': fake.port, 'protocol': 'auto', 'pjlink_password': password, 'mac': ''}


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
    def ok():
        s = last_state(hub, dev)
        return s and all(s.get(k) == v for k, v in want.items())
    wait_for(ok, timeout)
    return last_state(hub, dev)


def ask(hub, command, config=None, device_id='1', timeout=5, **fields):
    if config is not None:
        fields['config'] = config
    return hub.reply(hub.send(command, device_id=device_id, **fields), timeout)


def log_text(hub):
    hub.log.flush()
    return open(hub.log_path, errors='replace').read()


main = FakeProjector()
locked = FakeProjector(password='secret')
inventory[:] = [device('7', main.port), device('8', locked.port, 'secret')]
FLAGS = 'gcc -Wall -Werror -Os'

os.makedirs(os.path.join(WORK, 'main'), exist_ok=True)
hub = Hub(BIN, os.path.join(WORK, 'main'), MANIFEST, cfg_of(main))
check('starts and binds its socket', hub.started)

print('state while the projector is in standby')
s = wait_state(hub, '7', available=True, power='off')
check('standby: available, off, no input, no mute', s and s['available'] and s['power'] == 'off' and s['input'] is None and s['muted'] is None)
s8 = wait_state(hub, '8', available=True, power='off')
check('a projector with a password is read too', s8 and s8['available'] and s8['power'] == 'off')

print('power, input, mute')
r = ask(hub, 'PowerOn', cfg_of(main))
check('PowerOn: replied ok', r and r['ok'] is True)
check('PowerOn: %1POWR 1 reached the projector', main.commands() == '%1POWR 1')
s = wait_state(hub, '7', power='on', input='Projector HDMI 1')
check('warm-up counts as on, and the input is named from the Hub list', s and s['power'] == 'on' and s['input'] == 'Projector HDMI 1')
r = ask(hub, 'InputHdmi2', cfg_of(main))
check('InputHdmi2: replied ok', r and r['ok'] is True)
check('InputHdmi2: %1INPT 33', main.commands() == '%1INPT 33')
s = wait_state(hub, '7', input='Cinema')
check('the input is reported by the Hub list name', s and s['input'] == 'Cinema')
time.sleep(0.8)
r = ask(hub, 'AvMuteOn', cfg_of(main))
check('AvMuteOn: ok and %1AVMT 31', r and r['ok'] is True and main.commands() == '%1AVMT 31')
s = wait_state(hub, '7', muted=True)
check('muted is reported', s and s['muted'] is True)
r = ask(hub, 'AvMuteToggle', cfg_of(main))
check('AvMuteToggle from muted: %1AVMT 30', r and r['ok'] is True and main.commands() == '%1AVMT 30')
s = wait_state(hub, '7', muted=False)
check('unmuted is reported', s and s['muted'] is False)

print('an input that is not in the Hub list')
main.input = '41'
s = wait_state(hub, '7', input=None, timeout=3)
check('input left out of the report, not guessed', s and s['input'] is None and s['power'] == 'on')
check('one log line says so', log_text(hub).count("input USB is not in the device's input list") == 1)
main.input = '33'
wait_state(hub, '7', input='Cinema')
main.input = '53'
wait_state(hub, '7', input=None, timeout=4)
time.sleep(3)
s = last_state(hub, '7')
check('PJLink 53 is USB Display (Epson list), not LAN', s and s['input'] is None)
main.input = '33'
wait_state(hub, '7', input='Cinema')

print('refused commands')
main.refuse['INPT'] = '2'
r = ask(hub, 'InputHdmi1', cfg_of(main))
check('ERR2: ok false with a reason', r and r['ok'] is False and 'not available' in r.get('reason', ''))
main.refuse.clear()
r = ask(hub, 'InputSVideo', cfg_of(main))
check('an input PJLink has no code for: ok false', r and r['ok'] is False)
r = ask(hub, 'NoSuchCommand', cfg_of(main))
check('an unknown command: ok false', r and r['ok'] is False)
main.drain()

print('raw commands')
n = len(main.all)
r = ask(hub, 'Raw:%1POWR ?', cfg_of(main))
check('Raw: a PJLink query runs', r and r['ok'] is True and len(main.all) == n + 1)
for bad in ('Raw:rm -rf /', 'Raw:%1POWR ?\r%1POWR 0', 'Raw:%9POWR ?', 'Raw:%1POWR', 'Raw:' + '%1INPT ' + 'x' * 60):
    r = ask(hub, bad, cfg_of(main))
    check('Raw: refused %r' % bad[:24], r and r['ok'] is False)
check('nothing refused reached the projector', len(main.all) == n + 1)

print('power off, cool-down, and a power on that waits for it')
r = ask(hub, 'PowerOff', cfg_of(main))
check('PowerOff: ok and %1POWR 0', r and r['ok'] is True and main.commands() == '%1POWR 0')
s = wait_state(hub, '7', power='off')
check('cool-down counts as off', s and s['power'] == 'off' and s['input'] is None)
main.drain()
t0 = time.monotonic()
r = ask(hub, 'PowerOn', cfg_of(main))
check('PowerOn during cool-down: replied ok at once, queued', r and r['ok'] is True and time.monotonic() - t0 < 1.0)
check('it is not sent while the projector cools down', main.power == COOL and main.commands(0.3) is None)
check('it is sent once cooling ends', main.commands(5) == '%1POWR 1')
s = wait_state(hub, '7', power='on')
check('and the projector is on', s and s['power'] == 'on')
main.drain()

print('standby refuses an input')
wait_for(lambda: main.power == ON, 5)
ask(hub, 'PowerOff', cfg_of(main))
wait_for(lambda: main.power == OFF, 5)
wait_state(hub, '7', power='off')
main.drain()
r = ask(hub, 'InputHdmi1', cfg_of(main))
check('ERR3: ok false, "not possible in this state" (%s)' % r, r and r['ok'] is False and 'not possible' in r.get('reason', ''))
s = last_state(hub, '7')
check('no input is reported while off (%s)' % s, s and s['input'] is None)

print('a password')
r = ask(hub, 'PowerOn', cfg_of(locked, 'secret'))
check('the right password: ok', r and r['ok'] is True and locked.commands() == '%1POWR 1')
r = ask(hub, 'PowerOff', cfg_of(locked, 'wrong'))
check('a wrong password: ok false, "password rejected"', r and r['ok'] is False and 'password' in r.get('reason', ''))
text = log_text(hub)
check('the password is not in the log', 'secret' not in text and 'wrong' not in text)

print('a projector that does not behave')
bad = {'erra': None, 'drop': None, 'stall': None, 'mute': None}
for mode in bad:
    bad[mode] = FakeProjector(mode=mode)
r = ask(hub, 'PowerOn', cfg_of(bad['erra']))
check('PJLINK ERRA greeting: ok false, password rejected', r and r['ok'] is False and 'password' in r.get('reason', ''))
r = ask(hub, 'PowerOn', dict(cfg_of(bad['drop']), protocol='pjlink'))
check('a connection closed after the command went out: no claim either way', r is None)
r = ask(hub, 'PowerOn', cfg_of(bad['drop']))
check('the same on a projector whose protocol is not known: the poll that looks for it fails, nothing was sent, ok false', r and r['ok'] is False)
t0 = time.monotonic()
stalled = hub.send('PowerOn', device_id='1', config=cfg_of(bad['stall']))
other = hub.send('AvMuteOff', device_id='1', config=cfg_of(main))
ro = hub.reply(other, 3)
check('a projector that never answers does not hold up another', ro is not None and time.monotonic() - t0 < 1.0)
rs = hub.reply(stalled, 5)
check('the stalled one ends: ok false within 2.5 s', rs and rs['ok'] is False and time.monotonic() - t0 < 3.5)
r = ask(hub, 'AvMuteOn', dict(cfg_of(bad['mute']), protocol='pjlink'), timeout=3)
check('a command that was sent and not answered: no reply, no claim', r is None)
check('the plugin still runs', hub.running())

print('unreachable and back')
main.down = True
s = wait_state(hub, '7', available=False, timeout=8)
check('3 failed polls: unavailable, power unknown', s and s['available'] is False and s['power'] == 'unknown')
r = ask(hub, 'PowerOn', cfg_of(main))
check('a command to it: ok false, "no answer"', r and r['ok'] is False and 'no answer' in r.get('reason', ''))
main.down = False
s = wait_state(hub, '7', available=True, timeout=8)
check('it is read again when it is back', s and s['available'] is True)

print('reports')
def reports():
    while hub.read():
        pass
    return len([a for a in hub.answers if 'states' in a])


count = reports()
time.sleep(7)
count2 = reports()
check('a heartbeat at least every few seconds', count2 - count >= 2)
inventory[:] = [device('7', main.port)]
wait_for(lambda: (last_state(hub, '8') or {}).get('device') != '8' or True, 1)
time.sleep(1.5)
hub.read()
tail = [a for a in hub.answers if 'states' in a][-1]
check('a device the Hub dropped is no longer reported', all(x['device'] != '8' for x in tail['states']))

code = hub.stop()
check('stops within a second of SIGTERM', code >= 0 or code == -15)
for a in hub.wrong_answers():
    check('a datagram the Hub can use: %s' % a, False)
w = hub.wrong_writes()
check('writes only to its data folder', not w)

print('pairing check')
status_path = '/tmp/plugins/epson-projector.status'
if os.path.exists(status_path):
    os.unlink(status_path)
main.drain()
hub3 = Hub(BIN, os.path.join(WORK, 'pair'), MANIFEST, cfg_of(main))
hub3.send('pair', 'start_pair')
st = wait_for(lambda: os.path.exists(status_path) and json.load(open(status_path)), 5)
check('start_pair: done, with the model name and the protocol', st and st['ok'] is True and st['stage'] == 'done' and 'QB1000' in st['message'] and 'PJLink' in st['message'])
check('and nothing was changed on the projector', main.commands(0.3) is None)
os.unlink(status_path)
dead = FakeProjector()
dead.close()
hub3.send('pair', 'start_pair', config=cfg_of(dead))
st = wait_for(lambda: os.path.exists(status_path) and json.load(open(status_path)), 6)
check('a projector that does not answer: error, "No answer"', st and st['ok'] is False and st['stage'] == 'error' and 'No answer' in st['message'])
os.unlink(status_path)
hub3.send('pair', 'start_pair', config={'host': ''})
st = wait_for(lambda: os.path.exists(status_path) and json.load(open(status_path)), 3)
check('without an address: error, asks for it', st and st['ok'] is False and 'address' in st['message'])
hub3.stop()

print('ESC/VP.net')
ESC_AUTO_PORT = 19629
esc = FakeEsc()
esc_locked = FakeEsc(password='webpw')
esc_standby = FakeEsc(mode='standby')
esc_auto = FakeEsc(port=ESC_AUTO_PORT)


def esc_device(dev_id, fake, password=''):
    d = device(dev_id, fake.port)
    d['config'].update(protocol='escvpnet', web_password=password)
    return d


def esc_cfg(fake, password='', protocol='escvpnet'):
    return {'host': '127.0.0.1', 'port': fake.port, 'protocol': protocol, 'pjlink_password': '', 'web_password': password, 'mac': ''}


inventory[:] = [esc_device('21', esc), esc_device('22', esc_locked, 'webpw'), esc_device('23', esc_standby)]
os.makedirs(os.path.join(WORK, 'esc'), exist_ok=True)
hub2 = Hub(BIN, os.path.join(WORK, 'esc'), MANIFEST, esc_cfg(esc))
s = wait_state(hub2, '21', available=True, power='off')
check('standby over ESC/VP.net: off, no input', s and s['available'] and s['power'] == 'off' and s['input'] is None)
s = wait_state(hub2, '22', available=True, power='off')
check('the web password goes into the hello', s and s['available'] and s['power'] == 'off')
s = wait_state(hub2, '23', available=True, power='off')
check('hello status 0x45 (standby, no command channel): reachable and off', s and s['available'] and s['power'] == 'off')
r = ask(hub2, 'InputHdmi1', esc_cfg(esc_standby))
check('a command to it: ok false, not possible in this state', r and r['ok'] is False and 'not possible' in r.get('reason', ''))
r = ask(hub2, 'PowerOn', esc_cfg(esc))
check('PowerOn: ok, PWR ON', r and r['ok'] is True and esc.commands() == 'PWR ON')
s = wait_state(hub2, '21', power='on', input='Projector HDMI 1')
check('warm-up is on, SOURCE 30 is HDMI 1', s and s['power'] == 'on' and s['input'] == 'Projector HDMI 1')
wait_for(lambda: esc.power == ON, 3)
r = ask(hub2, 'InputHdmi2', esc_cfg(esc))
check('InputHdmi2: SOURCE A0', r and r['ok'] is True and esc.commands() == 'SOURCE A0')
s = wait_state(hub2, '21', input='Cinema')
check('input A0 is reported as Cinema', s and s['input'] == 'Cinema')
r = ask(hub2, 'InputHdbaset', esc_cfg(esc))
check('HDBaseT over ESC/VP21: SOURCE 80, the code of the EB-G6750WU command list', r and r['ok'] is True and esc.commands() == 'SOURCE 80')
r = ask(hub2, 'AvMuteOn', esc_cfg(esc))
check('AvMuteOn: MUTE ON, reported muted', r and r['ok'] is True and esc.commands() == 'MUTE ON' and wait_state(hub2, '21', muted=True)['muted'] is True)
r = ask(hub2, 'AvMuteToggle', esc_cfg(esc))
check('AvMuteToggle: MUTE OFF', r and r['ok'] is True and esc.commands() == 'MUTE OFF')
n = len(esc.all)
r = ask(hub2, 'Raw:LAMP?', esc_cfg(esc))
check('Raw: an ESC/VP21 query runs', r and r['ok'] is True and [c for c in esc.all[n:] if c not in ('PWR?', 'SOURCE?', 'MUTE?')] == ['LAMP?'])
for bad in ('Raw:%1POWR ?', 'Raw:lamp?', 'Raw:PWR ON\rPWR OFF', 'Raw:X', 'Raw:' + 'A' * 50):
    r = ask(hub2, bad, esc_cfg(esc))
    check('Raw: refused %r' % bad[:20], r and r['ok'] is False)
check('nothing refused reached the projector', esc.all[n:] == ['LAMP?'] or all(c in ('PWR?', 'SOURCE?', 'MUTE?', 'LAMP?') for c in esc.all[n:]))
esc.drain()

print('ESC/VP.net: one connection kept, stale answers, a closed idle connection')
before = esc.connections
for _ in range(3):
    time.sleep(0.5)
check('the connection is kept between polls', esc.connections - before <= 1)
esc.stale = True
time.sleep(0.5)
r = ask(hub2, 'AvMuteOn', esc_cfg(esc))
check('with stray answers after each answer: still ok', r and r['ok'] is True and esc.commands() == 'MUTE ON')
s = wait_state(hub2, '21', power='on', input='Cinema', muted=True, timeout=4)
check('a stray SOURCE answer does not change the state', s and s['input'] == 'Cinema')
esc.stale = False
esc.mode = 'idle_drop'
time.sleep(1.0)
r = ask(hub2, 'AvMuteOff', esc_cfg(esc))
check('a connection the projector closed: reconnects, ok', r and r['ok'] is True and esc.commands() == 'MUTE OFF')
esc.mode = 'half'
time.sleep(0.8)
answers = []
for _ in range(8):
    answers.append(ask(hub2, 'AvMuteOn', esc_cfg(esc)))
    time.sleep(0.3)
check('a kept connection that the projector drops on the command: sent again on a new one, ok every time', all(r and r['ok'] is True for r in answers))
esc.mode = 'ok'
esc.drain()

print('ESC/VP.net: a password')
r = ask(hub2, 'PowerOn', esc_cfg(esc_locked, 'webpw'))
check('right web password: ok', r and r['ok'] is True and esc_locked.commands() == 'PWR ON')
r = ask(hub2, 'PowerOff', esc_cfg(esc_locked, 'nope'))
check('wrong web password: ok false, password rejected', r and r['ok'] is False and 'password' in r.get('reason', ''))
text = log_text(hub2)
check('the passwords are not in the log', 'webpw' not in text and 'nope' not in text)

print('transport selection')
r = ask(hub2, 'PowerOn', esc_cfg(esc_auto, protocol='auto') | {'port': 1})
check('auto: PJLink does not answer, ESC/VP.net does: ok, PWR ON', r and r['ok'] is True and esc_auto.commands() == 'PWR ON')
r = ask(hub2, 'PowerOn', esc_cfg(esc_auto, protocol='bogus') | {'port': 1})
check('an unknown protocol value is treated as auto', r and r['ok'] is True)
check('and says so once', log_text(hub2).count('unknown protocol "bogus"') == 1)
r = ask(hub2, 'PowerOn', esc_cfg(esc_auto, protocol='pjlink') | {'port': 1})
check('protocol pjlink fixed: no fall back to ESC/VP.net', r and r['ok'] is False and 'no answer' in r.get('reason', ''))
code = hub2.stop()
check('stops cleanly', code >= 0 or code == -15)
for a in hub2.wrong_answers():
    check('a datagram the Hub can use: %s' % a, False)

print('the rules every plugin keeps')
inventory[:] = [device('7', main.port)]
main.drain()
os.makedirs(os.path.join(WORK, 'rules'), exist_ok=True)
main.power = ON
main.t_end = 0
check_rules(BIN, os.path.join(WORK, 'rules'), MANIFEST, cfg_of(main), 'AvMuteOn', seen=lambda t=1.0: main.commands(t), once='PowerOn')

if failures:
    print('[-] %d check(s) failed' % len(failures))
    print(open(hub.log_path, errors='replace').read())
    sys.exit(1)
print('[+] epson-projector fake projector checks passed')
