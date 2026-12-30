#!/usr/bin/env python3
"""wled against fake WLED controllers (WebSocket and HTTP on one port, as the real one) and a fake
Hub (its device list and its report socket). PART=commands, colours, outages, waiting, firmware or rules runs one part
(scripts/run_host_tests.sh has the short times they are built with).
Usage: test_fake_wled.py <binary> <work dir>"""
import http.server, json, math, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
sys.stdout.reconfigure(line_buffering=True)
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402
from fake_hub import check_rules  # noqa: E402

BIN, WORK, PART = sys.argv[1], sys.argv[2], os.environ.get('PART', '')
HUB_PORT = int(os.environ.get('HUB_PORT', '18091'))
BASE = HUB_PORT + 10
os.makedirs(WORK, exist_ok=True)

# 0 Solid ... 9; 4, 5 and the last are free places, as on a real one
EFFECTS = ['Solid', 'Blink', 'Breathe@!;!;!', 'Wipe', 'RSVD', '-', 'RSVD too', 'Rain "x" [1],{2}', 'Fire', 'RSVD']
# 2D only: 3 and 7. 0 has none, 8 has a colon and numbers elsewhere
FLAGS = ['', '!;!;!;01', '2,1;2;;1;m12=2', '!;1;1;2;1', '', '', '', 'x;;!;02', 'Speed 2;!,!;!;12;sx=2', '']
PRESETS = {'0': {}, '1': {'n': 'Movie "2":{', 'on': True, 'bri': 40, 'seg': [{'id': 0, '9': {'7': 1}}]}, '4': {'n': 'TV'}, '12': {'playlist': {'ps': [1, 4]}},
           '250': {'n': 'Last'}, '251': {'n': 'not one'}}


class Nobody:
    def send(self, text):
        pass


NOBODY = Nobody()


class FakeWled(FakeWsServer):
    """The parts of WLED 0.14 to 16 the plugin uses: a full state when a client connects, after every
    change and for {"v":true}, and the three lists over HTTP, whose connection it leaves open."""

    def __init__(self, port, **state):
        self.port, self.got, self.gets, self.slow_state, self.mute, self.stale, self.busy = port, [], [], 0, False, None, 0
        self.presets, self.effects, self.pmt, self.status, self.pad = PRESETS, EFFECTS, 0, '200 OK', 0
        self.state = dict({'on': True, 'bri': 128, 'ps': -1, 'pl': -1, 'fx': 0, 'fx0': 7, 'sel': 1, 'col': [255, 160, 0], 'col0': [0, 0, 255]}, **state)
        self.hang = self.kick = False   # hang: takes a request for a list and never answers. kick: closes every connection at once
        self.cool = self.lazy = 0   # lazy: a preset is loaded so long after its answer
        self.matrix = False
        self.other = self.ignored = 0
        self.no_flags = False
        self.older, self.lose, self.wrong, self.asked = 0, 0, [], 0
        self.busy_first = False   # no memory for the state of a new connection
        self.told_busy = False   # it did what it was told, but had no memory to say so
        self.stall, self.hang_first = [], 0
        self.passed_over = 0   # so many questions for its state are not answered
        self.hung, self.hung_in = None, False
        self.hush, self.slow_cut = False, 0
        self.lag, self.marks, self.cut = 0, 0, 0   # cut: so many lists of the flags end too soon
        self.deaf = False    # without power, its connections still open
        self.colours, self.lc, self.lc0, self.older_lc = True, 1, 1, False   # older_lc: only in "info", as to 0.15
        super().__init__(port, WORK, tls=False, on_open=self._open, on_text=self._text)

    def full(self):
        s = self.state
        # another segment comes first and its name looks like JSON
        segs = [{'id': 0, 'sel': s['sel'] == 0, 'on': False, 'bri': 1, 'fx': s['fx0'], 'n': '"bri":3,"on":false}],{'}, {'id': 1, 'sel': s['sel'] == 1, 'on': True, 'bri': 255, 'fx': s['fx'], 'n': 'x' * self.pad}]
        for seg, col, lc in zip(segs, (s['col0'], s['col']), (self.lc0, self.lc)):
            seg['col'] = [col, [0, 0, 0], [0, 0, 0]] if self.colours else []
            if not self.older_lc:
                seg['lc'] = lc
        return json.dumps({'state': {'on': s['on'], 'bri': s['bri'], 'transition': 7, 'ps': s['ps'], 'pl': s['pl'], 'nl': {'on': False, 'dur': 60}, 'mainseg': 1, 'seg': segs},
                           'info': {'ver': '16.0.0', 'fxcount': len(EFFECTS), 'fs': {'u': 12, 't': 983, 'pmt': self.pmt}, 'name': 'pmt',
                                    'leds': dict({'count': 30, 'lc': self.lc0 | self.lc, 'seglc': [self.lc0, self.lc]}, **({'matrix': {'w': 8, 'h': 8}} if self.matrix else {}))}}, separators=(',', ':'))

    def _open(self, c):
        if self.kick:
            c.close()
            return
        if self.hang_first:   # nothing of this connection arrives
            self.hang_first -= 1
            self.hung = c
            return
        time.sleep(self.slow_state)
        if not self.mute:
            c.send('{"error":3}' if self.busy_first else self.full())

    def tell(self):
        if self.hush:
            return
        for c in self.open_conns():
            if c is not self.hung:
                c.send(self.full())

    def set(self, **state):
        self.state.update(state)
        self.tell()

    def _text(self, c, text):
        if c is self.hung:   # nothing of this connection arrives any more, at one end or both
            if self.hung_in:
                return
            c = NOBODY
        if self.hush:   # it does what it is told, but nothing it says arrives
            c = NOBODY
        if text == 'p':
            if not self.mute and not self.deaf:
                self.marks += 1
                c.send('pong')
            return
        j = json.loads(text)
        if self.lag and 'v' not in j and not self.mute and not self.deaf:   # all it says is late, a state from before too
            old = self.full()
            time.sleep(self.lag)
            c.send(old)
        if self.mute or self.deaf:
            self.ignored += 'v' not in j
            return
        if self.busy:
            self.busy -= 1
            if self.stale and 'v' not in j:
                c.send(self.stale)
            c.send('{"error":3}')
            return
        if j == {'v': True}:
            self.asked = time.monotonic()
            if self.passed_over:
                self.passed_over -= 1
            else:
                c.send(self.full())
            return
        if j.pop('nl', None) != ({} if 'bri' in j else None):   # WLED 16 needs it with a brightness
            self.wrong.append(text)
        if self.lose:   # as 0.14 without memory: not a word
            self.lose -= 1
            return
        if 'PL=' in j.get('win', ''):   # the older form
            j['ps'] = int(j.pop('win')[3:])
            self.older += 1
        elif 'ps' in j and j['ps'] == self.state['ps'] and self.lazy:
            c.send('{"success":true}')
            return
        self.got.append(j)
        if 'ps' in j and self.lazy:
            c.send('{"success":true}')
            threading.Timer(self.lazy, self.load, (j['ps'],)).start()
            return
        if 'seg' in j and j['seg'].get('id', self.state['sel']) is None and j.get('on', self.state['on']) == self.state['on']:
            c.send('{"success":true}')   # none is selected: it does nothing
            return
        if self.stale:   # one that was on its way when the command came
            c.send(self.stale)
        if self.cool:   # as the real one: told at most once a second, and only a preset is answered at once
            if 'ps' in j:
                c.send('{"success":true}')
            threading.Timer(self.cool, self.tell).start()
        s = self.state
        if j.get('on') == 't':
            s['on'] = not s['on']
        elif 'on' in j:
            s['on'] = j['on']
        if 'bri' in j:
            s['bri'] = j['bri']
        if self.other:
            s['bri'] = self.other
        if 'fx' in j.get('seg', {}):   # without an id: the selected ones
            seg = j['seg'].get('id', s['sel'])
            if seg is not None:
                s['fx' if seg else 'fx0'] = j['seg']['fx']
        if 'col' in j.get('seg', {}):
            seg = j['seg'].get('id', s['sel'])
            if seg is not None:
                s['col' if seg else 'col0'] = j['seg']['col'][0]
        if 'ps' in j:
            if not self.cool:
                c.send(self.full())   # loaded a moment later
            time.sleep(0.05)
            playlist = 'playlist' in self.presets.get(str(j['ps']), {})   # "ps" is then the preset it shows
            s['ps'], s['pl'] = (1, j['ps']) if playlist else (j['ps'], -1)
            s['fx'] = self.presets.get(str(j['ps']), {}).get('fx', s['fx'])
        if self.told_busy:
            c.send('{"error":3}')
        elif not self.cool:
            self.tell()

    def load(self, n):
        if 'bri' in self.presets[str(n)]:   # else it changes nothing that counts, and is not told
            self.set(on=self.presets[str(n)]['on'], bri=self.presets[str(n)]['bri'], ps=n, pl=-1)

    def _serve(self, raw):
        head = b''
        while b'\r\n\r\n' not in head:
            head = raw.recv(2048, socket.MSG_PEEK)
            if not head:
                return
        path = head.split(b' ')[1].decode()
        if path == '/ws' and self.status != 'no ws':
            super()._serve(raw)
            return
        raw.recv(len(head))
        self.gets.append(path)
        self.kept = getattr(self, 'kept', []) + [raw]   # not closed
        if self.hang or path in self.stall:   # stall: only this one request
            if not self.hang:
                self.stall.remove(path)
            return
        body = json.dumps({'/presets.json': self.presets, '/json/eff': self.effects, '/json/fxdata': FLAGS}.get(path, {}), separators=(',', ':')).replace(',"4"', ' ' * 3000 + ',"4"').encode()
        status = self.status
        if self.no_flags and path == '/json/fxdata':
            status, body = '501 Not Implemented', b'{"error":4}'
        if self.cut and path == '/json/fxdata':
            self.cut -= 1
            time.sleep(self.slow_cut)
            try:
                raw.sendall(b'HTTP/1.0 200 OK\r\n\r\n' + body[:body.index(b'x;;')])
                raw.shutdown(socket.SHUT_RDWR)
            except OSError:   # the plugin did not wait for it
                pass
            return
        raw.sendall(('HTTP/1.0 %s\r\nContent-Length: %d\r\n\r\n' % (status, len(body))).encode())
        try:
            for i in range(0, len(body), 700):
                raw.sendall(body[i:i + 700])
        except OSError:   # the plugin did not wait for the rest
            pass

    def stop(self):
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()
        for c in self.open_conns():
            c.close()

    def take(self, n=1, timeout=2.0):
        """The next n commands that arrived"""
        wait_for(lambda: len(self.got) >= n, timeout)
        out, self.got = self.got, []
        return out


LIST_OLD = 0.5   # older than PRESETS_MS of the test build


class HubApi(http.server.BaseHTTPRequestHandler):
    devices, asked, slow = [], 0, 0

    def do_GET(self):
        HubApi.asked += 1
        body = json.dumps({'devices': [{'id': '1', 'name': 'TV', 'plugin': 'wiim', 'config': {'host': '127.0.0.1'}, 'commands': []}] + HubApi.devices}, indent=1).encode()
        time.sleep(HubApi.slow)   # what was changed meanwhile is not in it
        self.send_response(200)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi).serve_forever, daemon=True).start()
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_path):
    os.unlink(hub_path)
hub.bind(hub_path)
reports, replies = [], {}


def hub_reads():
    while True:
        j = json.loads(hub.recv(65536))
        if 'reporter' in j:
            reports.append((time.monotonic(), j))
        else:
            replies[j['id']] = j


threading.Thread(target=hub_reads, daemon=True).start()


def dev(i, port, source='plugin', **cfg):
    return {'id': i, 'name': 'Light', 'plugin': 'wled', 'stateSource': source, 'config': dict({'host': '127.0.0.1', 'port': port}, **cfg), 'commands': [{'name': 'PowerOn'}]}


def state(i):
    """What the last report says of a device"""
    for s in (reports[-1][1]['states'] if reports else []):
        if s['device'] == i:
            return s


def shows(i, timeout=3.0, **want):
    return bool(wait_for(lambda: state(i) and all(state(i)[k] == v for k, v in want.items()), timeout))


count = 0


def cmd(name, i='21', port=None, action='tap', host='127.0.0.1', cfg=None, **more):
    global count
    count += 1
    # as the Hub sends it: always with a value, the address only in the device's settings
    more = dict({'value': 0, 'device_name': 'Light', 'hub_name': 'Hub'}, **more)
    if more['value'] is None:
        del more['value']
    p.send(name, action, id='r%d' % count, device_id=i, config=dict({'host': host, 'port': port or BASE}, **(cfg or {})), **more)
    return 'r%d' % count


def reply(r, timeout=2.5):
    return wait_for(lambda: replies.get(r), timeout) or {}


def start():
    return Plugin(BIN, WORK, 'wled', {'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_EVENTS': 'config_changed'})


def saved(what='devices'):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': 'config_changed', 'data': {'files': [what]}}).encode(), p.sock)
    s.close()


def commands():
    global p
    w = FakeWled(BASE)
    HubApi.devices = [dev('21', BASE), dev('22', BASE + 9, source='ha'), dict(dev('23', 0), config={'ip_address': '127.0.0.1', 'port': BASE})]
    p = start()
    check('the state is reported without a command', shows('21', available=True, power='on', level=0.5))
    check('a device without "stateSource": "plugin" is left out', state('22') is None and state('1') is None)
    check('an address as "ip_address"', shows('23', available=True))
    r = cmd('PowerOff')
    check('PowerOff', w.take() == [{'on': False}] and reply(r).get('ok') is True and shows('21', power='off', level=None))
    cmd('PowerOn')
    check('PowerOn', w.take() == [{'on': True}] and shows('21', power='on', level=0.5))
    cmd('PowerToggle')
    check('PowerToggle', w.take() == [{'on': 't'}] and shows('21', power='off'))
    cmd('BrightnessDown')
    check('Down on a dark light sends nothing', w.take(timeout=0.4) == [])
    cmd('BrightnessUp')
    check('Up on a dark light: on, as bright as it was', w.take() == [{'on': True, 'bri': 128}])
    for a in ('press', 'repeat', 'repeat', 'release'):
        cmd('BrightnessUp', action=a, cfg={'brightness_step': 10})
    check('held Up: a step on press and each repeat', [j['bri'] for j in w.take(3)] == [154, 180, 206])
    cmd('BrightnessDown')
    check('the step is 5 % when none is set', w.take() == [{'on': True, 'bri': 193}])
    for _ in range(3):
        cmd('BrightnessUp', cfg={'brightness_step': 40})
    check('Up ends at the brightest', [j['bri'] for j in w.take(3)] == [255, 255, 255] and shows('21', level=1))
    for v in (8, 2):
        time.sleep(0.3)   # so soon after a command a state does not count
        w.set(bri=v)
        time.sleep(0.1)
        cmd('BrightnessDown')
        check('Down from %d does not switch the light off' % v, w.take() == [{'on': True, 'bri': min(v, 3)}])
    check('dimmest: 1 %, not 0', shows('21', power='on', level=0.01))

    cmd('Brightness', value=7)
    check('the slider sets the brightness', w.take() == [{'on': True, 'bri': 18}] and shows('21', level=0.07))
    cmd('Brightness', value=0)
    check('the slider at 0 switches off', w.take() == [{'on': False}] and shows('21', power='off'))
    bad = []
    for v in range(1, 101):
        cmd('Brightness', value=v)
        got = w.take()[0]['bri']
        if (got * 100 + 127) // 255 != v and v != 1:
            bad.append(v)
    check('every percent comes back as the same one', not bad and shows('21', level=1))
    r = cmd('Brightness', value=None)
    check('the slider without a value is refused', reply(r).get('ok') is False and w.take(timeout=0.3) == [])

    r = cmd('Preset', value=3, option='Preset 4')
    check('a preset by its option', w.take() == [{'ps': 4}] and reply(r).get('ok') is True)
    check('the list was read once, only when it was needed', w.gets == ['/presets.json'])
    r = cmd('Preset', value=1, option='Preset 2')
    check('a preset that does not exist is refused', reply(r).get('ok') is False and 'preset' in reply(r)['reason'] and w.take(timeout=0.3) == [])
    cmd('Preset12')
    cmd('Preset:1')
    check('presets by number', w.take(2) == [{'ps': 12}, {'ps': 1}])
    seen = []
    for c in ['PresetNext'] * 4 + ['PresetPrevious'] * 2:
        cmd(c)
        seen += [j['ps'] for j in w.take()]
    check('next and previous go over the numbers without a preset, round the end', seen == [4, 12, 250, 1, 250, 12])
    time.sleep(1.6)
    w.set(ps=-1, pl=-1, bri=99)
    time.sleep(0.1)
    cmd('PresetNext')
    check('the next preset follows the last one also after a change by hand', w.take() == [{'ps': 250}])
    time.sleep(1.6)
    w.set(ps=4, pl=-1)
    time.sleep(0.1)
    cmd('PresetNext')
    check('and one chosen elsewhere', w.take() == [{'ps': 12}])
    time.sleep(1.6)
    w.tell()
    time.sleep(0.1)
    cmd('PresetNext')
    check('a playlist is left for the one after it, not after the one it shows', w.take() == [{'ps': 250}])
    cmd('PresetNext', action='press')
    r = [cmd('PresetNext', action=a) for a in ('repeat', 'repeat', 'release')]
    check('held: once, and the rest is answered', len(w.take(2, 0.6)) == 1 and all(reply(x).get('ok') is True for x in r))
    cmd('Preset4')
    w.take()
    w.presets = dict(PRESETS, **{'3': {'n': 'New'}})   # WLED tells nobody
    r = cmd('Preset3')
    check('a preset saved a moment ago is found', w.take() == [{'ps': 3}] and reply(r).get('ok') is True)
    w.presets = {'0': {}, '7': {'n': 'New'}}
    time.sleep(LIST_OLD)
    cmd('PresetNext')
    check('presets saved in WLED meanwhile are read again', w.take() == [{'ps': 7}])
    w.presets = {'0': {}}
    time.sleep(LIST_OLD)
    r = cmd('PresetNext')
    check('a light without presets says so', reply(r).get('ok') is False and w.take(timeout=0.2) == [])
    w.status = '401 Unauthorized'
    time.sleep(LIST_OLD)
    r, r2 = cmd('PresetNext'), cmd('Preset5')
    check('a list that is refused: next fails, a number still goes out', reply(r).get('ok') is False and reply(r2).get('ok') is True and w.take() == [{'ps': 5}])
    w.status, w.presets = '200 OK', PRESETS
    cmd('Preset4')
    check('and the list is asked for again', w.take() == [{'ps': 4}] and w.gets.count('/presets.json') >= 5)

    seen = []
    for c in ['EffectNext'] * 7 + ['EffectPrevious'] * 7:
        cmd(c)
        seen += [j['seg']['fx'] for j in w.take()]
    check('effects of the selected segment, over the free places and those for a matrix, both ways', seen == [1, 2, 6, 8, 0, 1, 2, 1, 0, 8, 6, 2, 1, 0])
    check('the effects are read once', w.gets.count('/json/eff') == 1)
    time.sleep(0.3)
    w.set(fx=7)
    time.sleep(0.3)
    cmd('EffectNext')
    check('from an effect chosen elsewhere', w.take() == [{'seg': {'fx': 8}}])
    for sel, fx, want in ((0, 'fx0', {'fx': 8}), (None, 'fx', {'id': 1, 'fx': 0})):
        time.sleep(0.3)
        w.set(sel=sel, fx0=7, fx=8)
        time.sleep(0.1)
        cmd('EffectNext')
        check('the effect of %s' % ('another segment that is selected' if sel == 0 else 'the main segment when none is'), w.take() == [{'seg': want}] and w.state[fx] == want['fx'])
    w.state['sel'] = 1

    t = time.monotonic()
    w.set(on=True, bri=51)
    check('a change made elsewhere is reported', shows('21', level=0.2) and time.monotonic() - t < 1.8)
    w.pad = 15000
    w.set(bri=102)
    check('a long message', shows('21', level=0.4))
    for c in w.open_conns():   # in several frames with a ping between them, as a WLED short of memory sends it
        w.state['bri'] = 153
        text = w.full().encode()
        with c.lock:
            for k, i in enumerate(range(0, len(text), 5000)):
                part = text[i:i + 5000]
                head = bytes([(0 if k else 1) | (0x80 if i + 5000 >= len(text) else 0), 126]) + len(part).to_bytes(2, 'big')
                c.sock.sendall(head + part[:900])
                time.sleep(0.05)
                c.sock.sendall(part[900:] + (b'\x89\x01x' if i + 5000 < len(text) else b''))
    check('and one in several frames', shows('21', level=0.6) and len(w.conns) == 2)
    w.pad = 40000
    w.tell()
    check('one that is too long is noticed', wait_for(lambda: p.logged('sends more than')))
    w.pad = 0
    wait_for(lambda: len(w.open_conns()) == 2)
    time.sleep(0.2)
    w.set(bri=9999)
    check('a brightness that cannot be is limited', shows('21', level=1))
    w.set(bri=102)
    time.sleep(1.2)
    # a state from before the command, that crosses it: the slider must not jump back
    n = len(reports)
    w.stale = w.full()
    cmd('Brightness', value=80)
    w.take()
    time.sleep(1.5)
    w.stale = None
    check('a state that crossed the command is not shown', {s['level'] for _, r in reports[n:] for s in r['states']} == {0.8})
    w.set(fx=0)
    time.sleep(0.3)
    w.stale, w.cool, fx, r = w.full(), 0.5, [], []
    for _ in range(3):
        r.append(cmd('EffectNext'))
        fx += [j['seg']['fx'] for j in w.take()]
    w.stale, w.cool = None, 0
    time.sleep(0.8)
    check('nor does the next effect start from it, or fail', fx == [1, 2, 6] and all(reply(x).get('ok') is True for x in r))
    w.busy = 2   # the command and the first question after it are lost
    r = cmd('Brightness', value=30)
    check('a command WLED had no memory for fails', reply(r).get('ok') is False and 'WLED' in reply(r)['reason'])
    n = len(reports)
    time.sleep(2.2)
    check('and the Hub is not told that it was', {s['level'] for _, r in reports[n:] for s in r['states']} == {0.8} and w.take(timeout=0) == [])
    w.stale, w.busy = w.full(), 1   # one from before the command comes first
    r = cmd('Brightness', value=30)
    check('a state from before the command does not confirm it', reply(r).get('ok') is False)
    w.stale = None
    w.set(fx=2147483647)
    time.sleep(0.3)
    cmd('EffectNext')
    check('an effect that cannot be', w.take() == [{'seg': {'fx': 1}}])
    for v in range(20, 60):
        cmd('Brightness', value=v)
        time.sleep(0.02)
    got = w.take(40)
    check('a dragged slider ends at its last value', got[-1] == {'on': True, 'bri': 150} and shows('21', level=0.59))
    gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
    check('never two reports within a second', min(gaps) >= 0.9)
    check('a report at least every heartbeat', max(gaps) < 2.6)

    for c, why in (('Nonsense', 'command'), ('Preset', 'preset'), ('PresetX', 'preset'), ('Preset251', 'preset')):
        r = cmd(c)
        check('%s is refused' % c, reply(r).get('ok') is False and why in reply(r)['reason'])
    r = cmd('PowerOn', host='')
    check('a device without an address is refused', reply(r).get('ok') is False)
    r = cmd('BrightnessUp', action='repeat', ts=int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 1500)
    check('a repeat that waited too long is dropped', reply(r).get('ok') is False and w.take(timeout=0.2) == [])


def near(i, field, want, timeout=3.0):
    """Whether the last report has this one of White and Color, and not the other one"""
    # neighbouring whites have the same colour. The Hub's remotes let it be 0.02 off
    other, off = 'hue' if field == 'color_temp' else 'color_temp', 0.01 if field == 'color_temp' else 0.003
    return bool(wait_for(lambda: state(i) and state(i)[field] is not None and abs(state(i)[field] - want) < off and state(i)[other] is None, timeout))


def neither(i, timeout=3.0):
    return bool(wait_for(lambda: state(i) and state(i)['available'] and state(i)['color_temp'] is None and state(i)['hue'] is None, timeout))


def colours():
    global p
    w = FakeWled(BASE)
    HubApi.devices = [dev('21', BASE)]
    p = start()
    check('the colour is reported without a command', near('21', 'hue', 37.65 / 360))
    r = cmd('White', value=2700)
    got = w.take()
    check('White: one colour, the light is switched on', got == [{'on': True, 'seg': {'col': [[255, 167, 87]]}}] and reply(r).get('ok') is True)
    check('and it is shown as a white', near('21', 'color_temp', 700 / 4500))
    # the numbers of WLED's own colorKtoRGB()
    bad = []
    for k in range(2000, 6501, 50):
        cmd('White', value=k)
        r, g, b = w.take()[0]['seg']['col'][0]
        want = (255, round(99.4708025861 * math.log(k / 100) - 161.1195681661), round(138.5177312231 * math.log(k / 100 - 10) - 305.0447927307))
        if max(abs(x - min(255, y)) for x, y in zip((r, g, b), want)) > 2:
            bad.append((k, (r, g, b), want))
    check('every white is the one WLED mixes %s' % bad[:3], not bad)
    for k in (2000, 3010, 6500):
        cmd('White', value=k)
        w.take()
        check('%d K comes back as the same white' % k, near('21', 'color_temp', (k - 2000) / 4500))
    for d, rgb in ((0, [255, 0, 0]), (30, [255, 128, 0]), (60, [255, 255, 0]), (120, [0, 255, 0]), (240, [0, 0, 255]), (330, [255, 0, 127]), (360, [255, 0, 0])):
        r = cmd('Color', value=d)
        check('%d degrees' % d, w.take() == [{'on': True, 'seg': {'col': [rgb]}}] and reply(r).get('ok') is True and near('21', 'hue', d % 360 / 360))
    time.sleep(0.6)
    for col, field, want in (([255, 228, 206], 'color_temp', 0.664), ([128, 114, 103], 'color_temp', 0.66), ([255, 255, 255], 'color_temp', 1), ([0, 40, 0], 'hue', 1 / 3),
                             ([255, 128, 128], 'hue', 0)):
        w.set(col=col)
        check('%s chosen elsewhere' % col, near('21', field, want))
    w.set(col=[0, 0, 0])
    check('black is neither', neither('21'))
    w.set(col=[255, 0, 0])
    near('21', 'hue', 0)
    w.set(col=[0, 0, 0, 255])   # its white LED alone
    check('nor is the white LED of a light that has one', neither('21'))
    w.set(col=[10, 200, 10, 0])
    check('the colour of such a light', near('21', 'hue', 1 / 3))
    w.colours = False
    w.set(bri=99)
    check('a light that says no colour', neither('21') and shows('21', power='on', level=0.39))
    w.colours = True
    w.set(col=[255, 0, 0])
    near('21', 'hue', 0)
    cmd('PowerOff')
    check('off: no colour', w.take() == [{'on': False}] and shows('21', power='off') and neither('21'))
    cmd('Color', value=120)
    check('a colour switches the light on', w.take() == [{'on': True, 'seg': {'col': [[0, 255, 0]]}}] and shows('21', power='on') and near('21', 'hue', 1 / 3))
    cmd('PowerOff')
    cmd('Color', value=120)
    cmd('BrightnessDown')
    check('a step right after it goes on from there', [j.get('bri') for j in w.take(3)] == [None, None, round(w.state['bri'])] and w.state['on'])
    time.sleep(0.6)
    w.set(col=[255, 0, 0])
    time.sleep(0.3)
    for on, value, why in ((True, 120, 'another colour'), (False, 120, 'another colour, off'), (False, 0, 'the colour it has, off')):
        w.set(on=on)
        time.sleep(0.4)
        w.lose = 1   # not a word
        r = cmd('Color', value=value)
        check('one that was lost: %s' % why, reply(r).get('ok') is False and w.take(timeout=0) == [] and w.state['on'] == on)
    w.set(on=True)
    time.sleep(0.4)
    r = cmd('Color', value=0)
    check('the colour it has', reply(r).get('ok') is True and len(w.take()) == 1)
    time.sleep(0.4)
    w.lose = 1
    r = cmd('EffectNext')
    check('an effect that was lost', reply(r).get('ok') is False)
    cmd('Preset4')
    w.take()
    time.sleep(1.8)
    w.busy = 2
    r = [cmd('Color', value=120), cmd('Preset1')]
    check('a colour and a preset that were lost', all(reply(x).get('ok') is False for x in r) and w.state['col'] == [255, 0, 0])
    w.busy = 0
    time.sleep(1.2)
    n, w.state['bri'] = len(reports), 60   # changed elsewhere: told late, with the colour from before the command
    late, w.cool = w.full(), 1
    t = threading.Timer(0.3, lambda: [c.send(late) for c in w.open_conns()])
    t.start()
    r = cmd('Color', value=120)
    check('another brightness that comes late does not bring the old colour back', reply(r).get('ok') is True and near('21', 'hue', 1 / 3)
          and not any(s['hue'] == 0 and s['level'] == 0.24 for _, x in reports[n:] for s in x['states']))
    time.sleep(1)
    w.cool = 0
    w.take(timeout=0)
    w.lc = 2   # of the segment that is selected, the other one has colours
    for w.older_lc in (False, True):
        w.tell()
        time.sleep(0.4)
        why = [reply(cmd(c, value=v)).get('reason') for c, v in (('White', 3000), ('Color', 0))]
        check('a light with only white LEDs has no colour', neither('21'))
        check('and refuses both', why == ['this WLED has no colours'] * 2 and w.take(timeout=0.2) == [])
    w.lc = 3
    w.tell()
    time.sleep(0.3)
    for sel, key, seg in ((0, 'col0', {}), (None, 'col', {'id': 1})):
        time.sleep(0.6)
        w.set(sel=sel, col0=[0, 0, 255], col=[255, 0, 0])
        check('the colour of %s' % ('another segment that is selected' if sel == 0 else 'the main segment when none is'), near('21', 'hue', 2 / 3 if sel == 0 else 0))
        cmd('Color', value=60)
        check('is the one that is set', w.take() == [{'on': True, 'seg': dict(seg, col=[[255, 255, 0]])}] and w.state[key] == [255, 255, 0])
    w.set(sel=1)
    time.sleep(0.6)
    w.state['sel'] = None   # nobody hears of it
    for name, more, key in (('Color', {'value': 240}, 'col'), ('EffectNext', {}, 'fx')):
        old, r = w.state[key], cmd(name, **more)
        check('%s when none is selected any more' % name, reply(r).get('ok') is False and len(w.take()) == 1 and w.state[key] == old)
        r = cmd(name, **more)
        check('and once more', reply(r).get('ok') is True and w.take()[0]['seg']['id'] == 1 and w.state[key] != old)
        time.sleep(0.6)
        w.set(sel=1)
        time.sleep(0.6)
        w.state['sel'] = None
    w.set(sel=1, on=False)
    time.sleep(0.6)
    w.state['sel'], old = None, w.state['col']
    r = cmd('Color', value=30)
    check('Color for a dark light with none selected: on, but not in this colour', reply(r).get('ok') is False and w.state['on'] and w.state['col'] == old and shows('21', power='on'))
    for name, lose in (('EffectNext', 1), ('EffectPrevious', 0)):
        w.take(timeout=0)
        w.set(sel=1, fx=0)
        time.sleep(0.8)
        first = reply(cmd('EffectNext'))
        w.lose, w.state['sel'] = lose, 1 if lose else None
        check('%s right after another one, %s' % (name, 'lost' if lose else 'with none selected any more'), first.get('ok') is True and reply(cmd(name)).get('ok') is False
              and w.state['fx'] == 1)
    w.set(sel=1, fx=0, col0=[0, 255, 0], col=[0, 255, 0])
    near('21', 'hue', 1 / 3)
    time.sleep(0.8)
    w.lc0 = 2   # a segment with only white LEDs, in the same colour
    w.set(sel=0)
    check('the colour goes at once with a light that has none', neither('21', 1))
    w.lc0 = 1
    w.set(sel=1)
    time.sleep(0.6)
    w.take(timeout=0)
    w.presets, w.cool = {'1': {'n': 'x', 'fx': 0}}, 0.5   # tells of both at once
    r = [cmd('EffectNext'), cmd('Preset1')]
    check('an effect, then a preset that brings back the old one', len(w.take(2)) == 2 and all(reply(x).get('ok') is True for x in r) and w.state['fx'] == 0)
    w.presets, w.cool = PRESETS, 0
    time.sleep(0.8)

    for v in range(0, 200, 5):
        r = cmd('Color', value=v)
        time.sleep(0.02)
    got = w.take(40)
    check('a dragged slider ends at its last value', got[-1] == {'on': True, 'seg': {'col': [[0, 191, 255]]}} and reply(r).get('ok') is True and near('21', 'hue', 195 / 360))
    r = [cmd('White', value=3000), cmd('Color', value=0), cmd('Brightness', value=50), cmd('White', value=6500)]
    got = w.take(4)
    check('colour and brightness do not replace each other', {'on': True, 'bri': 128} in got and got[-1]['seg']['col'] == [[255, 254, 250]] and all(reply(x).get('ok') is True for x in r)
          and near('21', 'color_temp', 1) and shows('21', level=0.5))
    time.sleep(1.2)
    # a state from before the command, that crosses it: the slider must not jump back
    n = len(reports)
    w.stale = w.full()
    cmd('Color', value=240)
    w.take()
    time.sleep(1.5)
    w.stale = None
    check('a state that crossed the command is not shown', {s['hue'] for _, r in reports[n:] for s in r['states']} == {0.666})
    w.stale, w.busy = w.full(), 1
    r = cmd('Color', value=120)
    check('a colour WLED had no memory for fails', reply(r).get('ok') is False)
    w.stale = None
    time.sleep(1.2)
    check('and is not shown', near('21', 'hue', 2 / 3))
    w.lag = 0.6   # both the old state and the new one come late
    n = len(reports)
    r = cmd('Color', value=120)
    check('a slow light', reply(r, 4).get('ok') is True and near('21', 'hue', 1 / 3) and {s['hue'] for _, r in reports[n:] for s in r['states']} <= {0.666, 0.333})
    w.lag = 0
    w.take(timeout=0.2)

    w.stop()
    time.sleep(0.2)
    r = []
    for v in range(20, 40):
        r.append(cmd('Color', value=v))
        time.sleep(0.02)
    w = FakeWled(BASE)
    check('one that is dragged while the light is away: only its last value goes out', w.take() == [{'on': True, 'seg': {'col': [[255, 166, 0]]}}] and w.take(timeout=0.3) == []
          and all(reply(x).get('ok') is True for x in r))
    for c, v in (('White', None), ('White', 1999), ('White', 6501), ('Color', None), ('Color', -1), ('Color', 361)):
        r = cmd(c, value=v)
        check('%s with %s is refused' % (c, v), reply(r).get('ok') is False and c in reply(r)['reason'])
    r = cmd('Color', value=90, action='repeat')
    check('a held key sets it once', reply(r).get('ok') is True and w.take(timeout=0.3) == [])


def outages():
    global p
    w, w2 = FakeWled(BASE), FakeWled(BASE + 1, bri=255)
    silent = socket.socket()   # takes connections and never answers
    silent.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    silent.bind(('127.0.0.1', BASE + 2))
    silent.listen(8)
    HubApi.devices = [dev('21', BASE), dev('22', BASE + 1), dev('23', BASE + 2), dev('24', BASE + 3), dev('25', BASE, host='a.name.that.hangs'), dev('26', BASE, host='-bad-')]
    p = start()
    check('two lights', shows('21', level=0.5) and shows('22', level=1))
    check('nothing is said of a light at first', state('24') is None)
    check('then lights that never answered are not available', all(shows(i, available=False, power='unknown', level=None) for i in ('23', '24', '25', '26')))
    s, _ = silent.accept()
    s.settimeout(4)
    try:
        while s.recv(1000):
            pass
        cut = False
    except ConnectionResetError:
        cut = True
    check('what a lost connection still holds is thrown away', cut)
    slow = 0
    for k in range(20):   # while the others are tried
        t = time.monotonic()
        cmd('PowerToggle')
        w.take()
        slow = max(slow, time.monotonic() - t)
        time.sleep(0.1)
    check('lights that do not answer hold up no other (%d ms)' % (slow * 1000), slow < 0.3)
    r = cmd('PowerOn', '24', BASE + 3)
    r2 = cmd('PowerOn', '26', host='-bad-')
    check('a command for one ends with a reason, in time', 'reached' in reply(r).get('reason', '') and 'host name' in reply(r2).get('reason', ''))

    c, text, slow = w.open_conns()[0], w.full().encode(), 0
    text = bytes([0x81, 126]) + len(text).to_bytes(2, 'big') + text
    with c.lock:   # one that comes a few bytes at a time
        for i in range(8):
            c.sock.sendall(text[i * 3:i * 3 + 3])
            t = time.monotonic()
            cmd('PowerOn', '22', BASE + 1)
            w2.take()
            slow = max(slow, time.monotonic() - t)
        c.sock.sendall(text[24:])
    time.sleep(0.2)
    check('a message that comes slowly holds up no other light (%d ms)' % (slow * 1000), slow < 0.3 and not c.closed)

    # switched off at the wall: the connection stays, what is sent is lost
    w.deaf, w.answer_pings = True, False
    time.sleep(0.4)
    r = cmd('PowerOff')
    check('a command to a light without power does not succeed', reply(r).get('ok') is False)
    w.deaf, w.answer_pings = False, True
    check('and is not sent late', shows('21', 4, available=True) and {'on': False} not in w.take(timeout=0.3))
    time.sleep(0.4)
    w.answer_pings = False
    r = cmd('PowerOff')
    time.sleep(0.3)
    w.answer_pings = True
    check('one that is back in time gets it', w.take() == [{'on': False}] and reply(r).get('ok') is True)

    time.sleep(0.4)
    w.deaf, w.answer_pings = True, False   # starts again without closing: only a new connection reaches it
    r = cmd('PowerOn')
    time.sleep(0.3)
    w.deaf, w.answer_pings = False, True
    for c in w.open_conns():
        c.close()
    check('one that started again gets it too', w.take() == [{'on': True}] and reply(r).get('ok') is True)

    conns = len(w.conns)
    for c in w.open_conns():
        c.close()
    check('a closed connection is made again', wait_for(lambda: len(w.conns) > conns))
    n = len(reports)
    time.sleep(1.2)
    check('and the Hub is told nothing of it', all(s['available'] for _, r in reports[n - 1:] for s in r['states'] if s['device'] == '21'))
    w.stop()
    cmd('BrightnessUp', action='press')
    late = [cmd('BrightnessUp', action='repeat') for _ in range(9)]
    r = cmd('PowerOff')
    time.sleep(0.5)
    n = len(reports)
    w = FakeWled(BASE)
    check('commands during a short outage go out after it, a held key once', [j.get('on') for j in w.take(2)] == [True, False] and reply(r).get('ok') is True
          and all(reply(x).get('ok') is False for x in late))
    w.stop()
    check('an outage that lasts is reported', shows('21', available=False, power='unknown') and len(reports) > n and state('22')['available'])
    r = cmd('PowerOn')
    check('a command then fails', reply(r).get('ok') is False)
    w = FakeWled(BASE, bri=26)
    time.sleep(0.1)
    check('the light is found again', shows('21', 4, available=True, level=0.1))
    check('the command that failed is not sent late', w.take(timeout=0.3) == [])

    # without power: the connection stays, nobody answers
    w.mute, w.answer_pings = True, False
    check('a light that goes silent is noticed', shows('21', 5, available=False))
    w.mute, w.answer_pings = False, True
    check('and found again', shows('21', 7, available=True))
    w.mute = True   # pings are answered, but no state comes
    for c in w.open_conns():
        c.close()
    check('a connection without a state is none', shows('21', 7, available=False))
    n = len(reports)
    time.sleep(2.5)
    check('and stays none while it is tried again', len(reports) > n and not any(s['available'] for _, r in reports[n:] for s in r['states'] if s['device'] == '21'))
    w.mute = False
    check('until it brings one', shows('21', 7, available=True))

    w.status = 'no ws'
    for c in w.open_conns():
        c.close()
    check('something else at the address', wait_for(lambda: p.logged('no WLED WebSocket'), 3))
    w.status = '200 OK'
    shows('21', 4, available=True)

    HubApi.devices = [dev('21', BASE + 1), dev('30', BASE)]
    asked = HubApi.asked
    saved('settings')
    time.sleep(0.3)
    check('a change of other files reads nothing', HubApi.asked == asked)
    saved('devices')
    check('a saved device counts at once: a new address, a new device', shows('21', 2.5, level=1) and shows('30', 2.5, available=True))
    check('removed devices are not reported any more', wait_for(lambda: all(state(i) is None for i in ('22', '23', '24', '25', '26'))))
    check('and their connections are closed', wait_for(lambda: len(w2.open_conns()) == 1))
    w.take(timeout=0)
    HubApi.devices.append(dev('31', BASE))
    r = cmd('PowerOff', '31')
    check('a command for a device not in the list yet', w.take() == [{'on': False}] and reply(r).get('ok') is True and shows('31', 3, power='off'))
    more = [FakeWled(BASE + 4 + i) for i in range(4)]
    HubApi.devices = [dev('d%d' % i, more[i % 4].port) for i in range(20)]
    saved('devices')
    check('16 lights in one report, more are left out', wait_for(lambda: len(reports[-1][1]['states']) == 16 and all(s['available'] for s in reports[-1][1]['states']), 4)
          and p.logged('more than 16'))
    s = [r['session'] for _, r in reports]
    q = [r['seq'] for _, r in reports]
    check('reports are numbered', len(set(s)) == 1 and q == sorted(set(q)) and all(r['reporter'] == 'wled' for _, r in reports))


def waiting():
    global p
    w, other = FakeWled(BASE), FakeWled(BASE + 1)
    HubApi.devices = [dev('21', BASE)]
    p = start()
    shows('21', available=True)
    # each time the light is tried at the longest distance; a key press does not wait for that
    took = []
    for n in range(3):
        w.stop()
        time.sleep(2)
        w = FakeWled(BASE)
        t = time.monotonic()
        cmd('PowerOn')
        w.take()
        took.append(time.monotonic() - t)
    check('a key press tries a lost light at once (%d ms)' % (max(took) * 1000), max(took) < 0.4)
    w.stop()
    time.sleep(2)
    t, r = time.monotonic(), cmd('PowerOff')
    time.sleep(0.35)   # its first try fails
    w = FakeWled(BASE)
    check('and goes on trying often', w.take() == [{'on': False}] and time.monotonic() - t < 0.7 and reply(r).get('ok') is True)

    w.told_busy = True
    r = cmd('Brightness', value=60)
    check('a command that was carried out, but WLED had no memory to say so', reply(r).get('ok') is True and shows('21', level=0.6))
    w.told_busy = False
    w.take()
    w.cool = 1
    r = cmd('PowerOn')
    check('a WLED that does not answer a change is asked', reply(r, 0.9).get('ok') is True and w.take() == [{'on': True}])
    r = cmd('Preset4')
    check('its answer to a preset', reply(r, 0.4).get('ok') is True)
    time.sleep(1.2)
    w.cool = 0
    w.take()
    n = len(w.conns)
    w.open_conns()[0].sock.sendall(b'\x81\x7e\x04\x00{"state":{"on":')   # and never the rest
    check('a message that never ends: a new connection', wait_for(lambda: len(w.conns) > n))
    time.sleep(0.3)
    os.rename(hub_path, hub_path + '.away')   # the Hub does not take a report
    w.set(on=True, bri=77)
    time.sleep(1.4)
    w.tell()
    n = len(reports)
    os.rename(hub_path + '.away', hub_path)
    check('it gets it soon after', wait_for(lambda: len(reports) > n, 1.4) and state('21')['level'] == 0.3)

    w.stop()
    time.sleep(0.2)
    r = []
    for v in range(20, 40):   # not all in one moment: the socket for the answers takes only a few at a time
        r.append(cmd('Brightness', value=v))
        time.sleep(0.02)
    w = FakeWled(BASE)
    check('a dragged slider that waits: only its last value goes out', w.take() == [{'on': True, 'bri': 99}] and w.take(timeout=0.3) == []
          and all(reply(x).get('ok') is True for x in r))
    w.stop()
    time.sleep(0.2)
    r = [cmd('PowerOff' if k % 2 else 'PowerOn') for k in range(10)]
    check('too many commands wait: the newest are refused', wait_for(lambda: all(x in replies for x in r[8:])) and all('too many' in reply(x)['reason'] for x in r[8:]))
    w = FakeWled(BASE)
    check('the others go out in order', [j['on'] for j in w.take(8)] == [True, False] * 4 and all(reply(x).get('ok') is True for x in r[:8]))

    cmd('EffectNext')
    check('the effects', w.take() == [{'seg': {'fx': 1}}])
    w.effects, w.matrix = ['Solid', 'RSVD', 'RSVD', 'New'], True
    w.open_conns()[0].close()
    wait_for(lambda: len(w.open_conns()) == 1)
    time.sleep(0.2)
    cmd('EffectNext')
    check('are read again on a new connection, for a matrix with those for one', w.take() == [{'seg': {'fx': 3}}])
    w.matrix = False
    w.hang = True
    r = cmd('PresetNext')
    check('a list that does not come: the command fails', reply(r).get('ok') is False and 'could not be read' in reply(r)['reason'])
    w.open_conns()[0].close()   # the effects are read once per connection
    wait_for(lambda: len(w.open_conns()) == 1)
    r = cmd('EffectNext')
    check('the same for the effects', reply(r).get('ok') is False and 'effects could not be read' in reply(r)['reason'])
    w.hang = False
    cmd('PresetNext')
    check('the next one asks again', w.take() == [{'ps': 12}])

    w.kick, n = True, len(w.conns)
    w.open_conns()[0].close()
    time.sleep(3)
    check('a light that closes every connection is tried less often (%d)' % (len(w.conns) - n), 3 <= len(w.conns) - n <= 7)
    w.kick = False
    wait_for(lambda: len(w.open_conns()) == 1)
    time.sleep(0.8)
    n = len(w.conns)
    w.open_conns()[0].close()
    check('after a good connection at once again', wait_for(lambda: len(w.conns) > n, 0.45))

    w.busy_first = True
    n = len(w.conns) + 1
    w.open_conns()[0].close()
    wait_for(lambda: len(w.conns) == n)
    r = cmd('PowerOn')
    check('a light without memory for its first state is asked again', reply(r).get('ok') is True and len(w.conns) == n)
    w.busy_first = False
    w.take()
    time.sleep(0.6)

    # removed while its commands wait for a list, or for the light
    time.sleep(0.6)
    w.hang = True
    r = [cmd('PresetNext'), cmd('PowerOn')]
    time.sleep(0.1)
    HubApi.devices = []
    saved()
    check('a removed device: its waiting commands end', all('removed' in reply(x).get('reason', '') for x in r) and wait_for(lambda: not w.open_conns()))
    w.hang = False
    HubApi.devices, HubApi.slow, w.slow_state = [], 0.3, 0.5
    saved()
    time.sleep(0.1)
    HubApi.devices = [dev('31', BASE)]
    r = cmd('PowerOff', '31')
    check('a command that comes while the list is read, for a device not in it', reply(r).get('ok') is True and w.take() == [{'on': False}])
    HubApi.slow = w.slow_state = 0

    # the light of a television in one device, which is the main plugin's
    both = dict(dev('40', BASE + 1), plugin='samsung-tv', plugins={'samsung-tv': {'host': '127.0.0.1'}, 'wled': {'host': '127.0.0.1', 'port': BASE + 1}})
    HubApi.devices = [both]
    r = cmd('PowerOff', '40', BASE + 1)
    check('a second plugin of a Combined device', reply(r).get('ok') is True)
    asked = HubApi.asked
    saved()
    wait_for(lambda: HubApi.asked > asked)
    time.sleep(1.5)
    check('keeps its connection, and its state is not reported', len(other.conns) == 1 and other.open_conns() and state('40') is None)
    time.sleep(3)
    saved()
    check('until it was not used for some time', wait_for(lambda: not other.open_conns()))
    r = cmd('PowerOn', '40', BASE + 1)
    check('and is there again for the next command', reply(r).get('ok') is True and len(other.conns) == 2)
    HubApi.devices = [dict(dev('40', BASE + 1), plugin='samsung-tv')]
    saved()
    check('it goes when the device has no other plugins any more', wait_for(lambda: not other.open_conns()))


def firmware():
    """What the real WLED does differently from one that does everything at once"""
    global p
    w = FakeWled(BASE, bri=200)
    w.lazy, w.presets = 0.25, {'0': {}, '1': {'on': True, 'bri': 40}, '2': {'ledmap': 1}, '3': {'on': True, 'bri': 90}}
    HubApi.devices = [dev('21', BASE)]
    p = start()
    shows('21', available=True)
    w.no_flags = True
    fx = []
    for _ in range(3):
        cmd('EffectNext')
        fx += [x['seg']['fx'] for x in w.take()]
    check('without the flags of the effects none is left out', fx == [1, 2, 3])
    time.sleep(0.3)
    w.busy = 1
    r = cmd('EffectNext')
    ok = reply(r).get('ok')
    cmd('EffectNext')
    check('an effect that was refused fails and comes again', ok is False and [x['seg']['fx'] for x in w.take()] == [6])
    time.sleep(0.3)
    cmd('Preset1')
    time.sleep(0.05)
    r = cmd('BrightnessUp')
    check('a step after a preset starts from the brightness of the preset', w.take(2) == [{'ps': 1}, {'on': True, 'bri': 53}] and reply(r).get('ok') is True)
    time.sleep(LIST_OLD)
    r = [cmd('Preset3'), cmd('PowerOff')]
    check('a command after a preset is not undone by it', w.take(2) == [{'ps': 3}, {'on': False}] and all(reply(x).get('ok') is True for x in r))
    time.sleep(0.6)
    check('and the light stays as it was told last', w.state['on'] is False and shows('21', power='off'))
    cmd('PowerOn')
    cmd('Brightness', value=80)
    w.take(2)
    time.sleep(0.8)
    cmd('Preset3')
    check('a preset that is still active is loaded again', w.take() == [{'ps': 3}] and w.older == 1 and wait_for(lambda: w.state['bri'] == 90))
    cmd('Preset1')
    time.sleep(0.6)
    cmd('PresetNext')
    w.take(2)
    time.sleep(1.8)   # longer than the plugin takes a preset to load
    w.tell()
    time.sleep(0.1)
    cmd('PresetNext')
    check('next goes on after a preset that changes nothing', w.take() == [{'ps': 3}])
    time.sleep(0.6)
    w.busy = 1
    r = cmd('PresetNext')
    ok = reply(r).get('ok')
    cmd('PresetNext')
    check('after one that was refused the next is not skipped', ok is False and w.take() == [{'ps': 1}])
    time.sleep(1.6)
    w.set(ps=1, pl=2)   # a playlist that shows it
    time.sleep(0.4)
    n = w.older
    cmd('Preset1')
    check('the preset a playlist shows can be chosen', w.take() == [{'ps': 1}] and w.older == n + 1)
    time.sleep(0.8)
    w.set(on=False)
    time.sleep(0.4)
    w.other = 99   # in the same moment another light it follows, or the app, sets its brightness
    r = [cmd('PowerOn'), cmd('Brightness', value=80)]
    check('a brightness from elsewhere is no failure', all(reply(x).get('ok') is True for x in r) and shows('21', power='on', level=0.39))
    w.other = 0
    w.take()
    late = w.full()
    w.cool = 1   # it does not say anything itself
    threading.Timer(0.3, lambda: w.open_conns()[0].send(late)).start()
    r = cmd('Brightness', value=80)
    check('a late state from before the command does not refuse it', reply(r).get('ok') is True and shows('21', level=0.8))
    w.take()
    time.sleep(0.6)
    w.cool = 0
    w.hush, r = True, []
    for v in range(31, 61):
        r.append(cmd('Brightness', value=v))
        time.sleep(0.015)
    ok = wait_for(lambda: w.state['bri'] == 153, 0.3)
    w.hush = False
    w.tell()
    check('a slider that is dragged ends where it was let go, also while nothing is heard of the light', ok and len(w.take(30)) == 30 and all(reply(x).get('ok') is True for x in r))
    time.sleep(0.6)
    w.lag = 0.8   # the test build answers after 2 s
    r = [cmd('Brightness', value=60), cmd('Brightness', value=30)]
    check('nor one that comes long after it', all(reply(x).get('ok') is True for x in r) and shows('21', level=0.3))
    w.lag = 0
    time.sleep(0.6)
    w.take()
    w.lose = 1
    t = time.monotonic()
    r = cmd('Brightness', value=70)
    check('one that WLED passed over fails, and soon', reply(r).get('reason') == 'WLED could not take the command' and time.monotonic() - t < 1.2)
    time.sleep(0.6)
    n = w.marks
    w.tell()
    time.sleep(0.6)
    check('a mark goes only behind a command', n and w.marks == n)
    w.lose, w.state['bri'] = 1, 77   # and a brightness from elsewhere does not make it a success
    r = cmd('PowerOff')
    check('a command that got lost without a word fails', reply(r).get('ok') is False and shows('21', power='on'))
    time.sleep(0.8)
    cmd('Preset3')
    w.take()
    time.sleep(0.8)
    t = time.monotonic()
    r = [cmd('Preset3'), cmd('PowerOff')]
    check('after the preset it shows already the next command goes when the light was asked', w.take(2) == [{'ps': 3}, {'on': False}] and time.monotonic() - t < 1.2)
    time.sleep(0.6)
    cmd('PowerOn')
    w.take()
    time.sleep(0.4)
    w.cool = 0.3   # both are done before it tells anything
    r = [cmd('BrightnessUp'), cmd('Preset3')]
    check('a step is no failure when a preset sets the old brightness again', all(reply(x).get('ok') is True for x in r))
    w.cool = 0
    time.sleep(0.8)
    w.take()
    t = time.monotonic()
    cmd('Preset1')
    w.take()
    w.open_conns()[0].close()
    time.sleep(0.1)
    cmd('PowerOn')
    check('a new connection does not wait for the preset of the one before', w.take() == [{'on': True}] and time.monotonic() - t < 1.2)
    time.sleep(0.8)
    w.deaf, w.ignored, r = True, 0, []
    t = time.monotonic()
    while time.monotonic() - t < 3.2:
        if len(r) < 20:
            r.append(cmd('PowerOn'))
        if time.monotonic() - t < 1.5:
            most = w.ignored
        w.open_conns()[0].sock.sendall(b'\x8a\x00')
        time.sleep(0.05)
    # 16 answers at once: the queue of the socket has places for 10 where the system was not told otherwise
    check('a light that does no more than live: every command has its answer in time', most == 16 and all(reply(x, 0.5).get('ok') is False for x in r[:10] + r[16:]))
    w.deaf = False
    time.sleep(0.8)
    late, w.deaf = w.full(), True
    t = time.monotonic()
    cmd('Preset3')
    time.sleep(0.3)
    r = cmd('PowerOff')   # waits as long as a preset may take, 1.5 s
    while time.monotonic() - t < 1.6:
        w.open_conns()[0].sock.sendall(b'\x8a\x00')   # a sign of life, no more
        time.sleep(0.1)
    w.open_conns()[0].send(late)
    w.deaf = False
    check('nor does a late state after a silent preset confirm the next command', reply(r).get('ok') is False)
    time.sleep(0.8)
    w.no_flags, w.cut = False, 3
    w.open_conns()[0].close()   # the lists are read again
    time.sleep(0.6)
    w.take()
    w.set(fx=6)
    time.sleep(0.3)
    w.gets.clear()
    cmd('EffectNext')
    check('flags that end too soon are read again', w.take() == [{'seg': {'fx': 8}}] and w.gets == ['/json/eff'] + ['/json/fxdata'] * 4)
    w.cut = 9
    w.open_conns()[0].close()
    time.sleep(0.6)
    w.set(fx=6)
    time.sleep(0.3)
    w.gets.clear()
    cmd('EffectNext')
    check('but not for ever', w.take() == [{'seg': {'fx': 7}}] and w.gets == ['/json/eff'] + ['/json/fxdata'] * 5)
    time.sleep(0.3)
    w.set(fx=6)
    w.cut = 1
    time.sleep(1.8)   # the two after the command
    n = len(w.gets)
    time.sleep(0.8)
    cmd('EffectNext')
    check('they are completed later, without a command', n == len(w.gets) == 8 and w.take() == [{'seg': {'fx': 8}}])
    w.cut, w.slow_cut = 9, 0.3
    w.open_conns()[0].close()
    time.sleep(0.6)
    w.take()
    r = cmd('EffectNext')
    check('and a command does not wait too long for them', len(w.take()) == 1 and reply(r).get('ok') is True)
    w.cut = w.slow_cut = 0
    n, w.hang_first = len(w.conns), 1
    w.open_conns()[0].close()
    time.sleep(0.1)
    w.got.clear()
    log = len(open(p.log_path).read())
    t = time.monotonic()
    r = cmd('PowerOn')
    check('a new connection that hangs before its first state is made again', reply(r).get('ok') is True and time.monotonic() - t < 1.2 and len(w.conns) == n + 2 and w.take() == [{'on': True}]
          and 'does not answer' not in open(p.log_path).read()[log:])
    w.hung = None
    w.open_conns()[0].close()
    time.sleep(0.6)
    w.set(fx=6)
    time.sleep(0.6)
    w.take()
    w.gets.clear()
    w.stall = ['/presets.json', '/json/eff', '/json/fxdata']
    r = [cmd('EffectNext'), cmd('PresetNext')]
    check('a list whose connection hangs is asked for on another', all(reply(x).get('ok') is True for x in r) and w.stall == []
          and w.gets == ['/json/eff'] * 2 + ['/json/fxdata'] * 2 + ['/presets.json'] * 2 and [list(x) for x in w.take(2)] == [['seg'], ['ps']])
    time.sleep(0.8)
    t = time.monotonic()
    w.set(bri=128)
    w.state['bri'] = 51   # set back while it fades: not told
    check('a change after a change is asked for', wait_for(lambda: w.asked > t, 1.8) and w.asked - t > 1 and shows('21', 2, level=0.2))
    time.sleep(1.5)
    w.take()
    n = len(w.conns)
    w.hung = w.open_conns()[0]
    t = time.monotonic()
    r = [cmd('Brightness', value=60), cmd('PowerOn')]
    ok = all(reply(x).get('ok') is True for x in r)
    check('a connection that hangs: a new one tells soon that the commands were taken', ok and time.monotonic() - t < 1.6 and len(w.conns) == n + 1 and len(w.take(2)) == 2)
    time.sleep(1.8)   # not next to the question that a quiet light gets every 2 s: that one would be passed over
    w.cool, w.passed_over, t = 9, 1, time.monotonic()
    r = cmd('Brightness', value=70)
    check('a question for the state that is not answered is asked again', reply(r).get('ok') is True and time.monotonic() - t < 1.6 and len(w.conns) == n + 1)
    w.cool = 0
    w.take()
    time.sleep(1.5)
    cmd('Preset1')
    w.take()
    time.sleep(1.5)
    w.hung = w.open_conns()[0]
    r = [cmd('Preset3'), cmd('BrightnessUp')]
    ok = all(reply(x).get('ok') is True for x in r)
    check('a step after a preset is one from its brightness, also when the connection hangs', ok and w.take(2) == [{'ps': 3}, {'on': True, 'bri': 103}])
    time.sleep(1.5)
    w.hung, w.hung_in = w.open_conns()[0], True
    r = cmd('EffectNext')
    check('nor is an effect believed that a new connection does not show', reply(r).get('ok') is False)
    time.sleep(1.5)
    w.hung = w.open_conns()[0]
    r = cmd('Brightness', value=30)
    why = reply(r).get('reason')
    r = cmd('Brightness', value=40)
    check('or that they were not, and the next one goes out on it', why == 'WLED could not take the command' and reply(r).get('ok') is True and w.state['bri'] == 102)
    check('the Hub was told of no outage', all(s['available'] for s in reports[-1][1]['states']))
    time.sleep(1.5)
    w.state['bri'] = 26
    check('and one that was never told', shows('21', 6, level=0.1))
    check('the messages were as WLED needs them', w.wrong == [] and len(w.conns) == 12)


def rules():
    """What every plugin has to keep (scripts/fake_hub.py)"""
    w = FakeWled(BASE + 60, bri=26)
    HubApi.devices = [dev('1', w.port)]   # as on a Hub: a light that is not in the list goes with its commands

    def seen(timeout):
        return w.got.pop(0) if wait_for(lambda: w.got, timeout) else None

    check_rules(BIN, os.path.join(WORK, 'rules'), os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json'),
                {'host': '127.0.0.1', 'port': w.port}, 'PowerToggle', seen=seen, once='PowerToggle', hold='BrightnessUp')
    with open(os.path.join(WORK, 'rules', 'plugin.log'), errors='replace') as f:
        log = f.read()
    check('no memory or arithmetic error', 'Sanitizer' not in log and 'runtime error' not in log)


for part, run in (('commands', commands), ('colours', colours), ('outages', outages), ('waiting', waiting), ('firmware', firmware)):
    if PART not in ('', part):
        continue
    reports.clear()
    try:
        run()
    finally:
        rc = p.stop()
    check('stops on SIGTERM', rc == 0)
    check('no address in the log', not p.logged('127.0.0.1'))
    check('no memory or arithmetic error', not p.logged('Sanitizer') and not p.logged('runtime error'))
if PART in ('', 'rules'):
    rules()
print('wled %s: %s' % (PART, 'all passed' if not failures else '%d FAILED: %s' % (len(failures), '; '.join(failures))))
sys.stdout.flush()
os._exit(1 if failures else 0)
