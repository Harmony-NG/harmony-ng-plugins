#!/usr/bin/env python3
"""Host end-to-end tests for switch-pro against a fake hub_btstack SOCK_SEQPACKET peer.

Usage: test_fake_switch_pro.py <switch_pro binary> <work dir>
"""
import os
import signal
import socket
import struct
import subprocess
import sys
import time

HDR_FMT = '<BBHHH'
HDR_LEN = 8
IPC_VERSION = 1

MSG_CONNECTED = 0x01
MSG_DISCONNECTED = 0x02
MSG_OUTPUT_REPORT = 0x03
MSG_COMMAND = 0x05
MSG_INPUT_REPORT = 0x10

ACTION_TAP = 0
ACTION_PRESS = 1
ACTION_RELEASE = 2

NEUTRAL_STICKS = bytes([0x00, 0x08, 0x80, 0x00, 0x08, 0x80])

# Expected (byte_offset_in_report, mask) for all 22 hardware buttons
BUTTON_BITS = {
    'Y': (4, 0x01), 'X': (4, 0x02), 'B': (4, 0x04), 'A': (4, 0x08),
    'RSR': (4, 0x10), 'RSL': (4, 0x20), 'R': (4, 0x40), 'ZR': (4, 0x80),
    'Minus': (5, 0x01), 'Plus': (5, 0x02), 'RStick': (5, 0x04), 'LStick': (5, 0x08),
    'Home': (5, 0x10), 'Capture': (5, 0x20),
    'Down': (6, 0x01), 'Up': (6, 0x02), 'Right': (6, 0x04), 'Left': (6, 0x08),
    'LSR': (6, 0x10), 'LSL': (6, 0x20), 'L': (6, 0x40), 'ZL': (6, 0x80),
}


def pack_msg(mtype, cid, payload=b'', flags=0, version=IPC_VERSION):
    return struct.pack(HDR_FMT, version, mtype, cid, flags, len(payload)) + payload


def unpack_msg(data):
    assert len(data) >= HDR_LEN, f'short frame: {len(data)}'
    ver, mtype, cid, flags, plen = struct.unpack(HDR_FMT, data[:HDR_LEN])
    assert len(data) == HDR_LEN + plen, f'length mismatch: {len(data)} != {HDR_LEN + plen}'
    return ver, mtype, cid, flags, data[HDR_LEN:]


def wait_sock(path, timeout=3.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(path):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            try:
                s.connect(path)
                s.settimeout(1.0)
                return s
            except OSError:
                s.close()
        time.sleep(0.02)
    raise RuntimeError(f'timed out waiting for {path}')


def recv_until(sock, pred, timeout=1.5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        sock.settimeout(max(0.05, deadline - time.monotonic()))
        try:
            data = sock.recv(256)
        except socket.timeout:
            continue
        assert data, 'unexpected EOF from switch_pro'
        ver, mtype, cid, flags, payload = unpack_msg(data)
        assert ver == IPC_VERSION
        if pred(mtype, cid, payload):
            return mtype, cid, payload
    raise AssertionError('timed out waiting for expected frame')


def make_subcmd(subcmd, args=b''):
    pkt = bytearray(12 + len(args))
    pkt[0] = 0xA2
    pkt[1] = 0x01
    pkt[11] = subcmd
    pkt[12:] = args
    return bytes(pkt)


def crc8(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc


def main():
    if len(sys.argv) < 3:
        print('usage: test_fake_switch_pro.py <binary> <work_dir>', file=sys.stderr)
        sys.exit(2)

    binary, work = sys.argv[1], sys.argv[2]
    os.makedirs(work, exist_ok=True)
    sock_path = os.path.join(work, 'switch-pro.hid.sock')
    log_path = os.path.join(work, 'plugin.log')
    if os.path.exists(sock_path):
        os.unlink(sock_path)

    env = os.environ.copy()
    env['HARMONY_HID_SOCKET'] = sock_path
    env['HARMONY_PLUGIN_ID'] = 'switch-pro'

    log_f = open(log_path, 'w', encoding='utf-8')
    proc = subprocess.Popen([binary], env=env, stdout=log_f, stderr=subprocess.STDOUT)
    c1 = c2 = None
    try:
        c1 = wait_sock(sock_path)
        cid1 = 0x0041
        host1 = bytes([0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01])
        local1 = bytes([0x10, 0x20, 0x30, 0x40, 0x50, 0x60])

        # 1. CONNECTED starts periodic 0x30 streaming with centered sticks
        c1.send(pack_msg(MSG_CONNECTED, cid1, host1 + local1))
        _, _, r1 = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and len(p) == 50 and p[1] == 0x30)
        assert r1[0] == 0xA1 and r1[3] == 0x90
        assert r1[4:7] == b'\x00\x00\x00'
        assert r1[7:13] == NEUTRAL_STICKS
        _, _, r2 = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30)
        assert ((r2[2] - r1[2]) & 0xFF) >= 1, 'timer byte did not advance'

        # 2. Handshake OUTPUT_REPORT subcommands
        # 0x02 device info
        c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(0x02)))
        _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == 0x02)
        assert rep[14] == 0x82 and rep[16:20] == bytes([0x03, 0x8B, 0x03, 0x02])
        assert rep[20:26] == local1
        assert rep[26:28] == bytes([0x01, 0x01])

        # 0x10 SPI flash calibration read (stick cal 0x603D, 18 bytes)
        c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(0x10, struct.pack('<IB', 0x603D, 18))))
        _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == 0x10)
        assert rep[14] == 0x90 and rep[20] == 18
        assert rep[21] == 0xBA and rep[38] == 0x5E

        # 0x10 SPI colors (0x6050, 12 bytes)
        c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(0x10, struct.pack('<IB', 0x6050, 12))))
        _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == 0x10 and rep_addr_is(p, 0x6050))
        assert rep[14] == 0x90 and rep[20] == 12
        assert rep[21] == 0x32 and rep[24] == 0xE6 and rep[27] == 0x32

        # 0x03 set report mode, 0x04 trigger elapsed, 0x08 shipment, 0x30 player LEDs, 0x48 rumble, 0x50 voltage
        for sub, args, want_ack in [
            (0x03, b'\x30', 0x80),
            (0x04, b'', 0x83),
            (0x08, b'\x00', 0x80),
            (0x30, b'\x01', 0x80),
            (0x48, b'\x01', 0x80),
            (0x50, b'', 0xD0),
            (0x21, b'\x00', 0xA0),
        ]:
            c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(sub, args)))
            _, _, rep = recv_until(c1, lambda t, c, p, s=sub: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == s)
            assert rep[14] == want_ack, f'subcmd 0x{sub:02x}: expected ack 0x{want_ack:02x}, got 0x{rep[14]:02x}'
            if sub == 0x21:
                assert rep[49] == crc8(rep[16:49])

        # 0x40 enable IMU -> verify 0x30 reports carry resting IMU payload
        c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(0x40, b'\x01')))
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == 0x40)
        _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[14] == 0x75)
        assert rep[49] == 0xFF

        # 0x10 rumble-only output report produces no 0x21 reply
        c1.send(pack_msg(MSG_OUTPUT_REPORT, cid1, bytes([0xA2, 0x10]) + bytes(10)))

        # 3. Every hardware button: press -> check exact bit -> release -> check neutral
        for name, (off, mask) in BUTTON_BITS.items():
            # Exercise case-insensitivity on a couple of names
            wire_name = name.lower() if name in ('Up', 'Home') else name
            c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_PRESS]) + wire_name.encode()))
            _, _, rep = recv_until(c1, lambda t, c, p, o=off, m=mask: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[o] & m) == m)
            assert rep[7:13] == NEUTRAL_STICKS
            c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_RELEASE]) + wire_name.encode()))
            _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[4:7] == b'\x00\x00\x00')
            assert rep[7:13] == NEUTRAL_STICKS

        # 4. TAP auto-releases without an explicit RELEASE
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_TAP]) + b'A'))
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[4] & 0x08) == 0x08)
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[4:7] == b'\x00\x00\x00')

        # 5. LR pairing combo presses L and R simultaneously and auto-releases on TAP
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_TAP]) + b'LR'))
        _, _, rep = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[4] & 0x40) and (p[6] & 0x40))
        assert rep[7:13] == NEUTRAL_STICKS
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[4:7] == b'\x00\x00\x00')

        # 6. Sleep macro: Home held -> Home released -> A pressed -> A released
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_TAP]) + b'Sleep'))
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[5] & 0x10) == 0x10)
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[4:7] == b'\x00\x00\x00')
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[4] & 0x08) == 0x08)
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and p[4:7] == b'\x00\x00\x00')

        # 7. Multi-adapter isolation: second client with identical cid=0x0041 and distinct local_addr
        c2 = wait_sock(sock_path)
        local2 = bytes([0x66, 0x55, 0x44, 0x33, 0x22, 0x11])
        c2.send(pack_msg(MSG_CONNECTED, cid1, host1 + local2))
        c2.send(pack_msg(MSG_OUTPUT_REPORT, cid1, make_subcmd(0x02)))
        _, _, rep2 = recv_until(c2, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x21 and p[15] == 0x02)
        assert rep2[20:26] == local2
        # Hold B on c2, verify c1 stays neutral
        c2.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_PRESS]) + b'B'))
        recv_until(c2, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[4] & 0x04) == 0x04)
        _, _, r1_clean = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30)
        assert r1_clean[4:7] == b'\x00\x00\x00'

        # Close c2 -> c1 keeps streaming unaffected
        c2.close()
        c2 = None
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30)

        # 8. Malformed frames never crash or wedge the daemon
        c1.send(b'\x01\x02')  # truncated header
        c1.send(pack_msg(MSG_COMMAND, cid1, b'', version=99))  # bad version
        c1.send(pack_msg(0x04, cid1, b'\xa2\x01'))  # reserved opcode
        c1.send(pack_msg(MSG_COMMAND, 0x9999, bytes([ACTION_TAP]) + b'A'))  # unknown cid
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_TAP]) + b'NoSuchKey'))  # unknown key
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([9]) + b'A'))  # invalid action
        # Verify c1 still responds normally after garbage
        c1.send(pack_msg(MSG_COMMAND, cid1, bytes([ACTION_TAP]) + b'X'))
        recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30 and (p[4] & 0x02) == 0x02)

        # 9. DISCONNECTED stops streaming and resets state on reconnect
        c1.send(pack_msg(MSG_DISCONNECTED, cid1))
        time.sleep(0.08)
        # Drain any in-flight packet then verify quiet
        c1.settimeout(0.05)
        while True:
            try:
                c1.recv(256)
            except socket.timeout:
                break
        c1.settimeout(0.15)
        try:
            extra = c1.recv(256)
            raise AssertionError(f'unexpected report after DISCONNECTED: {extra.hex()}')
        except socket.timeout:
            pass

        # Reconnect same cid -> imu_enabled reset to False
        c1.send(pack_msg(MSG_CONNECTED, cid1, host1 + local1))
        _, _, r_re = recv_until(c1, lambda t, c, p: t == MSG_INPUT_REPORT and c == cid1 and p[1] == 0x30)
        assert r_re[14] == 0x00 and r_re[4:7] == b'\x00\x00\x00'

        c1.close()
        c1 = None

        # 10. Clean SIGTERM shutdown unlinks socket and exits 0
        proc.send_signal(signal.SIGTERM)
        rc = proc.wait(timeout=3.0)
        assert rc == 0, f'expected clean exit 0 on SIGTERM, got {rc}'
        assert not os.path.exists(sock_path), 'socket file was not unlinked on exit'
        print('[+] switch-pro fake hub_btstack E2E tests passed')
    finally:
        if c1 is not None:
            c1.close()
        if c2 is not None:
            c2.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                proc.kill()
        log_f.close()


def rep_addr_is(p, addr):
    return len(p) >= 21 and struct.unpack('<I', p[16:20])[0] == addr


if __name__ == '__main__':
    main()
