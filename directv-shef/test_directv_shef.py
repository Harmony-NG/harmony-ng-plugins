#!/usr/bin/env python3
"""Self-contained host test suite for the Harmony-NG DIRECTV SHEF plugin.

Spins up:
  1. A mock DIRECTV SHEF 2.5 HTTP server (ThreadingHTTPServer on 127.0.0.1:0)
     simulating standalone receivers, HS17 Genie 2 + C71KW Gemini clients,
     headless HS17 (HTTP 500 on /tv/getTuned for clientAddr=0), SHEF offset bugs,
     UTF-8/escaped metadata, and slow/hanging polls.
  2. A mock Harmony-NG Hub (/api/status, /api/inventory via HARMONY_HUB_API_PORT
     and AF_UNIX SOCK_DGRAM via HARMONY_HUB_SOCKET).

Usage:
  python3 test_directv_shef.py [path/to/directv_shef_host] [work_dir]
"""

import http.server
import json
import os
import queue
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BIN = os.path.join(SCRIPT_DIR, "bin", "directv_shef_host")
MANIFEST_PATH = os.path.join(SCRIPT_DIR, "manifest.json")
STATUS_PATH = "/tmp/plugins/directv-shef.status"

failures = []


def check(name, cond, detail=""):
    if cond:
        print(f"  PASS {name}")
    else:
        msg = f"{name} ({detail})" if detail else name
        print(f"  FAIL {msg}")
        failures.append(msg)


def wait_for(pred, timeout=8.0, interval=0.05):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        val = pred()
        if val:
            return val
        time.sleep(interval)
    return pred()


def unused_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class MockShefServer:
    """Simulates a DIRECTV SHEF 2.5 receiver / HS17 Genie 2 server."""

    def __init__(self):
        self.lock = threading.Lock()
        self.mode = 0
        self.headless_hs17 = False
        self.locations = [
            {"clientAddr": "0", "locationName": "GENIE2"},
            {"clientAddr": "AC919B15F871", "locationName": "LIVING RM DTV"},
        ]
        self.tuned_payload = {
            "callsign": "ESPNHD",
            "date": "20261225",
            "duration": 7200,
            "episodeTitle": "SportsCenter Live",
            "isOffAir": False,
            "isPclocked": 3,
            "isPpv": False,
            "isRecording": False,
            "isVod": False,
            "major": 206,
            "minor": 65535,
            "offset": 41853,
            "programId": "12345678",
            "rating": "TV-PG",
            "startTime": int(time.time()) - 1200,
            "stationId": 2100001,
            "title": "SportsCenter",
            "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
        }
        self.key_events = queue.Queue()
        self.tune_events = queue.Queue()
        self.tuned_polls = 0
        self.mode_polls = 0
        self.mode_poll_events = queue.Queue()
        self.slow_poll = False
        self.poll_entered = threading.Event()
        self.slow_poll_release = threading.Event()
        self.chunked = False
        self.key_delay = 0.0
        self.drop_key_conn = False
        self.key_http_code = 200
        self.key_resp_override = None
        self.mode_delay_once = 0.0
        self.mode_fail_count = 0
        self.mode_by_client = {}
        self.tuned_by_client = {}

        shef = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def send_json(self, code, obj):
                body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
                try:
                    with shef.lock:
                        use_chunked = shef.chunked
                    self.send_response(code)
                    self.send_header("Content-Type", "application/json; charset=utf-8")
                    if use_chunked:
                        self.send_header("Transfer-Encoding", "chunked")
                        self.send_header("Connection", "close")
                        self.end_headers()
                        mid = max(1, len(body) // 2)
                        for part in (body[:mid], body[mid:]):
                            self.wfile.write(f"{len(part):x}\r\n".encode("ascii") + part + b"\r\n")
                        self.wfile.write(b"0\r\n\r\n")
                    else:
                        self.send_header("Content-Length", str(len(body)))
                        self.send_header("Connection", "close")
                        self.end_headers()
                        self.wfile.write(body)
                except OSError:
                    pass

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)
                client_addr = qs.get("clientAddr", [None])[0]
                now = time.monotonic()

                if parsed.path == "/info/getVersion":
                    self.send_json(200, {
                        "accessCardId": "0224-2135-0673",
                        "receiverId": "0288 8542 1831",
                        "stbSoftwareVersion": "0x181a",
                        "systemTime": int(time.time()),
                        "version": "2.5",
                        "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/info/getVersion"},
                    })
                    return

                if parsed.path == "/info/getLocations":
                    with shef.lock:
                        locs = list(shef.locations)
                    self.send_json(200, {
                        "locations": locs,
                        "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/info/getLocations"},
                    })
                    return

                if parsed.path == "/info/mode":
                    if shef.slow_poll:
                        shef.poll_entered.set()
                        shef.slow_poll_release.wait(timeout=3.5)
                    with shef.lock:
                        shef.mode_polls += 1
                        shef.mode_poll_events.put((client_addr, now))
                        delay = shef.mode_delay_once
                        if delay > 0:
                            shef.mode_delay_once = 0.0
                        fail_n = shef.mode_fail_count
                        if fail_n > 0:
                            shef.mode_fail_count -= 1
                        mode = shef.mode_by_client.get(client_addr, shef.mode)
                    if delay > 0:
                        time.sleep(delay)
                    if fail_n > 0:
                        try:
                            self.connection.close()
                        except OSError:
                            pass
                        return
                    self.send_json(200, {
                        "mode": mode,
                        "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/info/mode"},
                    })
                    return

                if parsed.path == "/tv/getTuned":
                    if shef.slow_poll:
                        shef.poll_entered.set()
                        shef.slow_poll_release.wait(timeout=3.5)
                    with shef.lock:
                        shef.tuned_polls += 1
                        headless = shef.headless_hs17
                        payload = dict(shef.tuned_by_client.get(client_addr, shef.tuned_payload))
                    if headless and client_addr in (None, "", "0"):
                        self.send_json(500, {
                            "status": {"code": 500, "commandResult": 1, "msg": "Internal Error.", "query": "/tv/getTuned"}
                        })
                        return
                    self.send_json(200, payload)
                    return

                if parsed.path == "/remote/processKey":
                    key = qs.get("key", [None])[0]
                    hold = qs.get("hold", [None])[0]
                    shef.key_events.put((key, hold, client_addr, now))
                    with shef.lock:
                        kdelay = shef.key_delay
                        drop = shef.drop_key_conn
                        kcode = shef.key_http_code
                        kover = shef.key_resp_override
                    if kdelay > 0:
                        time.sleep(kdelay)
                    if drop:
                        try:
                            self.connection.close()
                        except OSError:
                            pass
                        return
                    if kover is not None:
                        self.send_json(kcode, kover)
                        return
                    self.send_json(kcode, {
                        "hold": hold,
                        "key": key,
                        "status": {"code": kcode, "commandResult": 0 if kcode == 200 else 1, "msg": "OK.", "query": "/remote/processKey"},
                    })
                    return

                if parsed.path == "/tv/tune":
                    major = qs.get("major", [None])[0]
                    minor = qs.get("minor", [None])[0]
                    shef.tune_events.put((major, minor, client_addr, now))
                    self.send_json(200, {
                        "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/tune"},
                    })
                    return

                self.send_json(404, {"status": {"code": 404, "commandResult": 1, "msg": "Not Found."}})

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.srv.daemon_threads = True
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def pop_key(self, timeout=2.0):
        try:
            return self.key_events.get(timeout=timeout)
        except queue.Empty:
            return None

    def pop_tune(self, timeout=2.0):
        try:
            return self.tune_events.get(timeout=timeout)
        except queue.Empty:
            return None

    def drain(self):
        while not self.key_events.empty():
            self.key_events.get_nowait()
        while not self.tune_events.empty():
            self.tune_events.get_nowait()
        while not self.mode_poll_events.empty():
            self.mode_poll_events.get_nowait()

    def wait_mode_poll(self, client_addr=None, timeout=3.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            rem = max(0.05, end - time.monotonic())
            try:
                ca, ts = self.mode_poll_events.get(timeout=rem)
            except queue.Empty:
                return None
            if client_addr is None or ca == client_addr:
                return (ca, ts)
        return None

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


class MockHub:
    """Simulates the Harmony-NG Hub HTTP API (/api/status, /api/inventory) and AF_UNIX datagram socket."""

    def __init__(self, work_dir, capabilities=None):
        self.devices = []
        self.capabilities = (
            list(capabilities)
            if capabilities is not None
            else ["device_state", "device_state_media", "plugin_state", "plugin_reply", "plugin_events"]
        )
        self.lock = threading.Lock()
        self.reports = []
        self.report_times = []
        self.replies = {}
        self.utf8_errors = []
        self.inv_delay = 0.0

        hub = self

        class ApiHandler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_GET(self):
                path = urllib.parse.urlparse(self.path).path
                if path == "/api/status":
                    with hub.lock:
                        body = json.dumps({"ok": True, "capabilities": list(hub.capabilities)}).encode("utf-8")
                elif path == "/api/inventory":
                    with hub.lock:
                        dly = hub.inv_delay
                    if dly > 0:
                        time.sleep(dly)
                    with hub.lock:
                        body = json.dumps({"devices": hub.devices, "activities": []}, indent=2).encode("utf-8")
                else:
                    self.send_response(404)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(body)

        self.api_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ApiHandler)
        self.api_srv.daemon_threads = True
        self.api_port = self.api_srv.server_address[1]
        threading.Thread(target=self.api_srv.serve_forever, daemon=True).start()

        self.sock_path = os.path.join(work_dir, "hub.sock")
        if os.path.exists(self.sock_path):
            os.unlink(self.sock_path)
        self.rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.rx.bind(self.sock_path)
        self.rx.settimeout(0.2)
        self._stop = False
        threading.Thread(target=self._recv_loop, daemon=True).start()

    def _recv_loop(self):
        while not self._stop:
            try:
                raw = self.rx.recv(16384)
            except socket.timeout:
                continue
            except OSError:
                return
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError as exc:
                with self.lock:
                    self.utf8_errors.append(str(exc))
                continue
            try:
                msg = json.loads(text)
            except json.JSONDecodeError:
                continue
            with self.lock:
                if "states" in msg:
                    self.reports.append(msg)
                    self.report_times.append(time.monotonic())
                elif "id" in msg:
                    self.replies[msg["id"]] = msg

    def last_state(self, dev_id):
        with self.lock:
            for r in reversed(self.reports):
                for st in r.get("states", []):
                    if st.get("device") == dev_id:
                        return st
        return None

    def find_state_after(self, min_idx, dev_id, pred=None):
        with self.lock:
            for r in reversed(self.reports[min_idx:]):
                for st in r.get("states", []):
                    if st.get("device") == dev_id and (pred is None or pred(st)):
                        return st
        return None

    def report_count(self):
        with self.lock:
            return len(self.reports)

    def find_report_after(self, min_idx, pred=None):
        with self.lock:
            for r in self.reports[min_idx:]:
                if pred is None or pred(r):
                    return r
        return None

    def count_reports_after(self, min_idx, pred=None):
        with self.lock:
            return sum(1 for r in self.reports[min_idx:] if pred is None or pred(r))

    def get_reply(self, req_id, timeout=3.0):
        return wait_for(lambda: self._peek_reply(req_id), timeout=timeout)

    def _peek_reply(self, req_id):
        with self.lock:
            return self.replies.get(req_id)

    def close(self):
        self._stop = True
        self.rx.close()
        self.api_srv.shutdown()
        self.api_srv.server_close()


class PluginRunner:
    """Manages the plugin subprocess, datagram command socket, and pairing status file."""

    def __init__(self, binary, work_dir, hub_sock, hub_api_port, extra_env=None, sock_dir=None):
        self.sock_path = os.path.join(sock_dir or work_dir, "directv-shef.sock")
        if os.path.exists(self.sock_path):
            os.unlink(self.sock_path)
        self.data_dir = os.path.join(work_dir, "data")
        os.makedirs(self.data_dir, exist_ok=True)
        self.log_path = os.path.join(work_dir, "plugin.log")
        self.log_file = open(self.log_path, "w", encoding="utf-8")
        env = dict(
            os.environ,
            HARMONY_PLUGIN_DATA=self.data_dir,
            HARMONY_HUB_SOCKET=hub_sock,
            HARMONY_HUB_API_PORT=str(hub_api_port),
        )
        if extra_env:
            env.update(extra_env)
        self.proc = subprocess.Popen(
            [binary, self.sock_path],
            env=env,
            stdout=self.log_file,
            stderr=subprocess.STDOUT,
        )
        if not wait_for(lambda: os.path.exists(self.sock_path), timeout=5.0):
            raise RuntimeError("plugin did not create command socket in time")
        self._seq = 0

    def send_raw(self, msg):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(json.dumps(msg).encode("utf-8"), self.sock_path)
        s.close()

    def send(self, command, action="tap", device_id="dtv1", config=None, **extra):
        self._seq += 1
        msg = {
            "plugin_id": "directv-shef",
            "device_id": device_id,
            "command": command,
            "action": action,
            "ts": int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000),
        }
        if config is not None:
            msg["config"] = config
        msg.update(extra)
        self.send_raw(msg)

    def clear_status(self):
        try:
            os.unlink(STATUS_PATH)
        except OSError:
            pass

    def read_status(self, timeout=5.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                with open(STATUS_PATH, "r", encoding="utf-8") as f:
                    return json.load(f)
            except (OSError, ValueError):
                time.sleep(0.05)
        return None

    def stop(self):
        if self.proc.poll() is not None:
            return self.proc.returncode, 0.0
        t0 = time.monotonic()
        self.proc.send_signal(signal.SIGTERM)
        try:
            rc = self.proc.wait(timeout=3.0)
            dt = time.monotonic() - t0
            return rc, dt
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=2.0)
            return -1, time.monotonic() - t0

    def close_log(self):
        self.log_file.close()


def media_field(st, key):
    """Access media metadata whether placed directly on state object or under st['media']."""
    if not st:
        return None
    if key in st:
        return st[key]
    if isinstance(st.get("media"), dict) and key in st["media"]:
        return st["media"][key]
    return None


def has_media_field(st, key):
    if not st:
        return False
    if key in st:
        return True
    return isinstance(st.get("media"), dict) and key in st["media"]


def valid_str_field(val, max_bytes):
    if val is None:
        return True
    if not isinstance(val, str):
        return False
    try:
        raw = val.encode("utf-8")
    except UnicodeEncodeError:
        return False
    if len(raw) > max_bytes:
        return False
    if any(ord(c) < 0x20 or 0x7F <= ord(c) <= 0x9F for c in val):
        return False
    return True


def test_manifest():
    print("[*] 1. manifest.json schema validation")
    exists = os.path.isfile(MANIFEST_PATH)
    check("manifest.json exists", exists)
    if not exists:
        return

    size = os.path.getsize(MANIFEST_PATH)
    check(f"manifest.json size < 32 KB ({size} B)", size < 32768)

    with open(MANIFEST_PATH, "r", encoding="utf-8") as f:
        m = json.load(f)

    for req in ("id", "name", "version", "min_harmony_version", "author", "description", "entrypoint", "files"):
        check(f"manifest has '{req}'", bool(m.get(req)))
    check("manifest id == 'directv-shef'", m.get("id") == "directv-shef")
    ver_str = str(m.get("min_harmony_version", ""))
    try:
        ver_tuple = tuple(int(p) for p in ver_str.split("."))
    except ValueError:
        ver_tuple = ()
    check(f"manifest min_harmony_version >= 4.0.1 ({ver_str!r})",
          len(ver_tuple) >= 3 and ver_tuple[:3] >= (4, 0, 1))
    check("manifest platform == 'v4-time64'", m.get("platform") == "v4-time64", repr(m.get("platform")))
    caps = m.get("capabilities", [])
    check("manifest capabilities includes 'media_source'",
          isinstance(caps, list) and "media_source" in caps, repr(caps))
    events = m.get("events", [])
    check("manifest events includes 'config_changed' and 'command_sent'",
          isinstance(events, list) and "config_changed" in events and "command_sent" in events, repr(events))
    check("manifest files includes manifest.json and entrypoint",
          "manifest.json" in m.get("files", []) and m.get("entrypoint") in m.get("files", []))

    pairing = m.get("pairing", {})
    check("manifest pairing block valid (type='listen', requires_host=true)",
          isinstance(pairing, dict) and pairing.get("supported") is True
          and pairing.get("requires_host") is True and pairing.get("type") == "listen",
          str(pairing))

    dd = m.get("device_definition", {})
    check("manifest device_definition has device_type and display_name",
          bool(dd.get("device_type")) and bool(dd.get("display_name")))

    fields = {f.get("key"): f for f in dd.get("config_fields", []) if isinstance(f, dict)}
    check("config_fields has host (string), port (number, default 8080), client_addr (string)",
          fields.get("host", {}).get("type") == "string"
          and fields.get("port", {}).get("type") == "number"
          and fields.get("port", {}).get("default") == 8080
          and fields.get("client_addr", {}).get("type") == "string")

    cmds = dd.get("default_commands", [])
    check(f"default_commands has >= 44 SHEF commands (found {len(cmds)})", len(cmds) >= 44)
    bad_kc = [c for c in cmds if not str(c.get("keyCode", "")).startswith("PLUGIN:directv-shef:")]
    check("all default_commands use PLUGIN:directv-shef:<cmd>", len(bad_kc) == 0, str(bad_kc[:3]))

    # Check that all 44 canonical SHEF remote keys (43 + PlayPause) are covered by name or keyCode suffix
    tokens = set()
    for c in cmds:
        tokens.add(str(c.get("name", "")).lower())
        kc = str(c.get("keyCode", ""))
        if ":" in kc:
            tokens.add(kc.rsplit(":", 1)[-1].lower())

    expected_groups = [
        ("power", {"power", "powertoggle"}),
        ("poweron", {"poweron"}),
        ("poweroff", {"poweroff"}),
        ("format", {"format", "aspect"}),
        ("pause", {"pause"}),
        ("playpause", {"playpause"}),
        ("rew", {"rew", "rewind"}),
        ("replay", {"replay"}),
        ("stop", {"stop"}),
        ("advance", {"advance", "skipforward"}),
        ("ffwd", {"ffwd", "fastforward"}),
        ("record", {"record"}),
        ("play", {"play"}),
        ("guide", {"guide"}),
        ("active", {"active"}),
        ("list", {"list", "dvr"}),
        ("exit", {"exit"}),
        ("back", {"back", "return"}),
        ("menu", {"menu", "home"}),
        ("info", {"info"}),
        ("up", {"up", "directionup"}),
        ("down", {"down", "directiondown"}),
        ("left", {"left", "directionleft"}),
        ("right", {"right", "directionright"}),
        ("select", {"select", "ok", "enter"}),
        ("red", {"red"}),
        ("green", {"green"}),
        ("yellow", {"yellow"}),
        ("blue", {"blue"}),
        ("chanup", {"chanup", "channelup"}),
        ("chandown", {"chandown", "channeldown"}),
        ("prev", {"prev", "prevchannel", "previouschannel", "channelprev"}),
        ("dash", {"dash"}),
        ("enter", {"enter"}),
    ] + [(str(d), {str(d), f"number{d}"}) for d in range(10)]

    missing = [label for label, aliases in expected_groups if not (tokens & aliases)]
    check("all 44 SHEF remote keys (incl. PlayPause) mapped in manifest.json", not missing, f"missing: {missing}")
    check("PlayPause in default_commands",
          any(c.get("name") == "PlayPause" and c.get("keyCode") == "PLUGIN:directv-shef:PlayPause" for c in cmds))


def main():
    binary = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_BIN
    if not os.path.isfile(binary):
        print(f"ERROR: compiled host binary not found: {binary}", file=sys.stderr)
        sys.exit(2)

    test_manifest()

    if len(sys.argv) > 2:
        work_dir = os.path.abspath(sys.argv[2])
        os.makedirs(work_dir, exist_ok=True)
        cleanup_work = False
    else:
        work_dir = tempfile.mkdtemp(prefix="dtv_shef_")
        cleanup_work = True

    sock_dir = tempfile.mkdtemp(prefix="dtv_")
    shef = MockShefServer()
    hub = MockHub(sock_dir)
    dead_port = unused_port()

    # Pre-populate Harmony-NG inventory with devices for all state tests:
    # - dtv_client: Genie/Gemini client (AC919B15F871) with stateSource=plugin
    # - dtv_headless: Headless HS17 (client_addr="0") returning HTTP 500 on /tv/getTuned
    # - dtv_offline: Unreachable port with stateSource=plugin
    # - dtv_assumed: Standalone with stateSource=assumed (must not be reported)
    with hub.lock:
        hub.devices = [
            {
                "id": "dtv_client",
                "name": "Living Room Gemini",
                "plugin": "directv-shef",
                "stateSource": "plugin",
                "config": {
                    "host": "127.0.0.1",
                    "port": shef.port,
                    "client_addr": "ac:91:9b:15:f8:71",
                    "poll_interval": 2,
                },
            },
            {
                "id": "dtv_headless",
                "name": "HS17 Server",
                "plugin": "directv-shef",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "0"},
            },
            {
                "id": "dtv_offline",
                "name": "Offline Receiver",
                "plugin": "directv-shef",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": dead_port, "client_addr": ""},
            },
            {
                "id": "dtv_assumed",
                "name": "Assumed Receiver",
                "plugin": "directv-shef",
                "stateSource": "assumed",
                "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": ""},
            },
        ]

    plugin = None
    plugin2 = None
    hub2 = None
    try:
        plugin = PluginRunner(
            binary,
            work_dir,
            hub.sock_path,
            hub.api_port,
            extra_env={"HARMONY_EVENTS": "config_changed,command_sent"},
            sock_dir=sock_dir,
        )

        # ------------------------------------------------------------------
        # 2. Tap commands (standalone without clientAddr & client with colon-stripped MAC)
        # ------------------------------------------------------------------
        print("[*] 2. Tap command & clientAddr handling")
        shef.drain()

        cfg_standalone_empty = {"host": "127.0.0.1", "port": shef.port, "client_addr": ""}
        plugin.send("Guide", action="tap", id="tap1", device_id="dtv_standalone", config=cfg_standalone_empty)
        ev = shef.pop_key()
        rep = hub.get_reply("tap1")
        check("Guide tap (client_addr='') -> key=guide, hold=keyPress, no clientAddr",
              ev is not None and ev[0] == "guide" and ev[1] == "keyPress" and ev[2] is None, str(ev))
        check("Guide tap reply datagram ok=true", rep is not None and rep.get("ok") is True, str(rep))

        cfg_standalone_zero = {"host": "127.0.0.1", "port": shef.port, "client_addr": "0"}
        plugin.send("Guide", action="tap", id="tap2", device_id="dtv_standalone0", config=cfg_standalone_zero)
        ev = shef.pop_key()
        rep = hub.get_reply("tap2")
        check("Guide tap (client_addr='0') -> key=guide, hold=keyPress, no clientAddr",
              ev is not None and ev[0] == "guide" and ev[1] == "keyPress" and ev[2] is None, str(ev))
        check("Guide tap (client_addr='0') reply ok=true", rep is not None and rep.get("ok") is True, str(rep))

        cfg_client_colon = {"host": "127.0.0.1", "port": shef.port, "client_addr": "ac:91:9b:15:f8:71"}
        plugin.send("Guide", action="tap", id="tap3", device_id="dtv_client", config=cfg_client_colon)
        ev = shef.pop_key()
        rep = hub.get_reply("tap3")
        check("Guide tap (colon MAC) -> clientAddr=AC919B15F871",
              ev is not None and ev[0] == "guide" and ev[1] == "keyPress" and ev[2] == "AC919B15F871", str(ev))
        check("Guide tap (client) reply ok=true", rep is not None and rep.get("ok") is True, str(rep))

        # ------------------------------------------------------------------
        # 3. Single press (keyPress-only), repeatable keys & stale repeat drop
        # ------------------------------------------------------------------
        print("[*] 3. Single press (keyPress-only), repeatable keys & stale repeat drop")
        shef.drain()
        # A normal physical button tap sends press + release: must emit exactly ONE keyPress
        plugin.send("DirectionDown", action="press", id="hold1", config=cfg_standalone_empty)
        ev_press = shef.pop_key()
        rep_press = hub.get_reply("hold1")
        check("DirectionDown press -> key=down, hold=keyPress",
              ev_press is not None and ev_press[0] == "down" and ev_press[1] == "keyPress", str(ev_press))
        check("DirectionDown press reply ok=true", rep_press is not None and rep_press.get("ok") is True, str(rep_press))

        # Held repeatable key sends keyPress on repeat and nothing on release
        plugin.send("DirectionDown", action="repeat", config=cfg_standalone_empty)
        ev_rep = shef.pop_key()
        check("DirectionDown repeat -> key=down, hold=keyPress",
              ev_rep is not None and ev_rep[0] == "down" and ev_rep[1] == "keyPress", str(ev_rep))
        plugin.send("DirectionDown", action="release", id="hold2", config=cfg_standalone_empty)
        check("DirectionDown release -> sends nothing (no keyUp)", shef.pop_key(timeout=0.25) is None)

        # Non-repeatable key (Select / Guide / PowerOn) fires once on press and ignores repeat/release
        plugin.send("Select", action="press", id="sel1", config=cfg_standalone_empty)
        ev_sel = shef.pop_key()
        plugin.send("Select", action="repeat", config=cfg_standalone_empty)
        plugin.send("Select", action="release", config=cfg_standalone_empty)
        check("Select press/repeat/release -> exactly one key=select, hold=keyPress",
              ev_sel is not None and ev_sel[:2] == ("select", "keyPress") and shef.pop_key(timeout=0.25) is None,
              str(ev_sel))

        # Stale repeat dropped
        stale_ts = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 2000
        plugin.send("DirectionLeft", action="repeat", ts=stale_ts, config=cfg_standalone_empty)
        check("Stale repeat (>1000 ms) dropped", shef.pop_key(timeout=0.25) is None)

        # ------------------------------------------------------------------
        # 4. Direct channel tuning (Tune:231, Tune:4-1)
        # ------------------------------------------------------------------
        print("[*] 4. Direct channel tuning")
        shef.drain()
        plugin.send("Tune:231", action="tap", id="tune1", config=cfg_standalone_empty)
        tv = shef.pop_tune()
        rep = hub.get_reply("tune1")
        check("Tune:231 -> /tv/tune?major=231 (no minor, no clientAddr)",
              tv is not None and tv[0] == "231" and tv[1] is None and tv[2] is None, str(tv))
        check("Tune:231 reply ok=true", rep is not None and rep.get("ok") is True, str(rep))

        plugin.send("Tune:4-1", action="tap", id="tune2", config=cfg_client_colon)
        tv = shef.pop_tune()
        rep = hub.get_reply("tune2")
        check("Tune:4-1 (with client) -> /tv/tune?major=4&minor=1&clientAddr=AC919B15F871",
              tv is not None and tv[0] == "4" and tv[1] == "1" and tv[2] == "AC919B15F871", str(tv))
        check("Tune:4-1 reply ok=true", rep is not None and rep.get("ok") is True, str(rep))

        # ------------------------------------------------------------------
        # 5. Pairing / discovery (incl. Point 5 & Smaller Points 3-4)
        # ------------------------------------------------------------------
        print("[*] 5. Pairing / discovery")
        plugin.clear_status()
        with shef.lock:
            shef.locations = [
                {"clientAddr": "0", "locationName": "DVR"},
                {"clientAddr": "AC919B15F871", "locationName": "LIVING RM DTV"},
            ]
        plugin.send(
            "pair",
            action="start_pair",
            host="127.0.0.1",
            port=shef.port,
            config={"host": "127.0.0.1", "port": shef.port},
        )
        st = plugin.read_status(timeout=5.0)
        check("Pairing writes /tmp/plugins/directv-shef.status with ok=true, stage=done",
              st is not None and st.get("ok") is True and st.get("stage") == "done", str(st))
        msg = (st or {}).get("message", "")
        check("Pairing status includes SHEF version 2.5 and discovered 'LIVING RM DTV' AC919B15F871",
              "2.5" in msg and "LIVING RM DTV" in msg and "AC919B15F871" in msg, repr(msg))
        st_cfg = (st or {}).get("config", {})
        check("Discover does NOT auto-fill client_addr (safe for HR34/44/54 + 1 client)",
              isinstance(st_cfg, dict) and "client_addr" not in st_cfg, repr(st_cfg))

        # Discover dead port -> clean "No answer", no "HTTP -1", no "External Device"
        plugin.clear_status()
        plugin.send(
            "pair",
            action="start_pair",
            host="127.0.0.1",
            port=dead_port,
            config={"host": "127.0.0.1", "port": dead_port},
        )
        st_dead = plugin.read_status(timeout=5.0)
        dead_msg = (st_dead or {}).get("message", "")
        check("Discover dead port -> 'No answer' without 'HTTP -1' or 'External Device'",
              st_dead is not None and st_dead.get("ok") is False
              and "No answer" in dead_msg
              and "HTTP -1" not in dead_msg
              and "External Device" not in dead_msg,
              repr(dead_msg))

        # Discover 12 clients -> truncation notice "(+N more)"
        with shef.lock:
            shef.locations = [
                {"clientAddr": f"AC919B15F8{i:02X}", "locationName": f"ROOM_{i:02d}_BOX"}
                for i in range(12)
            ]
        plugin.clear_status()
        plugin.send(
            "pair",
            action="start_pair",
            host="127.0.0.1",
            port=shef.port,
            config={"host": "127.0.0.1", "port": shef.port},
        )
        st_many = plugin.read_status(timeout=5.0)
        many_msg = (st_many or {}).get("message", "")
        check("Discover 12 clients includes '(+... more)' truncation notice",
              st_many is not None and "(+" in many_msg and "more)" in many_msg, repr(many_msg))
        with shef.lock:
            shef.locations = [
                {"clientAddr": "0", "locationName": "GENIE2"},
                {"clientAddr": "AC919B15F871", "locationName": "LIVING RM DTV"},
            ]

        # ------------------------------------------------------------------
        # 6. Live device_state_media reporting over HARMONY_HUB_SOCKET
        # ------------------------------------------------------------------
        print("[*] 6. Live device_state_media reporting")

        # 6a. Active HS17 bug case: offset 41853 > duration 7200
        with shef.lock:
            shef.mode = 0
            shef.headless_hs17 = True
            shef.tuned_payload = {
                "callsign": "ESPNHD",
                "duration": 7200,
                "episodeTitle": "SportsCenter Live",
                "isRecording": False,
                "major": 206,
                "minor": 65535,
                "offset": 41853,
                "startTime": int(time.time()) - 1200,
                "title": "SportsCenter",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }

        s_bug = wait_for(
            lambda: hub.find_state_after(
                0,
                "dtv_client",
                lambda st: st.get("power") == "on" and media_field(st, "title") == "SportsCenter",
            ),
            timeout=12.0,
        )
        check("Active state reported (power='on', playing='playing')",
              s_bug is not None and s_bug.get("available") is True
              and s_bug.get("power") == "on" and s_bug.get("playing") == "playing", str(s_bug))
        if s_bug:
            elapsed_val = media_field(s_bug, "elapsed")
            dur_val = media_field(s_bug, "duration")
            app_val = media_field(s_bug, "app")
            title_val = media_field(s_bug, "title")
            artist_val = media_field(s_bug, "artist")
            album_val = media_field(s_bug, "album")
            check("HS17 offset > duration bug: elapsed falls back to startTime (~1200, not 41853 or 7200)",
                  elapsed_val is not None and 1180 <= elapsed_val <= 1225,
                  f"elapsed={elapsed_val}, duration={dur_val}")
            check("duration == 7200, minor 65535 not shown in app",
                  dur_val == 7200 and (app_val is None or "65535" not in app_val),
                  f"dur={dur_val}, app={app_val!r}")
            check("app <= 32B and title/artist/album <= 127B, control-char free",
                  valid_str_field(app_val, 32)
                  and valid_str_field(title_val, 127)
                  and valid_str_field(artist_val, 127)
                  and valid_str_field(album_val, 127),
                  f"app={app_val!r}, title={title_val!r}, artist={artist_val!r}, album={album_val!r}")

        # 6b. Headless HS17 (clientAddr=0 -> HTTP 500 on /tv/getTuned, /info/mode 200 mode=0)
        s_headless = wait_for(
            lambda: hub.find_state_after(0, "dtv_headless", lambda st: st.get("available") is True),
            timeout=12.0,
        )
        check("Headless HS17 (clientAddr=0, HTTP 500 on /tv/getTuned) stays available=true, power='on'",
              s_headless is not None and s_headless.get("available") is True and s_headless.get("power") == "on",
              str(s_headless))

        # 6c. Offline / unreachable device
        s_offline = wait_for(lambda: hub.last_state("dtv_offline"), timeout=12.0)
        check("Offline receiver -> available=false, power='unknown'",
              s_offline is not None and s_offline.get("available") is False and s_offline.get("power") == "unknown",
              str(s_offline))

        # 6d. Assumed device must NOT be reported
        check("Assumed device (stateSource='assumed') is not reported",
              hub.last_state("dtv_assumed") is None)

        # 6e. Valid DVR/live offset: offset 263 <= duration 1791
        with shef.lock:
            shef.mode = 0
            shef.tuned_payload = {
                "callsign": "CNNHD",
                "duration": 1791,
                "episodeTitle": "Breaking News",
                "isRecording": False,
                "major": 202,
                "minor": 65535,
                "offset": 263,
                "startTime": int(time.time()) - 263,
                "title": "The Situation Room",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        idx = hub.report_count()
        s_valid = wait_for(
            lambda: hub.find_state_after(idx, "dtv_client", lambda st: media_field(st, "title") == "The Situation Room"),
            timeout=12.0,
        )
        check("Valid offset <= duration -> elapsed == 263, duration == 1791",
              s_valid is not None and media_field(s_valid, "elapsed") == 263
              and media_field(s_valid, "duration") == 1791,
              str(s_valid))

        # 6f. Recording + subchannel minor=2 + escaped quotes + UTF-8 + control chars + long truncation
        long_utf8_title = 'Show "Café" — ' + ("é" * 70) + "\x07\nEnd"
        long_utf8_ep = 'Ep "1": ' + ("ü" * 70) + "\r\tTail"
        with shef.lock:
            shef.tuned_payload = {
                "callsign": "KNBC-DT2-SUPERLONG-CALLSIGN-NAME",
                "duration": 3600,
                "episodeTitle": long_utf8_ep,
                "isRecording": True,
                "major": 4,
                "minor": 2,
                "offset": 120,
                "startTime": int(time.time()) - 120,
                "title": long_utf8_title,
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        idx = hub.report_count()
        s_rec = wait_for(
            lambda: hub.find_state_after(
                idx,
                "dtv_client",
                lambda st: media_field(st, "duration") == 3600 and media_field(st, "elapsed") == 120,
            ),
            timeout=12.0,
        )
        check("Recording + subchannel minor=2 + UTF-8/quotes/long truncation reported cleanly",
              s_rec is not None
              and valid_str_field(media_field(s_rec, "app"), 32)
              and valid_str_field(media_field(s_rec, "title"), 127)
              and valid_str_field(media_field(s_rec, "artist"), 127)
              and valid_str_field(media_field(s_rec, "album"), 127)
              and "4-2" in (media_field(s_rec, "app") or ""),
              str(s_rec))

        # 6g. Empty episodeTitle fallback + minor=65535
        with shef.lock:
            shef.tuned_payload = {
                "callsign": "HBOHD",
                "duration": 5400,
                "episodeTitle": "",
                "isRecording": False,
                "major": 501,
                "minor": 65535,
                "offset": 600,
                "startTime": int(time.time()) - 600,
                "title": "Feature Presentation",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        idx = hub.report_count()
        s_empty_ep = wait_for(
            lambda: hub.find_state_after(idx, "dtv_client", lambda st: media_field(st, "title") == "Feature Presentation"),
            timeout=12.0,
        )
        check("Empty episodeTitle fallback + minor=65535 omitted",
              s_empty_ep is not None
              and "65535" not in (media_field(s_empty_ep, "app") or "")
              and valid_str_field(media_field(s_empty_ep, "artist"), 127),
              str(s_empty_ep))

        # 6h. Empty title (title == "") -> title must be null (do NOT duplicate app into title)
        with shef.lock:
            shef.tuned_payload = {
                "callsign": "ESPNHD",
                "duration": 3600,
                "episodeTitle": "",
                "isRecording": False,
                "major": 206,
                "minor": 65535,
                "offset": 150,
                "startTime": int(time.time()) - 150,
                "title": "",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        idx = hub.report_count()
        s_empty_title = wait_for(
            lambda: hub.find_state_after(
                idx,
                "dtv_client",
                lambda st: media_field(st, "app") == "206 ESPNHD" and media_field(st, "duration") == 3600,
            ),
            timeout=12.0,
        )
        check("Empty title (title=='') -> title is None (does not duplicate app)",
              s_empty_title is not None
              and has_media_field(s_empty_title, "title")
              and media_field(s_empty_title, "title") is None,
              str(s_empty_title))

        # 6i. Standby (mode: 1) -> power: "off", playing: "idle", title: null, duration: null
        with shef.lock:
            shef.mode = 1
        idx = hub.report_count()
        s_standby = wait_for(
            lambda: hub.find_state_after(idx, "dtv_client", lambda st: st.get("power") == "off"),
            timeout=12.0,
        )
        check("Standby (mode=1) -> power='off', playing='idle', title=null, duration=null",
              s_standby is not None
              and s_standby.get("power") == "off"
              and s_standby.get("playing") == "idle"
              and has_media_field(s_standby, "title") and media_field(s_standby, "title") is None
              and has_media_field(s_standby, "duration") and media_field(s_standby, "duration") is None,
              str(s_standby))

        check("All state datagrams valid UTF-8", len(hub.utf8_errors) == 0, str(hub.utf8_errors))

        # ------------------------------------------------------------------
        # 7. C1 control characters & elapsed anti-churn
        # ------------------------------------------------------------------
        print("[*] 7. C1 control characters & elapsed anti-churn")
        with shef.lock:
            shef.mode = 0
            shef.tuned_payload = {
                "callsign": "DISCHDD",
                "duration": 3600,
                "episodeTitle": "Episode\u0085  One",
                "isRecording": False,
                "major": 278,
                "minor": 65535,
                "offset": 100,
                "startTime": int(time.time()) - 100,
                "title": "Show\u0085   With\u009b   Spaces",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        idx = hub.report_count()
        s_c1 = wait_for(
            lambda: hub.find_state_after(
                idx,
                "dtv_client",
                lambda st: st.get("playing") == "playing"
                and "Show" in (media_field(st, "title") or "")
                and media_field(st, "elapsed") == 100,
            ),
            timeout=12.0,
        )
        c1_title = media_field(s_c1, "title") if s_c1 else None
        c1_artist = media_field(s_c1, "artist") if s_c1 else None
        check("C1 control chars stripped and multiple spaces collapsed",
              s_c1 is not None
              and valid_str_field(c1_title, 127)
              and valid_str_field(c1_artist, 127)
              and c1_title == "Show With Spaces",
              f"title={c1_title!r}, artist={c1_artist!r}")

        # Smooth +2 s progression over 2 s must not emit spurious reports; +120 s seek must report immediately
        idx_ac = hub.report_count()
        with shef.lock:
            polls_before = shef.tuned_polls
        for step in (1, 2):
            time.sleep(1.0)
            with shef.lock:
                shef.tuned_payload["offset"] = 100 + step
        time.sleep(0.5)
        with shef.lock:
            polls_after = shef.tuned_polls
        spurious = hub.find_state_after(idx_ac, "dtv_client")
        check("Elapsed anti-churn suppresses spurious reports during smooth +2s playback",
              polls_after > polls_before and spurious is None,
              f"polls={polls_before}->{polls_after}, spurious={spurious}")

        idx_seek = hub.report_count()
        with shef.lock:
            shef.tuned_payload["offset"] = 222
            shef.tuned_payload["startTime"] = int(time.time()) - 222
        s_seek = wait_for(
            lambda: hub.find_state_after(idx_seek, "dtv_client", lambda st: media_field(st, "elapsed") == 222),
            timeout=5.0,
        )
        check("Seek jump (+120s) fires immediate state report with new elapsed=222",
              s_seek is not None and media_field(s_seek, "elapsed") == 222,
              str(s_seek))

        # ------------------------------------------------------------------
        # 8. Abortable polling (command mid-poll completes quickly)
        # ------------------------------------------------------------------
        print("[*] 8. Abortable polling")
        shef.drain()
        shef.poll_entered.clear()
        shef.slow_poll_release.clear()
        shef.slow_poll = True
        entered = shef.poll_entered.wait(timeout=12.0)
        check("Background poll entered slow endpoint", entered)
        if entered:
            t0 = time.monotonic()
            plugin.send("Select", action="tap", id="abort1", device_id="dtv_client", config=cfg_client_colon)
            ev = shef.pop_key(timeout=2.0)
            rep = hub.get_reply("abort1", timeout=2.0)
            dt = time.monotonic() - t0
            check(f"Button mid-poll aborted poll and completed in {dt:.3f}s (< 1.0s)",
                  ev is not None and ev[0] == "select" and ev[1] == "keyPress"
                  and rep is not None and rep.get("ok") is True and dt < 1.0,
                  f"ev={ev}, rep={rep}, dt={dt:.3f}s")
        shef.slow_poll = False
        shef.slow_poll_release.set()

        # ------------------------------------------------------------------
        # 9. Hub-pushed events (command_sent & config_changed)
        # ------------------------------------------------------------------
        print("[*] 9. Hub-pushed events (command_sent & config_changed)")
        shef.drain()
        plugin.send_raw({
            "event": "command_sent",
            "data": {
                "device": "1",
                "command": "Guide",
                "transport": "ir",
                "action": "tap",
                "config": {"host": "127.0.0.1", "port": shef.port},
            },
        })
        check("command_sent event does NOT dispatch Guide to SHEF server",
              shef.pop_key(timeout=0.5) is None)

        idx = hub.report_count()
        with hub.lock:
            hub.devices.append({
                "id": "dtv_added",
                "name": "Bedroom Genie",
                "plugin": "directv-shef",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": ""},
            })
        plugin.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
        s_added = wait_for(
            lambda: hub.find_state_after(idx, "dtv_added", lambda st: st.get("available") is True),
            timeout=3.0,
        )
        check("config_changed adds new device and reports within 3s",
              s_added is not None and s_added.get("available") is True and s_added.get("power") == "on",
              str(s_added))

        idx = hub.report_count()
        with hub.lock:
            hub.devices = []
        plugin.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
        empty_rep = wait_for(
            lambda: hub.find_report_after(idx, lambda r: r.get("states") == []),
            timeout=3.0,
        )
        time.sleep(1.5)
        empty_count = hub.count_reports_after(idx, lambda r: r.get("states") == [])
        check("config_changed removing all devices emits one empty states: [] report",
              empty_rep is not None and empty_count == 1,
              f"empty_rep={empty_rep}, count={empty_count}")

        # ------------------------------------------------------------------
        # 10. Clean SIGTERM exit within 1 second
        # ------------------------------------------------------------------
        print("[*] 10. Clean SIGTERM shutdown")
        rc, dt = plugin.stop()
        check(f"SIGTERM exits 0 in {dt:.3f}s (< 1.0s)", rc == 0 and dt < 1.0)

        # ------------------------------------------------------------------
        # 11. Now Playing v2 (now_playing capability + media_watch + control)
        # ------------------------------------------------------------------
        print("[*] 11. Now Playing v2 (now_playing capability + media_watch)")
        work_dir_v2 = os.path.join(work_dir, "np_v2")
        os.makedirs(work_dir_v2, exist_ok=True)
        sock_dir_v2 = os.path.join(sock_dir, "v2")
        os.makedirs(sock_dir_v2, exist_ok=True)
        hub2 = MockHub(
            sock_dir_v2,
            capabilities=["device_state", "device_state_media", "plugin_state", "plugin_reply", "plugin_events", "now_playing"],
        )
        with hub2.lock:
            hub2.devices = [
                {
                    "id": "1",
                    "name": "Genie v2",
                    "plugin": "directv-shef",
                    "stateSource": "plugin",
                    "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": ""},
                }
            ]
        with shef.lock:
            shef.mode = 0
            shef.headless_hs17 = False
            shef.tuned_payload = {
                "callsign": "ESPNHD",
                "duration": 7200,
                "episodeTitle": "SportsCenter Live",
                "isRecording": False,
                "major": 206,
                "minor": 65535,
                "offset": 300,
                "startTime": int(time.time()) - 300,
                "title": "SportsCenter",
                "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
            }
        plugin2 = PluginRunner(binary, work_dir_v2, hub2.sock_path, hub2.api_port, sock_dir=sock_dir_v2)

        s_unwatched = wait_for(lambda: hub2.last_state("1"), timeout=8.0)
        unwatched_controls = (
            s_unwatched.get("controls")
            if (s_unwatched and "controls" in s_unwatched)
            else media_field(s_unwatched, "controls")
        )
        check("Unwatched Now Playing v2 sends heartbeat without inventing media state",
              s_unwatched is not None
              and s_unwatched.get("available") is True
              and s_unwatched.get("power") == "on"
              and media_field(s_unwatched, "title") is None
              and media_field(s_unwatched, "artist") is None
              and s_unwatched.get("playing") is None
              and unwatched_controls is None,
              str(s_unwatched))

        idx2 = hub2.report_count()
        plugin2.send_raw({
            "type": "media_watch",
            "plugin_id": "directv-shef",
            "active": True,
            "devices": ["1"],
            "ts": 123456,
        })
        s_watched = wait_for(
            lambda: hub2.find_state_after(idx2, "1", lambda st: media_field(st, "title") == "SportsCenter"),
            timeout=3.0,
        )
        watched_controls = (
            s_watched.get("controls")
            if (s_watched and "controls" in s_watched)
            else media_field(s_watched, "controls")
        )
        required_controls = {"Play", "Pause", "PlayPause", "Stop", "Previous", "Next"}
        check("media_watch active=true immediately reports playing, title, duration, and controls",
              s_watched is not None
              and s_watched.get("available") is True
              and s_watched.get("power") == "on"
              and s_watched.get("playing") == "playing"
              and media_field(s_watched, "title") == "SportsCenter"
              and media_field(s_watched, "duration") == 7200
              and isinstance(watched_controls, list)
              and required_controls.issubset(set(watched_controls)),
              str(s_watched))

        shef.drain()
        plugin2.send_raw({
            "id": "np1",
            "plugin_id": "directv-shef",
            "device_id": "1",
            "command": "Next",
            "control": "Next",
            "action": "tap",
            "value": 0,
            "config": {"host": "127.0.0.1", "port": shef.port},
        })
        ev_np = shef.pop_key(timeout=2.0)
        rep_np = hub2.get_reply("np1", timeout=2.0)
        check("Marked control Next -> /remote/processKey?key=advance&hold=keyPress and ok=true",
              ev_np is not None and ev_np[0] == "advance" and ev_np[1] == "keyPress"
              and rep_np is not None and rep_np.get("ok") is True,
              f"ev={ev_np}, rep={rep_np}")

        idx2 = hub2.report_count()
        plugin2.send_raw({
            "type": "media_watch",
            "plugin_id": "directv-shef",
            "active": False,
            "devices": [],
            "ts": 123460,
        })
        s_cleared = wait_for(
            lambda: hub2.find_state_after(
                idx2,
                "1",
                lambda st: st.get("power") == "on"
                and media_field(st, "title") is None
                and st.get("playing") is None,
            ),
            timeout=3.0,
        )
        cleared_controls = (
            s_cleared.get("controls")
            if (s_cleared and "controls" in s_cleared)
            else media_field(s_cleared, "controls")
        )
        check("media_watch active=false clears media fields while keeping available=true, power='on'",
              s_cleared is not None
              and s_cleared.get("available") is True
              and s_cleared.get("power") == "on"
              and media_field(s_cleared, "title") is None
              and s_cleared.get("playing") is None
              and cleared_controls is None,
              str(s_cleared))

        rc2, dt2 = plugin2.stop()
        check(f"Now Playing v2 SIGTERM exits 0 in {dt2:.3f}s (< 1.0s)", rc2 == 0 and dt2 < 1.0)

        # ------------------------------------------------------------------
        # 12. Harmony-NG official fake_hub.check_rules() (when in repo)
        # ------------------------------------------------------------------
        scripts_dir = os.path.join(os.path.dirname(SCRIPT_DIR), "scripts")
        if os.path.isfile(os.path.join(scripts_dir, "fake_hub.py")):
            print("[*] 12. Harmony-NG fake_hub.check_rules()")
            if scripts_dir not in sys.path:
                sys.path.insert(0, scripts_dir)
            import fake_hub  # noqa: E402

            shef.drain()
            fh_work = os.path.join(sock_dir, "fh")
            os.makedirs(fh_work, exist_ok=True)
            cfg = {"host": "127.0.0.1", "port": shef.port, "client_addr": "AC919B15F871", "poll_interval": 0}
            fake_hub.check_rules(
                binary,
                fh_work,
                MANIFEST_PATH,
                cfg,
                key="Guide",
                seen=lambda wait: shef.pop_key(timeout=wait),
                once="PowerOn",
                hold="DirectionDown",
                down=None,
                replies=True,
            )
            check("fake_hub.check_rules() passed", True)

        # ------------------------------------------------------------------
        # 13. Security, HTTP errors, uncertain outcomes, chunked, hostname, stale & release queue
        # ------------------------------------------------------------------
        print("[*] 13. Security, HTTP errors, uncertain outcome, chunked, hostname & queue")
        work_dir_13 = os.path.join(work_dir, "s13")
        sock_dir_13 = os.path.join(sock_dir, "s13")
        os.makedirs(work_dir_13, exist_ok=True)
        os.makedirs(sock_dir_13, exist_ok=True)
        hub3 = MockHub(
            sock_dir_13,
            capabilities=["device_state", "device_state_media", "plugin_state", "plugin_reply", "plugin_events", "now_playing"],
        )
        with hub3.lock:
            hub3.devices = []
        plugin3 = PluginRunner(
            binary,
            work_dir_13,
            hub3.sock_path,
            hub3.api_port,
            extra_env={"HARMONY_EVENTS": "config_changed,command_sent"},
            sock_dir=sock_dir_13,
        )
        try:
            shef.drain()
            # Injection guards
            plugin3.send("Guide", action="tap", id="inj1", config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AC91&key=off"})
            r_inj1 = hub3.get_reply("inj1")
            plugin3.send("Key:up&hold=keyDown", action="tap", id="inj2", config={"host": "127.0.0.1", "port": shef.port})
            r_inj2 = hub3.get_reply("inj2")
            check("Injection '&' in client_addr and Key: rejected with zero HTTP requests",
                  r_inj1 is not None and r_inj1.get("ok") is False
                  and r_inj2 is not None and r_inj2.get("ok") is False
                  and shef.pop_key(timeout=0.25) is None,
                  f"inj1={r_inj1}, inj2={r_inj2}")

            # HTTP 500 error
            with shef.lock:
                shef.key_http_code = 500
            plugin3.send("Select", action="tap", id="h500", config={"host": "127.0.0.1", "port": shef.port})
            r_500 = hub3.get_reply("h500")
            with shef.lock:
                shef.key_http_code = 200
            check("HTTP 500 replies ok=false with 'HTTP 500'",
                  r_500 is not None and r_500.get("ok") is False and "HTTP 500" in (r_500.get("error") or r_500.get("reason") or ""),
                  str(r_500))

            # JSON refusal with dirty control chars
            with shef.lock:
                shef.key_resp_override = {"status": {"code": 200, "commandResult": 1, "msg": "Bad\x07  \u0085Refusal"}}
            plugin3.send("Select", action="tap", id="jref", config={"host": "127.0.0.1", "port": shef.port})
            r_ref = hub3.get_reply("jref")
            with shef.lock:
                shef.key_resp_override = None
            ref_txt = (r_ref or {}).get("reason") or (r_ref or {}).get("error") or ""
            check("JSON commandResult=1 replies ok=false with sanitized msg",
                  r_ref is not None and r_ref.get("ok") is False
                  and ref_txt == "Bad Refusal" and valid_str_field(ref_txt, 127),
                  str(r_ref))

            # Point 1: uncertain HTTP outcome (delayed > 1.5s & connection dropped) -> NO reply
            shef.drain()
            with shef.lock:
                shef.key_delay = 1.8
            plugin3.send("PowerToggle", action="tap", id="unc1", config={"host": "127.0.0.1", "port": shef.port})
            ev_unc1 = shef.pop_key(timeout=2.0)
            rep_unc1 = hub3.get_reply("unc1", timeout=2.2)
            with shef.lock:
                shef.key_delay = 0.0
            check("Point 1: delayed PowerToggle (1.8s) sends key and sends NO reply",
                  ev_unc1 is not None and ev_unc1[0] == "power" and rep_unc1 is None,
                  f"ev={ev_unc1}, rep={rep_unc1}")

            shef.drain()
            with shef.lock:
                shef.drop_key_conn = True
            plugin3.send("PowerToggle", action="tap", id="unc2", config={"host": "127.0.0.1", "port": shef.port})
            ev_unc2 = shef.pop_key(timeout=2.0)
            rep_unc2 = hub3.get_reply("unc2", timeout=0.6)
            with shef.lock:
                shef.drop_key_conn = False
            check("Point 1: dropped PowerToggle connection sends NO reply",
                  ev_unc2 is not None and ev_unc2[0] == "power" and rep_unc2 is None,
                  f"ev={ev_unc2}, rep={rep_unc2}")

            plugin3.send("PowerToggle", action="tap", id="dead1", config={"host": "127.0.0.1", "port": dead_port})
            rep_dead1 = hub3.get_reply("dead1", timeout=2.0)
            dead1_txt = (rep_dead1 or {}).get("reason") or (rep_dead1 or {}).get("error") or ""
            check("Point 1: unreachable dead port still replies ok=false ('receiver unreachable')",
                  rep_dead1 is not None and rep_dead1.get("ok") is False and "unreachable" in dead1_txt,
                  str(rep_dead1))

            # Chunked HTTP response
            with shef.lock:
                shef.chunked = True
            plugin3.clear_status()
            plugin3.send("pair", action="start_pair", host="127.0.0.1", port=shef.port,
                         config={"host": "127.0.0.1", "port": shef.port})
            st_chk = plugin3.read_status(timeout=4.0)
            with shef.lock:
                shef.chunked = False
            check("Chunked HTTP /info/getVersion + /info/getLocations decoded cleanly",
                  st_chk is not None and st_chk.get("ok") is True and "2.5" in (st_chk.get("message") or ""),
                  str(st_chk))

            # Hostname resolution (localhost)
            shef.drain()
            plugin3.send("Guide", action="tap", id="host1", config={"host": "localhost", "port": shef.port})
            ev_host = shef.pop_key(timeout=2.0)
            rep_host = hub3.get_reply("host1", timeout=2.0)
            check("Hostname 'localhost' resolves and dispatches command",
                  ev_host is not None and ev_host[0] == "guide" and rep_host is not None and rep_host.get("ok") is True,
                  f"ev={ev_host}, rep={rep_host}")

            # Smaller Point 1: stale tap (>1.5s) sends no HTTP request and replies ok=false ('command expired')
            shef.drain()
            stale_tap_ts = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 2500
            plugin3.send("Menu", action="tap", id="stale_tap", ts=stale_tap_ts,
                         config={"host": "127.0.0.1", "port": shef.port})
            r_st = hub3.get_reply("stale_tap", timeout=1.0)
            st_txt = (r_st or {}).get("reason") or (r_st or {}).get("error") or ""
            check("Stale tap (>1500 ms) sends no HTTP request and replies ok=false ('command expired')",
                  shef.pop_key(timeout=0.3) is None and r_st is not None and r_st.get("ok") is False and "expired" in st_txt,
                  str(r_st))

            # Smaller Point 2: slow receiver (0.35s/key) release cancels queued repeats
            shef.drain()
            with shef.lock:
                shef.key_delay = 0.35
            cfg_fast = {"host": "127.0.0.1", "port": shef.port}
            plugin3.send("DirectionDown", action="press", id="q_p", config=cfg_fast)
            for _ in range(4):
                plugin3.send("DirectionDown", action="repeat", config=cfg_fast)
            time.sleep(0.08)
            plugin3.send("DirectionDown", action="release", config=cfg_fast)
            time.sleep(1.2)
            with shef.lock:
                shef.key_delay = 0.0
            seen_down = 0
            while shef.pop_key(timeout=0.05) is not None:
                seen_down += 1
            check(f"Slow receiver release cancels queued repeats (sent {seen_down} <= 2 keys)",
                  1 <= seen_down <= 2, f"seen_down={seen_down}")

            # ------------------------------------------------------------------
            # 14. Power watch (Point 2), 1-poll grace (Point 6), REPORT_GAP_MS (Point 7),
            #     quick poll, linked device & 2-3s force report
            # ------------------------------------------------------------------
            print("[*] 14. Power watch, 1-poll grace, REPORT_GAP_MS, linked events & force report")
            with shef.lock:
                shef.mode = 0
                shef.mode_by_client = {
                    "AA0000000001": 0,
                    "AA0000000002": 0,
                    "AA0000000003": 0,
                }
                shef.tuned_payload = {
                    "callsign": "ESPNHD",
                    "duration": 7200,
                    "episodeTitle": "Live",
                    "major": 206,
                    "minor": 65535,
                    "offset": 100,
                    "programId": "P100",
                    "title": "Sports",
                    "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
                }
            with hub3.lock:
                hub3.devices = [
                    {"id": "p1", "name": "P1", "plugin": "directv-shef", "stateSource": "plugin",
                     "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001", "poll_interval": 60}},
                    {"id": "p2", "name": "P2", "plugin": "directv-shef", "stateSource": "plugin",
                     "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000002", "poll_interval": 60}},
                    {"id": "p3", "name": "P3", "plugin": "directv-shef", "stateSource": "plugin",
                     "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000003", "poll_interval": 60}},
                ]
            plugin3.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
            check("3 unwatched now_playing devices come online",
                  wait_for(lambda: all(hub3.last_state(x) and hub3.last_state(x).get("power") == "on"
                                       for x in ("p1", "p2", "p3")), timeout=8.0) is True)

            # Quick poll after command on poll_interval=60
            shef.drain()
            plugin3.send("ChannelUp", action="tap", id="qp1", device_id="p1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            check("Quick poll after ChannelUp arrives within 2.5s",
                  shef.wait_mode_poll("AA0000000001", timeout=2.5) is not None)

            # Linked device command_sent triggers poll within 2.5s
            shef.drain()
            plugin3.send_raw({
                "event": "command_sent",
                "data": {"device": "other_tv", "linkedTo": ["p2"], "power": "on", "command": "PowerOn"},
            })
            check("Linked device power event triggers poll within 2.5s",
                  shef.wait_mode_poll("AA0000000002", timeout=2.5) is not None)

            # Report 2-3s after own power event even when mode stays "on"
            idx_fr = hub3.report_count()
            t_fr = time.monotonic()
            plugin3.send_raw({
                "event": "command_sent",
                "data": {"device": "p2", "power": "on", "command": "PowerOn"},
            })
            fr_rep = wait_for(lambda: hub3.find_report_after(idx_fr), timeout=5.0)
            fr_dt = time.monotonic() - t_fr
            check(f"Own power event emits forced report in 1.8..4.5s ({fr_dt:.2f}s)",
                  fr_rep is not None and 1.8 <= fr_dt <= 4.5, f"dt={fr_dt:.2f}s")

            # Point 2: receiver switches to mode=1 after 3.0s -> all 3 paths detect "off" < 5.5s
            idx_p2 = hub3.report_count()
            t_p2 = time.monotonic()
            plugin3.send("PowerOff", action="tap", id="po1", device_id="p1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            plugin3.send_raw({"event": "command_sent", "data": {"device": "p2", "power": "off", "command": "PowerOff"}})
            plugin3.send_raw({"event": "command_sent", "data": {"device": "p3", "power": "toggle", "command": "PowerToggle"}})

            def _flip_off_after_3s():
                time.sleep(3.0)
                with shef.lock:
                    shef.mode_by_client["AA0000000001"] = 1
                    shef.mode_by_client["AA0000000002"] = 1
                    shef.mode_by_client["AA0000000003"] = 1

            threading.Thread(target=_flip_off_after_3s, daemon=True).start()
            all_off = wait_for(
                lambda: all(hub3.find_state_after(idx_p2, x, lambda st: st.get("power") == "off")
                            for x in ("p1", "p2", "p3")),
                timeout=6.0,
            )
            dt_p2 = time.monotonic() - t_p2
            check(f"Point 2: PowerOff, IR off, and IR toggle all detect 'off' after 3s switch ({dt_p2:.2f}s < 6.0s)",
                  bool(all_off) and dt_p2 < 6.0,
                  f"p1={hub3.last_state('p1')}, p2={hub3.last_state('p2')}, p3={hub3.last_state('p3')}")

            # Point 7: REPORT_GAP_MS throttling (two rapid changes never dropped)
            idx_gap = hub3.report_count()
            plugin3.send_raw({"event": "command_sent", "data": {"device": "p1", "power": "on", "command": "PowerOn"}})
            with shef.lock:
                shef.mode_by_client["AA0000000001"] = 0
                shef.mode_by_client["AA0000000002"] = 0
            time.sleep(0.2)
            plugin3.send_raw({"event": "command_sent", "data": {"device": "p2", "power": "on", "command": "PowerOn"}})
            both_on = wait_for(
                lambda: hub3.find_state_after(idx_gap, "p1", lambda st: st.get("power") == "on")
                and hub3.find_state_after(idx_gap, "p2", lambda st: st.get("power") == "on"),
                timeout=5.5,
            )
            with hub3.lock:
                rtimes = hub3.report_times[idx_gap:]
            min_gap = min((rtimes[i] - rtimes[i - 1] for i in range(1, len(rtimes))), default=99.0)
            check(f"Point 7: rapid reports respect REPORT_GAP_MS (min_gap={min_gap:.2f}s) and drop none",
                  bool(both_on) and min_gap >= 1.0,
                  f"min_gap={min_gap:.2f}s, count={len(rtimes)}")

            # Point 6: 1 failed/slow poll keeps device available; 2 consecutive failures -> unavailable
            idx_f1 = hub3.report_count()
            with shef.lock:
                shef.mode_delay_once = 1.8
            plugin3.send("ChannelUp", action="tap", id="f1_trig", device_id="p1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            time.sleep(3.5)
            unavail_once = hub3.find_state_after(idx_f1, "p1", lambda st: st.get("available") is False)
            check("Point 6: single slow/failed /info/mode keeps device available",
                  unavail_once is None and (hub3.last_state("p1") or {}).get("available") is True,
                  str(unavail_once))

            with shef.lock:
                shef.mode_fail_count = 3
            plugin3.send("ChannelUp", action="tap", id="f2_trig", device_id="p1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            s_unavail2 = wait_for(
                lambda: hub3.find_state_after(idx_f1, "p1", lambda st: st.get("available") is False),
                timeout=6.0,
            )
            with shef.lock:
                shef.mode_fail_count = 0
            check("Point 6: two consecutive failures mark device unavailable",
                  s_unavail2 is not None and s_unavail2.get("power") == "unknown", str(s_unavail2))

            # ------------------------------------------------------------------
            # 15. Point 3 (media_watch persistence) & Point 4 (pause detection)
            # ------------------------------------------------------------------
            print("[*] 15. media_watch persistence & pause detection")
            rc3, _ = plugin3.stop()
            plugin3.close_log()
            plugin3 = None

            with hub3.lock:
                hub3.inv_delay = 0.5
                hub3.devices = [
                    {"id": "w1", "name": "Watched", "plugin": "directv-shef", "stateSource": "plugin",
                     "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001", "poll_interval": 2}},
                ]
            with shef.lock:
                shef.mode_by_client = {"AA0000000001": 0}
                shef.tuned_by_client = {
                    "AA0000000001": {
                        "callsign": "HBOHD",
                        "duration": 3600,
                        "episodeTitle": "Ep 1",
                        "major": 501,
                        "minor": 65535,
                        "offset": 300,
                        "programId": "PRG_PAUSE_1",
                        "title": "Movie Night",
                        "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
                    }
                }
            idx_w = hub3.report_count()
            plugin3 = PluginRunner(binary, work_dir_13, hub3.sock_path, hub3.api_port, sock_dir=sock_dir_13)
            # Send media_watch IMMEDIATELY before delayed /api/inventory finishes
            plugin3.send_raw({
                "type": "media_watch",
                "plugin_id": "directv-shef",
                "active": True,
                "devices": ["w1"],
                "ts": 1000,
            })
            s_early = wait_for(
                lambda: hub3.find_state_after(idx_w, "w1", lambda st: media_field(st, "title") == "Movie Night"),
                timeout=6.0,
            )
            check("Point 3: media_watch arriving before delayed inventory still shows title",
                  s_early is not None and s_early.get("playing") == "playing", str(s_early))

            # Change poll_interval on watched device -> must re-apply watch and keep title
            with hub3.lock:
                hub3.inv_delay = 0.0
                hub3.devices[0]["config"]["poll_interval"] = 3
            idx_cfg = hub3.report_count()
            plugin3.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
            s_re = wait_for(
                lambda: hub3.find_state_after(idx_cfg, "w1", lambda st: media_field(st, "title") == "Movie Night"),
                timeout=4.0,
            )
            check("Point 3: changing setting on watched device keeps media_watch active",
                  s_re is not None, str(s_re))

            # Point 4: same programId & same offset across >= 1s -> "paused" + PlayPause sends play
            shef.drain()
            idx_mv = hub3.report_count()
            with shef.lock:
                shef.tuned_by_client["AA0000000001"]["offset"] = 310
            s_mv = wait_for(
                lambda: hub3.find_state_after(
                    idx_mv, "w1",
                    lambda st: media_field(st, "elapsed") == 310 and st.get("playing") == "playing",
                ),
                timeout=5.0,
            )
            check("Point 4: advancing offset reports playing='playing'",
                  s_mv is not None and s_mv.get("playing") == "playing", str(s_mv))

            s_paused = wait_for(
                lambda: hub3.find_state_after(
                    idx_mv, "w1",
                    lambda st: media_field(st, "elapsed") == 310 and st.get("playing") == "paused",
                ),
                timeout=6.0,
            )
            check("Point 4: unchanged offset across polls >=1s reports playing='paused'",
                  s_paused is not None and media_field(s_paused, "elapsed") == 310, str(s_paused))

            shef.drain()
            plugin3.send("PlayPause", action="tap", id="pp_resume", device_id="w1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            ev_pp_r = shef.pop_key(timeout=2.0)
            check("Point 4: PlayPause while paused sends key=play",
                  ev_pp_r is not None and ev_pp_r[0] == "play", str(ev_pp_r))

            # Advance offset -> back to playing -> PlayPause sends pause
            with shef.lock:
                shef.tuned_by_client["AA0000000001"]["offset"] = 330
            idx_unp = hub3.report_count()
            s_unp = wait_for(
                lambda: hub3.find_state_after(idx_unp, "w1", lambda st: st.get("playing") == "playing"),
                timeout=5.0,
            )
            shef.drain()
            plugin3.send("PlayPause", action="tap", id="pp_pause", device_id="w1",
                         config={"host": "127.0.0.1", "port": shef.port, "client_addr": "AA0000000001"})
            ev_pp_p = shef.pop_key(timeout=2.0)
            check("Point 4: advancing offset flips back to 'playing' and PlayPause sends key=pause",
                  s_unp is not None and ev_pp_p is not None and ev_pp_p[0] == "pause",
                  f"s_unp={s_unp}, ev={ev_pp_p}")

            # Bogus offset > duration must NOT trigger "paused"
            with shef.lock:
                shef.tuned_by_client["AA0000000001"]["offset"] = 99999
                shef.tuned_by_client["AA0000000001"]["startTime"] = int(time.time()) - 500
            idx_bog = hub3.report_count()
            s_bog = wait_for(
                lambda: hub3.find_state_after(idx_bog, "w1", lambda st: st.get("playing") == "playing"),
                timeout=5.0,
            )
            time.sleep(1.3)
            bog_paused = hub3.find_state_after(idx_bog, "w1", lambda st: st.get("playing") == "paused")
            check("Point 4: bogus offset > duration does NOT trigger 'paused'",
                  s_bog is not None and bog_paused is None,
                  f"s_bog={s_bog}, bog_paused={bog_paused}")

            # ------------------------------------------------------------------
            # 16. 16 devices with long texts + now_playing in one report
            # ------------------------------------------------------------------
            print("[*] 16. 16-device report capacity with hub_state_add_media()")
            with hub3.lock:
                hub3.devices = [
                    {"id": f"d{i:02d}", "name": f"Dev {i}", "plugin": "directv-shef", "stateSource": "plugin",
                     "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": f"BB00000000{i:02X}", "poll_interval": 2}}
                    for i in range(16)
                ]
            with shef.lock:
                shef.tuned_by_client = {}
                shef.mode_by_client = {f"BB00000000{i:02X}": 0 for i in range(16)}
                shef.tuned_payload = {
                    "callsign": "VERYLONGCH",
                    "duration": 3600,
                    "episodeTitle": "E" * 90,
                    "major": 206,
                    "minor": 65535,
                    "offset": 10,
                    "programId": "P16",
                    "title": "T" * 90,
                    "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
                }
            idx_16 = hub3.report_count()
            plugin3.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
            plugin3.send_raw({
                "type": "media_watch",
                "plugin_id": "directv-shef",
                "active": True,
                "devices": [f"d{i:02d}" for i in range(16)],
                "ts": 2000,
            })
            r16 = wait_for(
                lambda: hub3.find_report_after(idx_16, lambda r: len(r.get("states", [])) == 16),
                timeout=8.0,
            )
            check("All 16 devices with long texts + now_playing fit in one report",
                  r16 is not None and len(r16.get("states", [])) == 16,
                  f"got={len(r16.get('states', [])) if r16 else 0}")
        finally:
            if plugin3 is not None:
                if plugin3.proc.poll() is None:
                    plugin3.proc.kill()
                    plugin3.proc.wait(timeout=2.0)
                plugin3.close_log()
            hub3.close()

        # ------------------------------------------------------------------
        # 17. Short-interval helper binary: heartbeat, watch expiry & NET_UP==0
        # ------------------------------------------------------------------
        gcc = shutil.which("gcc")
        src_c = os.path.join(SCRIPT_DIR, "directv_shef.c")
        common_dir = os.path.join(os.path.dirname(SCRIPT_DIR), "common")
        if gcc and os.path.isfile(src_c) and os.path.isdir(common_dir):
            print("[*] 17. Heartbeat, watch expiry & NET_UP==0 (short-interval helper)")
            short_bin = os.path.join(sock_dir, "directv_shef_short")
            net_hdr = os.path.join(sock_dir, "test_net.h")
            with open(net_hdr, "w", encoding="utf-8") as nf:
                nf.write("#ifndef TEST_NET_H\n#define TEST_NET_H\n"
                         "#include <stdlib.h>\n"
                         "#define NET_UP(fd) (getenv(\"DTV_TEST_NET_DOWN\") ? 0 : 1)\n"
                         "#endif\n")
            comp = subprocess.run(
                [gcc, "-O1", "-g",
                 "-DWATCH_EXPIRY_MS=2000ULL", "-DHEARTBEAT_MS=3000ULL",
                 "-include", net_hdr, f"-I{common_dir}", src_c, "-o", short_bin],
                capture_output=True, text=True,
            )
            check("Compiled directv_shef_short helper binary", comp.returncode == 0, comp.stderr[:300])
            if comp.returncode == 0:
                wd_s = os.path.join(work_dir, "short")
                sd_s = os.path.join(sock_dir, "short")
                os.makedirs(wd_s, exist_ok=True)
                os.makedirs(sd_s, exist_ok=True)
                hub4 = MockHub(
                    sd_s,
                    capabilities=["device_state", "device_state_media", "plugin_state", "plugin_reply", "plugin_events", "now_playing"],
                )
                with hub4.lock:
                    hub4.devices = [
                        {"id": "sh1", "name": "Short1", "plugin": "directv-shef", "stateSource": "plugin",
                         "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "CC0000000001", "poll_interval": 2}},
                    ]
                with shef.lock:
                    shef.mode_by_client = {"CC0000000001": 0}
                    shef.tuned_by_client = {
                        "CC0000000001": {
                            "callsign": "CNNHD",
                            "duration": 3600,
                            "episodeTitle": "News",
                            "major": 202,
                            "minor": 65535,
                            "offset": 50,
                            "programId": "PSHORT",
                            "title": "Headline",
                            "status": {"code": 200, "commandResult": 0, "msg": "OK.", "query": "/tv/getTuned"},
                        }
                    }
                p4 = None
                p5 = None
                try:
                    p4 = PluginRunner(short_bin, wd_s, hub4.sock_path, hub4.api_port, sock_dir=sd_s)
                    s_init = wait_for(lambda: hub4.last_state("sh1"), timeout=5.0)
                    check("Short helper reports initial state", s_init is not None and s_init.get("power") == "on")

                    # Heartbeat with unchanged state within 4.5s
                    idx_hb = hub4.report_count()
                    hb_rep = wait_for(lambda: hub4.find_report_after(idx_hb), timeout=4.5)
                    check("Heartbeat report arrives within 4.5s (HEARTBEAT_MS=3000)", hb_rep is not None)

                    # Watch expiry after 2s, and config_changed does NOT re-activate expired watch
                    p4.send_raw({
                        "type": "media_watch",
                        "plugin_id": "directv-shef",
                        "active": True,
                        "devices": ["sh1"],
                        "ts": 3000,
                    })
                    s_on = wait_for(lambda: hub4.find_state_after(idx_hb, "sh1", lambda st: media_field(st, "title") == "Headline"),
                                    timeout=4.0)
                    idx_exp = hub4.report_count()
                    s_exp = wait_for(
                        lambda: hub4.find_state_after(idx_exp, "sh1", lambda st: media_field(st, "title") is None and st.get("playing") is None),
                        timeout=4.5,
                    )
                    idx_no_res = hub4.report_count()
                    p4.send_raw({"event": "config_changed", "data": {"files": ["devices"]}})
                    time.sleep(1.5)
                    resurrected = hub4.find_state_after(idx_no_res, "sh1", lambda st: media_field(st, "title") == "Headline")
                    check("Watch expires after 2s and config_changed does NOT resurrect it",
                          s_on is not None and s_exp is not None and resurrected is None,
                          f"on={bool(s_on)}, exp={bool(s_exp)}, res={resurrected}")
                    p4.stop()
                    p4.close_log()
                    p4 = None

                    # NET_UP == 0 check: dead port keeps device available=true, power="on"
                    wd_n = os.path.join(work_dir, "netdown")
                    os.makedirs(wd_n, exist_ok=True)
                    with hub4.lock:
                        hub4.reports = []
                        hub4.devices = [
                            {"id": "nd1", "name": "NetDown", "plugin": "directv-shef", "stateSource": "plugin",
                             "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "CC0000000001", "poll_interval": 2}},
                        ]
                    p5 = PluginRunner(short_bin, wd_n, hub4.sock_path, hub4.api_port,
                                      extra_env={"DTV_TEST_NET_DOWN": "1"}, sock_dir=sd_s)
                    s_nd_on = wait_for(lambda: hub4.last_state("nd1"), timeout=5.0)
                    # Fail 5 consecutive /info/mode polls on the same port; with NET_UP==0 it must stay available=true, power="on"
                    idx_nd = hub4.report_count()
                    with shef.lock:
                        shef.mode_fail_count = 5
                    p5.send("ChannelUp", action="tap", id="nd_trig1", device_id="nd1",
                            config={"host": "127.0.0.1", "port": shef.port, "client_addr": "CC0000000001"})
                    time.sleep(1.6)
                    p5.send("ChannelUp", action="tap", id="nd_trig2", device_id="nd1",
                            config={"host": "127.0.0.1", "port": shef.port, "client_addr": "CC0000000001"})
                    time.sleep(2.0)
                    with shef.lock:
                        shef.mode_fail_count = 0
                    nd_unavail = hub4.find_state_after(idx_nd, "nd1", lambda st: st.get("available") is False)
                    check("NET_UP==0 keeps device available=true, power='on' despite failing polls",
                          s_nd_on is not None and s_nd_on.get("power") == "on" and nd_unavail is None,
                          f"on={s_nd_on}, unavail={nd_unavail}")
                    p5.stop()
                    p5.close_log()
                    p5 = None

                    # Idle CPU check: poll_interval=0 with s_reported==0 must NOT busy-spin
                    wd_id = os.path.join(work_dir, "idle")
                    os.makedirs(wd_id, exist_ok=True)
                    with hub4.lock:
                        hub4.reports = []
                        hub4.devices = [
                            {"id": "idle1", "name": "Idle", "plugin": "directv-shef", "stateSource": "plugin",
                             "config": {"host": "127.0.0.1", "port": shef.port, "client_addr": "", "poll_interval": 0}},
                        ]
                    p5 = PluginRunner(binary, wd_id, hub4.sock_path, hub4.api_port, sock_dir=sd_s)
                    time.sleep(0.3)

                    def _proc_cpu_s(pid):
                        with open(f"/proc/{pid}/stat", "r", encoding="utf-8") as sf:
                            parts = sf.read().rsplit(")", 1)[1].split()
                        return (int(parts[11]) + int(parts[12])) / os.sysconf("SC_CLK_TCK")

                    if os.path.isfile(f"/proc/{p5.proc.pid}/stat"):
                        c0 = _proc_cpu_s(p5.proc.pid)
                        time.sleep(0.6)
                        cd = _proc_cpu_s(p5.proc.pid) - c0
                        check(f"Idle poll_interval=0 with s_reported==0 does not busy-spin (cpu={cd:.3f}s < 0.10s)",
                              cd < 0.10, f"cpu_delta={cd:.3f}s")
                finally:
                    for px in (p4, p5):
                        if px is not None:
                            if px.proc.poll() is None:
                                px.proc.kill()
                                px.proc.wait(timeout=2.0)
                            px.close_log()
                    hub4.close()

    finally:
        for p in (plugin, plugin2):
            if p is not None:
                if p.proc.poll() is None:
                    p.proc.kill()
                    p.proc.wait(timeout=2.0)
                p.close_log()
        if hub2 is not None:
            hub2.close()
        hub.close()
        shef.close()
        if failures:
            for label, p in (("plugin.log", plugin), ("plugin2.log", plugin2)):
                if p is not None and os.path.exists(p.log_path):
                    print(f"--- {label} ---")
                    with open(p.log_path, "r", encoding="utf-8", errors="replace") as f:
                        print(f.read())
        if cleanup_work:
            shutil.rmtree(work_dir, ignore_errors=True)
        shutil.rmtree(sock_dir, ignore_errors=True)

    print(f"\ndirectv-shef: {'all passed' if not failures else f'{len(failures)} FAILED'}")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
