#!/usr/bin/env python3
"""Host test of jblav: a fake MA receiver that answers as the JBL IP control protocol and the simulator of uc-intg-jblav
describe. tests/run.sh builds the plugin and runs this with whole and split frames."""
import sys
import time

from fake_device import Bench, check

START = {0x00: 1, 0x05: 2, 0x06: 40, 0x07: 0, 0x08: 6, 0x0B: 6, 0x0C: 6, 0x0F: 0, 0x50: 2}
unit = dict(START)


def split(data):
    n = data[2] + 4 if len(data) > 2 else 0
    return n if n and len(data) >= n else 0


def frame_of(cmd, *data, status=0):
    return ' '.join('%02X' % b for b in (2, 0x23, cmd, status, len(data)) + data + (0x0D,))


def answer(line):
    b = bytes.fromhex(line)
    cmd, data = b[1], b[3:-1]
    if cmd in (0x52, 0x53):
        return None
    if cmd == 0x09:
        return frame_of(cmd, status=0xC3)  # an MA510 has no party mode
    if cmd == 0x04:
        return frame_of(cmd)
    if data != b'\xf0':
        unit[cmd] = data[0]
    return frame_of(cmd, unit[cmd]) if cmd in unit else frame_of(cmd, data[0])


POLLS = ['23 %02X 01 F0 0D' % i for i in (0x50, 0x00, 0x06, 0x07, 0x05, 0x08, 0x0B, 0x0C, 0x0F)]
bench = Bench(sys.argv, answer, polls=POLLS, split=split)
bench.rules('Menu')
unit.clear()
unit.update(START)
bench.start()
bench.state(power='on', volume=0.4, muted=False, input='InputHdmi1', soundMode='Native')
time.sleep(1.5)

bench.command('VolumeUp', '23 06 01 29 0D')
bench.state(volume=0.41)
bench.command('VolumeDown', '23 06 01 28 0D')
bench.refused('SetVolume', value=50)
bench.command('MuteToggle', '23 07 01 01 0D')
bench.state(muted=True)
bench.command('MuteToggle', '23 07 01 00 0D')
bench.command('InputBluetooth', '23 05 01 0D 0D')  # the data byte is the end byte
bench.state(input='InputBluetooth')
bench.command('PowerToggle', '23 00 01 00 0D')
bench.state(power='off')
bench.command('PowerToggle', '23 00 01 01 0D')
bench.state(power='on')
time.sleep(1.5)
bench.command('TrebleUp', '23 0B 01 07 0D')
bench.command('TrebleDown', '23 0B 01 06 0D')
bench.command('BassDown', '23 0C 01 05 0D')
bench.command('BassUp', '23 0C 01 06 0D')
bench.command('DolbyAudioModeToggle', '23 0F 01 01 0D')
bench.command('SurroundStereo21', '23 08 01 04 0D')
bench.state(soundMode='Stereo 2.1')
bench.commands(skip=('Menu', 'Reboot', 'FactoryReset', 'PartyModeOn', 'PartyModeOff', 'PowerOff', 'PowerToggle', 'MuteToggle', 'DolbyAudioModeToggle'))
bench.command('Reboot', '23 52 02 AA AA 0D')  # no answer: taken as done
bench.command('FactoryReset', '23 53 02 AA AA 0D')
bench.failed('PartyModeOn', '23 09 01 01 0D', 'refused')
unit[0x06] = 60  # turned at the unit, which says so
bench.push(frame_of(0x06, 60))
bench.state(volume=0.6)
# the limits of the unit: volume 99, treble and bass 12
for cmd, value in ((0x06, 98), (0x0B, 11), (0x0C, 11)):
    unit[cmd] = value
    bench.push(frame_of(cmd, value))
time.sleep(0.5)
bench.command('VolumeUp', '23 06 01 63 0D')
bench.command('VolumeUp', '23 06 01 63 0D')
for name, cmd in (('TrebleUp', 0x0B), ('BassUp', 0x0C)):
    bench.command(name, '23 %02X 01 0C 0D' % cmd)
    bench.command(name, '23 %02X 01 0C 0D' % cmd)
while bench.next_line(0.05) is not None:
    pass
check('a whole poll round sends nothing but its questions', bench.next_line(1.5) is None)
unit[0x00] = 0  # switched off at the unit, which says so
bench.push(frame_of(0x00, 0))
bench.state(power='off')
bench.done()
