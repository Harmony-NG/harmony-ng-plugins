#!/usr/bin/env python3
"""Host test of madvr: a fake Envy that answers as "Envy IP Control" 1.1.3 and uc-intg-madvr describe it.
tests/run.sh builds the plugin and runs this with whole replies and split into single bytes."""
import sys

from fake_device import Bench, check

MAC = '00-00-5E-00-53-01'
SIGNAL = 'IncomingSignalInfo 3840x2160 23.976p 2D 422 10bit HDR10 2020 TV 16:9'
rejected = set()
DATA = {'GetIncomingSignalInfo': SIGNAL, 'GetMacAddress': 'MacAddress ' + MAC, 'GetAspectRatio': 'AspectRatio 3840:1600 2.400 240 "Panavision"',
        'GetMaskingRatio': 'MaskingRatio 3840:1700 2.259 220', 'GetTemperatures': 'Temperatures 74 67 41 45'}


def answer(line):
    if line in rejected:
        return 'ERROR "not available right now"'
    if line in DATA:
        return ['OK', DATA[line]]
    if line.startswith('KeyPress') or line.startswith('SetAspectRatioMode'):
        return ['OK', line]  # the change is announced to every client, the sender too
    return 'OK'


bench = Bench(sys.argv, answer, polls=['Heartbeat', 'GetIncomingSignalInfo', 'GetMacAddress'], greeting='WELCOME to Envy v1.0.1.0')
bench.rules('DirectionUp')
bench.start()
bench.state(power='on', title='3840x2160 23.976p 2D 422')
bench.commands(skip=('PowerOn', 'PowerOff', 'PowerToggle', 'Standby', 'FullPowerOff', 'Restart', 'ReloadSoftware', 'GetSignalInfo', 'GetMacAddress'))
for name in ('Restart', 'ReloadSoftware', 'Standby', 'FullPowerOff'):
    wire = 'PowerOff' if name == 'FullPowerOff' else name
    bench.command(name, wire)
rejected.add('Hotplug')
bench.failed('Hotplug', 'Hotplug', 'refused')
rejected.clear()

bench.push('NoSignal')
bench.state(power='on', title='No Signal')
bench.command('PowerOff', 'Standby')
bench.command('PowerToggle', 'Standby')

# the Envy announces standby while the connection is still up: only a magic packet wakes it
del DATA['GetIncomingSignalInfo']  # no signal report from an Envy on its way down
bench.push('Standby')
bench.state(power='off', title=None)
def packet(timeout):
    bench.wol.settimeout(timeout)
    try:
        return bench.wol.recv(200)
    except OSError:
        return None


bench.command('PowerOn')
bench.woken(MAC)
while packet(1):
    pass
bench.command('PowerToggle')
bench.woken(MAC)
bench.command('PowerOff')
check('PowerOff in standby sends no command to the Envy', bench.next_line(0.7) is None)
while packet(1):  # a wake is sent more than once
    pass
bench.command('DirectionUp', 'KeyPress UP')  # every other key is still sent
check('another key pressed in standby does not wake the Envy', packet(1) is None)
bench.state(power='off')
bench.push('NoSignal')
bench.state(power='on', title='No Signal')
bench.push('Standby')
bench.state(power='off')
bench.off()
bench.on()
bench.state(power='on')  # the greeting of a new connection
bench.push('Standby')
bench.state(power='off')

# standby closes the port: the Hub sees it off, and PowerOn wakes it with the address it reported earlier
DATA['GetIncomingSignalInfo'] = SIGNAL
bench.off()
bench.state(available=True, power='off')
reply = bench._ask('PowerOn')
check('PowerOn to an Envy in standby is answered ok', bool(reply) and reply['ok'])
bench.woken(MAC)
bench.on()
bench.done()
