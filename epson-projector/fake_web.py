"""A fake Epson Web Control: json_query and directsend, Digest authentication for EPSONWEB."""
import hashlib, queue, socket, threading, time

from fake_epson import OFF, ON, COOL, WARM


class FakeWeb:
    REALM = 'Web Control'

    def __init__(self, password=None, qop=True, port=0, warm_s=0.6, cool_s=1.2):
        self.password, self.qop = password, qop
        self.warm_s, self.cool_s = warm_s, cool_s
        self.chunk = False        # the answer arrives a few bytes at a time
        self.garbage = False      # a body far larger than any buffer
        self.expire = False       # the next authenticated request gets a 401 with a new nonce
        self.refuse_directsend = False  # a command that sets something gets status 200 and a "403 Forbidden" page
        self.drop_n = 0           # the next n authenticated requests are closed without an answer
        self.power, self.source, self.mute, self.cmode = OFF, '30', 'OFF', '07'
        self.nonce = '0118db:0001cafe'
        self.nonce_n = 1
        self.requests = []        # (path, status)
        self.log = queue.Queue()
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

    def _auth_ok(self, path, header):
        if self.password is None:
            return True
        if not header or not header.startswith('Digest '):
            return False
        p = dict(x.strip().split('=', 1) for x in header[7:].split(', '))
        p = {k: v.strip('"') for k, v in p.items()}
        if p.get('username') != 'EPSONWEB' or p.get('nonce') != self.nonce or p.get('uri') != path:
            return False
        ha1 = hashlib.md5(('EPSONWEB:%s:%s' % (self.REALM, self.password)).encode()).hexdigest()
        ha2 = hashlib.md5(('GET:' + path).encode()).hexdigest()
        if self.qop:
            want = hashlib.md5(('%s:%s:%s:%s:auth:%s' % (ha1, self.nonce, p.get('nc'), p.get('cnonce'), ha2)).encode()).hexdigest()
        else:
            want = hashlib.md5(('%s:%s:%s' % (ha1, self.nonce, ha2)).encode()).hexdigest()
        return p.get('response') == want

    def _send(self, c, data):
        if not self.chunk:
            c.sendall(data)
            return
        for i in range(0, len(data), 3):
            c.sendall(data[i:i + 3])
            time.sleep(0.005)

    def _serve(self, c):
        try:
            data = b''
            while b'\r\n\r\n' not in data:
                d = c.recv(2048)
                if not d:
                    return
                data += d
            head = data.decode('latin1').split('\r\n')
            path = head[0].split(' ')[1]
            auth = next((h.split(': ', 1)[1] for h in head if h.lower().startswith('authorization:')), None)
            with self.lock:
                if self.expire and auth:
                    self.expire = False
                    self.nonce_n += 1
                    self.nonce = '0118db:%04dcafe' % self.nonce_n
                    ok = False
                else:
                    ok = self._auth_ok(path, auth)
                if not ok:
                    q = ', qop="auth"' if self.qop else ''
                    ch = 'Digest realm="%s", nonce="%s"%s, algorithm=MD5, opaque="op"' % (self.REALM, self.nonce, q)
                    self.requests.append((path, 401))
                    c.sendall(('HTTP/1.0 401 Unauthorized\r\nWWW-Authenticate: %s\r\nContent-Length: 0\r\n\r\n' % ch).encode())
                    return
                if not any(h.lower().startswith('referer: http://') and h.endswith('/cgi-bin/webconf') for h in head):
                    self.requests.append((path, 403))
                    page = b'<html><head><title>403 Forbidden</title></head><body>Could not get return location.</body></html>'
                    c.sendall(b'HTTP/1.0 200 OK\r\nContent-Length: ' + str(len(page)).encode() + b'\r\n\r\n' + page)
                    return
                if self.drop_n > 0:
                    self.drop_n -= 1
                    self.requests.append((path, 0))
                    return
                self._settle()
                if self.refuse_directsend and path.startswith('/cgi-bin/directsend?'):
                    self.requests.append((path, 403))
                    page = b'<html><head><title>403 Forbidden</title></head><body>Forbidden</body></html>'
                    c.sendall(b'HTTP/1.0 200 OK\r\nContent-Length: ' + str(len(page)).encode() + b'\r\n\r\n' + page)
                    return
                self.requests.append((path, 200))
                body = self._handle(path)
            if self.garbage:
                body = b'x' * 20000
            self._send(c, b'HTTP/1.0 200 OK\r\nContent-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body)
        except OSError:
            pass
        finally:
            c.close()

    def _handle(self, path):
        if path.startswith('/cgi-bin/json_query?jsoncallback='):
            key = path.split('=', 1)[1].replace('%3F', '')
            val = {'PWR': '0%d' % {OFF: 0, ON: 1, WARM: 2, COOL: 3}[self.power], 'SOURCE': self.source,
                   'MUTE': self.mute, 'CMODE': self.cmode, 'LAMP': '1234'}.get(key)
            if key in ('SOURCE', 'MUTE', 'CMODE') and self.power not in (ON, WARM):
                val = None
            if val is None:
                return b'{"projector":{"feature":{"reply":"ERR"}}}'
            return (b'{\r\n"projector": {\r\n"feature": {\r\n"name": "esc/vp21",\r\n"query": "' + key.encode() + b'?",\r\n"reply": "' +
                    val.encode() + b'",\r\n"error": false\r\n}\r\n}\r\n}\r\n')
        if path.startswith('/cgi-bin/directsend?'):
            cmd = path.split('?', 1)[1]
            self.log.put(cmd)
            key, _, arg = cmd.partition('=')
            if key == 'PWR':
                if arg == 'ON' and self.power == OFF:
                    self.power, self.t_end = WARM, time.monotonic() + self.warm_s
                elif arg == 'OFF' and self.power == ON:
                    self.power, self.t_end = COOL, time.monotonic() + self.cool_s
            elif self.power == ON and key == 'SOURCE':
                self.source = arg
            elif self.power == ON and key == 'MUTE':
                self.mute = arg
            elif self.power == ON and key == 'CMODE':
                self.cmode = arg
            return b'{}'
        return b''

    def commands(self, wait=1.0):
        try:
            return self.log.get(timeout=wait)
        except queue.Empty:
            return None

    def drain(self):
        while self.commands(0.05):
            pass
