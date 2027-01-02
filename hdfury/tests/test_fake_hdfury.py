#!/usr/bin/env python3
"""Host test of the hdfury plugin against the fake device built from tests/spec.json and the Hub's datagrams.

  python3 tests/test_fake_hdfury.py <bin> <work dir>

Every expectation is read from the spec, not from the plugin source. tests/run.sh runs it in whole and bytes delivery.
"""
import http.server, json, os, re, socket, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
PLUGINS = os.environ.get('PLUGINS_ROOT') or os.path.join(ROOT, '..', 'harmony-ng-plugins')
sys.path.insert(0, os.path.join(PLUGINS, 'scripts'))
sys.path.insert(0, HERE)
from fake_hub import Hub, check as _check, check_rules, failures  # noqa: E402
import fake_hdfury as fk  # noqa: E402

SPEC = fk.SPEC
BIN, WORK = sys.argv[1], os.path.abspath(sys.argv[2])
if len(WORK) + len('_main/hdfury.sock') > 100:
    WORK = tempfile.mkdtemp(prefix='hng-')
MANIFEST = os.path.join(ROOT, 'manifest.json')
HUB_API_PORT = 26740
ID = SPEC['plugin']['id']
HUB = SPEC.get('hub') or {}
REQUEST = fk.REQUEST
CMDS = [c for c in SPEC['commands'] if not c.get('unsafe')]


_last = [time.monotonic()]


def check(name, cond):
    now = time.monotonic()
    if now - _last[0] > 3:
        print('    (%.1f s since the last check)' % (now - _last[0]))
    _last[0] = now
    _check(name, cond)
    if not cond and os.environ.get('FAILFAST'):
        print('[-] failed: %s' % name)
        sys.exit(1)


def cpu_seconds(pid):
    with open('/proc/%d/stat' % pid) as f:
        fields = f.read().rsplit(')', 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


dev = fk.FakeDevice()
_s = socket.socket()
_s.bind(('127.0.0.1', 0))
dead_port = _s.getsockname()[1]
_s.close()
print('fake delivery: %s' % fk.fake_net.DEFAULT.describe())
cfg = {'host': '127.0.0.1', 'port': dev.port}
input_cmds = [c for c in SPEC['commands'] if 'input' in c]
chosen = input_cmds[:2]
cur = (SPEC.get('fake') or {}).get('initial', {}).get(HUB.get('input', ''), None)
chosen += [c for c in input_cmds if c['input'] == cur][:1]
inputs = [(c['name'], 'Name %d [x]' % n) for n, c in enumerate(chosen)]
inventory = {'devices': [
    {'id': '5', 'name': 'Listed', 'plugin': ID, 'stateSource': 'plugin', 'config': dict(cfg, trace=1),
     'inputs': [{'name': n, 'command': c} for c, n in inputs],
     'commands': [{'name': 'C%d' % i, 'raw': 'x' * 200} for i in range(30)]},
    {'id': '97', 'name': 'Assumed', 'plugin': ID, 'config': {'host': '127.0.0.1', 'port': dead_port}}]}


class Inv(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = json.dumps(inventory).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


hub_api = http.server.HTTPServer(('127.0.0.1', HUB_API_PORT), Inv)
threading.Thread(target=hub_api.serve_forever, daemon=True).start()

manifest = json.load(open(MANIFEST, encoding='utf-8'))
dd = manifest['device_definition']
sections = [dd.get(s, []) for s in ('default_commands', 'optional_commands')]
SELECTS = SPEC.get('selects', [])
check('manifest commands equal the spec commands and selects (%d)' % len(SPEC['commands']), {c['name'] for s in sections for c in s} == {c['name'] for c in SPEC['commands'] + SELECTS} | {'TraceDump'})
check('every manifest keyCode is PLUGIN:%s:<name>' % ID, all(c['keyCode'] == 'PLUGIN:%s:%s' % (ID, c['name']) for s in sections for c in s))
code = open(os.path.join(ROOT, 'src', 'hdfury.c'), encoding='utf-8').read()
check('every spec command name is in the generated source', all('"%s"' % c['name'] in code for c in SPEC['commands']))
hng_h = open(os.path.join(ROOT, 'src', 'hng.h'), encoding='utf-8').read()


def declared(key):
    """What the declaration in the source says for .key: a number, or a string as C reads it"""
    found = re.search(r'\.%s\s*=\s*("(?:[^"\\]|\\.)*"|\d+)' % key, code)
    if not found:
        return None
    value = found.group(1)
    return int(value) if value[0] != '"' else value[1:-1].encode().decode('unicode_escape')


check('the declaration says what the spec says: port, terminator, prompt, poll interval, refusal words and the state fields the Hub is told',
      declared('port') == SPEC['port'] and declared('term') == SPEC.get('terminator', '\r') and (declared('strip') or '') == SPEC.get('strip', '') and declared('poll_ms') == SPEC.get('poll_ms')
      and all('"%s"' % w in code for w in SPEC.get('errors', [])) and all(declared(k) == v for k, v in HUB.items()))
check('the vendored hng.h is the framework version in its stamp', open(os.path.join(ROOT, 'src', 'hng.h'), encoding='utf-8').readline().startswith('/* hng.h '))

first = CMDS[0]
HELD = next((c['name'] for c in SPEC['commands'] if c.get('repeat') and not c.get('unsafe')), None)
once = next((c['name'] for c in CMDS if not c.get('repeat')), None)
check_rules(BIN, WORK, MANIFEST, cfg, first['name'], seen=dev.next_cmd, once=once, hold=HELD)
dev.drain()

p = Hub(BIN, WORK + '_main', MANIFEST, cfg)


def latest(dev_id='5'):
    while p.read(0.0):
        pass
    for a in reversed(p.answers):
        if a.get('reporter') == ID:
            for s in a['states']:
                if s['device'] == dev_id:
                    return s
    return None


def wait_state(pred, timeout=4.0, dev_id='5'):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        s = latest(dev_id)
        if s and pred(s):
            return True
        p.read(0.05)
    s = latest(dev_id)
    return bool(s and pred(s))


def reports_of(dev_id):
    while p.read(0.0):
        pass
    return [s for a in p.answers if a.get('reporter') == ID for s in a['states'] if s['device'] == dev_id]


def ask(command, dev_id='5', timeout=5, **fields):
    return p.reply(p.send(command, device_id=dev_id, **fields), timeout)


def rule_for(field):
    return next((r for r in SPEC.get('parse', []) if r['field'] == field and 'map' in r), None)


try:
    check('a state report arrives for the listed device', wait_state(lambda s: s['available'], 8))
    pw = HUB.get('power')
    if pw and not pw.startswith('='):
        want = fk.SPEC and dev.state.get(pw)
        check('power from the first answers', wait_state(lambda s: s['power'] == want, 8))
    elif pw:
        check('a device without a power state reports it constant', wait_state(lambda s: s['power'] == pw[1:]))
    if HUB.get('input'):
        want_in = [n for c, n in inputs if any(x['name'] == c and x['input'] == dev.state.get(HUB['input']) for x in input_cmds)]
        shown = not want_in or wait_state(lambda s: s['input'] == want_in[0], 8)
        check('input shows the name from the Hub input list', shown)
        if not shown:
            print('    expected %r for the fake value %r, state %r' % (want_in, dev.state.get(HUB['input']), latest()))
    if HUB.get('input'):
        for c, n in dict(reversed(inputs)).items():  # each input command moves the state field the Hub is told, and the Hub shows that input's name
            ask(c)
            check('the input command %s: the Hub is told %s' % (c, n), wait_state(lambda s, n=n: s['input'] == n, 8))
    check('a device that is not stateSource plugin is not reported', not reports_of('97'))
    check('the fake saw the polls', all(dev.wires.wait(q if isinstance(q, str) else q['wire'], 20) for q in SPEC.get('poll', [])))

    busy = cpu_seconds(p.proc.pid)
    time.sleep(3)
    check('an idle plugin uses almost no CPU', cpu_seconds(p.proc.pid) - busy < 0.3)

    dev.drain()
    bad = []
    for c in SPEC['commands']:  # the unsafe ones too: the fake is the only one that hears them
        r = ask(c['name'])
        got = dev.next_cmd(1.0)
        if not (r and r['ok'] and got == c['wire']):
            bad.append((c['name'], r, got, c['wire']))
    check('every command: ok reply and its wire text (%d, the ones marked unsafe included)' % len(SPEC['commands']), not bad)
    for b in bad[:5]:
        print('    %s' % (b,))

    time.sleep(4)  # the ring keeps the last 64 lines: let a poll round follow the commands
    r = ask('TraceDump')
    time.sleep(0.3)
    polls_ = [q if isinstance(q, str) else q['wire'] for q in SPEC.get('poll', [])]
    check('the wire trace of a device with trace = 1 is dumped to the plugin log, with the polls sent and the lines received',
          bool(r and r['ok']) and (not polls_ or p.logged('> ' + polls_[0])) and p.logged('wire trace'))
    wires = {c['name']: c['wire'] for c in SPEC['commands']}
    for sel in SELECTS:
        dev.drain()
        bad = []
        for label, name in sel['options'].items():
            r = ask(sel['name'], option=label)
            got = dev.next_cmd(1.0)
            if not (r and r['ok'] and got == wires[name]):
                bad.append((label, r, got))
        check('select %s: every option sends its wire (%d)' % (sel['name'], len(sel['options'])), not bad)
        if sel.get('state'):
            last = list(sel['options'])[-1]
            check('select %s: the state shows the chosen option' % sel['name'], wait_state(lambda s, k=sel['state'], v=last: s.get(k) == v, 8))
        dev.drain()
        r = ask(sel['name'], option='no such option')
        check('select %s: an unknown option is refused, nothing on the wire' % sel['name'], bool(r) and not r['ok'] and dev.next_cmd(0.4) is None)
    dev.drain()
    for key, name in (('signal', 'signal'), ('sound_mode', 'soundMode')):
        field = HUB.get(key)
        if not field:
            continue
        rule = rule_for(field)  # a mapped field takes only its own values
        words, cut = (list(rule['map'].values())[-1],) * 2 if rule else ('alpha  beta gamma delta epsilon zeta', 'alpha beta gamma delta')
        dev.set(field, words)
        if REQUEST:
            ask(first['name'])  # a command is followed by a state round
        ok_ = wait_state(lambda s, n=name, v=cut: s.get(n) == v, 8)
        check('%s: the device words, cut after the last whole word within 23 bytes' % name, ok_)
        if not ok_:
            print('    state %s, fake %r' % (latest(), dev.state.get(field)))
    time.sleep(0.5)
    if HELD:
        time.sleep(1.0)
        dev.drain()
        started = time.monotonic()
        p.send(HELD, action='press', device_id='5')
        for _ in range(60):
            time.sleep(0.03)
            p.send(HELD, action='repeat', device_id='5')
        p.send(HELD, action='release', device_id='5')
        lasted = time.monotonic() - started
        time.sleep(1.5)
        got = len(dev.drain())
        check('a held %s goes on while held, at the pace of the device (%d requests in %.1f s)' % (HELD, got, lasted),
              2 <= got <= lasted / (SPEC.get('gap_ms', 100) / 1000.0) + 2)
    dev.drain()
    r = ask('NoSuchCommand')
    check('an unknown command: ok false, nothing on the wire', bool(r) and not r['ok'] and dev.next_cmd(0.4) is None)

    if input_cmds and HUB.get('input'):
        c = input_cmds[-1]
        ask(c['name'])
        mine = [n for cc, n in inputs if cc == c['name']]
        if mine:
            check('after %s the state shows the input %s' % (c['name'], mine[0]), wait_state(lambda s: s['input'] == mine[0], 8))

    for rule in SPEC.get('parse', []):
        key = {v: k for k, v in HUB.items()}.get(rule['field'])
        if 'map' in rule and key in ('power', 'muted'):
            for wire, canon in rule['map'].items():
                dev.set(rule['field'], canon)
                ok = wait_state(lambda s, k=key, c=canon: s[k] == c if k == 'power' else s[k] is (c == 'on'), 8)
                check('%s %s from the device -> hub %s' % (rule['field'], canon, key), ok)

    for junk in ('x' * 300, '\x01\x02', 'insel', 'RX0:', ':::'):
        dev.push(junk)
    time.sleep(0.4)
    check('hostile lines change nothing and do not stop the plugin', p.running())

    n0 = len(reports_of('5'))
    for k in range(10):
        for r_ in SPEC.get('parse', [])[:1]:
            dev.set(r_['field'], list(r_['map'].values())[k % len(r_['map'])] if 'map' in r_ else k)
    time.sleep(1.0)
    check('ten changes in a burst give few reports (%d)' % (len(reports_of('5')) - n0), len(reports_of('5')) - n0 <= 8)

    dev.drain()
    n_before = dev.n_clients()
    r = ask(first['name'], dev_id='8')
    check('a command for a device the Hub does not list is done', bool(r and r['ok']) and dev.next_cmd(1.0) == first['wire'])
    time.sleep(0.5)
    check('it shares the connection of the listed device at the same address: one connection to the unit', dev.n_clients() == n_before)
    time.sleep(2.5)
    check('and the connection stays for the listed device', dev.n_clients() == n_before)
    check('it is not reported', not reports_of('8'))

    t0 = time.monotonic()
    r = ask(first['name'], dev_id='9', config={'host': '127.0.0.1', 'port': dead_port}, port=dead_port)
    t1 = time.monotonic()
    r2 = ask(CMDS[-1]['name'])
    t2 = time.monotonic()
    check('a device that does not answer: ok false, within 2 s (%.1f s)' % (t1 - t0), bool(r) and not r['ok'] and t1 - t0 < 2.0)
    check('the listed device is served at once afterwards (%.2f s)' % (t2 - t1), bool(r2 and r2['ok']) and t2 - t1 < 2.5)

    if REQUEST:
        dev.refuse = True
        dev.drain()
        r = ask(first['name'])
        sent = dev.drain()
        check('a refused command: ok false, sent once, never retried', bool(r) and not r['ok'] and sent == [first['wire']])
        for n, word in enumerate(SPEC.get('errors', [])):
            dev.error_word = n
            dev.drain()
            r = ask(first['name'])
            dev.drain()
            check('a reply with the refusal word %r: ok false' % word, bool(r) and not r['ok'])
        dev.error_word = 0
        dev.refuse = False
        dev.mute = True
        t0 = time.monotonic()
        r = ask(first['name'])
        check('a command the device does not answer counts as done after the reply wait (%.1f s)' % (time.monotonic() - t0), bool(r and r['ok']))
        dev.mute = False
        time.sleep(2.5)

    r = ask('X' * 160)
    r2 = ask('X' * 159)
    check('limit: a command name of 160 bytes is refused, 159 is not cut', bool(r) and not r['ok'] and 'too long' in r.get('reason', '')
          and bool(r2) and 'unknown' in r2.get('reason', ''))
    r = ask(first['name'], config={'host': '127.0.0.1', 'port': 70000}, port=70000)
    check('a port out of range is refused', bool(r) and not r['ok'] and 'port' in r.get('reason', ''))
    r = p.reply(p.send(first['name'], device_id='5', config={}))
    check('a command without a host is refused', bool(r) and not r['ok'])
    listed = list(inventory['devices'])
    for i in range(9):
        inventory['devices'].append({'id': str(30 + i), 'name': 'x', 'plugin': ID, 'stateSource': 'plugin', 'config': cfg})
    p.event('config_changed', {})
    most, end = 0, time.monotonic() + 6
    while time.monotonic() < end and most < 8:
        a = p.read(0.2)
        if a and a.get('reporter') == ID:
            most = max(most, len(a['states']))
    time.sleep(1.5)
    while p.read(0.0):
        pass
    most = max([most] + [len(a['states']) for a in p.answers if a.get('reporter') == ID])
    check('limit: nine listed devices, eight reported', most == 8)
    inventory['devices'][:] = listed
    p.event('config_changed', {})
    time.sleep(0.8)

    time.sleep(0.3)
    dev.drain()
    p.clear_status()
    p.send_raw(json.dumps({'id': 'pair-1', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': dev.port}).encode())
    st = p.status()
    check('pairing with the real Hub message: device found', bool(st) and st['ok'] and st['stage'] == 'done')
    left = dev.next_cmd(0.5)
    check('pairing sends no command', left is None)
    p.clear_status()
    p.send_raw(json.dumps({'id': 'pair-2', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': dead_port}).encode())
    st = p.status(timeout=6)
    check('pairing a closed port: error with a message', bool(st) and not st['ok'] and bool(st['message']))

    one = fk.FakeDevice()  # a unit with a single session: the Check, sent before the Hub's list has the device, and the listed device share one connection
    one.single = True
    one_cfg = {'host': '127.0.0.1', 'port': one.port}
    p.clear_status()
    p.send_raw(json.dumps({'id': 'pair-3', 'plugin_id': ID, 'action': 'start_pair', 'host': '127.0.0.1', 'port': one.port}).encode())
    inventory['devices'].append({'id': '41', 'name': 'One session', 'plugin': ID, 'stateSource': 'plugin', 'config': one_cfg})
    p.event('config_changed', {})
    st = p.status(timeout=8)
    check('a unit with a single session: the Check sent before the Hub lists the device is answered, not "unreachable"', bool(st) and st['ok'] and st['stage'] == 'done')
    check('and the listed device of that unit is available', wait_state(lambda s: s['available'], 10, '41'))
    check('and the unit was never connected to twice at once (%d turned away, most at once %d)' % (one.turned_away, one.max_conns), one.turned_away == 0 and one.max_conns <= 1)
    inventory['devices'][:] = [x for x in inventory['devices'] if x['id'] != '41']
    p.event('config_changed', {})
    time.sleep(0.5)

    dev.down()
    check('the listed device shows unavailable when the device goes away', wait_state(lambda s: not s['available'], 6))
    time.sleep(0.8)
    dev.up()
    check('and available again when it is back', wait_state(lambda s: s['available'], 10))

finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
check('no datagram the Hub cannot use', not p.wrong_answers())
print('hdfury: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
