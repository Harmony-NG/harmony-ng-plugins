#!/usr/bin/env python3
"""chromecast-audio against a fake CASTV2 TLS server and fake Hub (127.0.0.1:18182).
Built with -DHUB_API_PORT=18182 -DINVENTORY_MS=400 -DPING_INTERVAL_MS=600
-DPONG_TIMEOUT_MS=2200 -DBACKOFF_MIN_MS=300 -DBACKOFF_MAX_MS=1200
-DREPORT_GAP_MS=200 -DHEARTBEAT_MS=3000 -DCMD_TIMEOUT_MS=1500 -DPAIR_TIMEOUT_MS=2500.
Usage: test_fake_chromecast.py <bin> <work>"""
import http.server, json, os, queue, shutil, socket, ssl, struct, sys, tempfile, threading, time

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


def save_log(tmp_dir):
    src = os.path.join(tmp_dir, 'plugin.log')
    if os.path.exists(src):
        try:
            shutil.copyfile(src, os.path.join(WORK, 'plugin.log'))
        except OSError:
            pass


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


def peek_client_hello_sid_len(raw):
    """Peek TLS ClientHello session_id_len before wrap_socket (None if unreadable)."""
    try:
        raw.settimeout(1.0)
        data = raw.recv(256, socket.MSG_PEEK)
        # TLS record (5B) + handshake header (4B) + client_version (2B) + random (32B) = 43B
        if len(data) >= 44 and data[0] == 0x16 and data[5] == 0x01:
            return data[43]
    except OSError:
        pass
    finally:
        try:
            raw.settimeout(None)
        except OSError:
            pass
    return None


class SilentHangServer:
    """Accepts TCP connections and holds them silent (never finishes TLS)."""
    def __init__(self):
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.srv.listen(8)
        self.port = self.srv.getsockname()[1]
        self.closed = False
        self.conns = []
        self.lock = threading.Lock()
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while not self.closed:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            with self.lock:
                self.conns.append(c)

    def drop_all(self):
        with self.lock:
            conns = list(self.conns)
            self.conns.clear()
        for c in conns:
            try:
                c.close()
            except OSError:
                pass

    def close(self):
        self.closed = True
        try:
            self.srv.close()
        except OSError:
            pass
        self.drop_all()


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
        self.hello_sid_lens = []
        self.commands = queue.Queue()
        self.all_cmds = []
        self.conn_events = []
        self.pings_rx = 0
        self.pongs_rx = 0
        self.media_connected = False
        self.answer_ping = True
        self.drop_in_tls = False
        self.hold_set_volume_reply = False
        self.held_vol_rid = None
        self.hold_seek_reply = False
        self.hold_media_status_for = set()
        self.held_media_status_msgs = []
        self.omit_volume_level = False
        self.is_idle_screen = False
        self.omit_namespaces = False
        self.omit_current_time = False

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
            app = {
                'appId': 'CC1AD845',
                'displayName': self.app_name,
                'sessionId': self.session_id,
                'transportId': self.transport_id,
                'statusText': 'Casting',
            }
            if self.is_idle_screen:
                app['isIdleScreen'] = True
            if not self.omit_namespaces:
                app['namespaces'] = [{'name': NS_MEDIA}]
            apps.append(app)
        vol = {
            'controlType': 'attenuation',
            'muted': self.muted,
            'stepInterval': 0.05,
        }
        if not self.omit_volume_level:
            vol['level'] = round(self.vol, 2)
        msg = {
            'type': 'RECEIVER_STATUS',
            'status': {
                'applications': apps,
                'isActiveInput': self.app_active,
                'isStandBy': self.standby,
                'volume': vol,
            },
        }
        if req_id is not None:
            msg['requestId'] = req_id
        return msg

    def _media_status(self, req_id=None):
        items = []
        if self.app_active and self.media_session_id is not None:
            item = {
                'mediaSessionId': self.media_session_id,
                'playerState': self.player_state,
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
            }
            if not self.omit_current_time:
                item['currentTime'] = round(self.current_time, 2)
            items.append(item)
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
            sid_len = peek_client_hello_sid_len(raw)
            with self.lock:
                self.hello_sid_lens.append(sid_len)
                drop = self.drop_in_tls
                if drop:
                    self.drop_in_tls = False
            if drop:
                # Drop raw TCP mid-TLS handshake with no TLS alert
                raw.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
                raw.close()
                return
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
                    with self.lock:
                        self.conn_events.append((ptype, m['dst']))
                    if ptype == 'CONNECT' and m['dst'] == self.transport_id:
                        self.media_connected = True
                elif ns == NS_RCV:
                    if ptype == 'GET_STATUS':
                        sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV, self._receiver_status(rid)))
                    elif ptype == 'SET_VOLUME':
                        with self.lock:
                            self.all_cmds.append(('SET_VOLUME', p))
                        self.commands.put(('SET_VOLUME', p))
                        if self.hold_set_volume_reply:
                            self.held_vol_rid = rid
                            continue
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
                        with self.lock:
                            self.all_cmds.append(('STOP_APP', p))
                        self.commands.put(('STOP_APP', p))
                        self.app_active = False
                        self.standby = True
                        self.media_connected = False
                        sock.sendall(encode_cast('receiver-0', m['src'], NS_RCV, self._receiver_status(rid)))
                elif ns == NS_MEDIA:
                    if ptype == 'GET_STATUS':
                        with self.lock:
                            if m['dst'] in self.hold_media_status_for:
                                self.held_media_status_msgs.append((sock, m['dst'], m['src'], rid))
                                continue
                        sock.sendall(encode_cast(m['dst'], m['src'], NS_MEDIA, self._media_status(rid)))
                    elif ptype in ('PLAY', 'PAUSE', 'STOP', 'SEEK', 'QUEUE_NEXT', 'QUEUE_PREV'):
                        with self.lock:
                            self.all_cmds.append((ptype, p))
                        self.commands.put((ptype, p))
                        if ptype == 'PLAY':
                            self.player_state = 'PLAYING'
                        elif ptype == 'PAUSE':
                            self.player_state = 'PAUSED'
                        elif ptype == 'STOP':
                            self.player_state = 'IDLE'
                        elif ptype == 'SEEK':
                            if self.hold_seek_reply:
                                continue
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

    def release_held_media_status(self, dst):
        with self.lock:
            self.hold_media_status_for.discard(dst)
            pending = [x for x in self.held_media_status_msgs if x[1] == dst]
            self.held_media_status_msgs = [x for x in self.held_media_status_msgs if x[1] != dst]
        for sock, d, src, rid in pending:
            try:
                sock.sendall(encode_cast(d, src, NS_MEDIA, self._media_status(rid)))
            except OSError:
                pass

    def seen(self, timeout):
        try:
            return self.commands.get(timeout=timeout)
        except queue.Empty:
            return None


cast = FakeCast(WORK)
hang = SilentHangServer()

print('[*] check_rules')
with tempfile.TemporaryDirectory(prefix='hng_cast_') as tmp_rules:
    try:
        check_rules(
            BIN, tmp_rules, MANIFEST,
            {'host': '127.0.0.1', 'port': cast.port, 'volume_step': 5, 'seek_step': 10, 'max_volume': 100},
            key='Play', seen=cast.seen, once='MuteOn', hold='VolumeUp',
        )
    except Exception:
        save_log(tmp_rules)
        raise
    if failures:
        save_log(tmp_rules)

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
cast.conn_events.clear()
cast.hello_sid_lens.clear()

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

with tempfile.TemporaryDirectory(prefix='hng_cast_') as tmp_main:
    hub = Hub(BIN, tmp_main, MANIFEST, cfg)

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
        print('[*] pairing check (incl. quoted port & non-blocking)')
        if os.path.exists(hub.status_path):
            os.unlink(hub.status_path)
        hub.send('pair', 'start_pair', host='127.0.0.1', port=cast.port)
        st = hub.status(6)
        check('pairing succeeds against fake Cast', st and st['ok'] is True and st['stage'] == 'done' and 'Spotify' in st['message'])
        os.unlink(hub.status_path)
        hub.send('pair', 'start_pair', host='127.0.0.1', port=str(cast.port), config={})
        st = hub.status(6)
        check('pairing accepts quoted port string', st and st['ok'] is True and st['stage'] == 'done'
              and st.get('config', {}).get('port') == cast.port)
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

        # Non-blocking pairing while live device stays responsive
        os.unlink(hub.status_path)
        t0 = time.monotonic()
        hub.send('pair', 'start_pair', host='127.0.0.1', port=hang.port, timeout_s=1, config={})
        r_live = hub.reply(hub.send('Pause', device_id='10'))
        dt_live = time.monotonic() - t0
        check('live command executes while pairing hangs', r_live and r_live['ok'] is True and dt_live < 0.8)
        st = hub.status(3)
        check('hanging pairing times out via timeout_s', st and st['ok'] is False and st['stage'] == 'error')
        check('Play resumes after non-blocking pair', hub.reply(hub.send('Play', device_id='10'))['ok'] is True)

        # Heartbeat both ways
        check('plugin sends PING and server answers', wait_for(lambda: cast.pings_rx >= 1, 3))
        pongs_before = cast.pongs_rx
        cast.send_cast('receiver-0', 'sender-0', NS_HB, {'type': 'PING'})
        check('plugin replies PONG to incoming PING', wait_for(lambda: cast.pongs_rx > pongs_before, 3))

        print('[*] malformed protobuf & unknown fields')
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

        conns_before = cast.conn_count
        for bad in [
            b'\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff',  # overflow varint
            b'\x00\x00',                                         # field 0 invalid
            b'\x0b\x01\x02',                                     # deprecated group wire type 3
            pb_str(2, 'receiver-0') + b'\x1a\xff\x01abc',        # truncated string length
            pb_varint((1 << 3) | 0) + pb_varint(9),              # wrong protocol_version
            pb_varint((1 << 3) | 0) + pb_varint(0) + pb_str(2, 'receiver-0') + pb_str(3, 'sender-0') +
            pb_str(4, NS_HB) + pb_varint((5 << 3) | 0) + pb_varint(0) + pb_varint((7 << 3) | 0) + pb_varint(1) +
            pb_str(6, json.dumps({'type': 'PING'})),             # wrong wire type for field 7
        ]:
            cast.send_raw(struct.pack('>I', len(bad)) + bad)
        time.sleep(0.3)
        check('malformed protobuf frames ignored without reconnect', cast.conn_count == conns_before)
        check('still responsive after malformed frames', hub.reply(hub.send('Pause', device_id='10'))['ok'] is True)
        check('Pause updated state', wait_state(lambda x: x.get('playing') == 'paused', 3))

        print('[*] volume, by delta, max_volume, mute, custom port omitted')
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
        # Hardened JSON: malformed "by" ignored (falls back to value=22)
        r = hub.reply(hub.send('SetVolume', device_id='10', value=22, by='10abc'))
        check('malformed by delta rejected', r and r['ok'] and abs(cast.vol - 0.22) < 0.005)
        r = hub.reply(hub.send('SetVolume', device_id='10', value=25, by='0x10'))
        check('hex by delta rejected', r and r['ok'] and abs(cast.vol - 0.25) < 0.005)
        r = hub.reply(hub.send('MuteOn', device_id='10'))
        check('MuteOn', r and r['ok'] and cast.muted is True)
        # Custom-port command omitting "port" keeps custom port
        r = hub.reply(hub.send('MuteOff', device_id='10', config={'host': '127.0.0.1'}))
        check('command omitting port preserves custom port', r and r['ok'] and cast.muted is False)
        r = hub.reply(hub.send('MuteToggle', device_id='10'))
        check('MuteToggle mutes', r and r['ok'] and cast.muted is True)
        r = hub.reply(hub.send('MuteOff', device_id='10'))
        check('MuteOff', r and r['ok'] and cast.muted is False)

        # requestId > UINT32_MAX must not resolve pending request 1..N
        cast.hold_set_volume_reply = True
        cast.held_vol_rid = None
        rid_msg = hub.send('SetVolume', device_id='10', value=33)
        check('held SetVolume arrived', wait_for(lambda: cast.held_vol_rid is not None, 2))
        bogus_rid = (1 << 32) + cast.held_vol_rid
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status(bogus_rid))
        time.sleep(0.25)
        while hub.read():
            pass
        premature = any(a.get('id') == rid_msg for a in hub.answers)
        check('requestId > UINT32_MAX does not resolve pending', not premature)
        cast.hold_set_volume_reply = False
        cast.vol = 0.33
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status(cast.held_vol_rid))
        r = hub.reply(rid_msg)
        check('real requestId resolves pending SetVolume', r and r['ok'] is True)

        # Interleaved req_id == 0 unsolicited status during VolumeUp repeats
        cast.vol = 0.25
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status(0))
        wait_state(lambda x: x.get('volume') == 0.25, 3)
        with cast.lock:
            cast.all_cmds.clear()
        cast.hold_set_volume_reply = True
        hub.send('VolumeUp', 'press', device_id='10')
        time.sleep(0.08)
        # Unsolicited stale status with req_id == 0 while 0.30 is in flight (<500ms)
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status(0))
        time.sleep(0.08)
        hub.send('VolumeUp', 'repeat', device_id='10')
        time.sleep(0.15)
        cast.hold_set_volume_reply = False
        with cast.lock:
            vol_levels = [p['volume']['level'] for t, p in cast.all_cmds if t == 'SET_VOLUME' and 'level' in p.get('volume', {})]
        check('unsolicited req_id=0 does not wipe vol_target during repeat',
              len(vol_levels) >= 2 and abs(vol_levels[0] - 0.30) < 0.005 and abs(vol_levels[1] - 0.35) < 0.005)
        cast.vol = 0.25
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status(0))

        # SetVolume error handling
        cast.fail_next_req = True
        r = hub.reply(hub.send('SetVolume', device_id='10', value=20))
        check('INVALID_REQUEST propagates ok: false', r and r['ok'] is False and 'DENIED' in r.get('reason', ''))

        print('[*] media playback, queue, seek, missing currentTime, sparse updates, huge numbers')
        r = hub.reply(hub.send('PlayPause', device_id='10'))
        check('PlayPause resumes when paused', r and r['ok'] and cast.player_state == 'PLAYING')
        r = hub.reply(hub.send('PlayPause', device_id='10'))
        check('PlayPause pauses when playing', r and r['ok'] and cast.player_state == 'PAUSED')
        r = hub.reply(hub.send('Play', device_id='10'))
        check('Play', r and r['ok'] and cast.player_state == 'PLAYING')

        # Interleaved req_id == 0 MEDIA_STATUS during SeekForward repeat
        cast.current_time = 50.0
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status())
        wait_state(lambda x: 49 <= x.get('elapsed', -1) <= 55, 3)
        with cast.lock:
            cast.all_cmds.clear()
        cast.hold_seek_reply = True
        hub.send('SeekForward', 'press', device_id='10')
        time.sleep(0.08)
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status(0))
        time.sleep(0.08)
        hub.send('SeekForward', 'repeat', device_id='10')
        time.sleep(0.15)
        cast.hold_seek_reply = False
        with cast.lock:
            seeks = [p['currentTime'] for t, p in cast.all_cmds if t == 'SEEK']
        check('unsolicited req_id=0 does not wipe seek_target during repeat',
              len(seeks) >= 2 and abs(seeks[0] - 60.0) < 2.0 and abs(seeks[1] - 70.0) < 2.0)
        # Acknowledge the held seek target so seek_target clears before the clamp test
        cast.current_time = seeks[-1] if seeks else 70.0
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status(0))
        time.sleep(0.55)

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

        # Seek* with missing currentTime
        cast.omit_current_time = True
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status())
        wait_state(lambda x: x.get('elapsed') is None, 3)
        r = hub.reply(hub.send('SeekForward', device_id='10'))
        check('SeekForward with missing currentTime returns position unknown',
              r and r['ok'] is False and 'position unknown' in r.get('reason', ''))
        cast.omit_current_time = False

        # Sparse MEDIA_STATUS preserves metadata & whitespace artist falls back to albumArtist
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, {
            'type': 'MEDIA_STATUS',
            'status': [{
                'mediaSessionId': 42,
                'playerState': 'PLAYING',
                'currentTime': 12.0,
                'media': {
                    'duration': 200.0,
                    'metadata': {'title': 'Nardis', 'artist': '   ', 'albumArtist': 'Bill Evans Trio', 'albumName': 'Explorations'},
                },
            }],
        })
        check('whitespace artist falls back to albumArtist', wait_state(lambda x: x.get('title') == 'Nardis' and x.get('artist') == 'Bill Evans Trio', 3))
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, {
            'type': 'MEDIA_STATUS',
            'status': [{'mediaSessionId': 42, 'playerState': 'PAUSED', 'currentTime': 15.0, 'media': {'duration': 205.0}}],
        })
        check('sparse MEDIA_STATUS with media but no metadata preserves text',
              wait_state(lambda x: x.get('playing') == 'paused' and x.get('title') == 'Nardis' and x.get('duration') == 205, 3))

        # elapsed / duration > INT32_MAX rejected safely without UBSan overflow
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, {
            'type': 'MEDIA_STATUS',
            'status': [{
                'mediaSessionId': 42,
                'playerState': 'PLAYING',
                'currentTime': 3000000000.0,
                'media': {'duration': 4000000000.0, 'metadata': {'title': 'Huge Track'}},
            }],
        })
        check('elapsed/duration > INT32_MAX rejected safely',
              wait_state(lambda x: x.get('title') == 'Huge Track' and x.get('elapsed') is None and x.get('duration') is None, 3))

        # Restore normal metadata for queue tests
        cast.current_time = 10.0
        cast.duration = 180.0
        cast.title = 'Blue in Green'
        cast.artist = 'Miles Davis'
        cast.send_cast(cast.transport_id, 'sender-0', NS_MEDIA, cast._media_status())
        wait_state(lambda x: x.get('title') == 'Blue in Green', 3)
        r = hub.reply(hub.send('Next', device_id='10'))
        check('Next sends QUEUE_NEXT and updates title', r and r['ok'] and wait_state(lambda x: x.get('title') == 'So What', 3))
        r = hub.reply(hub.send('Previous', device_id='10'))
        check('Previous sends QUEUE_PREV', r and r['ok'] and cast.title == 'Freddie Freeloader')
        r = hub.reply(hub.send('Stop', device_id='10'))
        check('Stop sends media STOP', r and r['ok'] and cast.player_state == 'IDLE')

        print('[*] app switch trans-1 -> trans-2 + FIFO order around !media_ready')
        with cast.lock:
            cast.conn_events.clear()
        cast.session_id = 'sess-2'
        cast.transport_id = 'trans-2'
        cast.app_name = 'YouTube Music'
        cast.title = 'New Track'
        cast.player_state = 'PLAYING'
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        check('sends CLOSE to old transportId trans-1',
              wait_for(lambda: ('CLOSE', 'trans-1') in cast.conn_events, 3))
        check('connects to trans-2 and reports New Track',
              wait_state(lambda x: x.get('app') == 'YouTube Music' and x.get('title') == 'New Track', 3))
        # Stale MEDIA_STATUS from trans-1 must be rejected
        cast.send_cast('trans-1', 'sender-0', NS_MEDIA, {
            'type': 'MEDIA_STATUS',
            'status': [{'mediaSessionId': 99, 'playerState': 'PLAYING', 'currentTime': 1.0, 'media': {'metadata': {'title': 'Stale Track'}}}],
        })
        time.sleep(0.35)
        s_stale = last_state()
        check('stale MEDIA_STATUS from old transportId rejected', s_stale and s_stale.get('title') == 'New Track')

        # FIFO ordering: non-media command must NOT overtake queued media command waiting on !media_ready
        with cast.lock:
            cast.hold_media_status_for.add('trans-3')
            cast.all_cmds.clear()
        cast.session_id = 'sess-3'
        cast.transport_id = 'trans-3'
        cast.app_name = 'DelayedApp'
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        check('plugin sent CONNECT to trans-3', wait_for(lambda: ('CONNECT', 'trans-3') in cast.conn_events, 3))
        play_msg = hub.send('Play', device_id='10')
        time.sleep(0.05)
        mute_msg = hub.send('MuteOn', device_id='10')
        time.sleep(0.2)
        with cast.lock:
            early_cmds = list(cast.all_cmds)
        check('non-media command did not overtake blocked media command', len(early_cmds) == 0)
        cast.release_held_media_status('trans-3')
        r1 = hub.reply(play_msg)
        r2 = hub.reply(mute_msg)
        with cast.lock:
            order = [t for t, _ in cast.all_cmds]
        check('FIFO order preserved (PLAY before SET_VOLUME)', r1 and r1['ok'] and r2 and r2['ok']
              and len(order) >= 2 and order[0] == 'PLAY' and order[1] == 'SET_VOLUME')
        hub.reply(hub.send('MuteOff', device_id='10'))

        print('[*] isIdleScreen: true (Backdrop) & omitted namespaces')
        with cast.lock:
            cast.conn_events.clear()
        cast.is_idle_screen = True
        cast.transport_id = 'bg-trans'
        cast.app_name = 'Backdrop'
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        check('isIdleScreen reported as no active app', wait_state(lambda x: x.get('app') is None, 3))
        time.sleep(0.2)
        check('does not CONNECT media transport for isIdleScreen', ('CONNECT', 'bg-trans') not in cast.conn_events)
        r = hub.reply(hub.send('Play', device_id='10'))
        check('Play during isIdleScreen fails with no active media', r and r['ok'] is False and 'no active media' in r.get('reason', ''))
        cast.is_idle_screen = False

        # App omitting namespaces that never answers media GET_STATUS
        cast.omit_namespaces = True
        cast.transport_id = 'nsless-trans'
        cast.app_name = 'NoNsApp'
        with cast.lock:
            cast.hold_media_status_for.add('nsless-trans')
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        wait_state(lambda x: x.get('app') == 'NoNsApp', 3)
        r = hub.reply(hub.send('Play', device_id='10'))
        check('omitted namespaces without media response fails promptly',
              r and r['ok'] is False and 'no active media' in r.get('reason', ''))
        cast.omit_namespaces = False
        cast.hold_media_status_for.clear()
        cast.held_media_status_msgs.clear()

        print('[*] StopApp / PowerOff & no active media session')
        cast.transport_id = 'trans-3'
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        wait_state(lambda x: x.get('app') == 'NoNsApp', 3)
        r = hub.reply(hub.send('StopApp', device_id='10'))
        check('StopApp stops active app', r and r['ok'] and not cast.app_active)
        check('state reflects standby/off and empty app', wait_state(lambda x: x.get('power') == 'off' and x.get('app') is None, 3))
        r = hub.reply(hub.send('Play', device_id='10'))
        check('Play with no active media fails gracefully', r and r['ok'] is False and 'no active media' in r.get('reason', ''))
        r = hub.reply(hub.send('PowerOff', device_id='10'))
        check('PowerOff when already stopped is ok: true', r and r['ok'] is True)

        # Restore app for disconnect/reconnect & TLS session tests
        cast.app_active = True
        cast.standby = False
        cast.player_state = 'PLAYING'
        cast.title = 'Autumn Leaves'
        cast.send_cast('receiver-0', 'sender-0', NS_RCV, cast._receiver_status())
        check('re-connects media transport on app launch', wait_state(lambda x: x.get('title') == 'Autumn Leaves', 4))

        print('[*] disconnect, reconnect, and TLS session cleared on CS_TLS drop')
        c0 = cast.conn_count
        h0 = len(cast.hello_sid_lens)
        cast.drop_all()
        check('reports unavailable on drop', wait_state(lambda x: x.get('available') is False, 3))
        check('reconnects automatically with backoff', wait_for(lambda: cast.conn_count > c0, 4))
        check('reports available again after reconnect', wait_state(lambda x: x.get('available') is True and x.get('title') == 'Autumn Leaves', 4))
        with cast.lock:
            resume_len = cast.hello_sid_lens[h0] if len(cast.hello_sid_lens) > h0 else -1
        check('BearSSL sends session_id on normal reconnect', resume_len is not None and resume_len > 0)

        # Now drop mid-handshake (CS_TLS) without TLS alert and verify next ClientHello clears session_id
        with cast.lock:
            h1 = len(cast.hello_sid_lens)
            cast.drop_in_tls = True
        cast.drop_all()
        check('saw mid-TLS drop and subsequent reconnect',
              wait_for(lambda: len(cast.hello_sid_lens) >= h1 + 2, 5))
        with cast.lock:
            after_tls_drop_sid = cast.hello_sid_lens[h1 + 1]
        check('d->sess cleared after non-alert TCP drop during CS_TLS', after_tls_drop_sid == 0)
        check('recovers available after mid-TLS drop', wait_state(lambda x: x.get('available') is True, 4))

        print('[*] SetVolume by with unknown volume & command during CS_BACKOFF')
        cast.omit_volume_level = True
        DEV_LIST.append({'id': '20', 'name': 'NoVol', 'plugin': 'chromecast-audio', 'stateSource': 'plugin',
                         'config': {'host': '127.0.0.1', 'port': cast.port}})
        hub.event('config_changed', {'files': ['devices']})
        wait_state(lambda x: x.get('available') is True, 4, dev_id='20')
        r = hub.reply(hub.send('SetVolume', device_id='20', by=5, config={'host': '127.0.0.1', 'port': cast.port}))
        check('SetVolume by with unknown volume fails', r and r['ok'] is False and 'volume unknown' in r.get('reason', ''))
        cast.omit_volume_level = False

        # Command during CS_TLS and CS_BACKOFF expires cleanly before Hub's 5s timeout
        t0 = time.monotonic()
        r_b1 = hub.reply(hub.send('Pause', device_id='99', config={'host': '127.0.0.1', 'port': hang.port}))
        t1 = time.monotonic()
        check('first command in CS_TLS expires cleanly before 5s', r_b1 and r_b1['ok'] is False and (t1 - t0) < 4.0)
        hang.drop_all()
        time.sleep(0.1)
        t2 = time.monotonic()
        r_b2 = hub.reply(hub.send('Pause', device_id='99', config={'host': '127.0.0.1', 'port': hang.port}))
        t3 = time.monotonic()
        check('command during CS_BACKOFF expires cleanly before 5s', r_b2 and r_b2['ok'] is False and (t3 - t2) < 4.0)

        print('[*] config_changed event & socket closure on removal')
        DEV_LIST[:] = []
        hub.event('config_changed', {'files': ['devices']})
        check('config_changed reloads inventory', wait_for(lambda: hub.logged('reporting the state of 0 device(s)'), 3))
        check('removed devices close their sockets', wait_for(lambda: len(cast.conns) == 0, 3))
    finally:
        if failures:
            save_log(tmp_main)
        hub.stop()

print('[*] Hub without device_state_media capability')
MEDIA_CAP[0] = False
DEV_LIST[:] = [{'id': '10', 'name': 'Desk Audio', 'plugin': 'chromecast-audio', 'stateSource': 'plugin', 'config': cfg}]
with tempfile.TemporaryDirectory(prefix='hng_cast_') as tmp_nomedia:
    hub2 = Hub(BIN, tmp_nomedia, MANIFEST, cfg)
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
        if failures:
            save_log(tmp_nomedia)
        hub2.stop()

hang.close()
cast.close()
hub_http.shutdown()

if failures:
    print('[-] %d failed: %s' % (len(failures), ', '.join(failures)))
    sys.exit(1)
print('[+] chromecast-audio: all passed')
