#!/usr/bin/env python3
"""device_templates.py refuses what the Hub would drop: run from run_host_tests.sh."""
import copy
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import device_templates as dt  # noqa: E402

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# Self-contained fixture so refusal checks stay decoupled from any shipped template.
path = 'test-fixture.json'
good = {
    'schema': 1,
    'id': 'test-fixture',
    'name': 'Test Fixture',
    'manufacturer': 'Test',
    'model': 'Model 1',
    'transports': {
        'tcp': {'label': 'TCP', 'default': True, 'connection': {'netHost': '{{host}}', 'netPort': 23}},
        'http': {'label': 'HTTP', 'connection': {'netHost': '{{host}}', 'netPort': 8080}},
        'ir': {'label': 'IR'},
    },
    'setup': {
        'fields': [{'key': 'host', 'label': 'IP address', 'type': 'string', 'required': True}],
    },
    'commands': [
        {'name': 'PowerOn', 'transport': 'tcp', 'tcpPayload': 'PWON\\r'},
        {'name': 'PowerOn', 'transport': 'http', 'httpPath': '/power/on'},
    ],
}
assert dt.check(path, good, {'sony-bravia'}) == [], 'the fixture passes'

bad_cases = {
    'unknown transport': lambda t: t['transports'].update({'fax': {}}),
    'no default transport': lambda t: [v.pop('default', None) for v in t['transports'].values()],
    'placeholder without field': lambda t: t['transports']['tcp']['connection'].update({'netHost': '{{ip}}'}),
    'bad hex': lambda t: t['commands'][0].update({'tcpFormat': 'hex', 'tcpPayload': '0G'}),
    'path without slash': lambda t: t['commands'].append({'name': 'X', 'transport': 'http', 'httpPath': 'x'}),
    'reserved header': lambda t: t['commands'].append({'name': 'Y', 'transport': 'http', 'httpPath': '/',
                                                        'httpHeaders': [{'name': 'Host', 'value': 'a'}]}),
    'body too long': lambda t: t['commands'].append({'name': 'Z', 'transport': 'http', 'httpPath': '/',
                                                      'httpBody': 'x' * 2049}),
    'command transport not listed': lambda t: t['commands'].append({'name': 'W', 'transport': 'mqtt'}),
    'unknown plugin': lambda t: t['transports'].update({'plugin': {'id': 'nope'}}),
    'duplicate name and transport': lambda t: t['commands'].append(dict(t['commands'][0])),
}
for what, mutate in bad_cases.items():
    t = copy.deepcopy(good)
    mutate(t)
    assert dt.check(path, t, {'sony-bravia'}), 'not refused: ' + what
print('device template checks ok (%d refusals)' % len(bad_cases))

# bt.settings: a minimal template of its own, independent of the shipped ones and their plugins
bt_path = os.path.join(root, 'devices', 'bt-settings-test.json')
bt_template = {
    'schema': 1, 'id': 'bt-settings-test', 'name': 'BT settings test', 'manufacturer': 'Test',
    'model': 'Test', 'transports': {'bt': {'label': 'Bluetooth', 'default': True, 'settings': {
        'vendor_id': '0x000D', 'product_id': 0x3838, 'name': 'Hisense'}}},
}
assert dt.check(bt_path, bt_template, set()) == [], 'valid bt settings pass'
bt_template['transports']['bt']['settings'] = {
    'vendor_id': '0x000D', 'product_id': '14392', 'name': 'é' * 31 + 'x'}
assert dt.check(bt_path, bt_template, set()) == [], 'decimal id and 63-byte UTF-8 name pass'

bt_bad_cases = {
    'bt settings not an object': lambda s: s.update({'settings': ['0x000D']}),
    'unknown bt setting': lambda s: s['settings'].update({'consumer_map': {}}),
    'bt vendor id too large': lambda s: s['settings'].update({'vendor_id': '0x10000'}),
    'bt product id negative': lambda s: s['settings'].update({'product_id': -1}),
    'bt product id bad text': lambda s: s['settings'].update({'product_id': '0xZZ'}),
    'bt id partial placeholder': lambda s: s['settings'].update({'vendor_id': '0x{{vid}}'}),
    'bt name empty': lambda s: s['settings'].update({'name': '   '}),
    'bt name control character': lambda s: s['settings'].update({'name': 'a\nb'}),
    'bt name over 63 bytes': lambda s: s['settings'].update({'name': 'x' * 64}),
    'bt name over 63 bytes UTF-8': lambda s: s['settings'].update({'name': 'é' * 32}),
    'bt placeholder without field': lambda s: s['settings'].update({'vendor_id': '{{vid}}'}),
}
for what, mutate in bt_bad_cases.items():
    t = copy.deepcopy(bt_template)
    t['transports']['bt']['settings'] = {'vendor_id': '0x000D', 'product_id': 0x3838, 'name': 'Hisense'}
    mutate(t['transports']['bt'])
    assert dt.check(bt_path, t, set()), 'not refused: ' + what
t = copy.deepcopy(bt_template)
t['transports']['ir'] = {'settings': {'name': 'x'}}
assert dt.check(bt_path, t, set()), 'not refused: settings on another transport'

# whole {{key}} placeholders in bt.settings, filled by the Hub UIs from setup fields
t = copy.deepcopy(bt_template)
t['transports']['bt']['settings'] = {'vendor_id': '{{vid}}', 'product_id': '{{pid}}', 'name': '{{btname}}'}
t['setup'] = {'fields': [{'key': 'vid', 'label': 'Vendor'}, {'key': 'pid', 'label': 'Product'},
                         {'key': 'btname', 'label': 'Name'}]}
assert dt.check(bt_path, t, set()) == [], 'whole placeholders with setup fields pass'
print('bt settings checks ok (%d refusals)' % (len(bt_bad_cases) + 1))

# mqtt command fields (harmony-ng cmd_mqtt.h)
mqtt_path = os.path.join(root, 'devices', 'mqtt-cmd-test.json')
mqtt_template = {
    'schema': 1, 'id': 'mqtt-cmd-test', 'name': 'MQTT test', 'manufacturer': 'Test',
    'model': 'Test',
    'transports': {'mqtt': {'label': 'MQTT', 'default': True}},
    'setup': {'fields': [
        {'key': 'base', 'label': 'Base topic'},
        {'key': 'node', 'label': 'Node'},
        {'key': 'pulse', 'label': 'Pulse ms', 'type': 'number'},
        {'key': 'qos', 'label': 'QoS', 'type': 'number'},
        {'key': 'retain', 'label': 'Retain'},
    ]},
    'commands': [
        {'name': 'PowerOff', 'transport': 'mqtt', 'mqttTopic': '{{base}}/power/set',
         'mqttPayload': 'suspend', 'mqttMode': 'publish', 'mqttQos': 0, 'mqttRetain': False},
        {'name': 'Sleep', 'transport': 'mqtt', 'mqttTopic': 'homeassistant/button/{{node}}/sleep/set',
         'mqttPayload': 'PRESS'},
        {'name': 'Toggle', 'transport': 'mqtt', 'mqttPayload': 'ON', 'mqttOffPayload': 'OFF',
         'mqttMode': 'pulse', 'mqttPulseMs': 500, 'mqttQos': 1, 'mqttRetain': True},
        {'name': 'Empty', 'transport': 'mqtt', 'mqttTopic': 'test/empty', 'mqttPayload': ''},
        {'name': 'Placeholders', 'transport': 'mqtt', 'mqttPulseMs': '{{pulse}}',
         'mqttQos': '{{qos}}', 'mqttRetain': '{{retain}}'},
        {'name': 'Legacy', 'transport': 'mqtt'},
    ],
}
assert dt.check(mqtt_path, mqtt_template, set()) == [], 'valid mqtt commands pass'

mqtt_bad_cases = {
    'topic wildcard +': {'mqttTopic': 'home/+/set'},
    'topic wildcard #': {'mqttTopic': 'home/#'},
    'topic empty': {'mqttTopic': ''},
    'topic too long': {'mqttTopic': 'a' * 256},
    'topic control char': {'mqttTopic': 'home\n/set'},
    'payload too long': {'mqttPayload': 'x' * 2049},
    'payload control char': {'mqttPayload': 'a\x00b'},
    'payload not string': {'mqttPayload': 1},
    'off payload too long': {'mqttOffPayload': 'y' * 2049},
    'bad mode': {'mqttMode': 'toggle'},
    'bad qos 2': {'mqttQos': 2},
    'bad qos bool': {'mqttQos': True},
    'bad pulse 0': {'mqttPulseMs': 0},
    'bad pulse 60001': {'mqttPulseMs': 60001},
    'bad retain int': {'mqttRetain': 1},
    'unknown placeholder': {'mqttTopic': '{{missing}}/set'},
}
for what, cmd_extra in mqtt_bad_cases.items():
    t = copy.deepcopy(mqtt_template)
    t['commands'] = [{'name': 'Bad', 'transport': 'mqtt', **cmd_extra}]
    assert dt.check(mqtt_path, t, set()), 'not refused: ' + what
print('mqtt command checks ok (%d refusals)' % len(mqtt_bad_cases))
