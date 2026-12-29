#!/usr/bin/env python3
"""scripts/fake_hub.py: a plugin that keeps the rules passes, and each broken rule is found, by its name.

The plugin here is this file, started with a BUG. Its device is a UDP socket of the test, which gets
"<key>", or "+<key>" and "-<key>" for a key that is held down."""
import json, os, re, signal, socket, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
# the broken rule, as fake_hub.py names it
BUGS = {
    '': None,
    'never replies, and says so': None,
    'late socket': 'binds the socket',
    'no reply': 'with a reply in time',
    'other id': 'its datagrams to the Hub',
    'two replies': 'its datagrams to the Hub',
    'long reason': 'its datagrams to the Hub',
    'says no': 'with a reply in time',
    'ends on unknown': 'after an unknown one',
    'ends on broken': 'survives the broken message',
    'runs events': 'an event that names a command',
    'runs repeats': 'a held Once runs once',
    'taps a hold': 'a held Hold stays down',
    'no release': 'its release ends it',
    'waits for release': 'without a release it ends',
    'held at stop': 'down at the stop is released',
    'ignores SIGTERM': 'stops within',
    'leaves a helper': 'leaves no process',
    'writes outside': 'writes to its data folder',
    'on demand': None,
    'on demand, stays': 'then it exits',
}


def plugin(bug):
    """The plugin: it breaks the rule of its BUG"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    time.sleep(4 if bug == 'late socket' else 0)
    s.bind(sys.argv[1])
    device, held, last, on = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), None, 0, [True]
    signal.signal(signal.SIGTERM, lambda *_: bug == 'ignores SIGTERM' or on.clear())
    s.settimeout(0.05)
    with open(os.environ['HARMONY_PLUGIN_DATA'] + '/state', 'w') as f:
        f.write('1')
    if bug == 'writes outside':
        os.mkdir('cache')
    if bug == 'leaves a helper':
        subprocess.Popen(['sh', '-c', 'trap "" TERM; sleep 30 & wait; wait'])
    port = 0
    while on:
        if held and time.monotonic() - last > 0.6 and bug != 'waits for release':
            device.sendto(b'-' + held, ('127.0.0.1', port))
            held = None
        try:
            data = s.recv(4096)
        except socket.timeout:
            continue
        try:
            m = json.loads(data)
            m = m['data'] if bug == 'runs events' and 'event' in m else m
            command, action, port = m['command'], m['action'], m['config']['port']
        except (ValueError, KeyError, TypeError):
            if bug == 'ends on broken':
                break
            continue
        key = command.encode()

        def tell(what):
            device.sendto(what, ('127.0.0.1', port))
        ok = command in ('Key', 'Once', 'Hold')
        if bug == 'ends on unknown' and not ok:
            break
        if command == 'Hold' and action != 'tap' and bug != 'taps a hold':
            if action == 'press':
                tell(b'+' + key)
                held = key
            elif action == 'release' and held and bug != 'no release':
                tell(b'-' + key)
                held = None
            last = time.monotonic() + (60 if bug == 'no release' else 0)
        elif ok and (action in ('tap', 'press') or bug == 'runs repeats'):
            tell(key)
        if 'id' not in m or bug in ('no reply', 'never replies, and says so'):
            continue
        r = {'id': '99' if bug == 'other id' and command == 'Once' else m['id'], 'ok': ok and bug != 'says no',
             'reason': 'x' * (128 if bug == 'long reason' else 0)}
        for _ in range(2 if bug == 'two replies' else 1):
            s.sendto(json.dumps(r).encode(), os.environ['HARMONY_HUB_SOCKET'])
        if os.environ.get('HARMONY_ON_DEMAND') and bug != 'on demand, stays':
            break
    if held and bug != 'held at stop':
        device.sendto(b'-' + held, ('127.0.0.1', port))


def rules(bug, work):
    """check_rules() on the plugin with this BUG"""
    sys.path.insert(0, HERE)
    from fake_hub import check_rules, failures
    manifest = os.path.join(work, 'manifest.json')
    with open(manifest, 'w') as f:
        json.dump(dict({'on_demand': True} if bug.startswith('on demand') else {'events': ['command_sent']},
                       id='bad-plugin-%d' % os.getpid(), entrypoint='bin/bad_plugin'), f)
    device = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    device.bind(('127.0.0.1', 0))
    down = [False]

    def seen(timeout):
        device.settimeout(timeout)
        try:
            key = device.recv(100)
        except socket.timeout:
            return None
        if key[:1] in b'+-':
            down[0] = key[:1] == b'+'
        return key

    def is_down():
        while seen(0.01):
            pass
        return down[0]
    check_rules(__file__, work, manifest, {'port': device.getsockname()[1]}, 'Key', seen, once='Once', hold='Hold',
                down=is_down, replies=bug != 'never replies, and says so', env_extra={'BUG': bug, 'PYTHONDONTWRITEBYTECODE': '1'})
    return 1 if failures else 0


def run(bug):
    with tempfile.TemporaryDirectory() as work:
        return subprocess.run([sys.executable, __file__, '--rules', bug, work], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True).stdout


if 'BUG' in os.environ:
    plugin(os.environ['BUG'])
elif sys.argv[1:2] == ['--rules']:
    sys.exit(rules(*sys.argv[2:]))
else:
    failed = 0
    with ThreadPoolExecutor(len(BUGS)) as pool:
        for (bug, rule), out in zip(BUGS.items(), pool.map(run, BUGS)):
            found = re.findall('  FAIL (.*)', out)
            good = 'its datagrams' in out and (any(rule in f for f in found) if rule else not found)
            print('  %s %s' % ('PASS' if good else 'FAIL', bug or 'no bug') + (': found "%s"' % rule if rule else ''))
            if not good:
                failed += 1
                print(out)
    print('fake Hub: %s' % ('all passed' if not failed else '%d FAILED' % failed))
    sys.exit(1 if failed else 0)
