#!/usr/bin/env python3
"""lg-webos: the power, volume, input and app reported to the Hub, against a fake webOS TV on 127.0.0.1:3001 and a fake Hub.
The messages of the TV are those of an LG G4 (OLED77G45LW, webOS 26), its waits are shorter. Built with
short times, see scripts/run_host_tests.sh. PART=power, volume,
input, together (all four, over a network that fails) or trouble (a TV that refuses, the Hub's list, the log): one of them. Usage: test_state.py <binary> <work dir>"""
import http.server, json, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
PART = os.environ.get('PART', '')
KEY, HOST = 'c0ffee-key-1234', '127.0.0.1'
POWER = 'ssap://com.webos.service.tvpower/power/getPowerState'
VOLUME = 'ssap://audio/getVolume'
APP = 'ssap://com.webos.applicationManager/getForegroundAppInfo'
NAME = 'ssap://com.webos.applicationManager/getAppInfo'
INPUTS = 'ssap://tv/getExternalInputList'
DOUBT = 4.0  # DOUBT_MS of this build


def st(state, processing=None, on_off=None, reason='remoteKey'):
    p = {'returnValue': True, 'state': state}
    if processing:
        p.update(processing=processing, onOff=on_off, reason=reason)
    return p


ACTIVE, STANDBY = st('Active'), st('Active Standby')
G4_OFF = [st('Active', x, 'off') for x in ('Request Power Off', 'Request Power Off Logo', 'Request Active Standby',
                                           'Prepare Active Standby')]
G4_SUSPEND = st('Active Standby', 'Request Suspend', 'off', 'warmCheckOff')
G4_ON = [st('Active Standby', x, 'on') for x in ('Prepare Power On', 'LastInput Ready', 'Screen On')]


def vol(volume, output='tv_speaker', cause='volumeUp', **more):
    """getVolume of the G4: tv_speaker, or external_arc (Sony BRAVIA Theatre Quad)"""
    arc = output == 'external_arc'
    v = {'volumeLimitable': not arc, 'activeStatus': True, 'maxVolume': 100, 'ossActivate': False, 'volumeLimiter': 'none',
         'soundOutput': output, 'volume': volume, 'dedicatedSpeakerConnected': False, 'cause': cause,
         'externalDeviceControl': arc, 'muteStatus': False, 'volumeSyncable': not arc, 'mode': 'normal', 'adjustVolume': True}
    v.update(more)
    return {'returnValue': True, 'volumeStatus': {k: x for k, x in v.items() if x != 'LEFT OUT'},
            'callerId': 'com.webos.platformstarfish'}


def old(volume, **more):
    """getVolume of an older webOS"""
    return dict({'returnValue': True, 'scenario': 'mastervolume_tv_speaker', 'volume': volume, 'muted': False}, **more)


def app(i):
    """getForegroundAppInfo of the G4"""
    return {'subscribed': True, 'returnValue': True, 'appId': i, 'appCategory': [], 'processId': '', 'windowId': ''}


HDMI, LIVE = ['com.webos.app.hdmi%d' % n for n in range(5)], 'com.webos.app.livetv'
HOME, APPS, YOUTUBE = 'com.webos.app.home', 'com.webos.app.discovery', 'youtube.leanback.v4'
# getAppInfo of the G4 (without YouTube: not installed there)
TITLES = {'netflix': 'Netflix', HOME: 'Home', APPS: 'Apps', LIVE: 'Live TV', HDMI[1]: 'HDMI1', HDMI[2]: 'HDMI2', YOUTUBE: 'YouTube',
          'com.webos.app.lgchannels': 'LG Channels', 'epoxyaisports': 'LG Sports Playbook'}


def ports(labels=('Apple OTT', 'Sony Sound Bar', 'HDMI 3', 'CoreELEC'), apps=HDMI[1:]):
    """getExternalInputList of the G4, with the lists inside that have an id of their own"""
    return {'devices': [{'subList': [{'id': 'SIMPLINK', 'portId': n + 1, 'osdName': 'x "HDMI_4" }', 'appId': 'wrong'}], 'id': 'HDMI_%d' % (n + 1),
                         'label': labels[n], 'port': n + 1, 'connected': n != 2, 'appId': apps[n],
                         'icon': 'https://192.168.99.99:3001/resources/' + 'a' * 300} for n in range(4)], 'returnValue': True}


def named(i, title):
    return title if isinstance(title, dict) else {'appId': i, 'returnValue': True, 'appInfo': {
        'closeOnBackground': False, 'params': {'title': 'not this one'}, 'title': title, 'icon': 'https://x/' + 'a' * 900}}


class TV:
    """app: the answer to getForegroundAppInfo, None: 404. names: of getAppInfo; a dict as value is the whole
    answer, None: none at all. ports: of getExternalInputList. volume: the answer to getVolume, None: 404, 'silent': none. state: the answer to getPowerState, None: 404. register: ok, silent, prompt or refuse"""
    def __init__(self):
        self.state, self.register, self.key_ok = ACTIVE, 'ok', True
        self.registers, self.subs, self.reads, self.uris = [], [], [], []
        self.volume, self.vsubs, self.vreads = vol(12), [], []
        self.app, self.asubs, self.areads = app(HDMI[2]), [], []
        self.names, self.asked, self.ports, self.listed = dict(TITLES), [], ports(), []
        self.buttons, self.toasts, self.switches = [], [], False  # switches: tv/switchInput works
        self.srv = None

    def start(self, port=3001):
        self.srv = FakeWsServer(port, WORK, tls=True, on_text=self.on_text)

    def stop(self):
        """Off the network"""
        self.srv.srv.shutdown(socket.SHUT_RDWR)
        self.srv.srv.close()
        self.drop()

    def drop(self):
        for c in self.srv.open_conns():
            c.close()

    def on_text(self, c, text):
        if not text.startswith('{'):
            self.buttons.append(text.split('name:')[1].split()[0])  # the pointer socket
            return
        m = json.loads(text)
        reply = lambda payload, kind='response', **more: c.send(dict({'type': kind, 'id': m['id'], 'payload': payload}, **more))
        if m['type'] == 'register':
            self.registers.append(time.monotonic())
            if self.register == 'silent':
                return
            if self.register == 'hangup':
                c.close()
                return
            if 'signatures' in m['payload']['manifest']:
                reply({}, 'error', error='403 Pairing rejected: blacklisted certificate detected')
            elif self.register == 'refuse':
                reply({}, 'error', error='400 prevent registering your device with TV')
            elif self.register == 'prompt' or m['payload'].get('client-key') != KEY:
                reply({'pairingType': 'PROMPT', 'returnValue': True})
            else:
                reply({'client-key': KEY}, 'registered')
            return
        self.uris.append((time.monotonic(), m['uri']))
        if m['uri'] == POWER:
            (self.subs if m['type'] == 'subscribe' else self.reads).append((time.monotonic(), c, m['id']))
            if self.state is None:
                reply({}, 'error', error='404 no such service or method')
            else:
                reply(dict(self.state, subscribed=True))
        elif m['uri'] == VOLUME:
            (self.vsubs if m['type'] == 'subscribe' else self.vreads).append((time.monotonic(), c, m['id']))
            if self.volume is None:
                reply({}, 'error', error='404 no such service or method')
            elif self.volume != 'silent':
                reply(self.volume)
        elif m['uri'] == APP and m['id'].startswith('st'):
            (self.asubs if m['type'] == 'subscribe' else self.areads).append((time.monotonic(), c, m['id']))
            if self.app is None:
                reply({}, 'error', error='404 no such service or method')
            else:
                reply(self.app)
        elif m['uri'] == APP:  # the HDMI command looks where the TV is
            reply(self.app)
        elif m['uri'] == NAME:
            i = m['payload']['id']
            self.asked.append((time.monotonic(), c, m['id'], i))
            if i not in self.names:
                reply({}, 'error', error='1 Invalid appId specified OR Unsupported Application Type: ' + i)
            elif self.names[i] is not None:
                reply(named(i, self.names[i]))
        elif m['uri'] == INPUTS:
            self.listed.append(m)
            if self.ports is None:
                reply({}, 'error', error='401 insufficient permissions')
            else:
                reply(self.ports)
        elif m['uri'].endswith('createToast'):
            self.toasts.append(m['payload']['message'])
            reply({'returnValue': True})
        elif m['uri'].endswith('switchInput') and self.switches:
            reply({'returnValue': True})
            self.show('com.webos.app.' + m['payload']['inputId'].replace('_', '').lower())
        elif m['uri'].endswith('getPointerInputSocket'):
            reply({'returnValue': True, 'socketPath': 'wss://192.168.99.99:3001/resources/abc/netinput.pointer.sock'})
        else:
            reply({'returnValue': True})

    def say(self, payload, sub=None):
        """A notification of the subscription"""
        self.state = payload
        _, c, i = sub or self.subs[-1]
        c.send({'type': 'response', 'id': i, 'payload': payload})

    def say_volume(self, payload, sub=None):
        self.volume = payload
        _, c, i = sub or self.vsubs[-1]
        c.send({'type': 'response', 'id': i, 'payload': payload})

    def show(self, i, sub=None):
        self.app = i if isinstance(i, dict) else app(i)
        _, c, sid = sub or self.asubs[-1]
        c.send({'type': 'response', 'id': sid, 'payload': self.app})

    def got(self, end, since):
        return [u for t, u in self.uris if t > since and u.endswith(end)]


class Relay:
    """The network between the plugin (127.0.0.1:3001) and the TV (port). go cleared: silent, what is sent is
    kept, new connections hang. cut(): all closed. down(): off the network, up(): back. delay(n): seconds until
    the nth connection since up() is passed on"""
    def __init__(self, port):
        self.port, self.go, self.pairs, self.opened, self.delay = port, threading.Event(), [], [], lambda n: 0
        self.up()

    def up(self):
        self.go.set()
        self.n = 0
        self.srv = socket.create_server((HOST, 3001))
        threading.Thread(target=self._accept, args=(self.srv,), daemon=True).start()

    def _accept(self, srv):
        while True:
            try:
                a, _ = srv.accept()
            except OSError:
                return
            self.opened.append(time.monotonic())
            threading.Thread(target=self._serve, args=(a, self.n), daemon=True).start()
            self.n += 1

    def _serve(self, a, n):
        self.pairs.append((a, a))
        time.sleep(self.delay(n))
        self.go.wait()
        try:
            b = socket.create_connection((HOST, self.port))
        except OSError:
            a.close()
            return
        self.pairs.append((a, b))
        threading.Thread(target=self._pass, args=(a, b), daemon=True).start()
        self._pass(b, a)

    def _pass(self, a, b):
        try:
            while True:
                d = a.recv(65536)
                self.go.wait()
                if not d:
                    break
                b.sendall(d)
        except OSError:
            pass
        for x in (a, b):
            try:
                x.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def cut(self):
        pairs, self.pairs = self.pairs, []
        for x in {x for p in pairs for x in p}:
            try:
                x.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.go.set()

    def down(self):
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()
        self.cut()


class Hub(http.server.BaseHTTPRequestHandler):
    devices, asked, times, mode = [], 0, [], 'ok'  # mode: ok, error, cut, slow

    def do_GET(self):
        Hub.asked += 1
        Hub.times.append(time.monotonic())
        body = json.dumps({'devices': Hub.devices}).encode()
        if Hub.mode == 'slow':
            time.sleep(2)
        self.send_response(500 if Hub.mode == 'error' else 200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body[:len(body) // 2] if Hub.mode == 'cut' else b'' if Hub.mode == 'error' else body)
        except OSError:  # the plugin does not wait for it any more
            pass

    def log_message(self, *a):
        pass


def device(i, host=HOST, source='plugin', inputs=None):
    """inputs: (name, the plugin's command behind it, or another command's name, or None)"""
    d = {'id': i, 'plugin': 'lg-webos', 'stateSource': source, 'config': {'host': host},
         'commands': [{'name': 'Home', 'keyCode': 'PLUGIN:lg-webos:Home'}]}
    if inputs is not None:
        d['inputs'] = []
        for n, (name, cmd) in enumerate(inputs):
            d['inputs'].append({'name': name, 'command': 'Cmd%d' % n} if cmd else {'name': name})
            d['commands'].append({'name': 'Cmd%d' % n, 'keyCode': cmd if (cmd or '').startswith('IR:') else 'PLUGIN:lg-webos:%s' % cmd})
    return d


reports = []  # (time, the datagram)
replies = []  # plg_reply / plg_setup_reply datagrams


def hub_read():
    while True:
        m = json.loads(hub.recv(8192))
        if 'reporter' in m:
            reports.append((time.monotonic(), m))
        elif 'id' in m:
            replies.append(m)


def send_raw(p, obj):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps(obj).encode(), p.sock)
    s.close()


def wait_reply(rid, timeout=3.0):
    return wait_for(lambda: next((r for r in list(replies) if r.get('id') == rid), None), timeout)


os.makedirs(WORK, exist_ok=True)
hub_path = os.path.join(WORK, 'hub.sock')
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
threading.Thread(target=hub_read, daemon=True).start()
threading.Thread(target=http.server.ThreadingHTTPServer((HOST, 18089), Hub).serve_forever, daemon=True).start()


def powers(since=0.0, dev='1'):
    """What was reported about the device since then, in order"""
    return [s['power'] for t, m in list(reports) for s in m['states'] if t > since and s['device'] == dev]


def volumes(since=0.0):
    return [m['states'][0]['volume'] for t, m in list(reports) if t > since and m['states']]


def vol_now(v, timeout=3.0):
    """The last report says so. Not 0 for None: they are different"""
    return wait_for(lambda: reports and volumes()[-1:] == [v] and type(volumes()[-1]) in (type(None), float), timeout)


def seen(since=0.0, dev='1'):
    """(input, app) of the reports"""
    return [(s['input'], s['app']) for t, m in list(reports) for s in m['states'] if t > since and s['device'] == dev]


def shows(inp, name, timeout=3.0, dev='1'):
    return wait_for(lambda: seen(0, dev)[-1:] == [(inp, name)], timeout)


def now(power, timeout=3.0, dev='1'):
    return wait_for(lambda: powers(0, dev)[-1:] == [power], timeout)


def quiet(seconds, since):
    """No report at all"""
    time.sleep(seconds)
    return not powers(since)


def settle():
    """On, connected, and nothing on its way"""
    tv.state, tv.register = ACTIVE, 'ok'
    ok = wait_for(lambda: len(tv.srv.open_conns()) >= 1 and tv.subs and not tv.subs[-1][1].closed, 12)
    tv.say(ACTIVE)
    ok = ok and now('on', 5)
    time.sleep(1.3)  # past the gap between two reports
    return ok


def start(env=None):
    return Plugin(BIN, WORK, 'lg-webos', dict({'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_EVENTS': 'config_changed'}, **(env or {})))


def event(p, files):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': 'config_changed', 'data': {'type': 'config_changed', 'files': files, 'command': 'PowerOff',
                                                              'host': HOST}}).encode(), p.sock)


tv = TV()


def test_power():
    tv.start()
    cfg = {'host': HOST, 'mac': '00:11:22:33:44:55'}
    Hub.devices = [device('1', source='assumed')]
    p = start()
    keyfile = os.path.join(p.data, 'key-' + HOST)
    try:
        # ---- which device
        check('the device list is read', wait_for(lambda: Hub.asked, 3))
        time.sleep(1)
        check('state source not "plugin": no connection, no report', not tv.registers and not reports)
        Hub.devices = [device('1'), device('2'), device('3', '127.0.0.9')]
        event(p, ['activities'])
        time.sleep(0.5)
        check('config_changed of other files: not read again', Hub.asked == 1)
        event(p, ['devices'])
        check('config_changed: the list is read again', wait_for(lambda: Hub.asked == 2, 3))
        time.sleep(1.5)
        check('not paired: no connection, so no prompt on the TV', not tv.registers)
        check('and the power is unknown, never off', now('unknown', DOUBT + 2) and set(powers()) == {'unknown'})
        with open(keyfile, 'w') as f:
            f.write(KEY)
        check('paired: connects without a command, and reports the first state', now('on', 12))
        m = reports[-1][1]
        check('the format of a report', m['reporter'] == 'lg-webos' and m['session'] > 1.7e12 and m['states'][0] == {
            'device': '1', 'available': True, 'power': 'on', 'input': 'HDMI 2', 'volume': 0.12, 'muted': False, 'playing': None, 'app': None})
        check('both devices with this TV, not another TV', [s['device'] for s in m['states']] == ['1', '2'] and p.logged('not of 127.0.0.9'))
        check('one subscription', len(tv.subs) == 1)
        check('the app: one subscription for each connection', len(tv.asubs) == len(tv.subs) and len(tv.listed) == len(tv.subs))
        settle()

        # ---- the G4 goes off and on
        t = time.monotonic()
        for s in G4_OFF:
            tv.say(s)
            time.sleep(0.4)
        check('G4 shutdown announced: nothing reported yet', not powers(t))
        tv.say(STANDBY)
        check('G4 Active Standby: off', now('off') and powers(t)[0] == 'off')
        check('off: still available', reports[-1][1]['states'][0]['available'] is True)
        tv.say(G4_SUSPEND)
        time.sleep(1.2)
        t = time.monotonic()
        tv.stop()
        check('G4 leaves the network after it: stays off', wait_for(lambda: len(powers(t)) >= 3, 9) and time.monotonic() - t > DOUBT
              and set(powers(t)) == {'off'})
        tv.register = 'silent'
        tv.start()
        n = len(tv.registers)
        check('G4 starts, takes connections, no answer yet', wait_for(lambda: len(tv.registers) > n, 5))
        t = time.monotonic()
        check('meanwhile not told "off"', quiet(1.0, t))
        tv.register, tv.state = 'ok', ACTIVE
        tv.drop()
        check('G4 is back: on', now('on', 6) and powers(t)[0] == 'on')
        settle()

        for s in G4_OFF + [STANDBY]:
            tv.say(s)
        check('off again', now('off'))
        time.sleep(1.3)
        t = time.monotonic()
        for s in G4_ON:
            tv.say(s)
            time.sleep(0.5)
        check('G4 "Prepare Power On", "LastInput Ready", "Screen On": not on yet', not powers(t))
        tv.say(ACTIVE)
        check('G4 Active: on', now('on') and powers(t)[0] == 'on')
        settle()

        # ---- other sequences
        t = time.monotonic()
        tv.say(G4_OFF[0])
        tv.say(G4_OFF[2])
        time.sleep(0.5)
        tv.say(ACTIVE)
        check('shutdown cancelled: on, never off', now('on') and wait_for(lambda: powers(t), 3) and set(powers(t)) == {'on'})
        settle()
        for state in ('Suspend', 'Power Off'):
            t = time.monotonic()
            tv.say(st(state))
            check(state + ': off', now('off') and powers(t)[0] == 'off')
            settle()
        t = time.monotonic()
        for s in (st('Active', 'Request Screen Saver', 'on'), st('Screen Saver'), st('Screen Off')):
            tv.say(s)
        time.sleep(1.5)
        check('screen saver, screen off: the TV stays on', set(powers(t)) <= {'on'})
        tv.say({'returnValue': False, 'errorCode': -1})
        tv.say({'returnValue': True})
        tv.subs[-1][1].send('{"type":"response","id":"%s","payload":{"state":' % tv.subs[-1][2])
        tv.subs[-1][1].send('nonsense')
        time.sleep(1.2)
        check('answers without a state count for nothing', set(powers(t)) <= {'on'})
        settle()
        t = time.monotonic()
        tv.say(G4_OFF[0])
        check('a shutdown that never ends: unknown, not off', now('unknown', DOUBT + 2) and set(powers(t)) == {'unknown'})
        check('and the state was read again meanwhile', len([1 for at, _, _ in tv.reads if at > t]) >= 1)
        tv.state = ACTIVE
        check('read again until it is clear', now('on', 4))
        settle()
        tv.say(STANDBY)
        now('off')
        time.sleep(1.3)
        t = time.monotonic()
        tv.say(st('Screen Saver'))
        time.sleep(1.5)
        check('screen saver after off: not on before Active', 'on' not in powers(t))
        settle()
        t = time.monotonic()
        tv.say(st('Something New'))
        check('a state not known here: unknown, not off', now('unknown', DOUBT + 2) and set(powers(t)) == {'unknown'})
        settle()

        # ---- the connection
        n, old = len(tv.subs), tv.subs[-1]
        t = time.monotonic()
        tv.drop()
        check('connection lost: made again without a command', wait_for(lambda: len(tv.subs) > n, 6))
        check('never off or unknown', wait_for(lambda: powers(t), 4) and set(powers(t)) == {'on'})
        time.sleep(1)
        check('one new subscription, with another id', len(tv.subs) == n + 1 and tv.subs[-1][2] != old[2])
        t = time.monotonic()
        tv.subs[-1][1].send({'type': 'response', 'id': old[2], 'payload': STANDBY})
        time.sleep(1.5)
        check('a message with the old id counts for nothing', 'off' not in powers(t))
        settle()
        t = time.monotonic()
        tv.stop()
        check('network gone while on: nothing is said at first', quiet(DOUBT - 1.5, t))
        check('then unknown, not off', now('unknown', 4) and set(powers(t)) == {'unknown'}
              and reports[-1][1]['states'][0]['available'] is False)
        tv.start()
        check('back: on', now('on', 8))
        settle()
        t = time.monotonic()
        tv.say(G4_OFF[0])
        tv.stop()
        check('shutdown announced, then gone: not confirmed, so unknown', now('unknown', DOUBT + 3) and set(powers(t)) == {'unknown'})
        tv.start()
        settle()
        n = len(tv.subs)
        t = time.monotonic()
        tv.srv.answer_pings = False
        check('no answer to pings: connects again, still on', wait_for(lambda: len(tv.subs) > n, 9) and p.logged('does not answer any more')
              and 'off' not in powers(t))
        tv.srv.answer_pings = True
        settle()
        n, t = len(tv.registers), time.monotonic()
        tv.register = 'refuse'
        tv.drop()
        check('refused while the TV starts: tried again', wait_for(lambda: len(tv.registers) >= n + 4, 9))
        check('the key is kept', open(keyfile).read().strip() == KEY)
        tv.register = 'ok'
        check('and connected then', now('on', 9) and 'off' not in powers(t))
        settle()

        # ---- reports
        t = time.monotonic()
        time.sleep(5)
        check('the same state again and again', 2 <= len(powers(t)) <= 4 and set(powers(t)) == {'on'})
        for s in (STANDBY, ACTIVE, STANDBY, ACTIVE, STANDBY):
            tv.say(s)
        check('fast changes: the last one is reported', now('off'))
        time.sleep(1.2)
        gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
        check('never two reports within a second (%.2f s)' % min(gaps), min(gaps) >= 1.0)
        check('seq goes up, one session', all(b[1]['seq'] > a[1]['seq'] and a[1]['session'] == b[1]['session'] for a, b in zip(reports, reports[1:])))
        settle()

        # ---- commands
        t = time.monotonic()
        p.send('PowerOff', config=cfg)
        check('PowerOff: sent on this connection', wait_for(lambda: tv.got('system/turnOff', t), 2) and len(tv.srv.open_conns()) == 1)
        check('"on" is not reported as its result', quiet(0.6, t))
        check('the TV stays on: told once, later', wait_for(lambda: powers(t), 3) and powers(t) == ['on'])
        settle()
        n, t = len(tv.subs), time.monotonic()
        p.send('Disconnect', config=cfg)
        check('Disconnect: connected again by itself', wait_for(lambda: len(tv.subs) > n, 6) and wait_for(lambda: powers(t), 4) and set(powers(t)) == {'on'})
        settle()
        n, t = len(tv.subs), time.monotonic()
        tv.drop()
        p.send('toast:hi', config=cfg)
        check('a command that connects first: sent, one subscription', wait_for(lambda: tv.got('createToast', t), 5) and
              not wait_for(lambda: len(tv.subs) > n + 1, 2) and len(tv.subs) == n + 1)
        settle()
        n, t = len(tv.subs), time.monotonic()
        tv.register = 'silent'
        tv.drop()
        wait_for(lambda: tv.registers[-1] > t, 5)
        slow = time.monotonic()
        p.send('Connect', config=dict(cfg, host='127.0.0.9'))
        check('a command for another TV: not kept waiting', wait_for(lambda: p.logged('Connect to 127.0.0.9 failed'), 5) and time.monotonic() - slow < 1)
        tv.register = 'ok'
        check('the connection comes back to this TV later', wait_for(lambda: len(tv.subs) > n, 9))
        settle()

        # ---- pairing again
        n = len(tv.registers)
        tv.register = 'prompt'
        tv.drop()
        check('the TV forgot the Hub: seen', wait_for(lambda: p.logged('pair again'), 6))
        n, t = len(tv.registers), time.monotonic()
        check('no prompt again and again, unknown', now('unknown', DOUBT + 2) and not wait_for(lambda: len(tv.registers) > n, 3))
        tv.register = 'ok'
        p.clear_status()
        p.send('pair', 'start_pair', host=HOST, timeout_s=20)
        r = p.status()
        check('paired again: on', r and r['ok'] and now('on', 5))
        settle()

        # ---- no getPowerState, no device
        tv.state = None
        n = len(tv.subs)
        tv.drop()
        check('a TV without getPowerState: unknown', wait_for(lambda: len(tv.subs) > n, 6) and now('unknown', 3))
        n = len(tv.reads)
        time.sleep(1.5)
        check('and not asked again and again', len(tv.reads) == n)
        Hub.devices = []
        event(p, ['devices'])
        check('no device left: an empty report, once', wait_for(lambda: reports[-1][1]['states'] == [], 4)
              and not wait_for(lambda: reports[-1][1]['states'] != [] or len([1 for _, m in reports if not m['states']]) > 1, 3))
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)

    # ---- a Hub that takes no reports
    tv.drop()
    tv.state = ACTIVE
    Hub.devices, asked, n = [device('1')], Hub.asked, len(tv.registers)
    p = start({'HARMONY_HUB_SOCKET': ''})
    time.sleep(1.5)
    check('older firmware: no list, no connection', Hub.asked == asked and len(tv.registers) == n)
    check('stops on SIGTERM', p.stop() == 0)


def test_volume():
    tv.start()
    Hub.devices = [device('1')]
    os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
    with open(os.path.join(WORK, 'data', 'key-' + HOST), 'w') as f:
        f.write(KEY)
    p = start()
    cfg = {'host': HOST, 'mac': '00:11:22:33:44:55'}
    try:
        # ---- the TV speakers
        check('G4 tv_speaker, first answer: 0.12', vol_now(0.12, 8))
        check('already in the first report, with the power', volumes()[0] == 0.12 and powers()[0] == 'on')
        check('one subscription', len(tv.vsubs) == 1)
        time.sleep(1.2)
        t = time.monotonic()
        tv.say_volume(vol(13))
        check('G4 volume up: reported at once', wait_for(lambda: volumes(t) == [0.13], 0.5))
        tv.say_volume(vol(11, cause='volumeDown'))
        check('volume down', vol_now(0.11))
        tv.say_volume(vol(11, muteStatus=True))
        time.sleep(1.3)
        check('mute: the volume stays and mute is reported', vol_now(0.11) and reports[-1][1]['states'][0]['muted'] is True)
        t = time.monotonic()
        for v in range(10, -1, -1):
            tv.say_volume(vol(v, cause='volumeDown'))
            time.sleep(0.2)
        check('volume held down to 0: a real zero is 0', vol_now(0.0))
        got = volumes(t)
        check('few reports on the way, going down (%s)' % got, 2 <= len(got) <= 5 and got == sorted(got, reverse=True))
        tv.say_volume(vol(100))
        check('100', vol_now(1.0))

        # ---- not known
        tv.say_volume(vol(30))
        ok = vol_now(0.3)
        t = time.monotonic()
        for v in (0, 1, 2, 3, 2, 1, 0):
            tv.say_volume(vol(v, 'external_arc'))
            time.sleep(0.3)
        check('G4 external_arc (Theatre Quad), its counter 0 to 3: not known',
              ok and vol_now(None) and set(volumes(t)) == {None} and reports[-1][1]['states'][0]['muted'] is None)
        check('the power stays on', set(powers(t)) == {'on'})
        t = time.monotonic()
        time.sleep(2.5)
        check('and it stays so', volumes(t) and set(volumes(t)) == {None})
        tv.say_volume(vol(13, cause='setVolume'))
        check('back to the TV speakers: 0.13', vol_now(0.13))
        for what, answer in (
                ('-1', vol(-1)), ('volumeSyncable false', vol(20, volumeSyncable=False)), ('no volume', vol('LEFT OUT')),
                ('volume null', vol(None)), ('volume "12"', vol('12')), ('volume ""', vol('')), ('volume 101', vol(101)),
                ('volume 12.5', vol(12.5)), ('volume true', vol(True)), ('volume {}', vol({})),
                ('volume 99999999999999999999', vol(99999999999999999999)),
                ('returnValue false', {'returnValue': False, 'errorCode': -1}), ('nothing', {}),
                ('older format, -1', old(-1)), ('older format, no volume', {'returnValue': True, 'muted': False})):
            t = time.monotonic()
            tv.say_volume(answer)
            ok = vol_now(None)
            seen = set(volumes(t))
            tv.say_volume(vol(25))
            check('%s: null, never 0; then known again' % what, ok and seen == {None} and vol_now(0.25))
        t = time.monotonic()
        _, c, i = tv.vsubs[-1]
        c.send('{"type":"response","id":"%s","payload":{"returnValue":true,"volumeStatus":{"volume":1' % i)
        check('cut off after a digit: null', vol_now(None) and 0.01 not in volumes(t))
        tv.say_volume(old(42))
        check('older format: 0.42', vol_now(0.42))
        tv.say_volume(old(0))
        check('older format, a real zero', vol_now(0.0))
        c.send({'type': 'error', 'id': i, 'error': '500 Application error', 'payload': {}})
        check('an error: null', vol_now(None))

        # ---- off and on
        tv.say_volume(vol(17))
        vol_now(0.17)
        time.sleep(1.3)
        t = time.monotonic()
        for s in G4_OFF:
            tv.say(s)
        tv.say(STANDBY)
        check('off: not known, at once', now('off') and volumes(t) == [None])
        time.sleep(1.3)
        t = time.monotonic()
        tv.say_volume(vol(18))
        time.sleep(2.5)
        check('off: a volume message changes nothing', set(volumes(t)) == {None} and set(powers(t)) == {'off'})
        n, t = len(tv.vreads), time.monotonic()
        for s in G4_ON:
            tv.say(s)
        tv.say(ACTIVE)
        check('on again: the volume is back in the same report', now('on') and volumes(t)[0] == 0.18)
        check('and was read again', wait_for(lambda: len(tv.vreads) > n, 2) and tv.vreads[-1][2] != tv.vsubs[-1][2])

        # ---- the connection
        time.sleep(1.3)
        n, old_sub, t = len(tv.vsubs), tv.vsubs[-1], time.monotonic()
        tv.volume = vol(33)
        tv.drop()
        check('connection lost: subscribed again, new id, new volume', wait_for(lambda: len(tv.vsubs) == n + 1, 6) and vol_now(0.33)
              and tv.vsubs[-1][2] != old_sub[2])
        check('nothing else reported on the way', set(volumes(t)) == {0.33} and set(powers(t)) == {'on'})
        tv.say_volume(vol(34))
        check('and its changes', vol_now(0.34))
        t = time.monotonic()
        tv.vsubs[-1][1].send({'type': 'response', 'id': old_sub[2], 'payload': vol(99)})
        time.sleep(1.5)
        check('a message with the old id counts for nothing', 0.99 not in volumes(t) and len(tv.vsubs) == n + 1)
        t = time.monotonic()
        tv.stop()
        check('network gone: then not known', now('unknown', DOUBT + 3) and set(volumes(t)) == {None})
        tv.volume = vol(2, 'external_arc')
        t = time.monotonic()
        tv.start()
        check('back, with the soundbar: on, the volume not known', now('on', 9) and vol_now(None) and set(volumes(t)) == {None})
        n = len(tv.vsubs)
        tv.volume = None
        tv.drop()
        check('a TV without getVolume: on all the same', wait_for(lambda: len(tv.vsubs) > n, 6) and now('on') and vol_now(None))
        n, t = len(tv.vsubs), time.monotonic()
        tv.volume = 'silent'
        tv.drop()
        check('no answer to getVolume: on, a moment later', wait_for(lambda: len(tv.vsubs) > n, 6) and
              wait_for(lambda: powers(t), 2) and powers(t)[0] == 'on' and reports[-1][0] - tv.vsubs[-1][0] < 1.5)

        # ---- commands
        tv.say_volume(vol(20))
        vol_now(0.2)
        t = time.monotonic()
        p.send('Volume', config=cfg, value=35)
        check('Volume: sent', wait_for(lambda: tv.got('audio/setVolume', t), 2))
        time.sleep(1.5)
        check('not reported before the TV says so', set(volumes(t)) <= {0.2})
        tv.say_volume(vol(35, cause='setVolume'))
        check('then it is', vol_now(0.35))
        gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
        check('never two reports within a second (%.2f s)' % min(gaps), min(gaps) >= 1.0)
        check('the app: one subscription for each connection', len(tv.asubs) == len(tv.subs) and len(tv.listed) == len(tv.subs))

        # ---- setup RPC, command_sent filtering, and plg_reply
        replies.clear()
        tv.say_volume(old(42))
        vol_now(0.42)
        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'get_config', 'request_id': 's1'})
        r = wait_reply('s1')
        check('setup get_config ok', r and r.get('ok') is True and 'message' in r.get('data', {}))

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'status', 'request_id': 's2', 'params': {}})
        r = wait_reply('s2')
        check('setup status preserves >15 B scenario and omits device_config',
              r and r.get('ok') is True and 'soundOutput: mastervolume_tv_speaker' in r['data']['message']
              and 'device_config' not in r['data'])

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'status', 'request_id': 's3',
                     'params': {'host': '192.0.2.5'}})
        r = wait_reply('s3')
        check('setup status for another host does not leak s_live',
              r and r.get('ok') is True and 'live: not monitored' in r['data']['message']
              and 'power: unknown' in r['data']['message'] and 'mastervolume_tv_speaker' not in r['data']['message'])

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'list_inputs', 'request_id': 's4',
                     'params': {'host': '192.0.2.5'}})
        r = wait_reply('s4')
        check('setup list_inputs for another host returns no cached inputs',
              r and r.get('ok') is True and 'No external input list cached' in r['data']['message'])

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'apply_config', 'request_id': 's5',
                     'params': {'host': HOST, 'mac': 'aa-bb-cc-dd-ee-ff'}})
        r = wait_reply('s5')
        check('setup apply_config normalizes MAC and emits device_config',
              r and r.get('ok') is True and r['data']['device_config'] == {'host': HOST, 'mac': 'AA:BB:CC:DD:EE:FF'})

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'apply_config', 'request_id': 's6',
                     'params': {'host': HOST, 'mac': 'not-a-mac'}})
        r = wait_reply('s6')
        check('setup apply_config rejects invalid MAC', r and r.get('ok') is False)

        send_raw(p, {'plugin_id': 'lg-webos', 'command': 'setup', 'action': 'apply_config', 'request_id': 's7',
                     'params': {}, 'host': '192.0.2.99', 'mac': '11:22:33:44:55:66'})
        r = wait_reply('s7')
        check('setup params parsing does not leak trailing outer keys',
              r and r.get('ok') is True and r['data']['values']['host'] == HOST and r['data']['values']['mac'] == '')

        pr_n, ar_n = len(tv.reads), len(tv.areads)
        send_raw(p, {'event': 'command_sent', 'device': 'other', 'power': 'on', 'input': 'HDMI 1'})
        time.sleep(0.3)
        check('command_sent for another device is ignored', len(tv.reads) == pr_n and len(tv.areads) == ar_n)
        send_raw(p, {'event': 'command_sent', 'device': 'avr', 'linkedTo': ['1'], 'power': 'on', 'input': 'HDMI 1'})
        check('command_sent linkedTo refreshes power only',
              wait_for(lambda: len(tv.reads) == pr_n + 1, 2) and len(tv.areads) == ar_n)
        send_raw(p, {'event': 'command_sent', 'device': '1', 'input': 'HDMI 1'})
        check('command_sent for matching device refreshes app', wait_for(lambda: len(tv.areads) == ar_n + 1, 2))

        p.send('Home', id='r_nohost')
        r = wait_reply('r_nohost')
        check('missing host replies ok: false', r and r.get('ok') is False)
        p.send('Connect', id='r_conn', config=cfg)
        r = wait_reply('r_conn')
        check('Connect replies ok: true', r and r.get('ok') is True)
        p.send('Disconnect', id='r_disc', config=cfg)
        r = wait_reply('r_disc')
        check('Disconnect replies ok: true', r and r.get('ok') is True)
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)


def test_input():
    tv.start()
    mine = [('Apple TV', 'HDMI 1'), ('Soundbar', 'app:hdmi2'), ('Media', 'HDMI_4'), ('Tuner', 'app:livetv'), ('Films', 'app:netflix'),
            ('Second', 'HDMI 1')]
    Hub.devices = [device('1', inputs=mine), device('2')]
    os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
    with open(os.path.join(WORK, 'data', 'key-' + HOST), 'w') as f:
        f.write(KEY)
    p = start()
    cfg = {'host': HOST, 'mac': '00:11:22:33:44:55'}

    def pause():
        time.sleep(1.2)
        return time.monotonic()

    def lists(*devices):
        Hub.devices = list(devices)
        event(p, ['devices'])
        return pause()

    try:
        # ---- the inputs
        check('first report: the input with power and volume', wait_for(lambda: reports, 8) and reports[0][1]['states'][0] == {
            'device': '1', 'available': True, 'power': 'on', 'input': 'Soundbar', 'volume': 0.12, 'muted': False, 'playing': None, 'app': None})
        check('the other device has no list: HDMI 2', shows('HDMI 2', None, dev='2'))
        time.sleep(1.5)
        check('one subscription, the input list read once', len(tv.asubs) == 1 and len(tv.listed) == 1)
        t = pause()
        tv.show(HDMI[1])
        check('G4 HDMI 1: at once, by its own name (the first of two)', wait_for(lambda: seen(t) == [('Apple TV', None)], 0.5))
        check('without a list: HDMI 1', shows('HDMI 1', None, dev='2'))
        tv.show(HDMI[3])
        check('G4 HDMI 3, not in the list: not sent, the Hub would drop it', shows(None, None) and shows('HDMI 3', None, dev='2'))
        tv.show(HDMI[4])
        check('G4 HDMI 4', shows('Media', None) and shows('HDMI 4', None, dev='2'))
        tv.show(LIVE)
        check('G4 Live TV', shows('Tuner', None) and shows('Live TV', None, dev='2'))
        check('no name asked for inputs', not tv.asked)

        # ---- apps, as the G4 went on
        t = pause()
        tv.show(APPS)
        check('G4 Apps: app only', shows(None, 'Apps') and shows(None, 'Apps', dev='2'))
        check('never without its name', set(seen(t)) == {(None, 'Apps')})
        t = pause()
        tv.show('')
        time.sleep(2.1)
        tv.show('netflix')
        check('G4 no app for 2.1 s, then Netflix, which is in the list: both', shows('Films', 'Netflix'))
        check('nothing else between', set(seen(t)) <= {(None, 'Apps'), ('Films', 'Netflix')})
        tv.show(HOME)
        check('G4 Home', shows(None, 'Home'))
        tv.show(HDMI[2])
        check('back to HDMI 2: no app', shows('Soundbar', None))
        n = len(tv.asked)
        for i, name in ((HOME, 'Home'), (APPS, 'Apps'), ('netflix', 'Netflix')):
            tv.show(i)
            check(name + ' again', wait_for(lambda: seen()[-1][1] == name, 3))
        check('names are asked once (%d)' % n, len(tv.asked) == n == 3)
        tv.show(YOUTUBE)
        check('YouTube, not in the list: app', shows(None, 'YouTube') and shows(None, 'YouTube', dev='2'))
        tv.show('')
        t = time.monotonic()
        check('no app any more: known for 3 s, then not', shows(None, None, 5) and 2.8 < time.monotonic() - t < 4.3 and shows(None, None, dev='2'))
        pause()
        tv.show(HDMI[1])
        shows('Apple TV', None)
        t = pause()
        tv.show('')
        time.sleep(1.5)
        tv.say_volume(vol(14))
        time.sleep(0.5)
        check('a report meanwhile has the last input', vol_now(0.14, 1) and seen()[-1] == ('Apple TV', None))
        check('then not known, volume and power stay', shows(None, None, 3) and vol_now(0.14) and set(powers(t)) == {'on'})

        # ---- names that are none
        for what, i, answer in (
                ('unknown app', 'no.such.app', None), ('no title', 'a.1', {'returnValue': True, 'appId': 'a.1', 'appInfo': {'params': {'title': 'x'}}}),
                ('empty title', 'a.2', ''), ('title is a number', 'a.3', 5), ('title null', 'a.4', {'returnValue': True, 'appInfo': {'title': None}}),
                ('returnValue false', 'a.5', {'returnValue': False, 'appInfo': {'title': 'x'}}), ('only spaces', 'a.6', ' \n '),
                ('the answer is about another app', 'a.7', {'returnValue': True, 'appId': 'netflix', 'appInfo': {'title': 'Netflix'}}),
                ('nothing', 'a.8', {}), ('longer than the plugin reads', 'a.9', {'returnValue': True, 'appInfo': {'x': 'a' * 20000, 'title': 'x'}})):
            if answer is not None:
                tv.names[i] = answer
            tv.show(HOME)
            ok = shows(None, 'Home')
            t = time.monotonic()
            tv.show(i)
            check('%s: no name is made up' % what, ok and shows(None, None) and shows(None, None, dev='2') and set(seen(t)) == {(None, None)})
        n = len(tv.asked)
        tv.show(HOME)
        shows(None, 'Home')
        tv.show('no.such.app')
        check('a failed one is not asked at once again', shows(None, None) and len(tv.asked) == n)
        for i in ({'returnValue': True}, app(None), app(7), app({'appId': 1}), app('bad id"'), app('a' * 90), {'returnValue': False, 'appId': HDMI[1]}):
            tv.show(HDMI[1])
            ok = shows('Apple TV', None)
            t = time.monotonic()
            tv.show(i)
            check('no app id (%.40s): not known at once' % json.dumps(i), ok and shows(None, None, 2) and time.monotonic() - t < 2)
        check('and never asked', len(tv.asked) == n)
        for i, title, want in (('b.1', 'A name of exactly 32 bytes, yes!', 'A name of exactly 32 bytes, yes!'),
                               ('b.2', 'Caf\u00e9 "Zoo" 123456789 123456789 123456789', None), ('b.3', '\u00e9' * 20, '\u00e9' * 16),
                               ('b.4', '"' * 40, None), ('b.5', 'a' * 31 + '\u00e9', 'a' * 31)):
            tv.names[i] = title
            tv.show(i)
            ok = wait_for(lambda: seen()[-1][1] and seen()[-1][1][:3] == title[:3], 3)
            got = seen()[-1][1] or ''
            check('a long name: %d of %d bytes, whole characters' % (len(got.encode()), len(title.encode())),
                  ok and 0 < len(got.encode()) <= 32 and title.startswith(got) and got == (want or got))

        # ---- fast switching
        for i in ('c.1', 'c.2', 'c.3'):
            tv.names[i] = None  # answered below, late and the other way round
        t = pause()
        for i in ('c.1', 'c.2', 'c.3'):
            tv.show(i)
        wait_for(lambda: len(tv.asked) >= n + 8, 2)
        late = {i: (c, sid) for _, c, sid, i in tv.asked}
        for i in ('c.3', 'c.1', 'c.2'):
            late[i][0].send({'type': 'response', 'id': late[i][1], 'payload': named(i, 'Name ' + i)})
            time.sleep(0.3)
        check('late names: only the one in front', shows(None, 'Name c.3') and set(seen(t)) <= {(None, 'Name c.3')})
        tv.show('c.1')
        check('the others are kept', shows(None, 'Name c.1'))
        tv.names['c.4'] = None
        t = pause()
        tv.show('c.4')
        check('no answer about the name: reported without it, soon', wait_for(lambda: seen(t), 1.5) and seen(t) == [(None, None)])
        t = pause()
        tv.show('c.5')
        tv.names['c.5'] = None
        for i in (HDMI[1], 'netflix', HDMI[4], HOME, LIVE, YOUTUBE, HDMI[2]):
            tv.show(i)
        check('fast switching: ends right', shows('Soundbar', None))
        time.sleep(1.3)
        check('no input with the app of another moment', set(seen(t)) <= {(None, None), ('Apple TV', None), ('Films', 'Netflix'), ('Media', None),
                                                                        (None, 'Home'), ('Tuner', None), (None, 'YouTube'), ('Soundbar', None)}
              and len(seen(t)) <= 3)

        # ---- the lists on the Hub
        tv.ports = ports(labels=('Netflix', 'HDMI 1', '', 'AM6'))
        t = lists(device('1', inputs=[('hdmi 2', None), ('HDMI 1', 'HDMI 3'), ('HDMI 4', 'IR:0x20DF'), ('TV', None), ('youtube', None),
                                      ('Home', 'app:netflix'), ('Netflix', 'ssap:tv/switchInput {}')]), device('2', inputs=[]))
        check('a changed list, an input without a command: by its name', shows('hdmi 2', None) and shows('HDMI 2', None, dev='2'))
        for i, want in ((HDMI[1], (None, None)), (HDMI[3], ('HDMI 1', None)), (HDMI[4], ('HDMI 4', None)), (LIVE, ('TV', None)),
                        (YOUTUBE, ('youtube', 'YouTube')), (HOME, (None, 'Home')), ('netflix', ('Home', 'Netflix'))):
            tv.show(i)
            check('%s: %s, the command counts before the name' % (i, want), shows(*want))

        # ---- inputs and apps, for a device with a list, without one, and with an empty one. An app is an input only when
        # ---- the list says so, and then it is told as both. What each should tell, in every step:
        lists(device('1', inputs=[('Apple TV', 'HDMI 1'), ('Soundbar', 'HDMI 2'), ('Shield', 'HDMI 3'), ('Media', 'HDMI 4'), ('Tuner', 'app:livetv'),
                                  ('Films', 'app:netflix')]), device('2'), device('3', inputs=[]))
        tv.names['disney'], tv.names['com.example.newapp'], tv.names['no.name'] = 'Disney+', 'New App', ''
        for i, listed, bare in ((HDMI[1], ('Apple TV', None), ('HDMI 1', None)), (HDMI[2], ('Soundbar', None), ('HDMI 2', None)),
                                (HDMI[3], ('Shield', None), ('HDMI 3', None)), (HDMI[4], ('Media', None), ('HDMI 4', None)),
                                (LIVE, ('Tuner', None), ('Live TV', None)), ('netflix', ('Films', 'Netflix'), (None, 'Netflix')),
                                (YOUTUBE, (None, 'YouTube'), (None, 'YouTube')), ('disney', (None, 'Disney+'), (None, 'Disney+')),
                                (HDMI[1], ('Apple TV', None), ('HDMI 1', None)), ('com.example.newapp', (None, 'New App'), (None, 'New App')),
                                (LIVE, ('Tuner', None), ('Live TV', None)), ('no.name', (None, None), (None, None)),
                                ('netflix', ('Films', 'Netflix'), (None, 'Netflix')), (HDMI[4], ('Media', None), ('HDMI 4', None)),
                                ('no.such.app', (None, None), (None, None)), (LIVE, ('Tuner', None), ('Live TV', None))):
            before, t = {d: seen(0, d)[-1] for d in '123'}, time.monotonic()
            tv.show(i)
            for d, what, want in (('1', 'a list', listed), ('2', 'no list', bare), ('3', 'an empty list', bare)):
                ok = shows(*want, dev=d)
                check('%s, %s: %s' % (i, what, want if ok else 'not %s but %s' % (want, seen(0, d)[-1])),
                      ok and set(seen(t, d)) <= {before[d], want} and set(powers(t, d)) == {'on'})
        check('the volume is as it was', vol_now(0.14, 1))
        lists(device('1', inputs=mine), device('2'))

        # ---- a command for an input
        tv.show('netflix')
        shows('Films', 'Netflix')
        t = pause()
        p.send('HDMI 1', config=cfg)
        check('HDMI 1: sent', wait_for(lambda: tv.got('tv/switchInput', t), 2))
        time.sleep(0.9)
        check('the old input is not reported as its result', not seen(t))
        tv.show(HDMI[1])
        check('the new one is, at once', wait_for(lambda: seen(t) == [('Apple TV', None)], 0.5))
        t = pause()
        p.send('app:youtube', config=cfg)
        check('app: sent, held back', wait_for(lambda: tv.got('launcher/launch', t), 2) and quiet(1.0, t))
        check('the TV stays: told later', wait_for(lambda: seen(t), 2) and set(seen(t)) == {('Apple TV', None)})
        p.send('HDMI 1', config=cfg)
        tv.say(STANDBY)
        check('off at once, whatever is held back', now('off', 1.5))

        # ---- off and on
        check('off: no input, no app', seen()[-1] == (None, None))
        t = pause()
        tv.show('')
        tv.show(HOME)
        time.sleep(2.3)
        check('nor by a message while it is off', set(seen(t)) == {(None, None)} and set(powers(t)) == {'off'})
        n, t = len(tv.areads), time.monotonic()
        for s in G4_ON[:2]:
            tv.say(s)
        tv.show(HDMI[2])
        tv.say(G4_ON[2])
        tv.say(ACTIVE)
        check('G4 on: the input in the same report', now('on') and seen(t)[0] == ('Soundbar', None) and wait_for(lambda: len(tv.areads) > n, 2))

        # ---- the connection
        tv.show('netflix')
        shows('Films', 'Netflix')
        time.sleep(1.3)
        n, old, t = len(tv.asubs), tv.asubs[-1], time.monotonic()
        name = [a for a in tv.asked if a[3] == 'netflix'][-1]
        tv.app = app(HOME)
        tv.drop()
        check('connection lost: subscribed again, new id, what is shown now', wait_for(lambda: len(tv.asubs) == n + 1, 6) and shows(None, 'Home')
              and tv.asubs[-1][2] != old[2] and len(tv.listed) == n + 1)
        check('the old one is not reported again', set(seen(t)) == {(None, 'Home')} and set(powers(t)) == {'on'})
        t = time.monotonic()
        c = tv.asubs[-1][1]
        c.send({'type': 'response', 'id': old[2], 'payload': app(HDMI[1])})
        c.send({'type': 'response', 'id': name[2], 'payload': named(HOME, 'Wrong')})
        time.sleep(1.5)
        check('old ids count for nothing', set(seen(t)) <= {(None, 'Home')})
        t = time.monotonic()
        tv.stop()
        check('network gone: then nothing is known', now('unknown', DOUBT + 3) and seen()[-1] == (None, None))
        tv.ports, tv.app = None, app(HDMI[4])
        tv.start()
        check('back, the TV refuses its input list: the usual ids', now('on', 9) and shows('Media', None))
        tv.ports = ports(apps=[HDMI[2], HDMI[1], HDMI[3], HDMI[4]])
        n = len(tv.asubs)
        tv.app = app(HDMI[2])
        tv.drop()
        check('a TV that lists other ids: its list counts', wait_for(lambda: len(tv.asubs) > n, 6) and shows('Apple TV', None) and shows('HDMI 1', None, dev='2'))
        n, t = len(tv.asubs), time.monotonic()
        tv.app = None
        tv.drop()
        check('a TV that does not tell its app: power and volume all the same', wait_for(lambda: len(tv.asubs) > n, 6) and shows(None, None)
              and now('on') and vol_now(0.14))

        # ---- all reports together
        gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
        check('never two reports within a second (%.2f s)' % min(gaps), min(gaps) >= 1.0)
        allowed = {n for n, _ in mine} | {'hdmi 2', 'HDMI 1', 'HDMI 4', 'TV', 'youtube', 'Home', 'Shield', None}
        check('a device with a list: never an input that is not in it', {i for i, _ in seen()} <= allowed and 'Apps' not in {i for i, _ in seen()})
        check('without a list: HDMI and Live TV only', {i for i, _ in seen(0, '2')} <= {'HDMI 1', 'HDMI 2', 'HDMI 3', 'HDMI 4', 'Live TV', None})
        check('an app is never the reason for an input', all(i in (None, 'Films', 'youtube', 'Home') for i, a in seen() if a))
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)


def test_together():
    tv.start(3901)
    net = Relay(3901)
    Hub.devices = [device('1', inputs=[('Apple TV', 'HDMI 1'), ('Soundbar', 'HDMI 2'), ('Films', 'app:netflix')])]
    os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
    with open(os.path.join(WORK, 'data', 'key-' + HOST), 'w') as f:
        f.write(KEY)
    p = start()
    cfg = {'host': HOST, 'mac': '00:11:22:33:44:55'}
    OFF, GONE = ('off', None, None, None), ('unknown', None, None, None)

    def states(since=0.0):
        """(power, volume, input, app) of the reports, each once in a row"""
        got = [tuple(m['states'][0][k] for k in ('power', 'volume', 'input', 'app')) for t, m in list(reports) if t > since]
        return [x for n, x in enumerate(got) if not n or got[n - 1] != x]

    def is_now(x, timeout=3.0):
        return wait_for(lambda: states()[-1:] == [x], timeout)

    def on_tv(state=ACTIVE, i=HDMI[2], v=12, output='tv_speaker'):
        """What the TV will answer; nothing is told"""
        tv.state, tv.app, tv.volume = state, app(i), vol(v, output)

    def pause():
        time.sleep(1.2)
        return time.monotonic()

    def subs():
        """Subscriptions: the same number of each kind"""
        return len(tv.subs) if len(tv.subs) == len(tv.vsubs) == len(tv.asubs) == len(tv.listed) else -1

    try:
        A = ('on', 0.12, 'Soundbar', None)
        check('all four in the first report', wait_for(lambda: reports, 8) and states() == [A] and subs() == 1)

        # ---- silence that ends before the connection is given up
        pause()
        n, c, t = subs(), len(net.opened), time.monotonic()
        net.go.clear()
        tv.show(HDMI[1])
        tv.say_volume(vol(20))
        time.sleep(4.8)
        late = [round(x - t, 1) for x, _ in reports if x > t + 1.6]
        check('silent TV: the old state is not repeated as if it were fresh %s' % late, not late)
        t = time.monotonic()
        net.go.set()
        B = ('on', 0.2, 'Apple TV', None)
        check('it answers again: reported soon, the changes together', is_now(B, 1.5) and states(t) == [B])
        time.sleep(1.5)
        check('the same connection and subscriptions', subs() == n and len(net.opened) == c)
        t = time.monotonic()
        for _ in range(4):
            net.go.clear()
            time.sleep(0.3)
            net.go.set()
            time.sleep(0.3)
        time.sleep(1)
        check('short hiccups: nothing happens', states(t) in ([], [B]) and subs() == n and len(net.opened) == c)

        # ---- a connection that is closed
        t = pause()
        on_tv(i='netflix', v=30)
        net.cut()
        C = ('on', 0.3, 'Films', 'Netflix')
        check('closed: connected again at once', wait_for(lambda: len(net.opened) > c, 0.8))
        check('all four new in the first report, nothing else', is_now(C) and states(t) == [C] and subs() == n + 1)
        old = tv.subs[-1], tv.vsubs[-1], tv.asubs[-1], tv.asked[-1]
        for i in range(5):
            on_tv(i=HDMI[1 + i % 2], v=40 + i)
            net.cut()
            time.sleep(0.7)
        D = ('on', 0.44, 'Apple TV', None)
        check('five in a row: the last state', is_now(D, 6))
        time.sleep(1.5)
        ids = [x[2] for x in tv.subs + tv.vsubs + tv.asubs]
        check('one connection, no id twice, never off', subs() > 0 and len(set(ids)) == len(ids) and 'off' not in powers()
              and len([1 for c in tv.srv.open_conns() if c is tv.subs[-1][1]]) == 1)

        # ---- old and double messages
        t = pause()
        c = tv.subs[-1][1]
        for (_, _, i, *_), payload in zip(old, (STANDBY, vol(99), app(HDMI[2]), named('netflix', 'Wrong'))):
            c.send({'type': 'response', 'id': i, 'payload': payload})
        time.sleep(2.2)
        check('old ids of all four: nothing', states(t) == [D])
        t = pause()
        for _ in range(30):
            tv.say(ACTIVE)
            tv.say_volume(vol(44))
            tv.show(HDMI[1])
        time.sleep(1.5)
        check('90 messages that say the same: no report for them (%d)' % len(powers(t)), len(powers(t)) <= 1 and states(t) in ([], [D]))

        # ---- silence for longer
        n, t = subs(), pause()
        net.go.clear()
        check('silent for long: not known, all of it, never off', is_now(GONE, 14) and states(t) == [D, GONE] or states(t) == [GONE])
        on_tv(i=HDMI[2], v=50)
        t = pause()
        net.go.set()
        E = ('on', 0.5, 'Soundbar', None)
        check('back: all four in the first report', is_now(E, 8) and states(t)[-1:] == [E] and set(states(t)) <= {GONE, E})
        time.sleep(1)
        check('one new set of subscriptions', subs() == n + 1)

        # ---- lost on the way to off and to on
        t = pause()
        for x in G4_OFF[:2]:
            tv.say(x)
        on_tv(STANDBY, '', 0)
        net.cut()
        check('cut while shutting down: off when the TV says so', is_now(OFF, 5) and states(t) == [OFF])
        t = pause()
        tv.say(G4_ON[0])
        on_tv(ACTIVE, HDMI[1], 15)
        net.cut()
        F = ('on', 0.15, 'Apple TV', None)
        check('cut while starting: on, all four', is_now(F, 5) and states(t) == [F])

        # ---- long standby
        for x in G4_OFF + [STANDBY]:
            tv.say(x)
        ok = is_now(OFF)
        tv.show('')
        tv.say(G4_SUSPEND)
        t = pause()
        net.go.clear()
        time.sleep(9)
        net.down()
        time.sleep(5)
        times = [x for x, m in reports if x > t]
        check('long standby, silent, then off the network: off all the time', ok and states(t) == [OFF]
              and max(b - a for a, b in zip([t] + times, times + [time.monotonic()])) < 2.6)
        t = time.monotonic()
        on_tv(STANDBY, '', 0)
        n = subs()
        net.up()
        ok = wait_for(lambda: subs() > n, 5)
        time.sleep(2.5)
        check('back on the network, but in standby: stays off', ok and states(t) == [OFF])
        net.down()
        time.sleep(3)
        check('and gone again: stays off', states(t) == [OFF])

        # ---- an activity wakes it: power on, and an input
        t = time.monotonic()
        p.send('PowerOn', config=cfg)
        p.send('HDMI 1', config=cfg)
        sent = time.monotonic()
        time.sleep(1.2)
        check('PowerOn and HDMI 1: the old state is not their result', not powers(sent))
        tv.switches, tv.register = True, 'refuse'
        on_tv(G4_ON[0], HDMI[2], 15)
        net.up()
        time.sleep(1.5)
        tv.register = 'ok'
        ok = wait_for(lambda: subs() > n + 1, 8)
        time.sleep(0.5)
        check('it starts: not on yet', ok and 'on' not in powers(t))
        for x in G4_ON[1:] + [ACTIVE]:
            tv.say(x)
        check('on, and then on the input asked for', is_now(F, 15) and [x for x in states(t) if x != OFF] in
              ([F], [('on', 0.15, 'Soundbar', None), F]))
        tv.switches = False
        time.sleep(5)  # the plugin looks once more whether the input stays

        # ---- commands around a drop
        n = subs()
        p.send('toast:1', config=cfg)
        wait_for(lambda: tv.toasts, 2)
        net.cut()
        p.send('toast:2', config=cfg)
        p.send('Home', config=cfg)
        t = time.monotonic()
        wait_for(lambda: '2' in tv.toasts and tv.buttons, 5)
        print('  info: two commands right after the connection closed, at the TV: %.2f s' % (time.monotonic() - t))
        p.send('toast:3', config=cfg)
        p.send('Back', config=cfg)
        wait_for(lambda: '3' in tv.toasts, 3)
        net.go.clear()
        p.send('toast:4', config=cfg)
        time.sleep(0.4)
        net.go.set()
        ok = wait_for(lambda: '4' in tv.toasts, 3)
        time.sleep(1)
        check('commands before, in and after a drop: each once', ok and tv.toasts == ['1', '2', '3', '4'] and tv.buttons == ['HOME', 'BACK'])
        check('one more set of subscriptions', subs() == n + 1)
        t = pause()
        p.send('PowerOff', config=cfg)
        wait_for(lambda: tv.got('turnOff', t), 2)
        on_tv(STANDBY, '', 0)
        net.cut()
        check('PowerOff, and the connection closes: off when the TV says so, sent once', is_now(OFF, 5) and states(t) == [OFF]
              and len(tv.got('turnOff', t)) == 1)
        on_tv(ACTIVE, HDMI[1], 15)
        tv.say(ACTIVE)
        tv.show(HDMI[1])
        tv.say_volume(vol(15))
        is_now(F)

        # ---- a command opens the connection, and the TV does not answer the registration
        n, t = subs(), pause()
        tv.register = 'silent'
        net.cut()
        p.send('Home', config=cfg)
        time.sleep(3.6)
        tv.register = 'ok'
        check('a registration without an answer, for a command: given up, connected again', wait_for(lambda: subs() > n, 7))
        is_now(F, 5)
        n, t = len(tv.registers), pause()
        tv.register = 'prompt'
        net.cut()
        p.send('Home', config=cfg)
        ok = wait_for(lambda: len(tv.registers) == n + 1, 3)
        time.sleep(7)
        check('but a prompt on the TV stays, however long', ok and len(tv.registers) == n + 1 and len(tv.srv.open_conns()) == 1)
        tv.register = 'ok'
        n = subs()
        tv.srv.open_conns()[0].send({'type': 'registered', 'id': 'register_0', 'payload': {'client-key': KEY}})
        check('accepted at last: on', wait_for(lambda: subs() == n + 1, 3) and is_now(F, 5))

        # ---- how long the plugin does nothing else while it connects
        def stall(delay, seconds):
            """The longest time from an event to the plugin's answer to it, while the TV comes back"""
            net.down()
            time.sleep(0.5)
            net.delay = delay
            net.up()
            worst, end = 0, time.monotonic() + seconds
            while time.monotonic() < end:
                t, k = time.monotonic(), len(Hub.times)
                event(p, ['devices'])
                wait_for(lambda: len(Hub.times) > k, 6)
                worst = max(worst, time.monotonic() - t)
                time.sleep(0.05)
            net.delay = lambda n: 0
            return worst
        ready = time.monotonic() + 5.5
        slow = stall(lambda n: max(0, ready - time.monotonic()), 8)
        check('a TV that starts, like the G4 (5 s until it takes a connection): %.2f s' % slow, slow < 0.6 and is_now(F, 6))
        slow = stall(lambda n: 1.5 if n % 3 == 2 else 0, 6)
        print('  info: a TV that takes one connection and hangs on the next: %.2f s' % slow)
        is_now(F, 12)
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)


def test_trouble():
    global hub
    os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
    keyfile, pin = os.path.join(WORK, 'data', 'key-' + HOST), os.path.join(WORK, 'data', 'tv-%s.pin' % HOST)
    with open(keyfile, 'w') as f:
        f.write(KEY)
    if os.path.exists(pin):
        os.unlink(pin)
    Hub.devices = [device('1')]
    ids = lambda: [s['device'] for s in reports[-1][1]['states']] if reports else None
    log = lambda: open(os.path.join(WORK, 'plugin.log')).read()

    # ---- a TV that takes the connection, but not the Hub: waits between the attempts get longer (0.2 to 6 s here)
    for how in ('refuse', 'hangup'):
        tv.register = how
        tv.start()
        p = start()
        try:
            wait_for(lambda: tv.registers, 5)
            n = len(tv.srv.conns)
            time.sleep(5)
            n = len(tv.srv.conns) - n
            check('%s: tried again, but not all the time (%d connections in 5 s)' % (how, n), 2 <= n <= 14)
            tv.register = 'ok'
            check('%s: connected when the TV takes it' % how, now('on', 9))
            time.sleep(1.2)  # a connection that lasts
            n = len(tv.subs)
            tv.drop()
            check('%s: and after that a lost connection is made again soon' % how, wait_for(lambda: len(tv.subs) > n, 2))
        finally:
            check('stops on SIGTERM', p.stop() == 0)
            tv.stop()
        reports.clear()

    # ---- another certificate than the pinned one
    with open(pin) as f:
        good = f.read()
    with open(pin, 'w') as f:
        f.write(good[::-1])
    tv.start()
    plain = []
    ws = FakeWsServer(3000, WORK, tls=False, on_text=lambda c, text: plain.append(text))
    n = len(tv.registers)
    p = start()
    try:
        ok = wait_for(lambda: 'another key than' in log(), 5)
        time.sleep(5)
        said = log().count('another key than')
        check('another certificate: the log says why there is no state, not again and again (%d)' % said, ok and 1 <= said <= 2)
        check('the key is not sent to it, unknown', len(tv.registers) == n and now('unknown', DOUBT + 2))
        check('nor over the port without encryption, by itself', not plain)
        ws.srv.shutdown(socket.SHUT_RDWR)
        ws.srv.close()
        with open(pin, 'w') as f:
            f.write(good)
        check('the right one again: on', now('on', 9))
        with open(pin, 'w') as f:
            f.write(good[::-1])
        tv.say(STANDBY)
        now('off')
        tv.state = ACTIVE
        tv.drop()
        check('off, then it is there with another certificate: not known, instead of off for ever', now('unknown', DOUBT + 4))
        with open(pin, 'w') as f:
            f.write(good)
        check('and the right one: on', now('on', 9))

        # ---- the Hub is gone, and comes back
        os.unlink(hub_path)
        tv.say(STANDBY)
        time.sleep(3)
        t = time.monotonic()
        hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub.bind(hub_path)
        threading.Thread(target=hub_read, daemon=True).start()
        check('the Hub was gone: told what it missed', wait_for(lambda: powers(t) == ['off'], 2))
        tv.say(ACTIVE)
        now('on')

        # ---- the log
        cfg = {'host': HOST}
        p.send('text:my secret words', config=cfg)
        wait_for(lambda: tv.got('insertText', t), 2)
        tv.drop()
        p.send('text:my secret words', config=cfg)
        time.sleep(1)
        check('neither the key nor typed text in the log', tv.got('insertText', t) and KEY not in log() and 'secret words' not in log())

        # ---- the Hub's list with config_changed: read at the event, and every 10 minutes (10 s here)
        now('on', 5)
        subs, regs = len(tv.subs), len(tv.registers)
        event(p, ['devices'])
        time.sleep(0.5)
        n = Hub.asked
        Hub.devices = [device('1'), device('2')]
        t = time.monotonic()
        event(p, ['devices'])
        check('event: read at once and used', wait_for(lambda: ids() == ['1', '2'], 3) and Hub.asked == n + 1 and Hub.times[-1] - t < 0.3)
        Hub.devices = [device('2')]
        last = Hub.times[-1]
        time.sleep(4)
        check('no reading in between', Hub.asked == n + 1)
        check('event lost: found by the long timer', wait_for(lambda: Hub.asked > n + 1, 9) and 9.5 <= Hub.times[-1] - last <= 11.5
              and wait_for(lambda: ids() == ['2'], 3))
        n, Hub.mode, Hub.devices = Hub.asked, 'slow', [device('2'), device('old')]
        event(p, ['devices'])
        wait_for(lambda: Hub.asked > n, 2)
        Hub.mode, Hub.devices = 'ok', [device('1')]
        t = time.monotonic()
        event(p, ['devices'])
        ok = wait_for(lambda: ids() == ['1'], 4)
        time.sleep(2.5)
        check('an event during a slow read: only the new list counts', ok and not any('old' in [s['device'] for s in m['states']] for x, m in reports))
        for mode in ('error', 'cut'):
            n, Hub.mode, Hub.devices = Hub.asked, mode, []
            event(p, ['devices'])
            wait_for(lambda: Hub.asked > n, 2)
            time.sleep(1.2)
            ok = ids() == ['1']
            Hub.mode, Hub.devices = 'ok', [device('1')]
            check('%s: the known device stays, read again after 5 s' % mode, ok and wait_for(lambda: Hub.asked > n + 1, 7)
                  and 4.5 <= Hub.times[-1] - Hub.times[-2] <= 7)
        check('the connection to the TV was left alone', len(tv.subs) == subs and len(tv.registers) == regs)
    finally:
        check('stops on SIGTERM', p.stop() == 0)

    # ---- an older TV, without encryption
    tv.stop()
    os.unlink(pin)
    reports.clear()
    tv.srv = FakeWsServer(3000, WORK, tls=False, on_text=tv.on_text)
    p = start()
    try:
        check('an older TV with only the port without encryption: on', now('on', 9))
        n = len(tv.subs)
        time.sleep(1.2)
        tv.drop()
        check('and connected again', wait_for(lambda: len(tv.subs) > n, 3))
    finally:
        check('stops on SIGTERM', p.stop() == 0)

    # ---- without config_changed: every minute (1 s here)
    reports.clear()
    p = start({'HARMONY_EVENTS': ''})
    try:
        now('on', 8)

        def gaps(secs, wake):
            """The times between the readings, the last one until now"""
            n, end = len(Hub.times) - 1, time.monotonic() + secs
            while time.monotonic() < end:
                if wake:
                    event(p, ['activities'])
                time.sleep(0.1)
            t = Hub.times[n:]
            return [b - a for a, b in zip(t, t[1:])], time.monotonic() - t[-1]
        # the plugin looks at the timer when something wakes it and at least every second: up to a second late
        g, last = gaps(10, False)
        check('no config_changed: read on the short timer, at most a second late (%s)' % ' '.join('%.1f' % x for x in g),
              len(g) >= 4 and min(g) >= 0.9 and max(g + [last]) <= 2.5)
        # woken all the time (by an event about something else) it is on time
        g, last = gaps(6, True)
        check('and on time when awake (%s)' % ' '.join('%.1f' % x for x in g), len(g) >= 4 and min(g) >= 0.9 and max(g + [last]) <= 1.4)
        Hub.devices = [device('1'), device('2')]
        check('and used', wait_for(lambda: ids() == ['1', '2'], 4))
    finally:
        check('stops on SIGTERM', p.stop() == 0)


def consistent():
    """In every report of a part"""
    all_states = [s for _, m in reports for s in m['states']]
    check('off or unknown never comes with a volume, input or app; available only when known (%d)' % len(all_states), all(
        (s['power'] == 'on' or (s['volume'], s['input'], s['app']) == (None,) * 3) and s['available'] == (s['power'] != 'unknown') for s in all_states))
    gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
    check('never two reports within a second', min(gaps, default=9) >= 1.0)


for name, part in (('power', test_power), ('volume', test_volume), ('input', test_input), ('together', test_together), ('trouble', test_trouble)):
    if PART in ('', name):
        if tv.srv:
            tv.stop()
        tv = TV()
        reports.clear()
        part()
        consistent()
print('lg-webos state%s: %s' % (' ' + PART if PART else '', 'all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
