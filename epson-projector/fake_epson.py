"""A fake Epson projector for the host tests: PJLink class 2 on a loopback port."""
import hashlib, queue, socket, threading, time

OFF, ON, COOL, WARM = 0, 1, 2, 3


class FakeProjector:
    def __init__(self, password=None, warm_s=0.6, cool_s=1.2, mode='ok'):
        self.password = password
        self.warm_s, self.cool_s = warm_s, cool_s
        self.mode = mode          # ok, erra, stall, drop, mute (no answer after the command)
        self.power, self.input, self.avmt = OFF, '32', '30'
        self.inf2 = 'EPSON QB1000B/QB1000W'
        self.valid_inputs = {'31', '32', '33', '11'}
        self.refuse = {}          # command name -> error digit, e.g. {'AVMT': '2'}
        self.refuse_set = {}      # the same, for a command that sets and not for a query
        self.log = queue.Queue()  # commands that change something
        self.all = []             # every command received
        self.connections = 0
        self.lock = threading.Lock()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.srv.listen(16)
        self.port = self.srv.getsockname()[1]
        self.down = False
        threading.Thread(target=self._accept, daemon=True).start()

    def close(self):
        self.down = True
        try:
            self.srv.close()
        except OSError:
            pass

    def _accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            if self.down:
                c.close()
                continue
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def _settle(self):
        now = time.monotonic()
        if self.power == WARM and now >= self.t_end:
            self.power = ON
        elif self.power == COOL and now >= self.t_end:
            self.power = OFF

    def _serve(self, c):
        with self.lock:
            self.connections += 1
        try:
            if self.mode == 'stall':
                time.sleep(30)
                return
            if self.mode == 'erra':
                c.sendall(b'PJLINK ERRA\r')
                return
            if self.mode == 'drop':
                c.sendall(b'PJLINK 0\r')
                return
            seed = b'498e4a67'
            c.sendall(b'PJLINK 1 ' + seed + b'\r' if self.password is not None else b'PJLINK 0\r')
            data = b''
            while b'\r' not in data:
                d = c.recv(256)
                if not d:
                    return
                data += d
            line = data.split(b'\r')[0].decode('latin1')
            if self.password is not None:
                want = hashlib.md5(seed + self.password.encode()).hexdigest()
                if not line.startswith(want):
                    c.sendall(b'PJLINK ERRA\r')
                    return
                line = line[32:]
            self.all.append(line)
            reply = self._answer(line)
            if self.mode == 'mute':
                return
            c.sendall(reply.encode() + b'\r')
        except OSError:
            pass
        finally:
            c.close()

    def _answer(self, line):
        cls, name, arg = line[1], line[2:6], line[7:]
        head = '%' + cls + name + '='
        with self.lock:
            self._settle()
            if name in self.refuse:
                return head + 'ERR' + self.refuse[name]
            query = arg == '?'
            if not query:
                self.log.put(line)
                if name in self.refuse_set:
                    return head + 'ERR' + self.refuse_set[name]
            if name == 'POWR':
                if query:
                    return head + str(self.power)
                if arg == '1':
                    if self.power in (COOL,):
                        return head + 'ERR3'
                    if self.power == OFF:
                        self.power, self.t_end = WARM, time.monotonic() + self.warm_s
                    return head + 'OK'
                if arg == '0':
                    if self.power == WARM:
                        return head + 'ERR3'
                    if self.power == ON:
                        self.power, self.t_end = COOL, time.monotonic() + self.cool_s
                    return head + 'OK'
                return head + 'ERR2'
            if name == 'INPT':
                if self.power not in (ON, WARM):
                    return head + 'ERR3'
                if query:
                    return head + self.input
                if arg not in self.valid_inputs:
                    return head + 'ERR2'
                self.input = arg
                return head + 'OK'
            if name == 'AVMT':
                if self.power != ON:
                    return head + 'ERR3'
                if query:
                    return head + self.avmt
                if arg not in ('30', '31', '11', '21'):
                    return head + 'ERR2'
                self.avmt = arg
                return head + 'OK'
            if name == 'INF2':
                return head + self.inf2
            return head + 'ERR1'

    def commands(self, wait=1.0):
        """The next command that changed something, None when none came"""
        try:
            return self.log.get(timeout=wait)
        except queue.Empty:
            return None

    def drain(self):
        while self.commands(0.05):
            pass


class FakeEsc:
    """A fake ESC/VP.net projector: the hello, then ESC/VP21 verbs ended by CR, answers ended by ':'."""

    def __init__(self, password=None, mode='ok', port=0, warm_s=0.6, cool_s=1.2):
        self.password = password
        self.mode = mode          # ok, standby (hello status 0x45), idle_drop (closes after each answer)
        self.stale = False        # a stray answer follows every answer
        self.refuse_set = False   # PWR ON is answered with ERR
        self.warm_s, self.cool_s = warm_s, cool_s
        self.power, self.source, self.mute, self.cmode = OFF, '30', 'OFF', '07'
        self.log = queue.Queue()
        self.all = []
        self.connections = 0
        self.lock = threading.Lock()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', port))
        self.srv.listen(16)
        self.port = self.srv.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def close(self):
        self.srv.close()

    def _accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def _settle(self):
        if self.power in (WARM, COOL) and time.monotonic() >= self.t_end:
            self.power = ON if self.power == WARM else OFF

    def _serve(self, c):
        with self.lock:
            self.connections += 1
        try:
            hello = b''
            while len(hello) < 16:
                d = c.recv(16 - len(hello))
                if not d:
                    return
                hello += d
            c.settimeout(0.3)
            try:
                hello += c.recv(64)
            except socket.timeout:
                pass
            c.settimeout(None)
            status = 0x20
            if self.mode == 'standby':
                status = 0x45
            elif self.password is not None:
                want = b' ' + hashlib.md5(self.password.encode()).hexdigest().encode()
                if hello[16:] != want:
                    status = 0x41
            c.sendall(b'ESC/VP.net\x10\x03\x00\x00' + bytes([status, 0]))
            if status != 0x20:
                return
            data = b''
            served = 0
            while True:
                d = c.recv(256)
                if not d:
                    return
                data += d
                while b'\r' in data:
                    line, data = data.split(b'\r', 1)
                    if self.mode == 'half' and served and not line.endswith(b'?'):
                        return
                    c.sendall(self._answer(line.decode('latin1')))
                    served += 1
                    if self.stale:
                        time.sleep(0.02)
                        c.sendall(b'SOURCE=A0\r:')
                    if self.mode == 'idle_drop':
                        return
        except OSError:
            pass
        finally:
            c.close()

    def _answer(self, line):
        with self.lock:
            self._settle()
            self.all.append(line)
            key, _, arg = line.partition(' ')
            if key.endswith('?'):
                k = key[:-1]
                if k == 'PWR':
                    return b'PWR=0%d\r:' % {OFF: 4, ON: 1, WARM: 2, COOL: 3}[self.power]
                if k == 'LAMP':
                    return b'LAMP=1234\r:'
                if self.power != ON and self.power != WARM:
                    return b'ERR\r:'
                if k == 'SOURCE':
                    return b'SOURCE=' + self.source.encode() + b'\r:'
                if k == 'MUTE':
                    return b'MUTE=' + self.mute.encode() + b'\r:'
                if k == 'CMODE':
                    return b'CMODE=' + self.cmode.encode() + b'\r:'
                return b'ERR\r:'
            self.log.put(line)
            if self.refuse_set and line == 'PWR ON':
                return b'ERR\r:'
            if key == 'PWR':
                if arg == 'ON':
                    if self.power == COOL:
                        return b'ERR\r:'
                    if self.power == OFF:
                        self.power, self.t_end = WARM, time.monotonic() + self.warm_s
                    return b':'
                if arg == 'OFF':
                    if self.power == WARM:
                        return b'ERR\r:'
                    if self.power == ON:
                        self.power, self.t_end = COOL, time.monotonic() + self.cool_s
                    return b':'
                return b'ERR\r:'
            if self.power != ON:
                return b'ERR\r:'
            if key == 'SOURCE' and arg in ('30', 'A0', '10'):
                self.source = arg
                return b':'
            if key == 'MUTE' and arg in ('ON', 'OFF'):
                self.mute = arg
                return b':'
            if key == 'CMODE':
                self.cmode = arg
                return b':'
            return b'ERR\r:'

    def commands(self, wait=1.0):
        try:
            return self.log.get(timeout=wait)
        except queue.Empty:
            return None

    def drain(self):
        while self.commands(0.05):
            pass
