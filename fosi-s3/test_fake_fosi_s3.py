#!/usr/bin/env python3
"""fosi-s3 against a fake Fosi Audio S3 (StreamUnlimited-style HTTPS API on local port with
self-signed cert, event queue long-poll, chunked transfer encoding) and a fake Hub on 127.0.0.1:18089.
Usage: test_fake_fosi_s3.py <bin> <work>"""
import http.server
import json
import os
import queue
import socket
import ssl
import sys
import threading
import time
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, make_cert, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18089
os.makedirs(WORK, exist_ok=True)


class FakeFosiS3:
    def __init__(self):
        self.lock = threading.Lock()
        self.device_name = 'Living Room S3'
        self.product_name = 'Fosi Audio S3'
        self.version = '1.4.2'
        self.power_target = 'online'
        self.volume = 20
        self.muted = False
        self.brightness = 80
        self.optical_out = True
        self.play_state = 'paused'
        self.service_id = 'spotify'
        self.service_name = 'Spotify'
        self.title = 'Initial Track'
        self.artist = 'Initial Artist'
        self.album = 'Initial Album'
        self.duration_ms = 240000
        self.play_time_ms = 12000
        self.is_live = False
        self.rows = [
            {'title': 'HDMI In', 'path': 'ui:/hdmi', 'type': 'action'},
            {'title': 'Optical In', 'path': 'ui:/spdifin', 'type': 'action'},
            {'title': 'TIDAL Connect', 'path': 'ui:/custom/tidal', 'type': 'app'},
            {'title': 'Roon Ready', 'path': 'ui:/custom/roon', 'type': 'app'},
            {'title': 'UPnP / DLNA', 'path': 'ui:/custom/upnp', 'type': 'container'},
            {'title': 'Optical Out', 'path': 'ui:/custom/audioOutputModeTrue', 'type': 'action'},
        ]
        self.chunked = False
        self.down = False
        self.queue_seq = 0
        self.active_queue_id = None
        self.subscribe_count = 0
        self.event_q = queue.Queue()
        self.set_calls = []
        self.get_calls = []

        s3 = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def _send_json(self, code, obj):
                body = json.dumps(obj).encode('utf-8')
                try:
                    self.send_response(code)
                    self.send_header('Content-Type', 'application/json')
                    if s3.chunked:
                        self.send_header('Transfer-Encoding', 'chunked')
                        self.end_headers()
                        half = len(body) // 2
                        for part in (body[:half], body[half:]):
                            if part:
                                self.wfile.write(b'%x;ext=1\r\n%s\r\n' % (len(part), part))
                        self.wfile.write(b'0\r\n\r\n')
                    else:
                        self.send_header('Content-Length', str(len(body)))
                        self.end_headers()
                        self.wfile.write(body)
                except OSError:
                    pass

            def do_GET(self):
                if s3.down:
                    self.close_connection = True
                    return
                parsed = urlparse(self.path)
                qs = parse_qs(parsed.query)
                if parsed.path == '/api/getData':
                    path = qs.get('path', [''])[0]
                    with s3.lock:
                        s3.get_calls.append(path)
                        data = s3.get_data(path)
                    if data is None:
                        self._send_json(404, {'error': 'not found'})
                    else:
                        self._send_json(200, data)
                    return
                if parsed.path == '/api/getRows':
                    with s3.lock:
                        rows = list(s3.rows)
                    self._send_json(200, {'rows': rows})
                    return
                if parsed.path == '/api/event/pollQueue':
                    qid = qs.get('queueId', [''])[0]
                    timeout_ms = int(qs.get('timeout', ['500'])[0])
                    with s3.lock:
                        valid = (qid == s3.active_queue_id)
                    if not valid:
                        self._send_json(404, {'error': 'invalid queue'})
                        return
                    events = []
                    deadline = time.monotonic() + min(timeout_ms / 1000.0, 0.5)
                    while True:
                        if s3.down:
                            self.close_connection = True
                            return
                        with s3.lock:
                            if qid != s3.active_queue_id:
                                self._send_json(404, {'error': 'queue invalidated'})
                                return
                        rem = deadline - time.monotonic()
                        if rem <= 0:
                            break
                        try:
                            ev = s3.event_q.get(timeout=min(rem, 0.05))
                            events.append(ev)
                            while not s3.event_q.empty():
                                events.append(s3.event_q.get_nowait())
                            break
                        except queue.Empty:
                            pass
                    self._send_json(200, events)
                    return
                self._send_json(404, {'error': 'unknown endpoint'})

            def do_POST(self):
                if s3.down:
                    self.close_connection = True
                    return
                clen = int(self.headers.get('Content-Length', '0'))
                raw = self.rfile.read(clen) if clen > 0 else b'{}'
                payload = json.loads(raw.decode('utf-8'))
                parsed = urlparse(self.path)
                if parsed.path == '/api/event/modifyQueue':
                    with s3.lock:
                        s3.queue_seq += 1
                        s3.subscribe_count += 1
                        s3.active_queue_id = f'q-{s3.queue_seq}'
                        qid = s3.active_queue_id
                    # Return object on odd queues, bare string on even queues to test both formats
                    if s3.queue_seq % 2 == 1:
                        self._send_json(200, {'queueId': qid})
                    else:
                        self._send_json(200, qid)
                    return
                if parsed.path == '/api/setData':
                    with s3.lock:
                        s3.handle_set_data(payload)
                    self._send_json(200, {'ok': True})
                    return
                self._send_json(404, {'error': 'unknown endpoint'})

            def log_message(self, *a):
                pass

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        self.srv.daemon_threads = True
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*make_cert(WORK, 'fosi_s3'))
        self.srv.socket = ctx.wrap_socket(self.srv.socket, server_side=True)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def player_value(self):
        return {
            'type': 'playLogicData',
            'playLogicData': {
                'state': self.play_state,
                'status': {'duration': self.duration_ms},
                'controls': {'pause': True, 'next_': True, 'previous': True},
                'trackRoles': {
                    'title': self.title,
                    'mediaData': {
                        'metaData': {
                            'serviceID': self.service_id,
                            'serviceName': self.service_name,
                            'artist': self.artist,
                            'album': self.album,
                            'live': self.is_live,
                        }
                    },
                },
            },
        }

    def get_data(self, path):
        if path == 'settings:/deviceName':
            return {'value': {'string_': self.device_name}}
        if path == 'settings:/system/productName':
            return {'defaultValue': {'string_': self.product_name}}
        if path == 'settings:/version':
            return {'value': {'string_': self.version}}
        if path == 'player:player/data/value':
            return {'value': self.player_value()}
        if path == 'player:volume':
            return {'value': {'type': 'i32_', 'i32_': self.volume}}
        if path == 'settings:/mediaPlayer/mute':
            return {'value': {'type': 'bool_', 'bool_': self.muted}}
        if path == 'powermanager:target':
            return {'value': {'type': 'powerTarget', 'powerTarget': {'target': self.power_target, 'reason': 'user'}}}
        if path == 'player:player/data/playTime':
            return {'value': {'type': 'i64_', 'i64_': self.play_time_ms}}
        if path == 'settings:/ui/displayBrightness':
            return {'value': {'type': 'i32_', 'i32_': self.brightness}}
        if path == 'ui:/custom/audioOutputModeTrue':
            return {'preferred': self.optical_out}
        return None

    def handle_set_data(self, payload):
        self.set_calls.append(payload)
        path = payload.get('path', '')
        val = payload.get('value', {})
        if path == 'player:volume':
            self.volume = int(val['i32_'])
        elif path == 'settings:/mediaPlayer/mute':
            self.muted = bool(val['bool_'])
        elif path == 'settings:/ui/displayBrightness':
            self.brightness = int(val['i32_'])
        elif path == 'ui:/custom/audioOutputModeTrue':
            self.optical_out = True
        elif path == 'ui:/custom/audioOutputModeFalse':
            self.optical_out = False
        elif path == 'player:player/control':
            ctrl = val.get('control')
            if ctrl == 'pause':
                self.play_state = 'paused' if self.play_state == 'playing' else 'playing'
            elif ctrl == 'stop':
                self.play_state = 'stopped'
        elif path in ('ui:/spdifin', 'ui:/hdmi', 'ui:/aux', 'ui:/shortBluetooth'):
            self.power_target = 'online'

    def push_event(self, path, item_value):
        self.event_q.put({'path': path, 'itemValue': item_value})


s3 = FakeFosiS3()
DEV = {
    'id': '42',
    'name': 'Living Room S3',
    'plugin': 'fosi-s3',
    'stateSource': 'plugin',
    'config': {'host': '127.0.0.1', 'port': s3.port},
}


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status':
            body = json.dumps({'ok': True, 'version': '4.1.0', 'capabilities': ['device_state', 'device_state_media']}).encode()
        else:
            body = json.dumps({'devices': [DEV, {'id': '99', 'name': 'Other', 'plugin': 'other', 'stateSource': 'assumed'}]}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


hub = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi)
threading.Thread(target=hub.serve_forever, daemon=True).start()

hub_sock_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock_path):
    os.unlink(hub_sock_path)
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_sock_path)
hub_sock.settimeout(0.1)
reports, replies = [], {}


def read_hub():
    while True:
        try:
            m = json.loads(hub_sock.recv(65536))
        except socket.timeout:
            continue
        except OSError:
            return
        if 'reporter' in m:
            reports.append(m)
        elif 'id' in m:
            replies[m['id']] = m


threading.Thread(target=read_hub, daemon=True).start()


def last_state():
    for r in reversed(reports):
        for s in r['states']:
            if s['device'] == '42':
                return s
    return None


p = Plugin(BIN, WORK, 'fosi-s3', {'HARMONY_HUB_SOCKET': hub_sock_path})
cfg = dict(DEV['config'], volume_step=2, hold_step=3, max_volume=30, wake_input='optical')
req_seq = [0]


def send(cmd, action='tap', dev='42', host='127.0.0.1', config=None, **kw):
    req_seq[0] += 1
    rid = str(req_seq[0])
    p.send(cmd, action, id=rid, device_id=dev, host=host, config=config or cfg, **kw)
    return rid


def reply(rid):
    return wait_for(lambda: replies.get(rid), 4)


print('[*] pairing Check')
p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=s3.port)
st = p.status()
check('pair Check succeeds and reports name/model/version',
      st and st['ok'] and st['stage'] == 'done'
      and 'Living Room S3' in st['message']
      and 'Fosi Audio S3' in st['message']
      and '1.4.2' in st['message']
      and st.get('config') == {'port': s3.port})

p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=9)
st = p.status()
check('pair Check fails cleanly on closed port', st and not st['ok'] and 'port 9' in st['message'])

p.clear_status()
p.send('pair', 'start_pair')
st = p.status()
check('pair Check fails cleanly without host', st and not st['ok'] and 'IP address' in st['message'])

p.clear_status()
t0 = time.monotonic()
p.send('pair', 'start_pair', host='fosi.example')
st = p.status()
check('pair Check times out fast on hanging DNS',
      st and not st['ok'] and 'No address found' in st['message'] and time.monotonic() - t0 < 1.5)

print('[*] initial state fetch & event queue subscription')
s = wait_for(lambda: last_state() if (last_state() or {}).get('title') == 'Initial Track' else None, 6)
check('initial full state + Now Playing reported',
      s and s['available'] and s['power'] == 'on'
      and s['volume'] == 0.2 and s['muted'] is False
      and s['playing'] == 'paused' and s['app'] == 'Spotify'
      and s['title'] == 'Initial Track' and s['artist'] == 'Initial Artist'
      and s['album'] == 'Initial Album' and s['duration'] == 240 and s['elapsed'] == 12)
check('subscribed via modifyQueue', wait_for(lambda: s3.subscribe_count >= 1, 4))

print('[*] PowerOn / PowerOff')
s3.set_calls.clear()
s3.power_target = 'online'
check('PowerOn when online is a no-op (does not clobber input)',
      reply(send('PowerOn'))['ok'] and len(s3.set_calls) == 0)

for wi, expected_path in [('optical', 'ui:/spdifin'), ('hdmi', 'ui:/hdmi'), ('line', 'ui:/aux'), ('bluetooth', 'ui:/shortBluetooth')]:
    s3.set_calls.clear()
    s3.power_target = 'networkStandby'
    c = dict(cfg, wake_input=wi)
    check(f'PowerOn from standby activates wake_input={wi}',
          reply(send('PowerOn', config=c))['ok']
          and any(call['path'] == expected_path and call['role'] == 'activate' for call in s3.set_calls))

s3.set_calls.clear()
check('PowerOff sends stop control',
      reply(send('PowerOff'))['ok']
      and any(call['path'] == 'player:player/control' and call['value'] == {'control': 'stop'} for call in s3.set_calls))

print('[*] volume, hold_step, max_volume, SetVolume, mute')
s3.set_calls.clear()
s3.volume = 20
s3.push_event('player:volume', {'type': 'i32_', 'i32_': 20})
time.sleep(0.2)
r = send('VolumeUp', 'press')
check('VolumeUp press steps by volume_step (2)', reply(r)['ok'] and wait_for(lambda: s3.volume == 22))
send('VolumeUp', 'repeat')
send('VolumeUp', 'repeat')
check('VolumeUp repeats step by hold_step (3)', wait_for(lambda: s3.volume == 28))
send('VolumeUp', 'repeat')
check('VolumeUp clamps at max_volume (30)', wait_for(lambda: s3.volume == 30))
send('VolumeUp', 'repeat')
send('VolumeUp', 'release')
time.sleep(0.2)
check('no step past max_volume', s3.volume == 30)
send('VolumeDown', 'repeat', ts=1)
time.sleep(0.2)
check('stale repeat dropped', s3.volume == 30)
check('VolumeDown steps down by volume_step', reply(send('VolumeDown'))['ok'] and s3.volume == 28)
check('SetVolume sets exact level', reply(send('SetVolume', value=15))['ok'] and s3.volume == 15)
check('SetVolume clamps to max_volume', reply(send('SetVolume', value=95))['ok'] and s3.volume == 30)

check('MuteOn mutes', reply(send('MuteOn'))['ok'] and s3.muted is True)
check('MuteOff unmutes', reply(send('MuteOff'))['ok'] and s3.muted is False)
check('MuteToggle mutes', reply(send('MuteToggle'))['ok'] and s3.muted is True)
check('MuteToggle unmutes', reply(send('MuteToggle'))['ok'] and s3.muted is False)

print('[*] state-aware Play / Pause / PlayPause / Stop / Next / Previous')
s3.play_state = 'paused'
s3.push_event('player:player/data/value', s3.player_value())
wait_for(lambda: (last_state() or {}).get('playing') == 'paused', 3)
s3.set_calls.clear()
check('Play when paused sends pause toggle',
      reply(send('Play'))['ok'] and s3.play_state == 'playing' and len(s3.set_calls) == 1)
s3.set_calls.clear()
check('Play when already playing is a no-op',
      reply(send('Play'))['ok'] and s3.play_state == 'playing' and len(s3.set_calls) == 0)
check('Pause when playing sends pause toggle',
      reply(send('Pause'))['ok'] and s3.play_state == 'paused' and len(s3.set_calls) == 1)
s3.set_calls.clear()
check('Pause when already paused is a no-op',
      reply(send('Pause'))['ok'] and s3.play_state == 'paused' and len(s3.set_calls) == 0)
check('PlayPause toggles playback',
      reply(send('PlayPause'))['ok'] and s3.play_state == 'playing')
s3.set_calls.clear()
check('Next sends next control',
      reply(send('Next'))['ok'] and s3.set_calls[-1]['value'] == {'control': 'next'})
check('Previous sends previous control',
      reply(send('Previous'))['ok'] and s3.set_calls[-1]['value'] == {'control': 'previous'})
check('Stop sends stop control',
      reply(send('Stop'))['ok'] and s3.play_state == 'stopped' and s3.set_calls[-1]['value'] == {'control': 'stop'})
check('SeekTo intentionally unsupported', reply(send('SeekTo', value=30))['ok'] is False)

print('[*] static & dynamic inputs, outputs, brightness (with chunked encoding)')
s3.chunked = True
static_map = [
    ('InputHdmi', 'ui:/hdmi'),
    ('InputOptical', 'ui:/spdifin'),
    ('InputLineIn', 'ui:/aux'),
    ('InputBluetooth', 'ui:/shortBluetooth'),
    ('InputSpotify', 'ui:/spotify'),
    ('InputAirPlay', 'ui:/airplay'),
    ('InputGoogleCast', 'ui:/googlecastlite'),
]
for cmd_name, path in static_map:
    s3.set_calls.clear()
    check(f'{cmd_name} -> {path}',
          reply(send(cmd_name))['ok']
          and any(c['path'] == path and c['role'] == 'activate' and c['value'] == {'type': 'bool_', 'bool_': True} for c in s3.set_calls))

dynamic_map = [
    ('InputTidal', 'ui:/custom/tidal'),
    ('InputRoon', 'ui:/custom/roon'),
    ('InputUpnp', 'ui:/custom/upnp'),
]
for cmd_name, path in dynamic_map:
    s3.set_calls.clear()
    check(f'{cmd_name} resolves via getRows -> {path}',
          reply(send(cmd_name))['ok']
          and any(c['path'] == path and c['role'] == 'activate' for c in s3.set_calls))

saved_rows = list(s3.rows)
s3.rows = [r for r in s3.rows if 'tidal' not in r['title'].lower()]
check('missing dynamic input returns error cleanly', reply(send('InputTidal'))['ok'] is False)
s3.rows = saved_rows

s3.set_calls.clear()
check('OutputAnalog activates audioOutputModeFalse',
      reply(send('OutputAnalog'))['ok'] and s3.optical_out is False
      and s3.set_calls[-1]['path'] == 'ui:/custom/audioOutputModeFalse')
check('OutputOptical activates audioOutputModeTrue',
      reply(send('OutputOptical'))['ok'] and s3.optical_out is True
      and s3.set_calls[-1]['path'] == 'ui:/custom/audioOutputModeTrue')
check('SetBrightness sets displayBrightness (clamped)',
      reply(send('SetBrightness', value=65))['ok'] and s3.brightness == 65
      and reply(send('SetBrightness', value=150))['ok'] and s3.brightness == 100)

print('[*] live event-queue Now Playing & power updates')
s3.play_state = 'playing'
s3.service_id = 'airplay'
s3.service_name = 'AirPlay'
s3.title = 'Midnight City'
s3.artist = 'M83'
s3.album = 'Hurry Up'
s3.duration_ms = 243000
s3.push_event('player:player/data/value', s3.player_value())
s3.push_event('player:player/data/playTime', {'type': 'i64_', 'i64_': 45000})
s3.push_event('player:volume', {'type': 'i32_', 'i32_': 55})
s3.push_event('settings:/mediaPlayer/mute', {'type': 'bool_', 'bool_': True})
check('live pollQueue updates Now Playing, volume, mute',
      wait_for(lambda: (last_state() or {}).get('title') == 'Midnight City'
               and (last_state() or {}).get('artist') == 'M83'
               and (last_state() or {}).get('album') == 'Hurry Up'
               and (last_state() or {}).get('app') == 'AirPlay'
               and (last_state() or {}).get('playing') == 'playing'
               and (last_state() or {}).get('volume') == 0.55
               and (last_state() or {}).get('muted') is True
               and (last_state() or {}).get('duration') == 243
               and (last_state() or {}).get('elapsed', -1) >= 45, 5))

s3.power_target = 'networkStandby'
s3.push_event('powermanager:target', {'type': 'powerTarget', 'powerTarget': {'target': 'networkStandby', 'reason': 'idleTimer'}})
check('live pollQueue updates networkStandby -> power off',
      wait_for(lambda: (last_state() or {}).get('power') == 'off', 5))

print('[*] event queue disconnect & recovery')
subs_before = s3.subscribe_count
s3.down = True
with s3.lock:
    s3.active_queue_id = 'invalidated-by-reboot'
check('disconnect marks device unavailable',
      wait_for(lambda: (last_state() or {}).get('available') is False, 6))
s3.power_target = 'online'
s3.volume = 44
s3.down = False
check('reconnect re-subscribes via modifyQueue and restores live state',
      wait_for(lambda: s3.subscribe_count > subs_before
               and (last_state() or {}).get('available') is True
               and (last_state() or {}).get('power') == 'on'
               and (last_state() or {}).get('volume') == 0.44, 6))

print('[*] prompt shutdown on SIGTERM')
t0 = time.monotonic()
rc = p.stop()
elapsed = time.monotonic() - t0
check('plugin exits cleanly and promptly on SIGTERM', rc == 0 and elapsed < 2.5)

hub_sock.close()
hub.shutdown()
s3.srv.shutdown()

if failures:
    print(f'[-] {len(failures)} failure(s): {failures}')
    sys.exit(1)
print('[+] ALL fosi-s3 tests passed!')
