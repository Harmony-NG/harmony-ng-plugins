#!/usr/bin/env python3
"""End-to-end host test of apple-tv against fake Apple TV Companion Link servers.

Usage: test_fake_apple_tv.py <apple_tv binary> <work dir>
Uses only Python 3 stdlib + scripts/fake_ws.py helpers.
"""
import os
import shutil
import socket
import sys
import threading
import time
import traceback

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402
from fake_apple_tv import FakeAppleTV, FakeMDNS, check_seen  # noqa: E402


BIN, WORK = sys.argv[1], sys.argv[2]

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
