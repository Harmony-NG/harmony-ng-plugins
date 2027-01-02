#!/usr/bin/env python3
"""kodi against fake Kodis and a fake Hub (its device list on 127.0.0.1:$KODI_HUB_PORT, 18091, and its
report socket). PART: state, keys, scroll, sound, saver, joins, loading, config, races, leaving, outages, retry, shutdown, wakes, slow (see run_host_tests.sh for the short
times it is built with). Every report of every part is checked: no "power": "off" but in the shutdown part,
nothing left of a Kodi that is off or unknown.
Usage: test_fake_kodi.py <bin> <work>"""
import atexit, http.server, json, os, signal, socket, struct, sys, threading, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402
from fake_hub import check_rules  # noqa: E402

BIN, WORK, PART = os.path.abspath(sys.argv[1]), '.', os.environ.get('PART', 'state')
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])
HUB_PORT = int(os.environ.get('KODI_HUB_PORT', 18091))
PORT = HUB_PORT + 100
GRACE, LEAVING = 3.0, 2.0  # -DGRACE_MS, -DLEAVING_MS
SHUTDOWN, CHECK, BACK, SLOW = 2.0, 1.0, 1.5, 6.0  # -DSHUTDOWN_MS, -DCHECK_MS, -DBACK_MS, -DSLOW_MS
ITEM_FIELDS = {'title', 'artist', 'album', 'showtitle', 'channel'}
PLAYER_FIELDS = {'speed', 'time', 'totaltime', 'live'}


def hms(s):
    return {'hours': s // 3600, 'minutes': s // 60 % 60, 'seconds': s % 60, 'milliseconds': 0}


def song(title, **more):
    return dict({'type': 'song', 'label': 'label of ' + title, 'title': title, 'artist': ['A'], 'album': 'B', 'showtitle': '', 'channel': ''}, **more)


class Server(FakeWsServer):
    """One on an address of its own"""
    def __init__(self, ip, port, on_text):
        self.on_open, self.on_text, self.on_binary, self.conns, self.answer_pings, self.ctx = None, on_text, None, [], True, None
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((ip, port))
        self.srv.listen(8)
        threading.Thread(target=self._accept, daemon=True).start()


class Kodi:
    """What Kodi answers, and when: before[method] runs before the answer is made, after[method] when it is out"""
    def __init__(self, port, ip='127.0.0.1'):
        self.ip, self.can, self.keys, self.full = ip, False, [], []
        self.port, self.volume, self.muted = port, 40, False
        self.players, self.item, self.speed = [], {}, {}
        self.time, self.total, self.live = 0, 0, False
        self.asked, self.before, self.after, self.errors = [], {}, {}, {}
        self.deaf = False
        self.runs = True  # what plays runs at once: OnAVStart follows OnPlay
        self.cec = False  # the volume keys go on to a soundbar: no change, no notification, and muted only counts them
        self.slow = 0
        self.old = []
        self.start()

    def start(self):
        for c in self.full:
            c.close()
        self.full = []
        self.srv = Server(self.ip, self.port, self.text)

    def stop(self, reset=True):
        """Kodi is gone without a word; its port is closed"""
        if self.srv.srv.fileno() >= 0:
            self.srv.srv.shutdown(socket.SHUT_RDWR)
            self.srv.srv.close()
        if reset:
            for c in self.srv.open_conns():
                c.close()

    def dark(self):
        """Not even a refusal comes back, as from a box without power: a full queue drops what connects"""
        self.stop()
        q = socket.socket()
        q.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        q.bind((self.ip, self.port))
        q.listen(0)
        self.full = [q]
        for _ in range(3):
            c = socket.socket()
            c.setblocking(False)
            c.connect_ex((self.ip, self.port))
            self.full.append(c)
        time.sleep(0.05)

    def play(self, kind, title=None, pid=None, speed=1, at=0, total=200, **item):
        pid = {'audio': 0, 'video': 1, 'picture': 2}[kind] if pid is None else pid
        self.players = [p for p in self.players if p['type'] != kind] + [{'playerid': pid, 'type': kind, 'playertype': 'internal'}]
        self.item[pid], self.speed[pid] = song(title or '', **item), speed
        if kind != 'picture':
            self.time, self.total = at, total

    def end(self, kind):
        self.players = [p for p in self.players if p['type'] != kind]

    def say(self, method, data=None):
        for c in self.srv.open_conns():
            c.send({'jsonrpc': '2.0', 'method': method, 'params': {'data': data, 'sender': 'xbmc'}})
        if method == 'Player.OnPlay' and self.runs:
            self.say('Player.OnAVStart', data)

    def changes(self, *steps):
        for s in steps:
            s() if callable(s) else self.say(s)

    def count(self, method):
        return sum(1 for _, m, _ in self.asked if m == method)

    def text(self, c, text):
        m = json.loads(text)
        method, params = m['method'], m.get('params')
        self.asked.append((time.time(), method, params))
        if method.split('.')[0] in ('Input', 'VideoLibrary') or method.startswith('Application.Set'):
            self.keys.append({k: v for k, v in m.items() if k != 'id'})
        if self.deaf:
            return
        if self.slow:
            time.sleep(self.slow)
        before, after = self.before.pop(method, None), self.after.pop(method, None)
        if before:
            before()
        if method in self.errors:
            out = {'error': {'code': -32100, 'message': 'Failed to execute method.'}}
        else:
            r = self.answer(method, params)
            out = {'error': {'code': -32100, 'message': 'Failed to execute method.'}} if r is None else {'result': r}
        # decoys: the same names deeper in the answer, before the real ones
        c.send(json.dumps(dict({'decoy': {'id': 1, 'result': {'volume': 99}}, 'id': m['id'], 'jsonrpc': '2.0'}, **out),
                          ensure_ascii=False, separators=(',', ':')))
        if after:
            after()

    def answer(self, method, params):
        if method == 'JSONRPC.Ping':
            return 'pong'
        if method == 'JSONRPC.SetConfiguration':
            return {'notifications': params['notifications']}
        if method == 'Application.GetProperties':
            return {'muted': self.muted, 'version': {'major': 21, 'minor': 2, 'revision': 'x', 'tag': 'stable'}, 'volume': self.volume}
        if method == 'Player.GetActivePlayers':
            return self.players
        if method == 'System.GetProperties':
            return {'canshutdown': self.can} if params == {'properties': ['canshutdown']} and self.can is not None else None
        if method == 'Application.SetVolume':
            if not self.cec:
                self.volume = min(100, max(0, self.volume + (5 if params['volume'] == 'increment' else -5)))
                self.say('Application.OnVolumeChanged')  # also at the limit
            return self.volume
        if method == 'Application.SetMute':
            self.muted = not self.muted
            if not self.cec:
                self.say('Application.OnVolumeChanged')
            return self.muted
        if method.startswith('Input.') or method == 'VideoLibrary.Scan':
            return 'OK'
        pid = params['playerid']
        if pid not in [p['playerid'] for p in self.players]:
            return None
        want = set(params['properties'])
        if method == 'Player.GetItem':
            return {'item': {k: v for k, v in self.item[pid].items() if k in want | {'label', 'type', 'id'}}} if want <= ITEM_FIELDS else None
        have = {'speed': self.speed[pid], 'time': hms(self.time), 'totaltime': hms(self.total), 'live': self.live}
        return {k: have[k] for k in want} if want <= PLAYER_FIELDS else None


def dev(i, port=PORT, source='plugin', host='127.0.0.1', **more):
    d = dict({'id': i, 'name': 'Kodi', 'plugin': 'kodi', 'config': {'host': host, 'port': port},
              'commands': [{'name': 'Refresh', 'keyCode': 'PLUGIN:kodi:Refresh'}]}, **more)
    if source:
        d['stateSource'] = source
    return d


devices, MEDIA, LISTS, SLOW_LIST = [], [True], [0], [0]


class Hub(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        LISTS[0] += self.path == '/api/inventory'
        body = json.dumps({'capabilities': ['device_state'] + ['device_state_media'] * MEDIA[0]} if self.path == '/api/status'
                          else {'devices': devices}).encode()
        if self.path == '/api/inventory':
            time.sleep(SLOW_LIST[0])
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


http.server.ThreadingHTTPServer.allow_reuse_address = True
threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), Hub).serve_forever, daemon=True).start()
if os.path.exists('hub.sock'):
    os.unlink('hub.sock')
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind('hub.sock')
reports, replies = [], {}


def listen():
    while True:
        d = json.loads(rx.recv(8192))
        if 'id' in d:
            replies[d['id']] = d
        else:
            reports.append((time.time(), d))


threading.Thread(target=listen, daemon=True).start()


def now(i='8'):
    return next((d for d in reports[-1][1]['states'] if d['device'] == i), {}) if reports else {}


def state(i='8', **want):
    d = now(i)
    return bool(d) and all(d.get(k) == v for k, v in want.items())


def becomes(name, timeout=4, i='8', **want):
    ok = wait_for(lambda: state(i, **want), timeout)
    check(name if ok else '%s: %s' % (name, now(i)), ok)


def since(mark, i='8'):
    return [d for _, r in reports[mark:] for d in r['states'] if d['device'] == i]


UNKNOWN = dict(available=False, power='unknown')


def start():
    p = Plugin(BIN, WORK, 'kodi', {'HARMONY_HUB_SOCKET': 'hub.sock'})
    atexit.register(p.proc.kill)  # also when a test breaks off: a second one would report on the same socket
    return p


def pair(p):
    p.clear_status()
    p.send('pair', 'start_pair')
    return p.status(12) or {}


def open_sockets(p):
    n = 0
    for f in os.listdir('/proc/%d/fd' % p.proc.pid):
        try:
            n += os.readlink('/proc/%d/fd/%s' % (p.proc.pid, f)).startswith('socket:')
        except OSError:
            pass
    return n


def part_state():
    k = Kodi(PORT)
    p = start()
    print('[*] start')
    time.sleep(0.5)
    check('no device: no connection', not k.srv.conns)
    check('Check connection says to save the device first', 'Save the device' in pair(p).get('message', ''))
    devices[:] = [dev('8'), dev('10', source=None)]
    s = pair(p)
    check('Check connection: the device does not use the state: %s' % s.get('message'), s.get('ok') is False and 'State source' in s['message'])
    devices[:] = [dev('8')]
    s = pair(p)
    check('Check connection: connected, with the version', s.get('ok') and '21.2' in s['message'])
    becomes('idle, with volume', available=True, power='on', playing='idle', volume=0.4, muted=False)
    check('asks on /jsonrpc', k.srv.conns[0].path == '/jsonrpc')
    n = next(a for _, m, a in k.asked if m == 'JSONRPC.SetConfiguration')['notifications']
    check('wants player, application, system and screen news only', [x for x in n if n[x]] == ['Player', 'Application', 'System', 'GUI'])

    print('[*] what plays')
    k.play('audio', 'Caf\u00e9 "\u2019 \U0001f3b5', at=42, artist=['A, \\B', '', 'C"'], album='D')
    k.say('Player.OnPlay', {'item': {'title': 'wrong'}, 'player': {'speed': 5}})
    becomes('a song: title, all artists, album, length', playing='playing', title='Caf\u00e9 "\u2019 \U0001f3b5', artist='A, \\B, C"', album='D', duration=200)
    check('its position', 42 <= now()['elapsed'] <= 44)
    k.time, k.speed[0] = 50, 0
    k.say('Player.OnPause')
    becomes('paused', playing='paused', elapsed=50)
    k.say('Player.OnAVChange', {'player': {'speed': 1}})
    time.sleep(1)
    check('OnAVChange says speed 1: not believed', state(playing='paused'))
    k.speed[0] = 1
    k.say('Player.OnResume')
    becomes('resumed', playing='playing')
    mark = len(reports)
    k.time = 120
    k.say('Player.OnSeek')
    check('a seek is told', wait_for(lambda: len(reports) > mark and now().get('elapsed', 0) >= 120, 1.5))
    k.speed[0] = 8
    k.say('Player.OnSpeedChanged')
    time.sleep(0.5)
    n = k.count('Player.GetProperties')
    k.time = 190
    check('winding: read often, without news from Kodi', wait_for(lambda: now().get('elapsed', 0) >= 190, 2) and k.count('Player.GetProperties') > n and state(playing='playing'))
    k.play('audio', 'Radio', total=0)
    k.say('Player.OnPlay')
    becomes('a stream has no length', title='Radio', duration=None)
    k.item[0]['title'] = 'Next on the radio'
    becomes('a title that changes without news is found', 5, title='Next on the radio')
    k.volume, k.muted = 55, True
    k.say('Application.OnVolumeChanged', {'volume': 1, 'muted': False})
    becomes('volume and mute', volume=0.55, muted=True)

    print('[*] kinds of media')

    def shows(name, item, kind='video', total=100, live=False, **want):
        k.players, k.live = [], live
        k.play(kind, total=total, at=7)
        k.item[k.players[0]['playerid']] = item
        k.say('Player.OnAVStart')
        becomes(name, playing='playing', **want)
    shows('an episode, with its show', song('Pilot', type='episode', showtitle='The Show', artist=[], album=''), title='Pilot', artist='The Show', album=None)
    shows('a film', song('Film', type='movie', artist=[], album=''), title='Film', artist=None, duration=100)
    shows('live TV: programme and channel, no position', song('News', type='channel', channel='One', artist=[], album=''), live=True,
          title='News', artist='One', elapsed=None, duration=None)
    shows('live TV without a guide: the channel', song('', type='channel', channel='Two', label='x', artist=[], album=''), live=True,
          title='Two', artist=None, elapsed=None)
    shows('no title: the label', song('', type='unknown', label='holiday.mkv', artist=[], album=''), title='holiday.mkv')
    for a in ('smb://me:secret@nas/film.mkv', '/media/film.mkv', 'D:\\films\\film.mkv'):
        shows('a file address is no title: ' + a.split('/')[0][:3], song('', type='unknown', label=a, artist=[], album=''), title=None, artist=None)
        shows('(another one in between)', song('Film', type='movie'), title='Film')
    shows('an address as title neither', song('http://u:p@x/y', label='http://u:p@x/y'), title=None)
    shows('fields that are missing', {'label': 'bare', 'type': 'unknown'}, title='bare', artist=None, album=None)
    shows('long and broken text is cut and cleaned', song('x' * 126 + '\u00e9', artist=['\x07\x9fbell\n'], album='null'),
          title='x' * 126, artist='bell', album='null')
    k.live = False

    print('[*] several players')
    k.players = []
    k.play('picture')
    k.say('Player.OnPlay')
    becomes('a slideshow: no title, no position', playing='playing', title=None, elapsed=None)
    k.speed[2] = 0
    k.say('Player.OnPause')
    becomes('a paused slideshow', playing='paused')
    k.speed[2] = 1
    k.play('audio', 'Music')
    k.say('Player.OnPlay')
    becomes('music counts more than pictures', playing='playing', title='Music')
    mark = len(reports)
    k.changes(lambda: k.end('picture'), 'Player.OnStop')
    time.sleep(2.5)  # a report comes every 2 s, also without a change
    check('the slideshow stops: the music plays on, never idle', {d['playing'] for d in since(mark)} == {'playing'} and state(title='Music'))
    k.play('picture')
    k.speed[0] = 0
    k.changes('Player.OnPlay', 'Player.OnPause')
    becomes('paused music counts more than running pictures', playing='paused', title='Music')
    mark = len(reports)
    k.changes(lambda: k.end('audio'), 'Player.OnStop')
    becomes('the music stops: the slideshow', playing='playing', title=None)
    check('not idle in between', 'idle' not in [d['playing'] for d in since(mark)])
    k.play('audio', 'Music', speed=1)
    k.play('video', 'Film', pid=7)
    k.players.reverse()
    k.say('Player.OnPlay')
    becomes('a video counts most, in any order', title='Film')
    k.players = []
    k.play('video', 'Film 0', pid=0)
    k.say('Player.OnPlay')
    becomes('a video with the number of the music', playing='playing', title='Film 0')
    k.changes(lambda: k.end('video'), 'Player.OnStop')
    becomes('the last one stops: idle, the volume stays', playing='idle', volume=0.55)
    check('idle: no title', not now().get('title'))

    print('[*] the Hub')
    n = k.count('Application.GetProperties')
    p.send('Refresh', id='r1', device_id='8')
    check('Refresh is answered once Kodi was read', wait_for(lambda: replies.get('r1', {}).get('ok'), 3) and k.count('Application.GetProperties') > n)
    conns = len(k.srv.conns)
    devices[:] = [dev('8'), dev('9', plugin='other'), dev('11', PORT + 1)]
    k2 = Kodi(PORT + 1)
    k2.volume = 7
    becomes('a second Kodi', i='11', available=True, volume=0.07)
    check('the first keeps its connection', len(k.srv.conns) == conns and state(available=True))
    devices[:] = [dev('11', PORT + 1)]
    check('a device that is removed: its connection closes', wait_for(lambda: not k.srv.open_conns(), 4) and not now('8'))
    devices[:] = []
    check('no device left: one empty report', wait_for(lambda: reports[-1][1]['states'] == [], 4))
    time.sleep(2.5)
    check('and no more', len([1 for _, r in reports[-3:] if not r['states']]) == 1)
    check('stops when told', p.stop() in (0, -15))

    print('[*] a Hub without the media fields')
    devices[:] = [dev('8')]
    MEDIA[0] = False
    k.play('audio', 'Song')
    p = start()
    becomes('gets the rest', playing='playing', volume=0.55)
    check('and no title', 'title' not in now())
    p.stop()
    MEDIA[0] = True

    print('[*] the rules of every plugin')
    devices[:] = [dev('1')]
    seen_at = [0]

    def seen(timeout):
        def new():
            hits = [i for i, (_, m, _) in enumerate(k.asked) if m.startswith('Input.') and i >= seen_at[0]]
            if hits:
                seen_at[0] = hits[0] + 1
            return hits
        return True if wait_for(new, timeout) else None
    k.players, k.srv.conns = [], []
    check_rules(BIN, os.path.join(WORK, 'rules'), os.path.join(HERE, 'manifest.json'), {'host': '127.0.0.1', 'port': PORT}, 'Info',
                seen=seen, once='PlayPause')


ids = [0]


def key(p, command, port=PORT, i='8', timeout=4, host='127.0.0.1', **more):
    """Sends it as the Hub does, and gives the answer"""
    ids[0] += 1
    p.send(command, id='k%d' % ids[0], device_id=i, config={'host': host, 'port': port}, **more)
    wait_for(lambda: 'k%d' % ids[0] in replies, timeout)
    return replies.get('k%d' % ids[0], {})


def part_keys():
    template = json.load(open(os.path.join(HERE, '..', 'devices', 'kodi.json'), encoding='utf-8-sig'))['commands']
    made = json.load(open(os.path.join(HERE, 'manifest.json')))['device_definition']['default_commands']
    names = [c['name'] for c in template]
    check('the manifest has the %d commands of the template, in its order' % len(names), len(names) == 22 and [c['name'] for c in made] == names)
    check('each with its code, and nothing else', all(c == {'name': c['name'], 'keyCode': 'PLUGIN:kodi:' + c['name']} for c in made))
    k = Kodi(PORT)
    devices[:] = [dev('8')]
    p = start()
    becomes('connected', available=True)
    for c in template:
        k.keys.clear()
        want = json.loads(c['httpBody'])
        want.pop('id')
        a = key(p, c['name'])
        check('%s: %s %s' % (c['name'], want['method'], want.get('params', '')), a.get('ok') is True and k.keys == [want])
    check('all on one connection', len(k.srv.conns) == 1)
    a = key(p, 'Nonsense')
    check('an unknown command is refused: %s' % a.get('reason'), a.get('ok') is False and len(k.keys) == 1)
    k.errors['Input.Info'] = 1
    a = key(p, 'Info')
    check("Kodi's own error is the answer: %s" % a.get('reason'), a.get('ok') is False and 'Failed to execute' in a['reason'])
    k.errors.clear()

    print('[*] many, and while the state is read')
    k.keys.clear()
    for n in range(20):
        p.send(names[n], id='m%d' % n, device_id='8', config={'host': '127.0.0.1', 'port': PORT})
    check('20 at once arrive in their order', wait_for(lambda: len(k.keys) == 20, 3) and [x['method'] for x in k.keys] == [json.loads(c['httpBody'])['method'] for c in template[:20]]
          and [x.get('params') for x in k.keys] == [json.loads(c['httpBody']).get('params') for c in template[:20]])
    check('each has one answer', wait_for(lambda: all(replies.get('m%d' % n, {}).get('ok') for n in range(20)), 2))
    k.play('audio', 'One')
    k.after['Player.GetItem'] = lambda: key(p, 'Info')
    k.say('Player.OnPlay')
    becomes('a key in the middle of a read does not disturb it', playing='playing', title='One')

    print('[*] several Kodis')
    k2 = Kodi(PORT + 1)
    devices[:] = [dev('8'), dev('9', PORT + 1)]
    becomes('the second', i='9', available=True)
    k.keys.clear()
    check('a key goes to its own Kodi only', key(p, 'Home', PORT + 1, '9').get('ok') and len(k2.keys) == 1 and not k.keys)
    k2.deaf = True
    t = time.time()
    check('one that hangs does not hold up the other', key(p, 'Home').get('ok') and time.time() - t < 0.5)
    k2.deaf = False

    print('[*] a device that is not in the list of the plugin')
    devices[:] = [dev('8')]
    wait_for(lambda: not now('9'))
    k3 = Kodi(PORT + 2)
    check('its key works all the same', key(p, 'Info', PORT + 2, '20').get('ok') and len(k3.keys) == 1)
    time.sleep(1.5)
    check('its connection stays, and it is not reported', key(p, 'Info', PORT + 2, '20').get('ok') and len(k3.srv.conns) == 1 and not now('20'))
    check('with another address: there', key(p, 'Info', PORT + 1, '20').get('ok') and len(k2.keys) == 2 and wait_for(lambda: not k3.srv.open_conns()))
    a = key(p, 'Info', i='21', host='')
    check('without an address: %s' % a.get('reason'), a.get('ok') is False)

    print('[*] no connection')
    k.keys.clear()
    k.srv.open_conns()[0].close()
    time.sleep(0.05)
    check('a short break: the key connects again', key(p, 'Info').get('ok') and len(k.keys) == 1)
    k.deaf = True
    n = len(k.srv.conns)
    t = time.time()
    a = key(p, 'Select')
    check('no answer: %s (%.1f s)' % (a.get('reason'), time.time() - t), a.get('ok') is False and time.time() - t < 3.5)
    k.deaf = False
    wait_for(lambda: len(k.srv.conns) > n, 4)
    time.sleep(1)
    check('and it is not sent a second time', len([x for x in k.keys if x['method'] == 'Input.ButtonEvent']) == 1)
    k.stop()
    time.sleep(0.3)
    t = time.time()
    a = key(p, 'Select')
    check('Kodi is gone: %s (%.1f s)' % (a.get('reason'), time.time() - t), a.get('ok') is False and time.time() - t < 1)
    k.start()
    time.sleep(0.1)
    t = time.time()
    check('back: a key does not wait for the next try', key(p, 'Info').get('ok') and time.time() - t < 0.4)
    k.say('System.OnRestart')
    time.sleep(0.2)
    n = len(k.srv.conns)
    a = key(p, 'Info')
    check('Kodi just said that it goes: %s' % a.get('reason'), a.get('ok') is False and len(k.srv.conns) == n)
    p.stop()


def part_sound():
    """Who the volume keys work on."""
    k, k2 = Kodi(PORT), Kodi(PORT + 1)
    k.volume = 100
    devices[:] = [dev('8')]
    p = start()
    print('[*] the volume keys go to a soundbar')
    k.cec = True
    becomes('100% that no key has proved: unknown, and the rest is there', power='on', playing='idle', volume=None, muted=None)
    for c in ('VolumeDown', 'VolumeUp', 'Mute', 'Mute'):
        mark, n = len(reports), k.count('Application.GetProperties')
        check(c + ' works', key(p, c).get('ok'))
        check('  Kodi is read again at once', wait_for(lambda: k.count('Application.GetProperties') > n, 0.5))
        time.sleep(2.2)
        got = since(mark)
        check('  volume and mute stay unknown', got and all(d['volume'] is None and d['muted'] is None and d['power'] == 'on' for d in got))
    k.volume = 90
    k.say('Application.OnVolumeChanged')
    time.sleep(1)
    check("a change of Kodi's own volume, not by a key: still not what is heard", state(volume=None, muted=None))
    conns = len(k.srv.conns)
    for c in k.srv.open_conns():
        c.close()
    check('(connected again)', wait_for(lambda: len(k.srv.conns) > conns, 3))
    time.sleep(1)
    check('nor after a new connection', state(power='on', volume=None, muted=None))

    print('[*] the soundbar is gone')
    k.cec = False
    key(p, 'VolumeUp')
    becomes('a key that moves Kodi: its volume', 2, volume=0.95, muted=False)
    key(p, 'VolumeUp')
    becomes('now 100% too', 2, volume=1.0, muted=False)
    key(p, 'VolumeUp')
    time.sleep(2)
    check('a key at the limit: still known', state(volume=1.0, muted=False))
    key(p, 'Mute')
    becomes('mute', 2, volume=1.0, muted=True)
    key(p, 'Mute')
    becomes('and off', 2, volume=1.0, muted=False)
    k.volume, k.muted = 70, True
    k.say('Application.OnVolumeChanged')
    becomes('changed with another remote', 2, volume=0.7, muted=True)
    k.volume, k.muted = 100, False
    k.say('Application.OnVolumeChanged')
    becomes('also to 100%', 2, volume=1.0, muted=False)
    k.cec = True
    key(p, 'Mute')
    becomes('a soundbar takes over: one key later both are unknown', 3, volume=None, muted=None)
    k.cec = False
    key(p, 'Mute')
    becomes('only a mute key works on Kodi: that says nothing of the 100%', 2, volume=None, muted=False)

    print('[*] a change that shows only when Kodi is read')
    k.cec = True
    k.after['Application.SetVolume'] = lambda: setattr(k, 'volume', 60)
    key(p, 'VolumeDown')
    becomes('the volume moved: Kodi itself', 2, volume=0.6)
    time.sleep(1.6)
    check('and it stays', state(volume=0.6))

    print('[*] keys that prove nothing')
    k.errors['Application.SetVolume'] = 1
    check('one that Kodi refuses', key(p, 'VolumeUp').get('ok') is False)
    time.sleep(2)
    check('  changes nothing', state(volume=0.6))
    k.errors.clear()
    key(p, 'Info')
    time.sleep(2)
    check('another key neither', state(volume=0.6))

    print('[*] several Kodis')
    devices[:] = [dev('8'), dev('9', PORT + 1)]
    becomes('the second has a volume', i='9', volume=0.4, muted=False)
    key(p, 'VolumeDown')
    becomes('the first has a soundbar', 3, volume=None, muted=None)
    check('the second keeps its volume', state('9', volume=0.4, muted=False))
    key(p, 'VolumeDown', PORT + 1, '9')
    becomes('and its key works', 2, i='9', volume=0.35)
    check('the first stays unknown', state(volume=None))
    held_volume(p, k, k2)
    p.stop()


class Slowly:
    """Kodi reads on while it works: answers a volume key after secs, never when that is None. A second one that comes
    before the answer to the first is seen here, as k.slow cannot show it"""
    def __init__(self, k, secs):
        self.k, self.secs, self.old, self.open, self.most, self.came = k, secs, k.srv.on_text, 0, 0, []
        k.srv.on_text = self.text

    def text(self, c, text):
        if json.loads(text)['method'] != 'Application.SetVolume':
            self.old(c, text)
            return
        self.came.append(time.monotonic())
        self.open += 1
        self.most = max(self.most, self.open)
        if self.secs is not None:
            threading.Timer(self.secs, self.answer, (c, text)).start()

    def answer(self, c, text):
        self.open -= 1
        self.old(c, text)

    def end(self):
        self.k.srv.on_text = self.old


def held_volume(p, k, k2):
    """A volume key that is held: a press, a repeat every 140 ms as from a remote, and a release"""
    k.cec = k2.cec = False

    def tell(action, command='VolumeUp', i='8', **more):
        ids[0] += 1
        p.send(command, action, id='h%d' % ids[0], device_id=i, config={'host': '127.0.0.1', 'port': PORT + (i == '9')}, **more)

    def fresh():
        for x in (k, k2):
            x.keys.clear()
            x.volume = 50

    def steps(x=k):
        return [m['params']['volume'] for m in x.keys if m['method'] == 'Application.SetVolume']

    def hold(n, command='VolumeUp', i='8', release=True):
        tell('press', command, i)
        time.sleep(0.3)
        for _ in range(n):
            tell('repeat', command, i)
            time.sleep(0.14)
        if release:
            tell('release', command, i)

    print('[*] a volume key that is held')
    for c, way, by in (('VolumeUp', 'increment', 5), ('VolumeDown', 'decrement', -5)):
        fresh()
        tell('press', c)
        time.sleep(0.1)
        tell('release', c)
        time.sleep(0.4)
        check('%s, a short press: one step' % c, steps() == [way] and k.volume == 50 + by)
        fresh()
        tell('tap', c)
        time.sleep(0.4)
        check('  a tap: one step', steps() == [way])
        fresh()
        hold(5, c)
        time.sleep(0.4)
        check('  held: its press and each repeat, %d steps' % len(steps()), steps() == [way] * 6 and k.volume == 50 + 6 * by)
        becomes('  the Hub gets the volume at the end', 3, volume=(50 + 6 * by) / 100)
    fresh()
    hold(5, 'Mute')
    time.sleep(0.3)
    check('Mute held: once', [m['method'] for m in k.keys] == ['Application.SetMute'])
    key(p, 'Mute')

    print('[*] what makes no step')
    fresh()
    tell('press')
    time.sleep(0.1)
    tell('repeat', ts=int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 5000)
    time.sleep(0.3)
    check('a repeat that waited for long', len(steps()) == 1)
    tell('repeat', 'VolumeDown')
    time.sleep(0.2)
    check('a repeat of the other volume key', len(steps()) == 1)
    tell('repeat')
    time.sleep(0.2)
    check('(one of the key itself does)', steps() == ['increment'] * 2)
    tell('release')
    time.sleep(0.05)
    tell('repeat')
    time.sleep(0.3)
    check('a repeat after the release', len(steps()) == 2)
    for c in ('Info', 'Mute', 'DirectionDown'):
        fresh()
        hold(1, release=False)
        n = len(steps())
        check('(%s is done)' % c, key(p, c).get('ok'))
        tell('repeat')
        time.sleep(0.3)
        check('a repeat after another key, %s' % c, n == 2 and len(steps()) == 2)
        tell('release')
    key(p, 'Mute')

    print('[*] the plugin is busy meanwhile')

    def at_once(*what):
        """All of it waits for the plugin when it looks again"""
        fresh()
        tell('press')
        time.sleep(0.2)
        os.kill(p.proc.pid, signal.SIGSTOP)
        try:
            for a, c in what:
                tell(a, c)
        finally:
            os.kill(p.proc.pid, signal.SIGCONT)
        time.sleep(0.5)
        return len(steps()) - 1
    up = ('repeat', 'VolumeUp')
    check('four repeats at once: one step', at_once(up, up, up, up) == 1)
    tell('release')
    check('repeats and the release: none', at_once(up, up, up, up, ('release', 'VolumeUp')) == 0)
    check('a repeat, another key and the release: none', at_once(up, ('tap', 'Info'), ('release', 'VolumeUp')) == 0
          and k.keys[-1]['method'] == 'Input.Info')

    print('[*] late and missing answers')
    fresh()
    s = Slowly(k, 0.5)
    hold(10)
    at = time.monotonic()
    time.sleep(1.2)
    check('late answers: %d steps for 10 repeats, never two at the same time' % len(s.came), 3 <= len(s.came) <= 5 and s.most == 1)
    check('nothing is sent after the release', s.came[-1] <= at)
    s.end()
    fresh()
    s = Slowly(k, 0.4)
    tell('press')
    time.sleep(0.1)
    tell('repeat')
    tell('release')
    time.sleep(1)
    check('let go before the answer: one step', len(s.came) == 1)
    s.end()
    s = Slowly(k, None)
    conns = len(k.srv.conns)
    hold(25)  # longer than JOB_MS; what else is asked is answered, so the connection stays
    check('no answer: only the press, also after the wait for it is over', len(s.came) == 1 and len(k.srv.conns) == conns)
    s.end()
    fresh()
    hold(2)
    time.sleep(0.3)
    check('the next press works again', steps() == ['increment'] * 3)

    print('[*] the connection breaks')

    def cut():
        n = len(k.srv.conns)
        for c in k.srv.open_conns():
            c.close()
        return n
    fresh()
    hold(1, release=False)
    n = cut()
    time.sleep(0.05)
    tell('repeat')
    tell('release')
    check('(connected again)', wait_for(lambda: len(k.srv.conns) > n, 3))
    time.sleep(0.6)
    check('a repeat and the release without a connection: nothing is sent later', len(steps()) == 2)
    fresh()
    hold(1, release=False)
    n = cut()
    wait_for(lambda: len(k.srv.conns) > n, 3)
    time.sleep(0.5)
    tell('repeat')
    time.sleep(0.3)
    check('the hold does not go on on the new one', len(steps()) == 2)
    tell('release')
    fresh()
    hold(2)
    time.sleep(0.3)
    check('a new press does', steps() == ['increment'] * 3)

    print('[*] two Kodis')
    fresh()
    for a in ['press'] + ['repeat'] * 4 + ['release']:
        tell(a)
        tell(a, 'VolumeDown', '9')
        time.sleep(0.14)
    time.sleep(0.3)
    check('both held at the same time, one up and one down', steps() == ['increment'] * 5 and steps(k2) == ['decrement'] * 5)
    fresh()
    tell('press')
    hold(1, i='9')
    tell('repeat')
    time.sleep(0.3)
    check('the release of one does not end the other', len(steps()) == 2 and len(steps(k2)) == 2)
    tell('release')
    fresh()
    s = Slowly(k, None)
    tell('press')
    hold(4, i='9')
    time.sleep(0.3)
    check('one that does not answer does not hold up the other', len(s.came) == 1 and len(steps(k2)) == 5)
    tell('release')
    s.end()


LOADING = 4.0  # -DLOADING_MS


def part_loading():
    """As seen on a real Kodi: a film that replaces a video has its title at once, and the other's position until it runs"""
    k = Kodi(PORT)
    devices[:] = [dev('8')]
    k.play('video', 'Old', at=30, total=287)
    p = start()
    becomes('a video, already running when the plugin connects: with its position', playing='playing', title='Old', duration=287)
    k.runs = False

    def loads(title, kind='video'):
        """It is announced, and the position is still the old one"""
        time.sleep(1.2)  # an OnAVStart just before counts for this one
        k.time, k.total = 32, 287
        mark = len(reports)
        k.players = []
        pid = {'audio': 0, 'video': 1}[kind]
        k.players, k.item[pid], k.speed[pid] = [{'playerid': pid, 'type': kind, 'playertype': 'internal'}], song(title), 1
        k.say('Player.OnPlay')
        return mark

    def runs(total, at=0):
        k.time, k.total = at, total
        k.say('Player.OnAVStart')

    def old(mark, title):
        return [d for d in since(mark) if d.get('title') == title and d.get('duration') == 287]
    print('[*] a film that replaces a video')
    mark = loads('Film')
    becomes('its title at once, without a position and a length', 1, playing='playing', title='Film', elapsed=None, duration=None)
    for m in ('Player.OnAVChange', 'Player.OnSeek', 'Player.OnSpeedChanged'):
        k.say(m)
        time.sleep(0.5)
    check('read again: still none', state(playing='playing', title='Film', elapsed=None, duration=None))
    k.speed[1] = 0
    k.say('Player.OnPause')
    becomes('paused while it loads', playing='paused', title='Film', elapsed=None, duration=None)
    k.speed[1] = 1
    k.say('Player.OnResume')
    becomes('and resumed', playing='playing', title='Film', elapsed=None, duration=None)
    runs(11998)
    becomes('it runs: its own', 1, title='Film', duration=11998)
    check('from the start', now()['elapsed'] <= 2)
    check('never the length of the other one', not old(mark, 'Film'))

    print('[*] the end of a read')
    mark = loads('Second')
    k.after['Player.GetProperties'] = lambda: runs(500)
    k.say('Player.OnSeek')
    becomes('it runs just after the old position was read', title='Second', duration=500)
    check('never the other length', not old(mark, 'Second'))

    print('[*] the news that it runs does not come')
    t = time.time()
    mark = loads('Third')
    becomes('no position at first', 1, title='Third', duration=None)
    k.time, k.total = 5, 700
    becomes('but not for ever', LOADING + 2, title='Third', duration=700)
    check('  not before the time is over (%.1f s)' % (time.time() - t), time.time() - t >= LOADING)
    check('  never the other length', not old(mark, 'Third'))

    print('[*] Kodi 19: it runs, and then it plays')
    time.sleep(1.2)
    k.item[1] = song('Fourth')
    runs(900)
    k.say('Player.OnPlay')
    becomes('its position at once', 1, title='Fourth', duration=900)
    time.sleep(1)
    check('and it stays', state(title='Fourth', duration=900))

    print('[*] stopped while it loads')
    loads('Fifth')
    becomes('it loads', 1, title='Fifth', duration=None)
    k.players = []
    k.say('Player.OnStop', {'end': False})
    becomes('idle', playing='idle')
    k.play('video', 'Sixth', at=3, total=600)
    k.say('Player.OnAVStart')
    becomes('the next one has its position', title='Sixth', duration=600)
    mark = loads('Song', 'audio')
    becomes('music the same way', 1, playing='playing', title='Song', duration=None)
    runs(210)
    becomes('and its own length', 1, title='Song', duration=210)
    check('never the length of the video', not old(mark, 'Song'))
    p.stop()


SAVER = 3.0  # SAVER_MS


def part_saver():
    """As seen on a real Kodi: activated, deactivated 0.15 s later, and then an ordinary player starts"""
    k, k2 = Kodi(PORT), Kodi(PORT + 1)
    aerial = {'type': 'movie', 'label': 'comp_x_SDR_4K_HEVC.mov', 'title': '', 'artist': [], 'album': '', 'showtitle': '', 'channel': ''}
    devices[:] = [dev('8'), dev('9', PORT + 1)]
    p = start()
    becomes('idle', playing='idle')
    becomes('the second too', i='9', playing='idle')

    def plays(item, wait=1.0, kind='video', active=True, before=None):
        """The screensaver starts, and then this item"""
        if active:
            k.say('GUI.OnScreensaverActivated')
            time.sleep(0.15)
            k.say('GUI.OnScreensaverDeactivated', {'shuttingdown': False})
        time.sleep(max(0, wait - 0.15))
        if before:
            before()
        mark = len(reports)
        k.players = []
        k.play(kind)
        k.item[k.players[0]['playerid']] = dict(item)
        k.changes('Player.OnPlay', 'Player.OnAVChange', 'Player.OnAVStart')
        return mark

    def stops(end=False):
        k.players = []
        k.say('Player.OnStop', {'end': end, 'item': {'title': '', 'type': 'movie'}})
        if not end:
            time.sleep(1.2)
            wait_for(lambda: state(playing='idle'), 2)

    def idle(name, mark, secs=2.3):  # a report comes every 2 s, also without a change
        time.sleep(secs)
        got = since(mark)
        check(name, {d['playing'] for d in got} == {'idle'} and not [d for d in got if d.get('title')] and state(playing='idle'))

    print('[*] the video of a screensaver')
    for wait in (0.2, 1.7, SAVER - 0.4):
        idle('%.1f s after the screensaver: idle, without a title' % wait, plays(aerial, wait))
        stops()
    mark = plays(aerial)
    idle('(another one)', mark)
    n = k.count('Player.GetProperties')
    k.say('Player.OnSeek')
    wait_for(lambda: k.count('Player.GetProperties') > n)
    idle('read again: still idle', mark)
    stops(end=True)
    time.sleep(0.5)
    idle('its next video, after the end of this one', plays(aerial, active=False))
    with open(p.log_path) as f:
        n = f.read().count('a video of the screensaver')
    check('the log tells it once for each video: %d' % n, n == 5)
    stops()
    plays(aerial, active=False)
    becomes('stopped, and then the same file without a screensaver: it plays', playing='playing', title=aerial['label'])
    stops()

    print('[*] what somebody plays at that moment')
    plays(aerial, SAVER + 0.4)
    becomes('too late for a screensaver', playing='playing', title=aerial['label'])
    stops()
    for name, item in (('a film of the library', dict(aerial, id=425, label='Film')), ('one with a title', dict(aerial, title='Film')),
                       ('an episode', dict(aerial, showtitle='Show', label='Film')), ('live TV', dict(aerial, type='channel', channel='Film'))):
        plays(item)
        becomes(name + ': it plays', playing='playing')
        stops()
    plays(song('Music'), kind='audio')
    becomes('music: it plays', playing='playing', title='Music')
    stops()
    plays(dict(aerial, type='unknown', label='track.mp3'), kind='audio')
    becomes('music without a title: it plays', playing='playing', title='track.mp3')
    plays(aerial, active=False)
    stops()
    plays(aerial, before=lambda: key(p, 'Select'))
    becomes('a key in between: it plays', playing='playing', title=aerial['label'])
    stops()
    plays(aerial)
    time.sleep(0.8)
    k.item[1] = dict(aerial, title='Film')
    k.say('Player.OnAVStart')
    becomes('a title that comes later: it plays', playing='playing', title='Film')
    k.item[1] = dict(aerial)
    k.say('Player.OnAVChange')
    becomes('and it stays what it is', title=aerial['label'], playing='playing')
    stops()

    print('[*] more')
    k.play('audio', 'Music')
    k.say('Player.OnPlay')
    becomes('music', playing='playing', title='Music')
    k.say('GUI.OnScreensaverActivated')
    time.sleep(1.2)
    check('a screensaver without a video: the music plays on', state(playing='playing', title='Music'))
    k.players = []
    k.say('Player.OnStop', {'end': False})
    k.players = [{'playerid': 1, 'type': 'video'}]
    k.item[1], k.speed[1] = dict(aerial), 1
    k.say('Player.OnPlay')
    becomes('its video stops the music: idle', playing='idle')
    stops()
    k.say('GUI.OnScreensaverActivated')
    time.sleep(0.5)
    k2.play('video')
    k2.item[1] = dict(aerial)
    k2.say('Player.OnPlay')
    becomes("the screensaver of one Kodi does not count for another", i='9', playing='playing')
    check('each has its own state', state(playing='idle'))
    p.stop()


def part_joins():
    """Seen on a real Hub: the plugin connects while a screensaver's video plays, and missed what Kodi said before it"""
    k = Kodi(PORT)
    aerial = {'type': 'movie', 'label': 'comp_x_SDR_4K_HEVC.mov', 'title': '', 'artist': [], 'album': '', 'showtitle': '', 'channel': ''}
    devices[:] = [dev('8')]

    def video(kind='video', speed=1, **item):
        k.players = []
        k.play(kind, speed=speed, at=50)
        k.item[k.players[0]['playerid']] = dict(aerial, **item)

    def again(secs=0.6):
        """A new connection; whatever plays goes on"""
        k.stop()
        time.sleep(0.2)
        k.start()
        n = k.count('JSONRPC.SetConfiguration')
        mark = len(reports)
        wait_for(lambda: k.count('JSONRPC.SetConfiguration') > n, 6)
        time.sleep(secs)
        return mark

    def unknown(name, mark=None, secs=2.3):
        ok = wait_for(lambda: state(available=True, power='on', playing=None), 4)
        mark = len(reports) if mark is None else mark
        time.sleep(secs)
        got = since(mark) + [now()]
        check(name if ok else '%s: %s' % (name, now()), ok and {(d['power'], d.get('playing')) for d in got} == {('on', None)}
              and not [d for d in got if d.get('title') or d.get('elapsed') is not None or d.get('duration') is not None])

    def ends(end):
        k.players = []
        k.say('Player.OnStop', {'end': end, 'item': {'title': '', 'type': 'movie'}})

    print('[*] a video without any title that plays already')
    video()
    p = start()
    unknown('on, and what plays is unknown, without a title or position')
    k.say('Player.OnSeek')
    k.say('Application.OnVolumeChanged')
    unknown('read again: still unknown')
    ends(True)
    time.sleep(0.5)
    video()
    mark = len(reports)
    k.changes('Player.OnPlay', 'Player.OnAVChange', 'Player.OnAVStart')
    unknown('the next one, right after its end: unknown too', mark)
    with open(p.log_path) as f:
        n = f.read().count('maybe, so what plays is unknown')
    check('the log tells it once for each video: %d' % n, n == 2)
    ends(False)
    becomes('somebody stops it: idle', playing='idle')
    video()
    k.changes('Player.OnPlay', 'Player.OnAVStart')
    becomes('the same file after that: it plays', playing='playing', title=aerial['label'])

    print('[*] what ends the doubt')
    again()
    unknown('a new connection: unknown', secs=0.5)
    k.speed[1] = 0
    k.say('Player.OnPause')
    becomes('paused: somebody is there', playing='paused', title=aerial['label'])
    k.speed[1] = 1
    k.say('Player.OnResume')
    becomes('and it plays on', playing='playing', title=aerial['label'])
    again()
    unknown('unknown', secs=0.5)
    k.changes('Player.OnPause', 'Player.OnResume')
    becomes('paused and resumed before it was read: it plays', playing='playing', title=aerial['label'])
    again()
    unknown('unknown', secs=0.5)
    check('a key is done', key(p, 'Select').get('ok'))
    becomes('a key through the plugin: it plays', playing='playing', title=aerial['label'])
    again()
    unknown('unknown', secs=0.5)
    k.item[1] = dict(aerial, title='Film')
    k.say('Player.OnAVChange')
    becomes('a title: it plays', playing='playing', title='Film')
    k.item[1] = dict(aerial)
    k.say('Player.OnAVChange')
    becomes('and it stays what it is', playing='playing', title=aerial['label'])

    print('[*] what is never in doubt')
    for name, item, want in (('a film with a title', dict(title='Film'), 'playing'), ('a film of the library', dict(id=425, label='Film'), 'playing'),
                             ('live TV', dict(type='channel', channel='Film'), 'playing'), ('music without a title', dict(kind='audio', type='unknown'), 'playing'),
                             ('a paused video without a title', dict(speed=0), 'paused')):
        video(**item)
        mark = again()
        becomes(name + ' that plays already: ' + want, playing=want)
        check('and it was never unknown', all(d.get('playing') for d in since(mark) if d['power'] == 'on'))

    print('[*] a start just after the connection')
    k.players = []
    again(0.1)
    becomes('idle', playing='idle')
    time.sleep(SAVER)
    video()
    k.changes('Player.OnPlay', 'Player.OnAVStart')
    becomes('later than the screensaver can be: it plays', playing='playing', title=aerial['label'])
    ends(False)
    becomes('idle again', playing='idle')
    again(0.1)
    video()
    k.changes('Player.OnPlay', 'Player.OnAVStart')
    unknown('at once: unknown', secs=0.5)
    ends(False)
    becomes('stopped: idle', playing='idle')
    again(0.1)
    k.say('GUI.OnScreensaverActivated')
    time.sleep(0.3)
    video()
    k.changes('Player.OnPlay', 'Player.OnAVStart')
    becomes('the screensaver was announced: idle', playing='idle')
    time.sleep(1.5)
    check('and it stays idle', state(playing='idle'))
    p.stop()


def part_scroll():
    """An arrow that is held, as the Hub tells it: a press, a word every now and then, and a release"""
    k = Kodi(PORT)
    devices[:] = [dev('8')]
    p = start()
    becomes('idle', playing='idle')
    conf = {'host': '127.0.0.1', 'port': PORT}
    got = []  # when, the button, how long it was held (None: a single step)

    def text(c, t, old=k.srv.on_text):
        m = json.loads(t)
        if m['method'] == 'Input.ButtonEvent':
            got.append((time.time(), m['params']['button'], m['params'].get('holdtime')))
            check_params.append(set(m['params']) <= {'button', 'keymap', 'holdtime'} and m['params']['keymap'] == 'R1')
        old(c, t)
    k.srv.on_text, check_params = text, []

    def tell(action, command='DirectionDown', **more):
        ids[0] += 1
        p.send(command, action, id='s%d' % ids[0], device_id='8', config=conf, **more)

    def hold(secs, beat=0.18, first=None, command='DirectionDown', release=True):
        """Gives when it was let go"""
        got.clear()
        tell('press', command)
        time.sleep(beat if first is None else first)
        end = time.time() + secs
        while time.time() < end:
            tell('repeat', command)
            time.sleep(beat)
        if release:
            tell('release', command)
        t = time.time()
        time.sleep(0.25)
        return t

    def quiet(name, t):
        check(name + ': nothing after the release', not [x for x in got if x[0] > t + 0.06])

    print('[*] a list')
    tell('tap')
    time.sleep(0.8)
    check('a tap: one step', [x[1:] for x in got] == [('down', None)])
    got.clear()
    tell('press')
    time.sleep(0.1)
    tell('release')
    time.sleep(0.8)
    check('a short press: one step', [x[1:] for x in got] == [('down', None)])
    for name, beat, first in (('the web app', 0.18, 0.18), ('an Elite', 0.3, 0.3), ('a Companion', 0.14, 0.35)):
        t = hold(1.5, beat, first)
        steps, held = [x for x in got if x[2] is None], [x for x in got if x[2] is not None]
        gaps = [b[0] - a[0] for a, b in zip(held, held[1:])]
        check('%s: one step, and then %d messages, %.0f ms apart' % (name, len(held), 1000 * sum(gaps) / max(1, len(gaps))),
              len(steps) == 1 and got[0] == steps[0] and len(held) >= 22 and 0.045 <= sum(gaps) / len(gaps) <= 0.06)
        check('each says how long it is down, %d to %d ms' % (held[0][2], held[-1][2]),
              all(abs((x[0] - got[0][0]) * 1000 - x[2]) < 40 for x in held) and {x[1] for x in got} == {'down'})
        check('it starts with the first word of a hold', abs(held[0][0] - got[0][0] - first) < 0.05)
        quiet(name, t)
    for c, b in (('DirectionUp', 'up'), ('DirectionLeft', 'left'), ('DirectionRight', 'right')):
        hold(0.4, command=c)
        check('%s scrolls too' % c, len(got) > 5 and {x[1] for x in got} == {b})
    check('the same parameters as a press', all(check_params))

    print('[*] what ends it')
    t = hold(0.4, release=False)
    time.sleep(0.8)
    last = got[-1][0] - t + 0.18
    check('a release that is lost: it ends by itself, %.2f s after the last word' % last, 0.45 < last < 0.65)
    n = len(got)
    tell('repeat')
    time.sleep(0.2)
    check('a word that comes late after all: it goes on', len(got) > n)
    tell('release')
    time.sleep(0.1)
    n = len(got)
    tell('repeat')
    time.sleep(0.3)
    check('one after the release does not', len(got) == n)
    hold(0.3, release=False)
    check('another key is done', key(p, 'Select').get('ok'))
    n = len(got)
    tell('repeat')
    time.sleep(0.3)
    check('and the arrow does not go on after it', len(got) == n and got[-1][1] == 'select')
    got.clear()
    tell('press')
    time.sleep(0.1)
    tell('repeat', ts=int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 5000)
    time.sleep(0.3)
    check('a word that waited for long does not count', len(got) == 1)
    tell('release')

    print('[*] no more than Kodi takes')
    k.slow = 0.2
    t = hold(1.2)
    time.sleep(1)  # what is in its queue comes too
    check('a slow Kodi is asked one at a time: %d' % len(got), 4 <= len(got) <= 9)
    check('at most one is on its way at the release', len([x for x in got if x[0] > t]) <= 1)
    k.slow = 0
    time.sleep(0.5)
    k.deaf = True
    hold(1)
    check('one that does not answer gets the press only', len(got) == 1)
    k.deaf = False
    wait_for(lambda: state(playing='idle') and key(p, 'Info').get('ok'), 8)

    print('[*] a film')
    k.play('video', 'Film')
    k.say('Player.OnPlay')
    becomes('it plays', playing='playing')
    t = hold(1.4, command='DirectionRight')
    gaps = [b[0] - a[0] for a, b in zip(got[1:], got[2:])]
    check('single steps, %.0f ms apart' % (1000 * sum(gaps) / max(1, len(gaps))), 7 <= len(got) <= 12 and not [x for x in got if x[2] is not None] and min(gaps) > 0.14)
    quiet('a film', t)
    k.end('video')
    k.play('audio', 'Song')
    k.changes('Player.OnStop', 'Player.OnPlay')
    becomes('music', title='Song')
    hold(0.5)
    check('with music it scrolls', len([x for x in got if x[2]]) > 6)

    k.end('audio')
    k.say('Player.OnStop', {'end': False})
    becomes('idle again', playing='idle')
    tell('press')
    time.sleep(0.1)
    n = len(k.srv.conns)
    for i in range(12):
        tell('repeat')
        time.sleep(0.1)
        if i == 2:
            k.srv.open_conns()[0].close()
            time.sleep(0.05)
            got.clear()
    check('the connection breaks: a new one, and the hold does not go on there', len(k.srv.conns) > n and not got)
    tell('release')

    print('[*] the other keys')
    for c in ('Select', 'Back', 'PlayPause', 'Mute', 'Info'):  # a volume key goes on: see part_sound
        k.keys.clear()
        hold(0.5, command=c)
        check('%s: once' % c, len(k.keys) == 1)
    tell('press')
    time.sleep(0.05)
    tell('repeat')
    time.sleep(0.1)
    k.say('System.OnRestart')
    time.sleep(0.15)
    got.clear()
    tell('repeat')
    time.sleep(0.4)
    check('Kodi goes: nothing more is sent', not got)
    p.stop()


def send_raw(p, data):
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        s.sendto(json.dumps(data).encode(), p.sock)


def part_config():
    """Built with a minute between two looks at the list: only an event can be faster"""
    k, k2 = Kodi(PORT), Kodi(PORT + 1)
    k2.volume = 7
    devices[:] = [dev('8')]
    p = start()
    becomes('the list is read at the start', available=True)

    def event(*files, **more):
        send_raw(p, {'event': 'config_changed', 'data': dict({'type': 'config_changed', 'seq': 1, 'ts': 1, 'files': list(files)}, **more)})
    time.sleep(1.5)
    n = LISTS[0]
    event('activities')
    time.sleep(0.5)
    check('a change of something else: not read', LISTS[0] == n)
    devices[:] = [dev('8'), dev('9', PORT + 1)]
    t = time.time()
    event('devices')
    becomes('a new device', 2, i='9', available=True, volume=0.07)
    print('    after %.2f s' % (time.time() - t))
    check('one read, and the first keeps its connection', LISTS[0] == n + 1 and len(k.srv.conns) == 1)
    mark = len(reports)
    for _ in range(5):
        event('activities', 'devices')
        time.sleep(0.05)
    time.sleep(1)
    check('saved five times without a change: no connection is touched, nothing becomes unknown',
          len(k.srv.conns) == len(k2.srv.conns) == 1 and all(d['available'] for d in since(mark, '8') + since(mark, '9')))

    k3 = Kodi(PORT + 2)
    k3.volume = 33
    devices[:] = [dev('8', PORT + 2), dev('9', PORT + 1)]
    event('devices')
    becomes('another address', 2, volume=0.33)
    check('the old connection closes, the other device keeps its own', wait_for(lambda: not k.srv.open_conns()) and len(k2.srv.conns) == 1)
    devices[:] = [dev('8'), dev('9', PORT + 1)]
    check('a key that overtakes the change goes to the new address', key(p, 'Info').get('ok') and len(k.keys) == 1 and not k3.keys)
    event('devices')

    print('[*] changed while the list is read')
    SLOW_LIST[0] = 0.5
    n = LISTS[0]
    event('devices')
    time.sleep(0.2)
    devices[:] = [dev('9', PORT + 1)]
    event('devices')
    check('read once more', wait_for(lambda: reports[-1][1]['states'] and not now('8'), 3) and LISTS[0] <= n + 3)
    SLOW_LIST[0] = 0
    devices[:] = [dev('9', PORT + 1, source=None)]
    event('devices')
    check('the state source is taken away: no report', wait_for(lambda: not reports[-1][1]['states'], 2) and len(k2.srv.conns) == 1)
    devices[:] = [dev('9', PORT + 1)]
    event('devices')
    becomes('and given back', 2, i='9', available=True)
    k2.keys.clear()
    event('devices', command='Info', action='tap', device_id='9', config={'host': '127.0.0.1', 'port': PORT + 1})
    time.sleep(0.5)
    check('a command in an event is not run', not k2.keys)
    p.stop()


def part_races():
    k = Kodi(PORT)
    k.play('audio', 'One', at=100)
    devices[:] = [dev('8')]
    k.slow = 0.3
    p = start()
    time.sleep(0.9)
    check('nothing is said before everything was read', not [d for d in since(0) if d['available']])
    becomes('starts while it plays', available=True, playing='playing', title='One')
    k.slow = 0

    def after_stop():
        k.end('audio')
        k.say('Player.OnStop')

    print('[*] a change during each answer')
    for when in ('before', 'after'):
        for m in ('Application.GetProperties', 'Player.GetActivePlayers', 'Player.GetItem', 'Player.GetProperties'):
            at = '%s %s' % (when, m.split('.')[1])
            k.play('audio', 'One', at=100)
            k.say('Player.OnPlay')
            wait_for(lambda: state(playing='playing', title='One'), 4)
            time.sleep(0.4)

            mark = len(reports)
            getattr(k, when)[m] = lambda: k.changes(lambda: k.play('audio', 'Two', at=0), 'Player.OnStop', 'Player.OnPlay')
            k.say('Player.OnSeek')
            becomes('a new track ' + at, title='Two')
            got = since(mark)
            check('  never the old title with the new position, never idle',
                  not [d for d in got if d['playing'] != 'playing' or (d.get('title') == 'One') != ((d.get('elapsed') or 0) >= 100)])

            getattr(k, when)[m] = lambda: (k.speed.update({0: 0}), k.say('Player.OnPause'))
            k.say('Player.OnSeek')
            becomes('a pause ' + at, playing='paused')

            getattr(k, when)[m] = after_stop
            k.say('Player.OnSeek')
            becomes('a stop ' + at, playing='idle')

    def one():
        k.play('audio', 'One', at=100)
        k.say('Player.OnPlay')
        wait_for(lambda: state(playing='playing', title='One') and now()['elapsed'] >= 100, 4)
        time.sleep(0.5)
        return len(reports)

    def mixed(mark):
        return [d for d in since(mark) if (d.get('title') == 'One') != ((d.get('elapsed') or 0) >= 100)]
    for m in ('Application.GetProperties', 'Player.GetActivePlayers', 'Player.GetItem', 'Player.GetProperties'):
        mark = one()
        k.before[m] = lambda: k.changes(lambda: k.play('audio', 'Two', at=0), 'Player.OnPlay')
        k.say('Player.OnSeek')
        becomes('a new track without a stop, at ' + m.split('.')[1], title='Two')
        check('  not mixed with the old one', not mixed(mark))
    mark = one()
    k.before['Player.GetProperties'] = lambda: k.play('audio', 'Two', at=0)
    k.after['Player.GetProperties'] = lambda: (time.sleep(0.06), k.say('Player.OnPlay'))
    k.say('Player.OnSeek')
    becomes('a new track that is told after the last answer', title='Two')
    check('  not mixed with the old one', not mixed(mark))
    mark = one()
    k.before['Player.GetProperties'] = lambda: [c.send({'jsonrpc': '2.0', 'id': 1, 'result': {'speed': 0, 'time': hms(5), 'totaltime': hms(9), 'live': False}})
                                                for c in k.srv.open_conns()]
    k.say('Player.OnSeek')
    time.sleep(2.2)
    check('the answer to an old question does not count', len(reports) > mark and {(d['playing'], d['duration']) for d in since(mark)} == {('playing', 200)})

    print('[*] changes that come together')
    k.play('audio', 'One')
    k.say('Player.OnPlay')
    becomes('plays', title='One')
    mark = len(reports)
    k.end('audio')
    k.say('Player.OnStop')
    time.sleep(0.25)
    k.play('audio', 'Two')
    k.say('Player.OnPlay')
    becomes('the next track after a stop', title='Two')
    k.end('audio')
    k.changes('Player.OnStop', 'Player.OnPlay')
    time.sleep(1.2)
    k.play('audio', 'Three')
    becomes('a track that starts slowly', title='Three')
    for i in range(10):
        k.end('audio')
        k.say('Player.OnStop')
        time.sleep(0.05)
        k.play('audio', 'Skip %d' % i)
        k.say('Player.OnPlay')
        time.sleep(0.05)
    becomes('ten quick skips: the last one', title='Skip 9')
    check('never idle or unknown in all of this', {d['playing'] for d in since(mark)} == {'playing'})
    k.end('audio')
    k.changes('Player.OnPlay')
    becomes('a play that never starts is idle in the end', 5, playing='idle')

    print('[*] a player that is gone, and answers that do not come')
    k.play('audio', 'One')
    k.say('Player.OnPlay')
    becomes('plays', title='One')
    k.before['Player.GetItem'] = lambda: k.end('audio')
    k.say('Player.OnSeek')
    becomes('ended without a word during a read', playing='idle')
    k.play('audio', 'One')
    k.say('Player.OnPlay')
    becomes('plays', title='One')
    k.errors['Player.GetItem'] = 1
    n = k.count('Player.GetItem')
    k.say('Player.OnPlay')
    time.sleep(GRACE - 1)
    check('a read that fails: what was known holds', state(playing='playing', title='One'))
    becomes('but not for ever', 3, **UNKNOWN)
    check('and Kodi is not asked without end', k.count('Player.GetItem') - n <= 8)
    k.errors.clear()
    becomes('back when it can be read', 7, available=True, title='One')
    n = len(k.srv.conns)
    for i in range(30):
        k.volume = i
        k.say('Application.OnVolumeChanged')
        time.sleep(0.03)
    becomes('a volume key that is held', volume=0.29)
    k.say('Input.OnInputRequested')
    k.say('Player.OnNothingKnown')
    for c in k.srv.open_conns():
        for junk in ('', '{', '[]', 'null', '{"id":1}', '{"method":5}', '{"result":{"volume":3},"id":999999}', '{"id":1,"result":', '"' * 300):
            c.send(junk)
    time.sleep(0.5)
    check('messages that make no sense do no harm', p.proc.poll() is None and len(k.srv.conns) == n and state(volume=0.29))
    p.stop()


def part_leaving():
    k = Kodi(PORT)
    k.play('audio', 'One', at=10)
    devices[:] = [dev('8')]
    k.stop()
    k.can = True
    p = start()
    time.sleep(1)
    check('Kodi is not there: unknown', state(**UNKNOWN))
    s = pair(p)
    check('Check connection: the port is closed', s.get('ok') is False and 'remote control' in s['message'])
    k.start()
    becomes('found when it starts', available=True, power='on', title='One')
    becomes_on = dict(available=True, power='on')

    print('[*] Kodi says that it goes')
    for name, method, data, can in (
            ('quit', 'System.OnQuit', {'exitcode': 0}, True), ('app restart', 'System.OnQuit', {'exitcode': 65}, True),
            ('reboot', 'System.OnQuit', {'exitcode': 66}, True), ('a code nobody knows', 'System.OnQuit', {'exitcode': 200}, True),
            ('a code that is no number', 'System.OnQuit', {'exitcode': '64'}, True), ('no code', 'System.OnQuit', None, True),
            ('restart', 'System.OnRestart', None, True), ('sleep', 'System.OnSleep', None, True),
            ('sleep with a code', 'System.OnSleep', {'exitcode': 64}, True),
            ('shutdown, and canshutdown is false', 'System.OnQuit', {'exitcode': 64}, False),
            ('shutdown, and canshutdown is not known', 'System.OnQuit', {'exitcode': 64}, None)):
        if k.can is not can:
            k.can, n = can, len(k.srv.conns)
            k.srv.open_conns()[0].close()
            wait_for(lambda: len(k.srv.conns) > n, 2)
            time.sleep(1)
            says = 'canshutdown ' + {True: 'true', False: 'false', None: 'not given'}[can]
            check('the log says: ' + says, p.logged(says))
        t, n = time.time(), len(k.srv.conns)
        k.say(method, data)
        ok = wait_for(lambda: state(**UNKNOWN), 1.5)
        check('%s: unknown at once' % name, ok and not now().get('title') and now()['volume'] is None)
        time.sleep(max(0, t + LEAVING - 0.3 - time.time()))
        check('  no new connection while it goes', len(k.srv.conns) == n and state(**UNKNOWN))
        k.slow = 0.15
        ok = wait_for(lambda: len(k.srv.conns) > n, 2)
        check('  connected again: unknown until it was read', ok and state(**UNKNOWN))
        k.slow = 0
        becomes('  then on', title='One', **becomes_on)
    check('the exit code is in the log', p.logged('exit code 64'))

    p.stop()


def part_outages():
    k = Kodi(PORT)
    k.can = True
    k.play('audio', 'One', at=10)
    devices[:] = [dev('8')]
    p = start()
    becomes_on = dict(available=True, power='on')
    becomes('plays', title='One', **becomes_on)

    print('[*] the connection drops')
    mark = len(reports)
    k.srv.open_conns()[0].close()
    time.sleep(1.5)
    check('it is back soon: nobody notices', all(d['available'] for d in since(mark)) and state(title='One'))
    k.stop()
    t = time.time()
    time.sleep(GRACE - 1)
    check('longer: the last state holds', state(title='One', **becomes_on))
    becomes('until the grace period is over', 3, **UNKNOWN)
    check('which is %.1f s' % (reports[-1][0] - t), GRACE - 0.5 <= time.time() - t <= GRACE + 2)
    time.sleep(2)
    check('and it stays unknown', state(**UNKNOWN))
    k.play('video', 'Film')
    k.start()
    becomes('back, with what plays now', title='Film', **becomes_on)

    print('[*] a connection that is dead')
    time.sleep(2)
    n = k.count('JSONRPC.Ping')
    check('silence: Kodi is asked for a sign of life', wait_for(lambda: k.count('JSONRPC.Ping') > n, 4) and state(**becomes_on))
    n = len(k.srv.conns)
    k.deaf = True
    check('no answer: a new connection', wait_for(lambda: len(k.srv.conns) > n, 5))
    becomes('one that never answers: unknown', 6, **UNKNOWN)
    k.deaf = False
    becomes('it answers again', 6, **becomes_on)
    check('one connection, not several', wait_for(lambda: len(k.srv.open_conns()) == 1, 3))

    print('[*] several Kodis, and ports that are something else')
    mute = socket.socket()  # takes a connection and never says a word
    mute.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    mute.bind(('127.0.0.1', PORT + 2))
    mute.listen(8)
    devices[:] = [dev('8'), dev('12', PORT + 2), dev('13', HUB_PORT), dev('14', PORT, host='no-such-name.invalid'),
                  dev('15', PORT, host='192.0.2.1')]  # an address nobody has
    check('each is in the report', wait_for(lambda: len(reports[-1][1]['states']) == 5, 4))
    time.sleep(1)
    k.volume = 66
    t = time.time()
    k.say('Application.OnVolumeChanged')
    becomes('the others do not hold up the one that works', 1.5, volume=0.66)
    check('they are unknown', all(state(i, **UNKNOWN) for i in ('12', '13', '14', '15')))
    devices[:] = [dev('8'), dev('13', HUB_PORT)]
    time.sleep(1.5)
    s = pair(p)
    check('Check connection: that is not the WebSocket', s.get('ok') is False and '8080' in s['message'])

    print('[*] many reconnects')
    devices[:] = [dev('8')]
    time.sleep(1.5)
    sockets, n = open_sockets(p), len(k.srv.conns)
    end = time.time() + 20
    while len(k.srv.conns) < n + 100 and time.time() < end:
        for c in k.srv.open_conns():
            c.close()
        k.srv.open_conns() or time.sleep(0.02)
        if len(k.srv.conns) % 5 == 0:  # the wait between tries grows: a changed list starts anew
            p.send('pair', 'start_pair')
    made = len(k.srv.conns) - n
    time.sleep(2)
    check('%d reconnects leave no socket behind' % made, made >= 40 and open_sockets(p) <= sockets)
    becomes('and it works', 4, **becomes_on)
    p.stop()


EAGER, EAGER_FOR, RETRY = 0.2, 2.5, 0.8  # -DEAGER_MS, -DEAGER_FOR_MS, the last of -DRETRY_MS


def part_retry():
    """When it tries to connect. Built with test_tries.h; test_kodi.c has the real times"""
    if os.path.exists('tries'):
        os.unlink('tries')
    k, k2 = Kodi(PORT), Kodi(PORT + 1)
    k.can = True
    k.stop()
    devices[:] = [dev('8'), dev('9', PORT + 1)]

    def tries(after, until=1e12, port=PORT):
        with open('tries') as f:
            return [float(t) for t, p in map(str.split, f.read().splitlines()) if int(p) == port and after <= float(t) < until]

    def gaps(t):
        return [round(b - a, 2) for a, b in zip(t, t[1:])]

    def about(got, want):
        print('    %s' % got)
        return bool(got) and all(want - 0.02 <= g <= want + 0.15 for g in got)

    def sent(command='PowerOn', power='on', i='8', **more):
        send_raw(p, {'event': 'command_sent', 'data': dict({'device': i, 'command': command, 'commandId': 'c_1', 'transport': 'ir',
                                                           'action': 'tap', 'origin': 'ui'}, **dict(more, **({'power': power} if power else {})))})

    def never_on(mark, i='8'):
        return all(not d['available'] and d['power'] == 'unknown' for d in since(mark, i))

    p = start()
    becomes('the other one is on', i='9', available=True, power='on')
    print('[*] the port refuses: Kodi may be starting')
    first = tries(0)[0]
    time.sleep(max(0, first + EAGER_FOR + 2.5 - time.time()))
    check('tried fast', about(gaps(tries(0, first + EAGER_FOR)), EAGER))
    check('then slowly', about(gaps(tries(first + EAGER_FOR + 0.1)), RETRY))
    check('a refusal is never on', never_on(0))

    print('[*] silence')
    k.dark()
    time.sleep(1.8)
    t = time.time()
    time.sleep(5)
    check('tried slowly', about(gaps(tries(t)), RETRY + 1.5))  # CONNECT_MS
    for c in k.full:
        c.close()
    k.full = []
    n = len(tries(t))
    wait_for(lambda: len(tries(t)) > n, 4)
    t = tries(t)[-1]
    time.sleep(1.2)
    check('the box is up, the port refuses: fast again', about(gaps(tries(t - 0.01)), EAGER))
    mark = len(reports)
    k.slow = 0.15
    t = time.time()
    k.start()
    ok = wait_for(lambda: k.srv.conns, EAGER + 0.3)
    check('Kodi is there: found in %.2f s' % (time.time() - t), ok and never_on(mark))
    k.slow = 0
    becomes('on once it was read', available=True, power='on')

    print('[*] the connection drops, and Kodi starts again')
    t = time.time()
    k.stop()
    time.sleep(1.5)
    check('fast', about(gaps(tries(t))[1:], EAGER))
    k.start()
    becomes('back', 2, available=True, power='on')
    time.sleep(1)
    k.say('System.OnQuit', {'exitcode': 66})
    t = time.time()
    k.stop()
    check('a restart that it announced: unknown', wait_for(lambda: state(**UNKNOWN), 1))
    time.sleep(LEAVING + 1)
    check('no try before its time, then fast', tries(t) and tries(t)[0] >= t + LEAVING - 0.05 and about(gaps(tries(t)), EAGER))
    k.dark()
    time.sleep(6)

    print('[*] commands that the Hub sent by infrared')
    for name, a in (('a toggle', ('PowerToggle', 'toggle')), ('a toggle that the Hub takes for on', ('PowerToggle', 'on')),
                    ('PowerOff', ('PowerOff', 'off')), ('PowerOn without a direction', ('PowerOn', None)),
                    ('PowerOn of another device', ('PowerOn', 'on', '7')), ('of the TV it is linked to', ('PowerOn', 'on', '7'))):
        sent(*a, **({'linkedTo': ['8']} if 'linked' in name else {}))
    t = time.time()
    time.sleep(5)
    check('a toggle, PowerOff and those of others change nothing', about(gaps(tries(t)), RETRY + 1.5))
    n = len(tries(t))
    wait_for(lambda: len(tries(t)) > n, 4)
    time.sleep(1.6)  # between two tries
    t, mark = time.time() - 0.01, len(reports)
    sent()
    check('PowerOn: tried at once', wait_for(lambda: tries(t), 0.4))
    time.sleep(EAGER_FOR + 5.5)
    got = gaps(tries(t))
    print('    %s' % got)
    check('then fast, and slowly again', abs(got[0] - EAGER - 1.5) < 0.15 and abs(got[-1] - RETRY - 1.5) < 0.15)
    check('and it stays unknown', never_on(mark))
    sent()
    k.start()
    becomes('on once Kodi was read', 4, available=True, power='on')
    check('the other Kodi kept its connection', len(k2.srv.conns) == 1)
    n = len(k.srv.conns)
    sent()
    time.sleep(0.6)
    check('PowerOn of one that is connected: nothing happens', len(k.srv.conns) == n and state(available=True, power='on'))
    p.stop()


class Echo:
    """What answers echo requests at an address (test_net.h). number: answers with this one instead"""
    def __init__(self, ip, on=True):
        self.on, self.number, self.asked = on, None, []
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind((ip, 18292))
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            d, addr = self.sock.recvfrom(4096)
            words = sum(struct.unpack('>8H', d))
            right = len(d) == 16 and d[:2] == b'\x08\0' and (words & 0xffff) + (words >> 16) == 0xffff
            self.asked.append((time.time(), struct.unpack('>I', d[12:])[0], right))
            if self.on:
                self.sock.sendto(b'\0' + d[1:12] + (d[12:] if self.number is None else struct.pack('>I', self.number)), addr)


def part_shutdown():
    OFF, ON = dict(available=True, power='off'), dict(available=True, power='on')
    router = Echo('127.0.0.9')
    k, box = Kodi(PORT, '127.0.0.2'), Echo('127.0.0.2')
    k.can = True
    k.play('audio', 'One', at=10)
    devices[:] = [dev('8', host='127.0.0.2')]
    p = start()
    becomes('plays', title='One', **ON)

    def power(mark, i='8'):
        """The powers that were reported since, each once in a row"""
        out = []
        for d in since(mark, i):
            if not out or out[-1] != d['power']:
                out.append(d['power'])
        print('    reported: ' + ', '.join(out))
        return out

    def quits(kodi=k, i='8'):
        """Kodi says that it shuts down. Gives the time and what was reported until then"""
        t, mark = time.time(), len(reports)
        kodi.say('System.OnQuit', {'exitcode': 64})
        ok = wait_for(lambda: state(i, **OFF), 2)
        check('  off at once (%.2f s)' % (time.time() - t), ok and time.time() - t <= 1.3)
        return t, mark

    def until(t, after):
        time.sleep(max(0, t + after - time.time()))

    def back(kodi=k, echo=box, i='8'):
        router.on, router.number, echo.on, echo.number = True, None, True, None
        kodi.start()
        becomes('  back: on', 6, i=i, **ON)
        time.sleep(1.2)
        return len(reports)

    print('[*] a shutdown that works')
    time.sleep(1.2)
    n = len(k.srv.conns)
    t, mark = quits()
    check('  with nothing of what played', now()['playing'] is None and not now().get('title') and now()['volume'] is None)
    a = key(p, 'Info', host='127.0.0.2')
    check('  a key does not wake the connection: %s' % a.get('reason'), a.get('ok') is False)
    until(t, 1.2)  # it still answers, and its port still works, while it goes down
    check('  no connection and no question before the time is over', len(k.srv.conns) == n and not box.asked and not router.asked)
    k.dark()
    box.on = False
    until(t, SHUTDOWN + CHECK + 2.5)
    check('  the router answers, the box does not: stays off', power(mark) == ['off'] and p.logged('stays off (1)'))
    check('  the questions are right, and end', all(x[2] for x in box.asked + router.asked) and len(box.asked) == len(router.asked) == 2
          and box.asked[0][0] - t >= SHUTDOWN - 0.1)
    check('  the router is not asked again', len(router.asked) == 2 and state(**OFF))
    mark = len(reports)
    back()
    check('  nothing else in between but unknown', power(mark) in (['off', 'on'], ['off', 'unknown', 'on'], ['unknown', 'on'], ['on']) and state(title='One'))

    print('[*] the box takes as long as it may')
    t, mark = quits()
    k.stop()  # refuses connections
    until(t, SHUTDOWN - 0.2)
    k.dark()
    box.on = False
    until(t, SHUTDOWN + CHECK + 1)
    check('  stays off', power(mark) == ['off'])
    back()

    print('[*] a shutdown that fails')
    t, mark = quits()
    k.dark()
    until(t, SHUTDOWN - 0.3)
    check('  off until the check', power(mark) == ['off'])
    becomes('  the box answers: unknown', 1.8, **UNKNOWN)
    until(t, SHUTDOWN + CHECK + 1.5)
    check('  and stays so', power(mark) == ['off', 'unknown'] and p.logged('the box still answers'))
    back()
    t, mark = quits()
    k.stop()
    box.on = False
    until(t, SHUTDOWN + CHECK + 1.2)
    check('  only its port refuses: unknown', power(mark) == ['off', 'unknown'] and p.logged('the box refuses the connection'))
    back()

    print('[*] the network')
    for name in ('the router is silent', 'there is no router'):
        t, mark = quits()
        k.dark()
        box.on = router.on = False
        if name == 'there is no router':
            router.on = True
            open('no_router', 'w').close()
        until(t, SHUTDOWN + CHECK - 0.3)
        check('  off until the check is over', power(mark) == ['off'])
        until(t, SHUTDOWN + CHECK + 1.5)
        check('  %s: unknown' % name, power(mark) == ['off', 'unknown'])
        if os.path.exists('no_router'):
            os.unlink('no_router')
        back()

    print('[*] the box comes back later')
    t, mark = quits()
    k.dark()
    box.on = False
    until(t, SHUTDOWN + CHECK + 0.5)
    check('  off', state(**OFF))
    for c in k.full:
        c.close()
    k.full = []
    becomes('  something refuses the connection there: unknown', 5, **UNKNOWN)
    back()

    quits()
    k.dark()
    box.on = False
    time.sleep(SHUTDOWN + CHECK + 0.5)
    k.deaf = True
    k.start()
    becomes('  something takes a connection there and says nothing: unknown', 3, **UNKNOWN)
    k.deaf = False
    becomes('  on once it was read', 6, **ON)
    router.on = box.on = True
    time.sleep(1.2)

    print('[*] Kodi is back during the check')
    t, mark = quits()
    k.stop()
    router.on = False  # so the check would end in unknown
    k.play('video', 'Film')
    k.start()
    becomes('  read again: on', SHUTDOWN + 2, title='Film', **ON)
    at = time.time() - t
    until(t, SHUTDOWN + CHECK + 2.5)
    check('  (%.1f s) and the old check changes nothing' % at, 'unknown' not in power(mark)[power(mark).index('on'):])

    print('[*] a second shutdown while the first is checked')
    for name, router_number, want in (('old answers of the box do not count', False, ['off']),
                                      ('nor do old answers of the router', True, ['off', 'unknown'])):
        router.on = True
        time.sleep(1.2)
        t, mark = quits()
        box.on = False
        n = len(k.srv.conns)
        check('  Kodi is connected again', wait_for(lambda: len(k.srv.conns) > n and k.srv.open_conns(), SHUTDOWN + CHECK))
        old = router.asked[-1][1]
        wait_for(lambda: [m for _, m, _ in k.asked[-8:]].count('Player.GetProperties') > 0 and k.asked[-1][0] > t + SHUTDOWN, 1)
        t2, mark2 = time.time(), len(reports)
        k.say('System.OnQuit', {'exitcode': 64})
        check('  within the first check', t2 - t < SHUTDOWN + CHECK)
        k.dark()
        box.on, box.number = True, old
        router.number = old if router_number else None
        wait_for(lambda: state(**OFF), 2)
        mark2 = len(reports) - 1
        until(t2, SHUTDOWN - 0.2)
        check('  the first check does not touch the second: off', power(mark2) == ['off'])
        until(t2, SHUTDOWN + CHECK + 1.5)
        check('  %s' % name, power(mark2) == want and box.asked[-1][1] > old)
        back()

    print('[*] several Kodis')
    k2, box2 = Kodi(PORT, '127.0.0.3'), Echo('127.0.0.3')
    k3, box3 = Kodi(PORT, '127.0.0.4'), Echo('127.0.0.4')
    k2.can = k3.can = True
    devices[:] = [dev('8', host='127.0.0.2'), dev('9', host='127.0.0.3'), dev('10', host='127.0.0.4')]
    for i in ('8', '9', '10'):
        becomes('all are on', i=i, **ON)
    time.sleep(2.2)
    t, mark = quits()
    k.dark()
    box.on = False
    time.sleep(0.5)
    t2 = time.time()
    k2.say('System.OnQuit', {'exitcode': 64})
    k2.dark()
    until(t2, SHUTDOWN + CHECK + 1.8)
    check('  one is off, one still answers, one did nothing', power(mark) == ['off'] and power(mark, '9')[-2:] == ['off', 'unknown'] and power(mark, '10') == ['on'])
    check('  and is not asked anything', not box3.asked and len(k3.srv.conns) == 1)
    back(k2, box2, '9')
    back()
    t, mark = quits()
    k.dark()
    box.on = False
    devices[:] = [dev('8', host='127.0.0.2'), dev('10', host='127.0.0.4')]
    until(t, SHUTDOWN + CHECK + 1)
    check('  a changed device list does not disturb the check', power(mark) == ['off'] and not now('9'))
    back()

    print('[*] the volume after a volume key')
    time.sleep(2.2)
    k3.say('Application.OnVolumeChanged')
    k3.muted = True
    wait_for(lambda: state('10', muted=True), 3)
    t, want = time.time(), (k3.volume + 5) / 100
    key(p, 'VolumeUp', i='10', host='127.0.0.4')
    ok = wait_for(lambda: state('10', volume=want), 3)
    check('is told sooner than another change (%.2f s)' % (time.time() - t), ok and time.time() - t < 1.5)

    quits()
    sockets = open_sockets(p)
    time.sleep(SHUTDOWN + 0.3)
    check('stops when told, in the middle of a check', p.stop() in (0, -15) and sockets > 0)


def part_wakes():
    """After a shutdown that was checked, the box is there again"""
    OFF, ON = dict(available=True, power='off'), dict(available=True, power='on')
    router, box = Echo('127.0.0.9'), Echo('127.0.0.2')
    k = Kodi(PORT, '127.0.0.2')
    k.can = True
    k.play('audio', 'One', at=10)
    devices[:] = [dev('8', host='127.0.0.2')]
    p = start()
    becomes('plays', title='One', **ON)

    def sleeps(n):
        """Off, checked, and kept. Gives the mark"""
        k.slow, k.deaf = 0, False
        wait_for(lambda: state(**ON), 6)
        time.sleep(1.2)
        box.on = True
        k.say('System.OnQuit', {'exitcode': 64})
        k.dark()
        box.on = False
        ok = wait_for(lambda: p.logged('stays off (%d)' % n), SHUTDOWN + CHECK + 2)
        check('off, and checked', ok and state(**OFF))
        return len(reports) - 1

    def power(mark):
        out = []
        for d in since(mark):
            if not out or out[-1] != d['power']:
                out.append(d['power'])
        print('    reported: ' + ', '.join(out))
        return out

    print('[*] Kodi takes the connection')
    mark = sleeps(1)
    k.slow = 0.12  # the whole read takes most of a second
    k.start()
    becomes('on, with everything', 6, title='One', **ON)
    check('straight from off to on', power(mark) == ['off', 'on'])
    check('nothing of what plays while it is off', not [d for d in since(mark) if d['power'] == 'off' and (d['playing'] or d.get('title'))])

    print('[*] it takes too long')
    mark = sleeps(2)
    n = len(k.srv.conns)
    k.deaf = True
    k.start()
    wait_for(lambda: k.srv.conns, 5)
    t = time.time()
    time.sleep(BACK - 0.4)
    check('off while it may still come', power(mark) == ['off'])
    becomes('then unknown', 2.5, **UNKNOWN)
    check('not later than it says: %.1f s' % (time.time() - t), time.time() - t < BACK + 1.5)
    k.deaf = False
    becomes('on once it was read', 8, **ON)
    check('and off never came back', power(mark) == ['off', 'unknown', 'on'])

    def refuses():
        """The box runs, without Kodi"""
        for c in k.full:
            c.close()
        k.full = []
        return wait_for(lambda: p.logged('and refuses a connection'), 5), time.time()

    print('[*] it refuses the connection, and Kodi comes soon')
    mark = sleeps(3)
    ok, t = refuses()
    time.sleep(0.5)
    check('still off', ok and power(mark) == ['off'])
    k.start()
    becomes('on', 6, **ON)
    check('straight from off to on', power(mark) == ['off', 'on'])

    print('[*] it refuses the connection, and Kodi does not come')
    mark = sleeps(4)
    for c in k.full:
        c.close()
    k.full = []
    t = time.time()
    becomes('unknown after a while', 8, **UNKNOWN)
    check('not at once, and the time does not start again with each refusal: %.1f s' % (time.time() - t), BACK - 0.2 < time.time() - t < BACK + 3.3)
    time.sleep(2.5)
    check('and off does not come back', power(mark) == ['off', 'unknown'])
    k.start()
    becomes('on', 6, **ON)
    check('and never off in between', power(mark) == ['off', 'unknown', 'on'])

    print('[*] every answer comes, but slowly')
    mark = sleeps(5)
    k.slow = 0.7
    k.start()
    wait_for(lambda: k.srv.conns, 5)
    t = time.time()
    becomes('unknown, in the middle of the read', 4, **UNKNOWN)
    check('%.1f s' % (time.time() - t), BACK - 0.2 < time.time() - t < BACK + 1.3)
    becomes('on', 10, **ON)
    check('on the same connection, and never off in between', len(k.srv.conns) == 1 and power(mark) == ['off', 'unknown', 'on'])

    print('[*] the connection ends before it was read')
    mark = sleeps(6)
    k.before['JSONRPC.SetConfiguration'] = k.stop
    k.start()
    wait_for(lambda: k.srv.conns, 5)
    time.sleep(0.3)
    check('still off', power(mark) == ['off'])
    becomes('then unknown', BACK + 2, **UNKNOWN)
    k.start()
    becomes('on', 6, **ON)
    check('and never off in between', power(mark) == ['off', 'unknown', 'on'])

    print('[*] Kodi goes again before it was read')
    mark = sleeps(7)
    k.deaf = True
    k.start()
    wait_for(lambda: k.srv.open_conns(), 5)
    time.sleep(0.3)
    k.say('System.OnQuit', {'exitcode': 66})
    t = time.time()
    becomes('a restart: unknown, without waiting', 2.5, **UNKNOWN)
    check('%.1f s' % (time.time() - t), time.time() - t < 1.4)
    k.deaf = False
    becomes('on', 8, **ON)
    check('and never off in between', power(mark) == ['off', 'unknown', 'on'])
    p.stop()


def part_slow():
    """A box that takes longer to go down than the first check waits"""
    OFF, ON = dict(available=True, power='off'), dict(available=True, power='on')
    router, box = Echo('127.0.0.9'), Echo('127.0.0.2')
    k = Kodi(PORT, '127.0.0.2')
    k.can = True
    k.play('audio', 'One', at=10)
    devices[:] = [dev('8', host='127.0.0.2')]
    p = start()
    becomes('plays', title='One', **ON)
    first = SHUTDOWN + CHECK

    def quits():
        wait_for(lambda: state(**ON), 6)
        time.sleep(1.2)
        router.on = box.on = True
        t = time.time()
        k.say('System.OnQuit', {'exitcode': 64})
        check('  off at once', wait_for(lambda: state(**OFF), 2))
        return t, len(reports) - 1

    def until(t, after):
        time.sleep(max(0, t + after - time.time()))

    def power(mark):
        out = []
        for d in since(mark):
            if not out or out[-1] != d['power']:
                out.append(d['power'])
        print('    reported: ' + ', '.join(out))
        return out

    def back():
        k.start()
        becomes('  back: on', 6, **ON)

    for n, name in enumerate(('its port refuses, then it is silent', 'it answers pings, then it is silent'), 1):
        print('[*] slow: ' + name)
        t, mark = quits()
        if n == 1:
            k.stop()
            box.on = False
        else:
            k.dark()
        until(t, SHUTDOWN + 1.8)
        check('  the first check found it running', p.logged('still on its way down (%d)' % n) and not p.logged('stays off (%d)' % n))
        if n == 1:
            k.dark()
        box.on = False
        check('  then it is found silent', wait_for(lambda: p.logged('stays off (%d)' % n), SLOW))
        time.sleep(1.2)
        check('  off all the time', power(mark) == ['off'] and not p.logged('no longer taken as off (%d)' % n))
        back()

    for n, name in enumerate(('its port refuses', 'it answers pings'), 3):
        print('[*] it failed: ' + name)
        t, mark = quits()
        if n == 3:
            k.stop()
            box.on = False
        else:
            k.dark()
        until(t, SLOW - 0.2)
        check('  off until the time is over', power(mark) == ['off'])
        becomes('  then unknown', 2.6, **UNKNOWN)
        time.sleep(1.5)
        check('  and stays so', power(mark) == ['off', 'unknown'] and p.logged('no longer taken as off (%d)' % n))
        back()

    print('[*] Kodi is back while it is checked again')
    t, mark = quits()
    k.stop()
    until(t, first + 0.3)
    k.start()
    becomes('  on', 3, **ON)
    until(t, SLOW + 1.5)
    check('  straight from off to on, and the old check changes nothing', power(mark) == ['off', 'on'])

    print('[*] slow, and then the network is gone')
    t, mark = quits()
    k.stop()
    until(t, SHUTDOWN + 0.8)
    k.dark()
    box.on = router.on = False
    becomes('  unknown', SLOW, **UNKNOWN)
    check('  not off for sure', power(mark) == ['off', 'unknown'] and p.logged('the router does not answer either') and not p.logged('stays off (6)'))
    p.stop()


PARTS = {'state': part_state, 'keys': part_keys, 'scroll': part_scroll, 'config': part_config, 'races': part_races, 'leaving': part_leaving, 'sound': part_sound, 'saver': part_saver, 'joins': part_joins, 'loading': part_loading,
         'outages': part_outages, 'retry': part_retry, 'shutdown': part_shutdown, 'wakes': part_wakes, 'slow': part_slow}
PARTS[PART]()

print('[*] every report')
flat = [d for _, r in reports for d in r['states']]
if PART not in ('shutdown', 'wakes', 'slow'):
    check('%d reports: never "off"' % len(reports), flat and all(d['power'] in ('on', 'unknown') for d in flat))
check('available is on or off, else unknown', all((d['power'] in ('on', 'off')) == d['available'] for d in flat))
if PART == 'joins':  # on, and what plays can be unknown
    check('what plays is only known while it is on', all(d['power'] == 'on' or d['playing'] is None for d in flat))
else:
    check('"on" only together with everything else', all((d['power'] == 'on') == (d['playing'] is not None) for d in flat))
check('no volume or mute of a Kodi that is not on', not [d for d in flat if d['power'] != 'on' and (d['volume'], d['muted']) != (None, None)])
check('nothing is left of a Kodi that is not on', not [d for d in flat if d['power'] != 'on' and any(d.get(f) is not None for f in ('title', 'artist', 'album', 'elapsed', 'duration'))])
gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:]) if a[1]['session'] == b[1]['session']]
check('not too often (%.2f s)' % min(gaps), min(gaps) > (1.0 if PART in ('shutdown', 'wakes', 'slow') else 0.25))
if PART not in ('state', 'config'):  # there the last device goes
    check('and often enough (the longest wait %.1f s)' % max(gaps), max(gaps) < 2.6)
if failures:
    print('%d failed' % len(failures))
sys.exit(1 if failures else 0)
