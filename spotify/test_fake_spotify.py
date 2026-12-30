#!/usr/bin/env python3
"""spotify against a fake Spotify and a fake Hub (its API on 127.0.0.1:18090 and its report socket). The plugin is
built with the flags of scripts/run_host_tests.sh: short waits, and ./hub_fetch as the Hub's program for https.
That one is a script here: it takes the options of the real one, and brings the question to the fake Spotify.
Usage: test_fake_spotify.py <bin> <work> [sign|keys|speakers|wake|app|lists|budget|trouble|day|late]"""
import base64, hashlib, http.server, json, os, re, shutil, socket, sys, threading, time, urllib.parse
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
import fake_ws  # noqa: E402
from fake_ws import Plugin, failures, wait_for  # noqa: E402

BIN = os.path.abspath(sys.argv[1])
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])  # a socket path has room for 107 bytes: relative ones always fit
shutil.rmtree('p', ignore_errors=True)
HUB_PORT, API_PORT = 18090, 19001
CLIENT, OTHER = '0123456789abcdef0123456789abcdef', 'fedcba9876543210fedcba9876543210'
JPG = open(HERE + '/test_cover.jpg', 'rb').read()
A10, A6, PHONE = 'a10a10a10a10a10a10a10a10a10a10a10a10a10a', '6666666666666666666666666666666666666666', 'phone_-1'
NONAME = '4780575ff5ab0b6082cbb32aa2612a7560227709'  # Spotify gives some speakers this for a name
ODD = 'a/../b?c=d'  # no id that may go into an address
NAMES = {A10: 'DMP-A10', A6: 'DMP-A6', PHONE: 'Pat\'s "Phone"', NONAME: NONAME, ODD: 'Odd'}

with open('hub_fetch', 'w') as f:
    f.write('''#!%s -IS
import sys, socket
a, o, url = sys.argv[1:], {'-H': []}, None
while a:
    k = a.pop(0)
    if k == '--no-redirect':
        o[k] = 1
    elif k in ('-T', '-X', '--ca', '--max', '--header-file', '--data-file', '--status-file', '-o'):
        o[k] = a.pop(0)
    elif k[0] == '-' or url:
        sys.exit(2)
    else:
        url = k
assert o['--ca'] == '/data/harmony/cacert.pem' and o['-o'] == '-' and int(o['--max']) > 0 and int(o['-T']) > 0
heads = open(o['--header-file']).read()
body = open(o['--data-file'], 'rb').read() if '--data-file' in o else b''
try:
    s = socket.create_connection(('127.0.0.1', %d), 5)
    s.settimeout(10)
    args = ' '.join(sys.argv).encode().hex()
    s.sendall(('%%s /%%s HTTP/1.0\\r\\n%%sX-Args: %%s\\r\\nContent-Length: %%d\\r\\n\\r\\n' %% (o['-X'], url.encode().hex(), heads.replace('\\n', '\\r\\n'), args, len(body))).encode() + body)
    got = b''
    while True:
        b = s.recv(65536)
        if not b:
            break
        got += b
    head, data = got.split(b'\\r\\n\\r\\n', 1)
    code = int(head.split()[1])
except (OSError, ValueError, IndexError):
    open(o['--status-file'], 'w').write('status=0\\nfingerprint=\\nsent=0\\nerror=connect\\n')
    sys.exit(1)
cut = b'\\r\\nX-Cut:' in head
open(o['--status-file'], 'w').write('status=%%d\\nfingerprint=ab\\nsent=1\\nerror=%%s\\n' %% (code, 'the connection broke' if cut else ''))
sys.stdout.buffer.write(data)
sys.stdout.flush()
sys.exit(0 if 200 <= code < 300 and not cut else 1)
''' % (sys.executable, API_PORT))
os.chmod('hub_fetch', 0o755)


def sid(n):
    return '%022d' % n


def track(n, title, artists=('Talking Heads',), album='Fear Of Music', ms=221500, **more):
    return {'album': {'id': sid(900), 'name': album, 'artists': [{'id': sid(7), 'name': 'decoy'}], 'images': [{'height': s, 'width': s, 'url': 'https://i.scdn.co/image/%d-%s' % (s, album.replace(' ', ''))}
                                                                                                          for s in (640, 300, 64)]},
            'artists': [{'id': sid(7), 'name': a} for a in artists], 'available_markets': ['US', 'DE'], 'duration_ms': ms, 'id': sid(n), 'is_local': False, 'name': title, 'type': 'track',
            'uri': 'spotify:track:' + sid(n), **more}


FEAR = [track(1, 'I Zimbra'), track(2, 'Mind'), track(3, 'Früh "am" Morgen', ('Talking Heads', 'Brian Eno')), track(4, 'Cities')]
EPISODE = {'id': sid(50), 'type': 'episode', 'name': 'Episode One', 'duration_ms': 3600000, 'images': [{'width': 300, 'url': 'https://i.scdn.co/image/show'}],
           'show': {'name': 'The Show', 'publisher': 'Some Radio'}}
PL = [{'id': sid(100 + i), 'name': 'List %03d %s' % (i, '\u0416' * 40 if i % 7 == 3 else 'x'), 'collaborative': i == 5, 'description': 'decoy', 'owner': {'id': 'pat' if i % 2 == 0 else 'spotify',
       'display_name': 'Pat' if i % 2 == 0 else 'Spotify'}, ('items' if i % 4 else 'tracks'): {'href': 'x', 'total': 1 if i == 2 else 212}} for i in range(120)]
ALBUMS = [{'added_at': 'x', 'album': {'id': sid(300 + i), 'name': 'Album %d' % i, 'artists': [{'name': 'Artist "%d"' % i}], 'total_tracks': 11, 'release_date': '1979-08-03'}} for i in range(3)]
ARTISTS = [{'id': sid(5000 + i), 'name': 'Artist %03d' % i, 'followers': {'total': 9}} for i in range(130)]


class Cut(bytes):
    """The connection breaks after these"""


class Spotify:
    def __init__(self):
        self.lock = threading.Lock()
        self.calls, self.args, self.heads = [], [], []
        self.devices, self.on, self.item, self.playing = [A10, A6, PHONE], None, None, False
        self.at, self.t, self.shuffle, self.repeat = 0, time.time(), False, 'off'
        self.code_ok, self.challenge, self.refresh, self.access, self.rotate, self.serial = None, None, None, set(), False, 0
        self.recent = [FEAR[i] for i in (0, 1, 0, 3)]
        self.scope = 'user-read-playback-state streaming'
        self.info = {'status': 101, 'statusString': 'OK', 'version': '2.10.0', 'remoteName': 'DMP-A10', 'tokenType': 'accesstoken', 'clientID': 'b5b5', 'scope': 'streaming'}
        self.adds, self.add_answer, self.joins = [], {'status': 101, 'statusString': 'OK'}, True  # joins: a sign-in brings it into the list
        self.fail, self.lag, self.slow = {}, {}, 0   # fail: path -> (code, body, how often)
        self.expires, self.denied = 3600, 0
        spot = self

        class H(http.server.BaseHTTPRequestHandler):
            def do(self):
                url = bytes.fromhex(self.path[1:]).decode()
                body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
                code, r = spot.answer(self.command, url, self.headers, body)
                b = r if isinstance(r, bytes) else b'' if r is None else json.dumps(r, indent=2).encode()
                try:
                    self.send_response(code)
                    if isinstance(b, Cut):
                        self.send_header('X-Cut', '1')
                    self.end_headers()
                    self.wfile.write(b)
                except OSError:
                    pass
            do_GET = do_PUT = do_POST = do

            def log_message(self, *a):
                pass
        self.H = H
        self.open()

    def open(self):
        self.http = http.server.ThreadingHTTPServer(('127.0.0.1', API_PORT), self.H)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def close(self):
        self.http.shutdown()
        self.http.server_close()

    def set(self, on=None, item=None, **more):
        with self.lock:
            self.at, self.t = self.pos(), time.time()
            if on:
                self.on = on
            if item:
                self.item = item
            self.__dict__.update(more)

    def pos(self):
        return min(self.at + (time.time() - self.t if self.playing else 0), self.item['duration_ms'] / 1000 if self.item else 0)

    def token(self, form):
        self.serial += 1
        if form.get('grant_type') == 'authorization_code':
            sha = base64.urlsafe_b64encode(hashlib.sha256(form.get('code_verifier', '').encode()).digest()).decode().rstrip('=')
            if form.get('code') != self.code_ok or form.get('redirect_uri') != 'http://127.0.0.1:8898/' or sha != self.challenge or len(form['code_verifier']) < 43:
                return 400, {'error': 'invalid_grant', 'error_description': 'Invalid authorization code'}
            self.code_ok = None
            self.refresh = 'REFRESH-%d' % self.serial
        elif form.get('refresh_token') != self.refresh or not self.refresh:
            return 400, {'error': 'invalid_grant', 'error_description': 'Refresh token revoked'}
        elif self.rotate:
            self.refresh = 'REFRESH-%d' % self.serial
        elif form.get('client_id') != CLIENT:
            return 400, {'error': 'invalid_client'}
        a = 'ACCESS-%d' % self.serial
        self.access.add(a)
        if self.expires < 3600:
            threading.Timer(self.expires, lambda: self.access.discard(a)).start()
        r = {'access_token': a, 'token_type': 'Bearer', 'expires_in': self.expires, 'scope': self.scope}
        if form['grant_type'] == 'authorization_code' or self.rotate:
            r['refresh_token'] = self.refresh
        return 200, r

    def answer(self, method, url, heads, body):
        u = urllib.parse.urlsplit(url)
        q = dict(urllib.parse.parse_qsl(u.query))
        with self.lock:
            self.args.append(bytes.fromhex(heads['X-Args']).decode())
            self.heads.append(heads)
            self.calls.append((time.time(), method, u.path, q, body.decode()))
            f = self.fail.get(u.path)
            if f and f[2]:
                self.fail[u.path] = (f[0], f[1], f[2] - 1)
        time.sleep(self.lag.get(u.path, self.slow))
        if f and f[2]:
            return f[0], f[1]
        if u.netloc == 'accounts.spotify.com':
            return self.token(dict(urllib.parse.parse_qsl(body.decode()))) if heads.get('Content-Type') == 'application/x-www-form-urlencoded' else (415, None)
        if u.netloc == '192.0.2.55:9590' and u.path == '/zc':
            return self.speaker(method, q, heads, body)
        if u.netloc == 'i.scdn.co':
            return (200, JPG) if 'Authorization' not in heads and 'none' not in u.path else (404, None)
        if u.netloc != 'api.spotify.com':
            return 500, None
        if heads.get('Authorization', '')[7:] not in self.access:
            self.denied += 1
            return 401, {'error': {'status': 401, 'message': 'The access token expired'}}
        with self.lock:
            return self.api(method, u.path[3:], q, body)

    def speaker(self, method, q, heads, body):
        """The speaker's own side: what Spotify's app asks it in the home's network"""
        if 'Authorization' in heads:
            return 400, None
        if method == 'GET':
            return (200, self.info) if q.get('action') == 'getInfo' and self.info else (404, None)
        f = dict(urllib.parse.parse_qsl(body.decode()))
        self.adds.append(f)
        if self.joins and self.add_answer['status'] == 101 and f.get('action') == 'addUser' and f.get('blob') in self.access and A10 not in self.devices:
            threading.Timer(.5, lambda: self.devices.append(A10)).start()
        return 200, self.add_answer

    def device(self, i):
        return {'id': i, 'is_active': i == self.on, 'is_private_session': False, 'is_restricted': False, 'name': NAMES[i], 'type': 'Speaker', 'volume_percent': 40}

    def player(self):
        return {'device': self.device(self.on), 'shuffle_state': self.shuffle, 'smart_shuffle': False, 'repeat_state': self.repeat, 'timestamp': 1, 'context': {'uri': 'spotify:playlist:x', 'name': 'decoy'},
                'progress_ms': int(self.pos() * 1000), 'item': self.item, 'currently_playing_type': 'track', 'is_playing': self.playing}

    def page(self, rows, q, most=50):
        n, at = int(q.get('limit', 20)), int(q.get('offset', 0))
        if n > most:
            return 400, {'error': {'status': 400, 'message': 'Invalid limit'}}
        return 200, {'href': 'x', 'items': rows[at:at + n], 'limit': n, 'offset': at, 'total': len(rows)}

    def api(self, method, path, q, body):
        none = 404, {'error': {'status': 404, 'message': 'Device not found', 'reason': 'NO_ACTIVE_DEVICE'}}
        if path.startswith('/me/player') and method in ('PUT', 'POST'):
            d = json.loads(body) if body else {}
            to = d.get('device_ids', [q.get('device_id')])[0]
            if to not in self.devices or (path not in ('/me/player', '/me/player/play') and to != self.on):
                return none
            self.at, self.t = self.pos(), time.time()
            what = path[11:]
            if what == '':
                self.on, self.playing = to, d.get('play') or self.playing
                self.item = self.item or FEAR[0]
            elif what == 'play':
                self.on, self.playing = to, True
                if d:
                    self.at, self.item = 0, track(40, 'Picked')
            elif what == 'pause':
                self.playing = False
            elif what in ('next', 'previous'):
                self.at, self.item, self.playing = 0, FEAR[(FEAR.index(self.item) + (1 if what == 'next' else -1)) % 4] if self.item in FEAR else FEAR[0], True
            elif what == 'seek':
                self.at = int(q['position_ms']) / 1000
            elif what == 'shuffle':
                self.shuffle = q['state'] == 'true'
            elif what == 'repeat':
                self.repeat = q['state']
            elif what != 'queue':
                return 404, None
            return 204, None
        if method != 'GET':
            return 405, None
        if path == '/me/player':
            return (200, self.player()) if self.on else (204, None)
        if path == '/me/player/devices':
            return 200, {'devices': [self.device(i) for i in self.devices] + [{'id': None, 'name': 'Restricted', 'is_restricted': True}]}
        if path == '/me/player/queue':
            return 200, {'currently_playing': self.item, 'queue': FEAR[1:]}
        if path == '/me/player/recently-played':
            return 200, {'items': [{'track': t, 'played_at': 'x'} for t in self.recent], 'cursors': {'after': '1'}}
        if path == '/me':
            return 200, {'display_name': 'Pat', 'id': 'pat', 'type': 'user'}
        if path == '/me/playlists':
            return self.page(PL, q)
        if path == '/me/tracks':
            return self.page([{'added_at': 'x', 'track': track(200 + i, 'Liked %d' % i)} for i in range(70)], q)
        if path == '/me/top/tracks':
            return self.page(FEAR, q)
        if path == '/me/albums':
            return self.page(ALBUMS, q)
        if path == '/me/following':
            at = next(i + 1 for i, a in enumerate(ARTISTS) if a['id'] == q['after']) if 'after' in q else 0
            r = ARTISTS[at:at + int(q['limit'])]
            return 200, {'artists': {'items': r, 'total': len(ARTISTS), 'cursors': {'after': r[-1]['id'] if at + len(r) < len(ARTISTS) else None}}}
        m = re.fullmatch(r'/(playlists|albums|artists)/(\w+)/(items|tracks|albums)', path)
        if m and m[1] == 'playlists' and m[3] == 'items':
            if next((p for p in PL if p['id'] == m[2]), PL[1])['owner']['id'] != 'pat':
                return 403, {'error': {'status': 403, 'message': 'Forbidden'}}
            rows = [{'added_at': 'x', 'item': t} for t in FEAR] + [{'item': None}, {'item': track(0, 'My File', id=None)}, {'track': {**EPISODE}}]
            return self.page(rows, q)
        if m and m[1] == 'albums' and m[3] == 'tracks':
            return self.page([{k: v for k, v in t.items() if k != 'album'} for t in FEAR], q)
        if m and m[1] == 'artists' and m[3] == 'albums':
            return self.page([{'id': sid(600 + i), 'name': 'Of Artist %d' % i, 'release_date': '19%02d' % (60 + i), 'total_tracks': 9} for i in range(23)], q, 10)
        return 404, None

    def got(self):
        """What changed something: (what, its parameters, body)"""
        return [(p[len('/v1/me/player'):].strip('/'), {k: v for k, v in q.items() if k != 'device_id'}, json.loads(b) if b else None) for _, m, p, q, b in self.calls if m != 'GET' and p.startswith('/v1/')]

    def asked(self, path=None, since=0):
        return [c for c in self.calls if c[1] == 'GET' and c[0] >= since and (path is None or c[2] == path)]


class Hub:
    def __init__(self):
        self.devices, self.caps = [], ['device_state', 'device_state_media']
        self.activity, self.activities, self.looks = '-1', [], 0
        self.starting, self.told = 0, None    # until starting it answers 503; told: when it told its capabilities
        hub = self

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                hub.looks += self.path == '/api/activity'
                if self.path == '/api/status':
                    if time.time() < hub.starting:
                        self.send_response(503)
                        self.end_headers()
                        return
                    hub.told = hub.told or time.time()
                b = json.dumps({'devices': hub.devices} if 'inventory' in self.path else {'activities': hub.activities} if self.path == '/api/activities'
                               else {'activity': hub.activity, 'state': 2} if self.path == '/api/activity' else {'capabilities': hub.caps}, indent=1).encode()
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b)

            def log_message(self, *a):
                pass
        self.http = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), H)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.reports, self.replies = [], {}
        if os.path.exists('hub.sock'):
            os.unlink('hub.sock')
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.s.bind('hub.sock')
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            m = json.loads(self.s.recv(8192))
            if 'states' in m:
                self.reports.append((time.time(), m))
            else:
                self.replies[m['id']] = m

    def state(self, did):
        return next((x for x in self.reports[-1][1]['states'] if x['device'] == did), None) if self.reports else None

    def shows(self, did, timeout=5, **want):
        ok = wait_for(lambda: (s := self.state(did)) and all(s.get(k) == v for k, v in want.items()), timeout)
        if not ok:
            print('     ', self.state(did))
        return bool(ok)


def device(did, want, client=CLIENT, **more):
    return {'id': did, 'name': 'x', 'plugin': 'spotify', 'stateSource': 'plugin', 'commands': [{'name': 'speaker'}], 'config': {'client_id': client, 'speaker': want, **more}}


sp, hub = Spotify(), Hub()
hub.activities = [{'id': '1', 'name': 'BR', 'deviceIds': ['3', '7']}, {'id': '2', 'name': 'Office', 'deviceIds': ['3'], 'startSequence': [{'deviceId': '8', 'command': 'Play'}]}, {'id': '3', 'name': 'TV', 'deviceIds': ['3']},
                  {'id': '4', 'name': 'BR 2', 'deviceIds': ['7']}]
n_id = 0
p = None


def start(events=None):
    global p
    env = {'HARMONY_HUB_SOCKET': 'hub.sock', 'TZ': 'UTC'}
    if events:
        env['HARMONY_EVENTS'] = events
    p = Plugin(BIN, 'p', 'spotify', env)


def signed_in(refresh='REFRESH-0', client=CLIENT):
    os.makedirs('p/data', exist_ok=True)
    sp.refresh = refresh
    with open('p/data/sign-in', 'w') as f:
        f.write('%s\n%s\n%d\n0\n' % (client, refresh, time.time() - 86400))


def reply(t=3):
    return wait_for(lambda: hub.replies.get('c%d' % n_id), t)


def send(cmd, action='tap', want='DMP-A10', wait=True, **more):
    global n_id
    n_id += 1
    p.send(cmd, action, id='c%d' % n_id, **{'client_id': CLIENT, 'speaker': want, **more})
    return reply() if wait else None


size = []


def app(what, slot=1, **params):
    """A question of the app: the answer's data, or the reason as text"""
    global n_id
    n_id += 1
    p.send('app', 'ask', ask=what, id='c%d' % n_id, slot=slot, params=params)
    r = reply(6)
    size.append(len(json.dumps(r.get('data'), ensure_ascii=False, separators=(',', ':')).encode()) if r else 0)
    return r['data'] if r and r['ok'] else r and r['reason']


last = []  # for a check that fails


def after(fn, wait=.9):
    n = len(sp.got())
    fn()
    time.sleep(wait)
    last[:] = sp.got()[n:]
    return list(last)


def check(name, ok):
    fake_ws.check(name, ok)
    if not ok:
        print('      last commands:', last)


def seen():
    """Until the plugin knows what plays now"""
    t = time.time()
    wait_for(lambda: sp.asked('/v1/me/player', t), 6)
    time.sleep(.3)


def hold(key):
    send(key, 'press')
    for _ in range(3):
        time.sleep(.1)
        send(key, 'repeat')
    send(key, 'release')


def event(name, **data):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': name, 'data': {'type': name, 'command': 'Play', 'action': 'tap', 'speaker': 'DMP-A10', **data}}).encode(), p.sock)


def activity(a):
    hub.activity = a
    event('activity_state', state=2)


def connect():
    p.clear_status()
    p.send('', 'start_pair')
    return p.status(8) or {}


def link(m):
    u = re.search(r'https://accounts\.spotify\.com/authorize\S+', m.get('message', ''))
    return dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(u[0]).query)) if u else {}


def mode(f):
    return os.stat(f).st_mode & 0o777


def folders():
    return [d for x in os.listdir('/tmp/plugins') if x.startswith('spotify.') and os.path.isdir(d := '/tmp/plugins/' + x)]


def secrets():
    """Its files with a part of the sign-in in them"""
    r = []
    for f in [d + '/' + x for d in folders() for x in os.listdir(d)]:
        try:
            r += [f] if re.search('ACCESS|REFRESH|c0de', open(f).read()) else []
        except OSError:  # gone meanwhile
            pass
    return r


def saved():
    event('config_changed', files=['devices'])


def looked():
    return sp.asked('/v1/me/player')


PART = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')  # none: all
if PART in ('', 'sign'):
    print('Signing in')
    start('activity_state,config_changed')
    m = connect()
    check('no device yet: it says so', not m.get('ok') and 'Save the device' in m['message'])
    hub.devices = [device('7', '', client='')]
    m = connect()
    check('no Client ID yet: it says so', not m.get('ok') and 'Set the Client ID' in m['message'])
    hub.devices = [device('7', '', client='short&x=1')]
    check('a Client ID of another form is none', 'Set the Client ID' in connect()['message'])
    hub.devices = [device('7', '')]
    m = connect()
    q = link(m)
    check('Connect gives a link', m.get('ok') and q.get('client_id') == CLIENT and q['response_type'] == 'code' and q['redirect_uri'] == 'http://127.0.0.1:8898/' and q['code_challenge_method'] == 'S256' and len(q['code_challenge']) == 43)
    check('it asks for no right to the volume or to change playlists', set(q['scope'].split()) == set('user-read-playback-state user-modify-playback-state user-read-recently-played user-top-read user-library-read user-follow-read playlist-read-private'.split()))
    check('and the status fits the Hub', os.path.getsize(p.status_path) < 4096)
    check('Connect again gives the same link', link(connect()) == q)
    check('Spotify was asked nothing so far', not sp.calls)
    check('a key says what is missing', 'Sign in to Spotify first' in send('Play', want='x')['reason'])
    check('PowerOff is no error then', send('PowerOff', want='x')['ok'])
    p.stop()
    start('activity_state,config_changed')
    check('also after a restart', link(connect()) == q)
    sp.challenge, sp.code_ok = q['code_challenge'], 'AQ' + 'c0de' * 60
    hub.devices = [device('7', '', sign_in='http://127.0.0.1:8898/?code=wrongwrongwrongwrongwrong&state=x')]
    m = connect()
    check('a wrong address: it says so, and gives the link again', not m['ok'] and 'did not take that address' in m['message'] and link(m) == q)
    n = len(sp.calls)
    connect()
    time.sleep(2)
    check('and that address is not tried twice', len(sp.calls) == n)
    hub.devices = [device('7', '', sign_in='http://127.0.0.1:8898/?code=cutwhilecopyingcutwhilecopying')]
    saved()
    check('a save alone tries an address', wait_for(lambda: len(sp.calls) == n + 1, 4))
    time.sleep(.6)
    m = connect()
    check('and Connect then tells that it was wrong', not m['ok'] and 'did not take that address' in m['message'] and link(m) == q and len(sp.calls) == n + 1)
    check('once', 'did not take' not in connect()['message'])
    hub.devices = [device('7', '', sign_in='http://127.0.0.1:8898/?code=' + sp.code_ok)]
    m = connect()
    check('the right one: signed in, and the speakers by name', not m['ok'] and 'Signed in. Now set the speaker' in m['message'] and 'DMP-A10, DMP-A6, Pat\'s "Phone".' in m['message'])
    end = time.gmtime(time.time() + 180 * 86400)
    check('and when the sign-in ends', time.strftime('%B ', end) in m['message'] and time.strftime(', %Y', end) in m['message'])
    check('the sign-in is kept for the user alone', mode('p/data/sign-in') == 0o600 and 'REFRESH-' in open('p/data/sign-in').read())
    check('the secret of the link is gone', not os.path.exists('p/data/link'))
    hub.devices[0]['config']['speaker'] = 'Nobody'
    m = connect()
    check('a speaker that is not there: it says what to do', not m['ok'] and "does not list 'Nobody'" in m['message'] and 'from the Spotify app' in m['message'])
    hub.devices[0]['config']['speaker'] = 'dmp-a10'
    m = connect()
    check('found, big or small letters', m['ok'] and 'the speaker was found' in m['message'])
    n = len([c for c in sp.calls if c[2] == '/api/token'])
    p.stop()
    start('activity_state,config_changed')
    check('after a restart it is still signed in', connect()['ok'])
    t = [c for c in sp.calls if c[2] == '/api/token'][n:]
    check('and the used address is not tried again', len(t) == 1 and 'grant_type=refresh_token' in t[0][4])

    print('Secrets')
    check('no token is on a command line', sp.args and not any('ACCESS' in a or 'REFRESH' in a or 'c0de' in a for a in sp.args))
    check('nor in the log', not p.logged('ACCESS') and not p.logged('REFRESH') and not p.logged('c0de'))
    sp.lag['/v1/me/player/devices'] = 1
    p.clear_status()
    p.send('', 'start_pair')
    f = wait_for(secrets, 4)
    check('its files are for the user alone, and where the Hub wants them', f and all(mode(x) == 0o600 for x in f) and len(folders()) == 1 and mode(folders()[0]) == 0o700)
    p.status(8)
    sp.lag.clear()
    check('and hold no token after the answer', not secrets())

    print('Renewing it')
    sp.rotate = True
    sp.access.clear()
    m = connect()
    check('an access token that ended early: a new one', m['ok'])
    check('a new refresh token is kept at once', sp.refresh in open('p/data/sign-in').read())
    os.mkdir('p/data/sign-in.tmp')  # so that it cannot be written
    sp.access.clear()
    m = connect()
    check('one that cannot be kept: Connect says so', not m['ok'] and 'cannot save the sign-in' in m['message'] and 'the speaker was found' in m['message'] and sp.refresh not in open('p/data/sign-in').read())
    os.rmdir('p/data/sign-in.tmp')
    check('it is tried again', wait_for(lambda: sp.refresh in open('p/data/sign-in').read(), 4))
    check('and then all is well', connect()['ok'])
    p.stop()
    check('its files in /tmp are gone', not folders())
    start('activity_state,config_changed')
    check('and works after a restart', connect()['ok'])

    print('An account that is not in the app\'s User Management')
    sp.fail['/v1/me/player'] = (403, {'error': {'status': 403, 'message': 'User not registered in the Developer Dashboard'}}, 999)
    p.stop()
    start('activity_state,config_changed')
    t = time.time()
    m = connect()
    check('Connect tells the reason at once', not m['ok'] and 'User Management' in m['message'] and time.time() - t < 3)
    check('and so does the app', 'User Management' in str(app('now', seq=-1)))
    t = time.time()
    send('Play')
    time.sleep(2.5)
    check('a key does not ask again and again', 1 <= len(sp.asked(since=t)) <= 4)
    sp.fail.clear()
    check('it is asked again later', wait_for(lambda: isinstance(app('now', seq=-1), dict), 9))

    sp.refresh = None
    sp.access.clear()
    connect()
    m = connect()
    check('a sign-in that has ended: the link again', link(m).get('client_id') == CLIENT)
    check('a key and the app say so', 'Sign in to Spotify again' in send('Play')['reason'] and 'Sign in to Spotify again' in app('now'))
    n = len(sp.calls)
    time.sleep(2)
    check('and nothing more is asked', len(sp.calls) == n)
    hub.devices[0]['config']['client_id'] = OTHER
    check('another Client ID has a link of its own', link(connect()).get('client_id') == OTHER)

if PART in ('', 'keys'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10'), device('8', 'DMP-A6'), {'id': '9', 'plugin': 'other', 'config': {'client_id': 'x', 'speaker': 'y'}}]
    sp.set(on=A10, item=FEAR[0], playing=False, at=83)
    start('activity_state,config_changed')
    print('State')
    check('state, title, artist, album and time', hub.shows('7', available=True, power='on', playing='paused', title='I Zimbra', artist='Talking Heads', album='Fear Of Music', elapsed=83, duration=221))
    check('no volume is reported', hub.state('7')['volume'] is None and hub.state('7')['muted'] is None)
    check('the other speaker does nothing', hub.shows('8', available=True, playing='idle', title=None))
    check('a device of another plugin is not reported', hub.state('9') is None)
    sp.set(playing=True, item=FEAR[2])
    check('a change, two artists, quotes and umlauts', hub.shows('7', playing='playing', title='Früh "am" Morgen', artist='Talking Heads, Brian Eno'))
    sp.set(item=EPISODE)
    check('a podcast: its show and who makes it', hub.shows('7', title='Episode One', album='The Show', artist='Some Radio', duration=3600))
    sp.set(on=A6, item=FEAR[0], playing=True)
    check('the music moved to the other speaker', hub.shows('8', playing='playing', title='I Zimbra') and hub.shows('7', playing='idle', title=None))
    sp.set(on=A10)
    hub.shows('7', playing='playing')

    print('Keys')
    check('Pause', after(lambda: send('Pause')) == [('pause', {}, None)] and sp.calls[-1])
    check('it names the speaker', [c[3].get('device_id') for c in sp.calls if c[1] == 'PUT'][-1] == A10)
    check('Pause again does nothing', after(lambda: send('Pause')) == [])
    check('PlayPause plays what is paused', after(lambda: send('PlayPause')) == [('play', {}, None)])
    check('Play again does nothing', after(lambda: send('Play')) == [])
    check('twice at once: pause, and play again', after(lambda: (send('PlayPause'), send('PlayPause')), 1.2) == [('pause', {}, None), ('play', {}, None)])
    check('Next', after(lambda: send('Next')) == [('next', {}, None)])
    sp.set(at=60)
    seen()
    check('Previous late in a song goes to its start', after(lambda: send('Previous')) == [('seek', {'position_ms': '0'}, None)])
    check('Previous early in a song goes back', after(lambda: send('Previous')) == [('previous', {}, None)])
    check('Rewind tapped is Previous', after(lambda: send('Rewind')) == [('previous', {}, None)])
    sp.set(at=60)
    seen()
    got = after(lambda: hold('FastForward'), 1.2)
    check('FastForward held seeks', got and all(g[0] == 'seek' for g in got) and 88000 <= int(got[-1][1]['position_ms']) <= 96000)
    sp.set(at=60)
    seen()
    sp.lag['/v1/me/player/seek'] = .4
    got = after(lambda: [send('SeekBack', seek_step=30) for _ in range(5)], 1.5)
    sp.lag.clear()
    check('seeks are added up, and end at the start', got and len(got) == 2 and got[-1] == ('seek', {'position_ms': '0'}, None))
    sp.set(at=215)
    seen()
    got = after(lambda: send('SeekForward'), 1)
    check('and before the end', got and got[-1] == ('seek', {'position_ms': '220000'}, None))
    check('ShuffleToggle', after(lambda: send('ShuffleToggle')) == [('shuffle', {'state': 'true'}, None)])
    check('and off again', after(lambda: send('ShuffleToggle')) == [('shuffle', {'state': 'false'}, None)])
    check('RepeatToggle: all, one, off', [after(lambda: send('RepeatToggle'))[0][1]['state'] for _ in range(3)] == ['context', 'track', 'off'])
    check('a repeat that is too old is dropped', 'waited too long' in send('SeekForward', 'repeat', ts=int(time.monotonic() * 1000) - 1500)['reason'] and after(lambda: None) == [])
    check('a hold whose release is lost ends by itself', after(lambda: send('FastForward', 'press'), 1.6) == [('next', {}, None)])

    print('Somebody used a phone meanwhile')
    def phone(first, then, key, wait=0, **more):
        sp.set(**first)
        time.sleep(1.5)  # what a command left to do
        seen()
        time.sleep(wait)
        sp.set(**then)
        return [g[0] for g in after(lambda: send(key, **more))]
    here, there, off, on = {'on': A10}, {'on': A6, 'playing': True}, {'playing': False}, {'playing': True}
    check('music started: Pause', phone({**here, **off}, on, 'Pause') == ['pause'])
    check('music started: PowerOff', phone({**here, **off}, on, 'PowerOff') == ['pause'])
    check('music paused: Play', phone({**here, **on}, off, 'Play') == ['play'])
    check('music started: PlayPause pauses', phone({**here, **off}, on, 'PlayPause', 1.2) == ['pause'])
    for key, does in (('Next', 'next'), ('Pause', 'pause'), ('ShuffleToggle', 'shuffle'), ('RepeatToggle', 'repeat'), ('SeekForward', 'seek')):
        check('music moved here: ' + key, phone(there, here, key) == [does])
    sp.set(**here, shuffle=True, playing=False)
    seen()
    time.sleep(1.2)
    sp.set(shuffle=False)
    check('shuffle turned off: ShuffleToggle turns it on', after(lambda: send('ShuffleToggle')) == [('shuffle', {'state': 'true'}, None)])
    time.sleep(1.5)
    seen()
    n = len(looked())
    check('a key with nothing to do costs one question', after(lambda: send('Pause')) == [] and len(looked()) - n <= 1)
    sp.set(**there)
    time.sleep(1.5)
    seen()
    n = len(looked())
    check('a held key too', after(lambda: [send('FastForward', 'press')] + [(time.sleep(.12), send('FastForward', 'repeat')) for _ in range(15)] + [send('FastForward', 'release')], .3) == [] and len(looked()) - n <= 3)
    check('and it says once that nothing plays', sum('Seek dropped' in x for x in open('p/plugin.log')) == 1)
    sp.set(**here)

    check('a command of a plugin for speakers with a volume', all(not send(c)['ok'] for c in ('VolumeUp', 'Mute', 'PowerOn', 'Stop')))
    check('no speaker in the device', send('Play', want='')['reason'] == 'the device needs a speaker')

if PART in ('', 'speakers'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10'), device('8', 'DMP-A6'), {'id': '9', 'plugin': 'other', 'config': {'client_id': 'x', 'speaker': 'y'}}]
    sp.set(on=A10, item=FEAR[0], playing=True, at=10)
    start('activity_state,config_changed')
    hub.shows('7', playing='playing')
    print('Two speakers')
    check('Next for the speaker that has no music is dropped', after(lambda: send('Next', want='DMP-A6')) == [])
    check('so is Pause', after(lambda: send('Pause', want='DMP-A6')) == [])
    check('so is Shuffle', after(lambda: send('ShuffleToggle', want='DMP-A6')) == [] and p.logged('Shuffle dropped: nothing plays'))
    check('Play brings the music there', after(lambda: send('Play', want='DMP-A6')) == [('', {}, {'device_ids': [A6], 'play': True})] and sp.on == A6)
    check('PowerOff of the one without music leaves it alone', after(lambda: send('PowerOff', want='DMP-A10')) == [] and sp.playing)
    check('PowerOff of the one that plays pauses it', after(lambda: send('PowerOff', want='DMP-A6')) == [('pause', {}, None)])
    check('and again: nothing', after(lambda: send('PowerOff', want='DMP-A6')) == [])

    print('What Spotify tells too late')
    sp.set(on=A10, playing=True, at=10)
    hub.shows('7', playing='playing', timeout=8)
    sp.fail['/v1/me/player/pause'] = (204, None, 1)     # taken, but what plays does not show it yet
    n = len(hub.reports)
    wait_for(lambda: len(hub.reports) > n, 5)
    time.sleep(2.1)  # so that the next report does not wait
    n = len(hub.reports)
    send('Pause')
    time.sleep(.5)
    check('a look right after a command is not believed', app('now', seq=-1)['state'] == 1)
    check('a state from before the command is not believed', hub.shows('7', playing='paused', timeout=2) and all(next(s for s in r[1]['states'] if s['device'] == '7')['playing'] == 'paused' for r in hub.reports[n:]))
    check('but later it is', hub.shows('7', playing='playing', timeout=6))

    sp.set(on=A10, playing=False)
    hub.shows('7', playing='paused', timeout=6)
    sp.fail['/v1/me/player/play'] = (204, None, 1)
    send('Play')
    time.sleep(1.6)
    check('Pause after a Play that Spotify does not show yet', after(lambda: send('Pause')) == [('pause', {}, None)])
    time.sleep(1.5)
    seen()
    t = time.time()
    send('Next')
    time.sleep(2)
    check('a second look when Spotify has settled', any(.9 < c[0] - t < 1.9 for c in looked()) and len([c for c in looked() if c[0] > t]) == 2)

    print('A speaker that is not there')
    sp.set(on=A6, playing=True)
    sp.devices = [A6, PHONE]
    check('it is not available', hub.shows('7', available=False, timeout=8))
    t = time.time()
    got = after(lambda: (send('Play'), time.sleep(.9), sp.devices.append(A10)), 2.4)
    check('Play waits for one that just starts', got == [('', {}, {'device_ids': [A10], 'play': True})])
    sp.devices = [A6, PHONE]
    sp.set(on=A6, playing=True)
    hub.shows('7', available=False, timeout=8)
    check('and is dropped when it does not come', after(lambda: send('Play'), 4) == [])
    sp.devices.append(A10)
    check('and never comes later', after(lambda: hub.shows('7', available=True, timeout=8), 1.5) == [])
    sp.fail['/v1/me/player'] = (401, None, 1)
    sp.devices = [A6, PHONE]
    sp.set(on=A6, playing=True)
    hub.shows('7', available=False, timeout=8)
    check('Pause ends a Play that still waits', after(lambda: (send('Play'), time.sleep(.3), send('Pause'), sp.devices.append(A10)), 2.2) == [])
    check('an answer 401: asked again with a new token', hub.shows('7', available=True) and after(lambda: send('Play'), 2)[-1:] == [('', {}, {'device_ids': [A10], 'play': True})])
    sp.access.clear()
    check('a command with an old token: once more, and only once', [g[0] for g in after(lambda: send('Pause'), 2)] in (['pause'], ['pause', 'pause']) and not sp.playing)

if PART in ('', 'wake'):
    if p:
        p.stop()
    ZC = '192.0.2.55:9590/zc'
    signed_in()
    hub.activity = '-1'
    hub.devices = [device('7', 'dmp-a10', address=ZC), device('8', 'DMP-A6')]
    sp.devices = [A6, PHONE]
    sp.set(on=A6, item=FEAR[0], playing=True, at=10)
    start('activity_state,config_changed')
    print('A speaker that Spotify forgot')
    time.sleep(1)
    check('without an activity nothing is sent to it', not sp.adds and not sp.calls)
    activity('1')
    check('an activity with it: it is signed in, and there', wait_for(lambda: sp.adds, 6) and wait_for(lambda: A10 in sp.devices, 3) and hub.shows('7', available=True, playing='idle', timeout=8) and len(sp.adds) == 1)
    f = sp.adds[0]
    check('as a speaker wants it', {k: f.get(k) for k in ('action', 'tokenType', 'clientKey', 'loginId', 'userName')} == {'action': 'addUser', 'tokenType': 'accesstoken', 'clientKey': 'b5b5', 'loginId': 'pat', 'userName': 'pat'} and f['blob'] in sp.access)
    check('that starts no music, and takes none away', not sp.got() and sp.on == A6 and sp.playing)
    check('the token is not on a command line, and not in the log', not any('ACCESS' in a for a in sp.args) and not p.logged('ACCESS'))
    time.sleep(3)
    check('once is enough', len(sp.adds) == 1)
    activity('-1')
    time.sleep(1)
    sp.devices = [A6, PHONE]
    time.sleep(1.5)
    check('Play without an activity: signed in, then it plays', after(lambda: send('Play'), 4)[-1:] == [('', {}, {'device_ids': [A10], 'play': True})] and len(last) <= 2 and len(sp.adds) == 2 and sp.on == A10 and sp.playing)

    print('Not at any price')
    def forgot(**info):
        sp.info.update(info)
        activity('-1')
        time.sleep(1)
        sp.devices = [A6, PHONE]
        sp.set(on=A6, playing=True)
        n = len(sp.adds)
        activity('1')
        return n
    n = forgot(availability='BUSY')
    time.sleep(2.5)
    check('somebody else plays on it: it is left alone', len(sp.adds) == n and p.logged('somebody else uses it'))
    check('Connect says so', 'somebody else uses it' in connect()['message'] and len(sp.adds) == n)
    after(lambda: send('Play'), 3)
    check('Play takes it over', len(sp.adds) == n + 1 and sp.on == A10)
    n = forgot(availability='', activeUser='somebody')
    time.sleep(2.5)
    check('signed in for somebody else: the same', len(sp.adds) == n)
    n = forgot(activeUser='pat')
    check('for this account: signed in again', wait_for(lambda: len(sp.adds) == n + 1, 6) and wait_for(lambda: A10 in sp.devices, 3))
    n = forgot(activeUser='', remoteName='Kitchen')
    time.sleep(2.5)
    check('another speaker has the address now: nothing is sent', len(sp.adds) == n)
    check('and Connect tells which', "at %s is 'Kitchen'" % ZC in connect()['message'])
    n = forgot(remoteName='DMP-A10', tokenType='default')
    time.sleep(2.5)
    check('a speaker for the sign-in of Spotify\'s own apps: nothing is sent', len(sp.adds) == n and "Spotify's own apps only" in connect()['message'])
    sp.info['tokenType'] = 'accesstoken'
    sp.add_answer = {'status': 202, 'statusString': 'ERROR-LOGIN-FAILED'}
    check('it refuses: Connect says what it says', 'it says ERROR-LOGIN-FAILED' in connect()['message'])
    sp.add_answer, sp.joins = {'status': 101}, False
    check('it takes it, but does not come', 'Spotify does not list it' in connect()['message'])
    n = forgot()
    time.sleep(12)
    check('that ends after a few times', len(sp.adds) == n + 3)
    info, sp.info = sp.info, None
    check('nothing of Spotify at the address', 'is no Spotify speaker' in connect()['message'])
    hub.devices[0]['config']['address'] = '192.0.2.56:9590/zc'
    sp.fail['/zc'] = (0, b'', 9)
    check('nobody at the address', re.search('no Spotify speaker|does not answer', connect()['message']))
    sp.fail.clear()
    sp.info, sp.joins = info, True
    n = len(sp.adds)
    for a in ('192.0.2.55', '192.0.2.55:9590 /zc', 'a:9590/zc?x=1&y'):
        hub.devices[0]['config']['address'] = a
        check('an address of another form: %s' % a, 'needs its port' in connect()['message'] and len(sp.adds) == n)
    hub.devices[0]['config']['address'] = 'http://' + ZC
    check('Connect signs it in', (m := connect())['ok'] and 'was found' in m['message'] or 'all speakers' in m['message'])

    print('The right to do so')
    sp.scope = 'user-read-playback-state'
    sp.access.clear()
    n = forgot()
    time.sleep(3)
    check('a sign-in without it: nothing is sent', len(sp.adds) == n)
    m = connect()
    q = link(m)
    check('Connect gives a link that asks for it', m['ok'] and 'one more right' in m['message'] and 'streaming' in q['scope'].split() and os.path.getsize(p.status_path) < 4096)
    check('the old sign-in goes on', isinstance(app('now', seq=-1), dict))
    sp.challenge, sp.code_ok, sp.scope = q['code_challenge'], 'AQ' + 'c0de' * 60, 'streaming user-read-playback-state'
    hub.devices[0]['config']['sign_in'] = 'http://127.0.0.1:8898/?code=' + sp.code_ok
    m = connect()
    check('and with the new one the speaker is there', m['ok'] and len(sp.adds) == n + 1)

if PART in ('', 'app'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10'), device('8', 'DMP-A6')]
    sp.set(on=A10, item=FEAR[2], playing=False, at=83)
    sp.devices = [A10, A6, PHONE, NONAME, ODD]
    start('activity_state,config_changed')
    time.sleep(.3)
    print('What plays')
    d = app('now', seq=-1)
    check('the first question waits for Spotify', isinstance(d, dict) and d['title'] == 'Früh "am" Morgen' and d['artist'] == 'Talking Heads, Brian Eno' and d['player'] == 'DMP-A10' and d['state'] == 1 and d['at'] == 83 and d['len'] == 221 and d['keys'] == 1)
    ten = d['pid']
    e = app('now', seq=d['seq'])
    check('unchanged: only the time', set(e) == {'seq', 'clock', 'at'} and 0 <= e['clock'] < 86400)
    sp.set(playing=True)
    check('a change comes soon while the app looks', wait_for(lambda: app('now', seq=-1)['state'] == 2, 4))
    check('the commands of the app stay out of the log of keys', app('volume') == 'unknown question' and app('') == 'unknown question')
    check('shuffle', after(lambda: app('set', shuffle=1)) == [('shuffle', {'state': 'true'}, None)] and app('now', seq=-1)['shuffle'] == 1)
    check('repeat', after(lambda: app('set', repeat=2)) == [('repeat', {'state': 'track'}, None)] and app('now', seq=-1)['repeat'] == 2)
    check('nothing else can be set', app('set', repeat=3) == 'nothing to set' and app('set', volume=9) == 'nothing to set')

    print('The cover')
    key = app('now', seq=-1)['img']
    data, c = b'', None
    while c is None or len(data) < c['size']:
        c = app('cover', key=key, size=92, at=len(data))
        data += base64.b64decode(c['d'])
        if len(data) <= 180:
            first = c
    check('it comes in parts, and is small', first['w'] == first['h'] and first['w'] <= 92 and 500 < len(data) < 8192)
    pics = [c for c in sp.calls if '/image/' in c[2]]
    check('one question for it, for the size that fits', len(pics) == 1 and '/300-' in pics[0][2])
    was = sp.item
    sp.set(item={**was, 'album': {'name': 'x', 'images': [{'width': 300, 'url': u} for u in ('https://i.scdn.co/a b', 'https://i.scdn.co/"', 'http://i.scdn.co/a', 'https://i.scdn.co/\n')]}})
    check('an address of another form is none', wait_for(lambda: (x := app('now', seq=-1))['album'] == 'x' and x, 4)['img'] == '')
    sp.set(item=was)
    wait_for(lambda: app('now', seq=-1)['img'] == key, 4)
    check('a picture that nothing has', app('cover', key='1234', at=0) == 'no such picture now')

    print('Speakers')
    d = app('players', seq=-1)
    check('the one of the activity first; one without a name can be told from others', [x['n'] for x in d['players']] == ['DMP-A10', 'DMP-A6', 'Pat\'s "Phone"', 'Unnamed Speaker 4780'] and d['pick'] == ten and d['players'][0]['s'] == 2 and d['players'][1]['t'] == '' and d['n'] == 4)
    check('unchanged: nothing', set(app('players', seq=d['seq'])) == {'seq'})
    six, phone = d['players'][1]['i'], d['players'][2]['i']
    check('a choice moves nothing', after(lambda: app('pick', id=six)) == [])
    e = app('now', seq=-1)
    check('it shows where the music is', e['player'] == 'DMP-A6' and e['state'] == 0 and e['on'] == 'DMP-A10' and 'title' not in e and e['at'] == -1)
    check('the keys follow the choice: Next is for nobody', after(lambda: send('Next')) == [])
    check('Play brings the music to it', after(lambda: send('Play')) == [('', {}, {'device_ids': [A6], 'play': True})])
    check('the device shows what the chosen one plays', hub.shows('7', playing='playing') and hub.shows('8', playing='playing'))
    check('an unknown one', app('pick', id='zz') == 'Spotify does not list this speaker now')
    sp.devices.remove(A6)
    sp.set(on=A10, playing=False)
    e = wait_for(lambda: (x := app('now', seq=-1)) and 'want' in x and x, 6)
    check('a chosen one that is gone stays chosen: no other speaker gets its keys', e and e['want'] == 'DMP-A6' and after(lambda: send('Play'), 3.2) == [])
    sp.devices.append(A6)
    check('PowerOff ends the choice, and pauses only what plays', after(lambda: send('PowerOff')) == [] and app('now', seq=-1)['player'] == 'DMP-A10')
    app('pick', id=phone)
    check('it is chosen', app('now', seq=-1)['player'] == 'Pat\'s "Phone"')
    activity('4')
    time.sleep(.3)
    check('another activity with the same device: its own speaker again', app('now', seq=-1)['player'] == 'DMP-A10')
    app('pick', id=phone)
    activity('-1')
    time.sleep(.3)
    check('and none when the activity ends', 'player' not in app('now', seq=-1))
    activity('1')
    time.sleep(.3)
    app('pick', id=phone)
    activity('2')
    time.sleep(.3)
    check('another activity has its own speaker', app('now', seq=-1)['player'] == 'DMP-A6' and app('now', seq=-1)['keys'] == 1)
    activity('3')
    time.sleep(.3)
    e = app('now', seq=-1)
    check('none, and two devices: no speaker', e['keys'] == 0 and 'player' not in e and 'want' not in e)
    app('pick', id=six)
    check('a choice is the app\'s alone then', app('now', seq=-1)['player'] == 'DMP-A6' and after(lambda: send('Pause', want='DMP-A10')) == [])
    activity('1')
    time.sleep(.3)

if PART in ('', 'lists'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10'), device('8', 'DMP-A6')]
    sp.set(on=A10, item=FEAR[2], playing=False, at=83)
    sp.devices = [A10, A6, PHONE]
    start('activity_state,config_changed')
    time.sleep(.3)
    ten = app('now', seq=-1)['pid']
    six = app('players', seq=-1)['players'][1]['i']
    print('Lists')

    def step(h, *names, player=ten, slot=1, n=6):
        d = app('open', slot, h=h, player=player, at=0, n=n)
        for t in names:
            if not isinstance(d, dict):
                return d
            i, r = next(((i, x) for i, x in enumerate(rows(h, d, slot, 12, player)) if x['t'] == t), (0, None))
            if not r:
                return 'no row ' + t
            d = app('open', slot, h=h, player=player, key=r['k'], t=r['t'], row=i, at=0, n=n)
        return d

    def rows(h, d, slot=1, most=999, player=ten):
        """All rows of the open list, as an app pages through them"""
        r = list(d['items'])
        while len(r) < min(d['count'], most):
            e = app('page', slot, h=h, player=player, at=len(r), n=6)
            if not isinstance(e, dict) or not e['items']:
                return r + [e]
            r += e['items']
        return r

    t0, was = time.time(), len(sp.got())
    d = step('playlists')
    check('playlists, own ones with their songs', d['title'] == 'Playlists' and d['count'] == 120 and d['level'] == 0 and d['act'] == 0 and d['items'][0]['t'] == 'List 000 x' and d['items'][0]['s'] == '212 songs' and d['items'][0]['h'] == 'm')
    r = rows('playlists', d)
    check('all of them, page by page', len(r) == 120 and r[119]['t'] == 'List 119 x' and r[1]['s'] == 'By Spotify' and r[2]['s'] == '1 song' and r[5]['s'] == '212 songs')
    check('with three questions, and one for the account', len(sp.asked('/v1/me/playlists', t0)) == 3 and len(sp.asked('/v1/me')) == 1)
    step('playlists')
    check('again: from what is kept', len(sp.asked('/v1/me/playlists', t0)) == 3)
    d = step('playlists', 'List 000 x')
    check('a playlist: what can be done', d['act'] == 1 and d['title'] == 'List 000 x' and d['level'] == 1 and [(x['t'], x['s'], x['h']) for x in d['items']] == [('Play Now', 'From the first song', 'a'), ('Shuffle', 'Plays in random order', 'a'), ('Songs', '212 songs', 'l')])
    d = step('playlists', 'List 001 x')
    check('one of others: Spotify does not show its songs', [x['t'] for x in d['items']] == ['Play Now', 'Shuffle'] and d['count'] == 2)
    d = step('playlists', 'List 000 x', 'Songs')
    r = rows('playlists', d)
    check('songs; what is gone and a local file cannot be picked', [(x['t'], x['h']) for x in r] == [(t['name'], 'm') for t in FEAR] + [('Not Available', 'x'), ('My File', 'x'), ('Episode One', 'm')] and r[6]['s'] == 'The Show')
    d = step('playlists', 'List 000 x', 'Songs', 'Mind')
    check('a song', [(x['t'], x['s']) for x in d['items']] == [('Play Now', 'Then the rest of the playlist'), ('Add to Queue', '')] and d['level'] == 3)
    d = app('open', h='playlists', player=ten, back=1, at=0, n=6)
    check('back', d['title'] == 'List 000 x' and d['level'] == 2 and d['act'] == 0)
    check('looking around has started nothing', not [g for g in sp.got()[was:] if g[0] in ('', 'play', 'queue')])

    def do(key, h, player=ten):
        return after(lambda: res.append(app('open', h=h, player=player, key=key, t='x', at=0, n=6)), 1.6)
    res = []
    step('playlists', 'List 000 x')
    check('Play Now: from the first song, in order', do('x:play', 'playlists') == [('play', {}, {'context_uri': 'spotify:playlist:' + sid(100), 'offset': {'position': 0}}), ('shuffle', {'state': 'false'}, None)] and res[-1] == {'done': 1})
    check('and it plays there', hub.shows('7', playing='playing', title='Picked'))
    pos = set()
    for _ in range(4):
        got = do('x:shuffle', 'playlists')
        pos.add(got[0][2]['offset']['position'])
    check('Shuffle: begins anywhere, then in any order', got[1] == ('shuffle', {'state': 'true'}, None) and len(pos) > 1 and all(0 <= x < 212 for x in pos))
    step('playlists', 'List 000 x', 'Songs', 'Mind')
    check('a song of a playlist: with the rest of it', do('x:play', 'playlists') == [('play', {}, {'context_uri': 'spotify:playlist:' + sid(100), 'offset': {'uri': 'spotify:track:' + sid(2)}})])
    check('Add to Queue', do('x:add', 'playlists') == [('queue', {'uri': 'spotify:track:' + sid(2)}, None)])
    check('an action that is not there', do('x:shuffle', 'playlists') == [] and res[-1] == 'no such action')
    step('albums', 'Album 1', 'Songs', 'Cities')
    check('a song of an album', do('x:play', 'albums') == [('play', {}, {'context_uri': 'spotify:album:' + sid(301), 'offset': {'uri': 'spotify:track:' + sid(4)}})])
    d = step('albums')
    check('albums with their artists', [(x['t'], x['s']) for x in d['items']][1] == ('Album 1', 'Artist "1"') and d['count'] == 3)
    d = step('liked')
    check('liked songs', d['count'] == 70 and d['title'] == 'Liked Songs' and d['items'][0]['t'] == 'Liked 0')
    app('page', h='liked', player=ten, at=66, n=6)
    d = app('open', h='liked', player=ten, key='t:' + sid(267), t='Liked 67', row=67, at=0, n=6)
    check('its text says what follows', d['items'][0]['s'] == 'Then the songs below it')
    check('a liked song: with the ones below it', do('x:play', 'liked') == [('play', {}, {'uris': ['spotify:track:' + sid(267 + i) for i in range(3)]})])
    step('liked')
    app('page', h='liked', player=ten, at=50, n=6)
    app('open', h='liked', player=ten, key='t:' + sid(248), t='Liked 48', row=48, at=0, n=6)
    check('the last ones of one answer go on with the next one', do('x:play', 'liked') == [('play', {}, {'uris': ['spotify:track:' + sid(248 + i) for i in range(22)]})])
    app('open', h='liked', player=ten, back=1, at=0, n=6)
    app('open', h='liked', player=ten, key='t:' + sid(205), t='Liked 5', row=5, at=0, n=6)
    check('but no more than 50 songs go', do('x:play', 'liked') == [('play', {}, {'uris': ['spotify:track:' + sid(205 + i) for i in range(50)]})])
    d = step('top')
    check('top songs', d['count'] == 4 and rows('top', d)[3]['t'] == 'Cities')
    d = step('recent')
    check('played last: each song once', [x['t'] for x in d['items']] == ['I Zimbra', 'Mind', 'Cities'] and d['count'] == 3)
    app('open', h='recent', player=ten, key='t:' + sid(2), t='Mind', row=1, at=0, n=6)
    check('a song played last: each one below it once', do('x:play', 'recent') == [('play', {}, {'uris': ['spotify:track:' + sid(2), 'spotify:track:' + sid(4)]})])
    sp.recent, heard = [track(500 + i, 'Heard %d' % i) for i in range(50)], time.time()
    t0 = time.time()
    d = step('artists')
    check('artists', d['count'] == 130 and d['items'][0]['h'] == 'l' and len(sp.asked('/v1/me/following', t0)) == 1)
    e = app('page', h='artists', player=ten, at=120, n=6)
    check('the last ones, although Spotify gives them one after the other', e['items'][0]['t'] == 'Artist 120' and len(sp.asked('/v1/me/following', t0)) == 3)
    e = app('page', h='artists', player=ten, at=500, n=6)
    check('and none after them', e['items'] == [] and e['count'] == 130)
    d = step('artists', 'Artist 001')
    r = rows('artists', d)
    check('an artist\'s albums, ten at a time', len(r) == 23 and r[22]['t'] == 'Of Artist 22' and r[22]['s'] == '1982' and d['title'] == 'Artist 001')
    d = step('queue')
    check('the queue is only to look at', d['title'] == 'Queue' and [x['t'] for x in d['items']] == [t['name'] for t in FEAR[1:]] and all(x['h'] == 'x' and x['k'] == '' for x in d['items']))
    check('also with a key from elsewhere', app('open', h='queue', player=ten, key='t:' + sid(2), t='x', at=0, n=6) == 'no such row')
    check('a list for a speaker that is no longer on the screen', app('open', h='albums', player=six, at=0, n=6) == 'The speaker has changed')
    step('albums')
    check('another remote has its own place', app('page', 2, h='albums', player=ten, at=0, n=6) == 'Open the list again')
    check('a key with an address in it', all(app('open', h='albums', player=ten, key=k, t='x', at=0, n=6) == 'no such row' for k in ('a:x/../me', 'a:x?y=1', 'a:', 'a', 'z:' + sid(1))))
    check('no such list', app('open', h='x', player=ten, at=0, n=6) == 'no such list')
    time.sleep(max(0, heard + 10.3 - time.time()))
    d = step('recent')
    app('open', h='recent', player=ten, key='t:' + sid(548), t='Heard 48', row=48, at=0, n=6)
    check('fifty played last: the end is the end', d['count'] == 50 and do('x:play', 'recent') == [('play', {}, {'uris': ['spotify:track:' + sid(548), 'spotify:track:' + sid(549)]})])
    sp.lag['/v1/me/albums'] = 9
    time.sleep(6)
    sp.lag['/v1/me/top/tracks'] = 1.2
    check('a slow answer is waited for', step('top')['count'] == 4)
    sp.lag.clear()
    app('pick', id=six)
    step('albums', 'Album 1', 'Songs', 'Mind', player=six)
    sp.set(on=A10, playing=True, at=0)
    wait_for(lambda: app('now', seq=-1).get('on') == 'DMP-A10', 3)
    check('Add to Queue needs music on that speaker', do('x:add', 'albums', six) == [] and res[-1] == 'Nothing plays on this speaker yet')
    step('albums', 'Album 1', player=six)
    check('Play Now goes to the chosen speaker', [g[0] for g in do('x:play', 'albums', six)] == ['play', 'shuffle'] and sp.on == A6)
    sp.fail['/v1/me/player/play'] = (403, {'error': {'status': 403, 'message': 'Player command failed: Premium required', 'reason': 'PREMIUM_REQUIRED'}}, 1)
    step('albums', 'Album 1', player=six)
    check('Spotify refuses: the app says why', do('x:play', 'albums', six)[1:] == [] and 'Premium required' in res[-1])
    sp.fail['/v1/me/player/play'] = (404, {'error': {'status': 404, 'message': 'Device not found'}}, 1)
    check('the speaker has gone', do('x:play', 'albums', six)[1:] == [] and res[-1] == 'Speaker not found: pick it once in the Spotify app')
    check('no answer was too long for the radio', max(size) <= 440)

if PART in ('', 'budget'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '-1'
    hub.devices = [device('7', 'dmp-a10')]
    sp.devices = [A10, A6, PHONE]
    sp.set(on=A10, item=FEAR[0], playing=True, at=10)
    start('activity_state,config_changed')
    print('How much is asked')
    n = len(sp.calls)
    time.sleep(5)
    check('no activity, no app, no key: Spotify is asked nothing', len(sp.calls) == n)
    check('and the device is not called missing', hub.shows('7', available=True, playing='idle'))
    n = hub.looks
    time.sleep(1.5)
    check('nor is the Hub asked all the time', hub.looks - n <= 1)
    activity('1')
    check('an activity begins: at once', hub.shows('7', playing='playing', title='I Zimbra', timeout=3))
    t = time.time()
    time.sleep(6)
    n = len(sp.asked(since=t))
    check('while it plays: every 1.5 s here', 3 <= n <= 5)
    sp.set(playing=False)
    hub.shows('7', playing='paused')
    t = time.time()
    time.sleep(6)
    check('paused: every 4 s here', 1 <= len(sp.asked(since=t)) <= 2)
    t = time.time()
    while time.time() - t < 4:
        app('now', seq=-1)
        time.sleep(.3)
    n = len(sp.asked(since=t))
    check('an open app: every 0.5 s here', 5 <= n <= 9)
    sp.set(playing=True, at=220.5, item=FEAR[0])
    app('now', seq=-1)
    time.sleep(3)
    activity('-1')
    check('the activity ends: idle again', hub.shows('7', playing='idle', title=None))
    time.sleep(1.5)
    t = time.time()
    time.sleep(4.5)
    check('and nothing is asked any more', not sp.asked(since=t))

if PART in ('', 'trouble'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '-1'
    hub.devices = [device('7', 'dmp-a10')]
    sp.devices = [A10, A6, PHONE]
    sp.set(on=A10, item=FEAR[0], playing=True, at=10)
    start('activity_state,config_changed')
    print('Spotify says wait')
    activity('1')
    hub.shows('7', playing='playing')
    sp.fail['/v1/me/player'] = (429, {'error': {'status': 429, 'message': 'Too many requests', 'reason': 'QUOTA_EXCEEDED'}}, 1)
    check('the daily limit: the app says until when', wait_for(lambda: isinstance(m := app('now', seq=-1), str) and re.fullmatch(r"Spotify's limit is used up\. Next try at \d+:\d\d [AP]M", m), 4))
    t = time.time()
    check('a key too', 'limit is used up' in send('Pause')['reason'])
    time.sleep(2)
    check('nothing is asked meanwhile', not [c for c in sp.calls if c[0] > t])
    check('then it goes on', wait_for(lambda: isinstance(app('now', seq=-1), dict), 4))
    sp.fail['/v1/me/player'] = (429, {'error': {'status': 429, 'message': 'API rate limit exceeded'}}, 1)
    check('a short break is not called that', wait_for(lambda: 'asks for a break' in str(app('now', seq=-1)), 4))
    check('PowerOff waits until it is over', after(lambda: send('PowerOff'), 4.5) == [('pause', {}, None)])
    hub.shows('7', playing='paused')

    def gaps(n):
        t = time.time()
        wait_for(lambda: len([c for c in looked() if c[0] > t]) > n, 14)
        r = [c[0] for c in looked() if c[0] > t]
        return [round(b - a, 1) for a, b in zip(r, r[1:])][:n]
    sp.fail['/v1/me/player'] = (429, {'error': {'status': 429, 'message': 'API rate limit exceeded'}}, 2)
    g = gaps(2)
    check('a second one in a row is twice as long', len(g) == 2 and 2.8 < g[0] < 4 and 5.8 < g[1] < 7)
    sp.fail['/v1/me/player'] = (429, {'error': {'status': 429, 'message': 'API rate limit exceeded'}}, 1)
    g = gaps(1)
    check('after an answer it is short again', g and 2.8 < g[0] < 4)
    sp.set(playing=True, at=10)
    hub.shows('7', playing='playing')
    ten = app('now', seq=-1)['pid']
    busy = 429, {'error': {'status': 429, 'message': 'API rate limit exceeded'}}, 1
    sp.fail.update({'/v1/me/albums': busy, '/v1/me/top/tracks': busy})
    sp.lag.update({'/v1/me/albums': .6, '/v1/me/player/pause': 1.3, '/v1/me/top/tracks': 2})
    t = time.time()
    for i, h in enumerate(('albums', 'top')):
        p.send('app', 'ask', ask='open', id='b%d' % i, slot=i + 1, params={'h': h, 'player': ten, 'at': 0, 'n': 6})
    send('Pause')
    wait_for(lambda: [c for c in sp.calls if c[0] > t + 2.2], 9)
    sp.lag.clear()
    asked = [(c[2], round(c[0] - t, 1)) for c in sp.calls if c[0] > t]
    check('a break, an answer from before it, a break: it counts from the last', {a for a, x in asked if x < .5} >= {'/v1/me/albums', '/v1/me/top/tracks', '/v1/me/player/pause'} and 4.8 < asked[-1][1] < 6 and p.proc.poll() is None)
    if not 4.8 < asked[-1][1] < 6:
        print('      asked:', asked)

    print('Trouble')
    sp.fail['/v1/me/player'] = (503, b'<html>', 4)
    g = gaps(4)
    check('no answer: soon again, then slower and slower', len(g) == 4 and .4 < g[0] < 1 and all(b > 1.5 * a for a, b in zip(g, g[1:])))
    p.log.truncate(0)
    sp.set(playing=True, at=10)
    hub.shows('7', playing='playing', timeout=8)
    time.sleep(2.1)
    n = len(hub.reports)
    whole = json.dumps(sp.player())
    sp.fail['/v1/me/player'] = (200, Cut(whole[:whole.index('"is_playing"')].encode()), 1)
    check('an answer that breaks off is none', wait_for(lambda: not sp.fail['/v1/me/player'][2], 5) and not time.sleep(2.5) and all(r[1]['states'][0]['playing'] == 'playing' for r in hub.reports[n:]))
    sp.fail['/v1/me/player/devices'] = (200, b'{"devices":[}]}', 1)
    connect()
    ok = isinstance(app('now', seq=-1), dict)
    check('a broken list does not hang it', ok)
    if not ok:
        p.proc.kill()  # it would not end by itself
    sp.fail['/v1/me/player'] = (503, b'<html>', 3)
    app('now', seq=-1)
    time.sleep(1)
    t = time.time()
    check('Spotify has trouble: it is asked again, and recovers', wait_for(lambda: p.logged('Spotify answers again'), 8))
    sp.fail['/v1/me/player'] = (200, b'{"device": {"id": "' + A10.encode() + b'", "name": "x', 1)
    app('now', seq=-1)
    time.sleep(1)
    check('half an answer does no harm', p.proc.poll() is None)
    sp.fail['/v1/me/player'] = (200, b'{"device":' * 50000, 1)
    app('now', seq=-1)
    time.sleep(1)
    sp.fail['/v1/me/player'] = (200, b'x' * 700000, 1)
    app('now', seq=-1)
    time.sleep(1)
    check('nor one that is far too long', p.proc.poll() is None)
    sp.lag['/v1/me/player'] = 4
    app('now', seq=-1)
    time.sleep(5)
    sp.lag.clear()
    check('an answer that does not come', wait_for(lambda: isinstance(app('now', seq=-1), dict), 6))
    sp.close()
    send('Pause')
    time.sleep(3)
    check('no internet: the app says so', wait_for(lambda: 'cannot reach api.spotify.com' in str(app('now', seq=-1)), 12))
    sp.open()
    sp.set(playing=True)
    check('and it comes back', wait_for(lambda: isinstance(app('now', seq=-1), dict), 9))
    check('a Pause from before is not sent then', sp.playing)
    for _ in range(3):
        for b in (b'', b'{', b'{"command":"app","ask":"open","params":{"h":"playlists","key":"\\u00', b'[' * 4000, b'{"command":"app","ask":"now","id":"' + b'9' * 300 + b'"}', b'\xff' * 500):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            s.sendto(b, p.sock)
    time.sleep(.5)
    check('nonsense on its socket', p.proc.poll() is None)
if PART in ('', 'day'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10')]
    sp.devices = [A10, A6, PHONE]
    sp.set(on=A10, item=FEAR[0], playing=True, at=10)
    start('activity_state,config_changed')
    print('A day has an end')
    def busy(until):
        t = time.time()
        while time.time() - t < 60 and not until(d := app('now', seq=-1)):
            if isinstance(d, dict):
                app('open', h='queue', player=d.get('pid', ''), at=0, n=1)
            time.sleep(.1)
    busy(lambda d: len(sp.asked()) > 105)
    time.sleep(1.6)
    seen()
    sp.set(at=217.4)
    t = time.time()
    time.sleep(6.5)
    a = [c[0] - t for c in looked() if c[0] > t]
    check('after half of it: every 4 s here, also while it plays', a and a[0] > 3)
    check('but the end of a song is seen', len(a) > 1 and a[1] - a[0] < 2.9)
    t = time.time()
    while time.time() - t < 60 and 'enough for today' not in str(app('now', seq=-1)):
        d = app('now', seq=-1)
        if isinstance(d, dict):
            app('open', h='queue', player=d.get('pid', ''), at=0, n=1)
        time.sleep(.1)
    check('its own limit for a day', 'enough for today' in str(app('now', seq=-1)))
    t = time.time()
    time.sleep(3)
    check('ends the questions', not sp.asked(since=t))
    sp.set(playing=True)
    check('but not the keys', after(lambda: send('PowerOff'), 1.5) == [('pause', {}, None)] or [g[0] for g in last] == ['pause'])

if PART in ('', 'late'):
    if p:
        p.stop()
    signed_in()
    hub.activity = '1'
    hub.devices = [device('7', 'dmp-a10')]
    sp.devices = [A10, A6, PHONE]
    sp.set(on=A10, item=FEAR[0], playing=True, at=10)
    hub.told = None
    hub.starting = time.time() + 4
    start('activity_state,config_changed')
    print('A Hub that is still starting')
    check('the state comes before the Hub tells what it takes', hub.shows('7', playing='playing') and 'title' not in hub.state('7'))
    wait_for(lambda: hub.told, 14)
    check('then the song goes out at once', hub.shows('7', title='I Zimbra') and next(t for t, r in hub.reports if any(s.get('title') for s in r['states'])) - hub.told < .6)
    print('An access token is renewed before it ends')
    p.stop()
    sp.expires, sp.denied, n = 4, 0, len(sp.calls)
    start('activity_state,config_changed')
    time.sleep(9)
    check('Spotify never had to refuse one', len([c for c in sp.calls[n:] if c[2] == '/api/token']) >= 4 and not sp.denied)
    print('The last device goes')
    hub.devices = []
    saved()
    check('one report without any', wait_for(lambda: not hub.reports[-1][1]['states'], 5))
    n = len(hub.reports)
    time.sleep(4)
    check('and no more', len(hub.reports) == n)

check('it ends when it is told to', p.stop() == 0)
print('%d failures' % len(failures))
sys.exit(1 if failures else 0)
