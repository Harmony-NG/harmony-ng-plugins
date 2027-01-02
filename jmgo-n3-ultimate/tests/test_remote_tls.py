#!/usr/bin/env python3
"""Real plugin + isolated worker + loopback TLS projector (no hardware)."""
import contextlib
import hashlib
import json
import os
import pathlib
import queue
import socket
import ssl
import stat
import subprocess
import sys
import tempfile
import threading
import time

BIN, WORK, DAEMON = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3]
WORK.mkdir(parents=True, exist_ok=True)
subprocess.run([BIN, 'unit'], check=True)
subprocess.run([BIN, 'identity-storage'], check=True)
PLUGIN = 'jmgo-n3-ultimate'
HOST = '127.0.0.1'
STATUS = WORK / 'status'
LOG = WORK / 'daemon.log'


def wait_for(predicate, timeout=12):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = predicate()
        if result:
            return result
        time.sleep(.05)
    raise AssertionError('timed out waiting for condition')


def numbers(cert):
    modulus = subprocess.check_output(
        ['openssl', 'x509', '-in', str(cert), '-noout', '-modulus'],
        text=True).strip().split('=', 1)[1]
    return bytes.fromhex(modulus).lstrip(b'\0') + b'\x01\x00\x01'


def create_tv(name):
    cert, key = WORK / (name + '.pem'), WORK / (name + '.key')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048',
                    '-nodes', '-keyout', str(key), '-out', str(cert), '-days',
                    '2', '-subj', '/CN=fake-tv'], check=True, capture_output=True)
    return cert, key


def context(cert, key):
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    c.maximum_version = ssl.TLSVersion.TLSv1_2
    c.load_cert_chain(str(cert), str(key))
    c.load_verify_locations(str(WORK / 'client.pem'))
    c.verify_mode = ssl.CERT_REQUIRED
    return c


def frame(f):
    n = shift = 0
    while True:
        b = f.read(1)
        if not b:
            raise EOFError
        n |= (b[0] & 127) << shift
        if not b[0] & 128:
            break
        shift += 7
        assert shift <= 63
    return f.read(n)


def send(s, b):
    assert len(b) < 128
    s.sendall(bytes([len(b)]) + b)


def server(port, ctx, fn):
    ready, errors = threading.Event(), queue.Queue()

    def run():
        try:
            with socket.socket() as srv:
                srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                srv.bind((HOST, port))
                srv.listen()
                srv.settimeout(12)
                ready.set()
                c, _ = srv.accept()
                with c:
                    c.settimeout(8)
                    with ctx.wrap_socket(c, server_side=True) as tls, tls.makefile('rb') as f:
                        fn(tls, f)
        except BaseException as e:
            errors.put(e)
            ready.set()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    assert ready.wait(3)
    if not errors.empty():
        raise errors.get()

    def finish():
        t.join(18)
        assert not t.is_alive()
        if not errors.empty():
            raise errors.get()

    return finish


def run():
    with contextlib.ExitStack() as stack:
        temp = stack.enter_context(tempfile.TemporaryDirectory(prefix='jmgo-tls-'))
        native = stack.enter_context(socket.socket())
        hub_path = str(pathlib.Path(temp) / 'hub.sock')
        plugin_path = pathlib.Path(temp) / 'plugin.sock'
        pair_transport = os.environ.get('JMGO_TEST_SOCKETPAIR') == '1'
        env = {**os.environ, 'HARMONY_HUB_SOCKET': hub_path}
        pass_fds = ()
        if pair_transport:
            hub, inherited = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
            stack.enter_context(hub)
            stack.enter_context(inherited)
            client = hub
            env['JMGO_TEST_IPC_FD'] = str(inherited.fileno())
            pass_fds = (inherited.fileno(),)
        else:
            hub = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
            client = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
            hub.bind(hub_path)
        hub.settimeout(32)
        native.bind((HOST, 0))
        native.listen()
        native.settimeout(2)
        port = native.getsockname()[1]

        def datagram(**kwargs):
            data = json.dumps({'plugin_id': PLUGIN, **kwargs}, separators=(',', ':')).encode()
            if pair_transport:
                client.send(data)
            else:
                client.sendto(data, str(plugin_path))

        def command(name, ident):
            datagram(id=ident, device_id='7', action='tap', command=name,
                     config={'host': HOST, 'mac': '02:11:22:33:44:55', 'port': port})

        def pairing(action, **extra):
            STATUS.unlink(missing_ok=True)
            datagram(action=action, host=HOST, **extra)

        def status(stage):
            def read():
                if STATUS.exists():
                    obj = json.loads(STATUS.read_text())
                    if obj['stage'] == stage:
                        return obj
                    assert obj['stage'] != 'error', obj
                return None
            return wait_for(read)

        def failure(ident, reason):
            response = json.loads(hub.recv(4096))
            assert response['id'] == ident and response['ok'] is False, response
            assert reason.lower() in response['reason'].lower(), response

        # A regular file blocks creation of the data directory even under root.
        # Do not chmod a directory: root could still write it in CI.
        data_dir = WORK / 'data'
        data_dir.write_bytes(b'blocked')
        with LOG.open('w') as log:
            daemon = subprocess.Popen([DAEMON, str(plugin_path)], stdout=log,
                                      stderr=subprocess.STDOUT,
                                      env=env, pass_fds=pass_fds)
            if pair_transport:
                inherited.close()
            try:
                if not pair_transport:
                    wait_for(plugin_path.exists)
                wait_for(lambda: 'generating this Hub' in LOG.read_text())
                # Real native PowerOff while the test wrapper delays RSA generation.
                command('PowerOff', 'off')
                for expected in (b'', bytes.fromhex('0912070a0508db0f1001'),
                                 bytes.fromhex('0912070a0508db0f1000'),
                                 bytes.fromhex('0812060a0408141001'),
                                 bytes.fromhex('0812060a0408141000'),
                                 bytes.fromhex('0812060a0408171001'),
                                 bytes.fromhex('0812060a0408171000')):
                    conn, _ = native.accept()
                    with conn:
                        data = b''
                        while True:
                            chunk = conn.recv(64)
                            if not chunk:
                                break
                            data += chunk
                    assert data == expected, (data, expected)
                assert not (WORK / 'data/key.der').exists()
                wait_for(lambda: 'remote identity ready' in LOG.read_text(), 20)
                assert 'ready in memory; storage unavailable' in LOG.read_text()
                # Longer than the old 5-second restart interval: no second generation,
                # no idle write retry; native and TLS failure paths remain responsive.
                # Also outlast the 15s shutdown grace before the next PowerOff.
                time.sleep(16)
                assert LOG.read_text().count('generating this Hub') == 1
                assert LOG.read_text().count('cannot save the client key') == 1
                command('InputHdmi1', 'unsaved')
                failure('unsaved', 'identity not saved')
                pairing('start_pair')
                wait_for(lambda: STATUS.exists() and 'Cannot save client identity' in STATUS.read_text())
                assert json.loads(STATUS.read_text())['ok'] is False
                # PowerOff after an unsuccessful pairing must not destroy the key.
                command('PowerOff', 'off-unsaved')
                for expected in (b'', bytes.fromhex('0912070a0508db0f1001'),
                                 bytes.fromhex('0912070a0508db0f1000'),
                                 bytes.fromhex('0812060a0408141001'),
                                 bytes.fromhex('0812060a0408141000'),
                                 bytes.fromhex('0812060a0408171001'),
                                 bytes.fromhex('0812060a0408171000')):
                    conn, _ = native.accept()
                    with conn:
                        data = b''
                        while True:
                            chunk = conn.recv(64)
                            if not chunk:
                                break
                            data += chunk
                    assert data == expected, (data, expected)
                assert LOG.read_text().count('generating this Hub') == 1
                data_dir.unlink()
                # Storage recovers. Pairing retries only the write before TLS.
                # No projector listener yet, so the first TLS connection fails.
                pairing('start_pair')
                wait_for(lambda: (data_dir / 'key.der').exists() and (data_dir / 'cert.der').exists())
                wait_for(lambda: STATUS.exists() and json.loads(STATUS.read_text())['stage'] == 'error')
                assert 'client key saved' in LOG.read_text()
                assert LOG.read_text().count('generating this Hub') == 1
                private_key = data_dir / 'key.der'
                assert stat.S_IMODE(private_key.stat().st_mode) == 0o600
                original_key = private_key.read_bytes()
                print('PASS blocked storage, failed pairing and concurrent native PowerOff retain one identity; retry saves it')
                # Real port-9005 Home: both frames use one socket, with the measured
                # 100ms press and 1s grace before EOF. No pairing needed.
                command('Home', 'native-home')
                conn, _ = native.accept()
                with conn:
                    conn.settimeout(3)
                    def read_exact(n):
                        out = b''
                        while len(out) < n:
                            part = conn.recv(n-len(out))
                            assert part
                            out += part
                        return out
                    assert read_exact(9) == bytes.fromhex('0812060a0408031001')
                    t = time.monotonic()
                    assert read_exact(9) == bytes.fromhex('0812060a0408031000')
                    assert .075 <= time.monotonic()-t < .5
                    t = time.monotonic()
                    assert conn.recv(1) == b''
                    assert time.monotonic()-t >= .95
                print('PASS native Home same connection and timing; no pairing required')


                subprocess.run(['openssl', 'x509', '-inform', 'DER', '-in',
                                str(WORK / 'data/cert.der'), '-out',
                                str(WORK / 'client.pem')], check=True)
                command('InputHdmi1', 'unpaired')
                failure('unpaired', 'not paired')
                cert, key = create_tv('tv')
                ctx = context(cert, key)
                secret = hashlib.sha256(numbers(WORK / 'client.pem') +
                                        numbers(cert) + b'\x12\x34').digest()
                pin = secret[:1].hex() + '1234'

                def pair(tls, f):
                    for _ in range(3):
                        assert frame(f)
                        send(tls, b'\x08\x02\x10\xc8\x01')
                    assert frame(f).endswith(secret)
                    send(tls, b'\x08\x02\x10\xc8\x01')

                finish = server(6467, ctx, pair)
                pairing('start_pair')
                status('need_pin')
                pairing('finish_pair', pin=pin)
                assert status('done')['paired']
                finish()
                assert stat.S_IMODE((WORK / 'data/tv-127.0.0.1.pin').stat().st_mode) == 0o600
                print('PASS real daemon-to-worker pairing, mutual TLS and PIN challenge')

                # Start a new pairing but leave its dialog open. Old pinned control
                # should still work, including the unsolicited ping.
                release_pair = threading.Event()

                def abandoned(tls, f):
                    for _ in range(3):
                        assert frame(f)
                        send(tls, b'\x08\x02\x10\xc8\x01')
                    assert release_pair.wait(12)

                finish_pair = server(6467, ctx, abandoned)
                pairing('start_pair')
                status('need_pin')

                def ctrl(tls, f):
                    send(tls, b'\x0a\x03\x08\xee\x04')
                    assert frame(f)[0] == 10
                    send(tls, b'\x12\x03\x08\xee\x04')
                    assert frame(f)[0] == 18
                    for hw in (b'HW2', b'HW3'):
                        data = frame(f)
                        assert data[:2] == b'\xd2\x05'
                        assert data.endswith(b'content://android.media.tv/passthrough/'
                                             b'com.mediatek.tis%2F.HdmiInputService%2F' + hw), data
                        if hw == b'HW2':
                            send(tls, b'\x42\x03\x08\x96\x01')
                            assert frame(f) == b'\x4a\x03\x08\x96\x01'

                finish = server(6466, ctx, ctrl)
                # Avoid intentional input coalescing: wait for first delivered frame.
                command('HDMI 1', 'hdmi1')
                wait_for(lambda: LOG.read_text().count('TLS command submitted') >= 1)
                command('HDMI 2', 'hdmi2')
                finish()
                release_pair.set()
                finish_pair()
                print('PASS both inputs and ping over actual daemon while pairing is left open')

                # A different peer key must not receive any authenticated message.
                other_cert, other_key = create_tv('other')

                def reject(tls, f):
                    send(tls, b'\x0a\x03\x08\xee\x04')
                    try:
                        data = frame(f)
                    except (EOFError, OSError):
                        return
                    assert not data, 'unexpected command with wrong projector key'

                finish = server(6466, context(other_cert, other_key), reject)
                start = time.monotonic()
                command('InputHdmi1', 'changed')
                failure('changed', 'key changed; pair again')
                assert time.monotonic() - start < 5
                finish()
                print('PASS wrong projector certificate rejected immediately, no command or retry')

                # No listener: request must fail within the worker limit; daemon
                # remains responsive to native validation during that interval.
                start = time.monotonic()
                command('InputHdmi1', 'timeout')
                time.sleep(.3)
                datagram(id='bad', device_id='7', command='Up', action='tap',
                         config={'host': HOST, 'mac': 'bad'})
                failure('bad', 'invalid')
                assert time.monotonic() - start < 2
                failure('timeout', 'timed out')
                assert 20 <= time.monotonic() - start < 31
                print('PASS bounded remote retries and responsive native command handling')
                assert private_key.read_bytes() == original_key
            finally:
                daemon.terminate()
                daemon.wait(timeout=3)
                assert daemon.returncode == 0, LOG.read_text()

        # Standalone helper on a fresh process checks persisted identity/session.
        def reconnect(tls, f):
            send(tls, b'\x0a\x03\x08\xee\x04')
            assert frame(f)[0] == 10
            send(tls, b'\x12\x03\x08\xee\x04')
            assert frame(f)[0] == 18
            assert frame(f).endswith(b'HW3')

        finish = server(6466, ctx, reconnect)
        subprocess.run([BIN, 'worker-control', '2'], check=True, timeout=15)
        finish()
        assert private_key.read_bytes() == original_key
        print('PASS reconnect with persisted identity and projector key')


try:
    run()
except BaseException:
    if LOG.exists():
        print(LOG.read_text(), file=sys.stderr)
    raise
