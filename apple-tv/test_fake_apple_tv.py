#!/usr/bin/env python3
"""End-to-end host test of apple-tv against fake Apple TV Companion Link servers.

Usage: test_fake_apple_tv.py <apple_tv binary> <work dir>
Uses only Python 3 stdlib + scripts/fake_ws.py helpers.
"""
import hashlib
import hmac
import os
import queue
import secrets
import shutil
import socket
import struct
import sys
import threading
import time
import traceback

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402


def check_seen(name, cond, seen):
    """check(), naming what the fake Apple TV received when it fails"""
    check(name if cond else f'{name} (got {seen})', cond)

BIN, WORK = sys.argv[1], sys.argv[2]

# =========================================================================
# Pure-Python Crypto Helpers (RFC 8439, RFC 7748, RFC 8032, RFC 5054)
# =========================================================================
P25519 = (1 << 255) - 19
ED_L = (1 << 252) + 27742317777372353535851937790883648493
ED_D = (-121665 * pow(121666, P25519 - 2, P25519)) % P25519
ED_I = pow(2, (P25519 - 1) // 4, P25519)

SRP_N = int(
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74"
    "020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F1437"
    "4FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF05"
    "98DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB"
    "9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF695581718"
    "3995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33"
    "A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864"
    "D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E2"
    "08E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF",
    16,
)
SRP_N_BYTES = SRP_N.to_bytes(384, 'big')


def hkdf_sha512(ikm, salt, info, length):
    prk = hmac.new(salt, ikm, hashlib.sha512).digest()
    out, t, c = b'', b'', 1
    while len(out) < length:
        t = hmac.new(prk, t + info + bytes([c]), hashlib.sha512).digest()
        out += t
        c += 1
    return out[:length]


def _rotl32(v, n):
    return ((v << n) | (v >> (32 - n))) & 0xFFFFFFFF


def _qr(st, a, b, c, d):
    st[a] = (st[a] + st[b]) & 0xFFFFFFFF; st[d] = _rotl32(st[d] ^ st[a], 16)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF; st[b] = _rotl32(st[b] ^ st[c], 12)
    st[a] = (st[a] + st[b]) & 0xFFFFFFFF; st[d] = _rotl32(st[d] ^ st[a], 8)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF; st[b] = _rotl32(st[b] ^ st[c], 7)


def chacha20_block(key, counter, nonce):
    init = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574]
    init += list(struct.unpack('<8I', key))
    init += [counter]
    init += list(struct.unpack('<3I', nonce))
    st = list(init)
    for _ in range(10):
        _qr(st, 0, 4, 8, 12); _qr(st, 1, 5, 9, 13); _qr(st, 2, 6, 10, 14); _qr(st, 3, 7, 11, 15)
        _qr(st, 0, 5, 10, 15); _qr(st, 1, 6, 11, 12); _qr(st, 2, 7, 8, 13); _qr(st, 3, 4, 9, 14)
    return struct.pack('<16I', *[(st[i] + init[i]) & 0xFFFFFFFF for i in range(16)])


def chacha20_xor(key, counter, nonce, data):
    out = bytearray()
    for off in range(0, len(data), 64):
        blk = chacha20_block(key, counter, nonce)
        counter += 1
        chunk = data[off:off + 64]
        out.extend(bytes(a ^ b for a, b in zip(chunk, blk)))
    return bytes(out)


def poly1305_mac(otk, msg):
    r = int.from_bytes(otk[:16], 'little') & 0x0FFFFFFC0FFFFFFC0FFFFFFC0FFFFFFF
    s = int.from_bytes(otk[16:32], 'little')
    p = (1 << 130) - 5
    acc = 0
    for off in range(0, len(msg), 16):
        blk = msg[off:off + 16]
        n = int.from_bytes(blk + b'\x01', 'little')
        acc = ((acc + n) * r) % p
    return ((acc + s) & ((1 << 128) - 1)).to_bytes(16, 'little')


def aead_seal(key, nonce, aad, pt):
    otk = chacha20_block(key, 0, nonce)[:32]
    ct = chacha20_xor(key, 1, nonce, pt)
    pad_a = b'\x00' * ((16 - len(aad) % 16) % 16)
    pad_c = b'\x00' * ((16 - len(ct) % 16) % 16)
    tag = poly1305_mac(otk, aad + pad_a + ct + pad_c + struct.pack('<QQ', len(aad), len(ct)))
    return ct + tag


def aead_open(key, nonce, aad, ct_and_tag):
    ct, tag = ct_and_tag[:-16], ct_and_tag[-16:]
    otk = chacha20_block(key, 0, nonce)[:32]
    pad_a = b'\x00' * ((16 - len(aad) % 16) % 16)
    pad_c = b'\x00' * ((16 - len(ct) % 16) % 16)
    calc = poly1305_mac(otk, aad + pad_a + ct + pad_c + struct.pack('<QQ', len(aad), len(ct)))
    if not hmac.compare_digest(calc, tag):
        raise ValueError('bad AEAD tag')
    return chacha20_xor(key, 1, nonce, ct)


def x25519(scalar_bytes, u_bytes):
    k = bytearray(scalar_bytes)
    k[0] &= 248
    k[31] &= 127
    k[31] |= 64
    k_int = int.from_bytes(k, 'little')
    u = int.from_bytes(u_bytes, 'little') & ((1 << 255) - 1)
    x2, z2, x3, z3, swap = 1, 0, u, 1, 0
    for pos in range(254, -1, -1):
        bit = (k_int >> pos) & 1
        swap ^= bit
        if swap:
            x2, x3 = x3, x2
            z2, z3 = z3, z2
        swap = bit
        A = (x2 + z2) % P25519; AA = (A * A) % P25519
        B = (x2 - z2) % P25519; BB = (B * B) % P25519
        E = (AA - BB) % P25519
        C = (x3 + z3) % P25519; D = (x3 - z3) % P25519
        DA = (D * A) % P25519; CB = (C * B) % P25519
        x3 = pow(DA + CB, 2, P25519)
        z3 = (u * pow(DA - CB, 2, P25519)) % P25519
        x2 = (AA * BB) % P25519
        z2 = (E * (AA + 121665 * E)) % P25519
    if swap:
        x2, x3 = x3, x2
        z2, z3 = z3, z2
    return ((x2 * pow(z2, P25519 - 2, P25519)) % P25519).to_bytes(32, 'little')


def _ed_recover_x(y, sign):
    u = (y * y - 1) % P25519
    v = (ED_D * y * y + 1) % P25519
    x = (u * pow(v, 3, P25519) * pow(u * pow(v, 7, P25519), (P25519 - 5) // 8, P25519)) % P25519
    if (v * x * x) % P25519 != u:
        if (v * x * x) % P25519 != (-u) % P25519:
            raise ValueError('bad ed25519 point')
        x = (x * ED_I) % P25519
    if x == 0 and sign:
        raise ValueError('bad ed25519 sign')
    if (x & 1) != sign:
        x = (-x) % P25519
    return x


_BY = (4 * pow(5, P25519 - 2, P25519)) % P25519
_BX = _ed_recover_x(_BY, 0)
ED_B = (_BX, _BY, 1, (_BX * _BY) % P25519)


def ed_add(p, q):
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    A = ((y1 - x1) * (y2 - x2)) % P25519
    B = ((y1 + x1) * (y2 + x2)) % P25519
    C = (t1 * 2 * ED_D * t2) % P25519
    D = (z1 * 2 * z2) % P25519
    E, F, G, H = (B - A) % P25519, (D - C) % P25519, (D + C) % P25519, (B + A) % P25519
    return ((E * F) % P25519, (G * H) % P25519, (F * G) % P25519, (E * H) % P25519)


def ed_mul(pt, s):
    r = (0, 1, 1, 0)
    cur = pt
    while s > 0:
        if s & 1:
            r = ed_add(r, cur)
        cur = ed_add(cur, cur)
        s >>= 1
    return r


def ed_pack(pt):
    zi = pow(pt[2], P25519 - 2, P25519)
    x = (pt[0] * zi) % P25519
    y = (pt[1] * zi) % P25519
    out = bytearray(y.to_bytes(32, 'little'))
    out[31] = (out[31] & 0x7F) | ((x & 1) << 7)
    return bytes(out)


def ed_unpack(b):
    y = int.from_bytes(b, 'little') & ((1 << 255) - 1)
    x = _ed_recover_x(y, (b[31] >> 7) & 1)
    return (x, y, 1, (x * y) % P25519)


def ed_pubkey(sk):
    h = hashlib.sha512(sk).digest()
    a = bytearray(h[:32])
    a[0] &= 248; a[31] &= 127; a[31] |= 64
    return ed_pack(ed_mul(ED_B, int.from_bytes(a, 'little')))


def ed_sign(msg, sk, pk):
    h = hashlib.sha512(sk).digest()
    a = bytearray(h[:32])
    a[0] &= 248; a[31] &= 127; a[31] |= 64
    a_int = int.from_bytes(a, 'little')
    r = int.from_bytes(hashlib.sha512(h[32:] + msg).digest(), 'little') % ED_L
    R = ed_pack(ed_mul(ED_B, r))
    k = int.from_bytes(hashlib.sha512(R + pk + msg).digest(), 'little') % ED_L
    S = (r + k * a_int) % ED_L
    return R + S.to_bytes(32, 'little')


def ed_verify(sig, msg, pk):
    R = sig[:32]
    S = int.from_bytes(sig[32:], 'little')
    if S >= ED_L:
        return False
    A = ed_unpack(pk)
    Rp = ed_unpack(R)
    k = int.from_bytes(hashlib.sha512(R + pk + msg).digest(), 'little') % ED_L
    return ed_pack(ed_mul(ED_B, S)) == ed_pack(ed_add(Rp, ed_mul(A, k)))


# =========================================================================
# TLV8 & OPACK Helpers
# =========================================================================
def tlv_pack(items):
    out = bytearray()
    for tag, val in items:
        if not val:
            out.extend([tag, 0])
            continue
        for off in range(0, len(val), 255):
            chunk = val[off:off + 255]
            out.extend([tag, len(chunk)])
            out.extend(chunk)
    return bytes(out)


def tlv_unpack(data):
    res, pos = {}, 0
    while pos < len(data):
        tag, flen = data[pos], data[pos + 1]
        pos += 2
        res[tag] = res.get(tag, b'') + data[pos:pos + flen]
        pos += flen
    return res


def opack_pack(obj):
    if isinstance(obj, bool):
        return b'\x01' if obj else b'\x02'
    if isinstance(obj, int):
        if 0 <= obj <= 39:
            return bytes([0x08 + obj])
        if 0 <= obj <= 0xFF:
            return bytes([0x30, obj])
        if 0 <= obj <= 0xFFFF:
            return b'\x31' + obj.to_bytes(2, 'little')
        if -2147483648 <= obj <= 0xFFFFFFFF:
            return b'\x32' + (obj & 0xFFFFFFFF).to_bytes(4, 'little')
        return b'\x33' + (obj & 0xFFFFFFFFFFFFFFFF).to_bytes(8, 'little')
    if isinstance(obj, str):
        b = obj.encode()
        if len(b) <= 32:
            return bytes([0x40 + len(b)]) + b
        if len(b) <= 255:
            return bytes([0x61, len(b)]) + b
        return b'\x62' + len(b).to_bytes(2, 'little') + b
    if isinstance(obj, (bytes, bytearray)):
        if len(obj) <= 32:
            return bytes([0x70 + len(obj)]) + bytes(obj)
        if len(obj) <= 255:
            return bytes([0x91, len(obj)]) + bytes(obj)
        if len(obj) <= 0xFFFF:
            return b'\x92' + len(obj).to_bytes(2, 'little') + bytes(obj)
        return b'\x93' + len(obj).to_bytes(3, 'little') + bytes(obj)
    if isinstance(obj, dict):
        out = bytearray([0xE0 + len(obj)] if len(obj) <= 14 else [0xEF])
        for k, v in obj.items():
            out.extend(opack_pack(k))
            out.extend(opack_pack(v))
        if len(obj) > 14:
            out.append(0x03)
        return bytes(out)
    raise TypeError(type(obj))


def opack_unpack(data):
    objs = []

    def parse(pos):
        t = data[pos]; pos += 1
        if t == 0x01:
            return True, pos
        if t == 0x02:
            return False, pos
        if t == 0x04:
            return None, pos
        if 0x08 <= t <= 0x2F:
            return t - 0x08, pos
        if 0x30 <= t <= 0x33:
            n = 1 << (t - 0x30)
            v = int.from_bytes(data[pos:pos + n], 'little')
            objs.append(v)
            return v, pos + n
        if t == 0x35:
            v = struct.unpack('<f', data[pos:pos + 4])[0]
            return v, pos + 4
        if t == 0x36:
            v = struct.unpack('<d', data[pos:pos + 8])[0]
            return v, pos + 8
        if 0x40 <= t <= 0x60:
            n = t - 0x40
            s = data[pos:pos + n].decode()
            if n:
                objs.append(s)
            return s, pos + n
        if 0x61 <= t <= 0x64:
            lb = t - 0x60
            n = int.from_bytes(data[pos:pos + lb], 'little'); pos += lb
            s = data[pos:pos + n].decode()
            objs.append(s)
            return s, pos + n
        if 0x70 <= t <= 0x90:
            n = t - 0x70
            b = data[pos:pos + n]
            if n:
                objs.append(b)
            return b, pos + n
        if 0x91 <= t <= 0x94:
            lb = t - 0x90
            n = int.from_bytes(data[pos:pos + lb], 'little'); pos += lb
            b = data[pos:pos + n]
            objs.append(b)
            return b, pos + n
        if 0xA0 <= t <= 0xC0:
            return objs[t - 0xA0], pos
        if 0xE0 <= t <= 0xEF:
            d = {}
            objs.append(d)
            n = None if t == 0xEF else (t - 0xE0)
            i = 0
            while n is None or i < n:
                if n is None and data[pos] == 0x03:
                    pos += 1
                    break
                k, pos = parse(pos)
                v, pos = parse(pos)
                d[k] = v
                i += 1
            return d, pos
        raise ValueError(f'unsupported opack tag {hex(t)}')

    val, _ = parse(0)
    return val


# =========================================================================
# Fake Apple TV Server + Fake mDNS Responder
# =========================================================================
def send_frame(sock, ftype, payload):
    hdr = bytes([ftype]) + len(payload).to_bytes(3, 'big')
    sock.sendall(hdr + payload)


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock):
    hdr = recv_exact(sock, 4)
    ftype = hdr[0]
    flen = int.from_bytes(hdr[1:4], 'big')
    return hdr, ftype, recv_exact(sock, flen)


class FakeAppleTV:
    def __init__(self, pin='1234', atv_id='ATV-FAKE-01', port=0):
        self.pin = pin
        self.atv_id = atv_id.encode()
        self.sk = secrets.token_bytes(32)
        self.pk = ed_pubkey(self.sk)
        self.paired_clients = {}  # client_id -> client_ltpk
        self.attention_state = 3  # 3 = Awake, 1 = Asleep
        self.mcc_error = False  # answer _mcc with an error (_em), as with no app playing
        self.sysinfo = 'big'  # the answer to _systemInfo: big (6970 bytes, as tvOS 27), error, none or close
        self.sysinfos = []  # contents of the _systemInfo received (not in events)
        self.tvrc = 'ok'  # the answer to TVRCSessionStart: ok, error, none or close
        self.setup = []  # per session the messages that open it, in order
        self.sessions = 0  # sessions opened with Pair-Verify
        self.push = None  # push(name, content, pieces, pause): an event in the last session
        self.before_answer = None  # called with the command, before it is answered
        self.fault = None  # fault(cmd, content): after it took effect, answer with error, none or close
        self.refuse = False  # close every new connection at once
        self.dead = set()  # connections on which nothing arrives any more, though they look open
        self.events = queue.Queue()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', port))
        self.srv.listen(8)
        self.port = self.srv.getsockname()[1]
        self.conns = []
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            if self.refuse:
                c.close()
                continue
            self.conns.append(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def die(self):
        self.dead.update(self.conns)

    def _serve(self, sock):
        try:
            self._serve_inner(sock)
        except (OSError, EOFError, ValueError):
            pass
        finally:
            try:
                sock.close()
            except OSError:
                pass

    def _serve_inner(self, sock):
        srp_salt = srp_b = srp_v = srp_B = srp_K = None
        tx_key = rx_key = None
        rx_ctr = 0
        remote_sid = 0x22334455
        tx = {'ctr': 0, 'lock': threading.Lock()}
        # tvOS 27 answers FetchAttentionState only once the pairing has sent TVRCSessionStart, and takes
        # that only after _systemInfo. It seems to remember it; here every session has to send it.
        introduced = tvrc_open = False

        def send_enc(msg, pieces=1, pause=0.0):
            """Encrypted message, sent in pieces with a pause between them"""
            plain = opack_pack(msg)
            hdr = bytes([8]) + (len(plain) + 16).to_bytes(3, 'big')
            with tx['lock']:
                pkt = hdr + aead_seal(tx_key, tx['ctr'].to_bytes(12, 'little'), hdr, plain)
                tx['ctr'] += 1
                step = -(-len(pkt) // pieces)
                for off in range(0, len(pkt), step):
                    if off:
                        time.sleep(pause)
                    sock.sendall(pkt[off:off + step])

        def push(name, content, pieces=1, pause=0.0):
            try:
                send_enc({'_i': name, '_t': 1, '_x': 1, '_c': content}, pieces, pause)
            except OSError:
                pass  # the plugin closed the session: the checks after it show that

        while True:
            hdr, ftype, payload = recv_frame(sock)
            if sock in self.dead:
                continue
            if ftype in (3, 4):  # PS_Start / PS_Next
                msg = opack_unpack(payload)
                tlv = tlv_unpack(msg['_pd'])
                st = tlv[6][0]
                if st == 1:
                    send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                    srp_salt = secrets.token_bytes(16)
                    up = hashlib.sha512(f'Pair-Setup:{self.pin}'.encode()).digest()
                    x = int.from_bytes(hashlib.sha512(srp_salt + up).digest(), 'big')
                    srp_v = pow(5, x, SRP_N)
                    srp_b = int.from_bytes(secrets.token_bytes(32), 'big')
                    k = int.from_bytes(hashlib.sha512(SRP_N_BYTES + (5).to_bytes(384, 'big')).digest(), 'big')
                    srp_B = (k * srp_v + pow(5, srp_b, SRP_N)) % SRP_N
                    resp = opack_pack({'_pd': tlv_pack([(6, b'\x02'), (2, srp_salt), (3, srp_B.to_bytes(384, 'big'))])})
                    send_frame(sock, 4, resp)
                elif st == 3:
                    send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                    A_bytes = tlv[3]
                    A = int.from_bytes(A_bytes, 'big')
                    B_bytes = srp_B.to_bytes(384, 'big')
                    u = int.from_bytes(hashlib.sha512(A_bytes + B_bytes).digest(), 'big')
                    S = pow((A * pow(srp_v, u, SRP_N)) % SRP_N, srp_b, SRP_N)
                    srp_K = hashlib.sha512(S.to_bytes(384, 'big')).digest()
                    hn = hashlib.sha512(SRP_N_BYTES).digest()
                    hg = hashlib.sha512(b'\x05').digest()
                    hng = bytes(a ^ b for a, b in zip(hn, hg))
                    hi = hashlib.sha512(b'Pair-Setup').digest()
                    exp_m1 = hashlib.sha512(hng + hi + srp_salt + A_bytes + B_bytes + srp_K).digest()
                    if not hmac.compare_digest(tlv[4], exp_m1):
                        send_frame(sock, 4, opack_pack({'_pd': tlv_pack([(6, b'\x04'), (7, b'\x02')])}))
                        return
                    m2 = hashlib.sha512(A_bytes + exp_m1 + srp_K).digest()
                    send_frame(sock, 4, opack_pack({'_pd': tlv_pack([(6, b'\x04'), (4, m2)])}))
                elif st == 5:
                    send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                    enc_key = hkdf_sha512(srp_K, b'Pair-Setup-Encrypt-Salt', b'Pair-Setup-Encrypt-Info', 32)
                    sub = tlv_unpack(aead_open(enc_key, b'\x00\x00\x00\x00PS-Msg05', b'', tlv[5]))
                    cid, cpk, csig = sub[1], sub[3], sub[10]
                    csign_key = hkdf_sha512(srp_K, b'Pair-Setup-Controller-Sign-Salt', b'Pair-Setup-Controller-Sign-Info', 32)
                    if not ed_verify(csig, csign_key + cid + cpk, cpk):
                        send_frame(sock, 4, opack_pack({'_pd': tlv_pack([(6, b'\x06'), (7, b'\x02')])}))
                        return
                    self.paired_clients[cid] = cpk
                    asign_key = hkdf_sha512(srp_K, b'Pair-Setup-Accessory-Sign-Salt', b'Pair-Setup-Accessory-Sign-Info', 32)
                    asig = ed_sign(asign_key + self.atv_id + self.pk, self.sk, self.pk)
                    sub_out = tlv_pack([(1, self.atv_id), (3, self.pk), (10, asig)])
                    enc_out = aead_seal(enc_key, b'\x00\x00\x00\x00PS-Msg06', b'', sub_out)
                    send_frame(sock, 4, opack_pack({'_pd': tlv_pack([(6, b'\x06'), (5, enc_out)])}))

            elif ftype in (5, 6):  # PV_Start / PV_Next
                msg = opack_unpack(payload)
                tlv = tlv_unpack(msg['_pd'])
                st = tlv[6][0]
                if st == 1:
                    send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                    cli_eph = tlv[3]
                    srv_eph_sk = secrets.token_bytes(32)
                    srv_eph_pk = x25519(srv_eph_sk, bytes([9]) + b'\x00' * 31)
                    shared = x25519(srv_eph_sk, cli_eph)
                    pv_key = hkdf_sha512(shared, b'Pair-Verify-Encrypt-Salt', b'Pair-Verify-Encrypt-Info', 32)
                    asig = ed_sign(srv_eph_pk + self.atv_id + cli_eph, self.sk, self.pk)
                    sub_out = tlv_pack([(1, self.atv_id), (10, asig)])
                    enc_out = aead_seal(pv_key, b'\x00\x00\x00\x00PV-Msg02', b'', sub_out)
                    send_frame(sock, 6, opack_pack({'_pd': tlv_pack([(6, b'\x02'), (3, srv_eph_pk), (5, enc_out)])}))
                elif st == 3:
                    send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                    sub = tlv_unpack(aead_open(pv_key, b'\x00\x00\x00\x00PV-Msg03', b'', tlv[5]))
                    cid, csig = sub[1], sub[10]
                    cpk = self.paired_clients.get(cid)
                    if not cpk or not ed_verify(csig, cli_eph + cid + srv_eph_pk, cpk):
                        send_frame(sock, 6, opack_pack({'_pd': tlv_pack([(6, b'\x04'), (7, b'\x02')])}))
                        return
                    rx_key = hkdf_sha512(shared, b'', b'ClientEncrypt-main', 32)
                    tx_key = hkdf_sha512(shared, b'', b'ServerEncrypt-main', 32)
                    rx_ctr = tx['ctr'] = 0
                    self.sessions += 1
                    self.setup.append([])
                    self.push = push
                    send_frame(sock, 6, opack_pack({'_pd': tlv_pack([(6, b'\x04')])}))

            elif ftype == 8:  # E_OPACK
                send_frame(sock, 1, bytes()) # keep-alive NOOP should be handled accordingly if sent inbetween messages
                nonce = rx_ctr.to_bytes(12, 'little')
                rx_ctr += 1
                plain = aead_open(rx_key, nonce, hdr, payload)
                req = opack_unpack(plain)
                cmd = req.get('_i')
                xid = req.get('_x')
                content = req.get('_c', {})
                if cmd in ('_systemInfo', '_sessionStart', 'TVRCSessionStart'):
                    self.setup[-1].append(cmd)
                if cmd == 'TVRCSessionStart':
                    if self.tvrc == 'close':
                        return
                    if self.tvrc == 'none':
                        continue
                    if self.tvrc == 'error' or not introduced or content != {'ProtocolVersionKey': '1.2'}:
                        send_enc({'_t': 3, '_x': xid, '_c': {}, '_em': 'refused', '_ec': 600, '_ed': 'com.apple.TVRemoteCore.Errors'})
                        continue
                    tvrc_open = True
                    send_enc({'_t': 3, '_x': xid, '_c': {'ProtocolVersionKey': '1.2'}})
                    continue
                if cmd == '_systemInfo':
                    introduced = self.sysinfo in ('big', 'error')
                    self.sysinfos.append(content)
                    if self.sysinfo == 'close':
                        return
                    if self.sysinfo == 'none':
                        continue
                    resp = {'_t': 3, '_x': xid, '_c': {}}
                    if self.sysinfo == 'error':
                        resp['_em'] = 'No request handler'
                    else:
                        resp['_c'] = {'pad': bytes(6970 - 16 - 21)}
                    send_enc(resp)
                    continue
                self.events.put((cmd, content))
                if self.before_answer:
                    self.before_answer(cmd)
                if cmd == 'FetchAttentionState' and not tvrc_open:
                    continue

                resp_c = {}
                if cmd == '_sessionStart':
                    resp_c = {'_sid': remote_sid}
                elif cmd == 'FetchAttentionState':
                    resp_c = {'state': self.attention_state}
                elif cmd == '_hidC':
                    if content.get('_hidC') == 12:
                        self.attention_state = 1
                    elif content.get('_hidC') == 13:
                        self.attention_state = 3

                resp = {'_t': 3, '_x': xid, '_c': resp_c}
                fault = self.fault(cmd, content) if self.fault else None
                if fault == 'close':
                    return
                if fault == 'none':
                    continue
                if fault == 'error':
                    resp = {'_t': 3, '_x': xid, '_c': {}, '_em': 'refused'}
                if cmd == '_mcc' and self.mcc_error:
                    resp['_em'] = 'No media player'
                send_enc(resp)

    def next_event(self, timeout=2.0):
        try:
            return self.events.get(timeout=timeout)
        except queue.Empty:
            return None


def encode_dns_name(name):
    out = bytearray()
    for part in name.rstrip('.').split('.'):
        b = part.encode()
        out.append(len(b))
        out.extend(b)
    out.append(0)
    return bytes(out)


class FakeMDNS:
    FAKE_MDNS_GRP = '224.0.0.151' # Fake multicast group to avoid leaking fake mDNS to the network
    FAKE_MDNS_PORT = 35353

    def __init__(self, target_host, target_port, listen_address='127.0.0.1', listen_port=0, exclusive_listen_port=False, unicast_only=False, omit_a_record=False):
        self.target_host = target_host
        self.target_port = target_port
        self.queries = 0
        self.lastQueryWasUnicast = False
        self.lastMulticastQueryWasUnicast = None
        self.unicast_only = unicast_only
        self.omit_a_record = omit_a_record
        self.unicast_queries = 0
        self.local_address = listen_address
        self.local_port = listen_port

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(0.5)

        try:
            first_octet = socket.inet_aton(listen_address)[0]
        except OSError:
            first_octet = 0
        self.multicast = 224 <= first_octet <= 239 and listen_port != 0
        if not exclusive_listen_port and listen_port != 0:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, "SO_REUSEPORT"):
                self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)

        self.sock.bind(('0.0.0.0' if self.multicast else listen_address, listen_port))

        if self.multicast:
            membership = struct.pack(
                '4s4s',
                socket.inet_aton(listen_address),
                socket.inet_aton('0.0.0.0')
            )
            self.sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, membership)

        self.port = self.sock.getsockname()[1]

        self.stop_event = threading.Event()
        self.ignore_next_query_event = threading.Event()

        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def kill(self):
        self.stop_event.set()
        self.thread.join()
        try:
            self.sock.close()
        except OSError:
            pass

    def ignoreNextQuery(self):
        self.ignore_next_query_event.set()

    def parseQuery(self, pkt):
        if len(pkt) < 12:
            return None, None, None

        _, _, qdcount, _, _, _ = struct.unpack_from('!HHHHHH', pkt, 0)
        if qdcount < 1:
            return None, None, None

        offset = 12
        labels = []
        visited = set()
        question_end = None

        while True:
            if offset >= len(pkt) or offset in visited:
                return None, None, None
            visited.add(offset)

            length = pkt[offset]
            if length == 0:
                offset = question_end if question_end is not None else offset + 1
                break
            if length & 0xc0 == 0xc0:
                if offset + 1 >= len(pkt):
                    return None, None, None
                if question_end is None:
                    question_end = offset + 2
                pointer = ((length & 0x3f) << 8) | pkt[offset + 1]
                offset = pointer
                continue
            if length & 0xc0:
                return None, None, None

            offset += 1
            if offset + length > len(pkt):
                return None, None, None
            labels.append(pkt[offset:offset + length].decode('ascii', errors='replace'))
            offset += length

        if offset + 4 > len(pkt):
            return None, None, None

        qtype, qclass = struct.unpack_from('!HH', pkt, offset)
        qname = '.'.join(labels)
        return qname, qtype, qclass

    def _run(self):
        while not self.stop_event.is_set():
            try:
                pkt, addr = self.sock.recvfrom(1024)
            except TimeoutError:
                continue
            except OSError:
                return
            
            qname, qtype, qclass = self.parseQuery(pkt)
            if qname is None or qtype is None or qclass is None:
                continue
            queryUnicast = (qclass & 0x8000) != 0
            self.lastQueryWasUnicast = queryUnicast
            if addr[1] == self.local_port:
                self.lastMulticastQueryWasUnicast = queryUnicast

            self.queries += 1
            if queryUnicast:
                self.unicast_queries += 1

            if self.unicast_only and not queryUnicast:
                continue

            if (self.ignore_next_query_event.is_set()):
                self.ignore_next_query_event.clear()
                continue
            
            srv_name = encode_dns_name('FakeATV._companion-link._tcp.local')
            tgt_name = encode_dns_name(self.target_host)
            srv_rd = struct.pack('!HHH', 0, 0, self.target_port) + tgt_name
            ans1 = srv_name + struct.pack('!HHIH', 33, 1, 120, len(srv_rd)) + srv_rd
            ans2 = tgt_name + struct.pack('!HHIH', 1, 1, 120, 4) + socket.inet_aton('127.0.0.1')
            if self.omit_a_record:
                pkt = struct.pack('!HHHHHH', 0, 0x8400, 0, 1, 0, 0) + ans1
            else:
                pkt = struct.pack('!HHHHHH', 0, 0x8400, 0, 2, 0, 0) + ans1 + ans2

            if queryUnicast:
                response_address = addr
            else:
                response_address = (self.local_address, self.local_port) if self.multicast else addr
                
            self.sock.sendto(pkt, response_address)


tv1 = FakeAppleTV(pin='4242', atv_id='ATV-LIVING')
tv2 = FakeAppleTV(pin='0788', atv_id='ATV-BEDROOM')
mdns = FakeMDNS('fakeatv.local', tv1.port, listen_address='127.0.0.1', listen_port=0)

p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': '127.0.0.1', 'ATV_MDNS_PORT': str(mdns.port), 'ATV_DEBUG': '1'})

for invalid in (-1, 65536):
    p.clear_status()
    p.send('Pair', action='start_pair', host='127.0.0.1', port=invalid)
    st = p.status(timeout=5)
    check('invalid port rejected', st and not st['ok'] and 'port' in st['message'])

# 1. Wrong PIN rejection (using mDNS port=0 discovery)
p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('start_pair reports pin stage', st and st['ok'] and st['stage'] == 'pin')
check('mDNS queried for port=0', mdns.queries >= 1)
check('mDNS query requested unicast response', mdns.lastQueryWasUnicast)

p.clear_status()
p.send('Pair', action='finish_pair', host='127.0.0.1', pin='0000')
st = p.status(timeout=5)
check('wrong PIN fails cleanly', st and not st['ok'] and st['stage'] == 'error')

# 2. Valid 4-digit PIN pairing for tv1
p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('start_pair ready again', st and st['ok'] and st['stage'] == 'pin')

p.clear_status()
p.send('Pair', action='finish_pair', host='127.0.0.1', pin='4242')
st = p.status(timeout=5)
check('valid PIN finishes pairing', st and st['ok'] and st['stage'] == 'done')

# 3. Tap button (Select) -> Pair-Verify + _sessionStart + _hidC down & up
p.send('Select', action='tap', host='127.0.0.1', port=0)
ev0 = tv1.next_event()
ev1 = tv1.next_event()
ev2 = tv1.next_event()
check('sessionStart sent', ev0 and ev0[0] == '_sessionStart')
check('Select tap sends press (1)', ev1 and ev1[0] == '_hidC' and ev1[1]['_hidC'] == 6 and ev1[1]['_hBtS'] == 1)
check('Select tap sends release (2)', ev2 and ev2[0] == '_hidC' and ev2[1]['_hidC'] == 6 and ev2[1]['_hBtS'] == 2)

check_seen('_systemInfo sent once, before _sessionStart', len(tv1.sysinfos) == 1, tv1.sysinfos)
SETUP = ['_systemInfo', '_sessionStart', 'TVRCSessionStart']
check_seen('the session opens with _systemInfo, _sessionStart and TVRCSessionStart, once each', tv1.setup == [SETUP], tv1.setup)
info1 = tv1.sysinfos[0] if tv1.sysinfos else {}

# 4. Held key: press -> repeat -> release
p.send('DirectionUp', action='press', host='127.0.0.1', port=0)
ev = tv1.next_event()
check('hold press sends Up down', ev and ev[0] == '_hidC' and ev[1]['_hidC'] == 1 and ev[1]['_hBtS'] == 1)
p.send('DirectionUp', action='repeat', host='127.0.0.1', port=0)
time.sleep(0.05)
check('repeat does not resend press', tv1.next_event(timeout=0.15) is None)
p.send('DirectionUp', action='release', host='127.0.0.1', port=0)
ev = tv1.next_event()
check('hold release sends Up up', ev and ev[0] == '_hidC' and ev[1]['_hidC'] == 1 and ev[1]['_hBtS'] == 2)

# 5. Stale repeat dropped (> 1000 ms old)
stale_ts = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 2000
p.send('DirectionDown', action='repeat', host='127.0.0.1', port=0, ts=stale_ts)
check('stale repeat dropped', tv1.next_event(timeout=0.2) is None)

# 6. Auto-release after hold deadline (600 ms) when release is lost
p.send('DirectionRight', action='press', host='127.0.0.1', port=0)
ev_p = tv1.next_event()
ev_r = tv1.next_event(timeout=1.5)
check('auto-release press sent', ev_p and ev_p[1]['_hidC'] == 4 and ev_p[1]['_hBtS'] == 1)
check('auto-release up sent after deadline', ev_r and ev_r[1]['_hidC'] == 4 and ev_r[1]['_hBtS'] == 2)

# 7. App launches & deep link
p.send('app:netflix', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check('app:netflix launches bundleID', ev and ev[0] == '_launchApp' and ev[1].get('_bundleID') == 'com.netflix.Netflix')

p.send('https://tv.apple.com/show/test', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check('deep link uses _urlS', ev and ev[0] == '_launchApp' and ev[1].get('_urlS') == 'https://tv.apple.com/show/test')

# 7b. App Switcher and Media Control: discrete Play/Pause, Stop as Pause, SkipBy seconds
p.send('AppSwitcher', action='tap', host='127.0.0.1', port=0)
evs = [tv1.next_event() for _ in range(4)]
check_seen('AppSwitcher sends Home down, up, down, up',
      all(e and e[0] == '_hidC' and e[1]['_hidC'] == 7 for e in evs) and
      [e[1]['_hBtS'] for e in evs] == [1, 2, 1, 2], str(evs))
p.send('AppSwitcher', action='release', host='127.0.0.1', port=0)
check('AppSwitcher release sends nothing', tv1.next_event(timeout=0.2) is None)

for name, want in (('Play', 1), ('Pause', 2), ('Stop', 2), ('NextTrack', 3), ('PreviousTrack', 4)):
    p.send(name, action='tap', host='127.0.0.1', port=0)
    ev = tv1.next_event()
    check_seen(f'{name} sends _mcc {want}', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == want and '_skpS' not in ev[1], str(ev))
check('Play/Pause send no HID toggle', tv1.next_event(timeout=0.2) is None)

for name, secs in (('SkipForward', 10.0), ('SkipBackward', -10.0), ('SkipBack', -10.0)):
    p.send(name, action='press', host='127.0.0.1', port=0)
    ev = tv1.next_event()
    check_seen(f'{name} sends SkipBy {secs:+.0f} s', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 7 and ev[1].get('_skpS') == secs, str(ev))
    p.send(name, action='release', host='127.0.0.1', port=0)
check('skip releases send nothing', tv1.next_event(timeout=0.2) is None)

p.send('FastForward', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('FastForward sends SkipBy +10 s', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 7 and ev[1].get('_skpS') == 10.0, str(ev))

p.send('Rewind', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Rewind sends SkipBy -10 s', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 7 and ev[1].get('_skpS') == -10.0, str(ev))

p.send('Next', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Next sends NextTrack', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 3 and '_skpS' not in ev[1], str(ev))

p.send('Previous', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Previous sends PreviousTrack', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 4 and '_skpS' not in ev[1], str(ev))

p.send('Fwd', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Fwd sends SkipBy +10 s', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 7 and ev[1].get('_skpS') == 10.0, str(ev))

p.send('Rev', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Rev sends SkipBy -10 s', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 7 and ev[1].get('_skpS') == -10.0, str(ev))

p.send('Prev', action='tap', host='127.0.0.1', port=0)
ev = tv1.next_event()
check_seen('Prev sends PreviousTrack', ev and ev[0] == '_mcc' and ev[1].get('_mcc') == 4 and '_skpS' not in ev[1], str(ev))

p.send('Mute', action='tap', host='127.0.0.1', port=0)
ev1, ev2 = tv1.next_event(), tv1.next_event()
check_seen('Mute sends HID 18', ev1 and ev1[0] == '_hidC' and ev1[1]['_hidC'] == 18 and ev2 and ev2[1]['_hBtS'] == 2, str((ev1, ev2)))

p.send('ControlCenter', action='tap', host='127.0.0.1', port=0)
ev1, ev2 = tv1.next_event(), tv1.next_event()
check_seen('ControlCenter sends HID 19', ev1 and ev1[0] == '_hidC' and ev1[1]['_hidC'] == 19 and ev2 and ev2[1]['_hBtS'] == 2, str((ev1, ev2)))

tv1.mcc_error = True
p.send('Play', action='tap', host='127.0.0.1', port=0)
ev_m, ev_d, ev_u = tv1.next_event(), tv1.next_event(), tv1.next_event()
check_seen('Play declined: falls back to the PlayPause toggle',
      ev_m and ev_m[0] == '_mcc' and ev_d and ev_d[0] == '_hidC' and ev_d[1]['_hidC'] == 14 and ev_d[1]['_hBtS'] == 1 and
      ev_u and ev_u[1]['_hBtS'] == 2, str((ev_m, ev_d, ev_u)))
p.send('Pause', action='tap', host='127.0.0.1', port=0)
ev_m = tv1.next_event()
check('Pause declined: no toggle (it would start playback)', ev_m and ev_m[0] == '_mcc' and tv1.next_event(timeout=0.2) is None)
p.send('Select', action='tap', host='127.0.0.1', port=0)
ev1, ev2 = tv1.next_event(), tv1.next_event()
check_seen('the session survives a declined command', ev1 and ev1[0] == '_hidC' and ev1[1]['_hidC'] == 6 and ev2 and ev2[1]['_hBtS'] == 2, str((ev1, ev2)))
tv1.mcc_error = False

# 8. PowerToggle via FetchAttentionState + PowerOff / PowerOn
p.send('PowerToggle', action='tap', host='127.0.0.1', port=0)
ev_att = tv1.next_event()
ev_slp1 = tv1.next_event()
ev_slp2 = tv1.next_event()
check('FetchAttentionState queried', ev_att and ev_att[0] == 'FetchAttentionState')
check('PowerToggle sleeps awake ATV', ev_slp1 and ev_slp1[1]['_hidC'] == 12 and ev_slp2 and ev_slp2[1]['_hidC'] == 12)

p.send('PowerToggle', action='tap', host='127.0.0.1', port=0)
ev_att2 = tv1.next_event()
ev_wak1 = tv1.next_event()
ev_wak2 = tv1.next_event()
check('PowerToggle wakes sleeping ATV', ev_att2 and ev_att2[0] == 'FetchAttentionState' and ev_wak1 and ev_wak1[1]['_hidC'] == 13 and ev_wak2 and ev_wak2[1]['_hidC'] == 13)

# 9. Multi-host isolation: pair and control tv2 via explicit port on different host label
p.clear_status()
p.send('Pair', action='start_pair', host='localhost', port=tv2.port)
st = p.status(timeout=5)
check('tv2 start_pair ok', st and st['ok'] and st['stage'] == 'pin')
p.clear_status()
# A stale desktop prompt must not finish the other TV's active session.
for host, port, code, reason in [
        ('127.0.0.1', tv2.port, '0788', 'different host'),
        ('localhost', tv1.port, '0788', 'different port'),
        ('localhost', tv2.port, '788', 'short PIN'),
        ('localhost', tv2.port, '07ab', 'non-numeric PIN')]:
    p.clear_status()
    p.send('Pair', action='finish_pair', host=host, port=port, pin=code)
    st = p.status(timeout=5)
    check('reject ' + reason, st and not st['ok'] and st['stage'] == 'error')
p.clear_status()
p.send('Pair', action='finish_pair', host='localhost', port=tv2.port, pin='0788')
st = p.status(timeout=5)
check('tv2 finish_pair ok', st and st['ok'] and st['stage'] == 'done')

p.send('Home', action='tap', host='localhost', port=tv2.port)
ev_s = tv2.next_event()
ev_h1 = tv2.next_event()
ev_h2 = tv2.next_event()
check('tv2 receives Home independently', ev_s and ev_s[0] == '_sessionStart' and ev_h1 and ev_h1[1]['_hidC'] == 7 and ev_h2 and ev_h2[1]['_hidC'] == 7)
check('tv1 did not receive tv2 command', tv1.next_event(timeout=0.15) is None)

rc = p.stop()
check('daemon exits cleanly on SIGTERM', rc == 0)


#
#  Try again with FakeMDNS multicast instead of unicast
#
# p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': FakeMDNS.FAKE_MDNS_GRP, 'ATV_MDNS_PORT': str(FakeMDNS.FAKE_MDNS_PORT), 'ATV_DEBUG': '1'})

p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': FakeMDNS.FAKE_MDNS_GRP, 'ATV_MDNS_PORT': str(FakeMDNS.FAKE_MDNS_PORT), 'ATV_DEBUG': '1'})

mdns.kill()
mdns = FakeMDNS('fakeatv.local', tv1.port, listen_address=FakeMDNS.FAKE_MDNS_GRP, listen_port=FakeMDNS.FAKE_MDNS_PORT)

# 1. Test mDNS multicast discovery with port=0 (should get multicast response)
mdns.ignoreNextQuery()

p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('mDNS multicast queried for port=0', mdns.queries >= 1)
check('mDNS multicast retried query if response got lost', mdns.queries >= 2)
check('mDNS query requested multicast response', mdns.lastMulticastQueryWasUnicast is False)

rc = p.stop()

# 2. Test mDNS fallback to unicast when multicast bind fails
p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': FakeMDNS.FAKE_MDNS_GRP, 'ATV_MDNS_PORT': str(FakeMDNS.FAKE_MDNS_PORT), 'ATV_DEBUG': '1'})

mdns.kill()
mdns = FakeMDNS('fakeatv.local', tv1.port, listen_address=FakeMDNS.FAKE_MDNS_GRP, listen_port=FakeMDNS.FAKE_MDNS_PORT, exclusive_listen_port=True)

mdns.ignoreNextQuery()

p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('mDNS multicast>unicast fallback queried for port=0', mdns.queries >= 1)
check('mDNS multicast>unicast fallback retried query if response got lost', mdns.queries >= 2)
check('mDNS query fell back to unicast response', mdns.lastQueryWasUnicast)

rc = p.stop()

# 3. Test mDNS direct unicast fallback when Apple TV ignores IPv4 multicast queries (issue #52)
p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': FakeMDNS.FAKE_MDNS_GRP, 'ATV_MDNS_PORT': str(FakeMDNS.FAKE_MDNS_PORT), 'ATV_DEBUG': '1'})

mdns.kill()
mdns = FakeMDNS('fakeatv.local', tv1.port, listen_address='127.0.0.1', listen_port=FakeMDNS.FAKE_MDNS_PORT, unicast_only=True)

p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('mDNS direct unicast fallback discovered port', st and st['ok'] and st['stage'] == 'pin')
check('mDNS direct unicast fallback sent unicast query', mdns.unicast_queries >= 1)

rc = p.stop()

# 4. The direct unicast reply carries the SRV without an A record: accepted from the Apple TV's address
p = Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': FakeMDNS.FAKE_MDNS_GRP, 'ATV_MDNS_PORT': str(FakeMDNS.FAKE_MDNS_PORT), 'ATV_DEBUG': '1'})

mdns.kill()
mdns = FakeMDNS('fakeatv.local', tv1.port, listen_address='127.0.0.1', listen_port=FakeMDNS.FAKE_MDNS_PORT, unicast_only=True, omit_a_record=True)

p.clear_status()
p.send('Pair', action='start_pair', host='127.0.0.1', port=0)
st = p.status(timeout=5)
check('mDNS direct unicast reply without A record discovered port', st and st['ok'] and st['stage'] == 'pin')

rc = p.stop()


# =========================================================================
# The session: _systemInfo, long messages, events during commands
# =========================================================================
mdns.kill()


def start():
    return Plugin(BIN, WORK, 'apple-tv', env_extra={'ATV_MDNS_ADDR': '127.0.0.1', 'ATV_MDNS_PORT': '9', 'ATV_DEBUG': '1'})


def drain(tv):
    while tv.next_event(timeout=0.05):
        pass


def key(code, state):
    return lambda e: e and e[0] == '_hidC' and e[1]['_hidC'] == code and e[1]['_hBtS'] == state


def expect(tv, name, *wants, timeout=2.0):
    """The Apple TV receives exactly these, in this order"""
    got = [tv.next_event(timeout) for _ in wants]
    check_seen(name, all(w(g) for w, g in zip(wants, got)), got)


def session(e):
    return e and e[0] == '_sessionStart'


def on_tv1(command, action='tap'):
    p.send(command, action=action, host='127.0.0.1', port=tv1.port)


cred_file = os.path.join(WORK, 'data', 'cred-127.0.0.1')
with open(cred_file) as f:
    cred_before = f.read()
drain(tv1)

# 1. The pairing made above still works after a restart, with the same identifiers
p = start()
tv1.sysinfos.clear()
on_tv1('Select')
expect(tv1, 'an existing pairing works after a restart', session, key(6, 1), key(6, 2))
info2 = tv1.sysinfos[0] if tv1.sysinfos else {}
check_seen('_systemInfo: the same identifiers after a restart',
           bool(info1.get('_i')) and all(info1.get(k) == info2.get(k) for k in ('_i', '_idsID', '_pubID')), (info1, info2))
with open(cred_file) as f:
    check('the pairing file is unchanged', f.read() == cred_before)
other = tv2.sysinfos[0] if tv2.sysinfos else {}
check_seen('_systemInfo: other identifiers for another pairing',
           bool(other) and all(info2.get(k) != other.get(k) for k in ('_i', '_idsID', '_pubID')), (info2, other))

check_seen('TVRCSessionStart is sent again in a new session', tv1.setup[1:] == [SETUP], tv1.setup)
tv1.attention_state = 3
on_tv1('PowerToggle')
expect(tv1, 'a new session: the power state is answered, PowerToggle sleeps', lambda e: e and e[0] == 'FetchAttentionState', key(12, 1), key(12, 2))
tv1.attention_state = 3

# 2. A short event while the session is idle, and one that comes before a command's answer
n = tv1.sessions
tv1.push('TVSystemStatus', {'state': 2})
check('an event between commands is handled', wait_for(lambda: p.logged('event TVSystemStatus')))
tv1.before_answer = lambda cmd: tv1.push('DuringKey', {'state': 1})
on_tv1('Select')
expect(tv1, 'a key with an event before its answer', key(6, 1), key(6, 2))
tv1.before_answer = None
check('an event during a command is handled, not dropped', wait_for(lambda: p.logged('event DuringKey')))
check_seen('the session stays open', tv1.sessions == n, tv1.sessions - n)

# 3. Long events: 3 KB (read), 147 KB (discarded), in pieces, and during a held key
ART = bytes(146750)
for name, size, pieces, pause in (('3 KB event', 3000, 1, 0), ('147 KB event', len(ART), 1, 0),
                                  ('147 KB event in 30 slow pieces', len(ART), 30, 0.05),
                                  ('3 KB event in 4 slow pieces', 3000, 4, 0.15)):
    n = tv1.sessions
    tv1.push('NowPlayingInfo', {'NowPlayingInfoKey': ART[:size]}, pieces, pause)
    on_tv1('Select')
    expect(tv1, f'{name}: the next key works', key(6, 1), key(6, 2), timeout=4.0)
    check_seen(f'{name}: the session stays open', tv1.sessions == n, tv1.sessions - n)
    drain(tv1)

for name, size in (('3 KB', 3000), ('147 KB', len(ART))):
    n = tv1.sessions
    on_tv1('DirectionUp', 'press')
    expect(tv1, f'held key, {name} event: pressed', key(1, 1))
    tv1.push('NowPlayingInfo', {'NowPlayingInfoKey': ART[:size]})
    on_tv1('DirectionUp', 'release')
    expect(tv1, f'held key, {name} event between: released', key(1, 2))
    check_seen(f'held key, {name} event between: the session stays open', tv1.sessions == n, tv1.sessions - n)
    drain(tv1)

    # the event comes before the answer to the press itself
    tv1.before_answer = lambda cmd: tv1.push('NowPlayingInfo', {'NowPlayingInfoKey': ART[:size]})
    n = tv1.sessions
    on_tv1('DirectionUp', 'press')
    expect(tv1, f'{name} event before the answer to a press: pressed', key(1, 1))
    tv1.before_answer = None
    on_tv1('DirectionUp', 'release')
    expect(tv1, f'{name} event before the answer to a press: released', key(1, 2), timeout=4.0)
    check_seen(f'{name} event before the answer to a press: the session stays open', tv1.sessions == n, tv1.sessions - n)
    drain(tv1)

# 4. A long message that never ends does not hold up the other Apple TV, and its session is given up
threading.Thread(target=tv1.push, args=('NowPlayingInfo', {'NowPlayingInfoKey': ART}, 2, 7.0), daemon=True).start()
time.sleep(1.0)
drain(tv2)
t0 = time.time()
p.send('Home', action='tap', host='localhost', port=tv2.port)
expect(tv2, 'a stalled message: the other Apple TV still gets its keys', session, key(7, 1), key(7, 2))
check_seen('a stalled message: without a delay', time.time() - t0 < 1.5, time.time() - t0)
check('a stalled message: the session is given up', wait_for(lambda: p.logged('gave up on a message'), 8.0))
n = tv1.sessions
on_tv1('Select')
expect(tv1, 'a stalled message: the next key opens a new session', session, key(6, 1), key(6, 2), timeout=4.0)
check('daemon exits cleanly', p.stop() == 0)

# 5. An Apple TV that does not know _systemInfo or TVRCSessionStart: its keys work all the same
for name, attr in (('_systemInfo', 'sysinfo'), ('TVRCSessionStart', 'tvrc')):
    usual = getattr(tv1, attr)
    for mode, limit in (('error', 1.5), ('none', 2.5), ('close', 2.5)):
        setattr(tv1, attr, mode)
        drain(tv1)
        tv1.setup.clear()
        p = start()
        t0 = time.time()
        on_tv1('Select')
        expect(tv1, f'{name} answered with {mode}: keys work', *([session] * (2 if attr == 'tvrc' and mode == 'close' else 1)),
               key(6, 1), key(6, 2), timeout=4.0)
        check_seen(f'{name} answered with {mode}: in {limit} s', time.time() - t0 < limit, time.time() - t0)
        on_tv1('DirectionUp', 'press')
        expect(tv1, f'{name} answered with {mode}: a held key is pressed', key(1, 1))
        on_tv1('DirectionUp', 'release')
        expect(tv1, f'{name} answered with {mode}: and released', key(1, 2))
        if mode == 'close':
            check_seen(f'{name} answered with close: one more session, with only _sessionStart',
                       len(tv1.setup) == 2 and tv1.setup[1] == ['_sessionStart'], tv1.setup)
        else:
            check_seen(f'{name} answered with {mode}: one session', len(tv1.setup) == 1, tv1.setup)
        p.stop()
    setattr(tv1, attr, usual)


# =========================================================================
# Power commands: dead and closed sessions, an unknown state, no Apple TV
# =========================================================================
SLEEP, WAKE = 12, 13
SENDS = {'PowerOn': WAKE, 'PowerOff': SLEEP}
MAC = ''  # of each group its own: they run side by side


def attention(e):
    return e and e[0] == 'FetchAttentionState'


def tap(code):
    return key(code, 1), key(code, 2)


def power(command, action='tap', port=None, **more):
    p.send(command, action=action, host='127.0.0.1', port=port or tv1.port, **more)


def quiet(tv, name, timeout=0.3):
    e = tv.next_event(timeout)
    check_seen(name, e is None, e)


def log_count(text):
    p.log.flush()
    with open(p.log_path) as f:
        return f.read().count(text)


def closed_port():
    with socket.socket() as free:
        free.bind(('127.0.0.1', 0))
        return free.getsockname()[1]


def packets():
    """Magic packets for MAC since the last call; None when this test may not listen on port 9"""
    if not wol_sock:
        return None
    n = 0
    while True:
        try:
            n += wol_sock.recv(200) == b'\xff' * 6 + bytes.fromhex(MAC.replace(':', '')) * 16
        except OSError:
            return n


def woken(name, times):
    """Wake-on-LAN went out this many times since the plugin started"""
    wait_for(lambda: log_count('Wake-on-LAN sent') >= times, 1.0 if times else 0.1)
    n = log_count('Wake-on-LAN sent')
    got = packets()
    check_seen(name, n == times and got in (None, 3 * times), (n, got))


def faults(*rules):
    """Each rule (command, HID code or None, button state or None, fault) works once, in this order"""
    left = list(rules)

    def fault(cmd, content):
        if left and cmd == left[0][0] and left[0][1] in (None, content.get('_hidC')) and left[0][2] in (None, content.get('_hBtS')):
            return left.pop(0)[3]
    return fault


def fresh_plugin(state=3, connected=True):
    """The plugin started again, tv1 in this power state"""
    global p
    p = start()
    tv1.fault, tv1.refuse, tv1.attention_state = None, False, state
    drain(tv1)
    if connected:
        on_tv1('Select')
        expect(tv1, 'power: connected', session, *tap(6))
    packets()


# A session that works: the command once, no other session, from every state
def power_working():
    fresh_plugin()
    n = tv1.sessions
    for state in (3, 1, 2):
        for command, code in SENDS.items():
            tv1.attention_state = state
            power(command)
            expect(tv1, f'{command} in state {state}: one press and release', *tap(code))
    for state, code in ((3, SLEEP), (1, WAKE), (2, SLEEP), (4, SLEEP)):
        tv1.attention_state = state
        power('PowerToggle')
        expect(tv1, f'PowerToggle in state {state}', attention, *tap(code))
    for command in ('PowerOn', 'PowerOff', 'PowerToggle'):
        power(command, 'repeat')
        power(command, 'release')
    quiet(tv1, 'repeats and releases of a power button send nothing')
    check_seen('power commands use the open session', tv1.sessions == n, tv1.sessions - n)
    woken('a session that works: no Wake-on-LAN', 0)
    p.stop()


# A dead session: the command arrives once, in a new one; the other Apple TV gets nothing of it
def power_dead():
    fresh_plugin()
    p.send('Select', host='localhost', port=tv2.port)
    expect(tv2, 'the other Apple TV is connected', session, *tap(6), timeout=4.0)
    for command, code, state in (('PowerOn', WAKE, 1), ('PowerOff', SLEEP, 3)):
        tv1.attention_state = state
        tv1.die()
        n, t0 = tv1.sessions, time.time()
        power(command, mac=MAC)
        p.send('Home', host='localhost', port=tv2.port)
        expect(tv1, f'{command} over a dead session arrives in a new one', session, *tap(code), timeout=6.0)
        took = time.time() - t0
        expect(tv2, f'{command} over a dead session: the other Apple TV gets just its own key', *tap(7), timeout=6.0)
        print(f'       ({command} took {took:.1f} s, the key of the other Apple TV {time.time() - t0:.1f} s)')
        quiet(tv1, f'{command} over a dead session arrives once')
        check_seen(f'{command} over a dead session: one new session', tv1.sessions == n + 1, tv1.sessions - n)
        if command == 'PowerOn':
            woken('PowerOn over a dead session also sends Wake-on-LAN', 1)
    packets()
    check_seen('PowerOff over a dead session sends no Wake-on-LAN', log_count('Wake-on-LAN sent') == 1, log_count('Wake-on-LAN sent'))
    for state, code in ((3, SLEEP), (1, WAKE)):
        tv1.attention_state = state
        tv1.die()
        power('PowerToggle')
        expect(tv1, f'PowerToggle over a dead session, state {state}', session, attention, *tap(code), timeout=6.0)
    quiet(tv2, 'the other Apple TV got nothing more')
    p.stop()


# The answer gets lost or the session closes at the press or the release: the same command again
def power_answer_lost(command, code):
    fresh_plugin(3 if code == SLEEP else 1)
    for btn, fault in ((1, 'close'), (2, 'close'), (1, 'none'), (2, 'none')):
        where = f"{command}, {'press' if btn == 1 else 'release'} arrived, {'session closed' if fault == 'close' else 'answer lost'}"
        tv1.fault = faults(('_hidC', code, btn, fault))
        n = tv1.sessions
        power(command)
        first = tap(code)[:btn]
        expect(tv1, f'{where}: the same command again in a new session', *first, session, *tap(code), timeout=6.0)
        quiet(tv1, f'{where}: and no more')
        check_seen(f'{where}: the state is as asked', tv1.attention_state == (1 if code == SLEEP else 3), tv1.attention_state)
        check_seen(f'{where}: one new session', tv1.sessions == n + 1, tv1.sessions - n)
    p.stop()


# PowerToggle decides once: a retry sends the same, though the Apple TV has already changed state
def power_toggle_once(state, code):
    fresh_plugin(state)
    for btn in (1, 2):
        tv1.attention_state = state
        tv1.fault = faults(('_hidC', code, btn, 'none'))
        power('PowerToggle')
        expect(tv1, f'PowerToggle in state {state}, answer {btn} lost: the same command again, without asking again',
               attention, *tap(code)[:btn], session, *tap(code), timeout=6.0)
        quiet(tv1, f'PowerToggle in state {state}, answer {btn} lost: and no more')
    p.stop()


# An unknown state: Wake first, then the opposite of the last command that was acknowledged
def power_unknown(fault):
    fresh_plugin(1)

    def unknown(cmd, content, fault=fault):
        return fault if cmd == 'FetchAttentionState' else None
    tv1.fault = unknown
    ask = {'error': [attention], 'none': [attention, session, attention], 'close': [attention, session, attention, session]}[fault]
    power('PowerToggle')
    expect(tv1, f'state query, {fault}: the first PowerToggle never sends Sleep', *ask, *tap(WAKE), timeout=6.0)
    power('PowerToggle')
    expect(tv1, f'state query, {fault}: the second one does', *ask, *tap(SLEEP), timeout=6.0)
    power('PowerOn')
    expect(tv1, f'state query, {fault}: PowerOn does not need it', *tap(WAKE), timeout=6.0)
    power('PowerToggle')
    expect(tv1, f'state query, {fault}: PowerToggle after PowerOn sends Sleep', *ask, *tap(SLEEP), timeout=6.0)
    if fault == 'error':
        # declined, then never acknowledged: neither counts as the last command
        tv1.fault = lambda cmd, content: 'error'
        power('PowerOn')
        expect(tv1, 'a declined PowerOn is not sent again', *tap(WAKE))
        check('a declined command is logged', wait_for(lambda: p.logged('declined PowerOn')))
        tv1.fault = unknown
        power('PowerToggle')
        expect(tv1, 'a declined PowerOn is not remembered: PowerToggle sends Wake', *ask, *tap(WAKE))
        tv1.fault = lambda cmd, content: 'close' if cmd == '_hidC' else None
        power('PowerOff')
        expect(tv1, 'PowerOff that is never acknowledged: tried twice', key(SLEEP, 1), session, key(SLEEP, 1), timeout=6.0)
        quiet(tv1, 'PowerOff that is never acknowledged: not a third time', 1.0)
        tv1.fault = unknown
        power('PowerToggle')
        expect(tv1, 'an unacknowledged PowerOff is not remembered: PowerToggle sends Sleep', session, *ask, *tap(SLEEP), timeout=6.0)
    p.stop()


# The retry fails too: logged, and nothing of it is left for the next command
def power_retry_fails(command, code):
    for how in ('no answer', 'closed', 'refused'):
        fresh_plugin()
        name = f'{command}, retry fails ({how})'
        if how == 'refused':
            tv1.die()
            tv1.refuse = True
        else:
            tv1.fault = lambda cmd, content: ('none' if how == 'no answer' else 'close') if cmd == '_hidC' else None
        power(command, mac=MAC)
        check(f'{name}: logged', wait_for(lambda: p.logged(f'{command} not acknowledged'), 9.0))
        if how != 'refused':
            expect(tv1, f'{name}: tried twice', key(code, 1), session, key(code, 1))
        quiet(tv1, f'{name}: then it stops')
        woken(f'{name}: Wake-on-LAN {"once" if code == WAKE else "never"}', 1 if code == WAKE else 0)
        tv1.fault, tv1.refuse = None, False
        n = tv1.sessions
        power(command)
        expect(tv1, f'{name}: the next one works at once', session, *tap(code))
        on_tv1('DirectionUp', 'press')
        on_tv1('DirectionUp', 'release')
        expect(tv1, f'{name}: and so does a held key', *tap(1))
        check_seen(f'{name}: in one new session', tv1.sessions == n + 1, tv1.sessions - n)
        p.stop()


# No Apple TV there: Wake-on-LAN for PowerOn and PowerToggle, never for PowerOff
def power_unreachable():
    nobody = closed_port()
    for command, times in (('PowerOn', 1), ('PowerToggle', 1), ('PowerOff', 0)):
        fresh_plugin(connected=False)
        power(command, port=nobody, mac=MAC)
        check(f'{command}, unreachable: logged', wait_for(lambda: p.logged(f'{command} not acknowledged'), 4.0))
        woken(f'{command}, unreachable: Wake-on-LAN {times} times', times)
        p.stop()
    fresh_plugin(connected=False)
    power('PowerOn', port=nobody)
    check('PowerOn, unreachable, no MAC: logged', wait_for(lambda: p.logged('no MAC known'), 4.0))
    p.stop()


# The pause after a failed connection holds up other keys, not power
def power_pause():
    fresh_plugin(connected=False)
    nobody = closed_port()
    for command, code in SENDS.items():
        power(command, port=nobody)
        on_tv1('Select')
        quiet(tv1, f'{command}: a key in the pause is still dropped')
        power(command)
        expect(tv1, f'{command} in the pause gets through', session, *tap(code))
        p.send('Disconnect', host='127.0.0.1', port=tv1.port)
    check('daemon exits cleanly after the power tests', p.stop() == 0)


# Each group in a process of its own, with its own plugin and Apple TVs that know the pairings made above:
# most of the time goes to waiting for an answer that does not come
def run_group(number, group, args):
    """In the child process: the exit status is the number of checks that failed"""
    global WORK, MAC, tv1, tv2, wol_sock
    MAC = f'02:00:00:00:00:{number:02x}'
    data, WORK = os.path.join(WORK, 'data'), os.path.join(WORK, f'power{number}')
    shutil.copytree(data, os.path.join(WORK, 'data'), dirs_exist_ok=True)
    fakes = []
    for tv in (tv1, tv2):
        fake = FakeAppleTV(pin=tv.pin, atv_id=tv.atv_id.decode())
        fake.sk, fake.pk, fake.paired_clients = tv.sk, tv.pk, tv.paired_clients
        fakes.append(fake)
    tv1, tv2 = fakes
    try:
        wol_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        wol_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)  # every group gets the broadcasts
        wol_sock.bind(('', 9))
        wol_sock.setblocking(False)
    except OSError:
        wol_sock = None
    failures.clear()
    group(*args)
    return len(failures)


groups = [(power_working, ()), (power_dead, ()), (power_unreachable, ()), (power_pause, ())]
groups += [(g, item) for g in (power_answer_lost, power_retry_fails) for item in SENDS.items()]
groups += [(power_toggle_once, item) for item in ((3, SLEEP), (1, WAKE))]
groups += [(power_unknown, (fault,)) for fault in ('error', 'none', 'close')]
children = []
for number, (group, args) in enumerate(groups, 1):
    out = os.path.join(WORK, f'power{number}.log')
    sys.stdout.flush()
    pid = os.fork()
    if pid == 0:
        status = 99
        try:
            sys.stdout = sys.stderr = open(out, 'w')
            status = run_group(number, group, args)
        except Exception:
            traceback.print_exc()
        finally:
            sys.stdout.flush()
            if p.proc.poll() is None:
                p.proc.kill()
            os._exit(min(status, 99))
    children.append((pid, f'{group.__name__}{args}', out))
for pid, name, out in children:
    status = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
    with open(out) as f:
        print(f'{name}:\n{f.read()}', end='')
    check(name, status == 0)

if failures:
    print(f'FAILED ({len(failures)}): {failures}')
    sys.exit(1)
print('[+] All fake Apple TV E2E checks passed')
