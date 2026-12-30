#!/usr/bin/env python3
"""Host test for oppo-bluray: fake OPPO/Magnetar TCP servers and Hub datagrams.
Usage: test_fake_oppo.py <binary> <work dir>"""
import json, os, queue, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__))

EXPECTED_CODES = {
    "PowerOn": "PON", "PowerOff": "POF", "PowerToggle": "POW",
    "Play": "PLA", "Pause": "PAU", "Stop": "STP",
    "Next": "NXT", "Previous": "PRE", "FastForward": "FWD", "Rewind": "REV",
    "Eject": "EJT", "Home": "HOM", "TopMenu": "TTL", "PopUpMenu": "MNU",
    "Return": "RET", "DirectionUp": "NUP", "DirectionDown": "NDN",
    "DirectionLeft": "NLT", "DirectionRight": "NRT", "Select": "SEL",
    "Info": "OSD", "Audio": "AUD", "Subtitle": "SUB", "Setup": "SET",
    "VolumeUp": "VUP", "VolumeDown": "VDN", "Mute": "MUT",
    "Input": "INP", "Resolution": "HDM", "HDR": "HDR",
    "Dimmer": "DIM", "PureAudio": "PUR",
    "Red": "RED", "Green": "GRN", "Yellow": "YLW", "Blue": "BLU",
    "Number0": "NU0", "Number1": "NU1", "Number2": "NU2", "Number3": "NU3",
    "Number4": "NU4", "Number5": "NU5", "Number6": "NU6", "Number7": "NU7",
    "Number8": "NU8", "Number9": "NU9",
}


class FakePlayer:
    def __init__(self, port, framing="udp20x"):
        self.port = port
        self.framing = framing
        self.received = queue.Queue()
        self.connections = 0
        self.reply_delay_s = 0.0
        self.error_on = set()
        self.enabled = True
        self._stop = False
        self._clients = []
        self._lock = threading.Lock()
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind(('127.0.0.1', port))
        self._srv.listen(8)
        self._srv.settimeout(0.2)
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while not self._stop:
            try:
                conn, _ = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            if not self.enabled:
                conn.close()
                continue
            with self._lock:
                self.connections += 1
                self._clients.append(conn)
            threading.Thread(target=self._client_loop, args=(conn,), daemon=True).start()

    def _respond(self, conn, code):
        if self.reply_delay_s > 0:
            time.sleep(self.reply_delay_s)
        if code in self.error_on:
            msg = f"@ER {code} INVALID"
        elif code == "QPW":
            msg = "@OK ON"
        else:
            msg = f"@OK {code}"
        end = "\r\n" if self.framing == "magnetar" else "\r"
        try:
            conn.sendall((msg + end).encode("ascii"))
        except OSError:
            pass

    def _client_loop(self, conn):
        conn.settimeout(0.2)
        buf = b""
        while not self._stop:
            try:
                data = conn.recv(1024)
                if not data:
                    break
                buf += data
                if self.framing == "bdp":
                    while len(buf) >= 10 and buf.startswith(b"REMOTE "):
                        raw = buf[:10].decode("ascii", errors="replace")
                        buf = buf[10:]
                        self.received.put(raw)
                        self._respond(conn, raw[7:])
                elif self.framing == "magnetar":
                    while b"\r\n" in buf:
                        line, buf = buf.split(b"\r\n", 1)
                        raw = line.decode("ascii", errors="replace") + "\r\n"
                        self.received.put(raw)
                        code = line.decode("ascii", errors="replace").lstrip("#")
                        self._respond(conn, code)
                else:
                    while b"\r" in buf:
                        line, buf = buf.split(b"\r", 1)
                        raw = line.decode("ascii", errors="replace") + "\r"
                        self.received.put(raw)
                        code = line.decode("ascii", errors="replace").lstrip("#")
                        self._respond(conn, code)
            except socket.timeout:
                continue
            except OSError:
                break
        try:
            conn.close()
        except OSError:
            pass

    def next_cmd(self, timeout=1.5):
        try:
            return self.received.get(timeout=timeout)
        except queue.Empty:
            return None

    def drain(self):
        while not self.received.empty():
            try:
                self.received.get_nowait()
            except queue.Empty:
                break

    def close_clients(self):
        with self._lock:
            for c in self._clients:
                try:
                    c.close()
                except OSError:
                    pass
            self._clients.clear()

    def stop(self):
        self._stop = True
        self.close_clients()
        try:
            self._srv.close()
        except OSError:
            pass


# Verify manifest.json commands match EXPECTED_CODES (Point 3)
manifest = json.load(open(os.path.join(HERE, "manifest.json"), encoding="utf-8"))
dev_def = manifest["device_definition"]
manifest_cmds = [c["name"] for c in dev_def.get("default_commands", []) + dev_def.get("optional_commands", [])]
check("manifest command list matches EXPECTED_CODES", set(manifest_cmds) == set(EXPECTED_CODES.keys()))
check("manifest includes optional mac config field",
      any(f.get("key") == "mac" for f in dev_def.get("config_fields", [])))

udp20x = FakePlayer(18123, "udp20x")
bdp = FakePlayer(48360, "bdp")
magnetar = FakePlayer(8102, "magnetar")
offline_port = 18199

p = Plugin(BIN, WORK, "oppo-bluray")
cfg_udp = {"host": "127.0.0.1", "port": 18123}
cfg_bdp = {"host": "127.0.0.1", "port": 48360}
cfg_mag = {"host": "127.0.0.1", "port": 8102}
cfg_off = {"host": "127.0.0.1", "port": offline_port, "mac": "AA:BB:CC:DD:EE:FF"}

try:
    # 1. All 46 manifest commands map to exact OPPO codes (including Yellow -> YLW, Input -> INP)
    all_ok = True
    for name, code in EXPECTED_CODES.items():
        p.send(name, config=cfg_udp)
        got = udp20x.next_cmd(1.5)
        if got != f"#{code}\r":
            print(f"[-] mismatch for {name}: expected #{code}\\r, got {got!r}")
            all_ok = False
    check("all 46 commands send expected #<CODE>\\r on UDP-20X", all_ok)
    check("single persistent TCP connection reused across all 46 commands", udp20x.connections == 1)

    # 2. BDP framing: REMOTE <CODE> without line end on port 48360
    p.send("Eject", config=cfg_bdp)
    check("BDP port 48360 sends REMOTE EJT without line end", bdp.next_cmd(1.5) == "REMOTE EJT")

    # 3. Magnetar framing: #<CODE>\r\n on port 8102
    p.send("Play", config=cfg_mag)
    check("Magnetar port 8102 sends #PLA\\r\\n", magnetar.next_cmd(1.5) == "#PLA\r\n")

    # 4. Repeat/release behavior: VolumeUp repeats, release sends nothing extra
    udp20x.drain()
    for act in ("press", "repeat", "repeat", "release"):
        p.send("VolumeUp", act, config=cfg_udp)
    vups = [udp20x.next_cmd(1.0) for _ in range(3)]
    check("VolumeUp press + 2 repeats -> 3 #VUP\\r and nothing on release",
          vups == ["#VUP\r"] * 3 and udp20x.next_cmd(0.4) is None)

    # 5. Slow player pacing: rapid commands wait for player's response
    udp20x.drain()
    udp20x.reply_delay_s = 0.25
    t0 = time.monotonic()
    for cmd in ("DirectionDown", "DirectionDown", "Select"):
        p.send(cmd, config=cfg_udp)
    got_seq = [udp20x.next_cmd(2.0) for _ in range(3)]
    elapsed = time.monotonic() - t0
    udp20x.reply_delay_s = 0.0
    check("rapid commands wait for slow player response",
          got_seq == ["#NDN\r", "#NDN\r", "#SEL\r"] and elapsed >= 0.45)

    # 6. Idle keep-alive (#QPW\r) fires at -DKEEPALIVE_INTERVAL_MS=2000
    udp20x.drain()
    check("idle keep-alive sends #QPW\\r", udp20x.next_cmd(3.2) == "#QPW\r")

    # 7. Point 5: offline player A does not block online player B
    p.send("Play", config=cfg_off)
    time.sleep(0.1)
    udp20x.drain()
    p.send("Pause", config=cfg_udp)
    check("offline player A does not block online player B", udp20x.next_cmd(1.5) == "#PAU\r")

    # 8. Point 1: PowerOff cancels active PowerOn WoL retry loop
    p.send("PowerOn", config=cfg_off)
    time.sleep(0.2)
    p.send("PowerOff", config=cfg_off)
    late_player = FakePlayer(offline_port, "udp20x")
    time.sleep(1.3)
    check("PowerOff cancels pending PowerOn WoL retries", late_player.next_cmd(0.4) is None)
    late_player.stop()

    # 9. Point 2: @ER on PowerOn fails immediately without WoL retries
    udp20x.drain()
    udp20x.error_on.add("PON")
    p.send("PowerOn", config=cfg_udp)
    first_pon = udp20x.next_cmd(1.5)
    retry_pon = udp20x.next_cmd(1.4)
    udp20x.error_on.clear()
    check("@ER on PowerOn does not retry PON", first_pon == "#PON\r" and retry_pon is None)
finally:
    rc = p.stop()
    udp20x.stop()
    bdp.stop()
    magnetar.stop()

check("plugin exits cleanly on SIGTERM", rc == 0)
print("oppo-bluray: %s" % ("all passed" if not failures else "%d FAILED" % len(failures)))
sys.exit(1 if failures else 0)
