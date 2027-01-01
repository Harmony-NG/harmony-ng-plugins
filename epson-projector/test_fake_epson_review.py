#!/usr/bin/env python3
"""What the first maintainer review of the epson-projector plugin found, one scenario for each point, and the claims of the
README: the pairing check with the message the Hub really sends, an input held during the warm-up, a device without
"State source: Plugin", no busy polling, the ESC/VP.net header and its times from the specifications, Web Control that refuses,
a wake that takes time, the models, the learned MAC address, fast polling and the limits of a held command.

  python3 test_fake_epson_review.py <bin built with -DADHOC_IDLE_MS=20000 -DWAKE_WAIT_MS=6000 -DWAKE_RETRY_MS=400 -DCMD_HOLD_MS=1000> <work dir>
"""
import json, os, signal, socket, subprocess, sys, threading, time, tempfile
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
ID = 'epson-projector'
WEB_PORT = 19080
WOL_PORT = 19009
INPUTS = [('Projector HDMI 1', 'InputHdmi1'), ('Cinema', 'InputHdmi2')]
inventory = []


def check(name, cond):
    fake_ws.check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        print('[-] failed: %s' % name)
        sys.exit(1)


class Inv(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps({'devices': inventory}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


threading.Thread(target=HTTPServer(('127.0.0.1', int(os.environ.get('EP_API_PORT', '18089'))), Inv).serve_forever, daemon=True).start()


def cfg_of(fake, protocol='pjlink', password='', web_password='', mac='', port=None):
    return {'host': '127.0.0.1', 'port': fake.port if port is None else port, 'protocol': protocol, 'pjlink_password': password,
            'web_password': web_password, 'mac': mac}


def device(dev_id, config, state_source='plugin'):
    return {'id': dev_id, 'name': 'Projector ' + dev_id, 'plugin': ID, 'stateSource': state_source, 'config': config,
            'inputs': [{'name': n, 'command': c} for n, c in INPUTS],
            'commands': [{'name': c, 'keyCode': 'PLUGIN:%s:%s' % (ID, c)} for _, c in INPUTS]}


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


def pump(hub, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        hub.read(min(0.2, max(0.01, end - time.monotonic())))


def new_hub(name, config, **kw):
    os.makedirs(os.path.join(WORK, name), exist_ok=True)
    return Hub(BIN, os.path.join(WORK, name), MANIFEST, config, **kw)


def start_pair(hub, host='127.0.0.1', port=None, timeout=8):
    """The message the Hub sends for the Check button (docs/PLUGINS.md, Pairing Protocol): the host and, when given, the port. Nothing else."""
    if os.path.exists(hub.status_path):
        os.unlink(hub.status_path)
    msg = {'plugin_id': ID, 'hub_name': 'Harmony-NG Hub', 'command': 'pair', 'action': 'start_pair', 'host': host, 'timeout_s': 15}
    if port:
        msg['port'] = port
    hub.send_raw(json.dumps(msg, separators=(',', ':')).encode())
    return wait_for(lambda: os.path.exists(hub.status_path) and json.load(open(hub.status_path)), timeout)


def cpu_seconds(pid):
    fields = open('/proc/%d/stat' % pid).read().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


def quiet_after_stop(hub, label, stop_s, stopped_s, measure_s=2.0):
    """Stops the plugin for a while, as a slow Hub core would, and measures its CPU time in the seconds after"""
    time.sleep(stop_s)
    os.kill(hub.proc.pid, signal.SIGSTOP)
    time.sleep(stopped_s)
    os.kill(hub.proc.pid, signal.SIGCONT)
    t0 = cpu_seconds(hub.proc.pid)
    time.sleep(measure_s)
    used = cpu_seconds(hub.proc.pid) - t0
    check('%s: CPU time in %.0f s after a stop of %.0f s: %.2f s (at most 0.3)' % (label, measure_s, stopped_s, used), used <= 0.3)


def polls(fake, seconds):
    n = len([c for c in fake.all if c == '%1POWR ?'])
    time.sleep(seconds)
    return len([c for c in fake.all if c == '%1POWR ?']) - n


def stop(hub):
    hub.stop()
    for a in hub.wrong_answers():
        check('a datagram the Hub can use: %s' % a, False)


def on(fake):
    fake.power = ON
    fake.t_end = 0


# ------------------------------------------------------------------------------------------------------------ 1 and 13
print('1, 13: the first Check of a projector that is on')
hub = new_hub('r1', cfg_of(FakeProjector()))
check('starts', hub.started)
proj = FakeProjector()
on(proj)
st = start_pair(hub, port=proj.port)
check('1: Web Control does not answer on port 80: "Found ... over PJLink" at the first press (%s)' % (st and st['message']),
      st and st['ok'] is True and 'PJLink' in st['message'] and 'QB1000' in st['message'])
time.sleep(2.2)
proj.refuse = {'AVMT': '1'}
st = start_pair(hub, port=proj.port)
check('13: %%1AVMT refused with ERR1: the model is still read and found (%s)' % (st and st['message']),
      st and st['ok'] is True and 'QB1000' in st['message'])
proj.refuse = {}
check('and the Check changed nothing on the projector', proj.commands(0.3) is None)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 2
print('2: the Check of a device the plugin knows, and with a password')
locked = FakeProjector(password='secret')
inventory[:] = [device('21', cfg_of(locked, password='secret'))]
hub = new_hub('r2', cfg_of(locked, password='secret'))
s = wait_state(hub, '21', available=True, power='off')
check('the device with a password is read', s and s['available'] and s['power'] == 'off')
st = start_pair(hub, port=locked.port)
check('2: Check with host and port only: the settings of the device are kept, "Found" (%s)' % (st and st['message']),
      st and st['ok'] is True and 'Found' in st['message'])
i0 = len(hub.answers)
pump(hub, 6.0)
seen = [x['available'] for a in hub.answers[i0:] for x in a.get('states', []) if x['device'] == '21']
check('2: the device stays available after the Check (%d reports)' % len(seen), len(seen) >= 2 and all(seen))
other = FakeProjector(password='another')
st = start_pair(hub, port=other.port)
check('2: a new projector that asks for a password: says what to do (%s)' % (st and st['message']),
      st and st['ok'] is False and 'asks for a password' in st['message'] and 'Save the device' in st['message'])
check('2: and the right password in the log: none', 'secret' not in open(hub.log_path, errors='replace').read())
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 3
print('3: an input right after PowerOn, a projector that refuses inputs while it warms up')
warm = FakeProjector(warm_s=1.5, cool_s=1.0)
warm.strict_warm = True
warm.set_delay = 0.3
inventory[:] = [device('31', cfg_of(warm))]
hub = new_hub('r3', cfg_of(warm))
wait_state(hub, '31', available=True, power='off')
for gap in (0.0, 0.05, 1.0):
    warm.power, warm.input = OFF, '32'
    warm.drain()
    wait_state(hub, '31', power='off', timeout=3)
    time.sleep(0.8)
    a = hub.send('PowerOn', device_id='1', config=cfg_of(warm))
    time.sleep(gap)
    b = hub.send('InputHdmi2', device_id='1', config=cfg_of(warm))
    ra, rb = hub.reply(a, 4), hub.reply(b, 4)
    check('3: PowerOn, then the input after %.2f s: both answered ok (%s)' % (gap, rb), ra and ra['ok'] is True and rb and rb['ok'] is True)
    check('3: after %.2f s the projector ends on HDMI 2' % gap, wait_for(lambda: warm.power == ON and warm.input == '33', 8))
warm.refuse = {}
stop(hub)
# ------------------------------------------------------------------------------------------------------------ 4
print('4: a device without "State source: Plugin": PowerOn and an input that wait')
inventory[:] = []
slow = FakeProjector(warm_s=6.0, cool_s=6.0)
slow.strict_warm = True
on(slow)
hub = new_hub('r4', cfg_of(slow))
c = cfg_of(slow)
check('PowerOff sent', ask(hub, 'PowerOff', c)['ok'] is True and slow.commands(1.5) == '%1POWR 0')
check('PowerOn during the cool-down: ok, queued', ask(hub, 'PowerOn', c)['ok'] is True)
check('4: it is sent when the cool-down of 6 s ends (the plugin polls for 3 s after a command)', slow.commands(10) == '%1POWR 1')
wait_for(lambda: slow.power == WARM, 3)
check('4: an input during the warm-up is acknowledged', ask(hub, 'InputHdmi2', c)['ok'] is True)
check('4: and set when the warm-up of 6 s ends', wait_for(lambda: slow.power == ON and slow.input == '33', 10))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 5
print('5: no busy polling')
inventory[:] = []
idle = FakeProjector()
on(idle)
hub = new_hub('r5', cfg_of(idle))
check('a command of a device that is not reported starts a burst of polls', ask(hub, 'AvMuteOn', cfg_of(idle))['ok'] is True)
quiet_after_stop(hub, '5: the burst of polls ended while the plugin stood', 2.6, 4.0)
stop(hub)
reported = FakeProjector()
on(reported)
inventory[:] = [device('51', cfg_of(reported))]
hub = new_hub('r5r', cfg_of(reported))
wait_state(hub, '51', available=True, power='on')
quiet_after_stop(hub, '5: a device that is reported, the plugin stood for a while', 0.5, 4.0)
hub.event('command_sent', {'device': '51'})
quiet_after_stop(hub, '5: the burst after a command_sent ended while the plugin stood', 2.6, 4.0)
stop(hub)
inventory[:] = []
held = FakeProjector(cool_s=5.0)
on(held)
hub = new_hub('r5h', cfg_of(held))
ask(hub, 'PowerOff', cfg_of(held))
ask(hub, 'PowerOn', cfg_of(held))
quiet_after_stop(hub, '5: a held PowerOn, the plugin stood across the end of its wait', 7.5, 4.0)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 7, 8
print('7, 8: ESC/VP.net as the specification gives it')
esc = FakeEsc()
esc.delay = {'PWR ON': 4.0, 'SOURCE A0': 3.0}
esc_pw = FakeEsc(password='webpw')
esc_busy = FakeEsc(mode='busy')
inventory[:] = [device('71', cfg_of(esc, 'escvpnet')), device('72', cfg_of(esc_pw, 'escvpnet', web_password='webpw')),
                device('73', cfg_of(esc_busy, 'escvpnet'))]
hub = new_hub('r7', cfg_of(esc, 'escvpnet'))
s = wait_state(hub, '71', available=True, power='off')
check('7: standby is read over ESC/VP.net', s and s['available'])
before = esc.connections
t0 = time.monotonic()
a = hub.send('PowerOn', device_id='1', config=cfg_of(esc, 'escvpnet'))
s = wait_state(hub, '71', power='on', timeout=3.5)
check('7: while PWR ON is open (4 s), the projector is reported as on and available', s and s['power'] == 'on' and s['available'] is True and not hub.reply(a, 0.01))
ra = hub.reply(a, 8)
check('7: PWR ON that needs 4 s is answered ok after it (%.1f s)' % (time.monotonic() - t0), ra and ra['ok'] is True and time.monotonic() - t0 >= 3.8)
check('7: it was sent once, on the same connection', esc.all.count('PWR ON') == 1 and esc.connections == before)
wait_for(lambda: esc.power == ON, 3)
t0 = time.monotonic()
ra = ask(hub, 'InputHdmi2', cfg_of(esc, 'escvpnet'), timeout=8)
check('7: SOURCE that needs 3 s is answered ok (%.1f s), once' % (time.monotonic() - t0), ra and ra['ok'] is True and wait_for(lambda: esc.all.count('SOURCE A0') == 1, 6))
check('7: no command was sent before the ":" of the one before', esc.overlap == 0)
s = wait_state(hub, '72', available=True, power='off')
check('8: the password goes into a header of 18 bytes, the number of headers is 1', s and s['available'] and
      esc_pw.hellos and esc_pw.hellos[-1] == b'ESC/VP.net\x10\x03\x00\x00\x00\x01' + b'\x01\x01' + b'webpw'.ljust(16, b'\0'))
check('8: a projector without a password gets a hello without header', esc.hellos and esc.hellos[-1] == b'ESC/VP.net\x10\x03\x00\x00\x00\x00')
r = ask(hub, 'PowerOn', cfg_of(esc_pw, 'escvpnet', web_password='nope'))
check('8: status 0x43 (wrong password): "password rejected" (%s)' % (r and r.get('reason')), r and r['ok'] is False and 'password' in r.get('reason', ''))
hellos = len(esc_pw.hellos)
r = ask(hub, 'PowerOn', cfg_of(esc_pw, 'escvpnet', web_password='x' * 17))
check('8: a password of 17 characters does not fit the 16 bytes: refused, nothing is sent (%s)' % (r and r.get('reason')),
      r and r['ok'] is False and 'password' in r.get('reason', '') and not any(b'xxxx' in h for h in esc_pw.hellos[hellos:]))
r = ask(hub, 'PowerOn', cfg_of(esc_pw, 'escvpnet'))
check('8: status 0x41 (a password is needed): "password rejected" (%s)' % (r and r.get('reason')), r and r['ok'] is False and 'password' in r.get('reason', ''))
r = ask(hub, 'PowerOn', cfg_of(esc_busy, 'escvpnet'))
check('8: status 0x53 (busy): not "unexpected answer" (%s)' % (r and r.get('reason')), r and r['ok'] is False and 'unexpected' not in r.get('reason', ''))
check('8: no password in the log', 'webpw' not in open(hub.log_path, errors='replace').read())
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 10
print('10: Web Control refuses a command')
refusing = FakeWeb()
refusing.refuse_directsend = True
on(refusing)
inventory[:] = [device('101', cfg_of(refusing, 'webcontrol'))]
hub = new_hub('r10', cfg_of(refusing, 'webcontrol'))
wait_state(hub, '101', available=True, power='on')
for name in ('PowerOff', 'InputHdmi2', 'AvMuteOn'):
    r = ask(hub, name, cfg_of(refusing, 'webcontrol'))
    check('10: %s refused by the page "403 Forbidden": ok false (%s)' % (name, r), r and r['ok'] is False)
check('10: the Hub still sees the projector on', (last_state(hub, '101') or {}).get('power') == 'on')
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 12
print('12: PowerOn that wakes the projector')
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(('127.0.0.1', WOL_PORT))
sock.settimeout(0.2)
inventory[:] = []
sleeper = FakeProjector()
sleeper.down = True
mac = 'AA:BB:CC:00:11:22'
hub = new_hub('r12', cfg_of(sleeper, mac=mac))
a = hub.send('PowerOn', device_id='1', config=cfg_of(sleeper, mac=mac))
time.sleep(2.0)
sleeper.down = False
ra = hub.reply(a, 8)
check('12: the projector answers 2 s after the magic packet: PowerOn is sent, ok (%s)' % ra, ra and ra['ok'] is True and sleeper.commands(1.5) == '%1POWR 1')
sleeper2 = FakeProjector()
sleeper2.down = True
a = hub.send('PowerOn', device_id='1', config=cfg_of(sleeper2, mac=mac))
check('12: a projector that never answers: no reply, no claim', hub.reply(a, 8) is None)
check('12: and the plugin still runs', hub.running())
stop(hub)
sock.close()

# ------------------------------------------------------------------------------------------------------------ smaller points
print('smaller points: the first command of an ESC/VP.net projector, a Raw: that is cut, PowerToggle, a reply the plugin does not know')
inventory[:] = []
esc_auto = FakeEsc(port=19629)
esc_auto.power = ON
esc_auto.t_end = 0
hub = new_hub('r15', cfg_of(esc_auto, 'auto', port=0))
r = ask(hub, 'Raw:LAMP?', cfg_of(esc_auto, 'auto', port=0))
check('first command on a projector that speaks ESC/VP.net: Raw:LAMP? is sent (%s)' % r, r and r['ok'] is True and 'LAMP?' in esc_auto.all)
stop(hub)
web_raw = FakeWeb()
on(web_raw)
hub = new_hub('r16', cfg_of(web_raw, 'webcontrol'))
long_raw = 'Raw:PWR ' + ','.join('a' * 1 for _ in range(18))
r = ask(hub, long_raw, cfg_of(web_raw, 'webcontrol'))
check('Raw: over Web Control that does not fit is refused, not cut (%s)' % r, r and r['ok'] is False and web_raw.commands(0.3) is None)
stop(hub)

stale = FakeProjector()
on(stale)
hub = new_hub('r17', cfg_of(stale))
ask(hub, 'AvMuteOn', cfg_of(stale))
stale.drain()
time.sleep(4.5)
stale.power = OFF
stale.drain()
r = ask(hub, 'PowerToggle', cfg_of(stale))
check('PowerToggle of a device that is not polled any more asks the projector first (%s)' % r, r and r['ok'] is True and stale.commands(1.5) == '%1POWR 1')
stop(hub)

odd = FakeProjector()
on(odd)
odd.odd_set = True
hub = new_hub('r18', cfg_of(odd))
r = ask(hub, 'AvMuteOn', cfg_of(odd), timeout=3)
check('a set command that was sent and got an answer the plugin does not know: no reply, no claim (%s)' % r, r is None)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 14, the claims
print('14: the learned MAC address, command_sent, fast polling, the limits of a held command')
arp = os.path.join(WORK, 'arp')
with open(arp, 'w') as f:
    f.write('IP address       HW type     Flags       HW address            Mask     Device\n127.0.0.1        0x1         0x2         aa:bb:cc:dd:ee:01     *        lo\n')
so = os.path.join(WORK, 'arp_redirect.so')
subprocess.run(['gcc', '-shared', '-fPIC', '-o', so, os.path.join(HERE, 'arp_redirect.c'), '-ldl'], check=True)
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(('127.0.0.1', WOL_PORT))
sock.settimeout(0.5)
learner = FakeProjector()
on(learner)
inventory[:] = [device('141', cfg_of(learner))]
work14 = os.path.join(WORK, 'r14')
hub = new_hub('r14', cfg_of(learner), env_extra={'FAKE_ARP': arp, 'LD_PRELOAD': os.path.join(work14, 'write_log.so') + ':' + so})
wait_state(hub, '141', available=True, power='on')
check('14: the MAC address is learned from the ARP table while the projector answers', wait_for(lambda: os.path.exists(os.path.join(hub.data, 'mac-127.0.0.1')), 3))
learner.power = OFF
wait_state(hub, '141', power='off', timeout=4)
try:
    while sock.recv(256):
        pass
except socket.timeout:
    pass
ask(hub, 'PowerOn', cfg_of(learner))
try:
    packet = sock.recv(256)
except socket.timeout:
    packet = b''
check('14: PowerOn of a projector that is off sends the magic packet to the learned MAC address', packet == b'\xff' * 6 + bytes.fromhex('aabbccddee01') * 16)
sock.close()
on(learner)
wait_state(hub, '141', power='on', timeout=4)
time.sleep(3.5)
base = polls(learner, 1.6)
hub.event('command_sent', {'device': '141'})
fast = polls(learner, 1.6)
check('14: command_sent starts fast polling (%d polls in 1.6 s, %d before)' % (fast, base), fast >= base + 2)
time.sleep(4.0)
learner.power, learner.t_end = WARM, time.monotonic() + 3.0
fast = polls(learner, 1.6)
check('14: polling is fast during a warm-up (%d polls in 1.6 s, %d before)' % (fast, base), fast >= base + 2)
learner.power, learner.t_end = COOL, time.monotonic() + 3.0
fast = polls(learner, 1.6)
check('14: and during a cool-down (%d polls in 1.6 s)' % fast, fast >= base + 2)
stop(hub)

inventory[:] = []
a_proj = FakeProjector(cool_s=11.0)
on(a_proj)
b_proj = FakeProjector(warm_s=11.0)
b_proj.strict_warm = True
hub = new_hub('r14b', cfg_of(a_proj))
ask(hub, 'PowerOff', cfg_of(a_proj))
check('PowerOff sent', a_proj.commands(1.5) == '%1POWR 0')
check('a PowerOn during the cool-down is acknowledged', ask(hub, 'PowerOn', cfg_of(a_proj))['ok'] is True)
check('PowerOn on the second projector', ask(hub, 'PowerOn', cfg_of(b_proj))['ok'] is True and b_proj.commands(1.5) == '%1POWR 1')
wait_for(lambda: b_proj.power == WARM, 2)
check('an input during its warm-up is acknowledged', ask(hub, 'InputHdmi2', cfg_of(b_proj))['ok'] is True)
pump(hub, 9.0)
pump(hub, 4.0)
a_proj._settle()
b_proj._settle()
check('14: the held PowerOn is dropped after its limit (8 s here, 2 minutes in the plugin): nothing sent when the cool-down ends',
      a_proj.power == OFF and a_proj.commands(0.2) is None)
check('14: the held input is dropped after its limit', b_proj.power == ON and b_proj.input == '32')
stop(hub)

# ------------------------------------------------------------------------------------------------------------ Hub test: four projectors, a Check
print('15: four projectors in the Hub list fill the plugin, and the Check of another one (the Hub test of db7880b: "The plugin is busy")')
four = [FakeProjector() for _ in range(4)]
fifth = FakeProjector()
inventory[:] = [device(str(41 + i), cfg_of(f)) for i, f in enumerate(four)]
hub = new_hub('r15', cfg_of(four[0]))
for i in range(4):
    check('the projector %d of 4 is read' % (i + 1), wait_state(hub, str(41 + i), available=True))
st = start_pair(hub, port=fifth.port)
check('15: Check of a fifth projector (a port that is in no device): Found, not busy (%s)' % (st and st['message']),
      st and st['ok'] is True and 'QB1000' in st['message'])
for n in range(3):
    more = FakeProjector()
    st = start_pair(hub, port=more.port)
    check('15: Check of another projector, number %d in a row: Found, its place is free again (%s)' % (n + 1, st and st['message']),
          st and st['ok'] is True and 'Found' in st['message'])
st = start_pair(hub, port=four[2].port)
check('15: Check of one of the four: Found (%s)' % (st and st['message']), st and st['ok'] is True and 'Found' in st['message'])
r = ask(hub, 'PowerOn', cfg_of(fifth))
check('15: a command for a fifth projector that is not in the list is sent (%s)' % r, r['ok'] is True and fifth.commands(1.5) == '%1POWR 1')
sixth, seventh = FakeProjector(), FakeProjector()
check('15: a command for a sixth projector outside the list is sent', ask(hub, 'PowerOn', cfg_of(sixth))['ok'] is True)
r = ask(hub, 'PowerOn', cfg_of(seventh))
check('15: a seventh takes the place that was used longest ago and has nothing to do (%s)' % r, r['ok'] is True and seventh.commands(1.5) == '%1POWR 1')
stop(hub)
inventory[:] = [device(str(51 + i), cfg_of(f)) for i, f in enumerate(four + [fifth])]
hub = new_hub('r15b', cfg_of(four[0]))
wait_state(hub, '54', available=True)
pump(hub, 1.0)
check('15: a fifth projector in the Hub list says in the log that it is not served',
      'only the first 4 are served' in open(hub.log_path, errors='replace').read())
check('15: and it is not reported', last_state(hub, '55') is None or not last_state(hub, '55').get('available'))
stop(hub)
inventory[:] = [device('61', cfg_of(four[0]))]
hub = new_hub('r15c', cfg_of(four[0]))
wait_state(hub, '61', available=True)
ups = [FakeProjector() for _ in range(3)]
check('15: two commands for projectors outside the list are sent', all(ask(hub, 'PowerOn', cfg_of(f))['ok'] is True for f in ups[:2]))
r = ask(hub, 'PowerOn', cfg_of(ups[2]))
check('15: the third is sent too, the places for the list are kept: the one used longest ago made room (%s)' % r, r['ok'] is True)
stop(hub)

if failures:
    print('[-] %d check(s) failed' % len(failures))
    sys.exit(1)
print('[+] epson-projector review checks passed')
