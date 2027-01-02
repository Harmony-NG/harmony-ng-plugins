#!/usr/bin/env python3
"""End-to-end test for yamaha-musiccast plugin verifying YXC REST + native UDP push events."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlparse

HUB_API_PORT = 18089


class FakeYamaha:
    def __init__(self):
        self.zones = {
            "main": {
                "power": "standby",
                "volume": 60,
                "mute": False,
                "max_volume": 161,
                "input": "hdmi1",
                "sound_program": "surr_decoder",
                "direct": False,
                "pure_direct": False,
                "actual_mode": "db",
            },
            "zone2": {"power": "standby", "volume": 40, "mute": False, "max_volume": 161, "input": "tuner"},
            "zone3": {"power": "on", "volume": 30, "mute": False, "max_volume": 60, "input": "tv"},
        }
        self.playback = "stop"
        self.app_port = None
        self.lock = threading.Lock()

    def push_udp(self, payload):
        if not self.app_port:
            return False
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(json.dumps(payload).encode("utf-8"), ("127.0.0.1", self.app_port))
        s.close()
        return True

    def handle_get(self, full_path, headers):
        parsed = urlparse(full_path)
        qs = parse_qs(parsed.query)
        xp = headers.get("X-AppPort")
        if xp and xp.isdigit():
            self.app_port = int(xp)
        parts = parsed.path.split("/")
        if len(parts) < 5 or parts[1] != "YamahaExtendedControl" or parts[2] != "v1":
            return {"response_code": 3}
        scope, method = parts[3], parts[4]
        with self.lock:
            if scope == "system" and method == "getDeviceInfo":
                return {"response_code": 0, "model_name": "RX-V6A"}
            if scope == "netusb":
                if method == "getPlayInfo":
                    return {"response_code": 0, "input": self.zones["main"]["input"], "playback": self.playback}
                if method == "setPlayback":
                    self.playback = qs["playback"][0]
                    return {"response_code": 0}
            if scope in self.zones:
                z = self.zones[scope]
                if method == "getStatus":
                    resp = {"response_code": 0}
                    for k, v in z.items():
                        if k != "actual_mode":
                            resp[k] = v
                    am = z.get("actual_mode")
                    if am == "db":
                        resp["actual_volume"] = {
                            "mode": "db",
                            "value": round(z["volume"] * 0.5 - 80.5, 1),
                            "unit": "dB",
                        }
                    elif am == "numeric":
                        resp["actual_volume"] = {
                            "mode": "numeric",
                            "value": round(z["volume"] * 0.5, 1),
                            "unit": "",
                        }
                    return resp
                if method == "setPower":
                    p = qs["power"][0]
                    z["power"] = ("on" if z["power"] != "on" else "standby") if p == "toggle" else p
                    return {"response_code": 0}
                if method == "setVolume":
                    v = qs["volume"][0]
                    if v == "up":
                        z["volume"] = min(z["max_volume"], z["volume"] + 1)
                    elif v == "down":
                        z["volume"] = max(0, z["volume"] - 1)
                    else:
                        z["volume"] = int(v)
                    return {"response_code": 0}
                if method == "setMute":
                    z["mute"] = qs["enable"][0] == "true"
                    return {"response_code": 0}
                if method == "setInput":
                    z["input"] = qs["input"][0]
                    return {"response_code": 0}
                if method == "setSoundProgram":
                    z["sound_program"] = qs["program"][0]
                    return {"response_code": 0}
                if method == "setPureDirect":
                    z["pure_direct"] = qs["enable"][0] == "true"
                    return {"response_code": 0}
        return {"response_code": 3}


def unused_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    binary = sys.argv[1]
    avr = FakeYamaha()
    dead_port = unused_port()

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            body = json.dumps(avr.handle_get(self.path, self.headers)).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), H)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    inv_payload = json.dumps({
        "devices": [
            {
                "id": "12",
                "name": "Living Room Yamaha",
                "plugin": "yamaha-musiccast",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": "main"},
                "inputs": [
                    {"name": "HDMI [1]", "command": "InputHDMI1"},
                    {"name": "Spotify", "command": "InputSpotify"},
                ],
                "commands": [{"name": f"C{i}", "raw": "x" * 200} for i in range(40)],
            },
            {
                "id": "15",
                "name": "Yamaha Scale Override",
                "plugin": "yamaha-musiccast",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": "main", "volume_display": "scale"},
            },
            {
                "id": "16",
                "name": "Yamaha Percent Override",
                "plugin": "yamaha-musiccast",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": "main", "volume_display": "percent"},
            },
            {
                "id": "17",
                "name": "Soundbar No ActualVol",
                "plugin": "yamaha-musiccast",
                "stateSource": "plugin",
                "config": {"host": "127.0.0.1", "port": port, "zone": "zone3"},
            },
            {
                "id": "97",
                "name": "Assumed Yamaha",
                "plugin": "yamaha-musiccast",
                "config": {"host": "127.0.0.1", "port": dead_port, "zone": "main"},
            },
        ]
    }).encode("utf-8")

    class InvH(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", str(len(inv_payload)))
            self.end_headers()
            self.wfile.write(inv_payload)

    hub_srv = HTTPServer(("127.0.0.1", HUB_API_PORT), InvH)
    threading.Thread(target=hub_srv.serve_forever, daemon=True).start()

    with tempfile.TemporaryDirectory() as tmp:
        p = subprocess.run([binary, "--probe", "127.0.0.1", str(port), "main"],
                           capture_output=True, text=True, check=True)
        assert ("power=off" in p.stdout and "volume=60/161" in p.stdout
                and "volumeText=-50.5 dB" in p.stdout and "soundMode=Surround Decoder" in p.stdout
                and "input=hdmi1" in p.stdout), p.stdout

        sock_path = os.path.join(tmp, "yamaha_musiccast.sock")
        hub_sock_path = os.path.join(tmp, "hub.sock")
        hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        hub_sock.bind(hub_sock_path)
        hub_sock.settimeout(0.25)

        state_times = []
        reported_ids = set()
        latest_states = {}
        replies = {}
        stop_rx = threading.Event()

        def reader():
            while not stop_rx.is_set():
                try:
                    data, _ = hub_sock.recvfrom(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                obj = json.loads(data.decode("utf-8"))
                if "states" in obj:
                    state_times.append(time.monotonic())
                    for s in obj["states"]:
                        reported_ids.add(s["device"])
                        latest_states[s["device"]] = s
                elif "id" in obj:
                    replies[obj["id"]] = obj

        threading.Thread(target=reader, daemon=True).start()
        env = dict(os.environ, HARMONY_HUB_SOCKET=hub_sock_path, HARMONY_PLUGIN_DATA=os.path.join(tmp, "data"))
        proc = subprocess.Popen([binary, sock_path], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            for _ in range(50):
                if os.path.exists(sock_path):
                    break
                time.sleep(0.05)

            def wait_for(pred, timeout=4.0):
                end = time.time() + timeout
                while time.time() < end:
                    if pred():
                        return True
                    time.sleep(0.03)
                return pred()

            # Streaming inventory + ']' in input name + X-AppPort + volumeText/soundMode + strict stateSource filter
            assert wait_for(lambda: latest_states.get("12", {}).get("input") == "HDMI [1]"
                            and "15" in latest_states and "16" in latest_states and "17" in latest_states), latest_states
            assert abs(latest_states["12"]["volume"] - (60 / 161)) < 0.01
            # Device 12 (auto): follows receiver actual_volume (db: 60 * 0.5 - 80.5 = -50.5 dB) + soundMode
            assert latest_states["12"].get("volumeText") == "-50.5 dB", latest_states["12"]
            assert latest_states["12"].get("soundMode") == "Surround Decoder", latest_states["12"]
            # Device 15 (scale override): converts receiver dB to Yamaha numeric scale (30)
            assert latest_states["15"].get("volumeText") == "30", latest_states["15"]
            # Device 16 (percent override): omits volumeText so remotes fall back to %
            assert "volumeText" not in latest_states["16"], latest_states["16"]
            assert latest_states["16"].get("soundMode") == "Surround Decoder", latest_states["16"]
            # Device 17 (soundbar without actual_volume): falls back to raw 0..60 numeric scale
            assert latest_states["17"].get("volumeText") == "30", latest_states["17"]
            assert "soundMode" not in latest_states["17"], latest_states["17"]
            assert avr.app_port is not None and avr.app_port > 0, "X-AppPort was not sent"
            assert "97" not in reported_ids, reported_ids

            # Native UDP push event (zero-polling instant update — poll interval is 30s!)
            # UDP packet omits actual_volume; calibrated delta updates volumeText immediately (90 -> -35.5 dB / 45)
            avr.zones["main"].update({"power": "on", "volume": 90, "mute": True, "input": "spotify"})
            avr.playback = "play"
            t0 = time.time()
            assert avr.push_udp({
                "main": {"power": "on", "volume": 90, "mute": True, "input": "spotify"},
                "netusb": {"play_info_updated": True},
            })
            assert wait_for(lambda: latest_states.get("12", {}).get("power") == "on"
                            and latest_states.get("12", {}).get("muted") is True
                            and latest_states.get("12", {}).get("input") == "Spotify"
                            and latest_states.get("12", {}).get("volumeText") == "-35.5 dB"
                            and latest_states.get("15", {}).get("volumeText") == "45"
                            and latest_states.get("12", {}).get("playing") == "playing", timeout=3.0), latest_states
            elapsed = time.time() - t0
            assert elapsed < 2.5, f"UDP push slow: {elapsed:.2f}s"

            # Verify stop -> "idle" via UDP play_info_updated event
            avr.playback = "stop"
            assert avr.push_udp({"netusb": {"play_info_updated": True}})
            assert wait_for(lambda: latest_states.get("12", {}).get("playing") == "idle", timeout=3.0), latest_states

            tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)

            def send_cmd(req_id, dev_id, cmd, p_num=port, value=0, zone="main", mac=""):
                cfg = {"host": "127.0.0.1", "port": p_num, "zone": zone}
                if mac:
                    cfg["mac"] = mac
                tx.sendto(json.dumps({
                    "id": req_id, "plugin_id": "yamaha-musiccast", "device_id": dev_id,
                    "command": cmd, "action": "tap", "value": value, "config": cfg
                }).encode("utf-8"), sock_path)
                assert wait_for(lambda: req_id in replies), f"no reply for {req_id}"
                return replies[req_id]

            # Proportional 0..100 Volume scaling (50% of 161 -> 81, 100% -> 161)
            assert send_cmd("y0", "12", "Volume", value=50)["ok"] is True
            assert avr.zones["main"]["volume"] == 81, avr.zones["main"]["volume"]
            assert send_cmd("y1", "12", "Volume", value=100)["ok"] is True
            assert avr.zones["main"]["volume"] == 161, avr.zones["main"]["volume"]

            # Rapid commands obey REPORT_MIN_GAP_MS (200ms in test build)
            t_mark = len(state_times)
            assert send_cmd("y2", "12", "MuteToggle")["ok"] is True
            assert send_cmd("y4", "12", "Pause")["ok"] is True
            assert wait_for(lambda: latest_states.get("12", {}).get("muted") is False
                            and latest_states.get("12", {}).get("playing") == "paused"), latest_states
            gaps = [state_times[i] - state_times[i - 1] for i in range(max(1, t_mark), len(state_times))]
            assert all(g >= 0.16 for g in gaps), f"rate limit violated: {gaps}"

            # PureDirectOn updates soundMode -> "Pure Direct"
            assert send_cmd("y5", "12", "PureDirectOn")["ok"] is True
            assert wait_for(lambda: latest_states.get("12", {}).get("soundMode") == "Pure Direct"), latest_states

            # Command-only devices (Zone 2, WoL) must NOT leak to device_state!
            assert send_cmd("y3", "13", "PowerOn", zone="zone2")["ok"] is True
            assert avr.zones["zone2"]["power"] == "on"
            assert send_cmd("w1", "14", "PowerOn", p_num=dead_port, mac="11:22:33:44:55:66")["ok"] is True
            assert send_cmd("b1", "12", "BogusCmd")["ok"] is False
            time.sleep(0.4)
            assert reported_ids == {"12", "15", "16", "17"}, f"unexpected devices in state reports: {reported_ids}"

            tx.close()
            print(f"[+] ALL yamaha-musiccast tests passed (UDP push in {elapsed*1000:.0f} ms, idle state, strict stateSource, 0-100%, rate limit)!")
        finally:
            stop_rx.set()
            proc.terminate()
            proc.wait(timeout=5)
            hub_sock.close()
    httpd.shutdown()
    hub_srv.shutdown()


if __name__ == "__main__":
    main()
