#!/usr/bin/env python3
"""Host test of apple-tv with a fake Hub: the device list, config_changed and the state reports.

Usage: test_hub_list.py <apple_tv binary> <work dir>
The binary is built with HUB_API_PORT=18089, INVENTORY_MS=1500 (the plugin must not use it: it never reads the
list on a timer), REPORT_GAP_MS=500 and HEARTBEAT_MS=2500.
"""
import http.server
import json
import os
import secrets
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import check, failures  # noqa: E402
from fake_hub import Hub  # noqa: E402
from fake_apple_tv import FakeAppleTV, check_seen, ed_pubkey  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
PART = os.environ.get('PART')  # list or commands; both when not set
MANIFEST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')
GAP, BEAT = 0.5, 2.5


class HubList(http.server.BaseHTTPRequestHandler):
    """GET /api/inventory"""
    devices, mode, reads, wait = [], 'ok', 0, 0.0

    def log_message(self, *a):
        pass

    def do_GET(self):
        cls = HubList
        cls.reads += 1
        body = json.dumps({'devices': cls.devices}, indent=1).encode()
        mode = cls.mode
        time.sleep(cls.wait)
        if mode == 'close':
            return
        try:
            self.send_response(500 if mode == 'error' else 200)
            self.end_headers()
            if mode == 'half':
                body = body[:len(body) // 2]
            self.wfile.write(body)
        except OSError:
            pass


def dev(id, host='127.0.0.1', source='plugin', plugin='apple-tv', **more):
    d = {'id': str(id), 'name': 'TV "%s" [x]' % id, 'type': 'Plugin', 'plugin': plugin, 'config': {'host': host, 'port': 0},
         'commands': [{'name': 'PowerOn', 'keyCode': 'PLUGIN:apple-tv:PowerOn'}, {'name': 'Up', 'plugin': 'other', 'id': '99'}]}
    if source:
        d['stateSource'] = source
    if host is None:
        d['config'] = {}
    d.update(more)
    return d


def pump(seconds):
    """Reads what the plugin sends; every report goes to `reports` with its time"""
    end = time.monotonic() + seconds
    while (left := end - time.monotonic()) > 0:
        m = hub.read(min(left, 0.05))
        if m and 'reporter' in m:
            reports.append((time.monotonic(), m))


def until(cond, timeout=4.0):
    end = time.monotonic() + timeout
    while not cond() and time.monotonic() < end:
        pump(0.05)
    return bool(cond())


def ids():
    """The devices of the last report"""
    return [s['device'] for s in reports[-1][1]['states']] if reports else None


def reported(name, *want, timeout=4.0):
    check_seen(name, until(lambda: ids() == [str(w) for w in want], timeout), ids())


def changed(files=('devices',)):
    hub.event('config_changed', {'type': 'config_changed', 'seq': 7, 'ts': 1762387200, 'files': list(files)})


def set_list(*devices, event=True):
    HubList.devices = list(devices)
    if event:
        changed()


def reads_stay(name, n, seconds=1.0):
    pump(seconds)
    check_seen(name, HubList.reads == n, (HubList.reads, n))


def logged(text):
    with open(hub.log_path) as f:
        return f.read().count(text)


def start(*devices, env=None, mode='ok'):
    global hub, reports
    HubList.devices, HubList.mode, HubList.reads, HubList.wait = list(devices), mode, 0, 0.0
    reports = []
    hub = Hub(BIN, WORK, MANIFEST, env_extra={'ATV_MDNS_ADDR': '127.0.0.1', 'ATV_MDNS_PORT': '9', 'ATV_DEBUG': '1', **(env or {})})
    check('the plugin starts', hub.started)


def stop():
    pump(0.05)
    for _, m in reports:
        for s in m['states']:
            if s.get('power') != 'unknown' or s.get('available') is not False or any(v is not None for k, v in s.items() if k not in ('device', 'power', 'available')):
                wrong.append(s)
    check('stops cleanly', hub.stop() == 0)


def command(name, id=1, host='127.0.0.1', port=None, action='tap'):
    hub.send(name, action=action, device_id=str(id), config={'host': host, 'port': port if port is not None else tv.port})


def keys(name, *codes, timeout=2.0):
    """The Apple TV gets these keys, each pressed and released; the seconds that took"""
    t0, got = time.monotonic(), []
    while len(got) < 2 * len(codes) and time.monotonic() - t0 < timeout:
        e = tv.next_event(0.1)
        if e and e[0] == '_hidC':
            got.append((e[1]['_hidC'], e[1]['_hBtS']))
    check_seen(name, got == [(c, b) for c in codes for b in (1, 2)], got)
    return time.monotonic() - t0


wrong, reports, hub = [], [], None
http.server.ThreadingHTTPServer.allow_reuse_address = True
api = http.server.ThreadingHTTPServer(('127.0.0.1', 18089), HubList)
threading.Thread(target=api.serve_forever, daemon=True).start()

tv = FakeAppleTV(atv_id='ATV-LIST')
sk = secrets.token_bytes(32)
tv.paired_clients[b'11111111-2222-3333-4444-555555555555'] = ed_pubkey(sk)
os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
for name in ('127.0.0.1', 'localhost'):
    with open(os.path.join(WORK, 'data', 'cred-' + name), 'w') as f:
        json.dump({'client_id': '11111111-2222-3333-4444-555555555555', 'client_ltsk': sk.hex(), 'client_ltpk': ed_pubkey(sk).hex(),
                   'atv_id': 'ATV-LIST', 'atv_ltpk': tv.pk.hex()}, f, separators=(',', ':'))

if PART != 'commands':
    # 1. The list and the reports
    start(dev(1), dev(2, '10.0.0.2'), dev(3, source=None), dev(4, source='probe'), dev(5, plugin='roku-ecp'), dev(6, None),
          dev(7, 'LOCALHOST'), dev(1, '10.0.0.9'), dev(8, None, config={'ip_address': '10.0.0.8'}))
    reported('only the devices with this plugin as state source and a host, an id once', 1, 2, 7, 8)
    check('the report names the plugin', reports[-1][1]['reporter'] == 'apple-tv')
    check_seen('every field is there', sorted(reports[-1][1]['states'][0]) ==
               sorted(['device', 'available', 'power', 'input', 'volume', 'muted', 'playing', 'app']), reports[-1][1]['states'][0])
    n = HubList.reads
    check_seen('the list is read once at the start', n == 1, n)
    reports.clear()
    pump(3 * BEAT + 1.0)
    seqs, times = [m['seq'] for _, m in reports], [t for t, _ in reports]
    check_seen('the same report again after each interval', len(reports) in (3, 4) and
               all(BEAT - 0.2 < b - a < BEAT + 1.0 for a, b in zip(times, times[1:])), times)
    check_seen('numbers go up, in one session', seqs == sorted(set(seqs)) and len({m['session'] for _, m in reports}) == 1, seqs)
    check_seen('no read on a timer', HubList.reads == n, HubList.reads)

    # 2. config_changed
    set_list(dev(1), dev(9, '10.0.0.9'))
    reported('a device added, others removed', 1, 9)
    set_list(dev(1), dev(9, '10.0.0.9', source='assumed'))
    reported('state source switched off', 1)
    set_list(dev(1), dev(9, '10.0.0.9'))
    reported('and on again', 1, 9)
    check_seen('one read for each event', HubList.reads == n + 3, HubList.reads - n)
    pump(GAP)
    n, r = HubList.reads, len(reports)
    set_list(dev(1), dev(9, '10.0.0.10'))
    check('another address: read again', until(lambda: HubList.reads == n + 1))
    n = HubList.reads
    changed(['activities', 'settings'])
    hub.event('activity_state', {'type': 'activity_state', 'files': ['devices']})
    reads_stay('events about other files, and other events, read nothing', n)
    HubList.wait = 0.6
    changed()
    until(lambda: HubList.reads == n + 1)
    HubList.devices = [dev(1), dev(10, '10.0.0.10')]
    for _ in range(10):
        changed()
    HubList.wait = 0.0
    reported('events during a read: the last change counts', 1, 10)
    reads_stay('ten events during a read: one more read', n + 2)
    reports.clear()
    for i in range(6):
        set_list(dev(1), dev(20 + i, '10.0.0.20'))
        pump(0.1)
    reported('changes in a row', 1, 25)
    gaps = [b - a for (a, _), (b, _) in zip(reports, reports[1:])]
    check_seen('at most one report in each interval', all(g > GAP - 0.1 for g in gaps), gaps)

    # 3. Limits: 4 Apple TVs, 8 devices. Those that are reported already stay, wherever a new one is in the list.
    four = [dev(i, f'10.0.1.{i}') for i in range(1, 5)]
    set_list(*four)
    reported('four Apple TVs', 1, 2, 3, 4)
    set_list(dev(50, '10.0.1.50'), *four)
    check('a fifth: logged', until(lambda: logged('device 50 (10.0.1.50) gets no state')))
    pump(GAP + 0.2)
    check_seen('a fifth, first in the list, does not take a place', ids() == ['1', '2', '3', '4'], ids())
    set_list(dev(50, '10.0.1.50'), *four[:3])
    reported('it gets a place that comes free', 1, 2, 3, 50)
    set_list(dev(60, '10.0.1.60'), dev(1, '10.0.1.99'), *four[1:3], dev(50, '10.0.1.50'))
    check('a changed address with four Apple TVs: the new one is logged', until(lambda: logged('device 60 (10.0.1.60) gets no state')))
    pump(GAP + 0.2)
    check_seen('a changed address keeps its place', sorted(ids()) == ['1', '2', '3', '50'], ids())
    eight = [dev(i, f'10.0.2.{i % 4}') for i in range(100, 108)]
    set_list(*eight)
    reported('eight devices on four Apple TVs', *range(100, 108))
    set_list(dev(108, '10.0.2.1'), dev(109, '10.0.2.1'), *eight)
    check('a ninth and a tenth: logged', until(lambda: logged('device 108 ') and logged('device 109 ')))
    pump(GAP + 0.2)
    check_seen('and the eight stay', ids() == [str(i) for i in range(100, 108)], ids())
    set_list(*[dev(i, f'10.0.3.{i}') for i in range(200, 220)])
    reported('twenty new ones: the first four', 200, 201, 202, 203)
    check('all others are logged', logged('gets no state') >= 3 + 16)
    set_list(*[dev(i, plugin='other', commands=[{'name': f'Key{k}', 'keyCode': '0x1234'} for k in range(60)]) for i in range(90)], dev(1))
    reported('the last of a long list', 1)

    # 4. The last device goes: one empty report, then nothing
    reports.clear()
    set_list()
    check('an empty report', until(lambda: ids() == []))
    n = len(reports)
    pump(BEAT + 0.8)
    check_seen('and no more', len(reports) == n, len(reports) - n)
    check('the Apple TV was never contacted', not tv.conns)
    stop()

if PART != 'list':
    # 5. A read that fails: the list stays, and it is read again after 5 s until it works
    start(dev(1), mode='error')
    until(lambda: HubList.reads == 1)
    pump(0.5)
    check('no list yet: no report', not reports)
    HubList.mode = 'ok'
    t0 = time.monotonic()
    reported('an error at the start: read again', 1, timeout=7.0)
    check_seen('after 5 s', 3.5 < time.monotonic() - t0 < 6.5, time.monotonic() - t0)
    for mode in ('half', 'close'):
        HubList.mode = mode
        n = HubList.reads
        set_list(dev(2, '10.0.0.2'))
        until(lambda: HubList.reads == n + 1)
        pump(0.5)
        HubList.mode = 'ok'
        check_seen(f'a read that ends with {mode}: the old list stays', ids() == ['1'], ids())
        reported(f'a read that ends with {mode}: again after 5 s', 2, timeout=7.0)
        reads_stay(f'a read that ends with {mode}: then no more', n + 2, 1.0)
        set_list(dev(1))
        reported('back', 1)
    check('the Apple TV was never contacted, also not after failures', not tv.conns)

    # 6. A command for a device that is not in the list as the command has it: one extra read
    command('Select')
    keys('a key works', 6)
    n = HubList.reads
    for _ in range(3):
        command('Select')
    keys('keys work', 6, 6, 6)
    reads_stay('commands for a device in the list read nothing', n)
    set_list(dev(1), dev(3, 'localhost'), event=False)
    command('Select', 3, 'localhost')
    keys('a device that is missing: its key goes out', 6)
    reported('a device that is missing: read once more', 1, 3)
    reads_stay('one read', n + 1)
    command('Select', 4, '127.0.0.1')
    command('Select', 4, '127.0.0.1')
    keys('a device that stays missing: its keys go out', 6, 6)
    reads_stay('a device that stays missing: one read', n + 2)
    command('Select', 4, 'localhost')
    command('Select', 5, '127.0.0.1')
    keys('the same device or the same Apple TV again', 6, 6)
    reads_stay('the same device or the same Apple TV again: no read', n + 2)
    set_list(dev(1), dev(3, 'localhost'))
    until(lambda: HubList.reads == n + 3)
    pump(0.3)
    n = HubList.reads
    set_list(dev(1, 'localhost'), dev(3, 'localhost'), event=False)
    command('Select', 1, 'localhost')
    keys('another address than in the list: the key goes out', 6)
    reads_stay('another address than in the list: one read', n + 1)
    command('Select', 1, '127.0.0.1')
    command('Select', 1, 'localhost')
    keys('back and forth', 6, 6)
    reads_stay('back and forth between two addresses: no more reads', n + 1)
    changed()
    until(lambda: HubList.reads == n + 2)
    pump(0.3)
    command('Select', 1, '127.0.0.1')
    keys('after a config_changed', 6)
    reads_stay('a config_changed allows one again', n + 3)
    set_list(dev(1), dev(4, 'LocalHost', source=None))
    until(lambda: HubList.reads == n + 4)
    pump(0.3)
    command('Select', 4, 'localhost', action='press')
    command('Select', 4, 'localhost', action='release')
    command('Select', '', '127.0.0.1')
    keys('a device with another state source, and a command without a device', 6, 6)
    reads_stay('they read nothing', n + 4)

    # 7. Commands while the Hub is slow, events that hold a command, and no state after power commands
    HubList.wait = 2.0
    n = HubList.reads
    changed()
    until(lambda: HubList.reads == n + 1)
    command('DirectionUp', action='press')
    command('DirectionUp', action='release')
    command('PowerOn')
    took = keys('keys and power during a read', 1, 13)
    check_seen('without a delay', took < 0.5, took)
    HubList.wait = 0.0
    pump(2.2)
    hub.event('command_sent', {'device': '1', 'command': 'PowerOff', 'action': 'tap', 'host': '127.0.0.1', 'port': tv.port})
    hub.event('config_changed', {'command': 'PowerOff', 'host': '127.0.0.1', 'port': tv.port, 'files': ['settings']})
    hub.send_raw(b'{"event":"' + b'x' * 60 + b'","data":{"command":"PowerOff","host":"127.0.0.1"}}')
    e = tv.next_event(0.6)
    check_seen('a command inside an event is not run', e is None, e)
    command('PowerOff')
    command('PowerToggle')
    keys('power commands', 12, 13)
    pump(BEAT + 0.5)

    # 8. A command that takes long: reports go on after it
    del reports[:-1]
    tv.die()
    tv.refuse = True
    t0 = time.monotonic()
    hub.send('PowerOn', device_id='1', config={'host': '127.0.0.1', 'port': 0})
    until(lambda: logged('PowerOn not acknowledged'), 40.0)
    took = time.monotonic() - t0
    tv.refuse = False
    pump(BEAT + 1.0)
    gap = max((b - a for (a, _), (b, _) in zip(reports, reports[1:])), default=0)
    print(f'       (the command took {took:.1f} s, the longest time between two reports was {gap:.1f} s)')
    check_seen('after a command that takes more than 10 s the reports go on', took > 10 and len(reports) >= 3 and gap < took + BEAT + 1, (len(reports), gap, took))
    check_seen('well within the 90 s of the Hub, also with 25 s between them', took + 25 < 60, took)
    stop()

    # 9. Older Hubs
    start(dev(1), env={'HARMONY_EVENTS': ''})
    reported('a Hub without events: read at the start', 1)
    reads_stay('and not again', 1, 2.0)
    stop()
    start(dev(1), env={'HARMONY_HUB_SOCKET': ''})
    command('Select')
    keys('a Hub that takes no reports: keys work', 6)
    changed()
    reads_stay('it is not asked for its list', 0, 2.0)
    check('and gets no report', not reports)
    stop()
    start()
    pump(BEAT + 0.5)
    check_seen('no device with this plugin as state source: no report', HubList.reads == 1 and not reports, (HubList.reads, reports))
    stop()

check_seen('no report ever says more than unknown', not wrong, wrong[:2])

if failures:
    print(f'FAILED ({len(failures)}): {failures}')
    sys.exit(1)
print('[+] All apple-tv device list checks passed')
