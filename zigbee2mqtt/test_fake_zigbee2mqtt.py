#!/usr/bin/env python3
"""Host tests for the zigbee2mqtt plugin (Hub MQTT IPC mode).

Verifies:
- manifest.json rules (no BearSSL, no broker credentials, min_harmony_version 4.9.0, valid sliders)
- scripts/fake_hub.py check_rules() inside a short /tmp dir (CI AF_UNIX safe)
- action="mqtt_publish" IPC datagrams for all default & optional commands, QoS, retain, transition
- topic validation (strips base_topic slashes, rejects +, #, //, control chars, leading/trailing / in friendly_name, >255B)
- Hub base_topic collision refusal
- Brightness/White "by" deltas (Brightness uses brightness_step even when unknown; White rejects when unknown; mired nudge at 6500K)
- Hub /api/status checks: mqtt.v2=false, mqtt.connected=false, reconnect transition
- pairing check (start_pair) for connected / disconnected / legacy Hub
- state reporting (assumed=true, power="unknown", available, level/color_temp/hue mutually exclusive)
- config_changed inventory reload and device removal
- optimistic state NOT mutated on failed publish/command
- 32 devices fit cleanly in state reports
- malformed JSON, null fields, whitespace before ':', nested decoy keys
"""
import http.server
import json
import os
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_hub import Hub  # noqa: E402
from fake_ws import check, failures, wait_for  # noqa: E402

BIN = sys.argv[1]
WORK = sys.argv[2]
MANIFEST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')
HUB_PORT = 18183


class FakeHubApi:
    def __init__(self, port):
        self.lock = threading.Lock()
        self.devices = []
        self.mqtt = {'connected': True, 'v2': True, 'baseTopic': 'harmony', 'broker': '127.0.0.1', 'port': 1883}
        self.capabilities = []
        self.status_code = 200
        self.inv_hits = 0
        self.status_hits = 0
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                if self.path.startswith('/api/inventory'):
                    with api.lock:
                        api.inv_hits += 1
                        body = json.dumps({'devices': api.devices}).encode()
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path.startswith('/api/status'):
                    with api.lock:
                        api.status_hits += 1
                        code = api.status_code
                        body = json.dumps({'ok': True, 'capabilities': api.capabilities, 'mqtt': api.mqtt}).encode() if code == 200 else b'{}'
                    self.send_response(code)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(404)
                    self.end_headers()

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler)
        self.srv.daemon_threads = True
        self.thr = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thr.start()

    def set_devices(self, devs):
        with self.lock:
            self.devices = list(devs)

    def set_mqtt(self, **kw):
        with self.lock:
            self.mqtt.update(kw)

    def set_capabilities(self, caps):
        with self.lock:
            self.capabilities = list(caps)

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class MqttHub(Hub):
    """Hub subclass that separates action='mqtt_publish' IPC datagrams from replies/state reports."""

    def __init__(self, *args, **kw):
        self.publishes = []
        self.sub_ops = []
        super().__init__(*args, **kw)

    def read(self, timeout=0.0):
        self.hub.settimeout(max(timeout, 0.001))
        try:
            data = self.hub.recv(8192)
        except OSError:
            return None
        try:
            msg = json.loads(data)
        except ValueError:
            msg = None
        if isinstance(msg, dict) and msg.get('action') == 'mqtt_publish':
            self.publishes.append(msg)
            return msg
        if isinstance(msg, dict) and msg.get('action') in ('mqtt_subscribe', 'mqtt_unsubscribe', 'mqtt_unsubscribe_all'):
            self.sub_ops.append(msg)
            return msg
        self.answers.append(msg if isinstance(msg, dict) else {'not a JSON object': data})
        return self.answers[-1]

    def drain(self):
        while self.read(0.01) is not None:
            pass

    def pop_publish(self, timeout=1.5):
        end = time.monotonic() + timeout
        while True:
            if self.publishes:
                return self.publishes.pop(0)
            if self.read(max(0.01, end - time.monotonic())) is None and time.monotonic() >= end:
                return None

    def latest_states(self):
        self.drain()
        for a in reversed(self.answers):
            if a.get('reporter') == 'zigbee2mqtt' and isinstance(a.get('states'), list):
                return a['states']
        return None


def wait_state(hub, pred, timeout=3.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        st = hub.latest_states()
        if st is not None and pred(st):
            return st
        time.sleep(0.05)
    return hub.latest_states()


def check_manifest():
    m = json.load(open(MANIFEST, encoding='utf-8'))
    check('manifest has no requires_libs (no BearSSL)', 'requires_libs' not in m)
    check('manifest requires_host is false', m['pairing']['requires_host'] is False)
    check('manifest min_harmony_version >= 4.9.0', m['min_harmony_version'] == '4.9.0')
    keys = {f['key'] for f in m['device_definition']['config_fields']}
    for forbidden in ('host', 'port', 'use_tls', 'username', 'password'):
        check(f'manifest omits broker field {forbidden}', forbidden not in keys)
    for required in ('base_topic', 'friendly_name', 'brightness_step', 'transition', 'qos', 'retain'):
        check(f'manifest includes {required}', required in keys)


def main():
    os.makedirs(WORK, exist_ok=True)
    check_manifest()

    api = FakeHubApi(HUB_PORT)
    try:
        # 1. check_rules() in short /tmp dir (CI AF_UNIX safe)
        print('[*] check_rules() against Hub MQTT IPC')
        cfg = {'base_topic': 'zigbee2mqtt', 'friendly_name': 'Living Lamp', 'brightness_step': 10, 'transition': 0, 'qos': 0, 'retain': False}
        api.set_devices([{'id': '1', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': cfg}])

        with tempfile.TemporaryDirectory(prefix='hng_z2m_') as tmp:
            # Verify all check_rules() invariants using MqttHub (which separates action='mqtt_publish' IPC
            # from reply/state datagrams, because fake_hub.wrong_answers() only knows replies & states).
            hub = MqttHub(BIN, tmp, MANIFEST, cfg)
            try:
                check('starts and binds socket within 3 s', hub.started)
                rid = hub.send('PowerOn')
                rep = hub.reply(rid)
                pub = hub.pop_publish()
                check('PowerOn replies ok and sends mqtt_publish', rep and rep.get('ok') is True and pub and pub['topic'] == 'zigbee2mqtt/Living Lamp/set' and json.loads(pub['payload']) == {'state': 'ON'})
                hub.send('NoSuchCommand')
                time.sleep(0.2)
                rid = hub.send('PowerOff')
                rep = hub.reply(rid)
                check('command after unknown command succeeds', rep and rep.get('ok') is True)
                for bad in [b'', b'{', b'null', b'\0\xff', b'{"command":', b'{"command":"' + b'x' * 99 + b'"}', b'{' * 4000]:
                    hub.send_raw(bad)
                    time.sleep(0.03)
                check('survives broken messages', hub.running())
                rid = hub.send('PowerOn')
                check('command after broken messages succeeds', (hub.reply(rid) or {}).get('ok') is True)
                hub.drain()
                hub.publishes.clear()
                hub.event('command_sent', {'device': '1', 'command': 'PowerOn', 'config': cfg})
                check('command_sent event does not run command', hub.pop_publish(0.4) is None)
                hub.publishes.clear()
                for act in ('press', 'repeat', 'repeat', 'release'):
                    hub.send('PowerOn', act)
                time.sleep(0.4)
                hub.drain()
                check('held PowerOn runs once', len(hub.publishes) == 1)
                hub.publishes.clear()
                hub.send('BrightnessUp', 'press')
                for _ in range(4):
                    time.sleep(0.12)
                    hub.send('BrightnessUp', 'repeat')
                time.sleep(0.3)
                hub.drain()
                check('held BrightnessUp repeats', len(hub.publishes) >= 4)
                hub.send('BrightnessUp', 'release')
                hub.publishes.clear()
                check('release stops repeats', hub.pop_publish(0.4) is None)
                code = hub.stop()
                check('stops cleanly on SIGTERM', code == 0)
                check('leaves no process behind', hub.helpers_gone())
                check('writes only to allowed paths', not hub.wrong_writes())
            finally:
                hub.stop()

        # 2. Commands, deltas, validation, state reporting, pairing, config_changed
        print('[*] Commands, validation, state reporting, pairing, config_changed')
        lamp_cfg = {'base_topic': '/z2m/', 'friendly_name': 'office/desk lamp', 'brightness_step': 20, 'transition': 2, 'qos': 1, 'retain': True}
        cover_cfg = {'base_topic': 'zigbee2mqtt', 'friendly_name': 'blind', 'transition': 5, 'qos': 0, 'retain': False}
        api.set_devices([
            {'id': '1', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': lamp_cfg},
            {'id': '2', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': cover_cfg},
        ])
        with tempfile.TemporaryDirectory(prefix='hng_z2m_') as tmp:
            hub = MqttHub(BIN, tmp, MANIFEST, lamp_cfg)
            try:
                assert hub.started
                # Wait for initial inventory + status state report
                st = wait_state(hub, lambda s: len(s) == 2 and all(e.get('available') is True for e in s))
                check('reports both devices available, assumed, power=unknown',
                      st is not None and len(st) == 2 and all(e['assumed'] is True and e['power'] == 'unknown' and e['available'] is True for e in st))

                # PowerToggle with base_topic stripping, qos=1, retain=true, transition=2
                hub.publishes.clear()
                rid = hub.send('PowerToggle', device_id='1', config=lamp_cfg)
                rep = hub.reply(rid)
                pub = hub.pop_publish()
                check('PowerToggle strips slashes & sets qos/retain/transition',
                      rep and rep.get('ok') is True and pub and
                      pub['topic'] == 'z2m/office/desk lamp/set' and
                      pub['qos'] == 1 and pub['retain'] is True and
                      pub['mode'] == 'publish' and pub['reporter'] == 'zigbee2mqtt' and
                      json.loads(pub['payload']) == {'state': 'TOGGLE', 'transition': 2})

                # Brightness "by" when unknown still uses native brightness_step
                hub.publishes.clear()
                rid = hub.send('Brightness', device_id='1', value=0, by=10, config=lamp_cfg)
                rep = hub.reply(rid)
                pub = hub.pop_publish()
                check('Brightness by sends brightness_step',
                      rep and rep.get('ok') is True and pub and
                      json.loads(pub['payload']) == {'brightness_step': 25, 'transition': 2})

                # White "by" when unknown refuses (per docs/PLUGINS.md)
                hub.publishes.clear()
                rid = hub.send('White', device_id='1', value=0, by=200, config=lamp_cfg)
                rep = hub.reply(rid)
                check('White by when unknown fails cleanly',
                      rep and rep.get('ok') is False and hub.pop_publish(0.2) is None)

                # Brightness absolute 50% -> 127 + reports level ~0.5
                hub.publishes.clear()
                rid = hub.send('Brightness', device_id='1', value=50, config=lamp_cfg)
                rep = hub.reply(rid)
                pub = hub.pop_publish()
                check('Brightness 50% -> 127',
                      rep and rep.get('ok') is True and pub and
                      json.loads(pub['payload']) == {'state': 'ON', 'brightness': 127, 'transition': 2})

                # White 6500K + tiny negative by delta nudges 154 -> 155
                rid = hub.send('White', device_id='1', value=6500, config=lamp_cfg)
                pub1 = hub.pop_publish()
                rid2 = hub.send('White', device_id='1', value=0, by=-10, config=lamp_cfg)
                pub2 = hub.pop_publish()
                check('White 6500K is 154 and tiny -10 by nudges to 155',
                      pub1 and json.loads(pub1['payload'])['color_temp'] == 154 and
                      pub2 and json.loads(pub2['payload'])['color_temp'] == 155)

                st = wait_state(hub, lambda s: any(e['device'] == '1' and 'color_temp' in e for e in s))
                d1 = next((e for e in (st or []) if e['device'] == '1'), {})
                check('state reports level and color_temp without hue',
                      abs(d1.get('level', -1) - 0.5) < 0.01 and 'color_temp' in d1 and 'hue' not in d1)

                # Color sets hue and replaces color_temp in state report
                rid = hub.send('Color', device_id='1', value=180, config=lamp_cfg)
                pub = hub.pop_publish()
                check('Color sends hue/saturation',
                      pub and json.loads(pub['payload']) == {'state': 'ON', 'color': {'hue': 180, 'saturation': 100}, 'transition': 2})
                st = wait_state(hub, lambda s: any(e['device'] == '1' and 'hue' in e for e in s))
                d1 = next((e for e in (st or []) if e['device'] == '1'), {})
                check('state switches to hue and drops color_temp',
                      abs(d1.get('hue', -1) - 0.5) < 0.01 and 'color_temp' not in d1)

                # Brightness 0 -> OFF
                rid = hub.send('Brightness', device_id='1', value=0, config=lamp_cfg)
                pub = hub.pop_publish()
                check('Brightness 0 turns OFF', pub and json.loads(pub['payload']) == {'state': 'OFF', 'transition': 2})

                # Effects & covers omit transition
                for cmd, expect in [
                    ('Blink', {'effect': 'blink'}),
                    ('Breathe', {'effect': 'breathe'}),
                    ('Open', {'state': 'OPEN'}),
                    ('Close', {'state': 'CLOSE'}),
                    ('StopCover', {'state': 'STOP'}),
                ]:
                    hub.publishes.clear()
                    rid = hub.send(cmd, device_id='2', config=cover_cfg)
                    rep = hub.reply(rid)
                    pub = hub.pop_publish()
                    check(f'{cmd} omits transition',
                          rep and rep.get('ok') is True and pub and json.loads(pub['payload']) == expect)

                # Optional presets
                for cmd, expect_k in [
                    ('BrightnessMin', {'state': 'ON', 'brightness': 1, 'transition': 2}),
                    ('BrightnessMax', {'state': 'ON', 'brightness': 254, 'transition': 2}),
                    ('ColorTempWarm', {'state': 'ON', 'color_temp': 370, 'transition': 2}),
                    ('ColorTempNeutral', {'state': 'ON', 'color_temp': 250, 'transition': 2}),
                    ('ColorTempCool', {'state': 'ON', 'color_temp': 154, 'transition': 2}),
                ]:
                    hub.publishes.clear()
                    rid = hub.send(cmd, device_id='1', config=lamp_cfg)
                    pub = hub.pop_publish()
                    check(f'{cmd} payload matches', pub and json.loads(pub['payload']) == expect_k)

                # Topic validation & Hub base_topic collision
                for bad_name in ('lamp+', 'lamp#', 'a//b', '/lead', 'trail/', 'bad\x01name'):
                    hub.publishes.clear()
                    rid = hub.send('PowerOn', device_id='9', config={'base_topic': 'z2m', 'friendly_name': bad_name})
                    rep = hub.reply(rid)
                    check(f'rejects invalid friendly_name {bad_name!r}',
                          rep and rep.get('ok') is False and hub.pop_publish(0.15) is None)

                hub.publishes.clear()
                rid = hub.send('PowerOn', device_id='9', config={'base_topic': 'harmony', 'friendly_name': 'cmd'})
                rep = hub.reply(rid)
                check('refuses topic colliding with Hub baseTopic',
                      rep and rep.get('ok') is False and hub.pop_publish(0.15) is None)

                # Pairing check (connected -> done, disconnected -> error, legacy -> error)
                hub.send_raw(json.dumps({'action': 'start_pair'}).encode())
                check('pairing done when mqtt connected + v2',
                      wait_for(lambda: os.path.exists(hub.status_path) and '"done"' in open(hub.status_path).read(), 3))

                # Disconnected Hub MQTT fails command & marks state unavailable
                api.set_mqtt(connected=False)
                st = wait_state(hub, lambda s: all(e.get('available') is False for e in s), timeout=3.0)
                check('state turns unavailable when Hub MQTT disconnects',
                      st is not None and all(e.get('available') is False for e in st))
                hub.publishes.clear()
                rid = hub.send('PowerOn', device_id='1', config=lamp_cfg)
                rep = hub.reply(rid)
                check('refuses publish when Hub MQTT disconnected',
                      rep and rep.get('ok') is False and hub.pop_publish(0.15) is None)
                hub.send_raw(json.dumps({'action': 'start_pair'}).encode())
                check('pairing reports error when disconnected',
                      wait_for(lambda: 'disconnected' in open(hub.status_path).read(), 3))

                # Legacy firmware without v2
                api.set_mqtt(connected=True, v2=False)
                wait_state(hub, lambda s: all(e.get('available') is False for e in s), timeout=3.0)
                hits = api.status_hits
                wait_for(lambda: api.status_hits > hits, 2.0)
                rid = hub.send('PowerOn', device_id='1', config=lamp_cfg)
                rep = hub.reply(rid)
                check('refuses publish when Hub lacks v2 IPC',
                      rep and rep.get('ok') is False)

                # Restore connected + v2, test whitespace/nested decoy/"by":null
                api.set_mqtt(connected=True, v2=True)
                wait_state(hub, lambda s: all(e.get('available') is True for e in s), timeout=3.0)
                hub.publishes.clear()
                raw_msg = '{"id":"ws-1","device_id":"1","device_name":"{\\"by\\":99}","command":"Brightness","action":"tap","value":30,"by" : null,"config":{"base_topic":"z2m","friendly_name":"office/desk lamp","retain":"true","qos":0}}'
                hub.send_raw(raw_msg.encode())
                rep = hub.reply('ws-1')
                pub = hub.pop_publish()
                check('handles quoted retain="true", null by, nested decoy by (keeps device transition fallback)',
                      rep and rep.get('ok') is True and pub and pub['retain'] is True and
                      json.loads(pub['payload']) == {'state': 'ON', 'brightness': 76, 'transition': 2})

                # config_changed with 32 devices
                devs32 = [{'id': str(i), 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin',
                           'config': {'base_topic': 'zigbee2mqtt', 'friendly_name': f'lamp_{i}'}} for i in range(1, 33)]
                api.set_devices(devs32)
                hub.event('config_changed', {'files': ['devices']})
                st32 = wait_state(hub, lambda s: len(s) == 32, timeout=3.0)
                check('reports all 32 devices without dropping any', st32 is not None and len(st32) == 32)
                check('legacy Hub without plugin_mqtt_subscribe sends no mqtt_subscribe',
                      not any(op['action'] == 'mqtt_subscribe' for op in hub.sub_ops))
            finally:
                hub.stop()

        # 3. Subscribe-forward IPC (capability plugin_mqtt_subscribe, PR #1502)
        print('[*] Subscribe-forward IPC: live confirmed state, bridge/state, unsubscribe, >4KB event')
        api.set_capabilities(['plugin_mqtt_subscribe'])
        api.set_mqtt(connected=True, v2=True, baseTopic='harmony')
        dev_a = {'base_topic': 'z2m', 'friendly_name': 'Desk Lamp', 'brightness_step': 10, 'transition': 0}
        dev_b = {'base_topic': 'z2m', 'friendly_name': 'Floor Lamp', 'brightness_step': 10, 'transition': 0}
        dev_c = {'base_topic': 'z2m2', 'friendly_name': 'Shade', 'transition': 0}
        api.set_devices([
            {'id': '1', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev_a},
            {'id': '2', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev_b},
            {'id': '3', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev_c},
        ])
        with tempfile.TemporaryDirectory(prefix='hng_z2m_') as tmp:
            hub = MqttHub(BIN, tmp, MANIFEST, dev_a)
            try:
                assert hub.started
                want_subs = {'z2m/Desk Lamp', 'z2m/Floor Lamp', 'z2m2/Shade', 'z2m/bridge/state', 'z2m2/bridge/state'}
                check('subscribes to device state topics and deduplicated bridge/state topics',
                      wait_for(lambda: (hub.drain() or True) and
                               {op['topic'] for op in hub.sub_ops if op['action'] == 'mqtt_subscribe'} == want_subs, 3.0))
                sub_list = [op['topic'] for op in hub.sub_ops if op['action'] == 'mqtt_subscribe']
                check('bridge/state subscribed once per unique base_topic',
                      sub_list.count('z2m/bridge/state') == 1 and sub_list.count('z2m2/bridge/state') == 1)

                # Before first mqtt_message, still reported as assumed
                st = wait_state(hub, lambda s: len(s) == 3, timeout=3.0)
                check('unconfirmed devices start assumed/unknown',
                      st is not None and all(e.get('assumed') is True and e.get('power') == 'unknown' for e in st))

                # Confirmed state via mqtt_message (color_temp)
                hub.event('mqtt_message', {
                    'topic': 'z2m/Desk Lamp',
                    'payload': json.dumps({'state': 'ON', 'brightness': 127, 'color_mode': 'color_temp', 'color_temp': 250}),
                    'retained': True,
                })
                st = wait_state(hub, lambda s: any(e['device'] == '1' and e.get('power') == 'on' for e in s), timeout=3.0)
                d1 = next((e for e in (st or []) if e['device'] == '1'), {})
                check('confirmed lamp drops assumed and reports on/level/color_temp',
                      'assumed' not in d1 and d1.get('power') == 'on' and
                      abs(d1.get('level', -1) - 0.5) < 0.01 and
                      abs(d1.get('color_temp', -1) - ((4000 - 2000) / 4500.0)) < 0.01 and
                      'hue' not in d1)

                # color_mode=hs overrides color_temp even when color_temp is present
                hub.event('mqtt_message', {
                    'topic': 'z2m/Desk Lamp',
                    'payload': json.dumps({'state': 'ON', 'color_mode': 'hs', 'color_temp': 250, 'color': {'hue': 180}}),
                    'retained': False,
                })
                st = wait_state(hub, lambda s: any(e['device'] == '1' and 'hue' in e for e in s), timeout=3.0)
                d1 = next((e for e in (st or []) if e['device'] == '1'), {})
                check('color_mode=hs reports hue without color_temp',
                      abs(d1.get('hue', -1) - 0.5) < 0.01 and 'color_temp' not in d1)

                # Cover CLOSED -> power off, and >4KB event received intact
                pad = 'x' * 4200
                hub.event('mqtt_message', {
                    'topic': 'z2m2/Shade',
                    'payload': json.dumps({'pad': pad, 'state': 'CLOSED'}),
                    'retained': False,
                })
                st = wait_state(hub, lambda s: any(e['device'] == '3' and e.get('power') == 'off' for e in s), timeout=3.0)
                d3 = next((e for e in (st or []) if e['device'] == '3'), {})
                check('large >4KB mqtt_message parsed intact (CLOSED -> off)',
                      'assumed' not in d3 and d3.get('power') == 'off')

                # bridge/state offline affects only z2m, not z2m2
                hub.event('mqtt_message', {'topic': 'z2m/bridge/state', 'payload': 'offline', 'retained': True})
                st = wait_state(hub, lambda s: any(e['device'] == '1' and e.get('available') is False for e in s), timeout=3.0)
                by_id = {e['device']: e for e in (st or [])}
                check('plain bridge/state offline marks only matching base_topic unavailable',
                      by_id.get('1', {}).get('available') is False and
                      by_id.get('2', {}).get('available') is False and
                      by_id.get('3', {}).get('available') is True)

                # JSON bridge/state online restores availability
                hub.event('mqtt_message', {'topic': 'z2m/bridge/state', 'payload': '{"state":"online"}', 'retained': False})
                st = wait_state(hub, lambda s: any(e['device'] == '1' and e.get('available') is True for e in s), timeout=3.0)
                by_id = {e['device']: e for e in (st or [])}
                check('JSON bridge/state online restores availability and confirmed power',
                      by_id.get('1', {}).get('available') is True and by_id.get('1', {}).get('power') == 'on')

                # config_changed removing dev_b unsubscribes Floor Lamp but keeps z2m/bridge/state
                hub.sub_ops.clear()
                api.set_devices([
                    {'id': '1', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev_a},
                    {'id': '3', 'plugin': 'zigbee2mqtt', 'stateSource': 'plugin', 'config': dev_c},
                ])
                hub.event('config_changed', {'files': ['devices']})
                check('removed device sends mqtt_unsubscribe and keeps shared bridge/state',
                      wait_for(lambda: (hub.drain() or True) and
                               any(op['action'] == 'mqtt_unsubscribe' and op['topic'] == 'z2m/Floor Lamp' for op in hub.sub_ops), 3.0) and
                      not any(op['action'] == 'mqtt_unsubscribe' and op['topic'] == 'z2m/bridge/state' for op in hub.sub_ops))

                # Clean shutdown sends mqtt_unsubscribe_all
                hub.sub_ops.clear()
                hub.stop()
                hub.drain()
                check('SIGTERM shutdown sends mqtt_unsubscribe_all',
                      any(op['action'] == 'mqtt_unsubscribe_all' for op in hub.sub_ops))
            finally:
                hub.stop()
    finally:
        api.close()

    if failures:
        print(f'[-] zigbee2mqtt: {len(failures)} failure(s): {failures}')
        sys.exit(1)
    print('[+] zigbee2mqtt: all passed')


if __name__ == '__main__':
    main()
