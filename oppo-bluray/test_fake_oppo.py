#!/usr/bin/env python3
"""Host test of oppo-bluray against a fake OPPO/Magnetar TCP control server.
Usage: test_fake_oppo.py <binary> <work dir>"""
import os, queue, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]


class FakeOppoServer:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.listen(5)
        self.port = self.sock.getsockname()[1]
        self.commands = queue.Queue()
        self.connections = 0
        self.drop_next = False
        self._stop = threading.Event()
        self._clients = []
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while not self._stop.is_set():
            try:
                self.sock.settimeout(0.2)
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            self.connections += 1
            if self.drop_next:
                self.drop_next = False
                conn.close()
                continue
            self._clients.append(conn)
            threading.Thread(target=self._client_loop, args=(conn,), daemon=True).start()

    def _client_loop(self, conn):
        buf = b''
        conn.settimeout(0.2)
        while not self._stop.is_set():
            try:
                data = conn.recv(1024)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            buf += data
            while b'\r' in buf:
                line, buf = buf.split(b'\r', 1)
                cmd = line.decode('ascii', errors='replace').strip()
                if not cmd:
                    continue
                self.commands.put(cmd)
                try:
                    if cmd == '#PON':
                        conn.sendall(b'@PON OK\r@UPW ON\r')
                    elif cmd == '#PLA':
                        conn.sendall(b'@PLA OK\r@UPL PLAY\r')
                    elif cmd == '#QPW':
                        conn.sendall(b'@QPW OK ON\r')
                    else:
                        conn.sendall(f'@{cmd[1:]} OK\r'.encode('ascii'))
                except OSError:
                    return

    def drop_clients(self):
        for c in list(self._clients):
            try:
                c.close()
            except OSError:
                pass
        self._clients.clear()

    def next_cmd(self, timeout=2.0):
        try:
            return self.commands.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self):
        self._stop.set()
        self.drop_clients()
        try:
            self.sock.close()
        except OSError:
            pass


srv = FakeOppoServer()
p = Plugin(BIN, WORK, 'oppo-bluray')
cfg = {'host': '127.0.0.1', 'port': srv.port}
try:
    p.send('PowerOn', config=cfg)
    check('first tap PowerOn -> #PON immediately', srv.next_cmd(2.0) == '#PON')
    check('single TCP connection opened', srv.connections == 1)

    for a in ('press', 'repeat', 'release'):
        p.send('Play', a, config=cfg)
    check('held Play -> #PLA once on same TCP connection',
          srv.next_cmd(1.5) == '#PLA' and srv.next_cmd(0.4) is None and srv.connections == 1)

    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('VolumeUp', a, config=cfg)
    check('held VolumeUp -> #VUP on press and repeats',
          [srv.next_cmd(1.0) for _ in range(3)] == ['#VUP'] * 3 and srv.connections == 1)

    srv.drop_clients()
    time.sleep(0.25)
    p.send('Pause', config=cfg)
    check('transparent reconnect after socket drop -> #PAU',
          srv.next_cmd(2.0) == '#PAU' and srv.connections >= 2)
finally:
    rc = p.stop()
    srv.close()

check('stops on SIGTERM', rc == 0)
print('oppo-bluray: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
