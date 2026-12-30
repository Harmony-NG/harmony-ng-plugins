"""The Hub's device list for the host tests of apple-tv, and pairings that need no PIN."""
import http.server
import json
import os
import secrets
import threading
import time

from fake_apple_tv import ed_pubkey

CLIENT = '11111111-2222-3333-4444-555555555555'


class HubList(http.server.BaseHTTPRequestHandler):
    """GET /api/inventory"""
    devices, mode, reads, wait = [], 'ok', 0, 0.0

    def log_message(self, *a):
        pass

    def do_GET(self):
        cls = HubList
        cls.reads += 1
        body = json.dumps({'devices': cls.devices}, indent=1).encode()
        mode = cls.mode
        time.sleep(cls.wait)
        if mode == 'close':
            return
        try:
            self.send_response(500 if mode == 'error' else 200)
            self.end_headers()
            if mode == 'half':
                body = body[:len(body) // 2]
            self.wfile.write(body)
        except OSError:
            pass


def dev(id, host='127.0.0.1', source='plugin', plugin='apple-tv', **more):
    d = {'id': str(id), 'name': 'TV "%s" [x]' % id, 'type': 'Plugin', 'plugin': plugin, 'config': {'host': host, 'port': 0},
         'commands': [{'name': 'PowerOn', 'keyCode': 'PLUGIN:apple-tv:PowerOn'}, {'name': 'Up', 'plugin': 'other', 'id': '99'}]}
    if source:
        d['stateSource'] = source
    if host is None:
        d['config'] = {}
    d.update(more)
    return d


def serve_list():
    http.server.ThreadingHTTPServer.allow_reuse_address = True
    api = http.server.ThreadingHTTPServer(('127.0.0.1', 18089), HubList)
    threading.Thread(target=api.serve_forever, daemon=True).start()


def pair(work, tv, *hosts):
    """The plugin has a pairing with this Apple TV, under each of these hosts"""
    sk = secrets.token_bytes(32)
    tv.paired_clients[CLIENT.encode()] = ed_pubkey(sk)
    os.makedirs(os.path.join(work, 'data'), exist_ok=True)
    for host in hosts:
        with open(os.path.join(work, 'data', 'cred-' + host), 'w') as f:
            json.dump({'client_id': CLIENT, 'client_ltsk': sk.hex(), 'client_ltpk': ed_pubkey(sk).hex(),
                       'atv_id': tv.atv_id.decode(), 'atv_ltpk': tv.pk.hex()}, f, separators=(',', ':'))
