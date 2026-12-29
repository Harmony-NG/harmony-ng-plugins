# Sony BRAVIA Theatre (`sony-bravia-theatre`)

Control Sony BRAVIA Theatre soundbars and home theatre systems. Tested on the Sony BRAVIA Theatre Quad (HT-A9M2), with expected compatibility for HT-A9, BRAVIA Theatre Bar 8 and BRAVIA Theatre Bar 9. Uses local TCP control port 33336, with live state.

The plugin is developed in [pimw1/sony-bravia-theatre](https://github.com/pimw1/sony-bravia-theatre).

- [Supported hardware](#supported-hardware)
- [Commands](#commands)
- [Requirements](#requirements)
- [Set up the device](#set-up-the-device)
- [How it behaves](#how-it-behaves)
- [Limitations and security](#limitations-and-security)
- [Tests](#tests)
- [Acknowledgements](#acknowledgements)
- [Licence](#licence)

## Supported hardware

| Model | Status |
| --- | --- |
| BRAVIA Theatre Quad (HT-A9M2) | Tested on the real device |
| HT-A9 | Expected to work, not tested |
| BRAVIA Theatre Bar 8 (HT-A8000) | Expected to work, not tested |
| BRAVIA Theatre Bar 9 (HT-A9000) | Expected to work, not tested |

## Commands

A new device has all **Default** commands. **Optional** commands are not on it until you add them from the plugin's
catalogue, in the device's list of commands.

| Command | What it does | Availability |
| --- | --- | --- |
| `PowerOn`, `PowerOff` | Turns the system on or off | Default |
| `VolumeUp`, `VolumeDown` | Volume, one step; repeats while the key is held | Default |
| `Volume` | Sets the volume to a number from 0 to 100 | Default |
| `Mute` | Mutes the sound, or turns it back on when it is muted | Default |
| `InputTV` | Selects the TV (eARC) input | Default |
| `InputHDMI` | Selects the HDMI input | Default |
| `RearLevelUp`, `RearLevelDown` | Rear speaker level, one step, from -10 to 10; repeats while the key is held | Default |
| `BassUp`, `BassDown` | Bass level, one step, from -10 to 10 with a [subwoofer](#levels-and-settings); repeats while the key is held | Default |
| `VoiceEnhancerOn`, `VoiceEnhancerOff` | Voice enhancer on or off | Default |
| `SoundFieldOn`, `SoundFieldOff` | Sound field on or off | Default |
| `NightModeOn`, `NightModeOff` | Night mode on or off | Default |
| `HdmiCecOn`, `HdmiCecOff` | HDMI-CEC on or off | Optional |
| `AutoStandbyOn`, `AutoStandbyOff` | Auto standby on or off | Optional |

`Mute` is the only toggle: each press changes it once, also when the key is held. Sending the same On or Off command
twice gives the same result.

## Requirements

- Harmony-NG 4.1.0 or later.
- The Sony BRAVIA Theatre system should be on the same network as the Hub, best with a fixed IP address (a DHCP reservation in the router).
- **External control** turned on in Sony's BRAVIA Connect app: **Settings**, **Network settings**.

The plugin is based on local control.

## Set up the device

1. Add a device of the type **Sony BRAVIA Theatre** and enter its IP address or host name. Leave the port at 33336.
2. In the device's settings, set **Where its state comes from** to **Its plugin reports it**. Without this, Harmony-NG
   does not show the real power, volume, mute and input.
3. Under **Inputs**, add both inputs, with names of your choice: one with the command `InputTV`, one with `InputHDMI`.
4. For power, choose **Automatic**, leave **Keep powered on** off, and set the warm-up time to 1500 ms.

## How it behaves

The details below were measured on the Quad (HT-A9M2).

### Power, volume and input

- **Success means checked.** The system also acknowledges commands that it ignores, so a command succeeds only when a
  fresh read shows its result.
- **One at a time.** Commands are carried out in order. An input sent after `PowerOn` waits until the system has
  started, and then 1 second more, because the system often selects TV by itself during a start.
- **Retries.** `PowerOn` keeps trying for 15 seconds, `PowerOff` for 10 seconds and an input for 4.5 seconds, also over a
  new connection. The Hub waits 5 seconds for a reply; the reported state still shows a later result.
- **Refused `PowerOn`.** The system can refuse `PowerOn` while it is still turning off. The plugin then sends it again, up
  to 8 times in all and at least 1.5 seconds apart, each time only after a new read shows that the system is off. If it
  is still refused after about 12 seconds, the command fails and an input that waits for it is not sent. A `PowerOff`
  that comes in meanwhile ends the attempts, also when a later `PowerOn` got no answer. A `PowerOn` that the system
  acknowledged is still followed first, for up to 15 seconds, and then the `PowerOff` is carried out.
- **Standby.** Only `PowerOn` turns the system on. In standby, all commands but `PowerOn` and `PowerOff` fail with
  `device is in standby`.
- **Replaced commands.** A later input replaces a different one that is still waiting. `PowerOff` cancels waiting inputs,
  volume commands and settings.
- **Volume.** `Volume` sends its number once and reads the volume back. A number outside 0 to 100, or anything that is
  not a whole number, is refused and nothing is sent. Harmony-NG sends 0 when a command is used without a number, so
  always give one.
- **Live state.** Power, volume, mute and input are reported to Harmony-NG, also when they are changed with Sony's remote or
  app. The input is empty in standby, during a start, and for other sources such as Spotify, Bluetooth and AirPlay.

### Levels and settings

- **Steps only.** The rear and bass levels go up or down by one from their current value, which is read first. If it
  cannot be read, or keeps changing, nothing is sent and the step fails. At the end of the range, -10 or 10, a further
  step does nothing and succeeds.
- **Mute.** The current state is read first, and the opposite is sent once. If the state cannot be read, or keeps
  changing, nothing is sent and the command fails.
- **Never sent twice.** If the connection is lost during a step, `Volume` or `Mute`, it is not sent again. One that failed may
  therefore have been carried out: check before you send it again.
- **Lower priority.** Power, volume and input go first; a setting waits until none of them is left.
- **Read when needed.** Settings are read once after a start, and again when the system reports a change or a command
  changed them. They are not polled.
- **Subwoofer.** Without one, the bass level has only the values 0, 1 and 2, and a step outside them is expected to fail.
- **HDMI-CEC.** Turning it off may stop the TV from controlling the volume and power of the system.
- **Auto standby.** Sony's BRAVIA Connect app can keep showing the old setting after a change. Close the app fully and
  open it again to see the current one.

## Limitations and security

- State is sent to the Hub at most once every 1.1 seconds. After a long network outage it can take about a minute to
  connect again.
- At most 4 systems per Hub, and 8 waiting commands per system.
- The control port has no authentication or encryption: with External control on, any device on the network can control
  the system. Never open port 33336 to the internet.

## Tests

`test_fake_quad.py` runs on a Linux computer against a simulated Quad. It needs no Hub and no Sony device, and is part of
`scripts/run_host_tests.sh`. To run it alone, from the root of this repository:

```sh
mkdir -p build
gcc -Wall -Werror -Icommon sony-bravia-theatre/sony_bravia_theatre.c -o build/sony-bravia-theatre
python3 sony-bravia-theatre/test_fake_quad.py build/sony-bravia-theatre build/sony-bravia-theatre_e2e
```

Power, volume steps, mute, both inputs and all levels and settings in the table above were also tested on a real Sony BRAVIA Theatre Quad.

## Acknowledgements

Many thanks to [steamEngineer](https://github.com/steamEngineer), the author of
[bravia-quad-homeassistant](https://github.com/steamEngineer/bravia-quad-homeassistant). That project was an important
reference for the control protocol of the Sony BRAVIA Theatre Quad and for the implementation of this plugin. No code was
copied from it.

The JSON reader comes from [`onkyo-eiscp`](../onkyo-eiscp/) by rylos.

## Licence

MIT, see [LICENSE](../LICENSE). Plugin copyright (c) 2026 pimw1.
