#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 pimw1
"""sony-bravia-theatre against a fake Quad (TCP 127.0.0.1) and a fake Hub socket. No real device.

FakeQuad does what a real HT-A9M2 was measured to do: ACK for an input in standby that it ignores,
power "off" for 1.0 s after PowerOn, its own silent change to "tv" at 0.45 s and again right after
power on when HDMI was selected before, and a request lost when it is sent before the last answer.

Usage: test_fake_quad.py <bin> <work> [name ...]   (the scenarios run at the same time)"""
import concurrent.futures, json, os, shutil, signal, socket, sys, tempfile, threading, time, traceback
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, wait_for  # noqa: E402

BIN, WORK, ONLY = sys.argv[1], sys.argv[2], sys.argv[3:]
ID, STANDBY = 'sony-bravia-theatre', 'device is in standby'
P, V, I = 'main.power', 'main.volumestep', 'main.input'
REAR, BASS, VOICE, FIELD = 'main.rearvolumestep', 'main.bassstep', 'audio.voiceenhancer', 'audio.soundfield'
NIGHT, CEC, STBY, MUTE = 'audio.nightmode', 'hdmi.cec', 'system.autostandby', 'main.mute'
# every setting with the value the fake Quad starts with
SETTINGS = {REAR: 0, BASS: 5, VOICE: 'upoff', FIELD: 'off', NIGHT: 'off', CEC: 'on', STBY: 'off', MUTE: 'off'}


class FakeQuad:
    def __init__(self, power='on', inp='hdmi1', volume=28, boot=1.0, online=True):
        self.s = dict(SETTINGS, **{P: power, V: volume, I: inp})
        self.fault = {}      # of a setting: {'get' or 'set': 'lost', 'ERR', 'NAK', 'ignored', 'done, ERR', 'done, lost' or a value}
        self.hook = {}       # of a setting: called once instead of the answer to its next read, with (connection, answer)
        self.raw = []        # every line received
        self.tell_settings = True                       # a setting that a request changed is notified
        self.swallow = self.eat = False                 # what comes right after an unanswered setting is lost too
        self.eaten = []
        self.setting_ms = 10                            # an accepted setting changes after so long
        self.boot, self.never_on, self.starting = boot, False, None
        self.ignore_inputs = self.nak = self.mute = 0  # so many requests ignored after ACK / refused / unanswered
        self.revert_after = None                        # an input set goes back to tv after so long
        self.lie = False                                # an input notification that is not true
        self.off_on_input = False
        self.vol_fault = None                           # of each volume set: 'lost', 'ERR', 'ignored', 'done, ERR' or 'done, lost'
        self.lose_on = self.lose_on_ack = 0             # so many PowerOn requests lost / carried out without ACK
        self.lose_reads = self.err_reads = 0            # so many reads unanswered / answered ERR
        self.err_hold = None                            # (from, until): the first ERR to a command's read after from waits until
        self.held, self.asked_at = [], 0
        self.dead = set()                               # connections that take data and never answer
        self.refuse_on = None                           # the answer to a PowerOn while it is on or starting, None: ACK
        self.busy, self.busy_answer = 0, 'ERR'          # so long after it went off a PowerOn is refused, with this
        self.busy_until, self.refused = 0, 0
        self.err_sets = 0                               # so many inputs carried out, but answered ERR
        self.lose_off = self.lose_off_ack = 0           # so many PowerOff requests lost / carried out without ACK
        self.err_off = 0                                # carried out, but answered ERR
        self.ignore_off = 0                             # acknowledged, and nothing happens
        self.refuse_until = 0                           # connections before that are closed at once
        self.reads = {'ERR': 0, 'lost': 0}
        self.style = 'plain'                            # split, joined
        self.log, self.overlaps, self.clients, self.lock = [], 0, [], threading.RLock()
        self.trail = []                                 # what the plugin can know of the power: (time, what)
        self.old_answer = 0                             # so many "off" reads answered after an "on" notification
        self.err_after_old = 0
        self.slow_reads = 0                             # so many reads answered 0.3 s late
        self.on_at = None
        self.accepted = 0
        self.srv = socket.socket()
        if not online:
            # Nobody may answer on this port, so it must stay reserved for the whole scenario. The scenarios run at
            # the same time: a port that is closed is free, the system can give it to the fake Quad of another one,
            # and the plugin then finds a Quad that works. Bound without listen(), the port refuses each connection
            # and nobody else can get it. Without SO_REUSEADDR, which would let another socket bind it too.
            self.srv.bind(('127.0.0.1', 0))
            self.port = self.srv.getsockname()[1]
            return
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.port = self.srv.getsockname()[1]
        self.srv.listen(4)
        threading.Thread(target=self.accept, daemon=True).start()

    def later(self, secs, fn):
        t = threading.Timer(secs, fn)
        t.daemon = True
        t.start()

    def tx(self, c, *objs):
        b = ''.join(json.dumps(o, separators=(',', ':')) for o in objs).encode()
        try:
            if self.style == 'split':
                for i in range(0, len(b), 7):
                    c.sendall(b[i:i + 7])
                    time.sleep(0.002)
            else:
                c.sendall(b)
        except OSError:
            pass

    def notify(self, f, v):
        with self.lock:
            if f == P and v == 'on':
                self.trail.append((time.monotonic(), 'on notified'))
            for c in list(self.clients):
                self.tx(c, {'feature': f, 'type': 'notify', 'value': str(v)},
                        {'feature': 'audio.voicezoom3', 'type': 'notify', 'value': 'off'})

    def set(self, f, v, tell=True):
        with self.lock:
            self.s[f] = v
            if f == P and v == 'on':
                self.on_at = time.monotonic()
        if tell:
            self.notify(f, v)

    def start(self):
        """PowerOn, by the plugin or by the Sony remote"""
        if self.s[P] == 'on' or self.starting or self.never_on:
            return
        me = self.starting = object()
        before = self.s[I]

        def own_input():
            if self.starting is me and before == 'hdmi1':
                self.set(I, 'tv', tell=False)

        def on():
            if self.starting is not me:
                return
            self.set(P, 'on')
            if before == 'hdmi1':
                self.later(0.045, lambda: self.set(I, 'tv', tell=False))
            self.starting = None
        self.later(self.boot * 0.45, own_input)
        self.later(self.boot, on)

    def handle_setting(self, c, m):
        """a setting: the faults of the other features do not count for it, nor its own for them"""
        f, v = m['feature'], m.get('value')
        self.log.append((time.monotonic(), m['type'], f, v, self.s[P]))
        fault = self.fault.get(f, {}).get(m['type'])
        if c in self.dead or fault == 'lost':
            self.eat = self.swallow
            return
        r = {'id': m['id'], 'type': 'result'}
        if m['type'] == 'get':
            r = dict(r, feature=f, value=str(self.s[f]) if fault is None else fault)
            hook = self.hook.pop(f, None)
            hook(c, r) if hook else self.tx(c, r)
            return
        if fault != 'done, lost':
            self.tx(c, dict(r, value={'ERR': 'ERR', 'NAK': 'NAK', 'done, ERR': 'ERR'}.get(fault, 'ACK')))
        if fault in (None, 'done, ERR', 'done, lost') and self.s[P] == 'on':
            self.later(self.setting_ms / 1000, lambda: self.set(f, v, self.tell_settings))

    def handle(self, c, m):
        f, t0 = m['feature'], time.monotonic()
        if self.eat:
            self.eat = False
            self.eaten.append((m['type'], f))
            if f == P:
                self.trail.append((t0 + 1.0, 'unanswered'))
            return
        if f in SETTINGS:
            with self.lock:
                self.handle_setting(c, m)
            return
        with self.lock:
            if m['type'] == 'get' and f == P:
                lost = c in self.dead or self.lose_reads or (self.mute and not self.err_reads)
                self.trail.append((t0 + 1.0, 'unanswered') if lost else
                                  (t0, 'ERR' if self.err_reads else 'old' if self.old_answer else 'read ' + self.s[P]))
            if c in self.dead:
                return
            self.log.append((t0, m['type'], f, m.get('value'), self.s[P]))
            gap, self.asked_at = t0 - self.asked_at, t0
            if m['type'] == 'set' and f == P and m['value'] == 'on':
                if self.lose_on:
                    self.lose_on -= 1
                    return
                if self.lose_on_ack:
                    self.lose_on_ack -= 1
                    self.start()
                    return
                if t0 < self.busy_until:
                    self.refused += 1
                    self.tx(c, {'id': m['id'], 'type': 'result', 'value': self.busy_answer})
                    return
                if self.refuse_on and (self.s[P] == 'on' or self.starting):
                    self.tx(c, {'id': m['id'], 'type': 'result', 'value': self.refuse_on})
                    return
            if m['type'] == 'get' and self.lose_reads:
                self.lose_reads -= 1
                self.reads['lost'] += 1
                return
            if m['type'] == 'get' and self.err_reads:
                self.err_reads -= 1
                self.reads['ERR'] += 1
                answer = lambda: self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})  # noqa: E731
                # a command reads the power each 100 ms; a status read comes right behind another request
                if self.err_hold and f == P and t0 >= self.err_hold[0] and gap > 0.05:
                    until, self.err_hold = self.err_hold[1], None
                    self.held.append((t0, until))
                    self.later(max(0, until - t0), answer)
                else:
                    answer()
                return
            if self.mute:
                self.mute -= 1
                return
            if m['type'] == 'get' and self.slow_reads:
                self.slow_reads -= 1
                self.later(0.3, lambda: self.tx(c, {'feature': f, 'id': m['id'], 'type': 'result', 'value': str(self.s[f])}))
                return
            if m['type'] == 'get':
                r = {'feature': f, 'id': m['id'], 'type': 'result', 'value': str(self.s[f])}
                if f == P and self.old_answer:
                    self.old_answer -= 1
                    self.err_reads = self.err_after_old
                    self.set(P, 'on')
                    r['value'] = 'off'
                if self.style == 'joined':
                    self.tx(c, {'feature': 'audio.nightmode', 'type': 'notify', 'value': '}{"\\'}, r,
                            {'feature': 'system.autostandby', 'type': 'notify', 'value': 'off'})
                else:
                    self.tx(c, r)
                return
            if m['type'] == 'set' and f == P and m['value'] == 'off':
                if self.lose_off:
                    self.lose_off -= 1
                    return
                if self.lose_off_ack or self.err_off:
                    if self.lose_off_ack:
                        self.lose_off_ack -= 1
                    else:
                        self.err_off -= 1
                        self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})
                    self.later(0.045, lambda: self.set(P, 'off'))
                    return
                if self.ignore_off:
                    self.ignore_off -= 1
                    self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ACK'})
                    return
            if self.err_sets and f == I:
                self.err_sets -= 1
                self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})
                self.later(0.04, lambda: self.set(I, m['value']))
                return
            if f == V and self.vol_fault:
                if 'lost' not in self.vol_fault:
                    self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR' if 'ERR' in self.vol_fault else 'ACK'})
                if 'done' in self.vol_fault:
                    self.later(0.01, lambda: self.set(V, int(m['value'])))
                return
            nak = self.nak
            self.nak = max(0, nak - 1)
            self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'NAK' if nak else 'ACK'})
            if nak:
                return
            v = m['value']
            if f == P:
                if v == 'on':
                    self.start()
                else:
                    self.starting = None
                    if self.s[P] == 'on':
                        self.busy_until = t0 + self.busy
                    self.later(0.045, lambda: self.set(P, 'off'))
            elif f == V:
                if self.s[P] == 'on':
                    self.later(0.01, lambda: self.set(V, int(v)))
            elif self.s[P] == 'on' or self.starting:
                if self.off_on_input:
                    self.set(P, 'off', tell=False)
                elif self.ignore_inputs:
                    self.ignore_inputs -= 1
                    if self.lie:
                        self.later(0.1, lambda: self.notify(I, v))
                else:
                    self.later(0.04, lambda: self.set(I, v))
                    if self.revert_after:
                        self.later(self.revert_after, lambda: self.set(I, 'tv', tell=False))
            # in standby: acknowledged, ignored

    def accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            if time.monotonic() < self.refuse_until:
                c.close()
                continue
            self.accepted += 1
            self.clients.append(c)
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        buf = b''
        while True:
            try:
                d = c.recv(4096)
            except OSError:
                d = b''
            if not d:
                break
            buf += d
            lines = buf.split(b'\n')
            buf = lines.pop()
            if len(lines) > 1:  # sent before the last answer: the real Quad lost one
                self.overlaps += 1
                lines = lines[:1]
            for ln in lines:
                time.sleep(0.003)
                self.raw.append(ln.decode())
                self.handle(c, json.loads(ln))
        if c in self.clients:
            self.clients.remove(c)
            self.trail.append((time.monotonic(), 'connection lost'))

    def drop(self):
        for c in list(self.clients):
            c.shutdown(socket.SHUT_RDWR)

    def close(self):
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()
        self.drop()

    def close_port(self):
        """from now on a connection is refused (RST), and the ones there are end"""
        self.close()

    def open_port(self):
        s = socket.socket()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(('127.0.0.1', self.port))
        s.listen(4)
        self.srv = s
        threading.Thread(target=self.accept, daemon=True).start()

    def sets(self, f=None):
        return [x for x in list(self.log) if x[1] == 'set' and (f is None or x[2] == f)]


class Bench:
    """One fake Quad, one fake Hub and one plugin"""

    def __init__(self, name, inputs=True, source='plugin', online=True, log_pipe=False, **quad):
        self.name, self.lines, self.bad = name, [], 0
        self.p, self.log, self.ended = None, '', False
        self.q = FakeQuad(online=online, **quad)
        self.dir = tempfile.mkdtemp(prefix='quad-')  # a socket path has 108 bytes
        self.hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.hub.bind(self.dir + '/hub.sock')
        self.replies, self.reports, self.n = {}, [], 0
        self.false_off, self.unread, self.offs_reported = [], [], 0
        threading.Thread(target=self.listen, daemon=True).start()
        self.cfg = {'host': '127.0.0.1', 'port': self.q.port}
        dev = {'id': '7', 'name': 'Quad', 'plugin': ID, 'config': self.cfg, 'stateSource': source}
        if inputs:
            dev['inputs'] = [{'name': 'TV (eARC)', 'command': 'InputTV'}, {'name': 'Speler "HDMI"', 'command': 'InputHDMI'}]
        self.devices = self.dir + '/devices.json'
        json.dump({'devices': [{'id': 1, 'config': [1, {'a': None}], 'inputs': None, 'x': 'é\\"'}, dev]}, open(self.devices, 'w'))
        self.pipe, self.piped = None, b''
        if log_pipe:  # the plugin logs to a pipe: while that is full, it waits at its next line
            os.mkfifo(self.dir + '/plugin.log')
            self.pipe = os.open(self.dir + '/plugin.log', os.O_RDWR | os.O_NONBLOCK)
        self.p = Plugin(BIN, self.dir, ID, {'HARMONY_HUB_SOCKET': self.dir + '/hub.sock', 'HARMONY_DEVICES_FILE': self.devices})
        if online:
            wait_for(lambda: len(self.q.log) >= 2)
            time.sleep(1.4 if self.q.s[P] == 'on' else 0.2)  # a Quad found on is trusted after 1 s
            self.q.log.clear()

    def listen(self):
        while True:
            try:
                m = json.loads(self.hub.recv(8192))
            except OSError:
                return
            if 'states' in m:
                # for every scenario: "off" is reported only when it is (0.3 s: a report on its way)
                if m['states'][0]['power'] == 'off' and self.q.s[P] == 'on' and time.monotonic() - (self.q.on_at or 0) > 0.3:
                    self.false_off.append((time.monotonic(), m['states'][0]))
                if m['states'][0]['power'] == 'off':
                    self.offs_reported += 1
                    why = self.unread_off(time.monotonic())
                    if why:
                        self.unread.append(why)
                self.reports.append((time.monotonic(), m['states'][0]))
            else:
                self.replies.setdefault(m['id'], []).append((time.monotonic(), m['ok'], m.get('reason', '')))

    def unread_off(self, now):
        """None when the last the plugin could know is a read that said off, not longer ago than two polls.
        0.15 s: what is on its way counts neither for nor against it"""
        with self.q.lock:
            trail = list(self.q.trail)
        if any(w == 'read off' and now - 0.15 < t <= now for t, w in trail):
            return None
        known = sorted(x for x in trail if x[0] <= now - 0.15)
        if known and known[-1][1] == 'read off' and now - known[-1][0] < 30:
            return None
        return now, known[-3:]

    def send(self, cmd, action='tap', value=0, rid=True):
        self.n += 1
        i = 'r%d' % self.n
        extra = {'id': i} if rid else {}
        self.p.send(cmd, action, device_id='7', device_name='Quad', value=value, config=self.cfg, **extra)
        return i

    def reply(self, i, timeout=6):
        r = wait_for(lambda: self.replies.get(i), timeout)
        return r[0] if r else (0, None, 'NO REPLY')

    def check(self, what, ok, seen=''):
        self.lines.append('  %s %s: %s%s' % ('PASS' if ok else 'FAIL', self.name, what, '' if ok else '   <- %r' % (seen,)))
        self.bad += not ok

    def ok(self, what, i, timeout=6):
        r = self.reply(i, timeout)
        self.check(what, r[1] is True, r)
        return r[0]

    def fails(self, what, i, reason, timeout=6):
        r = self.reply(i, timeout)
        self.check(what, r[1] is False and reason in r[2], r)
        return r[0]

    def logged(self, text):
        """how often the plugin logged it"""
        with open(self.p.log_path, errors='replace') as f:
            return f.read().count(text)

    def fill_pipe(self):
        for size in (4096, 1):
            try:
                while True:
                    os.write(self.pipe, b'#' * size)
            except BlockingIOError:
                pass

    def empty_pipe(self):
        try:
            while True:
                self.piped += os.read(self.pipe, 65536).replace(b'#', b'')
        except BlockingIOError:
            pass

    def last(self):
        return self.reports[-1][1] if self.reports else {}

    def end(self, power_on=0):
        self.check('PowerOn sent %d times' % power_on, [x[3] for x in self.q.sets(P)].count('on') == power_on, self.q.sets(P))
        self.check('one request at a time', self.q.overlaps == 0, self.q.overlaps)
        self.check('never reported off while it was on', not self.false_off, self.false_off)
        self.check('off reported only after a read that still counts', not self.unread, self.unread)
        self.check('one reply for each command', all(len(r) == 1 for r in self.replies.values()), self.replies)
        code = self.p.stop()
        self.check('stops cleanly', code == 0, code)
        self.cleanup()

    def cleanup(self):
        """also after an exception: no plugin and no folder is left behind, the log is kept for the report"""
        if self.ended:
            return
        self.ended = True
        if self.pipe is not None:
            self.empty_pipe()  # it cannot stop while it waits
        if self.p:
            if self.p.proc.poll() is None:
                self.p.stop()
            self.p.log.close()
            if self.pipe is not None:
                self.empty_pipe()
                os.close(self.pipe)
                os.unlink(self.p.log_path)
                with open(self.p.log_path, 'wb') as f:
                    f.write(self.piped)
            with open(self.p.log_path, errors='replace') as f:
                self.log = f.read()
        self.q.srv.close()
        self.hub.close()
        shutil.rmtree(self.dir, ignore_errors=True)


def standby(name):
    """1-3: off, an input comes: refused, nothing sent, not turned on, whatever the ACK"""
    b = Bench(name, power='off')
    for cmd in ('InputHDMI', 'InputTV', 'InputHDMI'):
        b.fails(cmd + ' in standby is refused', b.send(cmd), STANDBY)
    time.sleep(1.5)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.check('still off', b.q.s[P] == 'off')
    b.fails('volume in standby is refused', b.send('VolumeUp'), STANDBY)
    b.check('nothing was set at all', not b.q.sets(), b.q.sets())
    b.check('reported off, no input', b.last().get('power') == 'off' and b.last().get('input') is None, b.last())
    i = b.send('PowerOn')
    b.ok('PowerOn afterwards works', i)
    time.sleep(2.6)
    b.check('the refused input is not applied later', not b.q.sets(I) and b.q.s[I] == 'tv', b.q.sets())
    b.end(power_on=1)


def standby_unnoticed(name):
    """the Quad went off and its notification got lost: the fresh read finds it"""
    b = Bench(name)
    b.q.set(P, 'off', tell=False)
    b.fails('InputTV is refused', b.send('InputTV'), STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end()


def standby_after_ack(name):
    """3: it goes off between the power read and the input: ACK is no success"""
    b = Bench(name)
    b.q.off_on_input = True
    b.fails('InputTV is refused after its ACK', b.send('InputTV'), STANDBY)
    b.check('one request, no retry in standby', len(b.q.sets(I)) == 1, b.q.sets())
    b.end()


def queued(name, cmd='InputHDMI', want='hdmi1', before='hdmi1', boot=1.0, gap=0.0):
    """4-5: PowerOn, then an input: sent 1 s after a read said on, then verified"""
    b = Bench(name, power='off', inp=before, boot=boot)
    t = time.monotonic()
    on = b.send('PowerOn')
    time.sleep(gap)
    i = b.send(cmd)
    t_on = b.ok('PowerOn', on, boot + 3)
    b.check('PowerOn answered only when it is on', b.q.on_at and t_on >= b.q.on_at, (t_on, b.q.on_at))
    t_in = b.ok(cmd, i, boot + 5)
    sets = b.q.sets(I)
    b.check('one input request', len(sets) == 1, sets)
    first_on = b.q.on_at
    b.check('sent 1.0 to 1.3 s after power on', 1.0 <= sets[0][0] - first_on <= 1.3, sets[0][0] - first_on)
    b.check('two reads of the input before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and sets[0][0] < x[0] < t_in]) >= 2, b.q.log)
    b.check('the Quad is on ' + want, b.q.s[I] == want, b.q.s)
    if boot <= 1:
        b.check('answered within 5 s', t_in - t < 5, t_in - t)
    name_of = {'tv': 'TV (eARC)', 'hdmi1': 'Speler "HDMI"'}[want]
    b.check('state reported', wait_for(lambda: b.last().get('input') == name_of), b.last())
    early = [r for at, r in b.reports if r['input'] and at < first_on + 1.0]
    b.check('no input reported while it started', not early, early)
    b.end(power_on=1)


def queued_tv(name):
    queued(name, 'InputTV', 'tv', 'hdmi1')


def queued_from_tv(name):
    queued(name, 'InputHDMI', 'hdmi1', 'tv', gap=0.5)


def queued_slow_start(name):
    queued(name, boot=3.0)


def queued_latest(name):
    """two inputs while it starts: the later one counts"""
    b = Bench(name, power='off')
    b.send('PowerOn')
    a, c = b.send('InputTV'), b.send('InputHDMI')
    b.fails('the first is replaced', a, 'replaced')
    b.ok('the second', c)
    b.check('only hdmi1 was requested', [x[3] for x in b.q.sets(I)] == ['hdmi1'], b.q.sets())
    b.end(power_on=1)


def never_on(name):
    """PowerOn is acknowledged and nothing happens: both fail"""
    b = Bench(name, power='off')
    b.q.never_on = True
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    b.fails('PowerOn', on, 'did not turn on', 20)
    b.fails('the queued input', i, STANDBY, 20)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def power_on_refused(name):
    """refused each time: 8 in all, and then nothing more"""
    b = Bench(name, power='off')
    b.q.nak = 10 ** 6
    on, i = b.send('PowerOn'), b.send('InputTV')
    t = b.fails('PowerOn with NAK', on, 'device refused the command', 16)
    b.check('after about 12 s', 11.9 <= t - b.q.sets(P)[0][0] <= 13.4, t - b.q.sets(P)[0][0])
    b.fails('the queued input', i, STANDBY)
    b.check('each answer is logged', b.logged('PowerOn refused, the answer: {') == 8 and b.logged('"value":"NAK"') == 8)
    ons(b)
    time.sleep(3)
    b.check('nothing is sent afterwards', len(b.q.sets()) == 8, b.q.sets())
    b.end(power_on=8)


# ---- PowerOn while the Quad is on or starts by itself, over a connection that is there

def found_on(name, **quad):
    """on, read so, and it refuses a PowerOn"""
    b = Bench(name, inp='tv', **quad)
    b.q.on_at = time.monotonic() - 5
    b.q.refuse_on = 'NAK'
    return b


def on_already(name):
    """known to be on: a read, no PowerOn"""
    b = found_on(name)
    t = time.monotonic()
    t_on, _ = started(b, *pair(b), sends=0)
    b.check('PowerOn within 0.5 s', t_on - t < 0.5, t_on - t)
    b.check('power was read first', b.q.log[0][1:3] == ('get', P), b.q.log[:3])


def on_unnoticed(name, answer='NAK'):
    """it went on without a word: the PowerOn is refused, and a read says on"""
    b = Bench(name, power='off', inp='tv')
    b.q.refuse_on = answer
    b.q.set(P, 'on', tell=False)
    on, i = pair(b)
    b.ok('PowerOn', on, 1)
    b.check('the answer is logged', b.logged('PowerOn refused, the answer: {') == 1 and b.logged('"value":"%s"' % answer) == 1)
    started(b, on, i)


def on_unnoticed_err(name):
    on_unnoticed(name, 'ERR')


def on_starting(name, answer='NAK', drop=False, boot=1.5, sends=1):
    """another device turned it on (HDMI-CEC): power still reads off, and the PowerOn is refused"""
    b = Bench(name, power='off', boot=boot)
    b.q.refuse_on = answer
    b.q.start()
    time.sleep(0.3)
    on, i = pair(b)
    if drop:
        wait_for(lambda: b.q.sets(P))
        time.sleep(0.2)
        b.q.drop()
    started(b, on, i, sends=sends)


def on_starting_slow(name):
    """a start longer than 1.5 s: refused a second time, which changes nothing"""
    on_starting(name, boot=2.6, sends=2)


def on_starting_err(name):
    on_starting(name, 'ERR')


def on_starting_drop(name):
    """the connection is lost after the refusal: not sent again on the next one"""
    on_starting(name, drop=True)


def on_no_more(name):
    """it went off without a word: the read says so, and PowerOn is sent"""
    b = Bench(name)
    b.q.set(P, 'off', tell=False)
    on, i = pair(b)
    started(b, on, i)
    b.check('power was read before PowerOn', b.q.log[0][1:3] == ('get', P), b.q.log[:3])


def on_already_err(name):
    """ERR to the first reads: read again, no PowerOn"""
    b = found_on(name)
    b.q.err_reads = 3
    started(b, *pair(b), sends=0)
    b.check('ERR was given', b.q.reads['ERR'] == 3, b.q.reads)


def on_already_lost(name):
    """the first read is not answered: a new connection at once, as for a PowerOn that is not answered"""
    b = found_on(name)
    n = b.q.accepted
    b.q.lose_reads = 1
    t = time.monotonic()
    t_on, _ = started(b, *pair(b), sends=0)
    b.check('one new connection', b.q.accepted == n + 1, b.q.accepted)
    b.check('PowerOn within 2 s', t_on - t < 2, t_on - t)


def on_already_dead(name):
    """the connection died without a word while it was on"""
    b = found_on(name)
    b.q.dead.update(b.q.clients)
    t = time.monotonic()
    t_on, _ = started(b, *pair(b), sends=0)
    b.check('PowerOn within 2 s', t_on - t < 2, t_on - t)


def on_no_more_dead(name):
    """the same, and it went off meanwhile"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    b.q.set(P, 'off', tell=False)
    t = time.monotonic()
    t_on, _ = started(b, *pair(b))
    b.check('PowerOn within 3.5 s', t_on - t < 3.5, t_on - t)


def refused_unread(name, fault, why, why_behind):
    """a PowerOn that is refused, and then no read that works: given up at 15 s, with all that waits behind it"""
    b = Bench(name, power='off')
    b.q.nak = 1
    t = time.monotonic()
    on, i = pair(b)
    n = b.send('NightModeOn')
    fault(b)
    limit(b, on, i, t, why, why_behind)
    b.fails('the queued setting', n, why_behind, 5)
    b.check('the PowerOn was refused', b.logged('PowerOn refused, the answer: {') == 1)
    b.q.err_reads = b.q.lose_reads = 0
    b.check('read again later', wait_for(lambda: b.last().get('power') == 'off' and b.last()['available'], 9), b.last())
    time.sleep(1)
    b.check('nothing is carried out afterwards', len(b.q.sets()) == 1 and b.q.s[P] == 'off', b.q.sets())
    b.end(power_on=1)


def refused_unread_err(name):
    """ERR to every read"""
    refused_unread(name, lambda b: err_until(b, 15, -0.05), 'did not turn on', 'refused the status request')


def refused_unread_lost(name):
    """no answer to any read, over each new connection"""
    def fault(b):
        wait_for(lambda: b.q.sets(P))
        b.q.lose_reads = 10 ** 6
    refused_unread(name, fault, 'did not answer', 'did not answer')


def refused_unread_then_off(name):
    """refused, ERR to the reads for 2 s, and then reads that say off: only then sent again"""
    b = Bench(name, power='off')
    b.q.nak = 1
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.err_reads = 10 ** 6
    time.sleep(2)
    b.check('not sent without a read', len(b.q.sets(P)) == 1, b.q.sets(P))
    b.q.err_reads = 0
    b.check('ERR was given', b.q.reads['ERR'] > 5, b.q.reads)
    b.ok('PowerOn', on)
    ons(b)
    started(b, on, i, sends=2)


# ---- PowerOn right after PowerOff: the Quad reads off, and refuses it for a while

def ons(b):
    """the PowerOn requests: 1.5 s apart, and each after a read that said off since the one before"""
    log = list(b.q.log)
    at = [k for k, x in enumerate(log) if x[1:4] == ('set', P, 'on')]
    for j, k in zip(at, at[1:]):
        # 0.02: the fake Quad notes a request a little after it was sent
        b.check('1.5 s apart', log[k][0] - log[j][0] >= 1.48, log[k][0] - log[j][0])
        b.check('read off in between', any(x[1:3] == ('get', P) and x[4] == 'off' for x in log[j + 1:k]), log[j:k + 1])
    return [log[k] for k in at]


def after_off(name, busy, answer='ERR', fault=None):
    """PowerOff, PowerOn and an input at once. All work, in that order"""
    b = Bench(name)
    b.q.busy, b.q.busy_answer = busy, answer
    off = b.send('PowerOff')
    on, i = pair(b)
    t_off = b.ok('PowerOff', off)
    if fault:
        b.check('refused', wait_for(lambda: b.q.refused), b.q.log)
        fault(b)
    t_on = b.ok('PowerOn', on, 16)
    b.check('PowerOff before it', t_off < t_on, (t_off, t_on))
    b.check('it was refused, and then not', b.q.refused >= 1, b.q.refused)
    b.check('reported on, also when the Hub does not listen any more', wait_for(lambda: b.last().get('power') == 'on', 2), b.last())
    return b, on, i, ons(b), t_on - t_off


def after_off_done(b, on, i, sent):
    """nothing is sent after the one that was accepted"""
    b.check('one more than were refused', len(sent) == b.q.refused + 1, (b.q.refused, sent))
    started(b, on, i, sends=len(sent))


def after_off_1s(name):
    b, on, i, sent, t = after_off(name, 1.0)
    b.check('within the 5 s of the Hub', t < HUB_LISTENS, t)
    after_off_done(b, on, i, sent)


def after_off_3s(name):
    b, on, i, sent, t = after_off(name, 2.9)
    b.check('within the 5 s of the Hub', t < HUB_LISTENS, t)
    after_off_done(b, on, i, sent)


def after_off_nak(name):
    b, on, i, sent, t = after_off(name, 2.9, 'NAK')
    after_off_done(b, on, i, sent)


def after_off_8s(name):
    """long after the Hub stopped listening"""
    b, on, i, sent, t = after_off(name, 8.0)
    b.check('later than the 5 s of the Hub', t > HUB_LISTENS, t)
    after_off_done(b, on, i, sent)


def after_off_drop(name):
    """the connection is lost between two of them: the time in between counts over the new one too"""
    b, on, i, sent, t = after_off(name, 4.0, fault=lambda b: (time.sleep(0.3), b.q.drop()))
    b.check('one new connection', b.q.accepted == 2, b.q.accepted)
    after_off_done(b, on, i, sent)


def after_off_dead(name):
    """the connection dies without a word between two of them"""
    b, on, i, sent, t = after_off(name, 2.0, fault=lambda b: b.q.dead.update(b.q.clients))
    b.check('a new connection', b.q.accepted == 2, b.q.accepted)
    b.check('PowerOn within 7 s', t < 7, t)
    after_off_done(b, on, i, sent)


def after_off_lost_ack(name):
    """the second one is carried out and not answered: a new connection at once, and it is not sent a third time"""
    b, on, i, sent, t = after_off(name, 1.0, fault=lambda b: setattr(b.q, 'lose_on_ack', 1))
    b.check('a new connection', b.q.accepted == 2, b.q.accepted)
    b.check('PowerOn within 4 s', t < 4, t)
    after_off_done(b, on, i, sent)


def after_off_lost(name):
    """the second one is lost: it may have arrived, so it is never sent again"""
    b = Bench(name)
    b.q.busy = 1.0
    off = b.send('PowerOff')
    b.ok('PowerOff', off)
    t = time.monotonic()
    on, i = pair(b)
    b.check('refused', wait_for(lambda: b.q.refused), b.q.log)
    b.q.lose_on = 1
    t_on = b.fails('PowerOn', on, 'did not turn on', 16)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.fails('the queued input', i, STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    ons(b)
    b.end(power_on=2)


def after_off_lost_third(name, drop=False):
    """ERR, ERR, and no answer to the third: that one may be under way. No fourth, though every read after it says off
    and the Quad would accept it"""
    b = Bench(name, power='off')
    b.q.busy_until = time.monotonic() + 60
    on, i = pair(b)
    b.check('refused twice', wait_for(lambda: b.q.refused == 2, 4), b.q.log)
    b.q.lose_on, b.q.busy_until = 1, 0
    b.check('sent a third time', wait_for(lambda: len(b.q.sets(P)) == 3, 4), b.q.sets(P))
    if drop:
        b.q.drop()
    b.fails('PowerOn', on, 'did not turn on', 16)
    b.fails('the queued input', i, STANDBY)
    time.sleep(2)
    third = b.q.sets(P)[2][0]
    reads = [x for x in b.q.log if x[1:3] == ('get', P) and x[4] == 'off' and x[0] > third + 1.5]
    b.check('over a new connection', b.q.accepted == 2, b.q.accepted)
    b.check('it had every chance to send a fourth', len(reads) > 50 and not b.q.lose_on, len(reads))
    b.check('exactly 3 PowerOn requests, and nothing else', [x[2:4] for x in b.q.sets()] == [(P, 'on')] * 3, b.q.sets())
    ons(b)
    b.end(power_on=3)


def after_off_lost_third_drop(name):
    """the same when the connection is lost before the answer"""
    after_off_lost_third(name, drop=True)


def after_off_lost_first(name):
    """one is lost, and the next is refused: the lost one may be under way, no third"""
    b = Bench(name, power='off')
    b.q.lose_on = 1
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.nak = 1
    b.fails('PowerOn', on, 'did not turn on', 16)
    b.fails('the queued input', i, STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=2)


def after_off_off(name):
    """a PowerOff while it is refused: no more PowerOn, and it stays off"""
    b = Bench(name)
    b.q.busy = 60
    b.ok('PowerOff', b.send('PowerOff'))
    on, i = pair(b)
    b.check('refused', wait_for(lambda: b.q.refused == 2, 4), b.q.log)
    off = b.send('PowerOff')
    t_i = b.fails('the input', i, 'cancelled by PowerOff')
    t_on = b.fails('PowerOn', on, 'cancelled by PowerOff')
    t_off = b.ok('PowerOff', off)
    b.check('in order', t_i <= t_on <= t_off, (t_i, t_on, t_off))
    b.q.busy_until = 0
    time.sleep(3)
    b.check('off, on, on, off', [x[3] for x in b.q.sets()] == ['off', 'on', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets())
    b.end(power_on=2)


def after_off_off_starting(name):
    """refused because it starts by itself, and a PowerOff waits: it is seen to go on first, and then goes off"""
    b = Bench(name, power='off', boot=1.4)
    b.q.refuse_on = 'ERR'
    b.q.start()
    time.sleep(0.2)
    on, off = b.send('PowerOn'), b.send('PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(2)
    b.check('it stays off', b.q.s[P] == 'off' and [x[3] for x in b.q.sets()] == ['on', 'off'], b.q.sets())
    b.end(power_on=1)


def after_off_lost_off(name):
    """a PowerOn is not answered and a PowerOff waits: it is not sent again"""
    b = Bench(name, power='off')
    b.q.lose_on = 1
    on = b.send('PowerOn')
    wait_for(lambda: b.q.sets(P))
    off = b.send('PowerOff')
    b.fails('PowerOn', on, 'cancelled by PowerOff')
    b.ok('PowerOff', off)
    time.sleep(2)
    b.check('it stays off', b.q.s[P] == 'off', b.q.sets())
    b.end(power_on=1)


def after_off_toggles(name):
    """off, on, off, on and an input in quick succession: it ends on, on that input"""
    b = Bench(name)
    b.q.busy = 3.5
    off, on, off2, on2, i = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff', 'PowerOn', 'InputHDMI')]
    t = [b.ok('PowerOff', off), b.fails('PowerOn', on, 'cancelled by PowerOff'), b.ok('the second PowerOff', off2),
         b.ok('the second PowerOn', on2, 12), b.ok('the input', i, 12)]
    b.check('in order', t == sorted(t), t)
    sets = [x[3] for x in b.q.sets()]
    b.check('one PowerOn, one PowerOff, and the rest', sets[:3] == ['off', 'on', 'off'] and set(sets[3:-1]) == {'on'} and
            sets[-1] == 'hdmi1', sets)
    b.check('on, on hdmi1', b.q.s[P] == 'on' and b.q.s[I] == 'hdmi1', b.q.s)
    b.end(power_on=b.q.refused + 1)


def failed_then_on(name):
    """PowerOn failed, and the Quad goes on after all before the turn of the input: that is not sent"""
    b = Bench(name, power='off')
    b.q.never_on = True
    t = time.monotonic()
    on, i = pair(b)
    time.sleep(14.6)
    b.q.lose_reads = 1  # the PowerOn ends while this read is unanswered, and the input waits for that
    b.fails('PowerOn', on, 'did not', 4)
    b.q.set(P, 'on')
    b.fails('the input', i, 'PowerOn failed', 4)
    b.check('it was on by then', b.q.s[P] == 'on')
    time.sleep(1.5)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.check('reported on', wait_for(lambda: b.last().get('power') == 'on'), b.last())
    b.q.log.clear()
    b.ok('a new input works', b.send('InputTV'))
    b.end()


def hold_read(b, after, act):
    """the first read of the power, so long after the first PowerOn, is answered by act(connection, answer)"""
    handle, held = b.q.handle, []

    def hook(c, m):
        sent = b.q.sets(P)
        if held or m['type'] != 'get' or m['feature'] != P or not sent or time.monotonic() < sent[0][0] + after:
            return handle(c, m)
        held.append(time.monotonic() - sent[0][0])
        b.q.log.append((time.monotonic(), 'get', P, None, b.q.s[P]))
        act(c, lambda v: {'feature': P, 'id': m['id'], 'type': 'result', 'value': v})
    b.q.handle = hook
    return held


def at_limit(name, answer):
    """the time of a PowerOn ends while a read is not answered, and the Quad is on by then"""
    b = Bench(name, power='off')
    b.q.never_on = True

    def act(c, result):
        end = b.q.sets(P)[0][0] + 15.03
        b.q.set(P, 'on', tell=False)
        b.q.later(end - time.monotonic(), lambda: b.q.tx(c, result(answer)))
    held = hold_read(b, 14.88, act)
    on, i = pair(b)
    b.reply(on, 17)
    b.check('the end was where it should be', held and held[0] < 15, held)
    return b, on, i


def on_at_limit(name):
    """the read says on: PowerOn worked, and so does the input behind it"""
    b, on, i = at_limit(name, 'on')
    started(b, on, i)


def err_at_limit(name):
    """the read is refused: PowerOn failed, and the input behind it is not sent, although the Quad is on"""
    b, on, i = at_limit(name, 'ERR')
    b.fails('PowerOn', on, 'refused the status request')
    b.fails('the input', i, 'PowerOn failed')
    time.sleep(1.5)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=1)


def lost_at_limit(name):
    """the third read without an answer, and the time of the PowerOn ends just as the plugin finds that out: PowerOn
    failed, and the input behind it is not sent, although the Quad is on. The plugin looks at the time, logs the
    missing answer and then handles it: a full log makes it wait in between until the 15 s are over"""
    b = Bench(name, power='off', log_pipe=True)
    b.q.never_on = True
    lost = [hold_read(b, after, lambda c, result: None) for after in (7, 11, 13.5)]  # reads in between are answered
    on, i = pair(b)
    wait_for(lambda: lost[2], 16)
    b.fill_pipe()
    time.sleep(max(0, b.q.sets(P)[0][0] + 15.1 - time.monotonic()))
    b.check('it waits at its log', not b.replies and lost[2] and lost[2][0] < 13.7, (b.replies, lost))
    b.q.set(P, 'on', tell=False)
    b.empty_pipe()
    b.fails('PowerOn', on, 'device did not answer')
    b.fails('the input', i, 'PowerOn failed')
    time.sleep(1.5)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.empty_pipe()
    b.check('three reads were not answered', b.piped.count(b'no answer about main.power') == 3, b.piped)
    b.end(power_on=1)


def off_on_behind(b, on):
    """PowerOff and PowerOn behind one that was refused and one that was lost: not held up for 15 s"""
    t = b.q.sets(P)[1][0]
    off, on2 = b.send('PowerOff'), b.send('PowerOn')
    t_on = b.fails('PowerOn', on, 'cancelled by PowerOff', 16)
    b.check('1.5 s after the last request', 1.48 <= t_on - t <= 2.5, t_on - t)
    b.ok('PowerOff', off)
    b.ok('the second PowerOn', on2)
    b.check('on, on, off, on', [x[3] for x in b.q.sets(P)] == ['on', 'on', 'off', 'on'], b.q.sets(P))
    b.end(power_on=3)


def refused_lost_off(name):
    """a PowerOn is refused, the next one is not answered, and a PowerOff waits"""
    b = Bench(name, power='off')
    b.q.nak = 1
    on = b.send('PowerOn')
    wait_for(lambda: b.logged('PowerOn refused'))
    b.q.lose_on = 1
    wait_for(lambda: len(b.q.sets(P)) == 2)
    off_on_behind(b, on)


def lost_refused_off(name):
    """the other way round"""
    b = Bench(name, power='off')
    b.q.lose_on = b.q.nak = 1
    on = b.send('PowerOn')
    wait_for(lambda: b.logged('PowerOn refused'))
    off_on_behind(b, on)


def lost_off_on_notified(name):
    """not answered, a PowerOff waits, and "on" is notified just before the read says off: that PowerOn worked"""
    b = Bench(name, power='off')
    b.q.lose_on = 1

    def act(c, result):
        time.sleep(0.15)
        b.q.set(P, 'on', tell=False)
        b.q.trail.append((time.monotonic(), 'on notified'))
        b.q.tx(c, {'feature': P, 'type': 'notify', 'value': 'on'}, result('off'))
    held = hold_read(b, 1.4, act)
    on = b.send('PowerOn')
    wait_for(lambda: b.q.sets(P))
    off = b.send('PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    b.check('the read was answered so', held, held)
    b.end(power_on=1)


def refused_ack_off(name):
    """refused, then acknowledged, and a PowerOff waits: that PowerOn is followed until it is on"""
    b = Bench(name, power='off', boot=3.0)
    b.q.nak = 1
    on = b.send('PowerOn')
    wait_for(lambda: len(b.q.sets(P)) == 2)
    off = b.send('PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    b.check('on, on, off', [x[3] for x in b.q.sets(P)] == ['on', 'on', 'off'], b.q.sets(P))
    b.end(power_on=2)


def refused_read_late(name):
    """refused, and off is read again only in the last 2 s: not sent any more"""
    b = Bench(name, power='off')
    b.q.nak = 1
    on = b.send('PowerOn')
    wait_for(lambda: b.q.sets(P))
    b.q.err_reads = 10 ** 6
    time.sleep(max(0, b.q.sets(P)[0][0] + 13.4 - time.monotonic()))
    b.q.err_reads = 0
    b.fails('PowerOn', on, 'device refused the command')
    b.end(power_on=1)


def refused_on_notified(name):
    """refused, and "on" is notified right behind the read that allows the next one: not sent"""
    b = Bench(name, power='off')
    b.q.nak = 1

    def act(c, result):
        b.q.set(P, 'on', tell=False)
        b.q.trail.append((time.monotonic(), 'on notified'))
        b.q.tx(c, result('off'), {'feature': P, 'type': 'notify', 'value': 'on'})
    held = hold_read(b, 1.5, act)
    b.ok('PowerOn', b.send('PowerOn'))
    b.check('the read was answered so', held, held)
    b.end(power_on=1)


def refused_off_behind_read(name):
    """refused, and a PowerOff comes in together with the read that allows the next one: not sent"""
    b = Bench(name, power='off')
    b.q.nak = 1
    off = []

    def act(c, result):
        b.p.proc.send_signal(signal.SIGSTOP)
        try:
            time.sleep(0.05)
            off.append(b.send('PowerOff'))
            b.q.trail.append((time.monotonic(), 'read off'))
            b.q.tx(c, result('off'))
            time.sleep(0.05)
        finally:
            b.p.proc.send_signal(signal.SIGCONT)
    hold_read(b, 1.5, act)
    b.fails('PowerOn', b.send('PowerOn'), 'cancelled by PowerOff')
    b.check('the PowerOff was sent then', len(off) == 1, off)
    b.ok('PowerOff', off[0])
    b.end(power_on=1)


def sony_remote(name):
    """turned on by its own remote: an input right after power on waits as well"""
    b = Bench(name, power='off')
    b.q.start()
    wait_for(lambda: b.q.s[P] == 'on')
    b.ok('InputHDMI', b.send('InputHDMI'))
    sets = b.q.sets(I)
    b.check('sent 1 s after power on', len(sets) == 1 and sets[0][0] - b.q.on_at >= 1.0, sets)
    b.check('it is on hdmi1', b.q.s[I] == 'hdmi1')
    b.end()


def retry(name):
    """5: ACK, but the input did not change: sent once more, also with a notification that lies"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs, b.q.lie = 1, True
    b.ok('InputHDMI works at the retry', b.send('InputHDMI'))
    b.check('two requests', len(b.q.sets(I)) == 2, b.q.sets())
    b.q.log.clear()
    b.q.ignore_inputs = 9
    b.fails('InputTV that never works', b.send('InputTV'), 'did not keep')
    b.check('one retry only', len(b.q.sets(I)) == 2, b.q.sets())
    b.q.log.clear()
    b.q.ignore_inputs, b.q.nak = 0, 1
    b.ok('InputTV after one NAK', b.send('InputTV'))
    b.q.nak = 9
    b.fails('InputHDMI with NAK', b.send('InputHDMI'), 'refused the input')
    b.check('one retry only', len(b.q.sets(I)) == 4, b.q.sets())
    b.end()


def retry_after_start(name):
    """the input holds for the first read and is gone at the second"""
    b = Bench(name, power='off')
    b.q.revert_after = 0.7
    b.send('PowerOn')
    i = b.send('InputHDMI')
    wait_for(lambda: len(b.q.sets(I)) == 1, 5)
    b.q.later(0.5, lambda: setattr(b.q, 'revert_after', None))
    b.ok('InputHDMI works at the retry', i)
    b.check('two requests', len(b.q.sets(I)) == 2, b.q.sets())
    b.check('it is on hdmi1', b.q.s[I] == 'hdmi1')
    b.end(power_on=1)


def lost_answers(name):
    b = Bench(name, inp='tv')
    b.q.mute = 1
    b.ok('InputHDMI after a lost power read', b.send('InputHDMI'))
    b.q.mute = 9
    b.fails('no answers at all', b.send('InputTV'), 'did not answer', 8)
    b.q.mute = 0
    b.check('reported unavailable', any(not r['available'] for _, r in b.reports), b.reports)
    b.ok('a command connects again', b.send('InputTV'), 8)
    b.end()


def framing(name):
    b = Bench(name, inp='tv')
    for style, cmd, want in (('split', 'InputHDMI', 'hdmi1'), ('joined', 'InputTV', 'tv')):
        b.q.style = style
        b.ok('%s objects' % style, b.send(cmd))
        b.check(want, b.q.s[I] == want)
    b.end()


def volume(name):
    b = Bench(name)
    b.ok('VolumeUp', b.send('VolumeUp'))
    b.check('29', b.q.s[V] == 29, b.q.s)
    b.ok('VolumeDown', b.send('VolumeDown'))
    b.check('28', b.q.s[V] == 28, b.q.s)
    b.ok('Volume 20', b.send('Volume', value=20))
    b.check('20', b.q.s[V] == 20 and len(b.q.sets(V)) == 3, b.q.sets(V))
    b.send('VolumeUp', 'press')
    for _ in range(5):
        time.sleep(0.1)
        b.send('VolumeUp', 'repeat', rid=False)
    b.send('VolumeUp', 'release', rid=False)
    b.check('a held key: one step for each beat', wait_for(lambda: b.q.s[V] == 26), b.q.s)
    b.q.set(V, 40)
    b.check('volume reported', wait_for(lambda: b.last().get('volume') == 0.4), b.last())
    b.q.mute = 1  # 1 s without an answer while the key is held
    b.send('VolumeUp', 'press')
    for _ in range(20):
        time.sleep(0.02)
        b.send('VolumeUp', 'repeat', rid=False)
    time.sleep(1.5)
    b.check('no jump after a stall', 41 <= b.q.s[V] <= 45, b.q.s)
    b.end()


def power_off(name):
    b = Bench(name)
    b.ok('PowerOff', b.send('PowerOff'))
    b.check('off', b.q.s[P] == 'off')
    b.check('reported', wait_for(lambda: b.last().get('power') == 'off' and b.last()['input'] is None), b.last())
    # while it starts: PowerOff waits until the Quad is on, "off" before that proves nothing
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(0.3)
    off = b.send('PowerOff')
    b.fails('PowerOff cancels the queued input', i, 'cancelled')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('it stays off', b.q.s[P] == 'off', b.q.s)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def reconnect(name):
    b = Bench(name, inp='tv')
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    b.q.drop()
    b.ok('an input whose connection is lost goes on', i)
    b.check('it was not sent again', len(b.q.sets(I)) == 1 and b.q.s[I] == 'hdmi1', b.q.sets(I))
    v = b.send('VolumeUp')
    wait_for(lambda: b.q.sets(V))
    b.q.lose_reads = 9
    time.sleep(0.05)
    b.q.drop()
    b.q.lose_reads = 0
    b.check('a volume whose connection is lost is answered', wait_for(lambda: b.replies.get(v), 6), b.replies)
    b.ok('the next command connects again', b.send('InputTV'))
    b.check('available', wait_for(lambda: b.last().get('available') and b.last().get('power') == 'on'), b.last())
    b.end()


def unreachable(name):
    b = Bench(name, online=False)
    t = time.monotonic()
    t_in = b.fails('InputTV', b.send('InputTV'), 'did not answer')
    b.check('told within the 5 s the Hub listens', 4.4 <= t_in - t < 5, t_in - t)
    t = time.monotonic()
    b.fails('VolumeUp, at once', b.send('VolumeUp'), 'did not answer', 2)
    t = time.monotonic()
    t_on = b.fails('PowerOn', b.send('PowerOn'), 'did not answer', 20)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.check('reported unavailable', wait_for(lambda: b.last().get('available') is False) and b.last()['power'] == 'unknown', b.last())
    b.end()


def reports(name):
    b = Bench(name, inputs=False)
    b.check('default names without a list', wait_for(lambda: b.last().get('input') == 'HDMI'), b.last())
    b.q.set(I, 'spotify')
    b.check('another source is null', wait_for(lambda: b.last().get('input') is None), b.last())
    b.q.set(I, 'tv')
    b.check('TV', wait_for(lambda: b.last().get('input') == 'TV'), b.last())
    b.fails('unknown command', b.send('InputSpotify'), 'unknown command')
    # what a "verified" step of an activity looks at: a report made after the command, changed or not
    time.sleep(1.3)
    t = b.ok('InputTV while on TV', b.send('InputTV'))
    b.check('reported again though nothing changed',
            wait_for(lambda: b.reports[-1][0] > t and b.last()['input'] == 'TV', 2), b.reports[-1])
    time.sleep(1.3)
    b.q.ignore_inputs = 2
    t = b.fails('InputHDMI that does not work', b.send('InputHDMI'), 'did not keep')
    b.check('the input it kept is reported again',
            wait_for(lambda: b.reports[-1][0] > t and b.last()['input'] == 'TV', 2), b.reports[-1])
    times = [t for t, _ in b.reports]
    b.check('at most one report a second', all(y - x >= 0.95 for x, y in zip(times, times[1:])), times)
    # the user turns the state source off: read again after config_changed, nothing reported
    d = json.load(open(b.devices))
    d['devices'][1]['stateSource'] = 'assumed'
    json.dump(d, open(b.devices + '.t', 'w'))
    os.rename(b.devices + '.t', b.devices)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': 'config_changed', 'data': {'files': ['devices']}}).encode(), b.p.sock)
    time.sleep(0.3)
    n = len(b.reports)
    b.q.set(V, 10)
    time.sleep(1.5)
    b.check('no report for a device with another source', len(b.reports) == n, b.reports[n:])
    b.end()


def slow_start(name):
    """a start longer than the 5 s the Hub listens for a reply: nothing is claimed early, the real
    result still comes, and the state reports show it (what a "verified" step waits for)"""
    b = Bench(name, power='off', boot=5.5)
    t = time.monotonic()
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(5.2)
    b.check('no reply before the result is known', not b.replies, b.replies)
    b.ok('PowerOn', on)
    t_in = b.ok('InputHDMI', i)
    b.check('later than 5 s', t_in - t > 5, t_in - t)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=1)


def started(b, on, i, sends=1, t_max=16, inputs=1):
    """PowerOn and the queued InputHDMI worked in spite of a fault, by the rules of a normal start"""
    t_on = b.ok('PowerOn', on, t_max)
    b.check('answered only when it is on', b.q.on_at and t_on >= b.q.on_at, (t_on, b.q.on_at))
    t_in = b.ok('the queued input', i, t_max)
    sets = b.q.sets(I)
    b.check('input requests: %d' % inputs, len(sets) == inputs, sets)
    b.check('no input within 1.0 s of power on', all(x[0] - b.q.on_at >= 1.0 for x in sets), sets)
    b.check('two fresh reads before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and sets[0][0] < x[0] < t_in]) >= 2, b.q.log)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1', b.q.s)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=sends)
    return t_on, t_in


def pair(b):
    return b.send('PowerOn'), b.send('InputHDMI')


def start_drop(name):
    """fault 1: the connection is lost during the start"""
    b = Bench(name, power='off', boot=2.0)
    n = b.q.accepted
    on, i = pair(b)
    time.sleep(0.5)
    b.q.drop()
    b.check('no reply because of it', not b.replies and not time.sleep(0.5) and not b.replies, b.replies)
    b.check('connected again', b.q.accepted == n + 1, b.q.accepted)
    started(b, on, i)


def start_drop_refused(name):
    """fault 1: and no new connection for 3 s; ACK was given, so PowerOn is not sent again"""
    b = Bench(name, power='off', boot=1.5)
    on, i = pair(b)
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 3
    b.q.drop()
    started(b, on, i)


def start_drop_settle(name):
    """the connection is lost in the 1.0 s after power on: the queued input is still carried out"""
    b = Bench(name, power='off')
    on, i = pair(b)
    b.ok('PowerOn', on)
    time.sleep(0.3)
    b.q.drop()
    t = time.monotonic()
    t_in = b.ok('the queued input', i, 8)
    sets = b.q.sets(I)
    b.check('one input request, 1.0 s after the new connection', len(sets) == 1 and sets[0][0] - t >= 1.0, sets)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1' and t_in, b.q.s)
    b.end(power_on=1)


def start_drop_input_sent(name):
    """the connection is lost just after the input was sent: read first, not sent blindly again"""
    b = Bench(name, power='off')
    on, i = pair(b)
    wait_for(lambda: b.q.sets(I), 5)
    time.sleep(0.1)
    b.q.drop()
    started(b, on, i)


def start_drop_input_lost(name):
    """the same, and the input did not hold: one retry, over both connections together"""
    b = Bench(name, power='off')
    b.q.ignore_inputs = 9
    on, i = pair(b)
    wait_for(lambda: b.q.sets(I), 5)
    time.sleep(0.1)
    b.q.drop()
    b.ok('PowerOn', on)
    b.fails('the queued input', i, 'did not keep', 10)
    b.check('two requests in all', len(b.q.sets(I)) == 2, b.q.sets(I))
    b.end(power_on=1)


def start_unanswered(name):
    """fault 2: four reads in a row unanswered (the connection is given up after three)"""
    b = Bench(name, power='off', boot=5.0)
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.lose_reads = 4
    started(b, on, i)


def start_err(name):
    """fault 3: ERR to five reads"""
    b = Bench(name, power='off', boot=2.0)
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.err_reads = 5
    started(b, on, i)


def start_err_input(name):
    """ERR to the reads of the queued input, after PowerOn worked"""
    b = Bench(name, power='off')
    on, i = pair(b)
    b.ok('PowerOn', on)
    b.q.err_reads = 3
    b.ok('the queued input', i, 8)
    b.check('ERR was given', b.q.reads['ERR'] == 3, b.q.reads)
    b.check('one input request', len(b.q.sets(I)) == 1 and b.q.s[I] == 'hdmi1', b.q.sets())
    b.end(power_on=1)


def start_lost_request(name):
    """fault 4: the PowerOn request is lost: sent again"""
    b = Bench(name, power='off')
    b.q.lose_on = 1
    on, i = pair(b)
    started(b, on, i, sends=2)
    s = b.q.sets(P)
    b.check('no sooner than 1.5 s', s[1][0] - s[0][0] >= 1.5, s)


def start_lost_ack(name):
    """only the ACK is lost: the Quad starts, no second PowerOn"""
    b = Bench(name, power='off')
    b.q.lose_on_ack = 1
    started(b, *pair(b))


def start_lost_ack_slow(name):
    """the same with a slow start: the second PowerOn gets NAK, the first still counts"""
    b = Bench(name, power='off', boot=4.0)
    b.q.lose_on_ack = 1
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.nak = 1
    started(b, on, i, sends=2)


def start_dead(name):
    """fault 5: the connection died in standby without a word"""
    b = Bench(name, power='off')
    b.q.dead.update(b.q.clients)
    t = time.monotonic()
    t_on, _ = started(b, *pair(b), sends=1)
    b.check('PowerOn within 3.5 s: a dead connection is given up after one lost answer', t_on - t < 3.5, t_on - t)


def start_mixed(name):
    """a dead connection, a lost request, ERR, unanswered reads and a lost connection in one start"""
    b = Bench(name, power='off', boot=4.0)
    b.q.dead.update(b.q.clients)
    b.q.lose_on = 1
    on, i = pair(b)
    wait_for(lambda: b.q.starting, 8)
    b.q.err_reads, b.q.lose_reads = 2, 1
    time.sleep(1.8)
    b.q.drop()
    started(b, on, i, sends=2)


def limit(b, on, i, t, why, why_in):
    t_on = b.fails('PowerOn', on, why, 20)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.fails('the queued input', i, why_in, 4)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.check('not reported on', not [r for _, r in b.reports if r['power'] == 'on'], b.reports)


def limit_gone(name):
    """the Quad is gone after PowerOn: given up at 15 s, and nothing is carried out afterwards"""
    b = Bench(name, power='off')
    b.q.never_on = True
    t = time.monotonic()
    on, i = pair(b)
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 15.5
    b.q.drop()
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.q.never_on = False
    b.check('connected again later', wait_for(lambda: b.last().get('power') == 'off' and b.last()['available'], 9), b.last())
    b.fails('an input is refused as before', b.send('InputHDMI'), STANDBY)
    b.check('still off', b.q.s[P] == 'off' and not b.q.sets(I), b.q.s)
    b.end(power_on=1)


def limit_silent(name):
    """connections are accepted and nothing is ever answered"""
    b = Bench(name, power='off')
    b.q.mute = 10 ** 6
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.check('no more than 3 PowerOn', len(b.q.sets(P)) <= 3, b.q.sets(P))
    b.end(power_on=len(b.q.sets(P)))


def err_until(b, secs, answer_at):
    """ERR to every read, and the time of the command, secs from its request, ends at a known point: answer_at
    seconds from the answer to its last read. The reads are 100 ms apart, so left alone the end can fall
    between two of them or between a read and its answer, and the reason that is told differs."""
    wait_for(lambda: b.q.sets(P))
    end = b.q.sets(P)[0][0] + secs
    b.q.err_hold = (end - (0.15 if answer_at < 0 else 0.11), end + answer_at)
    b.q.err_reads = 10 ** 6


def limit_err(name, answer_at=-0.05, why='did not turn on'):
    """ERR to every read, and the time is up between two reads"""
    b = Bench(name, power='off')
    b.q.never_on = True
    t = time.monotonic()
    on, i = pair(b)
    err_until(b, 15, answer_at)
    limit(b, on, i, t, why, 'refused the status request')
    b.check('the end was where it should be', len(b.q.held) == 1, b.q.held)
    b.end(power_on=1)


def limit_err_open(name):
    """the same, and the time is up while a read is not answered: the ERR that comes then is the reason"""
    limit_err(name, 0.05, 'refused the status request')


def limit_lost_requests(name):
    """every PowerOn is lost: three in all"""
    b = Bench(name, power='off')
    b.q.lose_on = 10 ** 6
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not turn on', STANDBY)
    b.end(power_on=3)


def start_drop_power_off(name):
    """PowerOff behind PowerOn survives as well, and still cancels the input"""
    b = Bench(name, power='off', boot=1.5)
    on, i = pair(b)
    time.sleep(0.2)
    off = b.send('PowerOff')
    b.fails('the input is cancelled', i, 'cancelled')
    b.q.drop()
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('it stays off, no input sent', b.q.s[P] == 'off' and not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def start_drop_new_input(name):
    """an input that arrives while there is no connection, during the start: queued like the others"""
    b = Bench(name, power='off', boot=2.5)
    on = b.send('PowerOn')
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 1.0
    b.q.drop()
    time.sleep(0.3)
    started(b, on, b.send('InputHDMI'))


# ---- 0.1.1, finding 2: no connection when PowerOn comes

def refused(name, back, **quad):
    """the port is closed when PowerOn and an input come, and opens after `back` seconds"""
    b = Bench(name, power='off', **quad)
    b.q.close_port()
    time.sleep(0.4)
    t = time.monotonic()
    on, i = pair(b)
    time.sleep(back)
    b.check('no reply because of it', not b.replies, b.replies)
    b.q.open_port()
    return b, on, i, t


def refused_once(name):
    b, on, i, t = refused(name, 0.1)
    t_on, _ = started(b, on, i)
    b.check('power was read before PowerOn', b.q.log[0][1:3] == ('get', P), b.q.log[:3])
    b.check('PowerOn within 2 s', t_on - t < 2, t_on - t)


def refused_several(name):
    b, on, i, t = refused(name, 4.0)
    t_on, _ = started(b, on, i)
    b.check('power was read before PowerOn', b.q.log[0][1:3] == ('get', P), b.q.log[:3])
    b.check('soon after the port opened', t_on - t < 6, t_on - t)


def refused_late(name):
    """the 15 s count from PowerOn, not from the connection: a start that ends later has failed"""
    b, on, i, t = refused(name, 13.0, boot=4.0)
    t_on = b.fails('PowerOn', on, 'did not turn on', 6)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.fails('the queued input', i, STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=1)


def refused_all(name):
    b = Bench(name, power='off')
    b.q.close_port()
    time.sleep(0.4)
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.q.open_port()
    b.check('connected again later', wait_for(lambda: b.last().get('available'), 10), b.last())
    b.check('nothing is carried out afterwards', not b.q.sets() and b.q.s[P] == 'off', b.q.sets())
    b.end()


def refused_already_on(name):
    """it was turned on meanwhile: no PowerOn at all"""
    b = Bench(name, inp='tv')
    b.q.close_port()
    time.sleep(0.4)
    on, i = pair(b)
    time.sleep(1.0)
    b.q.on_at = time.monotonic()
    b.q.open_port()
    started(b, on, i, sends=0)


def refused_mixed(name):
    """refused, then the request lost, ERR, unanswered reads, the port closed again during the start"""
    b, on, i, t = refused(name, 1.0, boot=3.0)
    b.q.lose_on = 1
    wait_for(lambda: b.q.starting, 8)
    b.q.err_reads, b.q.lose_reads = 2, 1
    time.sleep(1.7)
    b.q.close_port()
    time.sleep(0.8)
    b.q.open_port()
    started(b, on, i, sends=2)


def refused_behind_input(name):
    """an input came first, without a connection: PowerOn behind it is not lost with it"""
    b = Bench(name, power='off')
    b.q.close_port()
    time.sleep(0.4)
    a, on, i = b.send('InputHDMI'), b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(1.0)
    b.q.open_port()
    b.fails('the input before PowerOn', a, STANDBY)
    started(b, on, i)


def not_connected_on(name):
    """the first connection attempt works, and the Quad is on already: read, no PowerOn sent"""
    b = Bench(name, inp='tv')
    b.q.close_port()
    time.sleep(0.4)
    b.q.on_at = time.monotonic()
    b.q.open_port()
    started(b, *pair(b), sends=0)


# ---- 0.1.1, finding 1: an input alone, just after PowerOn worked or later

def after_on(name, **quad):
    b = Bench(name, power='off', **quad)
    b.ok('PowerOn', b.send('PowerOn'))
    return b, b.send('InputHDMI')


def input_done(b, i, inputs=1, sends=1):
    t = b.ok('the input', i, 9)
    sets = b.q.sets(I)
    b.check('input requests: %d' % inputs, len(sets) == inputs, sets)
    b.check('two fresh reads before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and x[0] < t]) >= 2, b.q.log)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1', b.q.s)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=sends)


def input_drop(name):
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.drop()
    input_done(b, i)
    b.check('1.0 s after power on', b.q.sets(I)[0][0] - b.q.on_at >= 1.0, b.q.sets(I))


def input_drop_refused(name):
    """dropped, and connections refused for 1.5 s"""
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.close_port()
    time.sleep(1.5)
    b.q.open_port()
    input_done(b, i)


def input_err(name):
    b, i = after_on(name)
    b.q.err_reads = 1
    input_done(b, i)
    b.check('ERR was given', b.q.reads['ERR'] == 1, b.q.reads)


def input_drop_and_err(name):
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.err_reads = 3
    b.q.drop()
    input_done(b, i)
    b.check('ERR was given', b.q.reads['ERR'] == 3, b.q.reads)


def input_worked_then_drop(name):
    """long on; the input took effect and the connection was lost before it could be read"""
    b = Bench(name, inp='tv')
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.s[I] == 'hdmi1')
    b.q.drop()
    input_done(b, i, sends=0)


def input_worked_with_err(name):
    """the input is answered ERR and took effect all the same: not sent again"""
    b = Bench(name, inp='tv')
    b.q.err_sets = 1
    input_done(b, b.send('InputHDMI'), sends=0)


def input_drop_not_kept(name):
    """it did not take effect before the drop: one retry, over both connections together"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs = 1
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    time.sleep(0.05)
    b.q.drop()
    input_done(b, i, inputs=2, sends=0)


def input_drop_to_standby(name):
    """the Quad went off with the connection: refused, not sent again, not turned on"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs = 1
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    b.q.set(P, 'off', tell=False)
    b.q.drop()
    b.fails('the input', i, STANDBY)
    b.check('one input request, still off', len(b.q.sets(I)) == 1 and b.q.s[P] == 'off', b.q.sets())
    b.end()


def input_off_announced(name):
    """"off" arrives together with the read that said on: the input is not sent"""
    b = Bench(name, inp='tv')
    handle, n = b.q.handle, [1]

    def h(c, m):
        if n[0] and m['type'] == 'get' and m['feature'] == P:
            n[0] = 0
            b.q.s[P] = 'off'
            b.q.tx(c, {'feature': P, 'id': m['id'], 'type': 'result', 'value': 'on'},
                   {'feature': P, 'type': 'notify', 'value': 'off'})
            return
        handle(c, m)
    b.q.handle = h
    b.fails('the input', b.send('InputHDMI'), STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end()


def input_err_always(name):
    b = Bench(name, inp='tv')
    b.q.err_reads = 10 ** 6
    t = time.monotonic()
    t_in = b.fails('the input', b.send('InputHDMI'), 'refused the status request')
    b.check('told within the 5 s the Hub listens', t_in - t < 5, t_in - t)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end()


# ---- 0.1.2: PowerOff goes on over a new connection, for 10 s in all, and reads before it sends again

def offs(b):
    return [x for x in b.q.sets(P) if x[3] == 'off']


def off_done(b, i, sends, t=None, within=None, timeout=12):
    """it worked, by a fresh read, with so many requests, and nothing follows"""
    t_off = b.ok('PowerOff', i, timeout)
    b.check('it is off', b.q.s[P] == 'off', b.q.s)
    b.check('a read before the reply', [x for x in b.q.log if x[1:3] == ('get', P) and x[4] == 'off' and x[0] < t_off], b.q.log)
    b.check('PowerOff sent: %d' % sends, len(offs(b)) == sends, offs(b))
    if within:
        b.check('within %.1f s' % within, t_off - t < within, t_off - t)
    b.check('reported off', wait_for(lambda: b.last().get('power') == 'off' and b.last()['input'] is None), b.last())
    time.sleep(1.7)
    b.check('nothing is sent afterwards', len(offs(b)) == sends and b.q.s[P] == 'off', offs(b))
    b.end()


def off_failed(b, i, why, t, lo, hi, most):
    t_off = b.fails('PowerOff', i, why, hi + 3)
    b.check('after %.1f to %.1f s' % (lo, hi), lo <= t_off - t <= hi, t_off - t)
    b.check('PowerOff sent at most %d times' % most, len(offs(b)) <= most, offs(b))
    at = [x[0] for x in offs(b)]
    b.check('1.5 s between them', all(y - x >= 1.5 for x, y in zip(at, at[1:])), at)
    return t_off


def closed(name, **quad):
    b = Bench(name, **quad)
    b.q.close_port()
    time.sleep(0.4)
    return b


def off_drop_before(name):
    """the connection is lost and the request with it"""
    b = Bench(name)
    b.q.lose_off = 1
    t = time.monotonic()
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.drop()
    off_done(b, i, 2, t, 2.2)


def off_drop_after(name):
    """finding B: it was carried out, and the connection is lost before that could be read"""
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.drop()
    off_done(b, i, 1)


def off_dead(name):
    """finding A: the connection died without a word"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    t = time.monotonic()
    off_done(b, b.send('PowerOff'), 1, t, 2.2)


def off_refused_once(name):
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    time.sleep(0.1)
    b.q.open_port()
    off_done(b, i, 1, t, 1.5)


def off_already_not_connected(name):
    """turned off by another remote meanwhile: read, nothing sent"""
    b = closed(name)
    i = b.send('PowerOff')
    b.q.s[P] = 'off'
    time.sleep(0.6)
    b.q.open_port()
    off_done(b, i, 0)


def off_already_first_attempt(name):
    """the same, and the first connection attempt works"""
    b = closed(name)
    b.q.s[P] = 'off'
    b.q.open_port()
    off_done(b, b.send('PowerOff'), 0)


def off_after_slow_on(name):
    """PowerOff, PowerOn with a start of 11 s, PowerOff: the last one has its own 10 s when its turn comes"""
    b = Bench(name, power='off', boot=11.0)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff')]
    for x in ids:
        b.ok('each works', x, 15)
    b.check('off, on, off', [x[3] for x in b.q.sets(P)] == ['off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.end(power_on=1)


def off_already_connected(name):
    b = Bench(name, power='off')
    off_done(b, b.send('PowerOff'), 1)


def off_lost_ack(name):
    b = Bench(name)
    b.q.lose_off_ack = 1
    off_done(b, b.send('PowerOff'), 1)


def off_err_worked(name):
    """ERR, and it was carried out all the same"""
    b = Bench(name)
    b.q.err_off = 1
    off_done(b, b.send('PowerOff'), 1)


def off_nak_once(name):
    b = Bench(name)
    b.q.nak = 1
    off_done(b, b.send('PowerOff'), 2)


def off_err_reads(name):
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.err_reads = 4
    off_done(b, i, 1)


def off_lost_reads(name):
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.lose_reads = 4
    off_done(b, i, 1)


def off_nak_always(name):
    b = Bench(name)
    b.q.nak = 99
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'refused the command', t, 4.4, 4.95, 3)
    b.check('three requests', len(offs(b)) == 3, offs(b))
    b.end()


def off_ignored(name):
    """acknowledged each time, and it stays on: no success, told within the Hub's 5 s"""
    b = Bench(name)
    b.q.ignore_off = 99
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'did not turn off', t, 4.4, 4.95, 3)
    b.check('three requests', len(offs(b)) == 3, offs(b))
    b.check('reported on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def off_ignored_once(name):
    b = Bench(name)
    b.q.ignore_off = 1
    off_done(b, b.send('PowerOff'), 2)


def off_never_reachable(name):
    """10 s from the command, and nothing is carried out when the Quad is back"""
    b = closed(name)
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'did not answer', t, 9.9, 10.5, 0)
    b.q.open_port()
    b.check('back, and on', wait_for(lambda: b.last().get('power') == 'on', 12), b.last())
    time.sleep(1.0)
    b.check('nothing is carried out afterwards', not b.q.sets() and b.q.s[P] == 'on', b.q.sets())
    b.end()


def off_err_always(name, answer_at=-0.05, why='did not answer'):
    """every read is answered ERR: not known, so no success, and not sent again"""
    b = Bench(name)
    b.q.ignore_off = 99
    b.q.err_reads = 10 ** 6
    t = time.monotonic()
    i = b.send('PowerOff')
    err_until(b, 10, answer_at)
    off_failed(b, i, why, t, 9.9, 10.5, 1)
    b.check('the end was where it should be', len(b.q.held) == 1, b.q.held)
    b.end()


def off_err_open(name):
    """the same, and the time is up while a read is not answered"""
    off_err_always(name, 0.05, 'refused the status request')


def off_many_drops(name):
    """finding 7: one time limit and three requests, over all connections together"""
    b = Bench(name)
    b.q.ignore_off = 99
    t = time.monotonic()
    i = b.send('PowerOff')

    def cut():
        if time.monotonic() - t < 11:
            b.q.drop()
            b.q.later(0.7, cut)
    b.q.later(0.3, cut)
    off_failed(b, i, 'did not', t, 4.4, 10.5, 3)
    time.sleep(1.0)
    b.check('no more requests afterwards', len(offs(b)) <= 3, offs(b))
    b.end()


def off_behind_on_drops(name):
    """finding 7 as it was found: behind PowerOn, with a connection that keeps dropping"""
    b = Bench(name, power='off', boot=0.5)
    on = b.send('PowerOn')
    time.sleep(0.2)
    off = b.send('PowerOff')
    b.q.ignore_off = 99
    t = time.monotonic()
    b.ok('PowerOn', on)

    def cut():
        if time.monotonic() - t < 14:
            b.q.drop()
            b.q.later(2.5, cut)
    b.q.later(2.0, cut)
    off_failed(b, off, 'did not', t, 4.4, 11.0, 3)
    b.end(power_on=1)


def off_mixed(name):
    """dead connection, refused, request lost, ERR, unanswered read"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    b.q.lose_off = 1
    i = b.send('PowerOff')
    time.sleep(0.5)
    b.q.close_port()
    time.sleep(1.0)
    b.q.err_reads, b.q.lose_reads = 2, 1
    b.q.open_port()
    off_done(b, i, 2)


def off_then_on_by_remote(name):
    """once it was read off the command is over: turned on again by another remote, it stays on"""
    b = Bench(name)
    b.ok('PowerOff', b.send('PowerOff'))
    b.q.start()
    b.check('on again', wait_for(lambda: b.q.s[P] == 'on'), b.q.s)
    b.q.drop()
    time.sleep(3.0)
    b.check('one PowerOff, still on', len(offs(b)) == 1 and b.q.s[P] == 'on', b.q.sets())
    b.check('reported on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def off_queue_on_first(name):
    """no connection: PowerOn, an input, then PowerOff. In that order, the input is cancelled"""
    b = closed(name, power='off')
    on, i = pair(b)
    off = b.send('PowerOff')
    b.fails('the input is cancelled', i, 'cancelled')
    time.sleep(1.0)
    b.q.open_port()
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    b.check('on, then off', [x[3] for x in b.q.sets(P)] == ['on', 'off'] and b.q.s[P] == 'off', b.q.sets())
    b.check('no input sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=1)


def off_queue_off_first(name):
    """no connection: PowerOff, then PowerOn and an input. It ends on, on that input"""
    b = closed(name)
    off = b.send('PowerOff')
    on, i = pair(b)
    time.sleep(1.0)
    b.q.open_port()
    b.ok('PowerOff', off)
    started(b, on, i)


# the Hub listens 5 s for a reply; PowerOff can take 10 s

HUB_LISTENS = 5.0


def late(name, back=7.0):
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    b.q.later(back, b.q.open_port)
    return b, i, t


def late_off(name):
    """done after the Hub stopped listening: one reply, one request, and the state says it"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 0.2)
    b.check('nothing claimed before it is known', not b.replies, b.replies)
    b.check('not available, and not called off or on', b.last()['available'] is False and b.last()['power'] == 'unknown', b.last())
    off_done(b, i, 1)
    b.check('later than the Hub listens', b.replies[i][0][0] - t > HUB_LISTENS, b.replies)


def late_off_sent_again(name):
    """the Hub or a person sends PowerOff again meanwhile: the second one reads first and sends nothing"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 1.0)
    j = b.send('PowerOff')
    b.ok('the second', j)
    off_done(b, i, 1)


def late_off_sent_again_quick(name):
    """the same without an outage: two at once are one request to the Quad"""
    b = Bench(name)
    i, j, k = b.send('PowerOff'), b.send('PowerOff'), b.send('PowerOff')
    b.ok('the second', j)
    b.ok('the third', k)
    off_done(b, i, 1)


def late_off_again_limit(name):
    """each has 10 s from when it came: they do not add up"""
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    time.sleep(2.0)
    j = b.send('PowerOff')
    off_failed(b, i, 'did not answer', t, 9.9, 10.5, 0)
    t_j = b.fails('the second', j, 'did not answer', 5)
    b.check('10 s after it came', 9.9 <= t_j - t - 2.0 <= 10.5, t_j - t)
    b.q.open_port()
    b.check('back, and on', wait_for(lambda: b.last().get('power') == 'on', 12), b.last())
    b.check('nothing is carried out afterwards', not b.q.sets(), b.q.sets())
    b.end()


def late_off_then_activity(name):
    """an activity ended in an outage and the next one starts before PowerOff is through: the old PowerOff
    comes before its PowerOn, never after, and the new activity ends as it should"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 1.0)
    on, inp = pair(b)
    b.ok('PowerOff', i)
    b.ok('PowerOn', on, 12)
    b.ok('the input', inp, 12)
    b.check('off, then on', [x[3] for x in b.q.sets(P)] == ['off', 'on'], b.q.sets(P))
    time.sleep(1.5)
    b.check('it stays on, on hdmi1', b.q.s[P] == 'on' and b.q.s[I] == 'hdmi1', b.q.s)
    b.check('reported so', wait_for(lambda: b.last()['power'] == 'on' and b.last()['input'] == 'Speler "HDMI"'), b.last())
    b.end(power_on=1)


def late_off_then_off_again_after_on(name):
    """PowerOff, PowerOn, PowerOff: the last one is not taken for a repeat of the first"""
    b = closed(name)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff')]
    time.sleep(0.6)
    b.q.open_port()
    for x in ids:
        b.ok('each works', x, 10)
    b.check('off, on, off', [x[3] for x in b.q.sets(P)] == ['off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.end(power_on=1)


# finding 6: "off" is reported only when it was read

def notified_false_off(name):
    b = Bench(name)
    n = len(b.reports)
    t = time.monotonic()
    b.q.notify(P, 'off')
    b.check('power is read at once', wait_for(lambda: [x for x in b.q.log if x[1:3] == ('get', P) and x[0] >= t], 0.5), b.q.log)
    time.sleep(3.5)
    b.check('reported on all the time', all(r['power'] == 'on' and r['available'] for _, r in b.reports[n:]), b.reports[n:])
    b.check('and the input again', b.last()['input'] == 'Speler "HDMI"', b.last())
    b.check('nothing was sent', not b.q.sets(), b.q.sets())
    b.end()


def notified_real_off(name):
    b = Bench(name)
    time.sleep(1.2)
    t = time.monotonic()
    b.q.set(P, 'off')
    b.check('reported off', wait_for(lambda: b.last()['power'] == 'off'), b.last())
    b.check('at once', b.reports[-1][0] - t < 0.4, b.reports[-1][0] - t)
    b.end()


def notified_off_unread(name):
    """no read confirms or denies it: on, then unknown, never off; then the truth"""
    b = Bench(name)
    time.sleep(1.2)
    n = len(b.reports)
    b.q.err_reads = 10 ** 6
    b.q.notify(P, 'off')
    b.check('unknown after 3 s', wait_for(lambda: b.last()['power'] == 'unknown', 6), b.last())
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.q.err_reads = 0
    b.check('on again soon', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def notified_off_no_answer(name):
    """the same with no answer at all"""
    b = Bench(name)
    b.q.lose_reads = 2
    n = len(b.reports)
    b.q.notify(P, 'off')
    time.sleep(3.5)
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.check('on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def notified_false_off_then_input(name):
    b = Bench(name, inp='tv')
    b.q.notify(P, 'off')
    b.ok('InputHDMI', b.send('InputHDMI'))
    b.check('it works', b.q.s[I] == 'hdmi1' and len(b.q.sets(I)) == 1, b.q.sets(I))
    b.check('reported so', wait_for(lambda: b.last()['input'] == 'Speler "HDMI"' and b.last()['power'] == 'on'), b.last())
    b.end()


# ---- the "off" that is reported: read, and not in doubt since

FOREVER = 10 ** 6


def no_off(b, n, t, unknown=True):
    """nothing but unknown from report n on, and that within 3 s of t"""
    if unknown:
        b.check('unknown', wait_for(lambda: [1 for _, r in b.reports[n:] if r['power'] == 'unknown'], 5), b.reports[n:])
        at = [x for x, r in b.reports[n:] if r['power'] == 'unknown']
        b.check('within 3 s', at and at[0] - t <= 3.0, at and at[0] - t)
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])


def turned_on(name, **faults):
    """off as read, then another remote turns it on and the reads go wrong"""
    b = Bench(name, power='off')
    b.check('off at first', wait_for(lambda: b.last().get('power') == 'off'), b.last())
    time.sleep(0.3)
    for k, v in faults.items():
        setattr(b.q, k, v)
    n, t = len(b.reports), time.monotonic()
    b.q.set(P, 'on')
    return b, n, t


def stale_err(name):
    b, n, t = turned_on(name, err_reads=FOREVER)
    no_off(b, n, t)
    time.sleep(4)
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('on again soon after it can be read', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def stale_unanswered(name):
    b, n, t = turned_on(name, lose_reads=FOREVER)
    no_off(b, n, t)
    time.sleep(4)
    no_off(b, n, t)
    b.q.lose_reads = 0
    b.check('on again', wait_for(lambda: b.last()['power'] == 'on', 6), b.last())
    b.end()


def stale_err_once(name):
    """it took 14 s before the Hub knew"""
    b, n, t = turned_on(name, err_reads=1)
    b.check('on within 2.5 s', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.reports[n:])
    no_off(b, n, t, unknown=False)
    b.end()


def stale_mixed(name):
    """unanswered, ERR, a drop, ERR, then a read"""
    b, n, t = turned_on(name, lose_reads=1, err_reads=2)
    time.sleep(2.5)
    b.q.err_reads = 2
    b.q.drop()
    b.check('on', wait_for(lambda: b.last()['power'] == 'on', 20), b.last())
    no_off(b, n, t, unknown=False)
    b.end()


def stale_old_answer(name):
    """the read was asked before it went on and answered after that was notified: it says nothing"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(1.3)
    b.q.old_answer, b.q.err_after_old = 1, FOREVER
    n, t = len(b.reports), time.monotonic()
    b.q.notify(P, 'off')  # makes it read
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('on', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def stale_old_answer_power_off(name):
    """the same as the first read of a PowerOff: no success, it goes on and turns it off"""
    b = closed(name, power='off')
    b.q.old_answer = 1
    i = b.send('PowerOff')
    b.q.later(0.3, b.q.open_port)
    off_done(b, i, 1)


def stale_other_news(name):
    """a reply and a notification of something else make a report: not with the old off"""
    b, n, t = turned_on(name, err_reads=FOREVER)
    b.q.notify(V, 31)
    b.check('the reply', b.reply(b.send('VolumeUp'))[1] is False)
    b.check('reported at once', wait_for(lambda: len(b.reports) > n, 1.5), b.reports[n:])
    b.q.notify(V, 32)
    time.sleep(1.5)
    b.q.notify(V, 33)
    time.sleep(1.5)
    no_off(b, n, t)
    b.check('with the volume', b.last().get('volume') == 0.33, b.last())
    b.end()


def stale_power_off_ignored(name):
    """on, never read; PowerOff is acknowledged and ignored: failed, and off is not reported after it"""
    b, n, t = turned_on(name, err_reads=FOREVER, ignore_off=99)
    i = b.send('PowerOff')
    b.fails('PowerOff', i, 'did not answer', 12)
    time.sleep(2.5)
    no_off(b, n, t)
    b.check('it is on', b.q.s[P] == 'on')
    b.end()


def stale_power_off_works(name):
    """the same, and once it can be read it is off: success, and off is reported"""
    b, n, t = turned_on(name, err_reads=FOREVER)
    i = b.send('PowerOff')
    time.sleep(3.5)
    no_off(b, n, t)
    b.q.err_reads = 0
    off_done(b, i, 1)


def stale_read_fails(name):
    """off all the time, nothing notified: failed reads alone put it in doubt, a good one restores it"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(0.3)
    b.q.err_reads = FOREVER
    n, t = len(b.reports), time.monotonic()
    b.q.notify(P, 'off')  # makes it read
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('off again', wait_for(lambda: b.last()['power'] == 'off', 2.5), b.last())
    b.end()


def stale_read_fails_once(name):
    """one ERR in standby: read again at once, and the Hub sees nothing of it"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(1.3)
    b.q.err_reads = 1
    n = len(b.reports)
    b.q.notify(P, 'off')
    time.sleep(3)
    b.check('never unknown', all(r['power'] == 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.check('read again', len([1 for x in b.q.trail if x[1] == 'read off']) >= 2, b.q.trail)
    b.end()


# ---- PowerOff and a full queue

def full(b, ids, cancelled, sent, power_on=0):
    """PowerOff behind them works, and each has one reply"""
    off = b.send('PowerOff')
    for x in cancelled:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    b.ok('PowerOff', off, 12)
    b.check('it is off', b.q.s[P] == 'off', b.q.s)
    b.check('PowerOff sent once', len(offs(b)) == 1, offs(b))
    time.sleep(1.5)
    b.check('all have a reply', len(b.replies) == len(ids) + 1, (len(ids) + 1, b.replies))
    b.check('sent', [x[2] for x in b.q.sets() if x[2] != P] == sent, b.q.sets())
    b.check('reported off', b.last()['power'] == 'off', b.last())
    b.end(power_on)


def full_starting(name):
    b = Bench(name, power='off', boot=3.0)
    on = b.send('PowerOn')
    time.sleep(0.2)
    ids = [b.send(c) for c in ['VolumeUp'] * 3 + ['InputHDMI'] + ['VolumeDown'] * 3]
    b.fails('no place for an eighth', b.send('VolumeUp'), 'too many')
    off = b.send('PowerOff')
    for x in ids:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('on, off, nothing else', [x[3] for x in b.q.sets()] == ['on', 'off'] and b.q.s[P] == 'off', b.q.sets())
    b.check('all have a reply', len(b.replies) == 10, b.replies)
    b.end(power_on=1)


def full_running(name):
    """it is on; the first is under way and its answer is outstanding"""
    b = Bench(name)
    b.q.lose_reads = 1
    ids = [b.send(c) for c in ['InputTV'] + ['VolumeUp'] * 7]
    full(b, ids, ids, [])


def full_standby(name):
    """the answer for the first, cancelled one says off: PowerOff does not fail with its "in standby" """
    b = Bench(name, power='off')
    b.q.slow_reads = 1
    ids = [b.send('InputTV') for _ in range(8)]
    full(b, ids, ids, [])


def full_after_set(name):
    """the first was sent: its late answer is not taken for one to PowerOff"""
    b = Bench(name)
    ids = [b.send('InputTV')] + [b.send('VolumeUp') for _ in range(7)]
    wait_for(lambda: b.q.sets(I))
    full(b, ids, ids, [I])


def full_not_connected(name):
    b = closed(name)
    ids = [b.send('InputHDMI') for _ in range(8)]
    b.q.later(1.0, b.q.open_port)
    full(b, ids, ids, [])


def full_dead(name):
    """a dead connection, a lost PowerOff and ERR besides"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    ids = [b.send('InputTV')] + [b.send('InputTV') for _ in range(7)]
    b.q.err_reads = 2
    full(b, ids, ids, [])


def full_order(name):
    """what is not cancelled keeps its order, and what comes after PowerOff has a place"""
    b = Bench(name, power='off', boot=2.0)
    on = b.send('PowerOn')
    ids = [b.send('VolumeUp') for _ in range(7)]
    off, on2, i = b.send('PowerOff'), b.send('PowerOn'), b.send('InputHDMI')
    for x in ids:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    for x in (on, off, on2, i):
        b.ok('each works', x, 12)
    b.check('on, off, on', [x[3] for x in b.q.sets(P)] == ['on', 'off', 'on'], b.q.sets())
    b.check('on hdmi1', b.q.s[P] == 'on' and b.q.s[I] == 'hdmi1', b.q.s)
    b.check('all have a reply', len(b.replies) == 11, b.replies)
    b.end(power_on=2)


def full_of_power(name):
    """eight that it does not cancel: refused with its one reply, and the eight stay"""
    b = closed(name)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn') * 4]
    b.fails('PowerOff', b.send('PowerOff'), 'too many')
    b.q.open_port()
    for x in ids:
        b.ok('each works', x, 14)
    b.check('in order', [x[3] for x in b.q.sets(P)] == ['off', 'on'] * 4, b.q.sets(P))
    b.end(power_on=4)


# ---- PowerOff behind PowerOff

def twice_slow_on(name):
    """behind a start of 11 s the time of the second is over before its turn: the first one's read is its result"""
    b = Bench(name, power='off', boot=11.0)
    on, x, i, y, z = [b.send(c) for c in ('PowerOn', 'PowerOff', 'VolumeUp', 'PowerOff', 'PowerOff')]
    b.fails('cancelled', i, 'cancelled')
    b.ok('PowerOn', on, 14)
    t = b.ok('the first', x)
    for k in (y, z):
        b.check('at the same time', abs(b.ok('the others', k) - t) < 0.1)
    time.sleep(1.7)
    b.check('PowerOff sent once', len(offs(b)) == 1 and b.q.s[P] == 'off', offs(b))
    b.end(power_on=1)


def twice_with_on_between(name):
    """on, off, on, off: the last is not done with what the first one read"""
    b = Bench(name, power='off', boot=2.0)
    ids = [b.send(c) for c in ('PowerOn', 'PowerOff', 'PowerOff', 'PowerOn', 'PowerOff')]
    t = [b.ok('each works', x, 12) for x in ids]
    b.check('on, off, on, off', [x[3] for x in b.q.sets(P)] == ['on', 'off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.check('the last one later', t[4] - t[1] > 1.9, t)
    b.end(power_on=2)


def twice_first_fails(name):
    """the first gave up, so there is no result to use: the second does its own work"""
    b = Bench(name)
    b.q.ignore_off = 3
    x, y = b.send('PowerOff'), b.send('PowerOff')
    b.fails('the first', x, 'did not turn off')
    b.ok('the second', y)
    b.check('four requests', len(offs(b)) == 4 and b.q.s[P] == 'off', offs(b))
    b.end()


def twice_faults(name):
    """request lost, dropped, ERR and an unanswered read: both succeed with what one read said"""
    b = Bench(name)
    b.q.lose_off = 1
    x, y = b.send('PowerOff'), b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.err_reads, b.q.lose_reads = 2, 1
    b.q.drop()
    b.ok('the second', y, 12)
    off_done(b, x, 2)


def twice_then_input(name):
    """an input behind both is refused in standby, not answered with their success"""
    b = Bench(name)
    x, y, i = b.send('PowerOff'), b.send('PowerOff'), b.send('InputTV')
    b.fails('the input', i, STANDBY)
    b.ok('the second', y)
    off_done(b, x, 1)


V012B = [stale_err, stale_unanswered, stale_err_once, stale_mixed, stale_old_answer, stale_old_answer_power_off,
         stale_other_news, stale_power_off_ignored, stale_power_off_works, stale_read_fails, stale_read_fails_once,
         full_starting, full_running, full_standby, full_after_set, full_not_connected, full_dead, full_order, full_of_power,
         twice_slow_on, twice_with_on_between, twice_first_fails, twice_faults, twice_then_input]
V012 = [off_drop_before, off_drop_after, off_dead, off_refused_once, off_already_not_connected, off_already_first_attempt,
        off_after_slow_on, off_already_connected,
        off_lost_ack, off_err_worked, off_nak_once, off_err_reads, off_lost_reads, off_nak_always, off_ignored,
        off_ignored_once, off_never_reachable, off_err_always, off_err_open, off_many_drops, off_behind_on_drops, off_mixed,
        off_then_on_by_remote, off_queue_on_first, off_queue_off_first, late_off, late_off_sent_again,
        late_off_sent_again_quick, late_off_again_limit, late_off_then_activity, late_off_then_off_again_after_on,
        notified_false_off, notified_real_off, notified_off_unread, notified_off_no_answer, notified_false_off_then_input]
V011 = [refused_once, refused_several, refused_late, refused_all, refused_already_on, refused_mixed, refused_behind_input, not_connected_on,
        input_drop, input_drop_refused, input_err, input_drop_and_err, input_worked_then_drop, input_worked_with_err,
        input_drop_not_kept, input_drop_to_standby, input_off_announced, input_err_always]
NEW = [start_drop, start_drop_refused, start_drop_settle, start_drop_input_sent, start_drop_input_lost, start_unanswered,
       start_err, start_err_input, start_lost_request, start_lost_ack, start_lost_ack_slow, start_dead, start_mixed,
       start_drop_power_off, start_drop_new_input, limit_gone, limit_silent, limit_err, limit_err_open, limit_lost_requests]


# ---- settings

def gets(b, f=None):
    return [x for x in list(b.q.log) if x[1] == 'get' and (x[2] == f if f else x[2] in SETTINGS)]


def setting_sets(b):
    return [x[2:4] for x in b.q.sets() if x[2] in SETTINGS]


def settings_read(name):
    """on: each is read once when the Quad settled, with these exact lines, and never again without a reason"""
    b = Bench(name)
    lines = [json.loads(x) for x in b.q.raw]
    for f, v in SETTINGS.items():
        raw = [x for x in b.q.raw if json.loads(x)['feature'] == f]
        b.check('one read of ' + f, len(raw) == 1 and raw[0] == '{"id":%d,"type":"get","feature":"%s"}' % (json.loads(raw[0])['id'], f), raw)
        b.check('its value', b.logged('%s is %s\n' % (f, v)) == 1)
    b.check('after power, volume and input', {x['feature'] for x in lines[:3]} == {P, V, I}, lines)
    time.sleep(16)  # past the poll of power, volume and input
    b.check('the poll went on', [x for x in b.q.log if x[1:3] == ('get', V)], b.q.log)
    b.check('and has no settings', not gets(b), gets(b))
    b.end()


def settings_standby(name):
    """never read in standby, read once after each start"""
    b = Bench(name, power='off')
    b.fails('refused in standby', b.send('NightModeOn'), STANDBY)
    time.sleep(1.5)
    b.check('nothing read or set', not gets(b) and not b.q.sets(), b.q.log)
    b.q.start()
    b.check('read after the start', wait_for(lambda: len(gets(b)) == len(SETTINGS), 5), gets(b))
    b.check('1 s after it is on', gets(b)[0][0] - b.q.on_at >= 1.0, gets(b))
    b.q.set(P, 'off')
    time.sleep(0.5)
    b.q.log.clear()
    b.q.start()
    b.check('and after the next', wait_for(lambda: len(gets(b)) == len(SETTINGS), 5), gets(b))
    b.end()


def settings_silent(name):
    """no setting is ever answered: the connection stays, the reads end, the other commands are as fast as ever"""
    b = Bench(name, power='off', inp='tv')
    for f in SETTINGS:
        b.q.fault[f] = {'get': 'lost'}
    b.q.start()
    b.check('the first is asked', wait_for(lambda: gets(b), 5))
    t = time.monotonic()
    b.check('a volume in the middle of it', b.ok('VolumeUp', b.send('VolumeUp')) - t < 0.6)
    t = time.monotonic()
    b.check('an input too', b.ok('InputHDMI', b.send('InputHDMI')) - t < 1.4)
    b.check('all asked', wait_for(lambda: len(gets(b)) == len(SETTINGS), 5), gets(b))
    time.sleep(16)
    b.check('once each', len(gets(b)) == len(SETTINGS), gets(b))
    b.check('the same connection', b.q.accepted == 1 and b.last()['available'], b.q.accepted)
    t = time.monotonic()
    b.fails('a command for one', b.send('NightModeOn'), 'did not answer')
    b.check('told within the 5 s the Hub listens', time.monotonic() - t < 5)
    b.check('still the same connection', b.q.accepted == 1, b.q.accepted)
    t = time.monotonic()
    b.check('PowerOff', b.ok('PowerOff', b.send('PowerOff')) - t < 0.5)
    b.end()


def setting_results(name):
    """ACK is no success, ERR and NAK are no failure: what a read says is the result"""
    b = Bench(name)
    b.ok('kept', b.send('NightModeOn'))
    b.check('on', b.q.s[NIGHT] == 'on')
    b.check('sent once', setting_sets(b) == [(NIGHT, 'on')], b.q.sets())
    order = [x[1:3] for x in b.q.log][:3]
    b.check('power read, set, read back', order == [('get', P), ('set', NIGHT), ('get', NIGHT)], b.q.log)
    b.q.setting_ms = 400
    b.ok('kept, but slowly', b.send('NightModeOff'))
    b.q.setting_ms = 10
    for fault, reason in (('ignored', 'did not keep'), ('ERR', 'refused the command'), ('NAK', 'refused the command'),
                          ('lost', 'did not keep')):
        b.q.fault[NIGHT] = {'set': fault}
        b.q.log.clear()
        b.fails('set: ' + fault, b.send('NightModeOn'), reason)
        b.check('sent once', len(setting_sets(b)) == 1, b.q.sets())
    for fault in ('done, ERR', 'done, lost'):
        b.q.set(NIGHT, 'off')
        b.q.fault[NIGHT] = {'set': fault}
        b.ok('set: ' + fault, b.send('NightModeOn'))
    b.q.set(NIGHT, 'off')
    for fault, reason in (('lost', 'did not answer'), ('ERR', 'refused'), ('', 'refused'), ('garbage', 'refused')):
        b.q.fault[NIGHT] = {'get': fault}
        b.fails('read back: %r' % fault, b.send('NightModeOn'), reason)
    b.q.fault.clear()
    b.ok('and works again', b.send('NightModeOff'))
    b.check('one connection for all', b.q.accepted == 1, b.q.accepted)
    b.end()


def setting_gives_way(name):
    """a setting that is not answered holds up a command for 0.25 s at most, and is not lost by it"""
    b = Bench(name, inp='tv')
    b.q.fault[NIGHT] = {'get': 'lost'}
    n = b.send('NightModeOn')
    b.check('it waits for its read', wait_for(lambda: gets(b, NIGHT)), b.q.log)
    t = time.monotonic()
    b.check('VolumeUp', b.ok('VolumeUp', b.send('VolumeUp')) - t < 0.6)
    b.q.fault.clear()
    b.ok('the setting', n)
    # waiting settings go behind whatever else comes
    ids = [b.send('NightModeOff') for _ in range(7)]
    v, i = b.send('VolumeUp'), b.send('InputHDMI')
    t_v, t_i = b.ok('VolumeUp', v), b.ok('InputHDMI', i)
    last = b.ok('the last setting', ids[-1])
    b.check('both before it', t_v < last and t_i < last, (t_v, t_i, last))
    b.end()


def setting_queue(name):
    """behind PowerOn it waits for the start; PowerOff cancels it; a ninth is refused"""
    b = Bench(name, power='off')
    on, n, i = b.send('PowerOn'), b.send('NightModeOn'), b.send('InputHDMI')
    for what, x in (('PowerOn', on), ('InputHDMI', i), ('NightModeOn', n)):
        b.ok(what, x)
    b.check('sent after the start', b.q.sets(NIGHT)[0][0] - b.q.on_at >= 1.0, b.q.sets())
    wait_for(lambda: len(gets(b)) >= len(SETTINGS))
    time.sleep(0.1)
    b.q.fault[NIGHT] = {'get': 'lost'}
    ids = [b.send('NightModeOff') for _ in range(9)]
    b.fails('the ninth', ids[8], 'too many')
    wait_for(lambda: len(setting_sets(b)) == 2)
    off = b.send('PowerOff')
    for x in ids[:8]:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    b.ok('PowerOff', off)
    b.check('one of them was sent', len(setting_sets(b)) == 2, b.q.sets())
    b.fails('then standby', b.send('NightModeOn'), STANDBY)
    b.end(power_on=1)


def setting_connection(name):
    """a lost connection fails it, except behind a PowerOn; no connection at all fails it at once"""
    b = Bench(name)
    b.q.fault[NIGHT] = {'get': 'lost'}
    n = b.send('NightModeOn')
    wait_for(lambda: gets(b, NIGHT))
    b.q.fault.clear()
    b.q.drop()
    b.fails('lost', n, 'connection lost')
    b.ok('the next connects again', b.send('NightModeOff'))
    b.ok('off', b.send('PowerOff'))
    on, n = b.send('PowerOn'), b.send('NightModeOn')
    wait_for(lambda: b.q.sets(P)[-1][3] == 'on')
    b.q.drop()
    b.ok('PowerOn over a new connection', on, 8)
    b.ok('and what waits behind it', n, 8)
    b.check('on', b.q.s[NIGHT] == 'on')
    b.q.close_port()
    time.sleep(0.3)
    b.fails('nothing there', b.send('NightModeOff'), 'did not answer')
    on, n = b.send('PowerOn'), b.send('NightModeOff')
    b.fails('PowerOn that finds nothing', on, 'did not answer', 20)
    b.fails('and what waits behind it', n, 'did not answer', 2)
    b.end(power_on=1)


SWITCHES = {'VoiceEnhancer': (VOICE, 'upon', 'upoff'), 'SoundField': (FIELD, 'on', 'off'), 'NightMode': (NIGHT, 'on', 'off'),
            'HdmiCec': (CEC, 'on', 'off'), 'AutoStandby': (STBY, 'on', 'off')}


def switches(name):
    """each On and Off: the exact line, the read back, and the same again when it is there already"""
    b = Bench(name)
    for cmd, (f, on, off) in SWITCHES.items():
        for end, v in (('On', on), ('On', on), ('Off', off), ('Off', off)):
            b.q.log.clear()
            b.q.raw.clear()
            b.ok(cmd + end, b.send(cmd + end))
            b.check('the Quad has it', b.q.s[f] == v, b.q.s)
            sent = [x for x in b.q.raw if '"set"' in x]
            b.check('the exact line, once', len(sent) == 1 and sent[0] == '{"id":%d,"type":"set","feature":"%s","value":"%s"}' % (
                json.loads(sent[0])['id'], f, v), sent)
            b.check('read back', gets(b, f) and gets(b, f)[-1][0] > b.q.sets(f)[0][0], b.q.log)
    b.fails('no toggle', b.send('NightModeToggle'), 'unknown command')
    n = len(setting_sets(b))
    b.send('NightModeOn', 'press', rid=False)
    for a in ('repeat', 'repeat', 'release'):
        b.send('NightModeOn', a, rid=False)
    time.sleep(0.5)
    b.check('a held key: once', len(setting_sets(b)) == n + 1, setting_sets(b))
    b.end()


def switch_notifications(name):
    """a valid notification of another value causes one read, an invalid one nothing"""
    b = Bench(name)
    for f, on, off in SWITCHES.values():
        for v in (on, off):
            b.q.set(f, off if v == on else on)
            seen = '%s is %s\n' % (f, v)
            wait_for(lambda: b.logged('%s is %s\n' % (f, b.q.s[f])))
            time.sleep(0.05)
            n = b.logged(seen)
            b.q.set(f, v)
            b.check('%s %s taken' % (f, v), wait_for(lambda: b.logged(seen) == n + 1), (n, b.logged(seen)))
        n = b.logged(f + ' is ')
        for bad in ('', 'ON', 'onn', '1', 'auto', 'null', '}{"\\', 'on' if on == 'upon' else 'upon', 'x' * 300):
            b.q.notify(f, bad)
        b.q.notify(f, off)  # as it was: had one of them been taken, this would be a change
        time.sleep(0.2)
        b.check('%s: others are not' % f, b.logged(f + ' is ') == n, (n, b.logged(f + ' is ')))
    b.check('input and volume are untouched', b.last()['input'] == 'Speler "HDMI"' and b.last()['volume'] == 0.28, b.last())
    time.sleep(0.3)
    b.check('one read for each change at most, no sets', all(len(gets(b, s[0])) <= 5 for s in SWITCHES.values()) and not b.q.sets(), b.q.log)
    b.end()


def manifest(name):
    """what the manifest offers, and that the plugin knows each of them"""
    b = Bench(name)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')) as f:
        m = json.load(f)
    d = m['device_definition']
    names = [[c['name'] for c in d[k]] for k in ('default_commands', 'optional_commands')]
    optional = [x + y for x in ('HdmiCec', 'AutoStandby') for y in ('On', 'Off')]
    b.check('CEC and auto standby are optional only', names[1] == optional and not set(optional) & set(names[0]), names)
    b.check('each name once', len(set(names[0] + names[1])) == len(names[0] + names[1]), names)
    b.check('key codes', all(c['keyCode'] == 'PLUGIN:%s:%s' % (ID, c['name']) for k in d if k.endswith('_commands') for c in d[k]))
    b.check('the default commands', names[0] == [
        'PowerOn', 'PowerOff', 'VolumeUp', 'VolumeDown', 'Volume', 'Mute', 'InputTV', 'InputHDMI', 'RearLevelUp', 'RearLevelDown', 'BassUp',
        'BassDown',
        'VoiceEnhancerOn', 'VoiceEnhancerOff', 'SoundFieldOn', 'SoundFieldOff', 'NightModeOn', 'NightModeOff'], names[0])
    b.check('only Volume takes a number', [(c['name'], c['range']) for k in d if k.endswith('_commands') for c in d[k] if 'range' in c] == [
        ('Volume', [0, 100])])
    b.check('platform', m.get('platform') == 'v4-time64', m)
    ids = [(n, b.send(n)) for n in names[0] + names[1] if not n.startswith('Power')]
    b.check('all known', all('unknown' not in b.reply(i, 12)[2] and b.reply(i)[1] is not None or 'too many' in b.reply(i)[2]
                             for n, i in ids), b.replies)
    for n in ('SetVolume', 'MuteOn', 'MuteOff', 'MuteToggle', 'RearLevel', 'BassLevel', 'BassMin', 'BassMid', 'BassMax'):
        b.fails('there is no ' + n, b.send(n, value=1), 'unknown command')
    b.end()


LEVELS = {'RearLevel': REAR, 'Bass': BASS}


def level_steps(name):
    """one step each: read, the next level as a bare number, read back. Over 0 and up to both ends"""
    b = Bench(name)
    for cmd, f in LEVELS.items():
        b.q.set(f, 1)
        time.sleep(0.05)
        for end, want in (('Down', 0), ('Down', -1), ('Down', -2), ('Up', -1), ('Up', 0), ('Up', 1)):
            b.q.log.clear()
            b.q.raw.clear()
            b.ok('%s%s to %d' % (cmd, end, want), b.send(cmd + end))
            sent = [x for x in b.q.raw if '"set"' in x]
            b.check('the exact line, once', len(sent) == 1 and sent[0] == '{"id":%d,"type":"set","feature":"%s","value":%d}' % (
                json.loads(sent[0])['id'], f, want), sent)
            b.check('read, set, read back', [x[1] for x in b.q.log if x[2] == f][:3] == ['get', 'set', 'get'], b.q.log)
            b.check('the Quad has it', b.q.s[f] == want, b.q.s)
        for end, top in (('Up', 10), ('Down', -10)):
            sign = top // 10
            b.q.set(f, top - sign)
            time.sleep(0.05)
            b.ok('to the end', b.send(cmd + end))
            b.check('%d' % top, b.q.s[f] == top, b.q.s)
            b.q.log.clear()
            b.ok('%s%s at %d' % (cmd, end, top), b.send(cmd + end))
            b.check('nothing sent, only read', not b.q.sets() and len(gets(b, f)) == 1, b.q.log)
            # it was at its end and is no longer, without a notification
            b.q.set(f, 0, tell=False)
            b.ok('a step from where it really is', b.send(cmd + end))
            b.check('%d' % sign, b.q.s[f] == sign, b.q.s)
    b.check('the volume is untouched', b.q.s[V] == 28 and not b.q.sets(V), b.q.s)
    b.end()


def level_unknown(name):
    """not known: read first, and nothing is sent when that gives no level"""
    b = Bench(name, power='off')
    for f in LEVELS.values():
        b.q.fault[f] = {'get': 'lost'}
    b.q.start()
    wait_for(lambda: len(gets(b)) == len(SETTINGS), 5)
    time.sleep(0.4)
    for cmd, f in LEVELS.items():
        for bad, reason in (('lost', 'did not answer'), ('ERR', 'refused'), ('', 'refused'), ('11', 'refused'),
                            ('-11', 'refused'), ('3x', 'refused'), ('on', 'refused'), ('1.5', 'refused')):
            b.q.fault[f] = {'get': bad}
            b.fails('%s that reads %r' % (cmd, bad), b.send(cmd + 'Up'), reason)
        b.check('nothing sent', not b.q.sets(f), b.q.sets())
        b.q.fault.clear()
        b.q.set(f, -4, tell=False)
        b.q.log.clear()
        b.ok(cmd + 'Up', b.send(cmd + 'Up'))
        b.check('read, set, read', [x[1::2][:2] for x in b.q.log if x[2] == f][:3] == [('get', None), ('set', -3), ('get', None)], b.q.log)
    b.check('one connection', b.q.accepted == 1, b.q.accepted)
    b.end()


def level_notifications(name):
    b = Bench(name)
    for cmd, f in LEVELS.items():
        for v in (-10, -1, 0, 7, 10):
            b.q.set(f, v)
            b.check('%s %d taken' % (f, v), wait_for(lambda: b.logged('%s is %d\n' % (f, v))))
        b.q.set(f, 6)
        for bad in ('', '11', '-11', '99999999999999999999', '3x', 'x', 'on', '1.5', '}{"\\'):
            b.q.notify(f, bad)
        time.sleep(0.1)
        b.q.log.clear()
        b.ok(cmd + 'Down', b.send(cmd + 'Down'))
        b.check('from 6, whatever else was said', [x[1::2][:2] for x in b.q.log if x[2] == f][:3] == [('get', None), ('set', 5), ('get', None)], b.q.log)
    # the one is not taken for the other, nor for the volume
    b.q.set(REAR, 3)
    b.q.set(BASS, -3)
    time.sleep(0.05)
    b.ok('RearLevelUp', b.send('RearLevelUp'))
    b.ok('BassUp', b.send('BassUp'))
    b.check('each its own', (b.q.s[REAR], b.q.s[BASS], b.q.s[V]) == (4, -2, 28), b.q.s)
    b.end()


def fresh_steps(b, f):
    """each step sent was read after the one before it was"""
    seen = [x[1] for x in b.q.log if x[2] == f]
    return all('get' in seen[i + 1:j] for i, j in zip([-1] + [i for i, x in enumerate(seen) if x == 'set'],
                                                     [i for i, x in enumerate(seen) if x == 'set']))


def level_missed(name):
    """a change that was not notified: the step starts from what is there, not from what was known"""
    b = Bench(name)
    for cmd, f in LEVELS.items():
        for known, real, end, want in ((3, 5, 'Up', 6), (3, -7, 'Up', -6), (5, 2, 'Down', 1), (-10, 4, 'Down', 3), (10, 0, 'Up', 1)):
            b.q.set(f, known)
            time.sleep(0.05)
            b.q.set(f, real, tell=False)
            b.q.log.clear()
            b.ok('%s%s, known %d, really %d' % (cmd, end, known, real), b.send(cmd + end))
            b.check('one set, %d' % want, [x[3] for x in b.q.sets(f)] == [want] and b.q.s[f] == want, b.q.sets(f))
        # known well, and still nothing is sent when the read fails
        for bad, reason in (('lost', 'did not answer'), ('ERR', 'refused'), ('12', 'refused'), ('', 'refused')):
            b.q.fault[f] = {'get': bad}
            b.q.log.clear()
            b.fails('no read: %r' % bad, b.send(cmd + 'Down'), reason)
            b.check('nothing sent', not b.q.sets(f) and b.q.s[f] == 1, b.q.sets(f))
        b.q.fault.clear()
    b.end()


def level_together(name):
    """all four at once, many times: each step has a read of its own, and none is lost or made twice"""
    b = Bench(name)
    b.q.set(BASS, 0)
    b.q.set(REAR, 0)
    time.sleep(0.4)
    b.q.log.clear()
    for f, cmds, want in ((None, ('BassUp', 'RearLevelDown', 'BassUp', 'RearLevelUp', 'BassDown', 'RearLevelDown', 'BassUp', 'RearLevelDown'), (2, -2)),
                          (BASS, ('BassUp',) * 8, (10, -2)), (REAR, ('RearLevelDown',) * 8, (10, -10)), (BASS, ('BassUp', 'BassDown') * 4, (10, -10))):
        ids = [b.send(c) for c in cmds]
        for i in ids:
            b.ok('each', i, 8)
        # the last: Up at the end does nothing, Down goes to 9, Up to 10, ... and Down
        want = (9, -10) if cmds == ('BassUp', 'BassDown') * 4 else want
        b.check('together %s' % (want,), (b.q.s[BASS], b.q.s[REAR]) == want, b.q.s)
    for f in LEVELS.values():
        b.check('a read before each set', fresh_steps(b, f), b.q.log)
        sent = [x[3] for x in b.q.sets(f)]
        b.check('one at a time, in range', all(abs(y - x) == 1 for x, y in zip([0] + sent, sent)) and max(map(abs, sent)) == 10, sent)
    b.end()


def level_notified_meanwhile(name):
    """notifications around the read, the set and the read back: a step starts from the newest, an old one changes nothing"""
    b = Bench(name)
    note = lambda f, v: {'feature': f, 'type': 'notify', 'value': str(v)}  # noqa: E731
    for cmd, f in LEVELS.items():
        def start(v, hook=None):
            b.q.set(f, v)
            time.sleep(0.5)
            b.q.log.clear()
            if hook:
                b.q.hook[f] = hook

        def newer_after(c, r):
            b.q.s[f] = 6
            b.q.tx(c, r, note(f, 6))  # in one piece: read 3, and at once it is 6

        def newer_before(c, r):
            b.q.s[f] = 6
            b.q.tx(c, note(f, 6), r)  # the answer is the older one

        def older(c, r):
            b.q.tx(c, note(f, 1), r, note(f, 2))  # late news of how it came to be 3
        for what, hook, want in (('changed right after the read', newer_after, 7), ('changed during the read', newer_before, 7),
                                 ('old ones around the read', older, 4)):
            start(3, hook)
            b.ok('%s: %s' % (cmd, what), b.send(cmd + 'Up'))
            b.check('one set, %d' % want, [x[3] for x in b.q.sets(f)] == [want] and b.q.s[f] == want, b.q.log)
        # the same news as the read: no second read
        start(3, lambda c, r: b.q.tx(c, note(f, 3), r))
        b.ok(cmd + ': the same value', b.send(cmd + 'Up'))
        b.check('read once', [x[1] for x in b.q.log if x[2] == f][:2] == ['get', 'set'], b.q.log)
        # an old one after the step was confirmed
        time.sleep(0.1)
        n, m = b.logged('%s is 2\n' % f), b.logged('%s is 4\n' % f)
        b.q.log.clear()
        b.q.notify(f, 2)
        b.check('it is read', wait_for(lambda: gets(b, f)), b.q.log)
        time.sleep(0.1)
        b.check('and not believed', (b.logged('%s is 2\n' % f), b.logged('%s is 4\n' % f)) == (n, m))
        b.check('one read', len(gets(b, f)) == 1, gets(b, f))
        # nobody answers that read: it can be true or old, so the level is not known
        b.q.fault[f] = {'get': 'lost'}
        b.q.set(f, 8)
        b.check('not known', wait_for(lambda: b.logged('%s is not known\n' % f)) and not b.logged('%s is 8\n' % f) and b.q.accepted == 1)
        b.q.fault.clear()
        # an input goes between the read and the set, and the level changes meanwhile without a word
        start(3, lambda c, r: (b.send('InputTV' if b.q.s[I] == 'hdmi1' else 'InputHDMI'), time.sleep(0.05), b.q.tx(c, r),
                               b.q.later(0.1, lambda: b.q.set(f, -5, tell=False))))
        b.ok(cmd + ': an input went first', b.send(cmd + 'Up'))
        b.check('read again, -4', [x[3] for x in b.q.sets(f)] == [-4] and b.q.sets(I), b.q.log)
    b.q.log.clear()
    time.sleep(1)
    b.check('no reads without a reason', not gets(b), gets(b))
    b.end()


def level_faults(name):
    """a set that did not work leaves nothing assumed: the next step starts from what the Quad says"""
    b = Bench(name)
    b.q.set(REAR, 2)
    for fault, reason in (('ignored', 'did not keep'), ('ERR', 'refused the command'), ('NAK', 'refused the command'), ('lost', 'did not keep')):
        b.q.fault[REAR] = {'set': fault}
        b.fails(fault, b.send('RearLevelUp'), reason)
        b.check('still 2', b.q.s[REAR] == 2 and b.q.sets(REAR)[-1][3] == 3, b.q.s)
    b.q.fault[REAR] = {'set': 'done, lost'}
    b.q.hook[REAR] = lambda c, r: (b.q.tx(c, r), b.q.fault[REAR].update(get='lost'))  # the first read is answered
    b.q.tell_settings = False
    b.fails('done, but no read says so', b.send('RearLevelUp'), 'did not answer')
    b.q.fault.clear()
    b.q.log.clear()
    b.q.tell_settings = True
    b.ok('the next', b.send('RearLevelUp'))
    b.check('read first, then 4', gets(b, REAR)[0][0] < b.q.sets(REAR)[0][0] and b.q.s[REAR] == 4, b.q.log)
    b.fails('off', b.send('PowerOff') and b.send('RearLevelUp'), STANDBY)
    b.end()


def level_held(name):
    """held keys: single steps, no jump after a stall, and no level step ends up in the volume or the other way round"""
    b = Bench(name)
    b.q.set(BASS, 0)
    b.send('BassUp', 'press')
    for _ in range(4):
        time.sleep(0.15)
        b.send('BassUp', 'repeat', rid=False)
    b.send('BassUp', 'release', rid=False)
    b.check('one step for each beat', wait_for(lambda: b.q.s[BASS] == 5), b.q.s)
    time.sleep(0.3)
    b.check('0 to 5 one by one', [x[3] for x in b.q.sets(BASS)] == [1, 2, 3, 4, 5], b.q.sets(BASS))
    b.q.log.clear()
    b.q.fault[REAR] = {'get': 'lost'}
    b.send('RearLevelUp', 'press', rid=False)
    for _ in range(20):
        time.sleep(0.02)
        b.send('RearLevelUp', 'repeat', rid=False)
    b.q.fault.clear()
    time.sleep(1.5)
    b.check('one more after a stall', [x[3] for x in b.q.sets(REAR)] == [1, 2], b.q.sets(REAR))
    # three keys at once
    b.q.log.clear()
    for a in ['press'] + ['repeat'] * 8:
        for c in ('VolumeUp', 'BassDown', 'RearLevelUp'):
            b.send(c, a, rid=False)
        time.sleep(0.1)
    time.sleep(1)
    for f, start, sign in ((BASS, 5, -1), (REAR, 2, 1)):
        got = [x[3] for x in b.q.sets(f)]
        b.check('%s went step by step' % f, len(got) > 1 and got == [start + sign * (k + 1) for k in range(len(got))], got)
    b.check('the volume went its own way', b.q.s[V] == 37, (b.q.s[V], b.q.sets(V)))
    ids = [b.send(c) for c in ('BassUp', 'BassUp', 'BassUp')]
    was = b.q.s[BASS]
    for x in ids:
        b.ok('three presses', x)
    b.check('three steps', b.q.s[BASS] == was + 3, b.q.s)
    b.end()


def level_connection(name):
    """a step behind PowerOn whose connection is lost after it was sent is not made twice"""
    b = Bench(name, power='off')
    b.q.set(BASS, 4)
    b.q.fault[BASS] = {'set': 'done, lost'}
    on, x = b.send('PowerOn'), b.send('BassUp')
    b.ok('PowerOn', on)
    b.check('it was sent', wait_for(lambda: b.q.sets(BASS), 5))
    time.sleep(0.1)
    b.q.fault.clear()
    b.q.drop()
    b.ok('it goes on over a new connection', x)
    b.check('5, not 6', b.q.s[BASS] == 5 and {s[3] for s in b.q.sets(BASS)} == {5}, b.q.sets(BASS))
    b.end(power_on=1)


def subwoofer(name):
    """seen by a bass level outside 0 to 2 only, read or notified, and never looked for by setting anything"""
    seen = 'a subwoofer is connected'
    b = Bench(name)
    b.check('5, read at the start', b.logged(seen + ' (bass level 5)') == 1)
    b.end()
    b = Bench(name, power='off')
    b.q.s[BASS] = 1
    b.q.start()
    wait_for(lambda: len(gets(b)) == len(SETTINGS), 5)
    for v in (0, 1, 2, 11, -11, 'x', 1):
        b.q.notify(BASS, v)
    time.sleep(0.2)
    b.check('0, 1, 2 and nonsense say nothing', b.logged(seen) == 0)
    b.check('and nothing was set', not b.q.sets(), b.q.sets())
    b.q.set(BASS, 2)
    time.sleep(0.05)
    b.ok('BassUp still goes to 3', b.send('BassUp'))
    b.check('3', b.q.s[BASS] == 3 and b.logged(seen + ' (bass level 3)') == 1, b.q.s)
    b.q.set(BASS, -1)
    time.sleep(0.1)
    b.check('told once', b.logged(seen) == 1)
    b.end()


def note(f, v):
    return {'feature': f, 'type': 'notify', 'value': str(v)}


def cycle_all(name):
    """PowerOff, a setting, PowerOn: none of the seven is kept for after the start"""
    b = Bench(name)
    was = {f: b.q.s[f] for f in SETTINGS}
    cmds = ['RearLevelUp', 'BassUp', 'VoiceEnhancerOn', 'SoundFieldOn', 'NightModeOn', 'HdmiCecOff', 'AutoStandbyOn']
    off, ids, on = b.send('PowerOff'), [b.send(c) for c in cmds], b.send('PowerOn')
    after = b.send('NightModeOn')
    b.ok('PowerOff', off)
    for c, i in zip(cmds, ids):
        b.fails(c, i, STANDBY)
    b.ok('PowerOn', on)
    b.ok('one sent after the PowerOn is for then', after)
    time.sleep(1)
    b.check('only that one was set', setting_sets(b) == [(NIGHT, 'on')] and
            {f: b.q.s[f] for f in SETTINGS} == dict(was, **{NIGHT: 'on'}), setting_sets(b))
    for c in ('RearLevelUp', 'HdmiCecOff'):
        b.ok(c + ' while it stays on', b.send(c))
    b.end(power_on=1)


def cycle_remote(name):
    """turned off with the Sony remote while settings wait, then PowerOn"""
    b = Bench(name)
    b.q.fault[BASS] = {'get': 'lost'}
    ids = [b.send(c) for c in ('BassUp', 'NightModeOn', 'HdmiCecOff')]
    wait_for(lambda: gets(b, BASS))
    b.q.set(P, 'off')
    for i in ids:
        b.fails('off', i, STANDBY)
    b.q.fault.clear()
    b.ok('PowerOn', b.send('PowerOn'))
    time.sleep(1.5)
    b.check('nothing was set', not setting_sets(b), setting_sets(b))
    # PowerOff on, On, Off, setting, On: the last PowerOff counts
    x = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff', 'BassUp', 'PowerOn')]
    b.fails('behind the last PowerOff', x[3], STANDBY, 12)
    b.ok('the last PowerOn', x[4], 12)
    time.sleep(1.5)
    b.check('still nothing', not setting_sets(b), setting_sets(b))
    b.end(power_on=len([s for s in b.q.sets(P) if s[3] == 'on']))


def note_late(name):
    """an old notification long after the read, two in the wrong order, and reads that fail: never believed"""
    b = Bench(name)
    for f, old, true in ((BASS, 4, 7), (REAR, -3, 6), (NIGHT, 'on', 'off')):
        b.q.set(f, true)
        time.sleep(0.8)
        n = b.logged('%s is %s\n' % (f, old))
        for gap in (0.4, 0):
            b.q.log.clear()
            time.sleep(gap)
            b.q.notify(f, old)
            b.check('%s: it is read' % f, wait_for(lambda: gets(b, f)), b.q.log)
        time.sleep(0.5)
        for bad in ('lost', 'ERR', 'x'):
            b.q.fault[f] = {'get': bad}
            m = b.logged(f + ' is not known')
            b.q.log.clear()
            b.q.notify(f, old)
            b.q.notify(f, true)
            b.check('%s: %s, then it is not known' % (f, bad), wait_for(lambda: b.logged(f + ' is not known') == m + 1), b.q.log)
            b.q.fault.clear()
            b.q.notify(f, true)
            time.sleep(0.4)
        b.check('%s: the old value was never taken' % f, b.logged('%s is %s\n' % (f, old)) == n)
    b.q.log.clear()
    b.ok('BassUp', b.send('BassUp'))
    b.check('from a fresh read', [x[1] for x in b.q.log if x[2] == BASS][:2] == ['get', 'set'] and b.q.s[BASS] == 8, b.q.log)
    b.check('the same connection', b.q.accepted == 1)
    b.end()


def note_start(name):
    """notifications while it starts, and in standby, are not taken for what is there afterwards"""
    b = Bench(name, power='off')
    b.q.s[BASS] = 4
    b.q.notify(BASS, 9)
    b.q.start()
    wait_for(lambda: b.q.s[P] == 'on')
    for wait, v in ((0.05, 8), (0.4, 7)):
        time.sleep(wait)
        b.q.notify(BASS, v)
    b.check('it is read', wait_for(lambda: gets(b, BASS), 3))
    b.check('4', wait_for(lambda: b.logged(BASS + ' is 4\n')))
    b.check('nothing else', b.logged(BASS + ' is ') == 1, b.logged(BASS + ' is '))
    b.check('all read', wait_for(lambda: len({x[2] for x in gets(b)}) == len(SETTINGS), 3), gets(b))
    b.check('once', len(gets(b)) == len(SETTINGS), gets(b))
    b.end()


def conflict_bound(name):
    """each read contradicted by a notification: a step gives up without a set, and a status read rests"""
    b = Bench(name)
    for cmd, f in LEVELS.items():
        go = [True]

        def h(c, r):
            if go[0]:
                b.q.hook[f] = h
            b.q.tx(c, note(f, 9 - len(gets(b, f)) % 2), r)
        b.q.set(f, 4)
        time.sleep(0.5)
        b.q.log.clear()
        b.q.hook[f] = h
        i = b.send(cmd + 'Up')
        wait_for(lambda: gets(b, f))
        t = time.monotonic()
        b.check('VolumeUp meanwhile', b.ok('VolumeUp', b.send('VolumeUp')) - t < 0.6)
        b.fails(cmd + ' gives up', i, 'keeps changing')
        n = len(gets(b, f))
        b.check('few reads, no set', n <= 6 and not b.q.sets(f), b.q.log)
        time.sleep(3)
        b.check('then few more', len(gets(b, f)) <= n + 5, len(gets(b, f)))
        times = [x[0] for x in gets(b, f)]
        b.check('not in a tight loop', all(y - x > 0.08 for x, y in zip(times, times[1:])), times)
        go[0] = False
        b.q.hook.pop(f, None)
        b.ok(cmd + ' when it is quiet', b.send(cmd + 'Up'))
        b.check('5', b.q.s[f] == 5, b.q.s)
    b.end()


def off_at_read(name):
    """off at the first, second and third read of the level, notified or not: standby, and no more reads"""
    for tell in (True, False):
        for k in (1, 2, 3):
            b = Bench(name)

            def h(c, r, n=k):
                if n > 1:
                    b.q.hook[BASS] = lambda c, r: h(c, r, n - 1)
                    return
                b.q.fault[BASS] = {'get': 'lost'}
                b.q.later(0, lambda: b.q.set(P, 'off', tell))
            b.q.hook[BASS] = h
            b.fails('off at read %d, %s' % (k, 'notified' if tell else 'not notified'), b.send('BassUp'), STANDBY)
            time.sleep(0.5)
            b.check('%d reads, none in standby, no set' % k, len(gets(b, BASS)) == k and not b.q.sets(BASS) and
                    not [x for x in gets(b) if x[4] == 'off'], b.q.log)
            b.end()


def lost_step(name):
    """a step behind PowerOn loses its connection: one set at most, and success only when it is there"""
    def on_set(b, then):
        old = b.q.handle_setting

        def h(c, m):
            if m['type'] == 'set' and m['feature'] == BASS:
                b.q.handle_setting = old
                b.q.log.append((time.monotonic(), 'set', BASS, m['value'], b.q.s[P]))
                then(m['value'])
                b.q.drop()
            else:
                old(c, m)
        b.q.handle_setting = h
    # what becomes of the 5 that is sent, what is there afterwards, and the result
    for what, level, good in (('carried out', 5, True), ('never arrived', 4, False), ('and somebody went on', 6, False)):
        b = Bench(name, power='off')
        b.q.s[BASS] = 4
        on_set(b, lambda v: b.q.s.__setitem__(BASS, level))
        on, i = b.send('PowerOn'), b.send('BassUp')
        b.ok('PowerOn', on, 10)
        r = b.reply(i, 10)
        b.check(what, r[1] is good, r)
        b.check('one set, no other', [x[3] for x in b.q.sets(BASS)] == [5] and b.q.s[BASS] == level, b.q.sets(BASS))
        b.end(power_on=1)
    # sent, lost, 6 is there; lost again, and then 7: that is not this step
    b = Bench(name, power='off')
    b.q.s[BASS] = 4

    def again(v):
        b.q.s[BASS] = 6
        b.q.hook[BASS] = lambda c, r: (b.q.tx(c, r), b.q.s.__setitem__(BASS, 7), b.q.drop())
    on_set(b, again)
    b.send('PowerOn')
    b.fails('a value it never sent is no success', b.send('BassUp'), '', 12)
    b.check('one set', [x[3] for x in b.q.sets(BASS)] == [5] and b.q.s[BASS] == 7, b.q.sets(BASS))
    b.end(power_on=1)
    # 4 was read, 5 is next, an input goes first and the connection is lost: nothing was sent, 5 is there by itself
    b = Bench(name, power='off', inp='tv')
    b.q.s[BASS] = 4

    def before(c, r):
        b.send('InputHDMI')
        time.sleep(0.05)
        b.q.mute = 1
        b.q.tx(c, r)
        b.q.later(0.1, lambda: (b.q.s.__setitem__(BASS, 5), b.q.drop()))
    b.q.hook[BASS] = before
    b.send('PowerOn')
    b.ok('a target that was not sent does not count', b.send('BassUp'), 12)
    b.check('6, sent once', [x[3] for x in b.q.sets(BASS)] == [6] and b.q.s[BASS] == 6, b.q.sets(BASS))
    b.end(power_on=1)


def eaten_next(name):
    """the request after an unanswered setting is lost as well: it is a read, so each command still does its work once"""
    for cmd, f, want in (('VolumeUp', V, 29), ('InputTV', I, 'tv'), ('PowerOff', P, 'off'), ('BassDown', BASS, 4)):
        for kind in ('get', 'set'):
            b = Bench(name)
            b.q.swallow = True
            b.q.fault[NIGHT] = {kind: 'lost'}
            b.send('NightModeOn')
            b.check('unanswered', wait_for(lambda: b.q.eat), b.q.log)
            i = b.send(cmd)
            wait_for(lambda: b.q.eaten)
            b.q.fault.clear()
            b.ok('%s after a lost %s' % (cmd, kind), i)
            b.check('a read was lost, no set', {x[0] for x in b.q.eaten} == {'get'}, b.q.eaten)
            b.check('done once', [x[3] for x in b.q.sets(f)] == [want] and b.q.s[f] == want and b.q.accepted == 1, b.q.sets(f))
            b.end()


def mutes(b):
    return [x[3] for x in b.q.sets(MUTE)]


def mute_toggle(name):
    """both ways, from what a read says: power read, mute read, one set of the opposite, read back"""
    b = Bench(name)
    for want in ('on', 'off', 'on', 'off'):
        b.q.log.clear()
        b.q.raw.clear()
        b.ok('Mute to ' + want, b.send('Mute'))
        sent = [x for x in b.q.raw if '"set"' in x]
        b.check('the exact line, once', len(sent) == 1 and sent[0] == '{"id":%d,"type":"set","feature":"main.mute","value":"%s"}' % (
            json.loads(sent[0])['id'], want), sent)
        b.check('power, read, set, read back', [x[1:3] for x in b.q.log][:4] == [('get', P), ('get', MUTE), ('set', MUTE), ('get', MUTE)], b.q.log)
        b.check('the Quad has it', b.q.s[MUTE] == want, b.q.s)
        b.check('the Hub is told', wait_for(lambda: b.last().get('muted') is (want == 'on'), 3), b.last())
    # changed without a notification: what was known does not count
    for real, want in (('on', 'off'), ('off', 'on')):
        b.q.set(MUTE, 'off' if real == 'on' else 'on')
        time.sleep(0.1)
        b.q.set(MUTE, real, tell=False)
        b.q.log.clear()
        b.ok('really ' + real, b.send('Mute'))
        b.check('to ' + want, mutes(b) == [want] and b.q.s[MUTE] == want, b.q.log)
    b.check('nothing else changed', b.q.s[V] == 28 and {x[2] for x in b.q.sets()} == {MUTE}, b.q.sets())
    b.end()


def mute_unknown(name):
    """no valid read: nothing is sent, also when it was known before"""
    b = Bench(name, power='off')
    b.q.fault[MUTE] = {'get': 'lost'}
    b.q.start()
    b.check('asked', wait_for(lambda: gets(b, MUTE), 5))
    time.sleep(0.4)
    b.check('not known, not reported', 'muted' not in b.last(), b.last())
    for known in (False, True):
        for bad, reason in (('lost', 'did not answer'), ('ERR', 'refused the status'), ('NAK', 'refused the status'), ('', 'refused the status'),
                            ('ON', 'refused the status'), ('1', 'refused the status'), ('true', 'refused the status')):
            b.q.fault[MUTE] = {'get': bad}
            b.fails('known before: %s, reads %r' % (known, bad), b.send('Mute'), reason)
        b.check('nothing sent', not mutes(b) and b.q.s[MUTE] == 'off', b.q.sets())
        b.q.fault.clear()
        b.q.set(MUTE, 'on')
        b.q.set(MUTE, 'off')
        time.sleep(0.3)
    b.ok('and works again', b.send('Mute'))
    b.check('on, sent once', mutes(b) == ['on'] and b.q.s[MUTE] == 'on', b.q.sets())
    b.check('one connection', b.q.accepted == 1, b.q.accepted)
    b.end()


def mute_faults(name):
    """each kind of answer to the set: sent once, and the read back is the result"""
    b = Bench(name)
    for fault, reason in (('ignored', 'did not keep'), ('ERR', 'refused the command'), ('NAK', 'refused the command'), ('lost', 'did not keep')):
        b.q.fault[MUTE] = {'set': fault}
        b.q.log.clear()
        b.fails('set: ' + fault, b.send('Mute'), reason)
        b.check('sent once, still off', mutes(b) == ['on'] and b.q.s[MUTE] == 'off', b.q.sets())
    for fault, want in (('done, ERR', 'on'), ('done, lost', 'off')):
        b.q.fault[MUTE] = {'set': fault}
        b.q.log.clear()
        b.ok('set: ' + fault, b.send('Mute'))
        b.check('sent once, ' + want, mutes(b) == [want] and b.q.s[MUTE] == want, b.q.sets())
    b.end()


def mute_notified(name):
    """the remote or the app: taken from the notification, told to the Hub, never polled"""
    b = Bench(name)
    for v in ('on', 'off', 'on'):
        b.q.log.clear()
        b.q.set(MUTE, v)
        b.check('told: ' + v, wait_for(lambda: b.last().get('muted') is (v == 'on'), 3), b.last())
        b.check('one read', len(gets(b, MUTE)) == 1, gets(b))
    for bad in ('', 'ON', '1', 'true', '}{"\\'):
        b.q.notify(MUTE, bad)
    time.sleep(1.3)
    b.check('nonsense is not taken', b.last()['muted'] is True, b.last())
    b.q.log.clear()
    b.ok('Mute turns it off', b.send('Mute'))
    b.check('sent off', mutes(b) == ['off'], b.q.sets())
    time.sleep(0.3)
    b.q.log.clear()
    time.sleep(16)  # past the poll of power, volume and input
    b.check('the poll went on', [x for x in b.q.log if x[1:3] == ('get', V)], b.q.log)
    b.check('without mute', not gets(b, MUTE), gets(b))
    b.q.set(P, 'off')
    b.check('not told in standby', wait_for(lambda: b.last()['power'] == 'off', 3) and 'muted' not in b.last(), b.last())
    b.end()


def mute_meanwhile(name):
    """somebody else mutes around the read: it goes from the newest state, or gives up without a set"""
    b = Bench(name)

    def after(c, r):
        b.q.s[MUTE] = 'on'
        b.q.tx(c, r, note(MUTE, 'on'))

    def before(c, r):
        b.q.s[MUTE] = 'on'
        b.q.tx(c, note(MUTE, 'on'), r)
    for what, hook in (('right after the read', after), ('during the read', before)):
        b.q.set(MUTE, 'off')
        time.sleep(0.5)
        b.q.log.clear()
        b.q.hook[MUTE] = hook
        b.ok('muted ' + what, b.send('Mute'))
        b.check('it is unmuted, one set', mutes(b) == ['off'] and b.q.s[MUTE] == 'off', b.q.log)
    time.sleep(0.5)
    b.q.log.clear()
    go = [True]

    def always(c, r):
        if go[0]:
            b.q.hook[MUTE] = always
        b.q.tx(c, note(MUTE, 'on'), r)
    b.q.hook[MUTE] = always
    b.fails('contradicted each time', b.send('Mute'), 'the setting keeps changing')
    b.check('nothing sent', not mutes(b), b.q.sets())
    go[0] = False
    b.q.hook.pop(MUTE, None)
    b.ok('when it is quiet', b.send('Mute'))
    b.check('one set', mutes(b) == ['on'], b.q.sets())
    b.end()


def mute_presses(name):
    """a held key toggles once; each separate press once, in turn"""
    b = Bench(name)
    b.send('Mute', 'press', rid=False)
    for a in ['repeat'] * 6 + ['release']:
        time.sleep(0.05)
        b.send('Mute', a, rid=False)
    time.sleep(0.5)
    b.check('held: once', mutes(b) == ['on'], b.q.sets())
    b.q.log.clear()
    ids = [b.send('Mute') for _ in range(5)]
    for i in ids:
        b.ok('each press', i)
    b.check('one set for each, in turn', mutes(b) == ['off', 'on', 'off', 'on', 'off'] and b.q.s[MUTE] == 'off', b.q.sets())
    b.check('a read before each', fresh_steps(b, MUTE), b.q.log)
    ids = [b.send(c) for c in ('VolumeUp', 'Mute', 'VolumeUp', 'BassUp')]
    for i in ids:
        b.ok('among others', i)
    b.check('each did its own', (b.q.s[V], b.q.s[MUTE], b.q.s[BASS]) == (30, 'on', 6), b.q.s)
    b.end()


def mute_power(name):
    """refused in standby, cancelled by PowerOff, not kept for the next start, and done behind a PowerOn"""
    b = Bench(name, power='off')
    b.fails('in standby', b.send('Mute'), STANDBY)
    b.check('nothing asked or sent', not gets(b, MUTE) and not b.q.sets(), b.q.log)
    on, i = b.send('PowerOn'), b.send('Mute')
    b.ok('PowerOn', on)
    b.ok('Mute behind it', i)
    b.check('once, after the start', mutes(b) == ['on'] and b.q.sets(MUTE)[0][0] - b.q.on_at >= 1.0, b.q.sets())
    time.sleep(0.5)
    b.q.fault[MUTE] = {'get': 'lost'}
    b.q.log.clear()
    i = b.send('Mute')
    wait_for(lambda: gets(b, MUTE))
    off = b.send('PowerOff')
    b.fails('cancelled', i, 'cancelled by PowerOff')
    late = b.send('Mute')
    b.ok('PowerOff', off)
    b.fails('behind PowerOff', late, STANDBY)
    b.q.fault.clear()
    b.q.start()
    wait_for(lambda: b.q.s[P] == 'on')
    time.sleep(1.8)
    b.check('nothing sent, also not after the next start', not mutes(b) and b.q.s[MUTE] == 'on', b.q.sets())
    # turned off with the remote between the read and the set
    b.q.log.clear()
    b.q.hook[MUTE] = lambda c, r: (b.q.set(P, 'off'), b.q.tx(c, r))
    b.fails('off after the read', b.send('Mute'), STANDBY)
    b.check('nothing sent', not mutes(b), b.q.sets())
    b.end()  # the PowerOn is no longer in the log


def mute_connection(name):
    """a lost connection: it fails or only looks, and is never sent twice"""
    b = Bench(name)
    b.q.fault[MUTE] = {'get': 'lost'}
    i = b.send('Mute')
    wait_for(lambda: gets(b, MUTE))
    b.q.fault.clear()
    b.q.drop()
    b.fails('lost before the set', i, 'connection lost')
    b.check('nothing sent', not mutes(b), b.q.sets())
    b.ok('the next connects again', b.send('Mute'))
    b.check('on, sent once', mutes(b) == ['on'] and b.q.s[MUTE] == 'on', b.q.sets())
    b.q.fault[MUTE] = {'set': 'done, lost'}
    b.q.log.clear()
    i = b.send('Mute')
    wait_for(lambda: mutes(b))
    time.sleep(0.05)
    b.q.fault.clear()
    b.q.drop()
    b.fails('lost after the set', i, 'connection lost')
    b.check('connected again, the state is read', wait_for(lambda: b.last().get('muted') is False, 8), b.last())
    b.check('not sent again', mutes(b) == ['off'] and b.q.s[MUTE] == 'off', b.q.sets())
    b.end()
    # behind a PowerOn it goes on over the new connection: carried out, or never arrived
    for fault, good, state in (('done, lost', True, 'on'), ('lost', False, 'off')):
        b = Bench(name, power='off')
        b.q.fault[MUTE] = {'set': fault}
        on, i = b.send('PowerOn'), b.send('Mute')
        b.ok('PowerOn', on)
        b.check('it was sent', wait_for(lambda: mutes(b), 5))
        time.sleep(0.05)
        b.q.fault.clear()
        b.q.drop()
        r = b.reply(i, 10)
        b.check('the result is what is there: ' + state, r[1] is good, r)
        b.check('one set', mutes(b) == ['on'] and b.q.s[MUTE] == state, b.q.sets())
        b.end(power_on=1)


def volumes(b):
    return [x[3] for x in b.q.sets(V)]


def volume_set(name):
    """Volume: power read, one set, read back, for low, middle and highest values"""
    b = Bench(name)
    for n in (0, 1, 7, 50, 99, 100, 28, 28):
        b.q.log.clear()
        b.q.raw.clear()
        b.ok('Volume %d' % n, b.send('Volume', value=n))
        sent = [x for x in b.q.raw if '"set"' in x]
        b.check('the exact line, once', len(sent) == 1 and sent[0] == '{"id":%d,"type":"set","feature":"main.volumestep","value":%d}' % (
            json.loads(sent[0])['id'], n), sent)
        b.check('power, set, read back', [x[1:3] for x in b.q.log][:3] == [('get', P), ('set', V), ('get', V)], b.q.log)
        b.check('the Quad has it', b.q.s[V] == n, b.q.s)
        b.check('the Hub is told', wait_for(lambda: b.last().get('volume') == n / 100, 3), b.last())
    b.q.log.clear()
    for a in ('press', 'repeat', 'repeat', 'release'):
        b.send('Volume', a, value=33, rid=False)
    b.check('a held key', wait_for(lambda: b.q.s[V] == 33))
    time.sleep(0.3)
    b.check('one set for it', volumes(b) == [33], b.q.sets())
    b.check('nothing else changed', {x[2] for x in b.q.sets()} == {V}, b.q.sets())
    b.end()


def volume_invalid(name):
    """no whole number from 0 to 100: refused, and nothing is sent. No number at all is not 0"""
    b = Bench(name)
    for v in (-1, 101, 1000, 2 ** 31, 2 ** 32 + 20, 10 ** 25, -10 ** 25, 20.5, '', 'loud', '20x', None, True, [20], {}):
        b.fails('Volume %r' % (v,), b.send('Volume', value=v), 'out of range')
    b.n += 1
    b.p.send('Volume', id='r%d' % b.n, device_id='7', device_name='Quad', config=b.cfg)
    b.fails('without a value', 'r%d' % b.n, 'out of range')
    b.check('nothing sent, still 28', not b.q.sets() and b.q.s[V] == 28, b.q.sets())
    b.ok('and works after them', b.send('Volume', value=30))
    b.check('30, one set', volumes(b) == [30] and b.q.s[V] == 30, b.q.sets())
    b.end()


def volume_faults(name):
    """each kind of answer to the set: sent once, and the volume that is read back is the result"""
    b = Bench(name)
    for fault, reason in (('ignored', 'volume did not change'), ('ERR', 'refused the command'), ('lost', 'volume did not change')):
        b.q.vol_fault = fault
        b.q.log.clear()
        b.fails('set: ' + fault, b.send('Volume', value=60), reason)
        b.check('sent once, still 28', volumes(b) == [60] and b.q.s[V] == 28, b.q.sets())
    b.q.vol_fault = 'done, lost'
    b.q.log.clear()
    b.ok('set: done, lost', b.send('Volume', value=61))
    b.check('sent once, 61', volumes(b) == [61] and b.q.s[V] == 61, b.q.sets())
    b.q.vol_fault = None
    b.q.log.clear()
    b.q.err_reads = 1
    b.fails('the power cannot be read', b.send('Volume', value=62), 'refused the status request')
    b.check('nothing sent', not b.q.sets() and b.q.s[V] == 61, b.q.sets())
    b.ok('the next works', b.send('Volume', value=62))
    b.check('62', volumes(b) == [62] and b.q.s[V] == 62, b.q.sets())
    b.end()


def volume_connection(name):
    """a lost connection: it fails, is not sent again, and the next one works"""
    b = Bench(name)
    for fault, state in (('lost', 28), ('done, lost', 40)):
        b.q.vol_fault = fault
        b.q.log.clear()
        i = b.send('Volume', value=40)
        b.check('it was sent', wait_for(lambda: volumes(b), 5))
        time.sleep(0.05)
        b.q.vol_fault = None
        b.q.drop()
        b.fails('set %s, connection lost' % fault, i, 'connection lost')
        b.check('connected again, the state is read', wait_for(lambda: b.last().get('available') and b.last().get('volume') == state / 100, 8), b.last())
        b.check('not sent again', volumes(b) == [40] and b.q.s[V] == state, b.q.sets())
    b.q.log.clear()
    b.ok('the next works', b.send('Volume', value=41))
    b.check('41, one set', volumes(b) == [41] and b.q.s[V] == 41, b.q.sets())
    b.q.drop()
    b.ok('right after a lost connection', b.send('Volume', value=42))
    b.check('42', b.q.s[V] == 42 and volumes(b) == [41, 42], b.q.sets())
    b.end()


def volume_power(name):
    """refused in standby, after the start behind a PowerOn, cancelled by PowerOff, not kept for the next start"""
    b = Bench(name, power='off')
    b.fails('in standby', b.send('Volume', value=50), STANDBY)
    b.check('nothing sent', not b.q.sets(), b.q.sets())
    on, i, j = b.send('PowerOn'), b.send('Volume', value=50), b.send('InputTV')
    b.ok('PowerOn', on)
    b.ok('Volume behind it', i)
    b.ok('and the input behind that', j)
    b.check('once, after the start', volumes(b) == [50] and b.q.sets(V)[0][0] - b.q.on_at >= 1.0 and b.q.s[V] == 50, b.q.sets())
    b.check('in order', [x[2] for x in b.q.sets()][:3] == [P, V, I], b.q.sets())
    off = b.send('PowerOff')
    late = b.send('Volume', value=70)
    b.ok('PowerOff', off)
    b.fails('behind PowerOff', late, STANDBY)
    on, i = b.send('PowerOn'), b.send('Volume', value=80)
    time.sleep(0.2)
    off = b.send('PowerOff')
    b.fails('cancelled', i, 'cancelled by PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    b.q.start()
    wait_for(lambda: b.q.s[P] == 'on')
    time.sleep(1.8)
    b.check('neither sent, also not after the next start', volumes(b) == [50] and b.q.s[V] == 50, b.q.sets())
    b.end(power_on=2)


def volume_order(name):
    """with VolumeUp, VolumeDown and Mute: each in turn, a step from the volume that was just set"""
    b = Bench(name)
    ids = [b.send('VolumeUp'), b.send('Volume', value=50), b.send('VolumeDown'), b.send('Volume', value=100), b.send('VolumeUp'),
           b.send('Volume', value=0), b.send('VolumeDown'), b.send('Mute')]
    for i in ids:
        b.ok('each', i)
    b.check('each once, in turn', volumes(b) == [29, 50, 49, 100, 100, 0, 0], b.q.sets())
    b.check('0, and muted once', b.q.s[V] == 0 and mutes(b) == ['on'], b.q.s)
    b.q.log.clear()
    i = b.send('Volume', value=40)
    b.send('VolumeUp', 'press')
    for _ in range(4):
        time.sleep(0.1)
        b.send('VolumeUp', 'repeat', rid=False)
    b.send('VolumeUp', 'release', rid=False)
    b.ok('Volume before a held key', i)
    time.sleep(0.5)
    b.check('the held key goes on from it', b.q.s[V] == 45 and volumes(b)[0] == 40, b.q.sets())
    b.end()


VOLUME = [volume_set, volume_invalid, volume_faults, volume_connection, volume_power, volume_order]
POWER_ON = [on_already, on_unnoticed, on_unnoticed_err, on_starting, on_starting_err, on_starting_drop, on_no_more,
            on_already_err, on_already_lost, on_already_dead, on_no_more_dead, refused_unread_err, refused_unread_lost,
            refused_unread_then_off, on_starting_slow, after_off_1s, after_off_3s, after_off_nak, after_off_8s, after_off_drop,
            after_off_dead, after_off_lost_ack, after_off_lost, after_off_lost_third,
            after_off_lost_third_drop, after_off_lost_first, after_off_off, after_off_off_starting,
            after_off_lost_off, after_off_toggles, failed_then_on, on_at_limit, err_at_limit, lost_at_limit,
            refused_lost_off, lost_refused_off, refused_ack_off, refused_read_late, refused_on_notified, refused_off_behind_read,
            lost_off_on_notified]
SETTING = [mute_toggle, mute_unknown, mute_faults, mute_notified, mute_meanwhile, mute_presses, mute_power, mute_connection,
           cycle_all, cycle_remote, note_late, note_start, conflict_bound, off_at_read, lost_step, eaten_next, level_steps, level_unknown, level_notifications, level_missed, level_together,
           level_notified_meanwhile, level_faults, level_held, level_connection, subwoofer, switches, switch_notifications, manifest, settings_read, settings_standby, settings_silent, setting_results, setting_gives_way, setting_queue, setting_connection]
ALL = [standby, standby_unnoticed, standby_after_ack, queued, queued_tv, queued_from_tv, queued_slow_start, queued_latest,
       never_on, power_on_refused, sony_remote, retry, retry_after_start, lost_answers, framing, volume, power_off,
       reconnect, unreachable, reports, slow_start] + NEW + V011 + V012 + V012B + POWER_ON + VOLUME + SETTING


def run(fn):
    try:
        fn(fn.__name__)
    except Exception:  # a scenario that breaks is a failure, not a silence
        err = traceback.format_exc()
        for b in benches.get(fn.__name__, []):
            try:
                b.cleanup()
            except Exception:
                err += traceback.format_exc()
        return fn.__name__, err
    return fn.__name__, None


def report_failure(name, err):
    """What run_host_tests.sh shows of a failed run: <work>/plugin.log, here with the failed scenarios only"""
    with open(os.path.join(WORK, 'plugin.log'), 'a') as f:
        f.write('=== %s\n' % name)
        for b in benches.get(name, []):
            f.write(''.join(ln + '\n' for ln in b.lines if ln.startswith('  FAIL')))
            f.write('--- its plugin log, the end\n%s\n' % b.log[-3000:])
        f.write(err or '')


benches = {}
_init = Bench.__init__


def _tracked(self, name, *a, **k):
    benches.setdefault(name, []).append(self)
    _init(self, name, *a, **k)


Bench.__init__ = _tracked
if __name__ == '__main__':
    os.makedirs(WORK, exist_ok=True)
    with open(os.path.join(WORK, 'plugin.log'), 'w') as f:
        f.write('test did not finish\n')  # taken out at the end
    todo = [f for f in ALL if not ONLY or f.__name__ in ONLY]
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(len(todo)) as pool:
        for name, err in pool.map(run, todo):
            if err or any(b.bad for b in benches.get(name, [])):
                report_failure(name, err)
            for b in benches.get(name, []):
                print('\n'.join(b.lines))
                bad += b.bad
            if err:
                print('  FAIL %s: %s' % (name, err.strip().splitlines()[-1]))
                bad += 1
    log = os.path.join(WORK, 'plugin.log')
    with open(log) as f:
        text = f.read().replace('test did not finish\n', '', 1)
    with open(log, 'w') as f:
        f.write(text or 'no failures\n')
    print('[+] all passed' if not bad else '[!] %d failed' % bad)
    sys.exit(1 if bad else 0)
