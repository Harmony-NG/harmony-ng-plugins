#!/usr/bin/env python3
"""hdfury with the real timings of the framework (no shortened timers), against a unit that has one session: what the Hub does around the plugin
(the Check, the device saved and deleted, the Hub's device list arriving late or during another read) in the orders that a real installation has.
The Check is answered within the Hub's window, a device the Hub adds is served at once, and the unit is never connected to twice.

  python3 tests/test_order_hdfury.py <bin with short timers> <work dir>     (tests/run.sh sets HNG_REAL_BIN to the build with the real timers)
"""
import http.server, json, os, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or os.path.join(ROOT, '..', 'harmony-ng-plugins')
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
from fake_hub import Hub, check, failures  # noqa: E402
import fake_hdfury as fk  # noqa: E402

BIN = os.environ['HNG_REAL_BIN']
WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(ROOT, 'manifest.json')
HUB_API_PORT = 26741
ID = fk.SPEC['plugin']['id']
WINDOW = json.load(open(MANIFEST, encoding='utf-8'))['pairing']['timeout_s']
inventory = {'devices': [], 'slow': 0.0}


class Inv(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps({'devices': inventory['devices']}).encode()
        time.sleep(inventory['slow'])  # the Hub is busy: the list arrives late
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


http.server.ThreadingHTTPServer.allow_reuse_address = True
threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', HUB_API_PORT), Inv).serve_forever, daemon=True).start()


def add(devid, cfg):
    inventory['devices'].append({'id': devid, 'name': 'Test ' + devid, 'plugin': ID, 'stateSource': 'plugin', 'config': cfg})


def drop(devid):
    inventory['devices'][:] = [d for d in inventory['devices'] if d['id'] != devid]


def listed(hub, devid, seconds):
    """True when the plugin reports the device as available within the time"""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        hub.read(0.2)
        for a in reversed(hub.answers):
            if a.get('reporter') == ID and any(s['device'] == devid and s.get('available') for s in a['states']):
                return True
    return False


def asked(hub, unit, label, budget=None):
    """The Check for the unit, answered within the Hub's window (or the budget)"""
    hub.clear_status()
    start = time.monotonic()
    hub.send_raw(json.dumps({'id': 'pair', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': unit.port}).encode())
    st = hub.status(timeout=budget or WINDOW)
    check('%s: the Check is answered within %g s (%.1f s)' % (label, budget or WINDOW, time.monotonic() - start), bool(st) and st['ok'] and st['stage'] == 'done')
    if not st or not st['ok']:
        print('    status: %s' % st)


def scenario(name, steps, ignore_first=0, slow=0.0):
    unit = fk.FakeDevice()
    unit.single = True
    unit.ignore_first = ignore_first  # a flaky unit: the first lines of a session get no answer
    cfg = {'host': '127.0.0.1', 'port': unit.port}
    inventory['devices'][:] = []
    inventory['slow'] = slow
    hub = Hub(BIN, '%s/%s' % (WORK, name.replace(' ', '_')), MANIFEST, cfg)
    try:
        steps(hub, cfg, unit)
        time.sleep(0.8)
        check('%s: the unit was connected to once at a time (%d turned away, most at once %d)' % (name, unit.turned_away, unit.max_conns), unit.turned_away == 0 and unit.max_conns <= 1)
    finally:
        hub.stop()


def check_then_list(delay):
    def steps(hub, cfg, unit):
        hub.clear_status()
        start = time.monotonic()
        hub.send_raw(json.dumps({'id': 'pair', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': unit.port}).encode())
        time.sleep(delay)
        add('7', cfg)
        hub.event('config_changed', {})
        st = hub.status(timeout=max(0.5, WINDOW - (time.monotonic() - start)))
        check('the Check is answered within the Hub\'s %d s, the device listed %g s after it' % (WINDOW, delay), bool(st) and st['ok'] and st['stage'] == 'done')
        if not st or not st['ok']:
            print('    status: %s' % st)
    return steps


def saved_during_a_read(hub, cfg, unit):
    time.sleep(0.3)  # the plugin is reading the list, which the Hub is slow to give
    add('5', cfg)
    hub.event('config_changed', {})
    inventory['slow'] = 0.0
    check('a device saved while the plugin reads the list is served within 9 s, not a minute later', listed(hub, '5', 9))


def deleted_and_saved_again(hub, cfg, unit):
    add('5', cfg)
    hub.event('config_changed', {})
    check('the saved device is served', listed(hub, '5', 8))
    asked(hub, unit, 'first Check')
    drop('5')
    hub.event('config_changed', {})
    time.sleep(0.3)
    add('6', cfg)
    hub.event('config_changed', {})
    asked(hub, unit, 'Check after the device was deleted and another saved')
    check('the new device is served', listed(hub, '6', 8))


def deleted_without_an_event(hub, cfg, unit):
    add('5', cfg)
    hub.event('config_changed', {})
    listed(hub, '5', 8)
    drop('5')
    add('6', cfg)
    asked(hub, unit, 'Check while the plugin still lists the deleted device')
    hub.event('config_changed', {})
    asked(hub, unit, 'Check after the list was read again')


def two_devices_of_one_unit(hub, cfg, unit):
    add('5', cfg)
    add('6', cfg)
    hub.event('config_changed', {})
    listed(hub, '6', 8)
    asked(hub, unit, 'Check with two devices of one unit')
    drop('5')
    hub.event('config_changed', {})
    time.sleep(0.5)
    asked(hub, unit, 'Check after one of them was deleted')


def never_answered(hub, cfg, unit):
    hub.clear_status()
    hub.send_raw(json.dumps({'id': 'pair', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': unit.port}).encode())
    st = hub.status(timeout=WINDOW + 1)
    check('a unit that never answers: the Check fails within the window and says what the plugin saw', bool(st) and not st['ok'] and 'connected' in st.get('message', '') and 'unanswered' in st.get('message', ''))
    print('    message: %s' % (st or {}).get('message'))


def unlisted_check(hub, cfg, unit):
    asked(hub, unit, 'Check of a unit nobody listed')
    time.sleep(3.0)
    lines = len(unit.wires.items)
    check('after the Check of an unlisted unit the plugin does not go on asking it everything (%d lines reached the unit)' % lines, lines <= 3)


for delay in (0.1, 1.0, 2.5, 4.0):
    scenario('Check, the list %g s later' % delay, check_then_list(delay))
scenario('Check, the list 0.1 s later, the unit deaf to its first 2 lines', check_then_list(0.1), ignore_first=2)
scenario('a unit that never answers', never_answered, ignore_first=10000)
scenario('Check of an unlisted unit', unlisted_check)
scenario('device saved during a read of the list', saved_during_a_read, slow=1.5)
scenario('device deleted and another saved', deleted_and_saved_again)
scenario('device deleted without an event', deleted_without_an_event)
scenario('two devices of one unit', two_devices_of_one_unit)
print('hdfury: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
