#!/usr/bin/env python3
"""Host tests for philips-hue against a fake Hue Bridge (HTTP & HTTPS/TLS) and a fake Hub.

Tests:
  - Standard Harmony-NG plugin rules via scripts/fake_hub.py check_rules()
  - Link-button pairing flow (HTTP & HTTPS): error 101 -> confirm_on_device -> success, mode 0600 key file, no key in log/status
  - Light & group control: PowerOn, PowerOff, PowerToggle, Brightness (abs, 0, by), BrightnessUp/Down, BrightnessMin/Max,
    White (abs & by, unknown ct, 6500 K nudge), Color, Alert, ColorTempWarm/Neutral/Cool, ColorloopOn/Off
  - Chunked Transfer-Encoding responses, Connection-close responses, 100 Continue, malformed/truncated framing, >16 KiB
  - Hue JSON error responses (including > INT_MAX), unclosed JSON, [{}], empty {} 200, null JSON fields, nested decoy keys
  - Extreme "by" values (INT_MAX, 1 << 32), whitespace before ':', invalid app_key, empty command with id
  - Device inventory & state reporting (available, power, level, color_temp, hue), config_changed refresh
  - Pairing timeout_s and fast-fail on HTTP 404
  - TOFU TLS certificate pinning, mismatch rejection, and empty/corrupt pin fail-closed

Usage: test_fake_philips_hue.py <binary> <work dir>
"""
import http.server
import json
import os
import queue
import socket
import ssl
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
sys.stdout.reconfigure(line_buffering=True)

from fake_ws import check, failures, make_cert, wait_for  # noqa: E402
from fake_hub import Hub, check_rules  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
MANIFEST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')
HUB_PORT = int(os.environ.get('HUB_API_PORT', '18181'))
os.makedirs(WORK, exist_ok=True)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


class RawTcpServer:
    """One-shot/reusable raw TCP responder for malformed, truncated, 100 Continue, and >16 KiB HTTP responses."""

    def __init__(self):
        self.port = free_port()
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(('127.0.0.1', self.port))
        self.sock.listen(8)
        self.sock.settimeout(0.2)
        self.payload = b''
        self.stop_evt = threading.Event()
        self.requests = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        while not self.stop_evt.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                conn.settimeout(1.0)
                conn.recv(4096)
                self.requests += 1
                if self.payload:
                    conn.sendall(self.payload)
            except OSError:
                pass
            finally:
                conn.close()

    def close(self):
        self.stop_evt.set()
        self.sock.close()


class FakeHueBridge:
    def __init__(self, use_tls=False, cert_dir=None, cert_name='hue1'):
        self.use_tls = use_tls
        self.port = free_port()
        self.lock = threading.Lock()
        self.events = queue.Queue()
        self.requests = []
        self.link_press_after = 0      # number of POST /api calls returning 101 before returning username
        self.pair_calls = 0
        self.issued_key = 'secretHueTestKey9876543210'
        self.valid_keys = {'testkey123456', self.issued_key}
        self.chunked = False
        self.no_clen = False
        self.force_http_error = None   # e.g. 500
        self.force_hue_error = None    # e.g. (3, 'resource not available')
        self.force_bad_json = False
        self.force_raw_body = None     # bytes
        self.lights = {
            '1': {'state': {'on': False, 'bri': 127, 'ct': 250, 'hue': 10000, 'sat': 254, 'colormode': 'ct', 'reachable': True}, 'name': 'Desk'},
            '2': {'state': {'on': True, 'bri': 200, 'ct': 250, 'hue': 0, 'sat': 0, 'colormode': 'ct', 'reachable': False}, 'name': 'Hall'},
            '3': {'state': {'on': True, 'bri': 100, 'hue': 32768, 'sat': 254, 'colormode': 'hs', 'reachable': True}, 'name': 'ColorOnly'},
        }
        self.groups = {
            '0': {'name': 'All', 'state': {'all_on': False, 'any_on': True}, 'action': {'on': True, 'bri': 180, 'ct': 300, 'hue': 20000, 'sat': 254, 'colormode': 'ct'}},
            '1': {'name': 'Living', 'state': {'all_on': False, 'any_on': False}, 'action': {'on': False, 'bri': 100, 'ct': 333, 'hue': 0, 'sat': 0, 'colormode': 'ct'}},
        }
        bridge = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, fmt, *args):
                pass

            def _send(self, code, obj, raw_bytes=None):
                data = raw_bytes if raw_bytes is not None else json.dumps(obj, separators=(',', ':')).encode()
                self.send_response(code)
                self.send_header('Content-Type', 'application/json')
                if bridge.chunked:
                    self.send_header('Transfer-Encoding', 'chunked')
                    self.send_header('Connection', 'close')
                    self.end_headers()
                    mid = max(1, len(data) // 2)
                    for part in (data[:mid], data[mid:]):
                        if part:
                            self.wfile.write(f'{len(part):x}\r\n'.encode() + part + b'\r\n')
                    self.wfile.write(b'0\r\n\r\n')
                elif bridge.no_clen:
                    self.send_header('Connection', 'close')
                    self.end_headers()
                    self.wfile.write(data)
                else:
                    self.send_header('Content-Length', str(len(data)))
                    self.send_header('Connection', 'close')
                    self.end_headers()
                    self.wfile.write(data)
                self.wfile.flush()

            def _read_body(self):
                n = int(self.headers.get('Content-Length', '0') or '0')
                raw = self.rfile.read(n) if n > 0 else b''
                return json.loads(raw.decode()) if raw else {}

            def _record(self, method, path, body):
                with bridge.lock:
                    bridge.requests.append((method, path, body))
                bridge.events.put((method, path, body))

            def do_POST(self):
                body = self._read_body()
                self._record('POST', self.path, body)
                if self.path != '/api':
                    self._send(404, [{'error': {'type': 3, 'address': self.path, 'description': 'not found'}}])
                    return
                if bridge.force_raw_body is not None:
                    self._send(200, None, raw_bytes=bridge.force_raw_body)
                    return
                if bridge.force_http_error:
                    self._send(bridge.force_http_error, {'error': 'forced'})
                    return
                if bridge.force_hue_error:
                    t, desc = bridge.force_hue_error
                    self._send(200, [{'error': {'type': t, 'address': '/', 'description': desc}}])
                    return
                with bridge.lock:
                    bridge.pair_calls += 1
                    n = bridge.pair_calls
                    need = bridge.link_press_after
                if n <= need:
                    self._send(200, [{'error': {'type': 101, 'address': '/', 'description': 'link button not pressed'}}])
                else:
                    self._send(200, [{'success': {'username': bridge.issued_key}}])

            def do_GET(self):
                self._record('GET', self.path, None)
                if bridge.force_raw_body is not None:
                    self._send(200, None, raw_bytes=bridge.force_raw_body)
                    return
                if bridge.force_http_error:
                    self._send(bridge.force_http_error, {'error': 'forced'})
                    return
                if bridge.force_bad_json:
                    self._send(200, None, raw_bytes=b'<html>oops</html>')
                    return
                parts = self.path.strip('/').split('/')
                if len(parts) == 4 and parts[0] == 'api':
                    key, kind, tid = parts[1], parts[2], parts[3]
                    if key not in bridge.valid_keys:
                        self._send(200, [{'error': {'type': 1, 'address': self.path, 'description': 'unauthorized user'}}])
                        return
                    with bridge.lock:
                        if kind == 'lights' and tid in bridge.lights:
                            self._send(200, bridge.lights[tid])
                            return
                        if kind == 'groups' and tid in bridge.groups:
                            self._send(200, bridge.groups[tid])
                            return
                    self._send(200, [{'error': {'type': 3, 'address': self.path, 'description': f'resource, /{kind}/{tid}, not available'}}])
                    return
                self._send(404, [{'error': {'type': 3, 'address': self.path, 'description': 'not found'}}])

            def do_PUT(self):
                body = self._read_body()
                self._record('PUT', self.path, body)
                if bridge.force_raw_body is not None:
                    self._send(200, None, raw_bytes=bridge.force_raw_body)
                    return
                if bridge.force_http_error:
                    self._send(bridge.force_http_error, {'error': 'forced'})
                    return
                if bridge.force_bad_json:
                    self._send(200, None, raw_bytes=b'{not-json')
                    return
                if bridge.force_hue_error:
                    t, desc = bridge.force_hue_error
                    self._send(200, [{'error': {'type': t, 'address': self.path, 'description': desc}}])
                    return
                parts = self.path.strip('/').split('/')
                if len(parts) == 5 and parts[0] == 'api' and parts[4] in ('state', 'action'):
                    key, kind, tid, verb = parts[1], parts[2], parts[3], parts[4]
                    if key not in bridge.valid_keys:
                        self._send(200, [{'error': {'type': 1, 'address': self.path, 'description': 'unauthorized user'}}])
                        return
                    with bridge.lock:
                        if kind == 'lights' and verb == 'state' and tid in bridge.lights:
                            st = bridge.lights[tid]['state']
                            if 'on' in body:
                                st['on'] = bool(body['on'])
                            if 'bri' in body:
                                st['bri'] = max(1, min(254, int(body['bri'])))
                            if 'bri_inc' in body:
                                st['bri'] = max(1, min(254, st['bri'] + int(body['bri_inc'])))
                            if 'ct' in body:
                                st['ct'] = max(153, min(500, int(body['ct'])))
                                st['colormode'] = 'ct'
                            if 'hue' in body:
                                st['hue'] = max(0, min(65535, int(body['hue'])))
                                st['colormode'] = 'hs'
                            self._send(200, [{'success': {f'/lights/{tid}/state/{k}': v for k, v in body.items()}}])
                            return
                        if kind == 'groups' and verb == 'action' and tid in bridge.groups:
                            g = bridge.groups[tid]
                            if 'on' in body:
                                g['action']['on'] = bool(body['on'])
                                g['state']['any_on'] = bool(body['on'])
                                g['state']['all_on'] = bool(body['on'])
                            if 'bri' in body:
                                g['action']['bri'] = max(1, min(254, int(body['bri'])))
                            if 'bri_inc' in body:
                                g['action']['bri'] = max(1, min(254, g['action']['bri'] + int(body['bri_inc'])))
                            self._send(200, [{'success': {f'/groups/{tid}/action/{k}': v for k, v in body.items()}}])
                            return
                    self._send(200, [{'error': {'type': 3, 'address': self.path, 'description': f'resource, /{kind}/{tid}, not available'}}])
                    return
                self._send(404, [{'error': {'type': 3, 'address': self.path, 'description': 'not found'}}])

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', self.port), Handler)
        self.srv.allow_reuse_address = True
        if use_tls:
            cert, key = make_cert(cert_dir or WORK, cert_name)
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(cert, key)
            self.srv.socket = ctx.wrap_socket(self.srv.socket, server_side=True)
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()

    def clear(self):
        with self.lock:
            self.requests.clear()
        while True:
            try:
                self.events.get_nowait()
            except queue.Empty:
                break

    def next_req(self, timeout=2.0):
        try:
            return self.events.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class FakeHubApi:
    def __init__(self, port):
        self.port = port
        self.devices = []
        self.lock = threading.Lock()
        self.hits = 0
        hub = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.0'

            def log_message(self, fmt, *args):
                pass

            def do_GET(self):
                if self.path == '/api/inventory':
                    with hub.lock:
                        hub.hits += 1
                        body = json.dumps({'devices': hub.devices}, separators=(',', ':')).encode()
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler)
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()

    def set_devices(self, devs):
        with self.lock:
            self.devices = devs

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


def read_status(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def wait_status(path, pred, timeout=6.0):
    end = time.monotonic() + timeout
    last = None
    while time.monotonic() < end:
        st = read_status(path)
        if st is not None:
            last = st
            if pred(st):
                return st
        time.sleep(0.05)
    return last


def latest_state(hub, device_id):
    for a in reversed(hub.answers):
        if a.get('reporter') == 'philips-hue' and isinstance(a.get('states'), list):
            for s in a['states']:
                if s.get('device') == device_id:
                    return s
    return None


def near(v, target, tol=0.01):
    return isinstance(v, (int, float)) and abs(v - target) <= tol


def run_tests():
    # 1. Generic plugin rules via check_rules() (short /tmp dir so AF_UNIX fits under 108 bytes)
    print('[*] check_rules() over HTTP')
    b_rules = FakeHueBridge(use_tls=False)
    try:
        cfg_rules = {
            'host': '127.0.0.1',
            'port': b_rules.port,
            'use_tls': False,
            'target_type': 'light',
            'target_id': '1',
            'app_key': 'testkey123456',
            'brightness_step': 10,
            'transition_ds': 2,
        }
        with tempfile.TemporaryDirectory(prefix='hng_hue_') as tmp:
            check_rules(
                BIN,
                tmp,
                MANIFEST,
                cfg_rules,
                key='PowerOn',
                seen=lambda t: b_rules.next_req(t),
                once='PowerOn',
                hold='BrightnessUp',
            )
    finally:
        b_rules.close()

    # 2. Functional tests (HTTP commands, chunked, conn-close, framing edge cases, errors, groups, inventory, state fields)
    print('[*] HTTP light/group control, pairing, framing, edge cases, state fields')
    b_http = FakeHueBridge(use_tls=False)
    raw_srv = RawTcpServer()
    api = FakeHubApi(HUB_PORT)
    api.set_devices([
        {
            'id': 'hue-1',
            'plugin': 'philips-hue',
            'stateSource': 'plugin',
            'config': {'host': '127.0.0.1', 'port': b_http.port, 'use_tls': False, 'target_type': 'light', 'target_id': '1'},
        },
        {
            'id': 'hue-unreach',
            'plugin': 'philips-hue',
            'stateSource': 'plugin',
            'config': {'host': '127.0.0.1', 'port': b_http.port, 'use_tls': False, 'target_type': 'light', 'target_id': '2', 'app_key': 'testkey123456'},
        },
    ])
    with tempfile.TemporaryDirectory(prefix='hng_hue_') as tmp:
        hub = Hub(BIN, tmp, MANIFEST, {
            'host': '127.0.0.1',
            'port': b_http.port,
            'use_tls': False,
            'target_type': 'light',
            'target_id': '1',
            'brightness_step': 10,
            'transition_ds': 4,
        })
        try:
            check('HTTP plugin started', hub.started)
            # Missing key before pairing
            r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
            check('missing key returns ok:false', r is not None and r.get('ok') is False)

            # Empty command with non-empty id
            r = hub.reply(hub.send('', device_id='hue-1'))
            check('empty command with id returns ok:false', r is not None and r.get('ok') is False)

            # null command with non-empty id
            ask = 'nullcmd-1'
            hub.asked.append(ask)
            hub.send_raw(json.dumps({'id': ask, 'command': None, 'device_id': 'hue-1', 'config': hub.config}).encode())
            r = hub.reply(ask)
            check('null command with id returns ok:false', r is not None and r.get('ok') is False)

            # Invalid app_key in config gives distinct reason
            bad_key_cfg = dict(hub.config, app_key='bad/key')
            r = hub.reply(hub.send('PowerOn', device_id='hue-badkey', config=bad_key_cfg))
            check('invalid app_key returns distinct error',
                  r and r.get('ok') is False and 'app key' in r.get('reason', '').lower())

            # Host null rejected
            null_host_cfg = dict(hub.config, host=None)
            r = hub.reply(hub.send('PowerOn', device_id='hue-nullhost', config=null_host_cfg))
            check('null host rejected', r and r.get('ok') is False)

            # Pairing flow: 101 twice -> confirm_on_device -> success
            b_http.link_press_after = 2
            if os.path.exists(hub.status_path):
                os.unlink(hub.status_path)
            hub.send('start_pair', action='start_pair', host='127.0.0.1', port=b_http.port, use_tls=False, hub_name='Living Room #1!')
            st_confirm = wait_status(hub.status_path, lambda s: s.get('stage') == 'confirm_on_device', timeout=3.0)
            check('pairing reports confirm_on_device immediately / on error 101', st_confirm is not None and st_confirm.get('stage') == 'confirm_on_device')
            st_done = wait_status(hub.status_path, lambda s: s.get('stage') == 'done', timeout=6.0)
            check('pairing completes with done', st_done is not None and st_done.get('ok') is True and st_done.get('stage') == 'done')
            key_file = os.path.join(hub.data, 'key_127.0.0.1.txt')
            check('paired key file exists', os.path.exists(key_file))
            if os.path.exists(key_file):
                mode = os.stat(key_file).st_mode & 0o777
                check('paired key file mode is 0600', mode == 0o600)
                check('paired key content matches', open(key_file).read().strip() == b_http.issued_key)
            post_reqs = [req for req in b_http.requests if req[0] == 'POST' and req[1] == '/api']
            check('devicetype sanitized and <=40 chars',
                  bool(post_reqs) and post_reqs[0][2].get('devicetype', '').startswith('harmony-ng#')
                  and len(post_reqs[0][2]['devicetype']) <= 40
                  and ' ' not in post_reqs[0][2]['devicetype'])
            hub.log.flush()
            log_txt = open(hub.log_path, errors='replace').read()
            status_txt = open(hub.status_path, errors='replace').read()
            check('app_key never logged', b_http.issued_key not in log_txt)
            check('app_key not exposed in status file', b_http.issued_key not in status_txt)

            # Pairing: error.type 4294967397 must NOT mimic 101 (must fail fast with stage=error)
            b_http.force_hue_error = (4294967397, 'overflow type')
            if os.path.exists(hub.status_path):
                os.unlink(hub.status_path)
            hub.send('start_pair', action='start_pair', host='127.0.0.1', port=b_http.port, use_tls=False, hub_name='T')
            st = wait_status(hub.status_path, lambda s: s.get('stage') == 'error', timeout=3.0)
            check('pairing error.type 4294967397 fails immediately (no wrap to 101)',
                  st is not None and st.get('ok') is False and st.get('stage') == 'error')
            b_http.force_hue_error = None

            # Pairing: unclosed JSON and [{}] must fail
            for label, bad_raw in (
                ('unclosed JSON pairing', b'[{"success":{"username":"badkey123"'),
                ('empty object array pairing', b'[{}]'),
            ):
                b_http.force_raw_body = bad_raw
                if os.path.exists(hub.status_path):
                    os.unlink(hub.status_path)
                hub.send('start_pair', action='start_pair', host='127.0.0.1', port=b_http.port, use_tls=False, hub_name='T')
                st = wait_status(hub.status_path, lambda s: s.get('stage') == 'error', timeout=3.0)
                check(f'{label} rejected', st is not None and st.get('ok') is False and st.get('stage') == 'error')
            b_http.force_raw_body = None
            check('bad pairing responses did not overwrite key', open(key_file).read().strip() == b_http.issued_key)

            # Pairing: fast-fail on HTTP 404 (single POST)
            b_http.clear()
            b_http.force_http_error = 404
            if os.path.exists(hub.status_path):
                os.unlink(hub.status_path)
            t0 = time.monotonic()
            hub.send('start_pair', action='start_pair', host='127.0.0.1', port=b_http.port, use_tls=False, hub_name='T')
            st = wait_status(hub.status_path, lambda s: s.get('stage') == 'error', timeout=3.0)
            dt = time.monotonic() - t0
            check('pairing HTTP 404 fails fast', st is not None and '404' in st.get('message', '') and dt < 1.5)
            b_http.force_http_error = None

            # Pairing: timeout_s=1 honored
            b_http.pair_calls = 0
            b_http.link_press_after = 999
            if os.path.exists(hub.status_path):
                os.unlink(hub.status_path)
            t0 = time.monotonic()
            hub.send('start_pair', action='start_pair', host='127.0.0.1', port=b_http.port, use_tls=False, timeout_s=1, hub_name='T')
            st = wait_status(hub.status_path, lambda s: s.get('stage') == 'error', timeout=3.5)
            dt = time.monotonic() - t0
            check('pairing honors timeout_s=1',
                  st is not None and 'timed out' in st.get('message', '').lower() and 0.8 <= dt <= 2.5)
            b_http.link_press_after = 0

            # Wait for state poll reporting after pairing finishes
            def got_states():
                hub.read(0.05)
                s1 = latest_state(hub, 'hue-1')
                s2 = latest_state(hub, 'hue-unreach')
                return (s1 is not None and s1.get('available') is True and s1.get('power') == 'off'
                        and s2 is not None and s2.get('available') is False)
            check('reports device states from inventory', wait_for(got_states, 5.0))
            s1 = latest_state(hub, 'hue-1')
            s2 = latest_state(hub, 'hue-unreach')
            check('light 1 reported available=true power=off with null sliders',
                  s1 and s1.get('available') is True and s1.get('power') == 'off'
                  and s1.get('level') is None and s1.get('color_temp') is None and s1.get('hue') is None)
            check('light 2 (reachable=false) reported available=false power=unknown with null sliders',
                  s2 and s2.get('available') is False and s2.get('power') == 'unknown'
                  and s2.get('level') is None and s2.get('color_temp') is None and s2.get('hue') is None)

            # PowerOn -> level & color_temp reported
            b_http.clear()
            r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
            req = b_http.next_req()
            check('PowerOn ok', r and r.get('ok') is True and req and req[0] == 'PUT'
                  and req[1].endswith('/lights/1/state') and req[2].get('on') is True and req[2].get('transitiontime') == 4)
            check('state report updated to power=on, level=0.5, color_temp=0.4444, hue=None',
                  wait_for(lambda: (hub.read(0.05) or True)
                           and (latest_state(hub, 'hue-1') or {}).get('power') == 'on'
                           and near((latest_state(hub, 'hue-1') or {}).get('level'), 0.5)
                           and near((latest_state(hub, 'hue-1') or {}).get('color_temp'), (4000 - 2000) / 4500)
                           and (latest_state(hub, 'hue-1') or {}).get('hue') is None, 4.0))

            # app_key: null falls back to paired key on disk
            b_http.clear()
            null_key_cfg = dict(hub.config, app_key=None)
            r = hub.reply(hub.send('PowerOn', device_id='hue-1', config=null_key_cfg))
            check('app_key: null falls back to paired key', r and r.get('ok') is True)

            # PowerToggle (currently on -> should send off)
            b_http.clear()
            r = hub.reply(hub.send('PowerToggle', device_id='hue-1'))
            greq = b_http.next_req()
            preq = b_http.next_req()
            check('PowerToggle queries then flips off',
                  r and r.get('ok') is True and greq and greq[0] == 'GET'
                  and preq and preq[0] == 'PUT' and preq[2].get('on') is False)

            # Brightness absolute, 0, by, null by, nested decoy by, whitespace before ':', extreme by
            b_http.clear()
            r = hub.reply(hub.send('Brightness', device_id='hue-1', value=50))
            req = b_http.next_req()
            check('Brightness 50% -> bri=127', r and r.get('ok') is True and req and req[2].get('bri') == 127 and req[2].get('on') is True)

            b_http.clear()
            r = hub.reply(hub.send('Brightness', device_id='hue-1', value=0))
            req = b_http.next_req()
            check('Brightness 0% -> on=false', r and r.get('ok') is True and req and req[2].get('on') is False)

            b_http.clear()
            r = hub.reply(hub.send('Brightness', device_id='hue-1', by=10))
            req = b_http.next_req()
            check('Brightness by=+10 -> bri_inc=25', r and r.get('ok') is True and req and req[2].get('bri_inc') == 25 and req[2].get('on') is True)

            b_http.clear()
            r = hub.reply(hub.send('Brightness', device_id='hue-1', by=-20))
            req = b_http.next_req()
            check('Brightness by=-20 -> bri_inc=-51', r and r.get('ok') is True and req and req[2].get('bri_inc') == -51)

            b_http.clear()
            r = hub.reply(hub.send('Brightness', device_id='hue-1', value=40, by=None))
            req = b_http.next_req()
            check('Brightness by=null uses value=40', r and r.get('ok') is True and req and req[2].get('bri') == 102)

            b_http.clear()
            ask = 'nested-by-1'
            hub.asked.append(ask)
            cfg_s = json.dumps(hub.config)
            hub.send_raw(f'{{"id":"{ask}","device_id":"hue-1","command":"Brightness","action":"tap","value":40,"nested":{{"by":99}},"config":{cfg_s}}}'.encode())
            r = hub.reply(ask)
            req = b_http.next_req()
            check('nested decoy "by" ignored', r and r.get('ok') is True and req and req[2].get('bri') == 102 and 'bri_inc' not in req[2])

            b_http.clear()
            ask = 'ws-by-1'
            hub.asked.append(ask)
            hub.send_raw(f'{{"id":"{ask}","device_id":"hue-1","command":"Brightness","action":"tap","by" : -10,"config":{cfg_s}}}'.encode())
            r = hub.reply(ask)
            req = b_http.next_req()
            check('whitespace before ":" parsed', r and r.get('ok') is True and req and req[2].get('bri_inc') == -25)

            for label, by_val, want_inc in (
                ('INT_MAX', 2147483647, 254),
                ('1<<32', 4294967296, 254),
                ('-(1<<32)', -4294967296, -254),
            ):
                b_http.clear()
                r = hub.reply(hub.send('Brightness', device_id='hue-1', by=by_val))
                req = b_http.next_req()
                check(f'Brightness by={label} clamped to {want_inc}',
                      r and r.get('ok') is True and req and req[2].get('bri_inc') == want_inc)

            # BrightnessMin / Max / Down
            b_http.clear()
            r = hub.reply(hub.send('BrightnessMin', device_id='hue-1'))
            req = b_http.next_req()
            check('BrightnessMin -> bri=1', r and r.get('ok') is True and req and req[2].get('bri') == 1)

            b_http.clear()
            r = hub.reply(hub.send('BrightnessMax', device_id='hue-1'))
            req = b_http.next_req()
            check('BrightnessMax -> bri=254', r and r.get('ok') is True and req and req[2].get('bri') == 254)

            b_http.clear()
            r = hub.reply(hub.send('BrightnessDown', device_id='hue-1'))
            req = b_http.next_req()
            check('BrightnessDown -> negative bri_inc', r and r.get('ok') is True and req and req[2].get('bri_inc') == -25)

            # White absolute, by, extreme by, 6500K nudge, and unknown ct
            b_http.clear()
            r = hub.reply(hub.send('White', device_id='hue-1', value=4000))
            req = b_http.next_req()
            check('White 4000K -> ct=250', r and r.get('ok') is True and req and req[2].get('ct') == 250)

            b_http.clear()
            r = hub.reply(hub.send('White', device_id='hue-1', by=-1000))
            req = b_http.next_req()
            check('White by=-1000K (4000->3000K) -> ct=333', r and r.get('ok') is True and req and req[2].get('ct') == 333)

            b_http.clear()
            r = hub.reply(hub.send('White', device_id='hue-1', by=4294967296))
            req = b_http.next_req()
            check('White by=1<<32 clamped to 6500K (ct=154)', r and r.get('ok') is True and req and req[2].get('ct') == 154)

            b_http.clear()
            r = hub.reply(hub.send('White', device_id='hue-1', by=10))
            req = b_http.next_req()
            check('White by=+10 at 6500K (ct=154) nudges to ct=153', r and r.get('ok') is True and req and req[2].get('ct') == 153)

            b_http.clear()
            color_only_cfg = dict(hub.config, target_id='3', app_key='testkey123456')
            r = hub.reply(hub.send('White', device_id='hue-coloronly', by=100, config=color_only_cfg))
            greq = b_http.next_req()
            preq = b_http.next_req(0.3)
            check('White by with unknown ct queries GET and fails without PUT',
                  r and r.get('ok') is False and greq and greq[0] == 'GET' and preq is None)

            # Color -> switches state report to hue and clears color_temp
            b_http.clear()
            r = hub.reply(hub.send('Color', device_id='hue-1', value=180))
            req = b_http.next_req()
            check('Color 180 deg -> hue=32768 sat=254', r and r.get('ok') is True and req and req[2].get('hue') == 32768 and req[2].get('sat') == 254)
            check('state report switches to hue=0.5, color_temp=None',
                  wait_for(lambda: (hub.read(0.05) or True)
                           and near((latest_state(hub, 'hue-1') or {}).get('hue'), 0.5)
                           and (latest_state(hub, 'hue-1') or {}).get('color_temp') is None, 4.0))

            # Alert, ColorTemp*, Colorloop*
            for cmd, check_fn in (
                ('Alert', lambda d: d.get('alert') == 'select'),
                ('ColorTempWarm', lambda d: d.get('ct') == 370),
                ('ColorTempNeutral', lambda d: d.get('ct') == 250),
                ('ColorTempCool', lambda d: d.get('ct') == 154),
                ('ColorloopOn', lambda d: d.get('effect') == 'colorloop' and d.get('on') is True),
                ('ColorloopOff', lambda d: d.get('effect') == 'none'),
            ):
                b_http.clear()
                r = hub.reply(hub.send(cmd, device_id='hue-1'))
                req = b_http.next_req()
                check(f'{cmd} payload ok', r and r.get('ok') is True and req and check_fn(req[2]))

            # Chunked Transfer-Encoding response
            b_http.chunked = True
            b_http.clear()
            r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
            check('chunked HTTP response handled', r and r.get('ok') is True)
            b_http.chunked = False

            # Connection-close (no Content-Length) response
            b_http.no_clen = True
            b_http.clear()
            r = hub.reply(hub.send('PowerOff', device_id='hue-1'))
            check('connection-close response handled', r and r.get('ok') is True)
            b_http.no_clen = False

            # Raw TCP framing tests (after valid response has populated s_resp)
            raw_cfg = dict(hub.config, port=raw_srv.port, use_tls=False, app_key='testkey123456')

            # 100 Continue followed by 200 OK
            body_ok = b'[{"success":{"on":true}}]'
            raw_srv.payload = (
                b'HTTP/1.1 100 Continue\r\n\r\n'
                b'HTTP/1.1 200 OK\r\nContent-Length: ' + str(len(body_ok)).encode() + b'\r\nConnection: close\r\n\r\n'
                + body_ok
            )
            r = hub.reply(hub.send('PowerOn', device_id='hue-raw', config=raw_cfg))
            check('100 Continue + 200 OK accepted', r and r.get('ok') is True)

            for label, payload in (
                ('truncated Content-Length (no stale s_resp)', b'HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\n[{"success":{"x":1'),
                ('truncated chunked body', b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n19\r\n[{"success":{"on":true}}]\r\n'),
                ('truncated chunked final 0\\r\\n', b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n19\r\n[{"success":{"on":true}}]\r\n0\r\n'),
                ('malformed chunk header 5xyz', b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5xyz\r\nhello\r\n0\r\n\r\n'),
                ('malformed chunk body trailer', b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nhelloXX0\r\n\r\n'),
                ('malformed Content-Length 10abc', b'HTTP/1.1 200 OK\r\nContent-Length: 10abc\r\nConnection: close\r\n\r\n[{"s":123}]'),
                ('>16 KiB Content-Length response', b'HTTP/1.1 200 OK\r\nContent-Length: 20000\r\nConnection: close\r\n\r\n' + b' ' * 20000),
                ('empty {} 200 on PowerOn', b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}'),
            ):
                raw_srv.payload = payload
                r = hub.reply(hub.send('PowerOn', device_id='hue-raw', config=raw_cfg))
                check(f'{label} rejected', r and r.get('ok') is False)

            # Empty {} 200 on PowerToggle must fail (never turn light ON!)
            raw_srv.payload = b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}'
            r = hub.reply(hub.send('PowerToggle', device_id='hue-raw', config=raw_cfg))
            check('PowerToggle on empty {} 200 returns ok:false', r and r.get('ok') is False)

            # Group 0 control + config override app_key
            grp_cfg = {
                'host': '127.0.0.1',
                'port': b_http.port,
                'use_tls': False,
                'target_type': 'group',
                'target_id': '0',
                'app_key': 'testkey123456',
                'transition_ds': 1,
            }
            b_http.clear()
            r = hub.reply(hub.send('PowerOn', device_id='hue-grp', config=grp_cfg))
            req = b_http.next_req()
            check('group 0 uses /groups/0/action and override app_key',
                  r and r.get('ok') is True and req and req[0] == 'PUT'
                  and req[1] == '/api/testkey123456/groups/0/action')

            # Hue JSON error response including > INT_MAX (4294967296 must NOT wrap to 0!)
            for err_t in (3, 4294967296):
                b_http.force_hue_error = (err_t, 'resource, /lights/1, not available')
                r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
                check(f'Hue JSON error type={err_t} returns ok:false',
                      r and r.get('ok') is False and 'Hue error' in r.get('reason', '') and len(r.get('reason', '').encode()) < 128)
            b_http.force_hue_error = None

            # HTTP 500 error
            b_http.force_http_error = 500
            r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
            check('HTTP 500 returns ok:false', r and r.get('ok') is False and '500' in r.get('reason', ''))
            b_http.force_http_error = None

            # Bad JSON body
            b_http.force_bad_json = True
            r = hub.reply(hub.send('PowerOn', device_id='hue-1'))
            check('invalid JSON body returns ok:false', r and r.get('ok') is False)
            b_http.force_bad_json = False

            # Invalid target_id rejected
            bad_cfg = dict(grp_cfg, target_id='../admin')
            r = hub.reply(hub.send('PowerOn', device_id='hue-bad', config=bad_cfg))
            check('invalid target_id rejected', r and r.get('ok') is False)

            # config_changed triggers immediate inventory refresh + group state polling + empty {} marked unavailable
            hits_before = api.hits
            raw_srv.payload = b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}'
            api.set_devices([
                {
                    'id': 'hue-grp-1',
                    'plugin': 'philips-hue',
                    'stateSource': 'plugin',
                    'config': {'host': '127.0.0.1', 'port': b_http.port, 'use_tls': False, 'target_type': 'group', 'target_id': '0', 'app_key': 'testkey123456'},
                },
                {
                    'id': 'hue-empty-1',
                    'plugin': 'philips-hue',
                    'stateSource': 'plugin',
                    'config': {'host': '127.0.0.1', 'port': raw_srv.port, 'use_tls': False, 'target_type': 'light', 'target_id': '1', 'app_key': 'testkey123456'},
                },
            ])
            hub.event('config_changed', {'files': ['devices']})
            check('config_changed refreshes inventory immediately', wait_for(lambda: api.hits > hits_before, 3.0))
            check('group 0 state reported as on (any_on=true)',
                  wait_for(lambda: (hub.read(0.05) or True) and (latest_state(hub, 'hue-grp-1') or {}).get('power') == 'on', 4.0))
            check('empty {} HTTP 200 poll marks device unavailable',
                  wait_for(lambda: (hub.read(0.05) or True) and (latest_state(hub, 'hue-empty-1') or {}).get('available') is False, 4.0))

            # Unreachable bridge port
            dead_port = free_port()
            dead_cfg = dict(grp_cfg, port=dead_port)
            r = hub.reply(hub.send('PowerOn', device_id='hue-dead', config=dead_cfg), timeout=5.0)
            check('unreachable bridge returns ok:false', r and r.get('ok') is False)

            check('HTTP plugin still clean answers', not hub.wrong_answers())
        finally:
            hub.stop()
            raw_srv.close()
            b_http.close()
            api.close()

    # 3. TLS pairing, TOFU pinning, cert mismatch rejection, and empty/corrupt pin fail-closed
    print('[*] HTTPS/TLS pairing, TOFU pin, mismatch, and corrupt pin fail-closed')
    cert_dir1 = os.path.join(WORK, 'cert1')
    cert_dir2 = os.path.join(WORK, 'cert2')
    b_tls1 = FakeHueBridge(use_tls=True, cert_dir=cert_dir1, cert_name='hue_a')
    b_tls1.link_press_after = 0
    with tempfile.TemporaryDirectory(prefix='hng_hue_') as tmp:
        hub_tls = Hub(BIN, tmp, MANIFEST, {
            'host': '127.0.0.1',
            'port': b_tls1.port,
            'use_tls': True,
            'target_type': 'light',
            'target_id': '1',
        })
        try:
            check('TLS plugin started', hub_tls.started)
            if os.path.exists(hub_tls.status_path):
                os.unlink(hub_tls.status_path)
            hub_tls.send('start_pair', action='start_pair', host='127.0.0.1', port=b_tls1.port, use_tls=True, hub_name='TLSBridge')
            st = wait_status(hub_tls.status_path, lambda s: s.get('stage') == 'done', timeout=6.0)
            check('TLS pairing succeeds and pins cert', st and st.get('ok') is True and st.get('stage') == 'done')
            pin_file = os.path.join(hub_tls.data, 'pin_127.0.0.1.txt')
            check('TOFU pin file created', os.path.exists(pin_file))

            # Subsequent TLS command works with pinned cert
            r = hub_tls.reply(hub_tls.send('PowerOn', device_id='hue-tls'))
            check('TLS command succeeds with matching pin', r and r.get('ok') is True)
        finally:
            b_tls1.close()

        # Replace bridge with a different self-signed cert on the SAME host (127.0.0.1)
        b_tls2 = FakeHueBridge(use_tls=True, cert_dir=cert_dir2, cert_name='hue_b')
        try:
            mismatch_cfg = {
                'host': '127.0.0.1',
                'port': b_tls2.port,
                'use_tls': True,
                'target_type': 'light',
                'target_id': '1',
                'app_key': 'testkey123456',
            }
            r = hub_tls.reply(hub_tls.send('PowerOn', device_id='hue-tls', config=mismatch_cfg))
            check('TLS command rejected on certificate mismatch',
                  r and r.get('ok') is False and 'certificate' in r.get('reason', '').lower())

            # Pairing also rejected on certificate mismatch
            if os.path.exists(hub_tls.status_path):
                os.unlink(hub_tls.status_path)
            hub_tls.send('start_pair', action='start_pair', host='127.0.0.1', hub_name='TLSBridge', config=mismatch_cfg)
            st = wait_status(hub_tls.status_path, lambda s: s.get('stage') == 'error', timeout=4.0)
            check('TLS pairing rejected on certificate mismatch', st and st.get('ok') is False and st.get('stage') == 'error')

            # Empty and corrupt pin files must fail closed without re-pinning
            for label, content in (('empty', ''), ('corrupt', 'not-a-valid-sha256-pin')):
                with open(pin_file, 'w') as f:
                    f.write(content)
                r = hub_tls.reply(hub_tls.send('PowerOn', device_id='hue-tls', config=mismatch_cfg))
                check(f'{label} pin file fails closed on command',
                      r and r.get('ok') is False and 'pin' in r.get('reason', '').lower())
                check(f'{label} pin file not overwritten', open(pin_file).read() == content)
            check('TLS plugin log does not contain app_key', b_tls1.issued_key not in open(hub_tls.log_path, errors='replace').read())
        finally:
            hub_tls.stop()
            b_tls2.close()


if __name__ == '__main__':
    run_tests()
    if failures:
        print(f'[-] FAILED ({len(failures)}): {failures}')
        sys.exit(1)
    print('[+] All philips-hue host tests passed')
