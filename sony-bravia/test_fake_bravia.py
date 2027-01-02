#!/usr/bin/env python3
"""sony-bravia against a fake Bravia (HTTP on 127.0.0.1:18080, X-Auth-PSK). The plugin is built
with -DBRAVIA_PORT=18080. Usage: test_fake_bravia.py <bin> <work>"""
import http.server, json, os, queue, re, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
PSK = '0000'
# IRCC codes as the published Bravia code lists (getRemoteControllerInfo answers) give them
KNOWN = {'Home': 'AAAAAQAAAAEAAABgAw==', 'Back': 'AAAAAgAAAJcAAAAjAw==', 'Up': 'AAAAAQAAAAEAAAB0Aw==',
         'Select': 'AAAAAQAAAAEAAABlAw==', 'VolumeUp': 'AAAAAQAAAAEAAAASAw==', 'Netflix': 'AAAAAgAAABoAAAB8Aw==',
         'Guide': 'AAAAAgAAAKQAAABbAw==', 'ActionMenu': 'AAAAAgAAAMQAAABLAw==', 'Blue': 'AAAAAgAAAJcAAAAkAw==',
         'TV': 'AAAAAQAAAAEAAAAkAw==', '0': 'AAAAAQAAAAEAAAAJAw==', 'Pause': 'AAAAAgAAAJcAAAAZAw=='}


class TV:
    power = 'active'
    offline = False  # answers nothing but 503
    sys_403 = False
    volume = 22
    mute = False
    uri = 'extInput:hdmi?port=2'
    program = ''
    duration = -1
    polls = 0        # getPowerStatus requests
    ircc = queue.Queue()
    rpc = queue.Queue()

    @staticmethod
    def get(q, timeout=2.0):
        try:
            return q.get(timeout=timeout)
        except queue.Empty:
            return None


class H(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0))).decode()
        if self.headers.get('X-Auth-PSK') != PSK:
            if not (TV.sys_403 and 'getPowerStatus' in body):
                self.send_response(403)
                self.end_headers()
                return
        if TV.offline:
            if 'getPowerStatus' in body:
                TV.polls += 1
            self.send_response(503)
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        out = b''
        if self.path == '/sony/IRCC':
            TV.ircc.put(re.search('<IRCCCode>(.*)</IRCCCode>', body).group(1))
        else:
            m = json.loads(body)
            if m['method'] == 'getPowerStatus':
                TV.polls += 1
                out = json.dumps({'result': [{'status': TV.power}], 'id': 1}).encode()
            elif m['method'] == 'getVolumeInformation':
                out = json.dumps({'result': [[{'target': 'speaker', 'volume': TV.volume, 'mute': TV.mute}]], 'id': 1}).encode()
            elif m['method'] == 'getPlayingContentInfo':
                item = {'uri': TV.uri, 'title': TV.program or 'HDMI 2'}
                if TV.program:
                    item['programTitle'] = TV.program
                if TV.duration >= 0:
                    item['durationSec'] = TV.duration
                out = json.dumps({'result': [item], 'id': 1}).encode()
            elif m['method'] == 'getSystemInformation':
                out = json.dumps({'result': [{'model': 'XR-65A80L', 'name': 'Living Bravia', 'macAddr': 'AA:BB:CC:DD:EE:01'}], 'id': 1}).encode()
            elif m['method'] == 'getCurrentExternalInputsStatus':
                out = json.dumps({'result': [[{'uri': 'extInput:hdmi?port=1', 'title': 'HDMI 1', 'label': 'PS5', 'connection': True}]]}).encode()
            elif m['method'] == 'getApplicationList':
                out = json.dumps({'result': [[{'title': 'YouTube {HD}', 'uri': 'com.sony.dtv.com.google.android.youtube.tv'}]]}).encode()
            else:
                TV.rpc.put((self.path, m['method'], m['params'][0] if m['params'] else None))
                if m['method'] == 'setPowerStatus':
                    TV.power = 'active' if m['params'][0]['status'] else 'standby'
                out = b'{"result":[],"id":1}'
        self.send_response(200)
        self.send_header('Content-Length', str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def log_message(self, *a):
        pass


srv = http.server.ThreadingHTTPServer(('127.0.0.1', 18080), H)
threading.Thread(target=srv.serve_forever, daemon=True).start()
cfg = {'host': '127.0.0.1', 'psk': PSK, 'mac': '00:11:22:33:44:66'}
# the Hub: its device list, and the socket the state reports go to
hub_devices = [{'id': '1', 'name': 'TV', 'plugin': 'sony-bravia', 'config': cfg}]


class Hub(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status':
            out = json.dumps({'ok': True, 'capabilities': ['device_state', 'device_state_media']}).encode()
        else:
            out = json.dumps({'devices': hub_devices}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', 18089), Hub).serve_forever, daemon=True).start()
os.makedirs(WORK, exist_ok=True)
hub_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_path):
    os.unlink(hub_path)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)


def reports(seconds):
    """The states of every report that comes in that time."""
    got, end = [], time.time() + seconds
    while time.time() < end:
        hub.settimeout(max(0.01, end - time.time()))
        try:
            m = json.loads(hub.recv(8192))
        except socket.timeout:
            break
        if 'states' in m:
            got.append(m['states'])
    return got


p = Plugin(BIN, WORK, 'sony-bravia', {'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_EVENTS': 'config_changed,command_sent'})

try:
    for name, code in KNOWN.items():
        p.send(name, config=cfg)
        got = TV.get(TV.ircc)
        check('%s -> IRCC %s' % (name, code), got == code)

    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('VolumeDown', a, config=cfg)
    check('held VolumeDown -> sent on press and each repeat', [TV.get(TV.ircc) for _ in range(3)] == ['AAAAAQAAAAEAAAATAw=='] * 3
          and TV.get(TV.ircc, 0.4) is None)
    for a in ('press', 'repeat', 'release'):
        p.send('Home', a, config=cfg)
    check('held Home -> once', TV.get(TV.ircc) == KNOWN['Home'] and TV.get(TV.ircc, 0.4) is None)

    TV.power = 'active'
    p.send('PowerOn', config=cfg)
    check('PowerOn while on: nothing', TV.get(TV.rpc, 0.6) is None)
    p.send('PowerOff', config=cfg)
    check('PowerOff -> setPowerStatus false', TV.get(TV.rpc) == ('/sony/system', 'setPowerStatus', {'status': False}))
    p.send('PowerToggle', config=cfg)
    check('PowerToggle in standby -> setPowerStatus true', TV.get(TV.rpc) == ('/sony/system', 'setPowerStatus', {'status': True}))
    p.send('HDMI 3', config=cfg)
    check('HDMI 3 -> setPlayContent extInput:hdmi?port=3',
          TV.get(TV.rpc) == ('/sony/avContent', 'setPlayContent', {'uri': 'extInput:hdmi?port=3'}))
    p.send('Volume', value=15, config=cfg)
    check('Volume 15 -> setAudioVolume', TV.get(TV.rpc) == ('/sony/audio', 'setAudioVolume', {'target': 'speaker', 'volume': '15'}))
    p.send('text:hello', config=cfg)
    check('text -> setTextForm', TV.get(TV.rpc) == ('/sony/appControl', 'setTextForm', {'text': 'hello'}))

    # the address may be a host name the Hub resolves (hosts file, DNS), not only an IPv4 address
    p.send('Home', config=dict(cfg, host='localhost'))
    check('host name (localhost) -> IRCC sent', TV.get(TV.ircc) == KNOWN['Home'])
    p.send('Home', config=dict(cfg, host='bad/name'))
    check('a host name with other characters is refused, nothing sent', TV.get(TV.ircc, 0.6) is None)

    p.send('Home', config=dict(cfg, psk='wrong'))
    check('wrong PSK: refusal logged', wait_for(lambda: p.logged('refused the pre-shared key')))

    p.send('Home', device_id='1', config=cfg)
    TV.get(TV.ircc)
    check('a device whose state is assumed is never reported', reports(3) == [])
    TV.power = 'standby'
    hub_devices[0]['stateSource'] = 'plugin'
    hub_devices[0]['inputs'] = [{'name': 'Apple TV', 'command': 'HDMI 2'}, {'name': 'Antenna', 'command': 'TV'}]
    hub_devices[0]['commands'] = [{'name': 'HDMI 2', 'keyCode': 'PLUGIN:sony-bravia:HDMI 2'},
                                  {'name': 'TV', 'keyCode': 'PLUGIN:sony-bravia:TV'}]
    esock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    esock.sendto(json.dumps({'event': 'config_changed', 'data': {'files': ['devices']}}).encode(),
                 os.path.join(WORK, 'sony-bravia.sock'))
    esock.close()
    off_entry = {'device': '1', 'available': True, 'power': 'off', 'input': None,
                 'volume': None, 'muted': None, 'playing': None, 'app': None}
    got = reports(4)
    check('state source plugin: power reported, repeated, for that device only',
          len(got) >= 2 and all(s == [off_entry] for s in got))

    TV.power = 'active'
    TV.volume = 22
    TV.mute = True
    TV.uri = 'extInput:hdmi?port=2'
    got = reports(2.5)
    check('active TV reports input, volume, and muted',
          got and got[-1][0]['power'] == 'on' and got[-1][0]['input'] == 'Apple TV'
          and got[-1][0]['volume'] == 0.22 and got[-1][0]['muted'] is True)

    TV.uri = 'tv:dvbt'
    TV.program = 'News at Ten'
    TV.duration = 1800
    got = reports(2.5)
    check('tuner reports mapped input and media title/duration',
          got and got[-1][0]['input'] == 'Antenna' and got[-1][0]['title'] == 'News at Ten'
          and got[-1][0]['duration'] == 1800)

    # Setup RPC
    def setup(action, params=None):
        rid = 's-' + action
        msg = {'plugin_id': 'sony-bravia', 'command': 'setup', 'action': action, 'request_id': rid,
               'params': {'host': '127.0.0.1', 'psk': PSK} if params is None else params}
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        sock.sendto(json.dumps(msg).encode(), os.path.join(WORK, 'sony-bravia.sock'))
        sock.close()
        end = time.time() + 3.0
        while time.time() < end:
            hub.settimeout(max(0.05, end - time.time()))
            d = json.loads(hub.recv(8192))
            if d.get('id') == rid:
                return d
        return None

    sr = setup('get_config', {})
    check('setup get_config returns prompt', sr and sr['ok'] and 'Test & Apply' in sr['data']['message'])
    sr = setup('test_connection', {})
    check('setup test_connection rejects empty host', sr and not sr['ok'])
    sr = setup('unknown_action')
    check('setup unknown action rejected', sr and not sr['ok'])
    sr = setup('test_connection')
    check('setup test_connection returns model and MAC and omits psk from values',
          sr and sr['ok'] and sr['data']['values']['mac'] == 'AA:BB:CC:DD:EE:01' and 'psk' not in sr['data']['values'])
    TV.sys_403 = True
    sr = setup('test_connection', {'host': '127.0.0.1', 'psk': 'wrong'})
    TV.sys_403 = False
    check('setup test_connection rejects wrong PSK even if getPowerStatus returns 200', sr and not sr['ok'])
    sr = setup('list_inputs')
    check('setup list_inputs returns HDMI 1', sr and sr['ok'] and 'PS5' in sr['data']['message'])
    sr = setup('list_apps')
    check('setup list_apps handles braces in title', sr and sr['ok'] and 'YouTube {HD}' in sr['data']['message'])

    TV.power = 'standby'
    TV.uri = 'extInput:hdmi?port=2'
    TV.program = ''
    TV.duration = -1

    # a TV that does not answer is polled less often (each poll can cost HTTP_MS while keys wait)
    TV.offline = True
    reports(1.5)
    TV.polls = 0
    got = reports(7)
    unk_entry = {'device': '1', 'available': False, 'power': 'unknown', 'input': None,
                 'volume': None, 'muted': None, 'playing': None, 'app': None}
    check('a TV that does not answer: reported unavailable',
          got and all(s == [unk_entry] for s in got))
    check('and polled less often than each report (%d polls, %d reports)' % (TV.polls, len(got)),
          len(got) >= 4 and TV.polls <= 3)
    TV.offline = False
    TV.polls = 0
    p.send('Home', config=cfg)
    TV.get(TV.ircc)
    got = reports(2)
    check('a key it takes: polled again at once',
          TV.polls >= 1 and got and got[-1] == [off_entry])
    del hub_devices[0]['stateSource']
    esock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    esock.sendto(json.dumps({'event': 'config_changed', 'data': {'files': ['devices']}}).encode(),
                 os.path.join(WORK, 'sony-bravia.sock'))
    esock.close()
    reports(2)
    check('back to assumed: no more reports', reports(3) == [])

    p.send('PowerOn', config=dict(cfg, host='127.0.0.2'))
    check('PowerOn on a TV off the network -> Wake-on-LAN', wait_for(lambda: p.logged('Wake-on-LAN sent to 00:11:22:33:44:66'), 5))
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
print('sony-bravia fake TV: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
