#!/usr/bin/env python3
"""Host test of apple-tv with a fake Hub and fake Apple TVs: the power state that it reports.

Usage: test_power.py <apple_tv binary> <work dir>, with PART=states, commands, loss, waits, dead, many, slow, missed, mute, silent, numbers<number> or leaks.
The binary is built with HUB_API_PORT=18089, and with shorter times: RETRY_UNIT_MS=100 (waits of 0.5, 1, 3, 6, 12
and 30 s), LOST_MS=3000, STEADY_MS=4000 and QUIET_MS=3000 (not for commands); for silent with MUTE_UNIT_MS=100 as well; for leaks (CYCLES=300) with RETRY_UNIT_MS=1 and STEADY_MS=0; for missed and mute with only STEADY_MS=1000;
for numbers with STEADY_MS=1000, LOST_MS=12000, QUIET_MS=6000 and XID_FIRST, 11 below that number. The times of reports (2 and 25 s) and of a power command (8 s) are the real ones.
"""
import os
import re
import socket
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import check, failures  # noqa: E402
from fake_hub import Hub  # noqa: E402
from fake_apple_tv import FakeAppleTV, FakeMDNS, check_seen  # noqa: E402
from fake_list import HubList, dev, pair, serve_list  # noqa: E402

BIN, WORK, PART = sys.argv[1], sys.argv[2], os.environ['PART']
MANIFEST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')
SLEEP, WAKE, SELECT = 12, 13, 6
OFF, ON, UNKNOWN, GONE = ('off', True), ('on', True), ('unknown', True), ('unknown', False)
UNIT, LOST, QUIET, ANSWER, HOLD, GAP = 0.1, 3.0, 3.0, 10.0, 8.0, 2.0

hub, reports, wrong = None, [], []
sent = {}   # id(tv): the keys that this test caused
tvs = []


def new_tv(n=1, *hosts):
    """An Apple TV at 127.0.0.n, with a pairing"""
    tv = FakeAppleTV(atv_id=f'ATV-{n}', address=f'127.0.0.{n}')
    tv.host, tv.keys = f'127.0.0.{n}', []
    pair(WORK, tv, tv.host, *hosts)
    tvs.append(tv)
    sent[id(tv)] = []
    return tv


def of(tv, id=None, **more):
    return dev(id or tv.host[-1], tv.host, config={'host': tv.host, 'port': tv.port}, **more)


def note(m):
    if m and 'reporter' in m:
        reports.append((time.monotonic(), {s['device']: (s['power'], s['available']) for s in m['states']}))
        for s in m['states']:
            if (s['power'], s['available']) not in (OFF, ON, UNKNOWN, GONE) or \
                    any(s[k] is not None for k in s if k not in ('device', 'power', 'available')):
                wrong.append(s)


def pump(seconds):
    end = time.monotonic() + seconds
    while (left := end - time.monotonic()) > 0:
        note(hub.read(min(left, 0.02)))


def until(cond, timeout=5.0):
    end = time.monotonic() + timeout
    while not cond() and time.monotonic() < end:
        pump(0.02)
    return bool(cond())


def shown(id=1):
    return reports[-1][1].get(str(id)) if reports else None


def since(t, id=1):
    """What was reported after t, without the repeats"""
    out = []
    for at, r in reports:
        if at > t and (not out or out[-1] != r.get(str(id))):
            out.append(r.get(str(id)))
    return out


def reported(name, want, timeout, id=1, least=0.0):
    """The state is reported in this time: from least to timeout seconds"""
    t0 = time.monotonic()
    ok = until(lambda: shown(id) == want, timeout + 1)
    took = time.monotonic() - t0
    check_seen(f'{name}: {want[0]}{"" if want[1] else ", not available"}', ok and least <= took <= timeout, (shown(id), round(took, 2), timeout))
    return took


def logged(text):
    with open(hub.log_path) as f:
        return len(re.findall(text, f.read()))


def start(*devices, mdns=9, env=None):
    global hub
    HubList.devices, HubList.mode, HubList.reads, HubList.wait = list(devices), 'ok', 0, 0.0
    reports.clear()
    hub = Hub(BIN, WORK, MANIFEST, env_extra={'ATV_MDNS_ADDR': '127.0.0.1', 'ATV_MDNS_PORT': str(mdns), 'ATV_DEBUG': '1', **(env or {})})
    check('the plugin starts', hub.started)


def set_list(*devices):
    HubList.devices = list(devices)
    hub.event('config_changed', {'files': ['devices']})


def command(tv, name, *codes, id=None, action='tap'):
    """codes: what the Apple TV must get from it"""
    sent[key(tv)] += codes
    hub.send(name, action=action, device_id=str(id or tv.host[-1]), config={'host': tv.host, 'port': tv.port})


def key(tv):
    return id(tv)


def drain(tv):
    """The keys that came in go to tv.keys, the questions for the state to tv.asked"""
    while (e := tv.next_event(0.001)):
        if e[0] == '_hidC' and e[1]['_hBtS'] == 1:
            tv.keys.append(e[1]['_hidC'])
        elif e[0] == 'FetchAttentionState':
            tv.asked = getattr(tv, 'asked', 0) + 1
    return len(tv.keys)


def asked(tv):
    drain(tv)
    return getattr(tv, 'asked', 0)


def key_time(tv, name='Select', code=SELECT, timeout=5.0):
    """Seconds until a key is there"""
    n, t0 = drain(tv), time.monotonic()
    command(tv, name, code)
    while drain(tv) == n and time.monotonic() - t0 < timeout:
        pass
    return time.monotonic() - t0


def finish():
    """No key and no packet that this test did not ask for, and nothing in a report that is not known"""
    pump(0.1)
    for tv in tvs:
        drain(tv)
        check_seen(f'{tv.host}: no key, Wake or Sleep of its own', tv.keys == sent[id(tv)], (tv.keys[-9:], sent[id(tv)][-9:]))
        check_seen(f'{tv.host}: it asks for TVSystemStatus and nothing else', set(tv.interests) <= {'TVSystemStatus'}, set(tv.interests))
    check('no Wake-on-LAN of its own', logged('Wake-on-LAN sent') == 0)
    check_seen('every report is right', not wrong, wrong[:2])
    gaps = [b - a for (a, _), (b, _) in zip(reports, reports[1:])]
    check_seen('at most one report every 2 s, one at least every 45 s', all(GAP - 0.05 < g < 45 for g in gaps), sorted(gaps)[:3] + sorted(gaps)[-1:])
    check('stops cleanly', hub.stop() == 0)


def states():
    tv = new_tv()
    pair_of_hosts = [of(tv), of(tv, 2)]
    for value, want in ((1, OFF), (2, ON), (3, ON), (4, ON), (7, UNKNOWN), (None, UNKNOWN)):
        tv.attention_state = value
        t0 = time.monotonic()
        start(*pair_of_hosts)
        reported(f'at the start, state {value}', want, 2.0)
        check_seen(f'state {value}: nothing else before', since(t0) == [want], since(t0))
        check('both devices of this Apple TV', shown(1) == shown(2))
        if value is not None:
            check('stops cleanly', hub.stop() == 0)
    pump(GAP)
    for state, want in ((1, OFF), (3, ON), (2, ON), (1, OFF), (4, ON), (1, OFF), (None, UNKNOWN), (3, ON), (9, UNKNOWN), (1, OFF)):
        tv.set_state(state)
        reported(f'event {state}', want, 0.5)
        pump(GAP + 0.1)
    for state in (3, 1, 2, 1, 4, 1, 3, 1, 2, 1):
        tv.set_state(state)
        pump(0.25)
    tv.set_state(3)
    reported('after ten changes in a row, the last', ON, 2.5)
    pump(GAP + 0.1)
    n = len(reports)
    tv.set_state(1)
    until(lambda: len(reports) > n)
    tv.set_state(3)
    reported('a change just after a report', ON, 2.5)
    pump(GAP + 0.1)
    n = len(tv.conns)
    for i in range(6):
        tv.push('_iMC', {'pad': bytes(147000)}, 40, 0.005)
        pump(0.3)
    check('147 KB messages: the state stays, on the same connection', shown() == ON and len(tv.conns) == n)
    tv.set_state(1)
    reported('an event behind them', OFF, 0.5)
    n = asked(tv)
    pump(1.0)
    tv.fault = lambda cmd, content: 'error' if cmd == 'FetchAttentionState' else None
    pump(QUIET + 0.5)
    check_seen('a check that is refused does not undo an event', asked(tv) == n + 1 and shown() == OFF, (asked(tv) - n, shown()))
    tv.fault = None
    pump(QUIET)
    finish()
    for fault, timeout in (('error', 2.0), ('none', 4.0)):
        tv.fault = lambda cmd, content, f=fault: f if cmd == 'FetchAttentionState' else None
        start(of(tv))
        reported(f'the question gets {fault}', UNKNOWN, timeout)
        pump(GAP)
        tv.set_state(1)
        reported('and an event tells', OFF, 0.5)
        check('stops cleanly', hub.stop() == 0)


def commands():
    tv, two = new_tv(), new_tv(2)
    tv.show_delay = two.show_delay = 1.5
    start(of(tv), of(two))
    reported('at the start', ON, 2.0)
    pump(GAP)
    for name, code, want, old in (('PowerOff', SLEEP, OFF, ON), ('PowerOn', WAKE, ON, OFF), ('PowerToggle', SLEEP, OFF, ON), ('PowerToggle', WAKE, ON, OFF)):
        t0 = time.monotonic()
        command(tv, name, code)
        took = reported(name, want, 1.5 + 0.6)
        check_seen(f'{name}: not before the event, and never the old state', took > 1.4 and old not in since(t0), (took, since(t0)))
        pump(GAP + 0.1)
    # PowerOff and at once PowerOn: "on" from before must not look like the result
    t0 = time.monotonic()
    command(tv, 'PowerOff', SLEEP)
    pump(0.3)
    tv.show_delay = 4.0
    command(tv, 'PowerOn', WAKE)
    pump(1.0)
    check_seen('PowerOff, PowerOn: nothing is reported yet', since(t0) == [], since(t0))
    check('PowerOff, PowerOn: it goes off first', until(lambda: tv.attention_state == 1))
    pump(5.0)
    check_seen('PowerOff, PowerOn: only the state after both', since(t0) in ([], [ON]) and shown() == ON and tv.attention_state == 3, (since(t0), shown()))
    # no event: one question after 8 s
    tv.show_delay, tv.keys_change = None, True
    n, t0 = asked(tv), time.monotonic()
    command(tv, 'PowerOff', SLEEP)
    reported('no event: asked after 8 s', OFF, HOLD + 0.5, least=HOLD - 0.1)
    check_seen('nothing was reported meanwhile', since(t0) == [OFF], since(t0))
    check_seen('asked once for it', asked(tv) - n <= 1 + int((time.monotonic() - t0) / QUIET), asked(tv) - n)
    pump(GAP)
    tv.keys_change = False
    command(tv, 'PowerOn', WAKE)
    t0 = time.monotonic()
    pump(HOLD - 0.5)
    check_seen('it stays off: nothing is reported in the 8 s', since(t0) == [], since(t0))
    pump(1.0)
    check('it stays off: that is what is reported', shown() == OFF)
    tv.keys_change = True
    # the question after 8 s gets no answer
    tv.fault = lambda cmd, content: 'none' if cmd == 'FetchAttentionState' else None
    command(tv, 'PowerOn', WAKE)
    reported('no event and no answer', UNKNOWN, HOLD + 3.5, least=HOLD)
    tv.fault = None
    tv.show_delay = 0.2
    tv.set_state(1)
    pump(GAP + 0.1)
    check('an event tells again', shown() == OFF)
    # declined, and lost
    tv.fault = lambda cmd, content: 'error' if cmd == '_hidC' else None
    tv.keys_change = False
    t0 = time.monotonic()
    command(tv, 'PowerOn', WAKE)
    pump(1.0)
    check_seen('declined: no change', shown() == OFF and since(t0) in ([], [OFF]), (shown(), since(t0)))
    tv.set_state(3)
    reported('declined: the next event is not held back', ON, 2.5)
    pump(GAP)
    # another Apple TV while a command waits for its result: at most 8 s
    tv.fault, tv.keys_change, tv.show_delay = None, True, None
    command(tv, 'PowerOff', SLEEP)
    pump(0.2)
    two.set_state(1)
    reported('a change of another Apple TV meanwhile', OFF, HOLD + 0.5, id=2)
    check('no old state of the first with it', shown(1) != ON)
    tv.show_delay = 0.2
    # Disconnect, as at the end of an activity
    pump(GAP)
    n = len(tv.conns)
    command(tv, 'Disconnect')
    pump(1.0)
    tv.set_state(3)
    reported('Disconnect: the state goes on', ON, 0.5)
    check('Disconnect: on the same connection', len(tv.conns) == n)
    drain(tv)
    command(tv, 'Select', SELECT, action='press')
    pump(0.2)
    command(tv, 'Disconnect')
    pump(0.2)
    ups = []
    while (e := tv.next_event(0.05)):
        if e[0] == '_hidC':
            ups.append(e[1]['_hBtS'])
    check_seen('Disconnect lets go of a held key', ups == [1, 2], ups)
    tv.keys.append(SELECT)
    pump(0.7)
    finish()


def loss():
    tv = new_tv()
    start(of(tv))
    reported('at the start', ON, 2.0)
    pump(GAP + 2.0)
    for state, want in ((3, ON), (1, OFF)):
        tv.set_state(state)
        pump(GAP + 0.1)
        # back within the time that the last state counts
        t0 = time.monotonic()
        tv.close_all()
        pump(LOST + 1.0)
        check_seen(f'{want[0]}, a short loss: no unknown', set(since(t0)) <= {want} and len(tv.subscribed) >= 1, since(t0))
        pump(4.0)
        # and when it stays away
        tv.refuse = True
        t0 = time.monotonic()
        tv.close_all()
        reported(f'{want[0]}, lost', GONE, LOST + 0.3 + 0.2, least=LOST - 0.1)
        check_seen(f'{want[0]}, lost: no other state in between', set(since(t0)) <= {want, GONE}, since(t0))
        tv.attention_state = 4 - state
        tv.refuse = False
        n = len(tv.conns)
        until(lambda: len(tv.conns) > n, 14)
        reported(f'{want[0]}, back with another state', OFF if want == ON else ON, 2.0)
        pump(4.2)
    # changed while it was away for a moment
    t0 = time.monotonic()
    tv.close_all()
    tv.attention_state = 1 if tv.attention_state == 3 else 3
    now = OFF if tv.attention_state == 1 else ON
    reported('changed during a short loss', now, 0.5 + 2.0)
    check_seen('changed during a short loss: no unknown', UNKNOWN not in since(t0) and GONE not in since(t0), since(t0))
    pump(4.2)
    finish()


def waits():
    tv, now = new_tv(), ON
    start(of(tv))
    reported('at the start', ON, 2.0)
    pump(4.2)
    times, t0 = tv.refused, time.monotonic()
    tv.refuse = True
    tv.close_all()
    pump(23.5)
    waits = [round((b - a) / UNIT) for a, b in zip([t0] + times, times)]
    check_seen('waits of 5, 10, 30, 60, 120 between attempts', len(waits) == 5 and all(abs(w - x) <= 2 for w, x in zip(waits, (5, 10, 30, 60, 120))), waits)
    # a power command starts them again
    n = len(times)
    command(tv, 'PowerOn')
    until(lambda: logged('PowerOn not acknowledged') > 0, 14)
    n = len(times)
    t0 = time.monotonic()
    until(lambda: len(times) > n, 8)
    check_seen('a power command: the next attempt soon (5 s of calm)', 4.0 < time.monotonic() - t0 < 5.8, time.monotonic() - t0)
    tv.refuse = False
    n = len(tv.conns)
    until(lambda: len(tv.conns) > n, 14)
    reported('back', now, 2.0)
    # the pairing is removed on the Apple TV
    clients = dict(tv.paired_clients)
    tv.paired_clients.clear()
    pump(4.2)
    n = len(tv.conns)
    tv.close_all()
    until(lambda: logged('refuses the pairing') > 0, 5)
    pump(6.0)
    check_seen('a refused pairing: one attempt, logged once', len(tv.conns) == n + 1 and logged('refuses the pairing') == 1, (len(tv.conns) - n, logged('refuses the pairing')))
    check('a refused pairing: not available', shown() == GONE)
    hub.send('Pair', action='start_pair', config={'host': tv.host, 'port': tv.port}, host=tv.host, port=tv.port)
    pump(0.5)
    hub.send('Pair', action='finish_pair', pin=tv.pin, host=tv.host, port=tv.port)
    check('paired again: connected', until(lambda: logged(r'paired with') > 0, 20) and until(lambda: shown() == now, 8))
    check('its old pairings are not used', len(tv.paired_clients) == 1 and not set(clients) & set(tv.paired_clients))
    # not paired at all
    other = FakeAppleTV(address='127.0.0.9')
    n = len(reports)
    set_list(of(tv), dev(9, '127.0.0.9', config={'host': '127.0.0.9', 'port': other.port}))
    reported('not paired', GONE, 3.0, id=9)
    pump(3.0)
    check('not paired: no attempt', not other.conns and logged('is not paired: no power state') == 1)
    finish()


def dead():
    tv, two = new_tv(), new_tv(2)
    start(of(tv), of(two))
    reported('at the start', ON, 2.0)
    n, t0 = asked(tv), time.monotonic()
    pump(4 * QUIET + 0.5)
    check_seen('one question for each quiet interval, not more', asked(tv) - n in (3, 4), asked(tv) - n)
    check('the connection stays', len(tv.conns) == 1 and shown() == ON)
    tv.set_state(1, tell=False)
    reported('a check also corrects a missed event', OFF, QUIET + 0.5)
    # plug pulled: nothing closes the connection
    pump(GAP)
    tv.die()
    tv.refuse = True
    t0 = time.monotonic()
    reported('open but dead', GONE, QUIET + ANSWER + LOST + 0.6)
    check_seen('open but dead: the last state until then', set(since(t0)) <= {OFF, GONE}, since(t0))
    check('the other Apple TV goes on', shown(2) == ON and len(two.conns) == 1)
    tv.refuse = False
    tv.attention_state = 3
    n = len(tv.conns)
    until(lambda: len(tv.conns) > n, 14)
    reported('and back', ON, 2.0)
    finish()


def many():
    four = [new_tv(n) for n in (1, 2, 3, 4)]
    five, six = new_tv(5), new_tv(6)
    start(*[of(t) for t in four])
    for t in four:
        reported(f'{t.host}', ON, 2.5, id=t.host[-1])
    pump(GAP)
    # others get keys: none of the four loses its connection
    for other in (five, six, five):
        check(f'a key for {other.host}', key_time(other) < 1.0)
        pump(0.3)
        check('and it closes none of the four', all(len(t.conns) == 1 and is_open(t.conns[0]) for t in four) and not other.interests)
    for t in four:
        t.set_state(1)
    check('all four change', until(lambda: all(shown(t.host[-1]) == OFF for t in four), 2.5))
    # one goes away for good
    a, b, c, d = four
    b.refuse = True
    b.close_all()
    pump(LOST + GAP + 0.5)
    check('one is gone, the others are not', shown(2) == GONE and all(shown(n) == OFF for n in (1, 3, 4)))
    c.set_state(3)
    reported('another one changes', ON, 2.5, id=3)
    # the list
    pump(4.0)
    set_list(of(a), of(c), of(five))
    reported('one is added', ON, 6.0, id=5)
    check('two are removed', set(reports[-1][1]) == {'1', '3', '5'})
    pump(0.2)
    n = len(d.conns)
    pump(3.0)
    check('a removed one is left alone', len(d.conns) == n and not any(t.fileno() >= 0 and is_open(t) for t in d.conns))
    check('those that stay keep their connection', len(a.conns) == 1 and len(c.conns) == 1)
    d.set_state(1)
    set_list(dev(1, d.host, config={'host': d.host, 'port': d.port}), of(c), of(five))
    d.attention_state, a.attention_state = 3, 1
    reported('another address', ON, 4.0, id=1)
    check('another address: the connection to the old one is closed', until(lambda: not any(is_open(x) for x in a.conns), 1))
    set_list(of(c, source='assumed'), of(five))
    until(lambda: '3' not in reports[-1][1], 3)
    pump(0.2)
    check('state source off: no connection any more', not any(is_open(x) for x in c.conns))
    check('the key still works', key_time(c) < 1.0)
    pump(0.2)
    set_list(of(c), of(five))
    reported('state source on, over a session that a key opened', ON, 3.0, id=3)
    check('only once connected again', len(c.conns) == 2)
    c.set_state(1)
    reported('and it follows', OFF, 2.5, id=3)
    b.refuse = False
    finish()
    # by name, and with a port that has to be looked up; then it restarts with another port
    pair(WORK, a, 'localhost')
    mdns = FakeMDNS('fakeatv.local', a.port)
    a.attention_state = 1
    start(dev(7, 'localhost'), mdns=mdns.port)
    reported('a name, port looked up', OFF, 2.0, id=7)
    check('one lookup', mdns.queries == 1)
    again = FakeAppleTV(atv_id=a.atv_id.decode())
    again.sk, again.pk, again.paired_clients = a.sk, a.pk, a.paired_clients
    mdns.target_port = again.port
    a.srv.shutdown(socket.SHUT_RDWR)
    a.srv.close()
    a.close_all()
    reported('restarted with another port: found', ON, 3.0, id=7)
    check('one lookup more', mdns.queries == 2)
    check('stops cleanly', hub.stop() == 0)


def is_open(c):
    try:
        return c.fileno() >= 0 and bool(c.getpeername())
    except OSError:
        return False


def slow():
    tv, two = new_tv(), new_tv(2)
    # a port that nobody knows: every lookup waits in vain
    start(of(tv), dev(2, two.host, config={'host': two.host, 'port': 0}))
    reported('at the start', ON, 2.0)
    pump(1.0)
    slowest = max(key_time(tv) for _ in range(25))
    check_seen('keys during a lookup: at most 0.1 s', slowest < 0.1 and logged('not reached') == 0, (slowest, logged('not reached')))
    tv.set_state(1)
    reported('and events', OFF, 2.5)
    # a command that nothing answers
    t0 = time.monotonic()
    hub.send('PowerOn', device_id='2', config={'host': two.host, 'port': 0})
    check('a command without any answer ends', until(lambda: logged('PowerOn not acknowledged') > 0, 25))
    took = time.monotonic() - t0
    check_seen('within 13 s', took < 13, took)
    print(f'       (it took {took:.1f} s)')
    tv.set_state(3)
    reported('reports go on after it', ON, 2.5)
    # the same on a dead session, with a known port where nothing answers
    set_list(of(tv), of(two))
    reported('the port is known', ON, 14.0, id=2)
    pump(0.5)
    two.die()
    two.hang = True
    n, t0 = logged('PowerToggle|PowerOff not acknowledged'), time.monotonic()
    command(two, 'PowerOff')
    until(lambda: logged('PowerOff not acknowledged') > 0, 25)
    took = time.monotonic() - t0
    check_seen('a dead session, and a new one that hangs: within 13 s', took < 13, took)
    print(f'       (it took {took:.1f} s)')
    # a handshake that hangs keeps a key waiting for 3 s at most
    n = len(two.conns)
    until(lambda: len(two.conns) > n, 14)
    took = key_time(tv)
    check_seen('a key during a handshake that hangs: at most 3 s', took < 3.1, took)
    print(f'       (the key took {took:.1f} s)')
    n = len(two.conns)
    slowest = 0
    for _ in range(12):
        slowest = max(slowest, key_time(tv))
        pump(0.35)
    check_seen('no handshake within 5 s after a key', len(two.conns) == n and slowest < 0.1, (len(two.conns) - n, slowest))
    # and one that answers each time, but slowly: the 3 s are for all of it
    two.hang, two.late, two.sysinfo, two.tvrc = False, 1.2, 'none', 'none'
    pump(4.0)
    n = len(two.conns)
    until(lambda: len(two.conns) > n, 14)
    took = key_time(tv, timeout=8.0)
    check_seen('a key during a handshake that is too slow: at most 3 s', 2.0 < took < 3.1, took)
    print(f'       (the key took {took:.1f} s)')
    two.late, two.sysinfo, two.tvrc = 0.0, 'big', 'ok'
    pump(5.0)
    command(two, 'PowerOn', WAKE)
    reported('it answers again', ON, 14.0, id=2)
    # as slow as it may be
    pump(4.2)
    two.late = 0.5
    two.sysinfo = two.tvrc = 'none'
    two.close_all()
    n = two.sessions
    check('a slow handshake is still in time', until(lambda: two.sessions > n and len(two.setup[-1]) >= 3, 14))
    finish()


def leaks():
    tv = new_tv()
    start(of(tv))
    reported('at the start', ON, 2.0)
    pid = hub.proc.pid

    def memory():
        with open(f'/proc/{pid}/status') as f:
            return int(re.search(r'VmRSS:\s*(\d+)', f.read()).group(1))

    def files():
        return len(os.listdir(f'/proc/{pid}/fd'))
    base = files()
    kb = 0
    cycles = int(os.environ.get('CYCLES', '300'))
    for i in range(cycles):
        n = tv.sessions
        tv.close_all()
        tv.conns.clear()
        end = time.monotonic() + 10
        while (tv.sessions == n or not tv.conns or len(tv.setup[-1]) < 3) and time.monotonic() < end:
            time.sleep(0.001)
            note(hub.read(0.0005))
        if i == 99:
            pump(0.2)
            kb = memory()
    pump(3.0)
    check_seen(f'{cycles} losses and connections', tv.sessions >= cycles + 1, tv.sessions)
    check_seen('as many open files as before', files() == base, (files(), base))
    check_seen('no memory more than after the first 100', memory() <= kb, (memory(), kb))
    check('and the state is right', shown() == ON)
    tv.set_state(1)
    reported('it still follows', OFF, 2.5)
    finish()


def missed():
    """With the real waits and limits, as only these show whether a new state comes before "unknown" does: one Apple TV
    does not answer _sessionStart once, another one twice, and a third one goes to sleep while it is not connected"""
    one, two, three = new_tv(), new_tv(2), new_tv(3)
    two.attention_state = 1
    start(of(one), of(two), of(three))
    check('at the start', until(lambda: shown(1) == ON and shown(2) == OFF and shown(3) == ON, 5))
    pump(1.5)
    left = {id(one): 1, id(two): 2, id(three): 1}
    seen = {k: [] for k in left}
    for tv in (one, two, three):
        def fault(cmd, content, k=id(tv)):
            if cmd != '_sessionStart':
                return None
            seen[k].append(time.monotonic() - t0)
            left[k] -= 1
            return 'none' if left[k] >= 0 else None
        tv.fault = fault
    t0 = time.monotonic()
    for tv in (one, two, three):
        tv.close_all()
    three.set_state(1, tell=False)
    pump(57)
    a, b = seen[id(one)], seen[id(two)]
    check_seen('one missed answer: a session after about 17.5 s', len(a) == 2 and 4.9 < a[0] < 10.8 and 17.3 < a[1] < 24, a)
    check_seen('two missed answers: a session after about 50 s', len(b) == 3 and b[2] > 49.5, b)
    states = [[(round(t - t0, 1), r.get(i)) for t, r in reports if t > t0] for i in '123']
    check_seen('one missed answer: on all the time', states[0] and all(s == ON for _, s in states[0]), states[0])
    check_seen('went to sleep meanwhile: on, and off once there is a session', [s for i, (_, s) in enumerate(states[2]) if not i or s != states[2][i - 1][1]] in ([ON, OFF], [OFF]) and states[2][-1][1] == OFF
               and all(t > 17 for t, s in states[2] if s == OFF), states[2])
    unknown = [t for t, s in states[1] if s != OFF]
    check_seen('two missed answers: unknown from 30 s until the session, and never on', unknown and 29.8 < unknown[0] < 32.5 and unknown[-1] < 53.5 and shown(2) == OFF
               and not any(s == ON for _, s in states[1]), states[1])
    check_seen('each missed answer is in the log, and that nothing was lost on the way',
               logged(r'no session with .*: _sessionStart failed after 25\d\d ms, it confirmed every byte') == 4, logged('no session with'))
    finish()


def mute():
    """With the real times: an Apple TV that wakes up misses TVRCSessionStart, so it says nothing about its power"""
    none, late, refuses, deaf = four = [new_tv(n) for n in (1, 2, 3, 4)]
    for tv in four:
        tv.attention_state = 1
        tv.show_delay = 0.5
    start(*[of(tv) for tv in four])
    check('at the start', until(lambda: all(shown(n) == OFF for n in (1, 2, 3, 4)), 6))
    pump(GAP)

    def wakes(tv, how, name):
        """The connection is lost while it sleeps, and PowerOn makes a new one, which it answers in this way"""
        tv.tvrc = how
        n, setups = tv.sessions, len(tv.setup)
        tv.close_all()
        pump(0.2)
        t0 = time.monotonic()
        command(tv, 'PowerOn', WAKE)
        until(lambda: len(tv.setup) > setups and len(tv.setup[setups]) >= 3, 5)
        pump(0.5)
        tv.tvrc = 'ok'
        id = tv.host[-1]
        until(lambda: shown(id) == ON, 15)
        took = time.monotonic() - t0
        check_seen(f'{name}: on within 10 s after PowerOn', shown(id) == ON and took < 10, (shown(id), took))
        check_seen(f'{name}: not unknown before it', [x for x in since(t0, id) if x != OFF] == [ON], since(t0, id))
        check_seen(f'{name}: connections', tv.sessions - n == (2 if how == 'deaf' else 1), tv.sessions - n)
        print(f'       (it took {took:.1f} s)')
        pump(GAP)

    wakes(none, 'none', 'no answer')
    wakes(late, 'late', 'a late answer')
    wakes(refuses, 'error', 'a refusal')
    wakes(deaf, 'deaf', 'silent for the whole connection')
    pump(GAP + 0.1)
    n = [tv.sessions for tv in four]
    for tv in four:
        tv.set_state(1)
    check('all follow their own remote', until(lambda: all(shown(i) == OFF for i in (1, 2, 3, 4)), 3))
    # no result of a command, and no answer: the connection went silent later on
    none.show_delay, none.forget = None, True
    command(none, 'PowerOn', WAKE)
    reported('silent after a command', UNKNOWN, HOLD + 3.5, least=HOLD)
    reported('silent after a command: asked again', ON, 5.0)
    pump(GAP + 0.1)
    none.set_state(1)
    reported('and it is followed again', OFF, 2.5)
    check('and no new connection for it', [tv.sessions for tv in four] == n)
    check_seen('it is in the log', logged('did not answer TVRCSessionStart') == 3 and logged('declined TVRCSessionStart') == 1 and logged('still no power state') == 1
               and logged('gives its power state again') >= 4, [logged(x) for x in ('did not answer TVRC', 'declined TVRC', 'still no power', 'state again')])
    finish()


def silent():
    """An Apple TV that never says anything about its power: its keys work, and the attempts get less"""
    tv, two = new_tv(), new_tv(2)
    tv.tvrc = 'none'
    two.attention_state = None
    start(of(tv), of(two))
    check_seen('nothing known', until(lambda: reports and shown() and shown()[0] == 'unknown' and shown(2) == UNKNOWN, 5), (shown(), shown(2)))
    slowest = 0
    end = time.monotonic() + 3
    n = tv.sessions
    while time.monotonic() < end:
        slowest = max(slowest, key_time(tv))
        pump(0.3)
    check_seen('while keys come in: no new connection, and they are fast', tv.sessions == n and slowest < 0.1, (tv.sessions - n, slowest))
    command(tv, 'Up', 1, action='press')
    for _ in range(25):
        pump(0.25)
        command(tv, 'Up', action='repeat')
    check('nor while a key is held', tv.sessions == n)
    command(tv, 'Up', action='release')
    pump(24)
    # after 0.6, 1.5 and 6 s; the next one only after 30 s
    check_seen('then new connections, but few', tv.sessions > n and tv.sessions <= 4, (tv.sessions, n))
    check_seen('an answer with nothing known: no new connection', two.sessions == 1 and shown(2) == UNKNOWN, (two.sessions, shown(2)))
    check_seen('asked again a few times only', asked(two) < 25, asked(two))
    check('one line in the log about it, for each', logged('asking again') == 2)
    tv.tvrc = 'ok'
    two.set_state(3)
    reported('an event tells', ON, 2.5, id=2)
    reported('it answers after all', ON, 32.0)
    finish()


def numbers():
    """Each kind of request gets the number in PART once, each with an Apple TV of its own. A session begins with
    five: _systemInfo, _sessionStart, TVRCSessionStart, FetchAttentionState and _interest; a key takes two."""
    at = int(PART[7:])
    # what it is about: the message, taps, reconnections, taps
    numbers_of({'handshake': ('_sessionStart', 0, 2, 0), 'introduction': ('_systemInfo', 3, 1, 0),
                'remote session': ('TVRCSessionStart', 2, 1, 0), 'key release': ('_hidC', 0, 1, 1)}, at)
    numbers_of({'key press': ('_hidC', 0, 0, 4), 'connection check': ('FetchAttentionState', 0, 0, 3),
                'answer in an unsigned size': ('_hidC', 0, 0, 4), 'state question': ('FetchAttentionState', 0, 0, 0)}, at)


def numbers_of(plan, at):
    last = (1 << 31) - 1       # 1 comes after it
    turn = at > last
    # the simulated Apple TV reads a number that was sent in too small a size as negative
    same = {1} if turn else {at} | {at - (1 << n) for n in (8, 16) if 1 << n - 1 <= at < 1 << n}
    some = {kind: new_tv(len(tvs) + 1) for kind in plan}
    for kind, tv in some.items():
        tv.attention_state, tv.stale, tv.unsigned = 1, True, 'unsigned' in kind
    start(*(of(tv) for tv in some.values()))
    check('at the start: all are off', until(lambda: all(shown(tv.host[-1]) == OFF for tv in some.values())))
    t0 = time.monotonic()

    def tap(which):
        for i in range(4 if which else 1):
            count = {kind: drain(some[kind]) for kind in plan if (plan[kind][which] > i if which else kind == 'state question')}
            for kind in count:
                command(some[kind], 'Select', SELECT)
            t = time.monotonic()
            check_seen(f'key {i + 1} arrives at once: {", ".join(count) or "none here"}', until(lambda: all(drain(some[k]) == n + 1 for k, n in count.items()), 1.0),
                       round(time.monotonic() - t, 2))
            pump(0.2)

    tap(1)
    for i in range(2):
        old = {kind: some[kind].sessions for kind in plan if plan[kind][2] > i}
        pump(1.2 if old else 0)  # a session that worked for STEADY_MS: the next attempt comes soon
        for kind in old:
            some[kind].close_all()
        until(lambda: all(some[kind].sessions > n and some[kind].numbers[-1][1] == '_interest' for kind, n in old.items()), 9.0)  # one after the other
        check_seen(f'reconnection {i + 1} works at the first attempt: {", ".join(old) or "none here"}',
                   all(some[kind].sessions == n + 1 and some[kind].numbers[-1][1] == '_interest' for kind, n in old.items()), {kind: some[kind].sessions - n for kind, n in old.items()})
        pump(0.3)
    tap(3)
    pump(6.0 + 1.0)            # QUIET_MS and more: the check of a quiet connection
    if (tv := some.get('state question')):  # that check took one number, a key two, and the next session asks with its fourth
        tap(None)
        n = tv.sessions
        pump(1.2)
        tv.close_all()
        tv.set_state(3, tell=False)
        reported('state question: the answer after a reconnection counts', ON, 4.0, id=tv.host[-1])
        check_seen('state question: at the first attempt', tv.sessions == n + 1, tv.sessions - n)
    for kind, tv in some.items():
        want, _, again, _ = plan[kind]
        hit = [cmd for _, cmd, x in tv.numbers if x in same]
        check_seen(f'{kind}: number {at} was that of {want}, once', hit == [want], (hit, tv.numbers))
        xs = [x for _, _, x in tv.numbers]
        check_seen(f'{kind}: the numbers go on, also in the next session', all(b == (1 if a == last else a + 1) for a, b in zip(xs, xs[1:])), xs)
        check_seen(f'{kind}: no other connection than planned', len(tv.conns) == 1 + again + (kind == 'state question'), len(tv.conns))
        check_seen(f'{kind}: off all the time', all(s == OFF for s in since(t0, tv.host[-1])) or kind == 'state question', since(t0, tv.host[-1]))
    check_seen('no answer was missed, and no refusal of an older request was taken for one',
               not logged('no session with|did not answer|declined|not acknowledged|not reached'), logged('no session with|did not answer|declined|not acknowledged|not reached'))
    finish()


serve_list()
{'states': states, 'commands': commands, 'loss': loss, 'waits': waits, 'dead': dead, 'many': many, 'slow': slow, 'missed': missed, 'mute': mute, 'silent': silent, 'numbers': numbers, 'leaks': leaks}[PART.rstrip('0123456789')]()

if failures:
    print(f'FAILED ({len(failures)}): {failures}')
    sys.exit(1)
print(f'[+] All apple-tv power checks passed ({PART})')
