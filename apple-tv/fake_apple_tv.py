"""A fake Apple TV (Companion Link) and a fake mDNS responder on 127.0.0.1, for the host tests of apple-tv.
Only the Python 3 standard library."""
import hashlib
import hmac
import os
import queue
import secrets
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import check  # noqa: E402


def check_seen(name, cond, seen):
    """check(), naming what the fake Apple TV received when it fails"""
    check(name if cond else f'{name} (got {seen})', cond)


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
        if -1 <= obj <= 39:
            return bytes([0x08 + obj])  # 0x07 is -1
        # the sizes are signed: a request with number 255 in one byte gets an answer with number -1
        size = next(n for n in range(4) if -1 << (8 << n) - 1 <= obj < 1 << (8 << n) - 1)
        return bytes([0x30 + size]) + obj.to_bytes(1 << size, 'little', signed=True)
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
        if 0x07 <= t <= 0x2F:
            return t - 0x08, pos
        if 0x30 <= t <= 0x33:
            n = 1 << (t - 0x30)
            v = int.from_bytes(data[pos:pos + n], 'little', signed=True)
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
        if 0xD0 <= t <= 0xDE:
            items = []
            for _ in range(t - 0xD0):
                v, pos = parse(pos)
                items.append(v)
            return items, pos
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
    def __init__(self, pin='1234', atv_id='ATV-FAKE-01', port=0, address='127.0.0.1'):
        self.pin = pin
        self.atv_id = atv_id.encode()
        self.sk = secrets.token_bytes(32)
        self.pk = ed_pubkey(self.sk)
        self.paired_clients = {}  # client_id -> client_ltpk
        self.attention_state = 3  # 3 = Awake, 1 = Asleep
        self.mcc_error = False  # answer _mcc with an error (_em), as with no app playing
        self.sysinfo = 'big'  # the answer to _systemInfo: big (6970 bytes, as tvOS 27), error, none or close
        self.numbers = []  # (session, message, number) of all that came in
        self.stale = False  # before each answer: a refusal with the number of the request before it
        self.unsigned = False  # write the number of an answer in the smallest unsigned size
        self.sysinfos = []  # contents of the _systemInfo received (not in events)
        self.tvrc = 'ok'  # the answer to TVRCSessionStart: ok, error, none, close, late (after 1.5 s), or deaf (none, also later in this session)
        self.forget = False  # as if the last TVRCSessionStart had never come, once
        self.setup = []  # per session the messages that open it, in order
        self.sessions = 0  # sessions opened with Pair-Verify
        self.push = None  # push(name, content, pieces, pause): an event in the last session
        self.before_answer = None  # called with the command, before it is answered
        self.fault = None  # fault(cmd, content): after it took effect, answer with error, none or close
        self.refuse = False  # close every new connection at once
        self.refused = []  # when that happened
        self.dead = set()  # connections on which nothing arrives any more, though they look open
        self.hang = False  # take new connections and never say anything on them
        self.late = 0.0  # a pause before each answer of Pair-Verify
        self.subscribed = []  # push() of the sessions that asked for TVSystemStatus
        self.interests = []  # everything that sessions asked for with _interest
        self.show_delay = 0.0  # after Wake or Sleep: until the event that shows it; None: no such event
        self.keys_change = True  # Wake and Sleep work
        self.events = queue.Queue()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((address, port))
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
                self.refused.append(time.monotonic())
                c.close()
                continue
            self.conns.append(c)
            if self.hang:
                self.dead.add(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def die(self):
        self.dead.update(self.conns)

    def close_all(self):
        """The connections close, as in a restart"""
        for c in self.conns:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def set_state(self, state, tell=True):
        """The power state changes, as with its own remote"""
        self.attention_state = state
        if tell:
            for push in list(self.subscribed):
                push('TVSystemStatus', {} if state is None else {'state': state})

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
        introduced = tvrc_open = deaf = False

        def send_enc(msg, pieces=1, pause=0.0):
            """Encrypted message, sent in pieces with a pause between them"""
            if self.stale and msg['_t'] == 3 and '_em' not in msg:
                send_enc({'_t': 3, '_x': msg['_x'] - 1, '_c': {}, '_em': 'refused'})
            plain = opack_pack(msg)
            if self.unsigned and msg['_t'] == 3 and msg['_x'] > 39:
                n = 1 if msg['_x'] < 1 << 8 else 2 if msg['_x'] < 1 << 16 else 4
                number = bytes([0x30 + n // 2]) + msg['_x'].to_bytes(n, 'little')
                plain = plain.replace(b'\x42_x' + opack_pack(msg['_x']), b'\x42_x' + number, 1)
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
                if push in self.subscribed:
                    self.subscribed.remove(push)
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
                if self.late:
                    time.sleep(self.late)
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
                self.numbers.append((self.sessions, cmd, xid))
                content = req.get('_c', {})
                if self.forget:
                    self.forget = tvrc_open = False
                    self.subscribed.clear()
                if cmd in ('_systemInfo', '_sessionStart', 'TVRCSessionStart'):
                    self.setup[-1].append(cmd)
                if cmd == 'TVRCSessionStart':
                    if self.tvrc == 'close':
                        return
                    deaf = deaf or self.tvrc == 'deaf'
                    if deaf or self.tvrc == 'none':
                        continue
                    if self.tvrc == 'late':
                        def opens(xid=xid):
                            nonlocal tvrc_open
                            tvrc_open = True
                            send_enc({'_t': 3, '_x': xid, '_c': {'ProtocolVersionKey': '1.2'}})
                        threading.Timer(1.5, opens).start()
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
                if cmd == '_interest':
                    self.interests += content.get('_regEvents', [])
                    if 'TVSystemStatus' in content.get('_regEvents', []) and tvrc_open:
                        self.subscribed.append(push)
                    continue  # an event: no answer
                self.events.put((cmd, content))
                if self.before_answer:
                    self.before_answer(cmd)
                if cmd == 'FetchAttentionState' and not tvrc_open:
                    continue

                resp_c = {}
                if cmd == '_sessionStart':
                    resp_c = {'_sid': remote_sid}
                elif cmd == 'FetchAttentionState':
                    resp_c = {} if self.attention_state is None else {'state': self.attention_state}
                elif cmd == '_hidC':
                    state = {12: 1, 13: 3}.get(content.get('_hidC'))
                    if state and self.keys_change and content.get('_hBtS') == 2:
                        if self.show_delay:
                            threading.Timer(self.show_delay, self.set_state, (state,)).start()
                        elif self.attention_state != state:
                            self.set_state(state, tell=self.show_delay is not None)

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
