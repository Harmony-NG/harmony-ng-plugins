#!/usr/bin/env python3
"""Host test of the template: a fake device (HTTP on 127.0.0.1:18081) and the Hub's datagrams.
Copy it with the template; scripts/fake_ws.py has the Plugin helper and a fake WebSocket TV.
Usage: test_my_plugin.py <binary> <work dir>"""
import http.server, json, os, queue, socket, sys, threading
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
keys = queue.Queue()


class Device(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        keys.put(self.path)
        self.send_response(200)
        self.send_header('Content-Length', '0')
        self.end_headers()

    do_GET = do_POST

    def log_message(self, *a):
        pass


def key(timeout=1.0):
    try:
        return keys.get(timeout=timeout)
    except queue.Empty:
        return None


srv = http.server.ThreadingHTTPServer(('127.0.0.1', 18081), Device)
threading.Thread(target=srv.serve_forever, daemon=True).start()
p = Plugin(BIN, WORK, 'my-plugin', {'HARMONY_EVENTS': 'config_changed,command_sent:all'})
cfg = {'host': '127.0.0.1', 'port': 18081}
try:
    p.send('Home', config=cfg)
    check('tap Home -> POST /key/Home', key() == '/key/Home')
    for a in ('press', 'repeat', 'release'):
        p.send('Home', a, config=cfg)
    check('held Home -> once', key() == '/key/Home' and key(0.4) is None)
    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('VolumeUp', a, config=cfg)
    check('held VolumeUp -> on press and each repeat', [key() for _ in range(3)] == ['/key/VolumeUp'] * 3)
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', port=18081)
    st = p.status()
    check('pairing: device found', st and st['ok'] and st['stage'] == 'done')
    key()  # the pairing's GET /

    def event(name, data):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(json.dumps({'event': name, 'data': data}, separators=(',', ':')).encode(), p.sock)
        s.close()

    sent = {'device': '3', 'command': 'Home', 'transport': 'ir', 'action': 'tap', 'config': cfg}
    event('command_sent', dict(sent))
    check('event: the command in it is not run', key(1.0) is None)
    event('command_sent', dict(sent, command='PowerOn', power='on'))
    check('event: switched on by infrared -> the device is asked once, until it answers',
          key(2.0) == '/' and key(1.2) is None)
    event('x' * 40, {'command': 'Home', 'pad': 'x' * 3900})
    p.send('Home', config=dict(cfg, note={'event': 'x'}))
    check('a command with "event" further inside is a command', key() == '/key/Home' and key(0.4) is None)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
check('HARMONY_EVENTS is read', not p.logged('sends no events'))
print('template: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
