#!/usr/bin/env python3
"""The Hub's side of a plugin, for the host tests (docs/PLUGINS.md of harmony-ng). Linux, needs gcc.

Hub(binary, work, manifest, config) starts the plugin as the Hub does: in its own folder and process
group, with the Hub's environment, on demand when the manifest says so. It sends commands and events in
the Hub's format and reads the replies.
check_rules(...) checks what every plugin has to keep. template/test_my_plugin.py uses both.

A quick check without a fake device (scripts/run_host_tests.sh leaves the binaries in build/host_tests),
with --no-reply for a plugin that does not reply when its device does not answer, as the template:
  fake_hub.py [--no-reply] <manifest.json> <binary> <command> [<config as JSON>]"""
import atexit, json, os, shutil, signal, socket, subprocess, sys, tempfile, time
from fake_ws import Plugin, check, failures, wait_for

START_S = 3          # the Hub waits so long for the socket of an on-demand plugin
STOP_S = 1           # from SIGTERM to SIGKILL
HELPERS_S = 8        # the same for the helpers a plugin started
REPLY_S = 5          # the longest wait for a reply
NEXT_COMMAND_S = 4.5 # a command waits so long behind an on-demand plugin that still runs
REPEAT_S = 0.18      # between two repeats of a held key (web app; a remote's keys: 0.3)
HOLD_S = 0.6         # a held key without a repeat or a release for so long is over
HERE = os.path.dirname(os.path.abspath(__file__))

BROKEN = [b'', b'{', b'[]', b'null', b'no JSON', b'\0\xff\xfe', b'{"command":', b'{"command":"', b'{"command":"\\',
          b'{"command":"\\u00', b'{"command":null,"action":[],"config":5}', b'{' * 4095, b'"' * 4095,
          b'{"command":"' + b'x' * 4000 + b'"}']


def processes(group, sock):
    """The processes of a plugin that run, as the Hub finds them: in its group, or with its socket in the environment"""
    found = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            with open('/proc/%s/stat' % pid) as f:
                state, _, its_group = f.read().rpartition(')')[2].split()[:3]
            with open('/proc/%s/environ' % pid, 'rb') as f:
                env = f.read().split(b'\0')
        except OSError:
            continue
        if state != 'Z' and (int(its_group) == group or b'HARMONY_SOCKET=' + sock.encode() in env):
            found.append(int(pid))
    return found


class Hub(Plugin):
    def __init__(self, binary, work, manifest, config=None, env_extra=None, on_demand=None):
        with open(manifest, encoding='utf-8-sig') as f:
            self.manifest = json.load(f)
        self.pid, self.config = self.manifest['id'], config or {}
        self.on_demand = self.manifest.get('on_demand', False) if on_demand is None else on_demand
        work = os.path.abspath(work)
        self.dir, self.data = os.path.join(work, self.pid), os.path.join(work, 'data')
        self.sock, self.hub_sock = os.path.join(work, self.pid + '.sock'), os.path.join(work, 'hub.sock')
        self.status_path = '/tmp/plugins/%s.status' % self.pid
        self.log_path, self.write_log = os.path.join(work, 'plugin.log'), os.path.join(work, 'writes.log')
        self.binary = os.path.join(self.dir, self.manifest['entrypoint'])
        for d in (os.path.dirname(self.binary), self.data, '/tmp/plugins'):
            os.makedirs(d, exist_ok=True)
        shutil.copy(manifest, os.path.join(self.dir, 'manifest.json'))
        shutil.copy(binary, self.binary)
        os.chmod(self.binary, 0o755)
        preload = os.path.join(work, 'write_log.so')
        subprocess.run(['gcc', '-shared', '-fPIC', '-o', preload, os.path.join(HERE, 'write_log.c'), '-ldl'], check=True)
        for old in (self.hub_sock, self.write_log):
            if os.path.exists(old):
                os.unlink(old)
        self.hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.hub.bind(self.hub_sock)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('HARMONY_') and k != 'TZ'}
        self.env.update(HARMONY_PLUGIN_ID=self.pid, HARMONY_SOCKET=self.sock, HARMONY_HUB_SOCKET=self.hub_sock,
                        HARMONY_PLUGIN_DATA=self.data, LD_PRELOAD=preload, WRITE_LOG=self.write_log)
        if self.on_demand:
            self.env['HARMONY_ON_DEMAND'] = '1'
        if self.manifest.get('events'):
            self.env['HARMONY_EVENTS'] = ','.join(self.manifest['events'])
        self.env.update(env_extra or {})
        # The options of a plugin built with -fsanitize=address: it may start although write_log.so is loaded first
        self.env['ASAN_OPTIONS'] = self.env.get('ASAN_OPTIONS', '') + ':verify_asan_link_order=0'
        self.asked, self.answers = [], []    # the ids given out; every datagram of the plugin
        self.slowest = 0                     # seconds until a reply came
        self.log = open(self.log_path, 'a')
        # Nothing of the plugin stays when the test ends early: "timeout" does not reach its process group
        self.proc = None
        atexit.register(self.kill, signal.SIGKILL)
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
        self.start()

    def start(self):
        """True when the plugin bound its socket in time"""
        if os.path.exists(self.sock):
            os.unlink(self.sock)
        self.proc = subprocess.Popen([self.binary, self.sock], cwd=self.dir, env=self.env, stdin=subprocess.DEVNULL,
                                     stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)
        self.started = wait_for(lambda: os.path.exists(self.sock) or not self.running(), START_S) and self.running()
        return self.started

    def running(self):
        return self.proc.poll() is None

    def kill(self, sig):
        for pid in processes(self.proc and self.proc.pid, self.sock):
            try:
                os.kill(pid, sig)
            except ProcessLookupError:
                pass

    def send_raw(self, data):
        """One datagram. Never waits: what a plugin with a full queue, or none that runs, does not take is lost."""
        while self.read():  # the Hub reads all the time: a full queue there would lose the plugin's answers
            pass
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
            try:
                s.sendto(data, socket.MSG_DONTWAIT, self.sock)
            except OSError as e:
                print('  [hub] datagram lost: %s' % e)

    def send(self, command, action='tap', **fields):
        """A command, with the config given to Hub() unless there is another. Returns its id."""
        msg = {'id': '3735928559-%d' % (len(self.asked) + 1), 'plugin_id': self.pid, 'hub_name': 'Harmony-NG Hub',
               'device_id': '1', 'device_name': 'Test device', 'command': command, 'action': action, 'value': 0,
               'ts': int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000), 'config': self.config}
        msg.update(fields)
        self.asked.append(msg['id'])
        self.send_raw(json.dumps(msg, separators=(',', ':'), ensure_ascii=False).encode())
        return msg['id']

    def event(self, name, data):
        self.send_raw(json.dumps({'event': name, 'data': data}, separators=(',', ':')).encode())

    def read(self, timeout=0.0):
        """The next datagram of the plugin, None when none came in time. All of them are in .answers."""
        self.hub.settimeout(max(timeout, 0.001))
        try:
            data = self.hub.recv(8192)
        except socket.timeout:
            return None
        try:
            msg = json.loads(data)
        except ValueError:
            msg = None
        self.answers.append(msg if isinstance(msg, dict) else {'not a JSON object': data})
        return self.answers[-1]

    def reply(self, asked, timeout=REPLY_S):
        """The reply to the command with this id, None when none came in time"""
        start = time.monotonic()
        end = start + timeout
        while True:
            for a in self.answers:
                if a.get('id') == asked:
                    self.slowest = max(self.slowest, time.monotonic() - start)
                    return a
            if self.read(end - time.monotonic()) is None and time.monotonic() >= end:
                return None

    def wrong_answers(self):
        """The datagrams of the plugin that the Hub cannot use"""
        while self.read():
            pass
        seen, wrong = set(), []
        for a in self.answers:
            if 'id' in a:
                good = a['id'] in self.asked and a['id'] not in seen and isinstance(a.get('ok'), bool) \
                    and isinstance(a.get('reason', ''), str) and len(a.get('reason', '').encode()) < 128
                seen.add(str(a['id']))
            else:
                good = a.get('reporter') == self.pid and isinstance(a.get('states'), list)
            if not good:
                wrong.append(a)
        return wrong

    def wrong_writes(self):
        """The paths the plugin wrote to that are not its own; None when its writes cannot be seen"""
        if not os.path.exists(self.write_log):
            return None
        with open(self.write_log, errors='replace') as f:
            paths = {os.path.normpath(p) for p in f.read().splitlines() if p}
        own = (self.data + '/', '/tmp/plugins/%s.' % self.pid, '/dev/', '/proc/')
        exact = (self.data, '/tmp/plugins', self.sock, '/tmp/hub_btstack.lock')  # the lock: "Bluetooth Helpers"
        return sorted(p for p in paths if p.startswith('/dev/shm/') or not (p in exact or p.startswith(own)))

    def stop(self):
        """As the Hub: the exit code, -9 when the plugin had to be killed"""
        self.kill(signal.SIGTERM)
        try:
            return self.proc.wait(STOP_S)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return self.proc.wait()

    def helpers_gone(self):
        """True when nothing the plugin started is left after a stop"""
        if wait_for(lambda: not processes(self.proc.pid, self.sock), HELPERS_S):
            return True
        self.kill(signal.SIGKILL)
        return False


def check_rules(binary, work, manifest, config, key, seen=None, once=None, hold=None, down=None, replies=True, env_extra=None):
    """The rules every plugin has to keep, one check() each.
      config   the device's settings: they lead to your fake device
      key      a command that the fake device takes
      seen     seen(timeout): the next thing the fake device got because of a command, None when nothing came
      once     a command that must run once per button press, however long the button is held
      hold     a command that goes on while its button is held: each repeat reaches the device, or, with
      down     down(): True while a key is down on the fake device, its key stays down there
      replies  False for a plugin that never replies to the Hub"""
    def forget(quiet=0.01):
        """How many things came, until nothing does for so long. They do not count any more."""
        end, n = time.monotonic() + 3, 0
        while seen and seen(quiet) is not None and time.monotonic() < end:
            n += 1
        return n

    def quiet(seconds=1.0):
        return not seen or seen(seconds) is None

    def works(hub):
        forget()
        asked = hub.send(key)
        reply = hub.reply(asked) if replies else {'ok': True}
        return bool(reply) and (not seen or (reply.get('ok') is True and seen(2) is not None))

    def count(hub, command, *actions):
        forget()
        for a in actions:
            hub.send(command, a)
        return forget(0.7)

    def ends(hub):
        if hub.slowest:
            print('  its slowest reply: %.1f s (a step with "stopOnError" waits 2 s for it)' % hub.slowest)
        answers, writes = hub.wrong_answers(), hub.wrong_writes()
        check('its datagrams to the Hub are right: %s' % (answers or 'the id of a command, "ok", once'), not answers)
        check('it can be seen what it writes (not for a static binary)', writes is not None)
        check('it writes to its data folder and /tmp/plugins/<id>.* only%s' % (': not ' + ', '.join(writes) if writes else ''), not writes)

    if json.load(open(manifest, encoding='utf-8-sig')).get('on_demand'):
        print('  on demand: one start for each command')
        hub = Hub(binary, work, manifest, config, env_extra)
        for name, ask in (('a command', lambda: check('a command: is done', works(hub))),
                          ('an unknown command', lambda: hub.send('NoSuchCommand'))):
            if hub.asked:
                hub.stop()
                hub.start()
            check('%s: starts, and binds its socket within %g s' % (name, START_S), hub.started)
            ask()
            check('%s: then it exits, before the next one is refused (%g s)' % (name, NEXT_COMMAND_S),
                  wait_for(lambda: not hub.running(), NEXT_COMMAND_S) and hub.proc.returncode >= 0)
        hub.stop()
        ends(hub)
        print('  the same plugin on an older Hub, which keeps it running')

    hub = Hub(binary, work, manifest, config, env_extra, on_demand=False)
    try:
        check('starts, and binds the socket the Hub names within %g s' % START_S, hub.started)
        check('a command is done%s' % (', with a reply in time' if replies else ''), works(hub))
        hub.send('NoSuchCommand')
        time.sleep(0.3)
        check('a command after an unknown one is done', works(hub))
        cut = json.dumps({'command': key, 'config': config}).encode()
        for data in BROKEN + [cut[:len(cut) // 2]]:
            hub.send_raw(data)
            time.sleep(0.05)
            if not hub.running():
                check('survives the broken message %r' % data[:40], False)
                hub.start()
        time.sleep(0.5)
        check('a command after broken messages is done', works(hub))
        if hub.manifest.get('events') and seen:
            time.sleep(0.5)
            forget()
            hub.event('command_sent', {'device': '1', 'command': key, 'transport': 'ir', 'action': 'tap', 'config': config})
            check('an event that names a command does not run it', quiet())
        if once:
            tap = count(hub, once, 'tap')
            check('a held %s runs once, as a tap does' % once, tap > 0 and count(hub, once, 'press', 'repeat', 'repeat', 'release') == tap)
        if hold:
            alone = 0 if down else count(hub, hold, 'press', 'release')
            forget()
            hub.send(hold, 'press')
            held = not down or wait_for(down, 1)
            for _ in range(8):
                time.sleep(REPEAT_S)
                hub.send(hold, 'repeat')
                held = held and (not down or down())
            time.sleep(0.3)
            check('a held %s %s' % (hold, 'stays down' if down else 'goes on with its repeats'), held and (down or not seen or forget() > alone))
            hub.send(hold, 'release')
            time.sleep(0.3)
            forget()
            check('its release ends it', quiet() and not (down and down()))
            hub.send(hold, 'press')
            time.sleep(HOLD_S + 0.4)
            forget()
            check('without a release it ends by itself', quiet() and not (down and down()))
            if down:
                hub.send(hold, 'press')
                wait_for(down, 1)
        check('still runs', hub.running())
    finally:
        code = hub.stop()
    check('stops within %g s of SIGTERM' % STOP_S, code >= 0 or code == -signal.SIGTERM)
    check('leaves no process behind', hub.helpers_gone())
    if hold and down:
        check('a key that was down at the stop is released', wait_for(lambda: not down(), 0.5))
    ends(hub)


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '--no-reply']
    if len(args) not in (3, 4):
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as tmp:
        check_rules(args[1], tmp, args[0], json.loads(args[3]) if len(args) == 4 else {}, args[2], replies='--no-reply' not in sys.argv)
        if failures:
            print(open(os.path.join(tmp, 'plugin.log'), errors='replace').read())
    sys.exit(1 if failures else 0)
