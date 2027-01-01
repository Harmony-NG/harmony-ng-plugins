import os, socket, subprocess, tempfile, threading, time, json, unittest
from http.server import BaseHTTPRequestHandler, HTTPServer
from html import escape
from pathlib import Path
def encode(obj): return json.dumps(obj).encode()


class Speaker(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        action = self.headers["SOAPACTION"].strip('"').split("#")[-1]
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        self.server.calls.append((action,body))
        if action == "Play":
            self.server.played.set()
        if action == self.server.pause:
            self.server.paused.set()
            self.server.resume.wait(8)
        if action == self.server.drop:
            self.server.drop = None
            self.close_connection = True
            return
        reply = ""
        if action == "GetZoneGroupState":
            extra = '<ZoneGroupMember UUID="other" Location="http://127.0.0.2:1400/x"/>' if self.server.group else ""
            xml = f'<ZoneGroup Coordinator="room"><ZoneGroupMember UUID="room" Location="http://127.0.0.1:{self.server.server_port}/x" ZoneName="Studio"/>{extra}</ZoneGroup>'
            reply = f"<ZoneGroupState>{escape(xml)}</ZoneGroupState>"
        elif action == "Browse":
            playlist = "SQ:" in body
            tag = "container" if playlist else "item"
            uri = "file:///jazz" if playlist else "x-sonosapi-stream:jazz"
            xml = f'<{tag} id="1"><dc:title>Jazz</dc:title><res>{uri}</res></{tag}>'
            reply = f"<Result>{escape(xml)}</Result><TotalMatches>1</TotalMatches>"
        elif action == "AddURIToQueue":
            reply = "<FirstTrackNumberEnqueued>12</FirstTrackNumberEnqueued>"
        data = f"<Response>{reply}</Response>".encode()
        self.send_response(200)
        self.send_header("Content-Length",str(len(data)))
        self.end_headers()
        try:
            self.wfile.write(data)
        except BrokenPipeError:
            if action != self.server.pause:
                raise


class Gateway:
    def __init__(self, exe):
        self.tmp = tempfile.TemporaryDirectory()
        self.sock = socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
        self.sock.settimeout(6)
        self.path = self.tmp.name+"/plugin"
        self.sock.bind(self.tmp.name+"/hub")
        self.proc = subprocess.Popen([exe,self.path],env=dict(os.environ,HARMONY_HUB_SOCKET=self.sock.getsockname()))
        for _ in range(100):
            if Path(self.path).exists():
                break
            time.sleep(.01)
        self.seq = 0

    def __call__(self, req):
        self.seq += 1
        args = req["args"]
        msg = dict(id=f"123-{self.seq}", command="app", action="ask", ask=args["action"],
                   app="sonos-browser",slot=getattr(self,"slot",2),params=args["params"])
        self.last = req
        self.sock.sendto(encode(msg),self.path)
        while True:
            result = json.loads(self.sock.recv(8192))
            if result.get("id")==msg["id"]:
                return dict(id=req["id"],ok=result["ok"],code=200 if result["ok"] else 400,error=result.get("reason",""),result=result.get("data"))

    def close(self):
        self.proc.terminate()
        self.proc.wait(3)
        self.sock.close()
        self.tmp.cleanup()


class Fixture(unittest.TestCase):
    room = False

    def setUp(self):
        srv = HTTPServer(("127.0.0.1",0),Speaker)
        srv.calls = []
        srv.group = False
        srv.drop = srv.pause = None
        srv.paused = threading.Event()
        srv.resume = threading.Event()
        srv.played = threading.Event()
        self.ssdp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.ssdp.bind(("127.0.0.1", 0))
        self.ssdp.settimeout(2)
        self.addCleanup(self.ssdp.close)
        threading.Thread(target=srv.serve_forever,daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.addCleanup(srv.resume.set)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        folder = tmp.name
        self.srv = srv
        exe = folder+"/mock"
        wrapper=Path(folder)/"fixture.c"
        wrapper.write_text("""
#define main sonos_main
#include "sonos_upnp.c"
#undef main
int main(int argc, char **argv) {
    inv_device("{\\"id\\":\\"1\\",\\"plugin\\":\\"sonos-upnp\\",\\"stateSource\\":\\"plugin\\"}",
               "{\\"host\\":\\"127.0.0.1\\",\\"port\\":%d}");
    inv_device("{\\"id\\":\\"2\\",\\"plugin\\":\\"sonos-upnp\\"}",
               "{\\"host\\":\\"127.0.0.1\\",\\"port\\":%d}");
    inv_done();
    if (s_nst != 1 || nplayers != 2) return 2;
    s_st[0].due=plg_mono_ms()+60000;
    if (%d) {
        strcpy(players[1].host, "Studio");
        s_nm = 1;
        strcpy(s_m[0].ip, "127.0.0.1");
        s_m[0].port = %d;
    }
    return sonos_main(argc,argv);
}
""" % (srv.server_port, srv.server_port, self.room, srv.server_port))
        root=Path(__file__).resolve().parent
        subprocess.run(["cc","-Os","-I"+str(root.parent/"common"),"-I"+str(root),
                        '-DSSDP_ADDR="127.0.0.1"', f"-DSSDP_PORT={self.ssdp.getsockname()[1]}",
                        "-DHUB_API_PORT=1",str(wrapper),"-o",exe],check=True)
        gateway = Gateway(exe)
        self.addCleanup(gateway.close)
        self.gateway = gateway


    def ask(self, action, **params):
        return self.gateway(dict(id=1, args=dict(action=action, params=params)))


class RoomTest(Fixture):
    room = True

    def test_rediscover_on_lost_layout(self):
        self.srv.drop = "GetZoneGroupState"
        def discover():
            _, addr = self.ssdp.recvfrom(2048)
            self.ssdp.sendto(f"ZonePlayer\r\nLOCATION: http://127.0.0.1:{self.srv.server_port}/x\r\n".encode(), addr)
        listener = threading.Thread(target=discover)
        listener.start()
        self.addCleanup(listener.join)
        page = self.ask("browse", section="Playlists", page=0, player=1)
        self.assertTrue(page["ok"], page)
        self.assertEqual(page["result"]["room"], "Studio")
        self.assertEqual([a for a, _ in self.srv.calls], ["GetZoneGroupState", "GetZoneGroupState", "Browse"])


class GatewayTest(Fixture):
    def test_slow_add_continues_after_reply(self):
        self.srv.pause = "AddURIToQueue"
        page = self.ask("browse", section="Playlists", page=0)["result"]
        start = time.monotonic()
        result = self.ask("play", row=0, token=page["token"])
        self.assertLess(time.monotonic() - start, 5)
        self.assertIn("Still starting", result["error"])
        self.assertEqual(self.ask("browse", section="Playlists", page=0)["error"], "busy")
        self.srv.resume.set()
        self.assertTrue(self.srv.played.wait(2))
        self.assertEqual([a for a, _ in self.srv.calls][-4:],
                         ["AddURIToQueue", "SetAVTransportURI", "Seek", "Play"])
        self.assertEqual(sum(a == "AddURIToQueue" for a, _ in self.srv.calls), 1)

    def test_browse_interrupts_state_read(self):
        self.srv.pause = "GetTransportInfo"
        self.assertTrue(self.ask("browse", section="Playlists", page=0)["ok"])
        self.assertTrue(self.srv.paused.wait(3))
        threading.Timer(0.4, self.srv.resume.set).start()
        result = self.ask("browse", section="Favourites", page=0)
        self.assertTrue(result["ok"], result)
        self.assertEqual(result["result"]["t0"], "Jazz")

    def test_slot_limits(self):
        req = dict(id=1, args=dict(action="now", params={}))
        for slot in (0, 1, 4, 5, 6, 7):
            self.gateway.slot = slot
            self.assertEqual(self.gateway(req)["ok"], 1 <= slot <= 6, slot)

    def test_remote(self):
        gateway, srv = self.gateway, self.srv
        for key, drop in zip(["list","fav","fav"], ["GetZoneGroupState","Browse",None]):
            srv.drop = drop
            srv.calls.clear()
            def ask(action, **params):
                return gateway(dict(id=1,args=dict(action=action,params=params)))
            self.assertTrue(ask("now")["ok"])
            self.assertFalse(ask("now",player=1)["ok"])
            self.assertFalse(ask("browse",section="Favourites",page=0,player=10)["ok"])
            ans=ask("browse",section="Playlists" if key=="list" else "Favourites",page=0,digits="")
            self.assertTrue(ans["ok"],ans)
            page=ans["result"]
            self.assertEqual(page["t0"],"Jazz")
            self.assertEqual(page["room"],"Studio")
            self.assertFalse(any(a=="Play" for a,b in srv.calls))
            if drop:
                self.assertEqual(sum(a == drop for a, _ in srv.calls), 2)
            gateway.slot=3
            self.assertFalse(ask("play",row=0,token=page["token"])["ok"])
            gateway.slot=2
            result=ask("play",row=0,token=page["token"])
            self.assertEqual(result["ok"],not srv.group,result)
            self.assertFalse(gateway(gateway.last)["ok"])
            actions=[a for a,b in srv.calls if a not in ("Browse","GetZoneGroupState")]
            expect=["SetAVTransportURI","Play"]
            if key=="list":
                expect=["AddURIToQueue","SetAVTransportURI","Seek","Play"]
                self.assertIn("<Target>12</Target>",dict(srv.calls)["Seek"])
            self.assertEqual(actions,[] if srv.group else expect)
            srv.group = key=="fav"
        srv.drop=None
        search=gateway(dict(id=1,args=dict(action="browse",params=dict(section="Search",page=0,player=1,digits="5299"))))
        self.assertEqual(search["result"]["t0"],"Jazz")
        self.assertEqual(search["result"]["t1"],"Jazz")

    def test_lost_play_reply(self):
        gateway, srv = self.gateway, self.srv
        srv.drop = "Play"
        def ask(action, **params):
            return gateway(dict(id=1, args=dict(action=action, params=params)))
        page = ask("browse", section="Playlists", page=0)["result"]
        self.assertFalse(ask("play", row=0, token=page["token"])["ok"])
        self.assertFalse(ask("play", row=0, token=page["token"])["ok"])
        actions = [action for action, _ in srv.calls]
        self.assertEqual(actions.count("Play"), 1)
        self.assertEqual(actions.count("AddURIToQueue"), 1)
        self.assertNotIn("RemoveTrackRangeFromQueue", actions)
