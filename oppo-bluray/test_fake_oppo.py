#!/usr/bin/env python3
"""Host test for oppo-bluray: fake OPPO/Magnetar TCP servers and FakeHub.
Usage: test_fake_oppo.py <binary> <work dir>"""
import json, os, queue, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class FakeHub:
    def __init__(self, work, api_port):
        self.sock_path = os.path.join(work, "hub.sock")
        try: os.unlink(self.sock_path)
        except OSError: pass
        self.inventory, self.reports, self.lock, self._stop = [], [], threading.Lock(), False
        self._dgram = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self._dgram.bind(self.sock_path)
        self._dgram.settimeout(0.2)
        hub_ref = self
        class H(BaseHTTPRequestHandler):
            def do_GET(self):
                body = json.dumps({"devices": hub_ref.inventory}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            def log_message(self, *a): pass
        self._http = ThreadingHTTPServer(("127.0.0.1", api_port), H)
        threading.Thread(target=self._http.serve_forever, daemon=True).start()
        threading.Thread(target=self._read_dgrams, daemon=True).start()
    def _read_dgrams(self):
        while not self._stop:
            try: data = self._dgram.recv(65536)
            except socket.timeout: continue
            except OSError: break
            try: msg = json.loads(data.decode())
            except ValueError: continue
            if "reporter" in msg:
                with self.lock: self.reports.append(msg)
    def close(self):
        self._stop = True
        try: self._http.shutdown(); self._http.server_close()
        except OSError: pass
        try: self._dgram.close()
        except OSError: pass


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
        self.custom_replies = {}
        self.power_on = True
        self.silent = False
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
        if self.silent:
            return
        if self.reply_delay_s > 0:
            time.sleep(self.reply_delay_s)
        if code in self.custom_replies:
            msg = self.custom_replies[code]
        elif code in self.error_on:
            msg = f"@ER {code} INVALID"
        elif code == "QPW":
            pstate = "ON" if self.power_on else "OFF"
            msg = f"@QPW OK {pstate}" if self.framing == "udp20x" else f"@OK {pstate}"
        else:
            if code == "PON":
                self.power_on = True
            elif code == "POF":
                self.power_on = False
            elif code == "POW":
                self.power_on = not self.power_on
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


# Verify manifest.json commands and events match expectations
manifest = json.load(open(os.path.join(HERE, "manifest.json"), encoding="utf-8"))
dev_def = manifest["device_definition"]
manifest_cmds = [c["name"] for c in dev_def.get("default_commands", []) + dev_def.get("optional_commands", [])]
check("manifest command list matches EXPECTED_CODES", set(manifest_cmds) == set(EXPECTED_CODES.keys()))
check("manifest includes optional mac config field",
      any(f.get("key") == "mac" for f in dev_def.get("config_fields", [])))
check("manifest subscribes to config_changed and command_sent events",
      set(manifest.get("events", [])) >= {"config_changed", "command_sent"})

os.makedirs(WORK, exist_ok=True)
hub = FakeHub(WORK, 18089)


def state_of(report, device):
    for s in report.get("states", []):
        if s.get("device") == device:
            return s
    return None


def wait_report(pred, timeout=5.0, since=0):
    end = time.time() + timeout
    while time.time() < end:
        with hub.lock:
            for r in hub.reports[since:]:
                if pred(r):
                    return r
        time.sleep(0.05)
    return None


udp20x = FakePlayer(18123, "udp20x")
bdp = FakePlayer(48360, "bdp")
magnetar = FakePlayer(8102, "magnetar")
late_port = 18124
offline_port = 18199

hub.inventory = [
    {"id": "10", "name": "OPPO UDP-203", "plugin": "oppo-bluray", "stateSource": "plugin",
     "config": {"host": "127.0.0.1", "port": 18123}},
    {"id": "11", "name": "Offline OPPO", "plugin": "oppo-bluray", "stateSource": "plugin",
     "config": {"host": "127.0.0.1", "port": offline_port}},
    {"id": "12", "name": "Unreported OPPO", "plugin": "oppo-bluray",
     "config": {"host": "127.0.0.1", "port": 48360}},
    {"id": "13", "name": "Late Boot OPPO", "plugin": "oppo-bluray", "stateSource": "plugin",
     "config": {"host": "127.0.0.1", "port": late_port}},
]

p = Plugin(BIN, WORK, "oppo-bluray", env_extra={"HARMONY_HUB_SOCKET": hub.sock_path})
cfg_udp = {"host": "127.0.0.1", "port": 18123}
cfg_bdp = {"host": "127.0.0.1", "port": 48360}
cfg_mag = {"host": "127.0.0.1", "port": 8102}
cfg_off = {"host": "127.0.0.1", "port": offline_port, "mac": "AA:BB:CC:DD:EE:FF"}
late_player = None

try:
    # 1. Startup two-way state reporting via FakeHub inventory & QPW
    r = wait_report(lambda rep: state_of(rep, "10") and state_of(rep, "10").get("power") == "on", 5.0)
    check("startup state reports power on from #QPW (@QPW OK ON)", r is not None)
    if r:
        s11 = state_of(r, "11")
        s13 = state_of(r, "13")
        check("offline player reported unavailable/unknown",
              s11 is not None and s11.get("available") is False and s11.get("power") == "unknown")
        check("late-boot player initially reported unavailable",
              s13 is not None and s13.get("available") is False)
        check("device without stateSource=plugin is omitted from reports", state_of(r, "12") is None)

    # 2. Player offline at startup recovers automatically once reachable (without commands)
    with hub.lock:
        mark = len(hub.reports)
    late_player = FakePlayer(late_port, "udp20x")
    r_late = wait_report(lambda rep: state_of(rep, "13") and state_of(rep, "13").get("available") is True
                         and state_of(rep, "13").get("power") == "on", 4.0, mark)
    check("player off at startup recovers automatically when it comes online", r_late is not None)

    # 3. Player that drops connection and returns recovers automatically
    with hub.lock:
        mark = len(hub.reports)
    late_player.enabled = False
    late_player.close_clients()
    r_drop = wait_report(lambda rep: state_of(rep, "13") and state_of(rep, "13").get("available") is False, 3.0, mark)
    with hub.lock:
        mark2 = len(hub.reports)
    late_player.enabled = True
    r_back = wait_report(lambda rep: state_of(rep, "13") and state_of(rep, "13").get("available") is True
                          and state_of(rep, "13").get("power") == "on", 4.0, mark2)
    check("player that disconnects and returns recovers automatically", r_drop is not None and r_back is not None)

    # 3b. Player that stops answering while keeping TCP open is marked unavailable and recovers
    with hub.lock:
        mark = len(hub.reports)
    late_player.silent = True
    r_silent = wait_report(lambda rep: state_of(rep, "13") and state_of(rep, "13").get("available") is False, 6.5, mark)
    with hub.lock:
        mark2 = len(hub.reports)
    late_player.silent = False
    late_player.close_clients()
    r_unmute = wait_report(lambda rep: state_of(rep, "13") and state_of(rep, "13").get("available") is True and state_of(rep, "13").get("power") == "on", 4.0, mark2)
    check("player that stops answering while socket stays open becomes unavailable and recovers", r_silent is not None and r_unmute is not None)

    # 4. PowerOff / PowerOn transitions update reported state
    with hub.lock:
        mark = len(hub.reports)
    p.send("PowerOff", device_id="10", config=cfg_udp)
    r_off = wait_report(lambda rep: state_of(rep, "10") and state_of(rep, "10").get("power") == "off", 5.0, mark)
    check("PowerOff updates reported state to power off (@QPW OK OFF)", r_off is not None)

    with hub.lock:
        mark = len(hub.reports)
    p.send("PowerOn", device_id="10", config=cfg_udp)
    r_on = wait_report(lambda rep: state_of(rep, "10") and state_of(rep, "10").get("power") == "on", 5.0, mark)
    check("PowerOn updates reported state back to power on (@QPW OK ON)", r_on is not None)

    # 5. PureAudio returning bare @OK OFF does NOT mark the player as off
    udp20x.drain()
    udp20x.custom_replies["PUR"] = "@OK OFF"
    p.send("PureAudio", device_id="10", config=cfg_udp)
    pur_cmd = udp20x.next_cmd(1.5)
    time.sleep(0.6)
    udp20x.custom_replies.pop("PUR", None)
    with hub.lock:
        latest_10 = state_of(hub.reports[-1], "10") if hub.reports else None
    check("PureAudio answered with @OK OFF keeps reported power on",
          pur_cmd == "#PUR\r" and latest_10 is not None and latest_10.get("power") == "on")

    # 6. External infrared command_sent event updates changed state AND reports unchanged state once
    udp20x.power_on = False
    with hub.lock:
        mark = len(hub.reports)
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ev_sock:
        ev_sock.sendto(json.dumps({
            "event": "command_sent",
            "data": {"device": "10", "command": "PowerOff", "power": "off", "transport": "ir"}
        }).encode(), p.sock)
    r_ir = wait_report(lambda rep: state_of(rep, "10") and state_of(rep, "10").get("power") == "off", 4.0, mark)
    check("external IR command_sent event updates changed power state to off", r_ir is not None)

    # Same state ("off") after another IR command_sent still emits a report once (~0.8s in tests)
    time.sleep(0.3)
    with hub.lock:
        mark = len(hub.reports)
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ev_sock:
        ev_sock.sendto(json.dumps({
            "event": "command_sent",
            "data": {"device": "10", "command": "PowerOff", "power": "off", "transport": "ir"}
        }).encode(), p.sock)
    r_same = wait_report(lambda rep: state_of(rep, "10") and state_of(rep, "10").get("power") == "off", 3.0, mark)
    check("command_sent event with unchanged state still reports once", r_same is not None)
    udp20x.power_on = True

    # 7. config_changed event reloads inventory immediately
    hub.inventory = hub.inventory + [
        {"id": "22", "name": "Magnetar", "plugin": "oppo-bluray", "stateSource": "plugin",
         "config": {"host": "127.0.0.1", "port": 8102}}
    ]
    with hub.lock:
        mark = len(hub.reports)
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ev_sock:
        ev_sock.sendto(json.dumps({"event": "config_changed", "data": {"files": ["devices"]}}).encode(), p.sock)
    r_cfg = wait_report(lambda rep: state_of(rep, "22") and state_of(rep, "22").get("power") == "on", 4.0, mark)
    check("config_changed reloads inventory and reports new Magnetar device", r_cfg is not None)

    # 8. All 46 manifest commands map to exact OPPO codes (including Yellow -> YLW, Input -> INP)
    udp20x.drain()
    all_ok = True
    for name, code in EXPECTED_CODES.items():
        p.send(name, device_id="10", config=cfg_udp)
        got = udp20x.next_cmd(1.5)
        if got != f"#{code}\r":
            print(f"[-] mismatch for {name}: expected #{code}\\r, got {got!r}")
            all_ok = False
        if code in ("PON", "POF", "POW"):
            q = udp20x.next_cmd(2.0)
            if q != "#QPW\r":
                print(f"[-] expected follow-up #QPW\\r after {name}, got {q!r}")
                all_ok = False
    check("all 46 commands send expected #<CODE>\\r on UDP-20X", all_ok)

    # 9. BDP framing: REMOTE <CODE> without line end on port 48360
    p.send("Eject", config=cfg_bdp)
    check("BDP port 48360 sends REMOTE EJT without line end", bdp.next_cmd(2.0) == "REMOTE EJT")

    # 10. Magnetar framing: #<CODE>\r\n on port 8102
    magnetar.drain()
    p.send("Play", config=cfg_mag)
    check("Magnetar port 8102 sends #PLA\\r\\n", magnetar.next_cmd(1.5) == "#PLA\r\n")

    # 11. Repeat/release behavior: VolumeUp repeats, release sends nothing extra
    udp20x.drain()
    for act in ("press", "repeat", "repeat", "release"):
        p.send("VolumeUp", act, device_id="10", config=cfg_udp)
    vups = [udp20x.next_cmd(1.0) for _ in range(3)]
    check("VolumeUp press + 2 repeats -> 3 #VUP\\r and nothing on release",
          vups == ["#VUP\r"] * 3 and udp20x.next_cmd(0.4) is None)

    # 12. Slow player pacing: rapid commands wait for player's response
    udp20x.drain()
    udp20x.reply_delay_s = 0.25
    t0 = time.monotonic()
    for cmd in ("DirectionDown", "DirectionDown", "Select"):
        p.send(cmd, device_id="10", config=cfg_udp)
    got_seq = [udp20x.next_cmd(2.0) for _ in range(3)]
    elapsed = time.monotonic() - t0
    udp20x.reply_delay_s = 0.0
    check("rapid commands wait for slow player response",
          got_seq == ["#NDN\r", "#NDN\r", "#SEL\r"] and elapsed >= 0.45)

    # 13. Idle keep-alive (#QPW\r) fires at -DKEEPALIVE_INTERVAL_MS=2000
    udp20x.drain()
    check("idle keep-alive sends #QPW\\r", udp20x.next_cmd(3.2) == "#QPW\r")

    # 14. Offline player A does not block online player B
    p.send("Play", device_id="11", config=cfg_off)
    time.sleep(0.1)
    udp20x.drain()
    p.send("Pause", device_id="10", config=cfg_udp)
    check("offline player A does not block online player B", udp20x.next_cmd(1.5) == "#PAU\r")

    # 15. PowerOff cancels active PowerOn WoL retry loop
    p.send("PowerOn", device_id="11", config=cfg_off)
    time.sleep(0.2)
    p.send("PowerOff", device_id="11", config=cfg_off)
    wol_player = FakePlayer(offline_port, "udp20x")
    time.sleep(1.3)
    check("PowerOff cancels pending PowerOn WoL retries", wol_player.next_cmd(0.4) != "#PON\r")
    wol_player.stop()

    # 16. @ER on PowerOn fails immediately without WoL retries
    udp20x.drain()
    udp20x.error_on.add("PON")
    p.send("PowerOn", device_id="10", config=cfg_udp)
    first_pon = udp20x.next_cmd(1.5)
    retry_pon = udp20x.next_cmd(1.4)
    udp20x.error_on.clear()
    check("@ER on PowerOn does not retry PON", first_pon == "#PON\r" and retry_pon is None)
finally:
    rc = p.stop()
    if late_player:
        late_player.stop()
    udp20x.stop()
    bdp.stop()
    magnetar.stop()
    hub.close()

check("plugin exits cleanly on SIGTERM", rc == 0)
print("oppo-bluray: %s" % ("all passed" if not failures else "%d FAILED" % len(failures)))
sys.exit(1 if failures else 0)
