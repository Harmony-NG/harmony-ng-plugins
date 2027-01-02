#!/usr/bin/env python3
"""End-to-end check of the roku-ecp plugin against a fake Roku (HTTP on 127.0.0.1).

  gcc roku_ecp.c -o <bin> && python3 test_fake_roku.py <bin> <work dir>
"""
import http.server, os, socket, subprocess, sys, threading, time, json, queue

BIN, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)
SOCK = os.path.join(WORK, 'roku.sock')
HUB_SOCK = os.path.join(WORK, 'hub.sock')
if os.path.exists(HUB_SOCK):
    os.unlink(HUB_SOCK)
hub_rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_rx.bind(HUB_SOCK)

posts = queue.Queue()
state = {
    'power': 'PowerOn',
    'app_xml': '<active-app><app id="tvinput.hdmi2" type="tvin" version="1.0.0">HDMI 2</app></active-app>',
    'player_xml': '<player state="play"><format audio="ddplus" video="hevc"/><position>42000</position><duration>180000</duration></player>',
    'tuner_xml': '<tv-channel><channel><name>CBS</name><program-title>Evening News</program-title></channel></tv-channel>',
    'eth_mac': 'aabbccddeeff',
    'wifi_mac': '112233445566',
    'apps_xml': b'<apps><app id="empty" type="appl"/><app id="12" type="appl">Netflix</app><app id="tvinput.hdmi1" type="tvin">HDMI 1</app></apps>',
    'offline': False,
}
srv = socket.socket()
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('127.0.0.1', 0))
srv.listen(16)
PORT = srv.getsockname()[1]

hub_devices = [{'id': '1', 'name': 'Roku TV', 'plugin': 'roku-ecp',
                'config': {'ip_address': '127.0.0.1', 'port': PORT},
                'inputs': [{'name': 'Living HDMI 2', 'command': 'InputHDMI2'}, {'name': 'Antenna', 'command': 'InputTuner'}],
                'commands': [{'name': 'InputHDMI2', 'keyCode': 'PLUGIN:roku-ecp:InputHDMI2'},
                             {'name': 'InputTuner', 'keyCode': 'PLUGIN:roku-ecp:InputTuner'}]}]


class HubHTTP(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status':
            body = json.dumps({'ok': True, 'capabilities': ['device_state', 'device_state_media', 'device_state_audio']}).encode()
        else:
            body = json.dumps({'devices': hub_devices}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', 18089), HubHTTP).serve_forever, daemon=True).start()


def serve():
    while True:
        c, _ = srv.accept()
        data = b''
        while b'\r\n\r\n' not in data:
            d = c.recv(4096)
            if not d:
                break
            data += d
        line = data.split(b'\r\n', 1)[0].decode()
        method, path = line.split(' ')[0], line.split(' ')[1]
        if method == 'GET':
            if state['offline']:
                c.sendall(b'HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n')
            elif path == '/query/device-info':
                body = (f'<device-info><user-device-name>Living Roku</user-device-name>'
                        f'<model-name>Roku Ultra</model-name><is-tv>true</is-tv>'
                        f'<software-version>13.0</software-version>'
                        f'<ethernet-mac>{state["eth_mac"]}</ethernet-mac>'
                        f'<wifi-mac>{state["wifi_mac"]}</wifi-mac>'
                        f'<power-mode>{state["power"]}</power-mode></device-info>').encode()
                c.sendall(f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            elif path == '/query/active-app':
                body = state['app_xml'].encode()
                c.sendall(f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            elif path == '/query/media-player':
                body = state['player_xml'].encode()
                c.sendall(f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            elif path == '/query/tv-active-channel':
                body = state['tuner_xml'].encode()
                c.sendall(f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            elif path == '/query/apps':
                body = state['apps_xml']
                c.sendall(f'HTTP/1.1 200 OK\r\nContent-Length: {len(body)}\r\n\r\n'.encode() + body)
            else:
                c.sendall(b'HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n')
        else:
            posts.put(path)
            c.sendall(b'HTTP/1.1 404 Not Found\r\n\r\n' if 'Bad' in path else b'HTTP/1.1 200 OK\r\n\r\n')
        c.close()


threading.Thread(target=serve, daemon=True).start()
log = open(os.path.join(WORK, 'plugin.log'), 'w')
env = dict(os.environ, HARMONY_HUB_SOCKET=HUB_SOCK, HARMONY_PLUGIN_DATA=os.path.join(WORK, 'data'),
           HARMONY_EVENTS='config_changed,command_sent')
os.makedirs(env['HARMONY_PLUGIN_DATA'], exist_ok=True)
proc = subprocess.Popen([BIN, SOCK], stdout=log, stderr=subprocess.STDOUT, env=env)
for _ in range(50):
    if os.path.exists(SOCK):
        break
    time.sleep(0.05)
out = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def send(command, action='tap', ts=None, host='127.0.0.1'):
    msg = {'plugin_id': 'roku-ecp', 'command': command, 'action': action, 'value': 0,
           'ts': mono_ms() if ts is None else ts,
           'config': {'ip_address': host, 'port': PORT}}
    out.sendto(json.dumps(msg, separators=(',', ':')).encode(), SOCK)


def expect(*paths, wait=1.0):
    got = []
    for _ in paths:
        got.append(posts.get(timeout=wait))
    assert got == list(paths), f'got {got}, want {list(paths)}'


def expect_none(wait=0.3):
    try:
        p = posts.get(timeout=wait)
    except queue.Empty:
        return
    raise AssertionError(f'unexpected {p}')


try:
    send('DirectionUp')
    expect('/keypress/Up')

    # the address may be a host name the Hub resolves, not only an IPv4 address
    send('DirectionUp', host='localhost')
    expect('/keypress/Up')
    send('DirectionUp', host='bad/name')
    expect_none()

    # Hold: one keydown, repeats only keep it alive, one keyup
    send('Down', 'press')
    expect('/keydown/Down')
    for _ in range(3):
        time.sleep(0.2)
        send('Down', 'repeat')
    send('Down', 'release')
    expect('/keyup/Down')
    expect_none()

    # Lost release: released by the hold deadline
    send('Left', 'press')
    expect('/keydown/Left')
    expect('/keyup/Left', wait=1.5)
    send('Left', 'release')
    expect_none()

    # Stale repeat dropped
    send('Right', 'repeat', ts=mono_ms() - 5000)
    expect_none()

    # Launch and text once per button, encoded
    for a in ('press', 'repeat', 'release'):
        send('Launch:12?contentId=a%20b&mediaType=movie', a)
    expect('/launch/12?contentId=a%20b&mediaType=movie')
    expect_none()
    send('Text:a,b é', 'press')
    send('Text:a,b é', 'release')
    expect('/keypress/Lit_a', '/keypress/Lit_%2C', '/keypress/Lit_b', '/keypress/Lit_%20', '/keypress/Lit_%C3%A9')
    expect_none()

    # A key name that would break the request line is encoded
    send('Bad Key\r\nX')
    expect('/keypress/Bad%20Key%0D%0AX')
    time.sleep(0.2)

    # An empty datagram does not stop the daemon
    out.sendto(b'', SOCK)
    time.sleep(0.2)
    assert proc.poll() is None, 'daemon exited on an empty datagram'
    send('Home')
    expect('/keypress/Home')

    # Setup RPC: test_connection and discover_apps
    def setup(action, params=None):
        req_id = f's-{action}'
        msg = {'plugin_id': 'roku-ecp', 'command': 'setup', 'action': action, 'request_id': req_id}
        if params is not None:
            msg['params'] = params
        out.sendto(json.dumps(msg).encode(), SOCK)
        end = time.time() + 3.0
        while time.time() < end:
            hub_rx.settimeout(max(0.05, end - time.time()))
            d = json.loads(hub_rx.recv(8192))
            if d.get('id') == req_id:
                return d
        raise AssertionError(f'setup timeout for {action}')

    r = setup('get_config')
    assert r['ok'] and 'Test & Apply' in r['data']['message'] and 'Discover Apps & Inputs' in r['data']['message'], r
    r = setup('test_connection', {})
    assert not r['ok'], r
    r = setup('unknown_action', {'ip_address': '127.0.0.1', 'port': PORT})
    assert not r['ok'], r
    r = setup('test_connection', {'ip_address': '127.0.0.1', 'port': PORT})
    assert r['ok'] and r['data']['values']['mac'] == 'AA:BB:CC:DD:EE:FF', r
    state['eth_mac'] = ''
    r = setup('test_connection', {'ip_address': '127.0.0.1', 'port': PORT})
    assert r['ok'] and r['data']['values']['mac'] == '11:22:33:44:55:66', r
    state['eth_mac'] = 'aabbccddeeff'
    r = setup('discover_apps', {'ip_address': '127.0.0.1', 'port': PORT})
    assert r['ok'] and 'Netflix: Launch:12' in r['data']['message'] and 'HDMI 1: Launch:tvinput.hdmi1 [input]' in r['data']['message'] and 'empty' not in r['data']['message'], r

    # Device state reporting: input mapping, media, audio signal
    hub_devices[0]['stateSource'] = 'plugin'
    out.sendto(json.dumps({'event': 'config_changed', 'data': {'files': ['devices']}}).encode(), SOCK)

    def read_states(wait_s=2.5):
        got, end = [], time.time() + wait_s
        while time.time() < end:
            hub_rx.settimeout(max(0.05, end - time.time()))
            try:
                d = json.loads(hub_rx.recv(8192))
                if 'states' in d:
                    got.append(d['states'])
            except socket.timeout:
                break
        return got

    got = read_states(2.5)
    assert got, 'no state reports received'
    st = got[-1][0]
    assert st['available'] is True and st['power'] == 'on', st
    assert st['input'] == 'Living HDMI 2' and st['playing'] == 'playing', st
    assert st['elapsed'] == 42 and st['duration'] == 180 and st['signal'] == 'ddplus', st

    state['app_xml'] = '<active-app><app id="tvinput.dtv" type="tvin">Antenna TV</app></active-app>'
    got = read_states(2.5)
    st = got[-1][0]
    assert st['input'] == 'Antenna' and st['title'] == 'Evening News', st

    state['app_xml'] = '<active-app><app id="12" type="appl">Netflix</app></active-app>'
    state['player_xml'] = '<player state="pause"><format audio="none"/><position></position><duration>abc</duration></player>'
    got = read_states(2.5)
    st = got[-1][0]
    assert st['app'] == 'Netflix' and st['playing'] == 'paused' and st['elapsed'] is None and st['duration'] is None and st['signal'] is None, st

    state['power'] = 'DisplayOff'
    got = read_states(2.5)
    assert got[-1][0]['power'] == 'off', got[-1]

    state['offline'] = True
    got = read_states(2.5)
    assert got[-1][0]['available'] is False and got[-1][0]['power'] == 'unknown', got[-1]
    state['offline'] = False

    log.flush()
    text = open(os.path.join(WORK, 'plugin.log')).read()
    assert "answered 'HTTP/1.1 404 Not Found'" in text, text
    print('[+] roku-ecp fake Roku checks passed')
finally:
    proc.terminate()
    proc.wait(5)
