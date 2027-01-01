#!/usr/bin/env python3
"""lg-webos: does PowerOn put a magic packet on the wire? The Hub and the TV are two network namespaces with a
cable between them, so the MAC is learned over real ARP, a TV that leaves the network does so without a word, and
the frames that arrive at the TV's network card are what counts, not the plugin's log. Build it without -D: the
plugin then has its own waits. What a real TV does with the packet is not tested here.
XFAIL: a known defect, the test does not fail on it. Needs unshare, nsenter and ip, and Python 3.12.
PART=restart, boot, stale, halfway, settings, overlap, sleep_arp, sleep_refused, sleep_silent, sleep_other, standby_open,
booting, or gone_<PowerOn or PowerToggle>_<1, 8 or 25>. Usage: test_wake.py <binary> <work dir>"""
import http.server, json, os, signal, socket, subprocess, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))

if 'WAKE_NS' not in os.environ:
    if subprocess.run(['unshare', '-rn', 'ip', 'link', 'set', 'lo', 'up'], capture_output=True).returncode:
        print('SKIP: no network namespaces here')
        sys.exit(0)
    os.environ['WAKE_NS'] = '1'
    os.execvp('unshare', ['unshare', '-rn', sys.executable, '-u'] + sys.argv)

import fake_ws  # noqa: E402
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK, PART = sys.argv[1], sys.argv[2], os.environ.get('PART', 'restart')
KEY, TV_IP, MAC = 'c0ffee-key-1234', '10.9.9.2', '02:00:00:00:00:02'
os.makedirs(WORK + '/data', exist_ok=True)


def sh(cmd):
    subprocess.run(cmd, shell=True, check=True)


holder = subprocess.Popen(['unshare', '-n', 'sleep', '200'])
own = os.stat('/proc/self/ns/net').st_ino
wait_for(lambda: os.stat('/proc/%d/ns/net' % holder.pid).st_ino != own)
sh('ip link set lo up && ip link add hub0 type veth peer name tv0 address %s && ip link set tv0 netns %d && ip addr add 10.9.9.1/24 dev hub0 '
   '&& ip link set hub0 up && ip route add default dev hub0' % (MAC, holder.pid))


def tv_sh(cmd):
    sh('nsenter -t %d -n sh -c "%s"' % (holder.pid, cmd))


tv_sh('ip link set lo up; ip link set tv0 up; ip addr add %s/24 dev tv0' % TV_IP)


def in_tv(fn):
    """fn() with the TV's network: a socket made there stays there"""
    out = []

    def run():
        with open('/proc/%d/ns/net' % holder.pid) as f:
            os.setns(f.fileno(), os.CLONE_NEWNET)
        out.append(fn())
    t = threading.Thread(target=run)
    t.start()
    t.join()
    return out[0]


frames = []  # (time, Ethernet destination, MAC in the magic packet) at the TV's network card


def sniff(s):
    while True:
        try:
            d = s.recv(2048)
        except OSError:  # told once when the card goes down; it goes on when it is up again
            continue
        i = d.find(b'\xff' * 6, 14)
        if i >= 0 and d[i + 6:i + 12] * 16 == d[i + 6:i + 102]:
            frames.append((time.monotonic(), d[:6].hex(':'), d[i + 6:i + 12].hex(':')))


def packet_socket():
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    s.bind(('tv0', 0))
    return s


threading.Thread(target=sniff, args=(in_tv(packet_socket),), daemon=True).start()


class TV(fake_ws.FakeWsServer):
    def __init__(self):
        self.on_open = self.on_binary = None
        self.on_text, self.conns, self.answer_pings = self.text, [], True
        self.ctx = fake_ws.ssl.SSLContext(fake_ws.ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(*fake_ws.make_cert(WORK))
        self.state, self.uris, self.subs = 'Active', [], []

    def listen(self, accept=True):
        self.srv = in_tv(lambda: socket.create_server((TV_IP, 3001)))
        if accept:
            threading.Thread(target=self._accept, daemon=True).start()

    def text(self, c, text):
        m = json.loads(text)
        say = lambda payload, kind='response': c.send({'type': kind, 'id': m['id'], 'payload': payload})
        if m['type'] == 'register':
            return say({'client-key': KEY}, 'registered')
        self.uris.append(m['uri'].split('/')[-1])
        if m['uri'].endswith('getPowerState'):
            if m['type'] == 'subscribe':
                self.subs.append((c, m['id']))
            if self.state:  # None: no answer
                say({'returnValue': True, 'state': self.state})
        else:
            say({'returnValue': True})

    def say(self, state):
        self.state = state
        c, i = self.subs[-1]
        c.send({'type': 'response', 'id': i, 'payload': {'returnValue': True, 'state': state}})

    def leave(self):
        """Off the network without a word: nothing is closed, nothing answers. The card still gets the frames"""
        tv_sh('ip addr flush dev tv0')
        try:
            self.srv.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.srv.close()

    def back(self):
        tv_sh('ip addr add %s/24 dev tv0' % TV_IP)
        self.listen()


class Hub(http.server.BaseHTTPRequestHandler):
    mode = 'ok'  # ok, error, hang

    def do_GET(self):
        if Hub.mode == 'hang':
            time.sleep(20)
        body = json.dumps({'devices': [{'id': '1', 'plugin': 'lg-webos', 'stateSource': 'plugin', 'config': {'host': TV_IP}}]}).encode()
        self.send_response(200 if Hub.mode == 'ok' else 500)
        self.end_headers()
        try:
            self.wfile.write(body if Hub.mode == 'ok' else b'')
        except OSError:  # the plugin does not wait for it any more
            pass

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', 8089), Hub).serve_forever, daemon=True).start()
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(WORK + '/hub.sock')
reports = []


def hub_read():
    while True:
        m = json.loads(hub.recv(8192))
        reports.extend((time.monotonic(), s['power']) for s in m.get('states', []))


threading.Thread(target=hub_read, daemon=True).start()


def start():
    return Plugin(BIN, WORK, 'lg-webos', {'HARMONY_HUB_SOCKET': WORK + '/hub.sock', 'HARMONY_EVENTS': 'config_changed'})


def now(power, timeout, since=0.0):
    return wait_for(lambda: [x for t, x in reports if t > since][-1:] == [power], timeout)


def wake(p, seconds=9, cmd='PowerOn', **cfg):
    """The magic packets after a command: (how many, seconds to the first, the MACs)"""
    t = time.monotonic()
    p.send(cmd, config=dict({'host': TV_IP}, **cfg))
    wait_for(lambda: [f for f in frames if f[0] > t], seconds)
    time.sleep(0.3)
    got = [f for f in frames if f[0] > t]
    print('       %s: %d packets%s' % (cmd, len(got), ', the first after %.1f s, to %s for %s' % (
        got[0][0] - t, got[0][1], got[0][2]) if got else ' in %d s' % seconds))
    return len(got), got[0][0] - t if got else None, {f[2] for f in got}


def woken(w, within=9.0):
    return w[0] == 3 and w[1] <= within and w[2] == {MAC}


def xfail(name, cond):
    print(('  XPASS ' if cond else '  XFAIL ') + name)


tv = TV()
with open(WORK + '/data/key-' + TV_IP, 'w') as f:
    f.write(KEY)
MACFILE = WORK + '/data/mac-' + TV_IP


def seen_on(p):
    tv.listen()
    check('on, and the MAC learned over ARP', now('on', 10) and wait_for(lambda: os.path.exists(MACFILE), 2)
          and open(MACFILE).read().strip().lower() == MAC)


def part_restart():
    p = start()
    seen_on(p)
    tv.say('Active Standby')
    check('off', now('off', 4))
    tv.leave()
    p.stop()
    t = time.monotonic()
    p = start()
    check('restarted, TV gone, PowerOn at once: magic packet', woken(wake(p)))
    time.sleep(1)
    check('again in the 30 s of doubt, nothing reported yet', not [1 for r in reports if r[0] > t] and woken(wake(p)))
    check('then unknown', now('unknown', 35, t))
    check('PowerOn while unknown: magic packet', woken(wake(p)))
    check('PowerToggle while unknown: magic packet', woken(wake(p, cmd='PowerToggle')))
    check('WakeOnLan while unknown: at once', woken(wake(p, cmd='WakeOnLan'), 0.5))
    tv.state = 'Active'
    tv.back()
    check('the TV comes up: on', now('on', 35))
    return p


def part_stale():
    p = start()
    seen_on(p)
    tv.say('Active Standby')
    check('off', now('off', 4))
    check('PowerOn in standby, still connected: magic packet', woken(wake(p)))
    tv.leave()
    time.sleep(1)
    check('the TV has just left without a word: PowerOn sends a magic packet', woken(wake(p)))
    time.sleep(35)
    check('no restart, gone for 45 s: still off', reports[-1][1] == 'off')
    check('and PowerOn: magic packet', woken(wake(p)))
    return p


def part_gone(cmd, delay):
    """The TV leaves the network, the command comes so many seconds later. For 20 s after its last message the
    connection is taken as good"""
    p = start()
    seen_on(p)
    tv.say('Active Standby')
    check('off', now('off', 4))
    tv.leave()
    time.sleep(delay)
    t = time.monotonic()
    check('%s %d s after the TV left: magic packet' % (cmd, delay), woken(wake(p, cmd=cmd)))
    check('found out by asking the TV' if delay < 20 else 'the connection was known to be dead',
          p.logged('does not tell its power state') == (delay < 20))
    time.sleep(10)
    check('one wake-up for one command', len([f for f in frames if f[0] > t]) == 3)
    got = [x for r, x in reports if r > t]
    check('a magic packet is not reported as on', got and set(got) == {'off'})
    tv.state = 'Active'
    tv.back()
    check('the TV comes up: on', now('on', 20))
    check('it was never told to turn off', 'turnOff' not in tv.uris)
    return p


for _cmd in ('PowerOn', 'PowerToggle'):
    for _s in (1, 8, 25):
        globals()['part_gone_%s_%d' % (_cmd, _s)] = lambda cmd=_cmd, s=_s: part_gone(cmd, s)


def part_halfway():
    tv.state = None
    tv.listen()
    t = time.monotonic()
    p = start()
    wait_for(lambda: tv.subs, 10)
    check('started; the TV registers, does not tell its power: PowerOn sends a magic packet', woken(wake(p)))
    time.sleep(3)
    check('PowerToggle the same', woken(wake(p, cmd='PowerToggle')))
    check('and the TV, which may be on, is not told to turn off', not {'turnOff', 'turnOnScreen'} & set(tv.uris))
    now('unknown', 35, t)
    check('its state: never anything but unknown', {x for r, x in reports} <= {'unknown'})
    tv.leave()
    for c in tv.open_conns():
        c.close()
    p.stop()
    tv_sh('ip addr add %s/24 dev tv0' % TV_IP)
    tv.listen(accept=False)
    p = start()
    time.sleep(1)
    check('the port opens, nothing answers there: magic packet, later', woken(wake(p, 20), 20))
    return p


def part_settings():
    p = start()
    seen_on(p)
    tv.leave()
    p.stop()
    for mode in ('error', 'hang'):
        Hub.mode = mode
        p = start()
        check('device list of the Hub: %s. Magic packet all the same' % mode, woken(wake(p)))
        p.stop()
    p = start()
    check('a wrong MAC in the settings goes before the learned one', wake(p, mac='02:00:00:00:00:99')[2] == {'02:00:00:00:00:99'})
    sh('ip route del default')
    check('the Hub has no default route: nothing sent, though the TV is in its own network', wake(p, 6)[0] == 0 and p.logged('not sent'))
    xfail('and the log does not blame the MAC', not p.logged('its MAC is not known'))
    sh('ip route add default dev hub0')
    check('the route is back: magic packet', woken(wake(p)))
    os.unlink(MACFILE)
    check('no MAC saved, but still in the ARP table: magic packet', woken(wake(p)))
    p.stop()
    sh('ip neigh flush dev hub0')  # as after a reboot of the Hub
    p = start()
    check('no MAC at all: nothing sent, and the log says so', wake(p, 7)[0] == 0 and p.logged('its MAC is not known'))
    return p


def part_overlap():
    """hub_daemon killed: the next one sends SIGTERM to the plugin it finds and starts a new one without waiting"""
    with open(MACFILE, 'w') as f:
        f.write(MAC)
    tv.srv = socket.socket()
    tv.leave()
    old = start()
    time.sleep(1)
    old.send('Home', config={'host': TV_IP})  # it waits for the TV, 4 s
    time.sleep(0.3)
    old.proc.send_signal(signal.SIGTERM)
    os.unlink(old.sock)
    t = time.monotonic()
    p = start()
    check('the new one listens', os.path.exists(p.sock))
    old.proc.wait(15)
    xfail('the old one is gone: the new one can still be reached', os.path.exists(p.sock))
    check('the new one runs on and reports', now('unknown', 35, t) and p.proc.poll() is None)
    return p


def part_boot():
    """The Hub reboots, the TV is off: the plugin runs before the Hub has a network"""
    with open(MACFILE, 'w') as f:
        f.write(MAC)
    tv.srv = socket.socket()
    tv.leave()
    sh('ip link set hub0 down; ip addr flush dev hub0')
    p = start()
    check('no network yet: nothing sent, and the log says so', wake(p, 3)[0] == 0 and p.logged('not sent'))
    t = time.monotonic()
    sh('ip link set hub0 up; ip addr add 10.9.9.1/24 dev hub0; ip route add default dev hub0')
    xfail('the network comes up: the PowerOn from before still wakes the TV', wait_for(lambda: [f for f in frames if f[0] > t], 15))
    check('PowerOn again: magic packet', woken(wake(p)))
    check('then unknown', now('unknown', 35))
    tv_sh('ip link set tv0 down')  # an address and a route, but no link: a fixed address before Wi-Fi is connected
    time.sleep(1.5)
    with open(p.log_path) as f:
        n = f.read().count('Wake-on-LAN sent')
    got = wake(p, 7)[0]
    with open(p.log_path) as f:
        said = f.read().count('Wake-on-LAN sent') > n
    print('       no link: %d packets arrived, the log says sent: %s' % (got, said))
    check('no link: nothing arrives', got == 0)
    xfail('and the log does not say that it was sent', not said)
    t = time.monotonic()
    tv_sh('ip link set tv0 up')
    xfail('the link comes up: that PowerOn still wakes the TV', wait_for(lambda: [f for f in frames if f[0] > t], 10))
    check('PowerOn again: magic packet', woken(wake(p)))
    return p


def arp_answers(mac):
    """The TV sleeps: its network card answers ARP for its address by itself, everything else is dropped"""
    def run(s):
        me = bytes.fromhex(mac.replace(':', ''))
        ip = socket.inet_aton(TV_IP)
        while True:
            d = s.recv(2048)
            if d[12:14] == b'\x08\x06' and d[20:22] == b'\0\1' and d[38:42] == ip:
                s.send(d[6:12] + me + d[12:20] + b'\0\2' + me + ip + d[22:32])
    threading.Thread(target=run, args=(in_tv(packet_socket),), daemon=True).start()


def asleep(p, seconds=60):
    """What is reported of a TV that was off when the plugin started"""
    if not now('off', seconds):
        print('       after %d s: %s' % (seconds, sorted({x for t, x in reports})))
    with open('/proc/net/arp') as f:
        print('       ARP table of the Hub: %s' % [l.split()[2:4] for l in f if l.startswith(TV_IP + ' ')])
    return [x for t, x in reports][-1:] == ['off']


def off_at_start(how):
    with open(MACFILE, 'w') as f:
        f.write(MAC.upper())
    if how != 'refused':
        tv_sh('ip addr flush dev tv0')
    if how == 'arp':
        arp_answers(MAC)
    if how == 'other':
        arp_answers('02:00:00:00:00:77')
    return start()


def part_sleep_arp():
    p = off_at_start('arp')
    check('the card of the sleeping TV answers ARP, its ports do not: unknown, never off', not asleep(p) and {x for t, x in reports} == {'unknown'})
    check('and PowerOn: magic packet', woken(wake(p)))
    return p


def part_sleep_refused():
    p = off_at_start('refused')
    check('the TV refuses the connection for a minute: unknown, never off', not asleep(p) and {x for t, x in reports} == {'unknown'})
    return p


def part_sleep_silent():
    p = off_at_start('silent')
    check('nothing answers at that address: unknown, never off', not asleep(p) and {x for t, x in reports} == {'unknown'})
    return p


def part_sleep_other():
    p = off_at_start('other')
    check('another device has the address now: unknown, never off', not asleep(p) and {x for t, x in reports} == {'unknown'})
    return p


def part_standby_open():
    """Active Standby, as the G4 says it just before it sleeps"""
    tv.state = 'Active Standby'
    tv.listen()
    p = off_at_start('refused')
    check('the TV takes the connection in standby: off', now('off', 10) and {x for t, x in reports} == {'off'})
    return p


def part_booting():
    p = off_at_start('refused')
    time.sleep(12)
    tv.listen()
    check('a TV that is starting, its port opens after 12 s: on, never off', now('on', 40) and 'off' not in {x for t, x in reports})
    tv.leave()
    check('then its cable is pulled while it is on: unknown, never off', now('unknown', 80) and not now('off', 25)
          and 'off' not in {x for t, x in reports})
    return p


p = None
try:
    p = globals()['part_' + PART]()
finally:
    if p:
        p.stop()
        print('--- plugin log\n' + open(p.log_path).read())
    holder.kill()
print('lg-webos wake, %s: %s' % (PART, 'all passed' if not failures else '%d FAILED' % len(failures)))
os._exit(1 if failures else 0)
