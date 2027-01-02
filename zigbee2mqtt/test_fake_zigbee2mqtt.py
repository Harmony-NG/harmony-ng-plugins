#!/usr/bin/env python3
"""zigbee2mqtt against fake MQTT 3.1.1 brokers (plain TCP and TLS with self-signed cert)
and a fake Hub (inventory HTTP server + command/event/report datagram sockets).
Usage: test_fake_zigbee2mqtt.py <binary> <work dir>"""
import http.server
import json
import os
import queue
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
sys.stdout.reconfigure(line_buffering=True)
from fake_ws import check, failures, wait_for  # noqa: E402
from fake_hub import Hub, check_rules  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
MANIFEST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')
HUB_PORT = int(os.environ.get('HUB_PORT', '18183'))
os.makedirs(WORK, exist_ok=True)


def mqtt_encode_len(n):
    out = bytearray()
    while True:
        b = n % 128
        n //= 128
        if n > 0:
            b |= 0x80
        out.append(b)
        if n == 0:
            break
    return bytes(out)


def mqtt_decode_len(buf, off):
    mult, val, i = 1, 0, off
    while i < len(buf) and i - off < 4:
        b = buf[i]
        val += (b & 0x7F) * mult
        if not (b & 0x80):
            return val, (i - off + 1)
        mult *= 128
        i += 1
    if i - off >= 4:
        return -1, 0
    return None, 0


def mqtt_str(s):
    b = s.encode('utf-8')
    return struct.pack('>H', len(b)) + b


def read_utf8(body, pos):
    if pos + 2 > len(body):
        return None, pos
    ln = struct.unpack('>H', body[pos:pos + 2])[0]
    pos += 2
    if pos + ln > len(body):
        return None, pos
    return body[pos:pos + ln].decode('utf-8', errors='replace'), pos + ln


def build_publish(topic, payload, qos=0, pid=1):
    tb = mqtt_str(topic)
    pb = payload.encode('utf-8') if isinstance(payload, str) else payload
    body = tb + (struct.pack('>H', pid) if qos else b'') + pb
    hdr = bytes([0x30 | (qos << 1)]) + mqtt_encode_len(len(body))
    return hdr + body


def make_cert(name):
    key = os.path.join(WORK, f'{name}.key')
    cert = os.path.join(WORK, f'{name}.crt')
    subprocess.run([
        'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
        '-keyout', key, '-out', cert, '-days', '1', '-subj', f'/CN={name}',
    ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return cert, key


class FakeMqttBroker:
    def __init__(self, tls=None, username=None, password=None):
        self.tls = tls  # (cert, key) or None
        self.username = username
        self.password = password
        self.lock = threading.Lock()
        self.connects = []
        self.subscriptions = []
        self.publishes = []
        self.pubacks = []
        self.pings = 0
        self.disconnects = 0
        self.pub_q = queue.Queue()
        self.conns = []
        self.fragment = False
        self.send_malformed = False
        self.echo_state = True
        self.drop_next_connect = False
        self.raw_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.raw_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.raw_sock.bind(('127.0.0.1', 0))
        self.port = self.raw_sock.getsockname()[1]
        self.raw_sock.listen(16)
        self.raw_sock.settimeout(0.2)
        self.stop_ev = threading.Event()
        self.ctx = None
        if tls:
            self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            self.ctx.load_cert_chain(tls[0], tls[1])
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self.stop_ev.is_set():
            try:
                raw, _ = self.raw_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_conn, args=(raw,), daemon=True).start()

    def _send(self, conn, data):
        if self.fragment:
            for i in range(len(data)):
                conn.sendall(data[i:i + 1])
                time.sleep(0.002)
        else:
            conn.sendall(data)

    def broadcast(self, topic, payload, qos=0, pid=1):
        pkt = build_publish(topic, payload, qos=qos, pid=pid)
        with self.lock:
            targets = list(self.conns)
        for c in targets:
            try:
                self._send(c, pkt)
            except OSError:
                pass

    def close_all(self):
        with self.lock:
            targets = list(self.conns)
            self.conns.clear()
        for c in targets:
            try:
                c.close()
            except OSError:
                pass

    def stop(self):
        self.stop_ev.set()
        self.close_all()
        try:
            self.raw_sock.close()
        except OSError:
            pass

    def _handle_conn(self, raw):
        raw.settimeout(1.0)
        conn = raw
        try:
            if self.ctx:
                conn = self.ctx.wrap_socket(raw, server_side=True)
        except Exception:
            try:
                raw.close()
            except OSError:
                pass
            return

        buf = bytearray()
        registered = False
        try:
            while not self.stop_ev.is_set():
                try:
                    data = conn.recv(4096)
                except socket.timeout:
                    continue
                if not data:
                    break
                buf.extend(data)
                while len(buf) >= 2:
                    rem, hlen = mqtt_decode_len(buf, 1)
                    if rem is None:
                        break
                    if rem < 0:
                        return
                    total = 1 + hlen + rem
                    if len(buf) < total:
                        break
                    ptype = buf[0] >> 4
                    flags = buf[0] & 0x0F
                    body = bytes(buf[1 + hlen:total])
                    del buf[:total]

                    if ptype == 1:  # CONNECT
                        proto, pos = read_utf8(body, 0)
                        if proto != 'MQTT' or pos + 4 > len(body):
                            return
                        level = body[pos]
                        cflags = body[pos + 1]
                        keepalive = struct.unpack('>H', body[pos + 2:pos + 4])[0]
                        pos += 4
                        cid, pos = read_utf8(body, pos)
                        uname = pwd = None
                        if cflags & 0x80:
                            uname, pos = read_utf8(body, pos)
                        if cflags & 0x40:
                            pwd, pos = read_utf8(body, pos)
                        with self.lock:
                            self.connects.append({
                                'proto': proto, 'level': level, 'flags': cflags,
                                'keepalive': keepalive, 'client_id': cid,
                                'username': uname, 'password': pwd,
                            })
                        if self.drop_next_connect:
                            self.drop_next_connect = False
                            return
                        if self.username is not None or self.password is not None:
                            if uname != self.username or pwd != self.password:
                                self._send(conn, b'\x20\x02\x00\x04')
                                return
                        if self.send_malformed:
                            self.send_malformed = False
                            self._send(conn, b'\x20\x02\x00\x00\xFF\x80\x80\x80\x80\x01')
                            return
                        self._send(conn, b'\x20\x02\x00\x00')
                        with self.lock:
                            self.conns.append(conn)
                            registered = True
                    elif ptype == 8:  # SUBSCRIBE
                        pid = struct.unpack('>H', body[:2])[0]
                        pos = 2
                        rcs = bytearray()
                        while pos < len(body):
                            topic, pos = read_utf8(body, pos)
                            qos = body[pos]
                            pos += 1
                            with self.lock:
                                self.subscriptions.append((topic, qos))
                            rcs.append(0)
                        pkt = bytes([0x90]) + mqtt_encode_len(2 + len(rcs)) + struct.pack('>H', pid) + bytes(rcs)
                        self._send(conn, pkt)
                    elif ptype == 3:  # PUBLISH
                        qos = (flags >> 1) & 0x03
                        topic, pos = read_utf8(body, 0)
                        if qos:
                            pid = struct.unpack('>H', body[pos:pos + 2])[0]
                            pos += 2
                            self._send(conn, b'\x40\x02' + struct.pack('>H', pid))
                        payload = body[pos:].decode('utf-8', errors='replace')
                        rec = (topic, payload)
                        with self.lock:
                            self.publishes.append(rec)
                        self.pub_q.put(rec)
                        if self.echo_state and topic.endswith('/set'):
                            state_topic = topic[:-4]
                            try:
                                j = json.loads(payload)
                                st = {}
                                if 'state' in j and j['state'] in ('ON', 'OFF'):
                                    st['state'] = j['state']
                                if 'brightness' in j:
                                    st['brightness'] = j['brightness']
                                if 'color_temp' in j:
                                    st['color_temp'] = j['color_temp']
                                if st:
                                    self._send(conn, build_publish(state_topic, json.dumps(st)))
                            except ValueError:
                                pass
                    elif ptype == 4:  # PUBACK
                        pid = struct.unpack('>H', body[:2])[0]
                        with self.lock:
                            self.pubacks.append(pid)
                    elif ptype == 12:  # PINGREQ
                        with self.lock:
                            self.pings += 1
                        self._send(conn, b'\xD0\x00')
                    elif ptype == 14:  # DISCONNECT
                        with self.lock:
                            self.disconnects += 1
                        return
        except OSError:
            pass
        finally:
            if registered:
                with self.lock:
                    if conn in self.conns:
                        self.conns.remove(conn)
            try:
                conn.close()
            except OSError:
                pass

    def next_pub(self, timeout=2.0):
        try:
            return self.pub_q.get(timeout=timeout)
        except queue.Empty:
            return None

    def drain(self):
        while True:
            try:
                self.pub_q.get_nowait()
            except queue.Empty:
                break


class FakeInventory:
    def __init__(self, port):
        self.devices = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == '/api/inventory':
                    body = json.dumps({'devices': outer.devices}).encode()
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

            def log_message(self, *args):
                pass

        self.srv = http.server.HTTPServer(('127.0.0.1', port), Handler)
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()

    def stop(self):
        self.srv.shutdown()
        self.srv.server_close()


def read_status():
    p = '/tmp/plugins/zigbee2mqtt.status'
    if not os.path.exists(p):
        return None
    with open(p) as f:
        return json.load(f)


def latest_state(hub, dev_id):
    while hub.read(0.01):
        pass
    for a in reversed(hub.answers):
        if 'states' in a:
            for s in a['states']:
                if s.get('device') == dev_id:
                    return s
    return None


def main():
    inv = FakeInventory(HUB_PORT)
    cert1, key1 = make_cert('z2m-broker-1')
    cert2, key2 = make_cert('z2m-broker-2')
    broker = FakeMqttBroker(username='alice', password='secret-test-password')
    tls_broker = FakeMqttBroker(tls=(cert1, key1))
    try:
        # 1. Standard Hub plugin rules check
        print('[*] check_rules')
        cfg = {
            'host': '127.0.0.1', 'port': broker.port, 'use_tls': False,
            'username': 'alice', 'password': 'secret-test-password',
            'base_topic': 'zigbee2mqtt', 'friendly_name': 'Desk Lamp',
            'brightness_step': 10, 'transition': 0,
        }
        check_rules(BIN, os.path.join(WORK, 'rules'), MANIFEST, cfg,
                    key='PowerOn', seen=broker.next_pub, once='PowerOn', hold='BrightnessUp')

        # 2. Full functional test (shared broker, commands, deltas, bridge/state, QoS1, config_changed, fragment, malformed, reconnect, pairing)
        print('[*] functional TCP tests')
        broker.connects.clear()
        broker.subscriptions.clear()
        broker.publishes.clear()
        broker.pubacks.clear()
        broker.pings = 0
        broker.drain()

        dev1_cfg = dict(cfg, friendly_name='Living Room Lamp', transition=2)
        dev2_cfg = dict(cfg, friendly_name='Kitchen Plug', transition=0)
        inv.devices = [
            {'id': 'd1', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev1_cfg},
            {'id': 'd2', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev2_cfg},
        ]
        work_main = os.path.join(WORK, 'main')
        hub = Hub(BIN, work_main, MANIFEST, dev1_cfg)
        try:
            check('connected to broker with MQTT 3.1.1',
                  wait_for(lambda: len(broker.connects) >= 1, 3))
            c0 = broker.connects[0]
            check('MQTT 3.1.1 protocol & clean session',
                  c0['proto'] == 'MQTT' and c0['level'] == 4 and (c0['flags'] & 0x02) != 0)
            check('client id starts with harmony-ng-z2m-',
                  c0['client_id'].startswith('harmony-ng-z2m-'))
            check('subscribed to both devices and bridge/state',
                  wait_for(lambda: {'zigbee2mqtt/Living Room Lamp',
                                    'zigbee2mqtt/Kitchen Plug',
                                    'zigbee2mqtt/bridge/state'}.issubset(
                                        {t for t, _ in broker.subscriptions}), 3))
            check('two devices share ONE broker connection', len(broker.connects) == 1)

            # Verify password is NEVER logged
            with open(hub.log_path, errors='replace') as f:
                log_txt = f.read()
            check('password never logged', 'secret-test-password' not in log_txt)

            # Bridge online + state updates (including invalid JSON + QoS 1)
            broker.broadcast('zigbee2mqtt/bridge/state', 'online')
            broker.broadcast('zigbee2mqtt/Living Room Lamp', '{not valid json')
            broker.broadcast('zigbee2mqtt/Living Room Lamp',
                             '{"state":"ON","brightness":127,"color_temp":250,"update":{"state":"idle"}}',
                             qos=1, pid=42)
            check('PUBACK sent for incoming QoS 1 PUBLISH',
                  wait_for(lambda: 42 in broker.pubacks, 2))
            check('reports available=true and power=on',
                  wait_for(lambda: (s := latest_state(hub, 'd1')) and s['available'] and s['power'] == 'on', 3))

            # Bridge offline (JSON form)
            broker.broadcast('zigbee2mqtt/bridge/state', '{"state":"offline"}')
            check('bridge offline reports available=false',
                  wait_for(lambda: (s := latest_state(hub, 'd1')) and not s['available'], 3))
            broker.broadcast('zigbee2mqtt/bridge/state', '{"state":"online"}')
            check('bridge online again reports available=true',
                  wait_for(lambda: (s := latest_state(hub, 'd1')) and s['available'], 3))

            # Default & optional commands
            def send_expect(cmd, topic, expected, **kw):
                broker.drain()
                rid = hub.send(cmd, **kw)
                rep = hub.reply(rid, timeout=3)
                pub = broker.next_pub(timeout=2)
                ok = bool(rep and rep.get('ok') is True and pub and pub[0] == topic and json.loads(pub[1]) == expected)
                check(f'{cmd} -> {expected}', ok)
                if not ok:
                    print(f'   got rep={rep} pub={pub}')

            t1 = 'zigbee2mqtt/Living Room Lamp/set'
            t2 = 'zigbee2mqtt/Kitchen Plug/set'
            send_expect('PowerOn', t1, {'state': 'ON', 'transition': 2})
            send_expect('PowerOff', t1, {'state': 'OFF', 'transition': 2})
            send_expect('PowerToggle', t1, {'state': 'TOGGLE', 'transition': 2})
            send_expect('Brightness', t1, {'state': 'OFF', 'transition': 2}, value=0)
            send_expect('Brightness', t1, {'state': 'ON', 'brightness': 127, 'transition': 2}, value=50)
            send_expect('Brightness', t1, {'state': 'ON', 'brightness': 152, 'transition': 2}, by=10)
            send_expect('BrightnessUp', t1, {'brightness_step': 25, 'transition': 2}, action='press')
            send_expect('BrightnessDown', t1, {'brightness_step': -25, 'transition': 2}, action='press')
            send_expect('White', t1, {'state': 'ON', 'color_temp': 250, 'transition': 2}, value=4000)
            send_expect('White', t1, {'state': 'ON', 'color_temp': 222, 'transition': 2}, by=500)
            send_expect('Color', t1, {'state': 'ON', 'color': {'hue': 120, 'saturation': 100}, 'transition': 2}, value=120)
            send_expect('BrightnessMin', t1, {'state': 'ON', 'brightness': 1, 'transition': 2})
            send_expect('BrightnessMax', t1, {'state': 'ON', 'brightness': 254, 'transition': 2})
            send_expect('ColorTempWarm', t1, {'state': 'ON', 'color_temp': 370, 'transition': 2})
            send_expect('ColorTempNeutral', t1, {'state': 'ON', 'color_temp': 250, 'transition': 2})
            send_expect('ColorTempCool', t1, {'state': 'ON', 'color_temp': 153, 'transition': 2})
            send_expect('Blink', t1, {'effect': 'blink'})
            send_expect('Breathe', t1, {'effect': 'breathe'})
            send_expect('Open', t1, {'state': 'OPEN'})
            send_expect('Close', t1, {'state': 'CLOSE'})
            send_expect('StopCover', t1, {'state': 'STOP'})
            send_expect('PowerOn', t2, {'state': 'ON'}, device_id='d2', config=dev2_cfg)

            # PINGREQ/PINGRESP
            check('sends PINGREQ and receives PINGRESP',
                  wait_for(lambda: broker.pings >= 1, 5))

            # config_changed adds a 3rd device on the same broker immediately
            dev3_cfg = dict(cfg, friendly_name='Bedroom Spot', transition=0)
            inv.devices.append({'id': 'd3', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev3_cfg})
            hub.event('config_changed', {'files': ['devices']})
            check('config_changed subscribes new device immediately',
                  wait_for(lambda: 'zigbee2mqtt/Bedroom Spot' in {t for t, _ in broker.subscriptions}, 2))

            # Fragmented broker frames + reconnect after malformed packet
            broker.fragment = True
            broker.broadcast('zigbee2mqtt/Kitchen Plug', '{"state":"OFF"}')
            check('handles fragmented PUBLISH',
                  wait_for(lambda: (s := latest_state(hub, 'd2')) and s['power'] == 'off', 3))
            broker.fragment = False

            prev_conn = len(broker.connects)
            broker.send_malformed = True
            broker.close_all()
            check('reconnects after disconnect & malformed packet',
                  wait_for(lambda: len(broker.connects) >= prev_conn + 2, 5))
            # Verify command works after reconnect
            send_expect('PowerOn', t2, {'state': 'ON'}, device_id='d2', config=dev2_cfg)

            # Pairing check: valid credentials
            if os.path.exists(hub.status_path):
                os.unlink(hub.status_path)
            hub.send('pair', action='start_pair', config=cfg)
            check('pairing succeeds with valid credentials',
                  wait_for(lambda: (st := read_status()) and st.get('ok') is True and st.get('stage') == 'done', 3))
            with open(hub.status_path) as f:
                check('password never written to status file', 'secret-test-password' not in f.read())

            # Pairing check: bad credentials rejected
            os.unlink(hub.status_path)
            bad_cfg = dict(cfg, password='wrong-password')
            hub.send('pair', action='start_pair', config=bad_cfg)
            check('pairing rejects bad credentials',
                  wait_for(lambda: (st := read_status()) and st.get('ok') is False and st.get('stage') == 'error', 3))

            # Command with rejected credentials replies ok=false cleanly
            rid = hub.send('PowerOn', device_id='d_bad', config=bad_cfg)
            rep = hub.reply(rid, timeout=4)
            check('command with rejected credentials replies ok=false',
                  bool(rep and rep.get('ok') is False and rep.get('reason')))
        finally:
            hub.stop()

        # 3. TLS + TOFU pinning test
        print('[*] TLS + TOFU pin tests')
        tls_cfg = {
            'host': '127.0.0.1', 'port': tls_broker.port, 'use_tls': True,
            'base_topic': 'zigbee2mqtt', 'friendly_name': 'TLS Bulb',
        }
        inv.devices = [{'id': 'dtls', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': tls_cfg}]
        work_tls = os.path.join(WORK, 'tls')
        hub_tls = Hub(BIN, work_tls, MANIFEST, tls_cfg)
        try:
            tls_broker.drain()
            rid = hub_tls.send('PowerOn', device_id='dtls', config=tls_cfg)
            rep = hub_tls.reply(rid, timeout=4)
            pub = tls_broker.next_pub(timeout=2)
            check('TLS connect + publish works',
                  bool(rep and rep.get('ok') is True and pub and pub[0] == 'zigbee2mqtt/TLS Bulb/set'))
            pin_file = os.path.join(hub_tls.data, f'pin-127.0.0.1-{tls_broker.port}')
            check('TLS TOFU pin file created', os.path.exists(pin_file))
        finally:
            hub_tls.stop()

        # Restart with a DIFFERENT cert on the same host:port -> must be refused!
        bad_tls_broker = FakeMqttBroker(tls=(cert2, key2))
        try:
            pin_old = os.path.join(work_tls, 'data', f'pin-127.0.0.1-{tls_broker.port}')
            pin_new = os.path.join(work_tls, 'data', f'pin-127.0.0.1-{bad_tls_broker.port}')
            with open(pin_old) as src, open(pin_new, 'w') as dst:
                dst.write(src.read())
            bad_tls_cfg = dict(tls_cfg, port=bad_tls_broker.port)
            inv.devices = [{'id': 'dtls', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': bad_tls_cfg}]
            hub_tls2 = Hub(BIN, work_tls, MANIFEST, bad_tls_cfg)
            try:
                rid = hub_tls2.send('PowerOn', device_id='dtls', config=bad_tls_cfg)
                rep = hub_tls2.reply(rid, timeout=4)
                check('TLS rejects changed certificate key',
                      bool(rep and rep.get('ok') is False and 'TLS' in rep.get('reason', '')))
            finally:
                hub_tls2.stop()
        finally:
            bad_tls_broker.stop()

        # Verify password not in main log at the end either
        with open(os.path.join(work_main, 'plugin.log'), errors='replace') as f:
            txt = f.read()
        check('no passwords in final plugin log',
              'secret-test-password' not in txt and 'wrong-password' not in txt)
    finally:
        broker.stop()
        tls_broker.stop()
        inv.stop()

    print(f'[+] test_fake_zigbee2mqtt done (failures={failures})')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
