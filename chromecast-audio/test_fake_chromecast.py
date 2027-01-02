#!/usr/bin/env python3
"""chromecast-audio against a fake CASTV2 TLS server and fake Hub (127.0.0.1:18182).
Built with -DHUB_API_PORT=18182 -DINVENTORY_MS=400 -DPING_INTERVAL_MS=600
-DPONG_TIMEOUT_MS=2200 -DBACKOFF_MIN_MS=300 -DBACKOFF_MAX_MS=1200
-DREPORT_GAP_MS=200 -DHEARTBEAT_MS=3000 -DCMD_TIMEOUT_MS=1500 -DPAIR_TIMEOUT_MS=2500.
Usage: test_fake_chromecast.py <bin> <work>"""
import http.server, json, os, queue, socket, ssl, struct, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
from fake_hub import Hub, check_rules  # noqa: E402
from fake_ws import check, failures, make_cert, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
MANIFEST = os.path.join(HERE, 'manifest.json')
HUB_PORT = 18182
NS_CONN = 'urn:x-cast:com.google.cast.tp.connection'
NS_HB = 'urn:x-cast:com.google.cast.tp.heartbeat'
NS_RCV = 'urn:x-cast:com.google.cast.receiver'
NS_MEDIA = 'urn:x-cast:com.google.cast.media'
os.makedirs(WORK, exist_ok=True)


def pb_varint(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def pb_str(field_num, s):
    data = s.encode('utf-8') if isinstance(s, str) else s
    return pb_varint((field_num << 3) | 2) + pb_varint(len(data)) + data


def encode_cast(src, dst, ns, payload_obj):
    payload = payload_obj if isinstance(payload_obj, str) else json.dumps(payload_obj)
    body = (pb_varint((1 << 3) | 0) + pb_varint(0) +
            pb_str(2, src) + pb_str(3, dst) + pb_str(4, ns) +
            pb_varint((5 << 3) | 0) + pb_varint(0) +
            pb_str(6, payload))
    return struct.pack('>I', len(body)) + body


def read_varint(buf, pos):
    val = shift = 0
    while True:
        if pos >= len(buf):
            raise ValueError('truncated varint')
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7
        if shift > 63:
            raise ValueError('varint overflow')


def decode_cast(body):
    pos = 0
    msg = {}
    while pos < len(body):
        tag, pos = read_varint(body, pos)
        field, wire = tag >> 3, tag & 7
        if wire == 0:
            v, pos = read_varint(body, pos)
            msg[field] = v
        elif wire == 2:
            n, pos = read_varint(body, pos)
            msg[field] = body[pos:pos + n]
            pos += n
        else:
            raise ValueError('unsupported wire type %d' % wire)
    return {
        'version': msg[1],
        'src': msg[2].decode('utf-8'),
        'dst': msg[3].decode('utf-8'),
        'ns': msg[4].decode('utf-8'),
        'payload_type': msg[5],
        'payload': json.loads(msg[6].decode('utf-8')) if 6 in msg else None,
    }


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


class FakeCast:
    def __init__(self, work):
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(*make_cert(work, 'cast'))
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.srv.listen(8)
        self.port = self.srv.getsockname()[1]

        self.lock = threading.Lock()
        self.conns = []
        self.conn_count = 0
        self.commands = queue.Queue()
        self.all_cmds = []
        self.pings_rx = 0
        self.pongs_rx = 0
        self.media_connected = False
        self.answer_ping = True

        # Device state
        self.vol = 0.25
        self.muted = False
        self.standby = False
        self.app_active = True
        self.app_name = 'Spotify'
        self.session_id = 'sess-1'
        self.transport_id = 'trans-1'
        self.media_session_id = 42
        self.player_state = 'PLAYING'
        self.current_time = 30.0
        self.duration = 180.0
        self.title = 'Blue in Green'
        self.artist = 'Miles Davis'
        self.album = 'Kind of Blue'
        self.closed = False
        self.fail_next_req = False

        threading.Thread(target=self._accept, daemon=True).start()

    def close(self):
        self.closed = True
        try:
            self.srv.close()
        except OSError:
            pass
        self.drop_all()

    def drop_all(self):
        with self.lock:
            conns = list(self.conns)
            self.conns.clear()
        for c in conns:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                c.close()
            except OSError:
                pass

    def send_raw(self, data):
        with self.lock:
            conns = list(self.conns)
        for c in conns:
            try:
                c.sendall(data)
            except OSError:
                pass

    def send_cast(self, src, dst, ns, obj):
        self.send_raw(encode_cast(src, dst, ns, obj))

    def _receiver_status(self, req_id=None):
        apps = []
        if self.app_active:
            apps.append({
                'appId': 'CC1AD845',
                'displayName': self.app_name,
                'sessionId': self.session_id,
                'transportId': self.transport_id,
                'statusText': 'Casting',
                'namespaces': [{'name': NS_MEDIA}],
            })
        msg = {
            'type': 'RECEIVER_STATUS',
            'status': {
                'applications': apps,
                'isActiveInput': self.app_active,
                'isStandBy': self.standby,
                'volume': {
                    'controlType': 'attenuation',
                    'level': round(self.vol, 2),
                    'muted': self.muted,
                    'stepInterval': 0.05,
                },
            },
        }
        if req_id is not None:
            msg['requestId'] = req_id
        return msg

    def _media_status(self, req_id=None):
        items = []
        if self.app_active and self.media_session_id is not None:
            items.append({
                'mediaSessionId': self.media_session_id,
                'playerState': self.player_state,
                'currentTime': round(self.current_time, 2),
                'media': {
                    'contentId': 'track-1',
                    'duration': self.duration,
                    'metadata': {
                        'metadataType': 3,
                        'title': self.title,
                        'artist': self.artist,
                        'albumName': self.album,
                    },
                },
            })
        msg = {'type': 'MEDIA_STATUS', 'status': items}
        if req_id is not None:
            msg['requestId'] = req_id
        return msg

    def _accept(self):
        while not self.closed:
            try:
                raw, _ = self.srv.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(raw,), daemon=True).start()

    def _serve(self, raw):
        sock = None
        try:
            sock = self.ctx.wrap_socket(raw, server_side=True)
            with self.lock:
                self.conns.append(sock)
                self.conn_count += 1
            while not self.closed:
                hdr = recv_exact(sock, 4)
                if not hdr:
                    break
                flen = struct.unpack('>I', hdr)[0]
                body = recv_exact(sock, flen)
                if not body:
                    break
                m = decode_cast(body)
                ns, p = m['ns'], m['payload']
                ptype = p.get('type')
                rid = p.get('requestId')

                if ns == NS_HB:
                    if ptype == 'PING':
                        self.pings_rx += 1
                        if self.answer_ping:
                            sock.sendall(encode_cast('receiver-0', m['src'], NS_HB, {'type': 'PONG'}))
                    elif ptype == 'PONG':
                        self.pongs_rx += 1
                elif ns == NS_CONN:
                    if ptype == 'CONNECT' and m['dst'] == self.transport_id:
                        self.media_connected = True
                elif ns == NS_RCV:
                    if ptype == 'GET_STATUS':
                        sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV, self._receiver_status(rid)))
                    elif ptype == 'SET_VOLUME':
                        self.all_cmds.append(('SET_VOLUME', p))
                        self.commands.put(('SET_VOLUME', p))
                        if self.fail_next_req:
                            self.fail_next_req = False
                            sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV,
                                                     {'type': 'INVALID_REQUEST', 'requestId': rid, 'reason': 'DENIED'}))
                        else:
                            v = p.get('volume', {})
                            if 'level' in v:
                                self.vol = max(0.0, min(1.0, float(v['level'])))
                            if 'muted' in v:
                                self.muted = bool(v['muted'])
                            sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV, self._receiver_status(rid)))
                    elif ptype == 'STOP':
                        self.all_cmds.append(('STOP_APP', p))
                        self.commands.put(('STOP_APP', p))
                        self.app_active = False
                        self.standby = True
                        self.media_connected = False
                        sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV, self._receiver_status(rid)))
                elif ns == NS_MEDIA:
                    if ptype == 'GET_STATUS':
                        sock.sendall(encode_cast(m['dst'], m['src'], NS_MEDIA, self._media_status(rid)))
                    elif ptype in ('PLAY', 'PAUSE', 'STOP', 'SEEK', 'QUEUE_NEXT', 'QUEUE_PREV'):
                        self.all_cmds.append((ptype, p))
                        self.commands.put((ptype, p))
                        if ptype == 'PLAY':
                            self.player_state = 'PLAYING'
                        elif ptype == 'PAUSE':
                            self.player_state = 'PAUSED'
                        elif ptype == 'STOP':
                            self.player_state = 'IDLE'
                        elif ptype == 'SEEK':
                            self.current_time = float(p.get('currentTime', self.current_time))
                        elif ptype == 'QUEUE_NEXT':
                            self.title = 'So What'
                            self.current_time = 0.0
                        elif ptype == 'QUEUE_PREV':
                            self.title = 'Freddie Freeloader'
                            self.current_time = 0.0
                        sock.sendall(encode_cast(m['dst'], m['src'], NS_MEDIA, self._media_status(rid)))
        except (OSError, ssl.SSLError, ValueError, KeyError):
            pass
        finally:
            if sock:
                with self.lock:
                    if sock in self.conns:
                        self.conns.remove(sock)
                try:
                    sock.close()
                except OSError:
                    pass

    def seen(self, timeout):
        try:
            return self.commands.get(timeout=timeout)
        except queue.Empty:
            return None


cast = FakeCast(WORK)

print('[*] check_rules')
check_rules(
    BIN, os.path.join(WORK, 'rules'), MANIFEST,
    {'host': '127.0.0.1', 'port': cast.port, 'volume_step': 5, 'seek_step': 10, 'max_volume': 100},
    key='Play', seen=cast.seen, once='MuteOn', hold='VolumeUp',
)

# Reset state for feature & hub tests
cast.vol = 0.25
cast.muted = False
cast.standby = False
cast.app_active = True
cast.player_state = 'PLAYING'
cast.current_time = 30.0
cast.duration = 180.0
cast.title = 'Blue in Green'
cast.artist = 'Miles Davis'
cast.album = 'Kind of Blue'
cast.all_cmds.clear()

MEDIA_CAP = [True]
DEV_LIST = []


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status':
            caps = ['device_state'] + (['device_state_media'] if MEDIA_CAP[0] else [])
            body = json.dumps({'ok': True, 'version': '4.2.0', 'capabilities': caps}).encode()
        else:
            body = json.dumps({'devices': list(DEV_LIST)}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


hub_http = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi)
threading.Thread(target=hub_http.serve_forever, daemon=True).start()

cfg = {'host': '127.0.0.1', 'port': cast.port, 'volume_step': 5, 'seek_step': 10, 'max_volume': 60}
DEV_LIST[:] = [{'id': '10', 'name': 'Desk Audio', 'plugin': 'chromecast-audio', 'stateSource': 'plugin', 'config': cfg}]

hub = Hub(BIN, os.path.join(WORK, 'main'), MANIFEST, cfg)


def last_state(dev_id='10'):
    while hub.read():
        pass
    for a in reversed(hub.answers):
        if 'states' in a:
            for s in a['states']:
                if s['device'] == dev_id:
                    return s
    return None


def wait_state(pred, timeout=5.0, dev_id='10'):
    return wait_for(lambda: (s := last_state(dev_id)) and pred(s) and s, timeout)


try:
    print('[*] pairing check')
    if os.path.exists(hub.status_path):
        os.unlink(hub.status_path)
    hub.send('pair', 'start_pair', host='127.0.0.1', port=cast.port)
    st = hub.status(6)
    check('pairing succeeds against fake Cast', st and st['ok'] is True and st['stage'] == 'done' and 'Spotify' in st['message'])
    os.unlink(hub.status_path)
    hub.send('pair', 'start_pair', host='127.0.0.1', port=9, config={})
    st = hub.status(6)
    check('pairing fails on closed port', st and st['ok'] is False and st['stage'] == 'error')
    os.unlink(hub.status_path)
    hub.send('pair', 'start_pair', host='', config={})
    st = hub.status(4)
    check('pairing fails on missing host', st and st['ok'] is False)

    print('[*] initial state + media metadata + heartbeat')
    s = wait_state(lambda x: x.get('available') and x.get('title') == 'Blue in Green', 6)
    check('reports receiver state and power', s and s['available'] and s['power'] == 'on' and s['app'] == 'Spotify')
    check('reports volume 0.25 and unmuted', s and s['volume'] == 0.25 and s['muted'] is False)
    check('reports media metadata', s and s['playing'] == 'playing' and s['title'] == 'Blue in Green'
          and s['artist'] == 'Miles Davis' and s['album'] == 'Kind of Blue' and s['duration'] == 180
          and 29 <= s['elapsed'] <= 36)

    # Heartbeat both ways
    check('plugin sends PING and server answers', wait_for(lambda: cast.pings_rx >= 1, 3))
    pongs_before = cast.pongs_rx
    cast.send_cast('receiver-0', 'sender-0', NS_HB, {'type': 'PING'})
    check('plugin replies PONG to incoming PING', wait_for(lambda: cast.pongs_rx > pongs_before, 3))

    print('[*] malformed protobuf & unknown fields')
    # Unknown field 99 (varint) + field 100 (len-delimited) in a valid CastMessage
    valid_with_unknown = (
        pb_varint((1 << 3) | 0) + pb_varint(0) +
        pb_str(2, 'receiver-0') + pb_str(3, 'sender-0') + pb_str(4, NS_HB) +
        pb_varint((5 << 3) | 0) + pb_varint(0) +
        pb_varint((99 << 3) | 0) + pb_varint(123456) +
        pb_str(100, b'\xde\xad\xbe\xef') +
        pb_str(6, json.dumps({'type': 'PING'}))
    )
    pongs_before = cast.pongs_rx
    cast.send_raw(struct.pack('>I', len(valid_with_unknown)) + valid_with_unknown)
    check('unknown protobuf fields skipped cleanly', wait_for(lambda: cast.pongs_rx > pongs_before, 3))

    # Malformed bodies with valid length headers must be ignored without dropping connection
    conns_before = cast.conn_count
    for bad in [
        b'\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff',  # overflow varint
        b'\x00\x00',                                         # field 0 invalid
        b'\x0b\x01\x02',                                     # deprecated group wire type 3
        pb_str(2, 'receiver-0') + b'\x1a\xff\x01abc',        # truncated string length
        pb_varint((1 << 3) | 0) + pb_varint(9),              # wrong protocol_version
    ]:
        cast.send_raw(struct.pack('>I', len(bad)) + bad)
    time.sleep(0.3)
    check('malformed protobuf frames ignored without reconnect', cast.conn_count == conns_before)
    check('still responsive after malformed frames', hub.reply(hub.send('Pause', device_id='10'))['ok'] is True)
    check('Pause updated state', wait_state(lambda x: x.get('playing') == 'paused', 3))

    print('[*] volume, by delta, max_volume, mute')
    r = hub.reply(hub.send('VolumeUp', device_id='10'))
    check('VolumeUp steps +5%', r and r['ok'] and abs(cast.vol - 0.30) < 0.005)
    r = hub.reply(hub.send('VolumeDown', device_id='10'))
    check('VolumeDown steps -5%', r and r['ok'] and abs(cast.vol - 0.25) < 0.005)
    r = hub.reply(hub.send('SetVolume', device_id='10', value=40))
    check('SetVolume absolute', r and r['ok'] and abs(cast.vol - 0.40) < 0.005)
    r = hub.reply(hub.send('SetVolume', device_id='10', by=10))
    check('SetVolume positive by delta', r and r['ok'] and abs(cast.vol - 0.50) < 0.005)
    r = hub.reply(hub.send('SetVolume', device_id='10', by=-15))
    check('SetVolume negative by delta', r and r['ok'] and abs(cast.vol - 0.35) < 0.005)
    r = hub.reply(hub.send('SetVolume', device_id='10', value=95))
    check('SetVolume capped at max_volume (60)', r and r['ok'] and abs(cast.vol - 0.60) < 0.005)
    r = hub.reply(hub.send('MuteOn', device_id='10'))
    check('MuteOn', r and r['ok'] and cast.muted is True)
    r = hub.reply(hub.send('MuteToggle', device_id='10'))
    check('MuteToggle unmutes', r and r['ok'] and cast.muted is False)
    r = hub.reply(hub.send('MuteOff', device_id='10'))
    check('MuteOff', r and r['ok'] and cast.muted is False)

    # SetVolume error handling
    cast.fail_next_req = True
    r = hub.reply(hub.send('SetVolume', device_id='10', value=20))
    check('INVALID_REQUEST propagates ok: false', r and r['ok'] is False and 'DENIED' in r.get('reason', ''))

    print('[*] media playback, queue, seek')
    r = hub.reply(hub.send('PlayPause', device_id='10'))
    check('PlayPause resumes when paused', r and r['ok'] and cast.player_state == 'PLAYING')
    r = hub.reply(hub.send('PlayPause', device_id='10'))
    check('PlayPause pauses when playing', r and r['ok'] and cast.player_state == 'PAUSED')
    r = hub.reply(hub.send('Play', device_id='10'))
    check('Play', r and r['ok'] and cast.player_state == 'PLAYING')
    cast.current_time = 175.0
    cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status())
    wait_state(lambda x: x.get('elapsed', 0) >= 174, 3)
    r = hub.reply(hub.send('SeekForward', device_id='10'))
    check('SeekForward clamps to duration', r and r['ok'] and abs(cast.current_time - 180.0) < 0.1)
    r = hub.reply(hub.send('FastForward', device_id='10'))
    check('FastForward stays clamped at duration', r and r['ok'] and abs(cast.current_time - 180.0) < 0.1)
    cast.current_time = 5.0
    cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status())
    wait_state(lambda x: x.get('elapsed', 99) <= 8, 3)
    r = hub.reply(hub.send('SeekBack', device_id='10'))
    check('SeekBack clamps to 0', r and r['ok'] and cast.current_time == 0.0)
    r = hub.reply(hub.send('Rewind', device_id='10'))
    check('Rewind stays clamped at 0', r and r['ok'] and cast.current_time == 0.0)
    r = hub.reply(hub.send('Next', device_id='10'))
    check('Next sends QUEUE_NEXT and updates title', r and r['ok'] and wait_state(lambda x: x.get('title') == 'So What', 3))
    r = hub.reply(hub.send('Previous', device_id='10'))
    check('Previous sends QUEUE_PREV', r and r['ok'] and cast.title == 'Freddie Freeloader')
    r = hub.reply(hub.send('Stop', device_id='10'))
    check('Stop sends media STOP', r and r['ok'] and cast.player_state == 'IDLE')

    print('[*] StopApp / PowerOff & no active media session')
    r = hub.reply(hub.send('StopApp', device_id='10'))
    check('StopApp stops active app', r and r['ok'] and not cast.app_active)
    check('state reflects standby/off and empty app', wait_state(lambda x: x.get('power') == 'off' and x.get('app') is None, 3))
    r = hub.reply(hub.send('Play', device_id='10'))
    check('Play with no active media fails gracefully', r and r['ok'] is False and 'no active media' in r.get('reason', ''))
    r = hub.reply(hub.send('PowerOff', device_id='10'))
    check('PowerOff when already stopped is ok: true', r and r['ok'] is True)

    # Restore app for disconnect/reconnect test
    cast.app_active = True
    cast.standby = False
    cast.player_state = 'PLAYING'
    cast.title = 'Autumn Leaves'
    cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
    check('re-connects media transport on app launch', wait_state(lambda x: x.get('title') == 'Autumn Leaves', 4))

    print('[*] disconnect & reconnect')
    c0 = cast.conn_count
    cast.drop_all()
    check('reports unavailable on drop', wait_state(lambda x: x.get('available') is False, 3))
    check('reconnects automatically with backoff', wait_for(lambda: cast.conn_count > c0, 4))
    check('reports available again after reconnect', wait_state(lambda x: x.get('available') is True and x.get('title') == 'Autumn Leaves', 4))

    print('[*] config_changed event')
    DEV_LIST[:] = []
    hub.event('config_changed', {'files': ['devices']})
    check('config_changed reloads inventory', wait_for(lambda: hub.logged('reporting the state of 0 device(s)'), 3))
finally:
    hub.stop()

print('[*] Hub without device_state_media capability')
MEDIA_CAP[0] = False
DEV_LIST[:] = [{'id': '10', 'name': 'Desk Audio', 'plugin': 'chromecast-audio', 'stateSource': 'plugin', 'config': cfg}]
hub2 = Hub(BIN, os.path.join(WORK, 'nomedia'), MANIFEST, cfg)
try:
    def last_state2():
        while hub2.read():
            pass
        for a in reversed(hub2.answers):
            if 'states' in a:
                for s in a['states']:
                    if s['device'] == '10':
                        return s
        return None
    s2 = wait_for(lambda: (st := last_state2()) and st.get('available') and st, 5)
    check('reports state without media fields', s2 and s2['available'] and 'title' not in s2 and 'elapsed' not in s2)
finally:
    hub2.stop()

cast.close()
hub_http.shutdown()

if failures:
    print('[-] %d failed: %s' % (len(failures), ', '.join(failures)))
    sys.exit(1)
print('[+] chromecast-audio: all passed')
