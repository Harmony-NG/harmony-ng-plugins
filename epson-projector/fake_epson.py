"""A fake Epson projector for the host tests: PJLink class 2 on a loopback port."""
import hashlib, os, queue, socket, threading, time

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
        self.strict_warm = False  # an input is refused (ERR3) while the projector warms up
        self.odd_set = False      # a command that sets something is answered with a word PJLink does not have
        self.set_delay = 0.0      # seconds before a command that sets something is answered
        self.delay = 0.0          # seconds before anything is answered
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
            time.sleep(self.delay)
            if self.set_delay and not line.endswith('?'):
                time.sleep(self.set_delay)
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
                if self.odd_set:
                    return head + 'WHAT'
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
                if self.power not in (ON, WARM) or (self.strict_warm and self.power == WARM):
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
    """A fake ESC/VP.net projector: the hello, then ESC/VP21 verbs ended by CR, answers ended by ':'.

    The hello and the status codes are from the ESC/VP.net specification, section 5
    (https://support.atlona.com/hc/en-us/article_attachments/360074216753): a 16-byte header (the 10 characters ESC/VP.net, version 0x10,
    type 0x03 connect, sequence 0, status, number of headers), then per header 18 bytes (identifier 1 = password, attribute 1 = plain
    text, 16 bytes). Status 0x20 ok, 0x41 password needed, 0x43 wrong password, 0x45 request not allowed, 0x53 busy.
    A command that takes time (delay['PWR ON'] = seconds) is answered with its ':' only when the time has passed: the guide's
    section 4.2 (https://www.epson.co.nz/d/pub/epson/techtips/escvp21%20command%20guide.pdf) gives up to 40 s for PWR ON,
    10 s for PWR OFF, 5 s for SOURCE and 3 s for the others.
    """

    def __init__(self, password=None, mode='ok', port=0, warm_s=0.6, cool_s=1.2):
        self.password = password
        self.mode = mode          # ok, standby (hello status 0x45), idle_drop (closes after each answer)
        self.stale = False        # a stray answer follows every answer
        self.chunk = bool(os.environ.get('EP_ESC_CHUNK'))  # every reply goes out byte by byte, its ':' 50 ms after the rest
        self.sources = {'30', 'A0', '10', '80'}
        self.refuse_set = False   # PWR ON is answered with ERR
        self.delay = {}           # a command line -> seconds before its answer
        self.hellos = []          # the bytes of every hello received
        self.overlap = 0          # commands that came while another was not answered yet
        self.warm_s, self.cool_s = warm_s, cool_s
        self.power, self.source, self.mute = OFF, '30', 'OFF'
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
        try:
            self.srv.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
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

    @staticmethod
    def _read(c, n):
        data = b''
        while len(data) < n:
            d = c.recv(n - len(data))
            if not d:
                return None
            data += d
        return data

    @staticmethod
    def _password_of(headers):
        for i in range(0, len(headers) - 17, 18):
            if headers[i] == 1 and headers[i + 1] == 1:
                return headers[i + 2:i + 18].rstrip(b'\0')
        return None

    def _serve(self, c):
        with self.lock:
            self.connections += 1
        try:
            hello = self._read(c, 16)
            if hello is None:
                return
            headers = self._read(c, 18 * hello[15]) if len(hello) == 16 and hello[15] else b''
            if headers is None:
                return
            self.hellos.append(hello + headers)
            status = 0x20
            if self.mode == 'standby':
                status = 0x45
            elif self.mode == 'busy':
                status = 0x53
            elif self.password is not None:
                given = self._password_of(headers)
                status = 0x41 if given is None else 0x20 if given == self.password.encode() else 0x43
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
                    text = line.decode('latin1')
                    answer = self._answer(text)
                    if self.delay.get(text):
                        busy = time.monotonic() + self.delay[text]
                        while time.monotonic() < busy:
                            c.settimeout(0.05)
                            try:
                                more = c.recv(256)
                            except socket.timeout:
                                continue
                            if not more:
                                return
                            self.overlap += 1
                        c.settimeout(None)
                    self._send(c, answer, True)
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

    def _send(self, c, data, reply=False):
        """A reply as it leaves the projector. In chunk mode every byte is a packet of its own, the ':' of a reply follows the rest after
        50 ms, and a set (which has only the ':') is led by a CR: the guide gives a CR before the ':' of an answer."""
        if not self.chunk:
            c.sendall(data)
            return
        head, colon = (data[:-1], b':') if reply and data.endswith(b':') else (data, b'')
        if reply and not head:
            head = b'\r'
        for i in range(len(head)):
            c.sendall(head[i:i + 1])
            time.sleep(0.003)
        if colon:
            time.sleep(0.05)
            c.sendall(colon)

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
            if key == 'SOURCE' and arg in self.sources:
                self.source = arg
                return b':'
            if key == 'MUTE' and arg in ('ON', 'OFF'):
                self.mute = arg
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
