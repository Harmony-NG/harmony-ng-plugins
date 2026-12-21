#!/usr/bin/env python3
"""sonos-upnp Now Playing: verifies live metadata datagrams sent to HARMONY_HUB_SOCKET
for Spotify queue tracks (with double-escaped XML), paused/loading/stopped states,
seeks, TuneIn radio streamContent ("Artist - Title"), pipe-delimited SiriusXM/Sonos Radio
streamContent, ZPSTR_BUFFERING fallback to station name, TV input, offline clear, and
clean shutdown clear. Usage: test_now_playing.py <bin> <work>"""
import html, http.server, json, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18090


def serve(port, handler):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def reply(self):
            n = int(self.headers.get('Content-Length') or 0)
            self.rfile.read(n)
            code, body = handler(self.path, self.headers)
            data = body.encode()
            self.send_response(code)
            self.send_header('Content-Length', str(len(data)))
            self.send_header('Connection', 'close')
            self.end_headers()
            try:
                self.wfile.write(data)
            except OSError:
                pass

        do_GET = do_POST = reply

        def log_message(self, *a):
            pass

    srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def didl(inner):
    return html.escape('<DIDL-Lite xmlns:dc="http://purl.org/dc/elements/1.1/" '
                       'xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/" '
                       'xmlns:r="urn:schemas-rinconnetworks-com:metadata-1-0/">'
                       '<item id="1">' + inner + '</item></DIDL-Lite>', quote=True)


class Speaker:
    def __init__(self):
        self.delay = 0
        self.state = 'PLAYING'
        self.uri = 'x-rincon-queue:RINCON_NP#0'
        self.track_uri = 'x-sonos-spotify:spotify%3atrack%3a1?sid=12&amp;flags=8224'
        self.duration = '0:03:45'
        self.rel_time = '0:01:12'
        self.media_md = ''
        self.track_md = didl(
            '<dc:title>Tom &amp; Jerry</dc:title>'
            '<dc:creator>Simon &amp; Garfunkel</dc:creator>'
            '<upnp:album>Best &amp; Greatest</upnp:album>'
        )
        self.port = serve(0, self.answer).server_address[1]

    def answer(self, path, headers):
        action = headers['SOAPACTION'].split('#')[1].strip('"')
        if self.delay and action.startswith('Get'):
            time.sleep(self.delay)
        if action == 'GetZoneGroupState':
            return 500, '<s:Envelope><errorCode>501</errorCode></s:Envelope>'
        out = {
            'GetTransportInfo': '<CurrentTransportState>%s</CurrentTransportState>' % self.state,
            'GetVolume': '<CurrentVolume>30</CurrentVolume>',
            'GetMute': '<CurrentMute>0</CurrentMute>',
            'GetMediaInfo': '<CurrentURI>%s</CurrentURI><CurrentURIMetaData>%s</CurrentURIMetaData>' % (
                self.uri, self.media_md),
            'GetPositionInfo': '<TrackURI>%s</TrackURI><TrackDuration>%s</TrackDuration>'
                               '<RelTime>%s</RelTime><TrackMetaData>%s</TrackMetaData>' % (
                                   self.track_uri, self.duration, self.rel_time, self.track_md),
        }.get(action, '')
        return 200, '<s:Envelope><s:Body>%s</s:Body></s:Envelope>' % out


S = Speaker()
devices = [{
    'id': '42',
    'name': 'Living Room Sonos',
    'plugin': 'sonos-upnp',
    'stateSource': 'plugin',
    'config': {'host': '127.0.0.1', 'port': S.port},
}]


def hub(path, headers):
    return 200, json.dumps({'devices': devices})


serve(HUB_PORT, hub)
os.makedirs(WORK, exist_ok=True)
hub_sock = os.path.join(WORK, 'hub_np.sock')
if os.path.exists(hub_sock):
    os.unlink(hub_sock)
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind(hub_sock)
np_msgs = []


def listen():
    while True:
        msg = json.loads(rx.recv(8192))
        if 'now_playing' in msg:
            np_msgs.append(msg)


threading.Thread(target=listen, daemon=True).start()


def last_np():
    return np_msgs[-1]['now_playing'] if np_msgs else {}


def np_becomes(timeout=5, **want):
    return wait_for(lambda: np_msgs and all(last_np().get(k, 'missing') == v for k, v in want.items()), timeout)


p = Plugin(BIN, WORK, 'sonos-upnp', {'HARMONY_HUB_SOCKET': hub_sock})
try:
    check('Spotify queue track with double-escaped XML',
          np_becomes(6, state='playing', device_id='42', host='127.0.0.1',
                     title='Tom & Jerry', artist='Simon & Garfunkel', album='Best & Greatest',
                     app='Spotify', duration_s=225, elapsed_s=72))
    check('reporter is sonos-upnp', np_msgs[-1]['reporter'] == 'sonos-upnp')

    S.state = 'PAUSED_PLAYBACK'
    check('paused keeps metadata', np_becomes(5, state='paused', title='Tom & Jerry', artist='Simon & Garfunkel'))

    S.state = 'PLAYING'
    S.rel_time = '0:02:30'
    check('seek jump >= 5 s emits immediately', np_becomes(5, state='playing', elapsed_s=150))

    S.state = 'TRANSITIONING'
    check('TRANSITIONING reports loading', np_becomes(5, state='loading'))

    # TuneIn radio stream where TrackURI is unrecognized -> must preserve app='TuneIn'
    S.state = 'PLAYING'
    S.uri = 'x-sonosapi-stream:s12345?sid=254&amp;flags=8224'
    S.track_uri = 'aac://stream.example.org/radio.aac'
    S.duration = 'NOT_IMPLEMENTED'
    S.rel_time = '0:00:05'
    S.media_md = didl('<dc:title>BBC Radio 6 Music</dc:title>')
    S.track_md = didl('<r:streamContent>Radiohead - Karma Police</r:streamContent>')
    check('TuneIn radio splits Artist - Title and keeps app',
          np_becomes(5, state='playing', title='Karma Police', artist='Radiohead',
                     album='', app='TuneIn', duration_s=0, elapsed_s=5))

    # Pipe-delimited SiriusXM / Sonos Radio format
    S.track_md = didl('<r:streamContent>TYPE=SNG|TITLE Midnight City|ARTIST M83|ALBUM Hurry Up</r:streamContent>')
    check('pipe-delimited streamContent parses TITLE/ARTIST/ALBUM',
          np_becomes(5, state='playing', title='Midnight City', artist='M83', album='Hurry Up', app='TuneIn'))

    # ZPSTR_BUFFERING placeholder falls back to station name from CurrentURIMetaData
    S.track_md = didl('<dc:title>x-sonosapi-stream:raw</dc:title><r:streamContent>ZPSTR_BUFFERING</r:streamContent>')
    check('ZPSTR_BUFFERING and raw URI fall back to station name',
          np_becomes(5, state='playing', title='BBC Radio 6 Music', artist='', album='', app='TuneIn'))

    # TV input with no metadata
    S.uri = 'x-sonos-htastream:RINCON_NP:spdif'
    S.track_uri = 'x-sonos-htastream:RINCON_NP:spdif'
    S.media_md = ''
    S.track_md = ''
    check('TV input uses TV title and app', np_becomes(5, state='playing', title='TV', app='TV'))

    # Stopped clears metadata and does not spam duplicates
    S.state = 'STOPPED'
    check('STOPPED clears now playing',
          np_becomes(5, state='stopped', title='', artist='', album='', app='', duration_s=0, elapsed_s=0))
    stopped_count = len(np_msgs)
    time.sleep(2.0)
    check('stopped does not spam duplicate datagrams', len(np_msgs) == stopped_count)

    # Playing again, then speaker goes offline -> emits stopped
    S.state = 'PLAYING'
    check('playing again before offline test', np_becomes(5, state='playing', title='TV'))
    S.delay = 3.0
    check('offline speaker clears now playing', np_becomes(10, state='stopped', title=''))
    S.delay = 0
    check('speaker back online resumes now playing', np_becomes(10, state='playing', title='TV'))
finally:
    check('clean stop', p.stop() == 0)

check('shutdown while playing emits stopped', np_becomes(2, state='stopped', title=''))
if failures:
    print(open(os.path.join(WORK, 'plugin.log')).read()[-3000:])
sys.exit(1 if failures else 0)
