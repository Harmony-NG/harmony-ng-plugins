#!/usr/bin/env python3
"""Names and wire bytes of every command, refused and queued commands, a stalled projector next to a working one,
Raw: refusals, secrets in the log and the report rate of the epson-projector plugin, against fake projectors.

  python3 tests/test_fake_epson_rules.py <bin> <work dir>
"""
import json, os, re, socket, sys, threading, time, tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or (ROOT if os.path.exists(os.path.join(ROOT, 'scripts', 'fake_hub.py')) else os.path.join(ROOT, '..', 'harmony-ng-plugins'))
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
import fake_ws  # noqa: E402
from fake_hub import Hub  # noqa: E402
from fake_ws import failures, wait_for  # noqa: E402
from fake_epson import FakeProjector, FakeEsc, OFF, ON, COOL, WARM  # noqa: E402
from fake_web import FakeWeb  # noqa: E402

BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('/rules/epson-projector.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(HERE, 'manifest.json') if os.path.exists(os.path.join(HERE, 'manifest.json')) else os.path.join(HERE, '..', 'manifest.json')
SRC = HERE if os.path.exists(os.path.join(HERE, 'ep.h')) else os.path.join(HERE, '..', 'src')
ID = 'epson-projector'
GAP_S = 0.12        # REPORT_GAP_MS of the test build is 150
BEAT_S = 3.2        # HEARTBEAT_MS of the test build is 2500
INPUTS = [('Projector HDMI 1', 'InputHdmi1'), ('Cinema', 'InputHdmi2'), ('Lan', 'InputLan')]
inventory = []


def check(name, cond):
    fake_ws.check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        print('[-] failed: %s' % name)
        sys.exit(1)


# What the specifications give for each command, written down here and not read from the plugin
PJ_IN = {'InputHdmi1': '32', 'InputHdmi2': '33', 'InputHdmi3': '34', 'InputHdmi4': '35', 'InputHdmi': '31', 'InputComputer1': '11',
         'InputComputer2': '12', 'InputComputer': '13', 'InputVideo': '21', 'InputSVideo': '22', 'InputComponent': '23', 'InputUsb': '41',
         'InputLan': '51', 'InputScreenMirroring': '52', 'InputHdbaset': '80'}
ESC_IN = {'InputHdmi1': '30', 'InputHdmi2': 'A0', 'InputComputer1': '10', 'InputComputer2': '20', 'InputVideo': '40', 'InputSVideo': '41',
          'InputComponent': '42', 'InputUsb': '52', 'InputLan': '53', 'InputScreenMirroring': '56', 'InputHdbaset': '80',
          'InputSdi': 'B0', 'InputWirelessHd': 'D0'}
MODES = {'Auto': '00', 'Natural': '07', 'Cinema': '15', 'Theatre': '05', 'Theatre Black 1': '09', 'Theatre Black 2': '0A',
         'Bright Cinema': '0C', 'Dynamic': '06', 'Vivid': '23', 'Game': '0D', 'Photo': '01', 'Presentation': '11', 'THX': '13',
         'Digital Cinema': '22', 'Stage': '16', 'B&W Cinema': '20'}


def wire(proto, cmd, state_on=True):
    if cmd == 'PowerOn':
        return {'pj': '%1POWR 1', 'esc': 'PWR ON', 'web': 'PWR=ON'}[proto]
    if cmd == 'PowerOff':
        return {'pj': '%1POWR 0', 'esc': 'PWR OFF', 'web': 'PWR=OFF'}[proto]
    if cmd == 'PowerToggle':
        return wire(proto, 'PowerOff' if state_on else 'PowerOn')
    if cmd in ('AvMuteOn', 'AvMuteOff'):
        on = cmd == 'AvMuteOn'
        return {'pj': '%%1AVMT %d' % (31 if on else 30), 'esc': 'MUTE %s' % ('ON' if on else 'OFF'), 'web': 'MUTE=%s' % ('ON' if on else 'OFF')}[proto]
    if cmd.startswith('Input'):
        code = (PJ_IN if proto == 'pj' else ESC_IN).get(cmd)
        if code is None:
            return None
        return {'pj': '%1INPT ', 'esc': 'SOURCE ', 'web': 'SOURCE='}[proto] + code
    raise KeyError(cmd)


def device(dev_id, fake, protocol, host='127.0.0.1', pj_password='', web_password=''):
    cfg = {'host': host, 'port': fake.port, 'protocol': protocol, 'pjlink_password': pj_password, 'web_password': web_password, 'mac': ''}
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


threading.Thread(target=HTTPServer(('127.0.0.1', 18089), Inv).serve_forever, daemon=True).start()


def last_state(hub, dev):
    while hub.read():
        pass
    found = None
    for a in hub.answers:
        for s in a.get('states', []):
            if s.get('device') == dev:
                found = s
    return found


def wait_state(hub, dev, timeout=6, **want):
    wait_for(lambda: (lambda s: s and all(s.get(k) == v for k, v in want.items()))(last_state(hub, dev)), timeout)
    return last_state(hub, dev)


def ask(hub, command, config, timeout=5, **fields):
    return hub.reply(hub.send(command, device_id='1', config=config, **fields), timeout)


def cfg(dev):
    return dev['config']


def pump(seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        hub.read(min(0.5, max(0.01, end - time.monotonic())))


def non_queries(fake):
    return [c for c in fake.all if not c.endswith('?')]


# ---------------------------------------------------------------- the manifest and the code
manifest = json.load(open(MANIFEST, encoding='utf-8-sig'))
dd = manifest['device_definition']
commands = {c['name']: c for c in dd['default_commands'] + dd['optional_commands']}
ep_h = open(os.path.join(SRC, 'ep.h')).read()
code_inputs = set(re.findall(r'\{"(Input\w+)", "[^"]+", (?:"\w+"|NULL), (?:"\w+"|NULL)\}', ep_h))
code_modes = re.findall(r'\{"([^"]+)", "(\w+)", [01]\}', ep_h)
manifest_inputs = {n for n in commands if n.startswith('Input')}
print('the manifest and the code')
check('every input command of the manifest is in the code, and the other way round', manifest_inputs == code_inputs and len(code_inputs) == 17)
check('the other commands are the power, mute and colour commands', set(commands) - manifest_inputs == {'PowerOn', 'PowerOff', 'PowerToggle', 'AvMuteOn', 'AvMuteOff', 'AvMuteToggle', 'ColorMode'})
check('no command name twice, every keyCode is PLUGIN:<id>:<name>', len(commands) == len(dd['default_commands']) + len(dd['optional_commands'])
      and all(c['keyCode'] == 'PLUGIN:%s:%s' % (ID, n) for n, c in commands.items()))
select = commands['ColorMode']
check('ColorMode is a select with the 16 modes of the code table', select['kind'] == 'select' and select['stateField'] == 'mode'
      and select['options'] == [n for n, _ in code_modes] and len(select['options']) == 16)
check('and each option has the code of the specification', dict(code_modes) == MODES)
check('manifest: the first Hub with command_sent events, the Hub platform', manifest['min_harmony_version'] == '4.1.0' and manifest['platform'] == 'v4-time64')
check('the report gap and the heartbeat of the defaults', int(re.search(r'#define REPORT_GAP_MS (\d+)', ep_h).group(1)) >= 1000
      and int(re.search(r'#define HEARTBEAT_MS (\d+)', ep_h).group(1)) <= 30000)

# ---------------------------------------------------------------- the devices
SECRETS = ['pjsecret', 'rulespw']
pj = FakeProjector(password='pjsecret')
esc = FakeEsc()
web = FakeWeb(password='rulespw')
slow = FakeProjector(mode='stall')
inv = [device('41', pj, 'pjlink', host='localhost', pj_password='pjsecret'), device('42', esc, 'escvpnet'),
       device('43', web, 'webcontrol', web_password='rulespw'), device('44', slow, 'pjlink')]
assumed = FakeProjector()
inv.insert(0, dict(device('45', assumed, 'pjlink'), stateSource='assumed'))
inventory[:] = inv
os.makedirs(os.path.join(WORK, 'rules'), exist_ok=True)
hub = Hub(BIN, os.path.join(WORK, 'rules'), MANIFEST, cfg(inv[0]))
hub.stamps = []
_read = hub.read


def timed(timeout=0.0):
    a = _read(timeout)
    if a and 'states' in a:
        hub.stamps.append(time.monotonic())
    return a


hub.read = timed
check('starts', hub.started)
for dev_id in ('41', '42', '43'):
    s = wait_state(hub, dev_id, available=True, power='off')
    check('projector %s is read (a host name for 41, a password for 41 and 43)' % dev_id, s and s['available'] and s['power'] == 'off')
check('a stalled projector is unknown, the others are not held up', (last_state(hub, '44') or {}).get('available') is False)

PROTOS = {'41': ('pj', pj), '42': ('esc', esc), '43': ('web', web)}
DEV = {d['id']: d for d in inv}


def reset_on(dev_id):
    fake = PROTOS[dev_id][1]
    fake.power = ON
    fake.t_end = 0
    fake.drain()
    wait_state(hub, dev_id, power='on')
    time.sleep(0.4)
    fake.drain()


# ---------------------------------------------------------------- the wire bytes
for dev_id, (proto, fake) in PROTOS.items():
    print('wire bytes: %s' % proto)
    reset_on(dev_id)
    c = cfg(DEV[dev_id])
    for name in sorted(manifest_inputs):
        want = wire(proto, name)
        r = ask(hub, name, c)
        if want is None:
            check('%s %s: refused, nothing sent' % (proto, name), r and r['ok'] is False and fake.commands(0.2) is None)
        else:
            check('%s %s -> %s' % (proto, name, want), r is not None and fake.commands(1.5) == want)
    for name in ('AvMuteOn', 'AvMuteOff'):
        r = ask(hub, name, c)
        check('%s %s -> %s' % (proto, name, wire(proto, name)), r and r['ok'] is True and fake.commands(1.5) == wire(proto, name))
    r = ask(hub, 'AvMuteToggle', c)
    check('%s AvMuteToggle from unmuted -> mute on' % proto, r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'AvMuteOn'))
    r = ask(hub, 'AvMuteToggle', c)
    check('%s AvMuteToggle from muted -> mute off' % proto, r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'AvMuteOff'))
    if proto != 'pj':
        for mode, code in MODES.items():
            r = ask(hub, 'ColorMode', c, option=mode)
            check('%s ColorMode %s -> %s' % (proto, mode, code), r and r['ok'] is True and fake.commands(1.5) == ('CMODE %s' % code if proto == 'esc' else 'CMODE=%s' % code))
    r = ask(hub, 'ColorMode', c, option='Sepia')
    check('%s ColorMode with an option that is not one: refused' % proto, r and r['ok'] is False and fake.commands(0.2) is None)
    r = ask(hub, 'PowerToggle', c)
    check('%s PowerToggle of an on projector -> off' % proto, r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'PowerOff'))
    reset_on(dev_id)
    r = ask(hub, 'PowerOff', c)
    check('%s PowerOff -> %s' % (proto, wire(proto, 'PowerOff')), r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'PowerOff'))
    fake.power = OFF
    wait_state(hub, dev_id, power='off')
    time.sleep(1.2)
    fake.drain()
    r = ask(hub, 'PowerToggle', c)
    check('%s PowerToggle of an off projector -> on' % proto, r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'PowerOn'))
    fake.power = OFF
    time.sleep(1.5)
    wait_state(hub, dev_id, power='off', timeout=8)
    fake.drain()
    r = ask(hub, 'PowerOn', c)
    check('%s PowerOn -> %s' % (proto, wire(proto, 'PowerOn')), r and r['ok'] is True and fake.commands(1.5) == wire(proto, 'PowerOn'))
    reset_on(dev_id)

# ---------------------------------------------------------------- a refused PowerOn is not tried again
print('a refused PowerOn')
c = cfg(DEV['41'])
pj.power = OFF
wait_state(hub, '41', power='off', timeout=8)
pj.refuse_set = {'POWR': '3'}
pj.drain()
r = ask(hub, 'PowerOn', c)
check('PJLink ERR3: ok false, "not possible in this state"', r and r['ok'] is False and 'not possible' in r.get('reason', ''))
check('it was sent once', pj.commands(1.0) == '%1POWR 1')
check('and not again over three polls', pj.commands(2.0) is None)
pj.refuse_set = {}
c = cfg(DEV['42'])
esc.power = OFF
wait_state(hub, '42', power='off', timeout=8)
esc.refuse_set = True
esc.drain()
r = ask(hub, 'PowerOn', c)
check('ESC/VP.net ERR: ok false', r and r['ok'] is False)
check('it was sent once, and not again', esc.commands(1.0) == 'PWR ON' and esc.commands(2.0) is None)
esc.refuse_set = False
reset_on('41')
reset_on('42')

# ---------------------------------------------------------------- a PowerOn that waits for the cool-down
print('a PowerOn during cool-down')
c = cfg(DEV['41'])
r = ask(hub, 'PowerOff', c)
check('PowerOff sent', r and r['ok'] is True and pj.commands(1.5) == '%1POWR 0')
r = ask(hub, 'PowerOn', c)
check('PowerOn during cool-down: ok at once, not sent', r and r['ok'] is True and pj.commands(0.3) is None)
r = ask(hub, 'PowerOff', c)
check('a PowerOff after it cancels it', r and r['ok'] is True and pj.commands(1.5) == '%1POWR 0')
check('after the cool-down nothing is sent', pj.commands(3.5) is None and pj.power == OFF)
reset_on('41')

print('a PowerOn during cool-down, then an input')
r = ask(hub, 'PowerOff', c)
check('PowerOff sent', r and r['ok'] is True and pj.commands(1.5) == '%1POWR 0')
r1 = ask(hub, 'PowerOn', c)
r2 = ask(hub, 'InputHdmi2', c)
check('PowerOn and the input are both acknowledged once', r1 and r1['ok'] is True and r2 and r2['ok'] is True)
check('the PowerOn is sent when cooling ends', pj.commands(5) == '%1POWR 1')
check('then the input, once the projector is on', pj.commands(6) == '%1INPT 33')
check('and nothing else', pj.commands(2.0) is None)
s = wait_state(hub, '41', power='on', input='Cinema')
check('the state shows it', s and s['input'] == 'Cinema')
reset_on('41')

print('an old held input does not fire after a later PowerOn')
r = [ask(hub, 'PowerOff', c), ask(hub, 'PowerOn', c), ask(hub, 'InputHdmi2', c), ask(hub, 'PowerOff', c), ask(hub, 'PowerOn', c)]
check('all five are acknowledged', all(x and x['ok'] is True for x in r))
check('two PowerOff, then one PowerOn after the cool-down', [pj.commands(1.5), pj.commands(1.5), pj.commands(6.0)] == ['%1POWR 0', '%1POWR 0', '%1POWR 1'])
check('and no input from before', pj.commands(3.0) is None)
reset_on('41')

print('a PowerOff after both')
r = ask(hub, 'PowerOff', c)
r1 = ask(hub, 'PowerOn', c)
r2 = ask(hub, 'InputHdmi2', c)
r3 = ask(hub, 'PowerOff', c)
check('replies: ok for all four', all(x and x['ok'] is True for x in (r, r1, r2, r3)))
check('only the two PowerOff reach the projector, and no input', [pj.commands(1.5), pj.commands(1.5)] == ['%1POWR 0', '%1POWR 0'] and pj.commands(4.0) is None)
reset_on('41')

# ---------------------------------------------------------------- one silent projector next to a working one
print('a stalled projector')
t0 = time.monotonic()
stalled = hub.send('PowerOn', device_id='1', config=cfg(DEV['44']))
r = ask(hub, 'AvMuteOn', cfg(DEV['41']), timeout=3)
check('the other projector is served at once', r and r['ok'] is True and time.monotonic() - t0 < 1.0)
check('and it sent the command', pj.commands(1.0) == '%1AVMT 31')
rs = hub.reply(stalled, 5)
check('the stalled one ends with ok false within 3.5 s', rs and rs['ok'] is False and time.monotonic() - t0 < 3.5)
ask(hub, 'AvMuteOff', cfg(DEV['41']))
pj.drain()

# ---------------------------------------------------------------- what the state says
print('a short failure is not an outage')
pump(3.5)
i0 = len(hub.answers)
pj.mode = 'drop'
pump(0.9)
pj.mode = 'ok'
pump(1.5)
seen41 = [x['available'] for a in hub.answers[i0:] for x in a.get('states', []) if x['device'] == '41']
check('one or two failed polls leave the projector available (%d reports)' % len(seen41), len(seen41) >= 1 and all(seen41))
pj.drain()

print('warm-up and cool-down in the state')
pj.warm_s = pj.cool_s = 4.0
pj.power = OFF
pump(1.5)
r = ask(hub, 'PowerOn', cfg(DEV['41']))
s = wait_state(hub, '41', power='on', timeout=2)
check('warm-up is reported as on while the projector warms up', r and r['ok'] is True and pj.power == WARM and s and s['power'] == 'on')
wait_for(lambda: pj.power == ON, 8)
pump(1.0)
r = ask(hub, 'PowerOff', cfg(DEV['41']))
s = wait_state(hub, '41', power='off', timeout=2)
check('cool-down is reported as off while the projector cools down', r and r['ok'] is True and pj.power == COOL and s and s['power'] == 'off')
wait_for(lambda: pj.power == OFF, 8)
pj.warm_s, pj.cool_s = 0.6, 1.2
reset_on('41')

print('a device whose state source is not the plugin')
check('is neither polled nor reported', assumed.all == [] and all(x['device'] != '45' for a in hub.answers for x in a.get('states', [])))

print('Wake-on-LAN')
wol = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
wol.bind(('127.0.0.1', 19009))
wol.settimeout(1.0)
mac = bytes.fromhex('aabbcc001122')
c = dict(cfg(DEV['42']), mac='AA:BB:CC:00:11:22')
esc.power = OFF
pump(1.5)
esc.drain()
r = ask(hub, 'PowerOn', c)
try:
    packet = wol.recv(256)
except socket.timeout:
    packet = b''
check('PowerOn of a projector that is not on sends the magic packet of the configured MAC', packet == b'\xff' * 6 + mac * 16)
check('and the command', r and r['ok'] is True and esc.commands(1.5) == 'PWR ON')
reset_on('42')
wol.settimeout(0.3)
try:
    while wol.recv(256):
        pass
except socket.timeout:
    pass
wol.settimeout(1.0)
r = ask(hub, 'PowerOn', c)
try:
    packet = wol.recv(256)
except socket.timeout:
    packet = b''
check('PowerOn of a projector that is on sends none', packet == b'')
esc.drain()
reset_on('42')
wol.close()

# ---------------------------------------------------------------- Raw: is bounded
print('Raw:')
for text in ('Raw:%1POWR ?\r%1POWR 0', 'Raw:%1POWR ?\n%1POWR 0', 'Raw:%1POWR 1\t', 'Raw:%1INPT ' + '3' * 40, 'Raw:%1POWR 0\r\r', 'Raw:POWR 0', 'Raw:%3POWR 0', 'Raw:%1powr 0'):
    r = ask(hub, text, cfg(DEV['41']))
    check('PJLink Raw: refused %r' % text[:26], r and r['ok'] is False)
check('nothing refused reached the projector', pj.commands(0.3) is None)
for text in ('Raw:PWR OFF\rPWR ON', 'Raw:PWR OFF\nPWR ON', 'Raw:LAMP?\r', 'Raw:' + 'A' * 50, 'Raw:PWR ' + 'A' * 40, 'Raw:%1POWR 0', 'Raw:pwr off', 'Raw:PWR  \t'):
    r = ask(hub, text, cfg(DEV['42']))
    check('ESC/VP.net Raw: refused %r' % text[:26], r and r['ok'] is False)
check('nothing refused reached the projector', esc.commands(0.3) is None)
r = ask(hub, 'Raw:LAMP?', cfg(DEV['42']))
check('a plain ESC/VP21 query is sent', r and r['ok'] is True and 'LAMP?' in esc.all)

# ---------------------------------------------------------------- the reports
print('reports')
pj.drain()
pump(0.5)
n_before = len(hub.stamps)
for _ in range(10):
    hub.send('AvMuteToggle', device_id='1', config=cfg(DEV['41']))
pump(4.0)
burst = hub.stamps[n_before:]
gaps = [b - a for a, b in zip(burst, burst[1:])]
check('a burst of commands gives at most one report per gap (%d reports)' % len(burst), len(burst) >= 2 and min(gaps) >= GAP_S)
pj.drain()
reset_on('41')
pump(0.5)
t_a = len(hub.stamps)
pump(8.0)
idle = hub.stamps[t_a - 1:]
gaps = [b - a for a, b in zip(idle, idle[1:])]
check('while nothing changes there is a heartbeat (%d reports in 8 s)' % len(idle), len(idle) >= 3 and max(gaps) <= BEAT_S)
names = {n for n, _ in INPUTS}
seen = {s.get('input') for a in hub.answers for s in a.get('states', []) if s.get('device') in ('41', '42', '43')}
check('every input in a report is a name of the device list: %s' % sorted(x for x in seen if x), all(x is None or x in names for x in seen))
check('and the projectors that report are in every report', all({'41', '42', '43', '44'} == {s['device'] for s in a['states']} for a in hub.answers if 'states' in a))

# ---------------------------------------------------------------- the log
hub.log.flush()
text = open(hub.log_path, errors='replace').read()
check('no password in the log of the plugin', not any(sec in text for sec in SECRETS))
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
print('[+] epson-projector rules checks passed')
