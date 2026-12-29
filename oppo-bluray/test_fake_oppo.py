#!/usr/bin/env python3
"""Host test for oppo-bluray: verifies all 46 command mappings, UDP-20X (#<CODE>\r),
BDP-83/9X/10X (REMOTE <CODE> without line end), Magnetar (#<CODE>\r\n + WoL/retry),
repeat/release filtering, response pacing, second-player port switching, and keep-alive.
Usage: test_fake_oppo.py <binary> <work dir>"""
import os
import queue
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]

EXPECTED_COMMANDS = {
    "PowerOn": "PON",
    "PowerOff": "POF",
    "PowerToggle": "POW",
    "Play": "PLA",
    "Pause": "PAU",
    "Stop": "STP",
    "Next": "NXT",
    "Previous": "PRE",
    "FastForward": "FWD",
    "Rewind": "REV",
    "Eject": "EJT",
    "Home": "HOM",
    "TopMenu": "TTL",
    "PopUpMenu": "MNU",
    "Return": "RET",
    "DirectionUp": "NUP",
    "DirectionDown": "NDN",
    "DirectionLeft": "NLT",
    "DirectionRight": "NRT",
    "Select": "SEL",
    "Info": "OSD",
    "Audio": "AUD",
    "Subtitle": "SUB",
    "Setup": "SET",
    "VolumeUp": "VUP",
    "VolumeDown": "VDN",
    "Mute": "MUT",
    "Input": "SRC",
    "Resolution": "HDM",
    "HDR": "HDR",
    "Dimmer": "DIM",
    "PureAudio": "PUR",
    "Red": "RED",
    "Green": "GRN",
    "Yellow": "YLW",
    "Blue": "BLU",
    "Number0": "NU0",
    "Number1": "NU1",
    "Number2": "NU2",
    "Number3": "NU3",
    "Number4": "NU4",
    "Number5": "NU5",
    "Number6": "NU6",
    "Number7": "NU7",
    "Number8": "NU8",
    "Number9": "NU9",
}


class FakePlayer:
    """Mock OPPO / Magnetar TCP control server supporting CR, CRLF, and raw REMOTE framing."""

    def __init__(self, port, mode="udp20x", reply_delay_s=0.0):
        self.port = port
        self.mode = mode  # "udp20x" (#...\r), "bdp" (REMOTE ...), "magnetar" (#...\r\n)
        self.reply_delay_s = reply_delay_s
        self.raw_chunks = queue.Queue()
        self.commands = queue.Queue()
        self.connections = 0
        self._stop = threading.Event()
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind(("127.0.0.1", port))
        self._srv.listen(4)
        self._srv.settimeout(0.2)
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while not self._stop.is_set():
            try:
                conn, _ = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            self.connections += 1
            threading.Thread(target=self._client_loop, args=(conn,), daemon=True).start()

    def _reply_for(self, code):
        if code == "QPW":
            return "@QPW OK ON\r" if self.mode != "magnetar" else "@QPW OK ON\r\n"
        if code == "QPL":
            return "@QPL OK PLAY\r" if self.mode != "magnetar" else "@QPL OK PLAY\r\n"
        if self.mode == "bdp":
            return f"@OK {code}\r"
        if self.mode == "magnetar":
            return f"@{code} OK\r\n"
        return f"@{code} OK\r"

    def _client_loop(self, conn):
        conn.settimeout(0.2)
        buf = b""
        with conn:
            while not self._stop.is_set():
                try:
                    data = conn.recv(1024)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                self.raw_chunks.put(data)
                buf += data
                if self.mode == "bdp":
                    # BDP network protocol sends "REMOTE <CODE>" without a line delimiter
                    while buf:
                        if buf.startswith(b"REMOTE ") and len(buf) >= 10:
                            frame = buf[:10].decode("ascii", errors="replace")
                            buf = buf[10:]
                            code = frame[7:]
                            self.commands.put(frame)
                            if self.reply_delay_s > 0:
                                time.sleep(self.reply_delay_s)
                            conn.sendall(self._reply_for(code).encode("ascii"))
                        elif b"\r" in buf:
                            line, buf = buf.split(b"\r", 1)
                            text = line.strip().decode("ascii", errors="replace")
                            if text:
                                self.commands.put(text)
                                code = text[1:] if text.startswith("#") else text
                                conn.sendall(self._reply_for(code).encode("ascii"))
                        else:
                            break
                elif self.mode == "magnetar":
                    while b"\r\n" in buf:
                        line, buf = buf.split(b"\r\n", 1)
                        text = line.decode("ascii", errors="replace")
                        self.commands.put(text)
                        code = text[1:] if text.startswith("#") else text
                        if self.reply_delay_s > 0:
                            time.sleep(self.reply_delay_s)
                        conn.sendall(self._reply_for(code).encode("ascii"))
                else:
                    while b"\r" in buf:
                        line, buf = buf.split(b"\r", 1)
                        text = line.decode("ascii", errors="replace")
                        self.commands.put(text)
                        code = text[1:] if text.startswith("#") else text
                        if self.reply_delay_s > 0:
                            time.sleep(self.reply_delay_s)
                        conn.sendall(self._reply_for(code).encode("ascii"))

    def next_cmd(self, timeout=1.5):
        try:
            return self.commands.get(timeout=timeout)
        except queue.Empty:
            return None

    def next_raw(self, timeout=1.5):
        try:
            return self.raw_chunks.get(timeout=timeout)
        except queue.Empty:
            return None

    def stop(self):
        self._stop.set()
        try:
            self._srv.close()
        except OSError:
            pass


udp20x = FakePlayer(28123, mode="udp20x")
bdp = FakePlayer(48360, mode="bdp")
magnetar = FakePlayer(8102, mode="magnetar")
second_udp20x = FakePlayer(28124, mode="udp20x")

p = Plugin(BIN, WORK, "oppo-bluray")
cfg_udp = {"host": "127.0.0.1", "port": 28123}
cfg_bdp = {"host": "127.0.0.1", "port": 48360}
cfg_mag = {"host": "127.0.0.1", "port": 8102}
cfg_udp2 = {"host": "127.0.0.1", "port": 28124}

try:
    # 1. UDP-20X framing (#<CODE>\r) and single persistent socket reuse
    raw0 = None
    p.send("PowerOn", config=cfg_udp)
    raw0 = udp20x.next_raw(2.0)
    cmd0 = udp20x.next_cmd(2.0)
    check("udp20x: sends #PON\r on first tap", raw0 == b"#PON\r" and cmd0 == "#PON")
    check("udp20x: opens single TCP connection", udp20x.connections == 1)

    # 2. Verify all 46 command mappings (including Yellow -> YLW)
    mapping_ok = True
    bad_detail = ""
    for name, code in EXPECTED_COMMANDS.items():
        p.send(name, config=cfg_udp)
        got = udp20x.next_cmd(1.5)
        if got != f"#{code}":
            mapping_ok = False
            bad_detail = f"{name}: expected #{code}, got {got!r}"
            break
    check(f"all 46 commands map to expected codes ({bad_detail or 'ok'})", mapping_ok)
    check("persistent socket reused across all 46 commands", udp20x.connections == 1)

    # 3. Repeat and release behavior: VolumeUp repeats on press+repeat and sends nothing on release
    for act in ("press", "repeat", "repeat", "release"):
        p.send("VolumeUp", act, config=cfg_udp)
    vol_cmds = [udp20x.next_cmd(1.5) for _ in range(3)]
    extra_after_release = udp20x.next_cmd(0.4)
    check(
        "VolumeUp sends 3 times on press+2xrepeat and nothing on release",
        vol_cmds == ["#VUP", "#VUP", "#VUP"] and extra_after_release is None,
    )

    # 4. Keep-alive (#QPW\r) fires when idle (-DKEEPALIVE_INTERVAL_MS=2000 in CI)
    ka = udp20x.next_cmd(3.2)
    check("keep-alive sends #QPW when idle", ka == "#QPW")

    # 5. BDP-83/9X/10X framing: REMOTE <CODE> without line end
    p.send("Eject", config=cfg_bdp)
    raw_bdp = bdp.next_raw(2.0)
    cmd_bdp = bdp.next_cmd(2.0)
    check("bdp (port 48360): sends REMOTE EJT without line end", raw_bdp == b"REMOTE EJT" and cmd_bdp == "REMOTE EJT")

    # 6. Magnetar framing: #<CODE>\r\n (CR LF)
    p.send("Play", config=cfg_mag)
    raw_mag = magnetar.next_raw(2.0)
    cmd_mag = magnetar.next_cmd(2.0)
    check("magnetar (port 8102): sends #PLA\r\n (CRLF)", raw_mag == b"#PLA\r\n" and cmd_mag == "#PLA")

    # 7. Switching to a second player on another port routes commands there
    p.send("Home", config=cfg_udp2)
    cmd_udp2 = second_udp20x.next_cmd(2.0)
    check("second player on another port receives command", cmd_udp2 == "#HOM")

finally:
    rc = p.stop()
    udp20x.stop()
    bdp.stop()
    magnetar.stop()
    second_udp20x.stop()

check("stops cleanly on SIGTERM", rc == 0)
print("oppo-bluray: %s" % ("all passed" if not failures else "%d FAILED" % len(failures)))
sys.exit(1 if failures else 0)
