#!/usr/bin/env python3
"""The state never holds what the wire was not sent: limits with a unit that does not echo, and a tone level outside 0..12."""
import sys
import time

from fake_device import Bench

unit = {0x00: 1, 0x05: 2, 0x06: 98, 0x07: 0, 0x08: 6, 0x0B: 11, 0x0C: 11, 0x0F: 0, 0x50: 2}
silent = set()


def split(data):
    n = data[2] + 4 if len(data) > 2 else 0
    return n if n and len(data) >= n else 0


def frame_of(cmd, value):
    return ' '.join('%02X' % b for b in (2, 0x23, cmd, 0, 1, value, 0x0D))


def answer(line):
    b = bytes.fromhex(line)
    cmd, data = b[1], b[3:-1]
    if cmd in silent:
        return None
    if data != b'\xf0':
        unit[cmd] = data[0]
    return frame_of(cmd, unit[cmd])


POLLS = ['23 %02X 01 F0 0D' % i for i in (0x50, 0x00, 0x06, 0x07, 0x05, 0x08, 0x0B, 0x0C, 0x0F)]
bench = Bench(sys.argv, answer, polls=POLLS, split=split)
bench.start()
time.sleep(1.5)
for up, down, cmd, top in (('VolumeUp', 'VolumeDown', 0x06, 99), ('TrebleUp', 'TrebleDown', 0x0B, 12), ('BassUp', 'BassDown', 0x0C, 12)):
    bench.command(up, '23 %02X 01 %02X 0D' % (cmd, top))
    time.sleep(1.0)
    silent.add(cmd)
    bench.command(up, '23 %02X 01 %02X 0D' % (cmd, top))
    bench.command(down, '23 %02X 01 %02X 0D' % (cmd, top - 1))
    silent.discard(cmd)
    time.sleep(1.5)

for cmd, up, down, name in ((0x0B, 'TrebleUp', 'TrebleDown', 'treble'), (0x0C, 'BassUp', 'BassDown', 'bass')):
    unit[cmd] = 0xFA  # outside 0..12: not a level this plugin knows
    bench.push(frame_of(cmd, 0xFA))
    time.sleep(0.5)
    bench.refused(up, 'not known')
    unit[cmd] = 6
    bench.push(frame_of(cmd, 6))
    time.sleep(0.5)
    bench.command(down, '23 %02X 01 05 0D' % cmd)
bench.done()
