#!/usr/bin/env python3
"""lg-webos: the power and volume reported to the Hub, against a fake webOS TV on 127.0.0.1:3001 and a fake Hub.
The messages of the TV are those of an LG G4 (OLED77G45LW, webOS 26), its waits are shorter. Built with
short times, see scripts/run_host_tests.sh. PART=power or PART=volume:
one of the two. Usage: test_state.py <binary> <work dir>"""
import http.server, json, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
PART = os.environ.get('PART', '')
KEY, HOST = 'c0ffee-key-1234', '127.0.0.1'
POWER = 'ssap://com.webos.service.tvpower/power/getPowerState'
VOLUME = 'ssap://audio/getVolume'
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


class TV:
    """volume: the answer to getVolume, None: 404, 'silent': none. state: the answer to getPowerState, None: 404. register: ok, silent, prompt or refuse"""
    def __init__(self):
        self.state, self.register, self.key_ok = ACTIVE, 'ok', True
        self.registers, self.subs, self.reads, self.uris = [], [], [], []
        self.volume, self.vsubs, self.vreads = vol(12), [], []
        self.srv = None

    def start(self):
        self.srv = FakeWsServer(3001, WORK, tls=True, on_text=self.on_text)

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
            return
        m = json.loads(text)
        reply = lambda payload, kind='response', **more: c.send(dict({'type': kind, 'id': m['id'], 'payload': payload}, **more))
        if m['type'] == 'register':
            self.registers.append(time.monotonic())
            if self.register == 'silent':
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

    def got(self, end, since):
        return [u for t, u in self.uris if t > since and u.endswith(end)]


class Hub(http.server.BaseHTTPRequestHandler):
    devices, asked = [], 0

    def do_GET(self):
        Hub.asked += 1
        body = json.dumps({'devices': Hub.devices}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


def device(i, host=HOST, source='plugin'):
    return {'id': i, 'plugin': 'lg-webos', 'stateSource': source, 'config': {'host': host},
            'commands': [{'name': 'Home', 'keyCode': 'PLUGIN:lg-webos:Home'}]}


reports = []  # (time, the datagram)


def hub_read():
    while True:
        m = json.loads(hub.recv(8192))
        if 'reporter' in m:
            reports.append((time.monotonic(), m))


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
            'device': '1', 'available': True, 'power': 'on', 'input': None, 'volume': 0.12, 'muted': None, 'playing': None, 'app': None})
        check('both devices with this TV, not another TV', [s['device'] for s in m['states']] == ['1', '2'] and p.logged('not of 127.0.0.9'))
        check('one subscription', len(tv.subs) == 1)
        check('no input asked', not [u for _, u in tv.uris if 'Foreground' in u or 'ExternalInput' in u])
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
        check('mute: the volume stays, mute is not reported', vol_now(0.11) and reports[-1][1]['states'][0]['muted'] is None)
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
        check('G4 external_arc (Theatre Quad), its counter 0 to 3: not known', ok and vol_now(None) and set(volumes(t)) == {None})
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
        check('no input asked', not [u for _, u in tv.uris if 'Foreground' in u or 'ExternalInput' in u])
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)


for name, part in (('power', test_power), ('volume', test_volume)):
    if PART in ('', name):
        if tv.srv:
            tv.stop()
        tv = TV()
        reports.clear()
        part()
print('lg-webos state%s: %s' % (' ' + PART if PART else '', 'all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
