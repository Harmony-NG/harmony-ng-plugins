#!/usr/bin/env python3
"""scripts/fake_hub.py: a plugin that keeps the rules passes, and each broken rule is found, by its name.

The plugin here is this file, started with a BUG. Its device is a UDP socket of the test, which gets
"<key>", or "+<key>" and "-<key>" for a key that is held down."""
import ctypes, json, os, re, signal, socket, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
# The calls that write, create or remove: name -> arguments, with FILE for a path outside the plugin's folders
FILE, HERE_FD, MODE = object(), -100, 0o600
OPEN, MAKE, TEMP, MOVE = (FILE, os.O_WRONLY | os.O_CREAT, MODE), (FILE, MODE), (FILE,), (b'none', FILE)
WRITES = {
    'open': OPEN, 'open64': OPEN, '__open_2': (FILE, os.O_WRONLY), '__open64_2': (FILE, os.O_WRONLY),
    'openat': (HERE_FD,) + OPEN, 'openat64': (HERE_FD,) + OPEN, 'creat': MAKE, 'creat64': MAKE,
    'fopen': (FILE, b'w'), 'fopen64': (FILE, b'a'), 'mkdir': MAKE, 'mkdirat': (HERE_FD,) + MAKE, 'mkfifo': MAKE,
    'mkstemp': TEMP, 'mkstemp64': TEMP, 'mkdtemp': TEMP, 'mkostemp': (FILE, 0), 'mkostemp64': (FILE, 0),
    'truncate': (FILE, 0), 'truncate64': (FILE, 0), 'unlink': (FILE,), 'unlinkat': (HERE_FD, FILE, 0),
    'rmdir': (FILE,), 'remove': (FILE,), 'rename': MOVE, 'renameat': (HERE_FD, b'none', HERE_FD, FILE),
    'renameat2': (HERE_FD, b'none', HERE_FD, FILE, 0), 'link': MOVE, 'linkat': (HERE_FD, b'none', HERE_FD, FILE, 0),
    'symlink': MOVE, 'symlinkat': (b'none', HERE_FD, FILE)}
# The broken rule, as fake_hub.py names it. With a list: and all of these in the same line.
BUGS = {
    '': None,
    'never replies, and says so': None,
    'late socket': 'binds the socket',
    'no reply': 'with a reply in time',
    'cuts the id': 'with a reply in time',
    'id as a number': 'with a reply in time',
    'other id': 'its datagrams to the Hub',
    'two replies': 'its datagrams to the Hub',
    'long reason': 'its datagrams to the Hub',
    'ok is 1': 'its datagrams to the Hub',
    'no JSON': 'its datagrams to the Hub',
    'wrong state report': 'its datagrams to the Hub',
    'right state report': None,
    'says no': 'with a reply in time',
    'ends on unknown': 'after an unknown one',
    'ends on broken': 'survives the broken message',
    'deaf after broken': 'a command after broken messages',
    'runs events': 'an event that names a command',
    'runs repeats': 'a held Once runs once',
    'taps a hold': 'a held Hold stays down',
    'by repeats': None,
    'by repeats, ignores them': 'a held Hold goes on',
    'no release': 'its release ends it',
    'waits for release': 'without a release it ends',
    'held at stop': 'down at the stop is released',
    'ignores SIGTERM': 'stops within',
    'stops after 3 s': 'stops within',
    'crashes at the stop': 'stops within',
    'exits with 1': None,
    'leaves a helper': 'leaves no process',
    'leaves a helper in its own session': 'leaves no process',
    'writes outside': ['writes to its data folder', '/dev/shm/'] + ['/%s.' % name for name in WRITES],
    'static binary': 'it can be seen what it writes',
    'on demand': None,
    'on demand, exits with 1': None,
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
    libc = ctypes.CDLL(None)
    libc.open(b'/tmp/hub_btstack.lock', os.O_WRONLY)  # allowed, and nothing is created
    if bug == 'writes outside':
        libc.open(b'/dev/shm/none/file', os.O_WRONLY)
        for name, args in WRITES.items():
            getattr(libc, name)(*(ctypes.create_string_buffer(b'%s.XXXXXX' % name.encode()) if a is FILE else a for a in args))
    if bug.startswith('leaves a helper'):
        subprocess.Popen(['sh', '-c', 'trap "" TERM; sleep 30 & wait; wait'], start_new_session=bug.endswith('session'))
    port, broken = 0, False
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
            broken = True
            continue
        if bug == 'deaf after broken' and broken:
            continue
        key = command.encode()

        def tell(what):
            device.sendto(what, ('127.0.0.1', port))
        ok = command in ('Key', 'Once', 'Hold')
        if bug == 'ends on unknown' and not ok:
            break
        if command == 'Hold' and action != 'tap' and bug != 'taps a hold' and not bug.startswith('by repeats'):
            if action == 'press':
                tell(b'+' + key)
                held = key
            elif action == 'release' and held and bug != 'no release':
                tell(b'-' + key)
                held = None
            last = time.monotonic() + (60 if bug == 'no release' else 0)
        elif ok and (action in ('tap', 'press') or bug == 'runs repeats' or (bug == 'by repeats' and command == 'Hold' and action == 'repeat')):
            tell(key)
        if 'id' not in m or bug in ('no reply', 'never replies, and says so'):
            continue
        r = {'id': m['id'], 'ok': ok and bug != 'says no', 'reason': 'x' * (128 if bug == 'long reason' else 0)}
        if bug == 'other id' and command == 'Once':
            r['id'] = '99'
        elif bug == 'cuts the id':
            r['id'] = r['id'][:7]
        elif bug == 'id as a number':
            r['id'] = r['id'].split('-')[0]
        elif bug == 'ok is 1':
            r['ok'] = 1
        out = [json.dumps(r)] * (2 if bug == 'two replies' else 1)
        if bug == 'no JSON':
            out.append('done')
        elif bug.endswith('state report'):
            out.append(json.dumps({'reporter': os.environ['HARMONY_PLUGIN_ID'], 'states': {} if bug.startswith('wrong') else []}))
        for data in out:
            s.sendto(data.encode(), os.environ['HARMONY_HUB_SOCKET'])
        if os.environ.get('HARMONY_ON_DEMAND') and bug != 'on demand, stays':
            break
    if held and bug != 'held at stop':
        device.sendto(b'-' + held, ('127.0.0.1', port))
    time.sleep(3 if bug == 'stops after 3 s' else 0)
    if bug == 'crashes at the stop':
        os.abort()
    sys.exit(bug.endswith('exits with 1'))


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
    env = {'BUG': bug, 'PYTHONDONTWRITEBYTECODE': '1'}
    if bug == 'static binary':
        env['LD_PRELOAD'] = ''  # what a static binary makes of it
    check_rules(__file__, work, manifest, {'port': device.getsockname()[1]}, 'Key', seen, once='Once', hold='Hold',
                down=None if bug.startswith('by repeats') else is_down, replies=bug != 'never replies, and says so', env_extra=env)
    return 1 if failures else 0


def run(bug):
    with tempfile.TemporaryDirectory() as work:
        return subprocess.run([sys.executable, __file__, '--rules', bug, work], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True).stdout


def stopped():
    """The processes left of a plugin with a helper, both deaf to SIGTERM, when its test is stopped"""
    from fake_hub import processes, wait_for
    with tempfile.TemporaryDirectory() as work:
        test = subprocess.Popen([sys.executable, __file__, '--rules', 'leaves a helper in its own session', work],
                                stdout=subprocess.DEVNULL)
        sock = os.path.join(work, 'bad-plugin-%d.sock' % test.pid)
        started = wait_for(lambda: len(processes(None, sock)) > 1, 10)
        test.terminate()
        test.wait()
        return processes(None, sock) if started else 'it did not start'


if 'BUG' in os.environ:
    plugin(os.environ['BUG'])
elif sys.argv[1:2] == ['--rules']:
    sys.exit(rules(*sys.argv[2:]))
else:
    failed = 0
    with ThreadPoolExecutor(len(BUGS)) as pool:
        for (bug, rule), out in zip(BUGS.items(), pool.map(run, BUGS)):
            found = re.findall('  FAIL (.*)', out)
            parts = [rule] if isinstance(rule, str) else rule
            good = 'its datagrams' in out and (any(all(p in f for p in parts) for f in found) if rule else not found)
            print('  %s %s' % ('PASS' if good else 'FAIL', bug or 'no bug') + (': found "%s"' % parts[0] if rule else ''))
            if not good:
                failed += 1
                print(out)
    left = stopped()
    print('  %s a test that is stopped leaves no process%s' % (('FAIL', ': %s' % left) if left else ('PASS', '')))
    failed += bool(left)
    print('fake Hub: %s' % ('all passed' if not failed else '%d FAILED' % failed))
    sys.exit(1 if failed else 0)
