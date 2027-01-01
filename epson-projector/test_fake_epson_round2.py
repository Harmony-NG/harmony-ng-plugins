#!/usr/bin/env python3
"""The second maintainer review of the epson-projector plugin (points 1 to 9 and the smaller points), one scenario for each,
and the cells of the command matrix (the plugin judges a command when it is at the front of the queue). The ESC/VP.net projector
sends its replies byte by byte, with the ":" 50 ms after the rest, in the scenarios that name chunk.

  python3 test_fake_epson_round2.py <bin built with -DADHOC_IDLE_MS=20000 -DWAKE_WAIT_MS=6000 -DWAKE_RETRY_MS=400 -DCMD_HOLD_MS=1000> <work dir>
"""
import json, os, socket, sys, threading, time, tempfile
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

BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('/rules/epson-projector.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(HERE, 'manifest.json') if os.path.exists(os.path.join(HERE, 'manifest.json')) else os.path.join(HERE, '..', 'manifest.json')
ID = 'epson-projector'
WOL_PORT = 19009
MAC = 'AA:BB:CC:00:11:22'
INPUTS = [('Projector HDMI 1', 'InputHdmi1'), ('Cinema', 'InputHdmi2')]
inventory = []

# the times the plugin uses for ESC/VP.net, from the ESC/VP21 Command User's Guide, section 4.2
# (https://www.epson.co.nz/d/pub/epson/techtips/escvp21%20command%20guide.pdf), and the time it waits for a connection
GUIDE_MS = {'ESC_PWR_ON_MS': 40000, 'ESC_PWR_OFF_MS': 10000, 'ESC_SOURCE_MS': 5000, 'ESC_OTHER_MS': 3000}
CONNECT_MS = 1200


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


def send(hub, command, config):
    return hub.send(command, device_id='1', config=config)


def ask(hub, command, config, timeout=5):
    return hub.reply(send(hub, command, config), timeout)


def pump(hub, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        hub.read(min(0.2, max(0.01, end - time.monotonic())))


def new_hub(name, config, **kw):
    os.makedirs(os.path.join(WORK, name), exist_ok=True)
    return Hub(BIN, os.path.join(WORK, name), MANIFEST, config, **kw)


def start_pair(hub, host='127.0.0.1', port=None, timeout=8):
    if os.path.exists(hub.status_path):
        os.unlink(hub.status_path)
    msg = {'plugin_id': ID, 'hub_name': 'Harmony-NG Hub', 'command': 'pair', 'action': 'start_pair', 'host': host, 'timeout_s': 6}
    if port:
        msg['port'] = port
    hub.send_raw(json.dumps(msg, separators=(',', ':')).encode())
    return wait_for(lambda: os.path.exists(hub.status_path) and json.load(open(hub.status_path)), timeout)


def stop(hub):
    hub.stop()
    for a in hub.wrong_answers():
        check('a datagram the Hub can use: %s' % a, False)


def on(fake):
    fake.power = ON
    fake.t_end = 0


def set_power(fake, power, seconds=60):
    fake.power = power
    fake.t_end = time.monotonic() + seconds


def packets(sock):
    n = 0
    while True:
        try:
            sock.recvfrom(256)
            n += 1
        except (socket.timeout, BlockingIOError):
            return n


def cpu_seconds(pid):
    fields = open('/proc/%d/stat' % pid).read().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


def wirelog(fake):
    """Every command the projector received"""
    return list(fake.all)


def assert_every_ok_reached_wire(label, fake, replies_and_commands):
    """A command that was answered ok is on the wire (the fake's log) with the code the plugin owes the projector"""
    for name, reply, wire in replies_and_commands:
        check('%s: %s answered ok reached the wire as %s' % (label, name, wire), reply and reply['ok'] is True and wire in wirelog(fake))


sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(('127.0.0.1', WOL_PORT))
sock.settimeout(0.2)

# ------------------------------------------------------------------------------------------------------------ names of the times
EP_H = os.path.join(HERE, 'ep.h') if os.path.exists(os.path.join(HERE, 'ep.h')) else os.path.join(ROOT, 'src', 'ep.h')
src = open(EP_H).read() if os.path.exists(EP_H) else ''
for name, ms in GUIDE_MS.items():
    check('%s is %d ms, the time of the ESC/VP21 guide, section 4.2' % (name, ms), ('#define %s %d' % (name, ms)) in src)
check('CONNECT_MS is 1200 ms', ('#define CONNECT_MS %d' % CONNECT_MS) in src)

# ------------------------------------------------------------------------------------------------------------ places and held commands
print('10: a Check leaves nothing behind that keeps the plugin awake')
inventory[:] = []
chk = FakeProjector()
on(chk)
hub = new_hub('q10c', cfg_of(chk))
st = start_pair(hub, port=chk.port)
check('10: the Check finds the projector (%s)' % (st and st['message']), st and st['ok'] is True and 'Found' in st['message'])
time.sleep(0.5)
t0 = cpu_seconds(hub.proc.pid)
time.sleep(1.5)
used = cpu_seconds(hub.proc.pid) - t0
check('10: CPU time in 1.5 s after a Check: %.2f s (at most 0.3)' % used, used <= 0.3)
stop(hub)

print('11: six projectors outside the Hub list, one after the other: the one used longest ago gives its place up')
six = [FakeProjector() for _ in range(6)]
inventory[:] = []
hub = new_hub('q11p', cfg_of(six[0]))
rs = [ask(hub, 'PowerOn', cfg_of(f)) for f in six]
check('11: all six are sent and ok (%s)' % [r and r.get('reason') for r in rs],
      all(r and r['ok'] is True and '%1POWR 1' in wirelog(f) for r, f in zip(rs, six)))
stop(hub)
escs = [FakeEsc() for _ in range(6)]
hub = new_hub('q11e', cfg_of(escs[0], 'escvpnet'))
for e in escs[:5]:
    ask(hub, 'AvMuteOn', cfg_of(e, 'escvpnet'))
ask(hub, 'AvMuteOn', cfg_of(escs[0], 'escvpnet'))
ask(hub, 'AvMuteOn', cfg_of(escs[5], 'escvpnet'))
before = [e.connections for e in escs]
ask(hub, 'AvMuteOn', cfg_of(escs[0], 'escvpnet'))
ask(hub, 'AvMuteOn', cfg_of(escs[1], 'escvpnet'))
after = [e.connections for e in escs]
check('11: the sixth took the place of the second, not of the first that was used last', after[0] == before[0] and after[1] == before[1] + 1)
stop(hub)

print('11: five projectors with a command open: a sixth is refused and none of the five is lost')
stalls = [FakeProjector() for _ in range(5)]
for f in stalls:
    f.close()
extra = FakeProjector()
hub = new_hub('q11s', cfg_of(extra, mac=MAC))
ids = [send(hub, 'PowerOn', cfg_of(f, mac=MAC)) for f in stalls]
time.sleep(0.8)
r = ask(hub, 'PowerOn', cfg_of(extra), timeout=3)
check('11: the sixth is refused, "too many projectors" (%s)' % (r and r.get('reason')), r and r['ok'] is False and 'too many' in r.get('reason', ''))
stop(hub)

print('11: five projectors with an input held: a sixth is refused and the held inputs are set')
warm = [FakeProjector(warm_s=4.0) for _ in range(5)]
for f in warm:
    f.strict_warm = True
hub = new_hub('q11w', cfg_of(extra))
for f in warm:
    ask(hub, 'PowerOn', cfg_of(f))
check('11: an input during the warm-up is held (ok)', all(ask(hub, 'InputHdmi2', cfg_of(f))['ok'] is True for f in warm))
r = ask(hub, 'PowerOn', cfg_of(extra), timeout=3)
check('11: the sixth is refused while five inputs are held (%s)' % (r and r.get('reason')), r and r['ok'] is False and 'too many' in r.get('reason', ''))
check('11: every held input is set when the projector is on', wait_for(lambda: all(f.input == '33' for f in warm), 14))
stop(hub)

print('12: a PowerOn held for the cool-down, the projector closes its network: the PowerOn goes out with the magic packet')
cp = FakeProjector(cool_s=30)
on(cp)
inventory[:] = []
hub = new_hub('q12h', cfg_of(cp, mac=MAC))
ask(hub, 'PowerOff', cfg_of(cp, mac=MAC))
r = ask(hub, 'PowerOn', cfg_of(cp, mac=MAC))
check('12: the PowerOn during the cool-down is held (ok)', r and r['ok'] is True)
packets(sock)
cp.down = True
check('12: the projector is unreachable: the held PowerOn is released with the magic packet within 5 s', wait_for(lambda: packets(sock) > 0, 5))
stop(hub)

print('5: a PowerOff cancels a PowerOn that is held, and the log says so')
hp = FakeProjector(cool_s=30)
on(hp)
hub = new_hub('q5h', cfg_of(hp))
ask(hub, 'PowerOff', cfg_of(hp))
check('5: the PowerOn during the cool-down is held', ask(hub, 'PowerOn', cfg_of(hp))['ok'] is True)
check('5: the PowerOff is ok', ask(hub, 'PowerOff', cfg_of(hp))['ok'] is True)
pump(hub, 0.5)
check('5: the log says that the power on was dropped', 'power on dropped' in open(hub.log_path, errors='replace').read())
stop(hub)

print('Check: a projector that is being woken is not "Found"')
gone = FakeProjector()
gone.close()
hub = new_hub('q19', cfg_of(gone, mac=MAC))
a = send(hub, 'PowerOn', cfg_of(gone, mac=MAC))
time.sleep(0.8)
st = start_pair(hub, port=gone.port)
check('a Check of a projector that the plugin is waking does not claim Found (%s)' % (st and st['message']),
      st and st['ok'] is False and 'starting' in st['message'] and 'Found' not in st['message'])
hub.reply(a, 1)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 1
print('1: PowerOn after a normal power off: the projector closed its network, the last state the plugin saw is old')
for label, state in (('cooling down', COOL), ('on, switched off with its own remote', ON)):
    p = FakeProjector(warm_s=0.6, cool_s=30)
    on(p)
    inventory[:] = [device('11', cfg_of(p, mac=MAC))]
    hub = new_hub('q1', cfg_of(p, mac=MAC))
    wait_state(hub, '11', available=True, power='on')
    if state == COOL:
        set_power(p, COOL, 30)
        wait_state(hub, '11', power='off', timeout=5)
    p.down = True
    s = wait_state(hub, '11', available=False, timeout=8)
    check('1: the network is closed, the projector is unavailable (%s)' % label, s and s['available'] is False)
    packets(sock)
    a = send(hub, 'PowerOn', cfg_of(p, mac=MAC))
    got = wait_for(lambda: packets(sock) > 0, 3)
    check('1: last state "%s": PowerOn sends the magic packet' % label, got)
    p.power = OFF
    p.down = False
    ra = hub.reply(a, 8)
    check('1: and the projector gets its PowerOn when its network is back (%s)' % ra, ra and ra['ok'] is True and '%1POWR 1' in wirelog(p))
    stop(hub)
print('1: the state of a device that is not polled is not trusted')
p = FakeProjector()
on(p)
inventory[:] = []
hub = new_hub('q1c', cfg_of(p, mac=MAC))
check('the device is on', ask(hub, 'AvMuteOn', cfg_of(p, mac=MAC))['ok'] is True)
time.sleep(4.5)
p.down = True
p.power = OFF
packets(sock)
a = send(hub, 'PowerOn', cfg_of(p, mac=MAC))
check('1: PowerOn of a device that is not polled any more, last state on: the magic packet goes out', wait_for(lambda: packets(sock) > 0, 3))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 2
print('2: PowerOn right after PowerOff, an input and a PowerToggle behind it')
p = FakeProjector(warm_s=1.0, cool_s=1.0)
p.strict_warm = True
p.set_delay = 0.3
inventory[:] = [device('21', cfg_of(p))]
hub = new_hub('q2', cfg_of(p))
wait_state(hub, '21', available=True)
for gap in (0.0, 0.1, 1.0):
    on(p)
    p.input = '32'
    wait_state(hub, '21', power='on', timeout=4)
    time.sleep(0.8)
    a = send(hub, 'PowerOff', cfg_of(p))
    time.sleep(gap)
    b = send(hub, 'PowerOn', cfg_of(p))
    ra, rb = hub.reply(a, 4), hub.reply(b, 4)
    check('2: PowerOn %.1f s after PowerOff: both ok (%s)' % (gap, rb), ra and ra['ok'] is True and rb and rb['ok'] is True)
    check('2: %.1f s: the projector ends on' % gap, wait_for(lambda: p.power in (ON, WARM) and p.all.count('%1POWR 1') >= 1, 9))
    p.all[:] = []
on(p)
wait_state(hub, '21', power='on', timeout=4)
time.sleep(0.8)
p.input = '32'
a, b, c = send(hub, 'PowerOff', cfg_of(p)), send(hub, 'PowerOn', cfg_of(p)), send(hub, 'InputHdmi2', cfg_of(p))
check('2: PowerOff, PowerOn and an input at once: all three ok', all((lambda r: r and r['ok'] is True)(hub.reply(x, 5)) for x in (a, b, c)))
check('2: the projector ends on HDMI 2', wait_for(lambda: p.power == ON and p.input == '33', 10))
on(p)
wait_state(hub, '21', power='on', timeout=4)
time.sleep(0.8)
a, b = send(hub, 'PowerOff', cfg_of(p)), send(hub, 'PowerToggle', cfg_of(p))
hub.reply(a, 4), hub.reply(b, 4)
check('2: PowerToggle right after PowerOff is judged when it is sent: the projector ends on', wait_for(lambda: p.power in (ON, WARM), 9))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 3
print('3: four projectors without "State source: Plugin", and a Check beside them')
four = [FakeProjector() for _ in range(4)]
inventory[:] = []
hub = new_hub('q3', cfg_of(four[0]))
for rnd in (1, 2):
    for i, f in enumerate(four):
        f.all[:] = []
        r = ask(hub, 'PowerOn', cfg_of(f))
        check('3: round %d, device %d of 4: sent and ok (%s)' % (rnd, i + 1, r and r.get('reason')), r and r['ok'] is True and '%1POWR 1' in wirelog(f))
fifth = FakeProjector()
st = start_pair(hub, port=fifth.port)
check('3: a Check beside the four works (%s)' % (st and st['message']), st and st['ok'] is True and 'Found' in st['message'])
stop(hub)
silent = [FakeProjector(mode='stall') for _ in range(2)]
fast, refusing = FakeProjector(), FakeProjector(mode='erra')
inventory[:] = []
hub = new_hub('q3p', cfg_of(fast))
ids = [send(hub, 'PowerOn', cfg_of(f)) for f in silent + [fast, refusing]]
st = start_pair(hub, port=fifth.port)
check('3: a Check while four commands are open is not busy (%s)' % (st and st['message']), st and 'busy' not in st['message'])
rs = [hub.reply(i, 12) for i in ids]
check('3: four devices at once, two silent: none is refused with "too many projectors" (%s)' % [r and r.get('reason') for r in rs],
      all(r is not None and 'too many' not in r.get('reason', '') for r in rs))
check('3: the fast one is sent and ok', rs[2] and rs[2]['ok'] is True and '%1POWR 1' in wirelog(fast))
stop(hub)
busy = [FakeProjector(cool_s=30) for _ in range(6)]
for f in busy:
    on(f)
hub = new_hub('q3b', cfg_of(busy[0]))
for f in busy[:5]:
    ask(hub, 'PowerOff', cfg_of(f))
    check('3: PowerOn during the cool-down is held (ok, nothing sent)', ask(hub, 'PowerOn', cfg_of(f))['ok'] is True)
r = ask(hub, 'PowerOn', cfg_of(busy[5]))
check('3: all five places hold a waiting command: a sixth device is refused, "too many projectors" (%s)' % (r and r.get('reason')),
      r and r['ok'] is False and 'too many' in r.get('reason', ''))
st = start_pair(hub, port=fifth.port)
check('3: and a Check says the plugin is busy (%s)' % (st and st['message']), st and st['ok'] is False and 'busy' in st['message'])
stop(hub)
one = FakeProjector()
inventory[:] = [device('31', cfg_of(one))]
hub = new_hub('q3c', cfg_of(one))
wait_state(hub, '31', available=True)
ups = [FakeProjector() for _ in range(3)]
check('3: with one device in the Hub list, three commands for others in a row are all sent',
      all(ask(hub, 'PowerOn', cfg_of(f))['ok'] is True and '%1POWR 1' in wirelog(f) for f in ups))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 4
print('4: ESC/VP.net, chunk mode: every reply byte by byte, the ":" 50 ms after the line')
esc = FakeEsc(port=19629)
esc.chunk = True
esc.delay = {'PWR ON': 2.0}
hub = new_hub('q4', cfg_of(esc, 'auto', port=0))
t0 = time.monotonic()
ra = ask(hub, 'PowerOn', cfg_of(esc, 'auto', port=0), timeout=8)
dt = time.monotonic() - t0
check('4: the first command of an auto projector, PWR ON that needs 2 s: ok only after it (%.2f s)' % dt, ra and ra['ok'] is True and dt >= 1.9)
check('4: no question went out while PWR ON was open', esc.overlap == 0)
stop(hub)
esc.close()
esc2 = FakeEsc()
esc2.chunk = True
on(esc2)
esc2.delay = {'MUTE ON': 0.2, 'MUTE OFF': 1.2}
c2 = cfg_of(esc2, 'escvpnet')
hub = new_hub('q4b', c2)
r = ask(hub, 'InputVideo', c2)
check('4: InputVideo has no code on this projector? it is refused or sent, answered at the ":" of its own reply', r is not None)
a = send(hub, 'AvMuteOn', c2)
b = send(hub, 'AvMuteOff', c2)
ra = hub.reply(a, 5)
t1 = time.monotonic()
rb = hub.reply(b, 5)
t2 = time.monotonic()
check('4: a set is done at its ":": AvMuteOff (1.2 s) is not answered by the stray ":" of AvMuteOn (%.2f s after)' % (t2 - t1),
      ra and ra['ok'] is True and rb and rb['ok'] is True and t2 - t1 >= 0.9)
esc2.delay = {}
esc2.source = '30'
r1 = ask(hub, 'InputHdmi2', c2)
r2 = ask(hub, 'AvMuteOn', c2)
check('4: an input and an AvMute right after each other are both answered for themselves', r1 and r1['ok'] is True and r2 and r2['ok'] is True and esc2.mute == 'ON')
esc2.sources = {'A0'}
esc2.delay = {'MUTE OFF': 1.0}
a = send(hub, 'InputHdmi1', c2)
b = send(hub, 'AvMuteOff', c2)
ra = hub.reply(a, 5)
t1 = time.monotonic()
rb = hub.reply(b, 5)
t2 = time.monotonic()
check('4: an input the projector refuses (ERR) and an AvMute behind it: the ":" of the ERR is not the answer of the AvMute (%.2f s, %s)' %
      (t2 - t1, ra and ra.get('reason')), ra and ra['ok'] is False and rb and rb['ok'] is True and t2 - t1 >= 0.8)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 5
print('5: PowerOff during the wake stops the PowerOn')
sleeper = FakeProjector()
sleeper.down = True
hub = new_hub('q5', cfg_of(sleeper, mac=MAC))
packets(sock)
a = send(hub, 'PowerOn', cfg_of(sleeper, mac=MAC))
time.sleep(3.0)
b = send(hub, 'PowerOff', cfg_of(sleeper, mac=MAC))
time.sleep(2.0)
sleeper.down = False
rb = hub.reply(b, 6)
ra = hub.reply(a, 3)
pump(hub, 1.0)
check('5: the PowerOff is answered (%s)' % rb, rb is not None)
check('5: the projector, on the network 5 s after the PowerOn, never gets the PowerOn (%s)' % wirelog(sleeper), '%1POWR 1' not in wirelog(sleeper) and sleeper.power == OFF)
check('5: the log says that the power on was dropped', 'power on dropped' in open(hub.log_path, errors='replace').read())
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 6
print('5: PowerOff while a PowerOn is open: the PowerOn is not taken back, the PowerOff follows it')
e5 = FakeEsc()
e5.delay = {'PWR ON': 3.0}
c5 = cfg_of(e5, 'escvpnet')
inventory[:] = []
hub = new_hub('q5b', c5)
a = send(hub, 'PowerOn', c5)
time.sleep(1.0)
b = send(hub, 'PowerOff', c5)
ra, rb = hub.reply(a, 6), hub.reply(b, 6)
check('5: the open PowerOn is answered ok, then the PowerOff is sent (%s %s)' % (ra, wirelog(e5)), ra and ra['ok'] is True and rb is not None
      and [c for c in wirelog(e5) if c.startswith('PWR ')] == ['PWR ON', 'PWR OFF'])
stop(hub)
print('1: a PowerOn for a projector that is read now and then is not preceded by a magic packet')
p = FakeProjector()
on(p)
inventory[:] = [device('15', cfg_of(p, mac=MAC))]
hub = new_hub('q1d', cfg_of(p, mac=MAC))
wait_state(hub, '15', available=True, power='on')
pump(hub, 1.0)
packets(sock)
r = ask(hub, 'PowerOn', cfg_of(p, mac=MAC))
check('1: PowerOn of a projector that is on and polled: sent, no magic packet (%s)' % r, r and r['ok'] is True and '%1POWR 1' in wirelog(p) and packets(sock) == 0)
stop(hub)

print('6: an input without a code on the protocol that was found, during the warm-up')
w = FakeProjector(warm_s=3.0)
w.strict_warm = True
inventory[:] = [device('61', cfg_of(w, 'auto'))]
hub = new_hub('q6', cfg_of(w, 'auto'))
wait_state(hub, '61', available=True)
a = send(hub, 'PowerOn', cfg_of(w, 'auto'))
b = send(hub, 'InputSVideo', cfg_of(w, 'auto'))
ra, rb = hub.reply(a, 4), hub.reply(b, 4)
check('6: PowerOn ok', ra and ra['ok'] is True)
check('6: InputSVideo during the warm-up of a PJLink projector: refused at once, as it is when the projector is on (%s)' % rb,
      rb and rb['ok'] is False and 'not available' in rb.get('reason', ''))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 7
print('7: Raw: over ESC/VP.net waits as long as the verb needs')
e7 = FakeEsc()
on(e7)
e7.delay = {'SOURCE A0': 4.0, 'PWR OFF': 4.0}
c7 = cfg_of(e7, 'escvpnet')
hub = new_hub('q7', c7)
t0 = time.monotonic()
r = ask(hub, 'Raw:SOURCE A0', c7, timeout=8)
check('7: Raw:SOURCE A0 that needs 4 s (ESC_SOURCE_MS 5 s) is answered ok (%.1f s)' % (time.monotonic() - t0), r and r['ok'] is True and 'SOURCE A0' in wirelog(e7))
t0 = time.monotonic()
r = ask(hub, 'PowerOff', c7, timeout=8)
check('9: PWR OFF that needs 4 s (ESC_PWR_OFF_MS 10 s, not the 3 s of ESC_OTHER_MS) is answered ok (%.1f s)' % (time.monotonic() - t0),
      r and r['ok'] is True and time.monotonic() - t0 >= 3.8)
e7.delay = {'PWR ON': 5.0}
on(e7)
set_power(e7, OFF, 0)
t0 = time.monotonic()
r = ask(hub, 'Raw:PWR ON', c7, timeout=9)
check('7: Raw:PWR ON that needs 5 s (ESC_PWR_ON_MS 40 s) is answered ok (%.1f s)' % (time.monotonic() - t0), r and r['ok'] is True)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ 9
print('9: the six rules without a test')
sl = FakeProjector()
sl.down = True
hub = new_hub('q9a', cfg_of(sl, 'auto', mac=MAC))
a = send(hub, 'PowerOn', cfg_of(sl, 'auto', mac=MAC))
time.sleep(2.0)
sl.down = False
ra = hub.reply(a, 8)
check('9: a wake with the protocol auto: the PowerOn is sent when the network is back (%s %s)' % (ra, wirelog(sl)), ra and ra['ok'] is True and '%1POWR 1' in wirelog(sl))
stop(hub)
dead = FakeProjector()
dead.down = True
hub = new_hub('q9b', cfg_of(dead, mac=MAC))
a = send(hub, 'PowerOn', cfg_of(dead, mac=MAC))
check('9: a PowerOn that never gets an answer: no reply, no claim', hub.reply(a, 8) is None)
t0 = time.monotonic()
r = ask(hub, 'AvMuteOn', cfg_of(dead, mac=MAC), timeout=6)
check('9: after the wake ended (30 s in the real build), the next command is answered at once (%s, %.1f s)' % (r, time.monotonic() - t0), r is not None and r['ok'] is False)
stop(hub)
print('9: a poll that looks for the protocol fails: it fails only the command that waited for it, the next command tries for itself')
st9 = FakeProjector(mode='stall')
inventory[:] = []
hub = new_hub('q9e', cfg_of(st9, 'auto'))
a = send(hub, 'PowerOn', cfg_of(st9, 'auto'))
time.sleep(0.5)
b = send(hub, 'PowerOff', cfg_of(st9, 'auto'))
ra = hub.reply(a, 3)
time.sleep(0.3)
st9.mode = 'ok'
rb = hub.reply(b, 12)
check('9: the PowerOn that a PowerOff took back is answered ok (%s)' % ra, ra and ra['ok'] is True)
check('9: the PowerOff is not failed with the error of the poll that came before it: it tries for itself and is sent (%s %s)' % (rb, wirelog(st9)),
      rb and rb['ok'] is True and '%1POWR 0' in wirelog(st9))
stop(hub)
known = FakeProjector(password='secret')
inventory[:] = [device('91', cfg_of(known, password='secret'))]
hub = new_hub('q9c', cfg_of(known, password='secret'))
wait_state(hub, '91', available=True)
st = start_pair(hub)
check('9: a Check without a port for a device that has one uses it, with its password (%s)' % (st and st['message']), st and st['ok'] is True and 'Found' in st['message'])
stop(hub)
refusing = FakeEsc()
refusing.refuse_set = True
refusing.chunk = False
inventory[:] = []
hub = new_hub('q9d', cfg_of(refusing, 'escvpnet', mac=MAC))
r = ask(hub, 'PowerOn', cfg_of(refusing, 'escvpnet', mac=MAC))
check('9: PowerOn refused by the projector: ok false (%s)' % r, r and r['ok'] is False)
packets(sock)
a = send(hub, 'PowerOn', cfg_of(refusing, 'escvpnet', mac=MAC))
check('9: the power state came back to what it was before (off): the next PowerOn sends the magic packet', wait_for(lambda: packets(sock) > 0, 2))
hub.reply(a, 3)
stop(hub)

# ------------------------------------------------------------------------------------------------------------ smaller points
print('smaller points: AvMuteToggle asks first, a Check while PWR ON is open, HDBaseT over ESC/VP21')
m = FakeProjector()
on(m)
m.avmt = '31'
inventory[:] = []
hub = new_hub('q10', cfg_of(m))
r = ask(hub, 'AvMuteToggle', cfg_of(m))
check('AvMuteToggle of a muted projector on a device that is not polled, just after the start: mute off, after asking (%s)' % wirelog(m),
      r and r['ok'] is True and m.avmt == '30' and '%1AVMT ?' in wirelog(m))
stop(hub)
e = FakeEsc()
e.delay = {'PWR ON': 8.0}
c = cfg_of(e, 'escvpnet')
inventory[:] = []
hub = new_hub('q11', c)
a = send(hub, 'PowerOn', c)
time.sleep(1.0)
t0 = time.monotonic()
st = start_pair(hub, port=e.port, timeout=7)
dt = time.monotonic() - t0
check('a Check while PWR ON is open is answered within 2 s, not after the ":" (%.1f s, %s)' % (dt, st and st['message']), st and dt <= 2.0)
check('and says that the projector is starting: not a bare "Found" (%s)' % (st and st['message']), st and st['ok'] is True and 'starting' in st['message'])
hub.reply(a, 10)
stop(hub)
h = FakeEsc()
on(h)
ch = cfg_of(h, 'escvpnet')
hub = new_hub('q12', ch)
r = ask(hub, 'InputHdbaset', ch)
check('HDBaseT over ESC/VP21 is SOURCE 80 (%s)' % (r and r.get('reason')), r and r['ok'] is True and 'SOURCE 80' in wirelog(h))
stop(hub)

# ------------------------------------------------------------------------------------------------------------ CONNECT_MS
print('CONNECT_MS: a projector that does not accept the connection')
hole = socket.socket()
hole.bind(('127.0.0.1', 0))
hole.listen(0)
jam = []
for _ in range(4):
    s = socket.socket()
    s.setblocking(False)
    try:
        s.connect(hole.getsockname())
    except OSError:
        pass
    jam.append(s)


class Hole:
    port = hole.getsockname()[1]


inventory[:] = []
hub = new_hub('q13', cfg_of(Hole))
t0 = time.monotonic()
r = ask(hub, 'AvMuteOn', cfg_of(Hole), timeout=9)
dt = time.monotonic() - t0
check('a full backlog: the connection is given up after CONNECT_MS (1.2 s), the reply comes (%.1f s)' % dt, r is not None and r['ok'] is False and dt < 5)
stop(hub)

print('EXCHANGE_MS: a projector that accepts the connection and then says nothing')
mute9 = FakeProjector(mode='stall')
inventory[:] = []
hub = new_hub('q14', cfg_of(mute9))
t0 = time.monotonic()
r = ask(hub, 'AvMuteOn', cfg_of(mute9), timeout=9)
dt = time.monotonic() - t0
check('a silent projector: the plugin gives up after EXCHANGE_MS (1.5 s) and answers (%.1f s)' % dt, r is not None and r['ok'] is False and 1.2 <= dt < 5)
stop(hub)
src_ok = ('#define EXCHANGE_MS 1500' in src)
check('EXCHANGE_MS is 1500 ms', src_ok)

print('14: a command during a Check does not end it: the Check answers, then the command runs')
slow = FakeProjector()
on(slow)
inventory[:] = [device('1', cfg_of(slow))]
hub = new_hub('q14', cfg_of(slow))
wait_state(hub, '1', power='on')
slow.delay = 0.3
if os.path.exists(hub.status_path):
    os.unlink(hub.status_path)
hub.send_raw(json.dumps({'plugin_id': ID, 'command': 'pair', 'action': 'start_pair', 'host': '127.0.0.1', 'port': slow.port,
                         'timeout_s': 6}, separators=(',', ':')).encode())
pump(hub, 0.4)
r = ask(hub, 'AvMuteOff', cfg_of(slow), 8)
st = wait_for(lambda: os.path.exists(hub.status_path) and json.load(open(hub.status_path)), 6)
check('14: the Check answers (%s)' % (st and st['message']), st and st['ok'] is True and 'Found' in st['message'])
check('14: the command sent during the Check is done', r and r['ok'] is True)
stop(hub)
slow.close()

# ------------------------------------------------------------------------------------------------------------ the matrix
print('the matrix: a command at the front of the queue, in the state the projector is in')


def cell(state, command, ok, wire, label=None):
    """state: off, warming, on, cooling. wire: the commands the projector must have received (a list, in order) within 1.5 s"""
    p = FakeProjector(warm_s=60, cool_s=60)
    p.strict_warm = True
    p.avmt = '30'
    inventory[:] = [device('81', cfg_of(p))]
    hub = new_hub('mx', cfg_of(p))
    wait_state(hub, '81', available=True)
    if state == 'on':
        on(p)
    elif state == 'warming':
        set_power(p, WARM)
    elif state == 'cooling':
        set_power(p, COOL)
    elif state == 'off':
        p.power = OFF
    wait_state(hub, '81', timeout=3, power='on' if state in ('on', 'warming') else 'off')
    time.sleep(0.8)
    p.all[:] = []
    r = ask(hub, command, cfg_of(p), timeout=4)
    time.sleep(1.0)
    sent = [c for c in wirelog(p) if not c.endswith('?')]
    check('matrix: %s, %s: ok %s, wire %s (got %s, %s)' % (state, command, ok, wire, r and r['ok'], sent), r and r['ok'] is ok and sent == wire)
    stop(hub)


cell('off', 'PowerOn', True, ['%1POWR 1'])
cell('off', 'PowerOff', True, ['%1POWR 0'])
cell('off', 'InputHdmi2', False, ['%1INPT 33'])
cell('off', 'AvMuteOn', False, ['%1AVMT 31'])
cell('off', 'PowerToggle', True, ['%1POWR 1'])
cell('warming', 'PowerOn', True, ['%1POWR 1'])
cell('warming', 'PowerOff', False, ['%1POWR 0'])
cell('warming', 'InputHdmi2', True, [])
cell('warming', 'AvMuteOn', False, ['%1AVMT 31'])
cell('on', 'PowerOn', True, ['%1POWR 1'])
cell('on', 'PowerOff', True, ['%1POWR 0'])
cell('on', 'InputHdmi2', True, ['%1INPT 33'])
cell('on', 'AvMuteOn', True, ['%1AVMT 31'])
cell('on', 'PowerToggle', True, ['%1POWR 0'])
cell('on', 'AvMuteToggle', True, ['%1AVMT 31'])
cell('cooling', 'PowerOn', True, [])
cell('cooling', 'PowerOff', True, ['%1POWR 0'])
cell('cooling', 'InputHdmi2', False, ['%1INPT 33'])
cell('cooling', 'AvMuteOn', False, ['%1AVMT 31'])
cell('cooling', 'PowerToggle', True, [])

sock.close()
if failures:
    print('[-] %d check(s) failed' % len(failures))
    sys.exit(1)
print('[+] epson-projector round 2 checks passed')
