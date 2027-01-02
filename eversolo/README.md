# Eversolo

Control your **Eversolo streamers** from a Harmony-NG Hub over the streamer's local HTTP API (port 9529), without the Eversolo app and without any cloud. Power on by Wake-on-LAN and power off, transport, volume keys that go on while held, mute, inputs, screen and navigation keys, with the device's state and the song of its own player reported back to the Hub. An independent, unofficial project.

## Supported Devices

Eversolo streamers of the DMP series that answer on port 9529. The plugin is written for the **DMP-A6**, **DMP-A8 Gen 2** and **DMP-A10**; other Eversolo models are untested. The plugin reads the list of inputs from the device, because the same input has another position on another model.

## Features

- **Power** - `PowerOn` by Wake-on-LAN (a broadcast and a packet to the device's own address) and `PowerOff`. The device takes 15 to 40 seconds to start.
- **Transport** - play, pause, play/pause, next and previous. `Play` and `Pause` read the device first and send nothing when it already plays or is paused.
- **Volume** - the device's own volume keys, which repeat while the key is held. A `max_volume` limit can stop `VolumeUp`. No command sets a volume value, so no wrong number can jump to full level.
- **Mute** - mute, unmute and toggle.
- **Inputs** - Internal, Bluetooth, USB, Optical, Coax and ARC, and on the larger models Optical 2, Coax 2, RCA, RCA 2 and XLR. `Input:<name>` switches to any input by its name on the device, also one you renamed, or by its tag.
- **Screen and navigation** - screen on and off, and arrows, Select, Back, Home, Menu and Info as optional commands.
- **Live state** - power, playing, volume, mute and input are read from the device and reported to the Hub.
- **Song** - title, artist, album and position of the device's own player, on a Hub that takes media fields (capability `device_state_media`, Harmony-NG 4.1.0 and later).
- **Up to 6 devices** per Hub whose state source is the plugin; the log names any more.

### Not supported

- Outputs: switching from a fixed to a variable output can change the level by a lot.
- Seeking and setting a volume.
- The song of anything but the device's own player, and cover art. While Roon or HQPlayer play through the device over the network, the device still names the last song of its own player, which is not the one you hear.
- Finding the device on the network: it is found by its address.
- Zidoo players have a similar API and are untested.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

- Every request is a connection of its own: the device answers without headers and closes the connection.
- The device answers HTTP 200 to a command it does not know, with the error in its JSON. The plugin reads that and reports a failure.
- After a mute or an input switch the plugin reads the device again, and sends the command once more when nothing changed. No other command is ever sent twice.
- A device that is off holds up the other keys for half a second at most, and a key to it within the next 3 seconds is answered `offline` at once.
- A device whose state source is the plugin is read every 4 seconds. An Eversolo that is off does not answer, the same as one without a network, so it is reported unavailable, not `off`. It is then read every 5 seconds for a minute and every 30 seconds after that.
- The device is idle for a second or two between tracks, so `idle` is reported after 3 seconds.
- An input chosen within a minute of `PowerOn` waits for the device to start, so an activity can hold `PowerOn` and an input without a delay between them. The last one chosen is used.

### State

| Field | Meaning |
|-------|---------|
| `power` | `on` while the device answers, unavailable when it does not |
| `playing` | `playing`, `paused` or `idle`; not known while an external input is selected |
| `volume`, `muted` | Volume in percent of the device's range, and mute |
| `app` | For the internal player what the device names as the source, otherwise the name of the input |
| `title`, `artist`, `album` | The song of the device's own player while it plays or is paused. Cut to 127 bytes; control characters become spaces |
| `elapsed`, `duration` | Seconds. A live station has no length, so both are `null` |

An older Hub gets the report without the song fields.

### Volume

- A volume that is locked on the device (a fixed output level) gets no volume key, and the reply says so.
- With `max_volume` below 100 the plugin reads the volume before every step up, also while the key is held. It sends nothing at or over the maximum, or when the volume is not known. The size of a step is the device's own setting, so the last step can end above the maximum by less than one step. The limit applies to this plugin's key only, not to the knob, the app or the infrared remote.

## Requirements

- Harmony-NG 4.0.0 or later. Song fields need 4.1.0 or later.
- An Eversolo streamer on the same network as the Hub, with a fixed address in your router (strongly recommended).
- For `PowerOn` across networks (the Hub and the Eversolo in different VLANs): the firewall must let the Hub send UDP port 9 to the device's address, besides TCP port 9529 for everything else. The router also needs a fixed ARP entry for the device, because it forgets the address of a device that is off.

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **Eversolo**.
2. Turn the Eversolo on. Then Device Studio -> Add Device -> **Eversolo Streamer**, enter its IP address and press **Check**: the Hub reads the device's name, firmware and inputs, and fills in the MAC address that `PowerOn` needs.
3. To see the device's state on the Hub (playing, volume, mute, input, song), set the device's state source to the plugin.

## Configuration

| Field | Default | What |
|-------|---------|------|
| **IP Address** (`host`) | | IP address or host name (looked up again every 5 minutes) |
| **MAC Address** (`mac`) | | The device's MAC address for `PowerOn`. **Check** fills it in. When it is empty, the plugin uses the one it learned the last time it read the device's state |
| **Maximum volume** (`max_volume`) | 100 | `VolumeUp` stops at this volume, in percent of the device's range (100: no limit) |
| **Port** (`port`) | 9529 | The port of the API |

## Commands

| Command | Action |
|---------|--------|
| `PowerOn` | Wake-on-LAN |
| `PowerOff` | Turns the device off |
| `VolumeUp`, `VolumeDown` | The device's own volume keys: on tap or press, then on every repeat while held |
| `MuteToggle`, `MuteOn`, `MuteOff` | Mute. `MuteToggle` reads the device first, then sets the other state |
| `PlayPause`, `Play`, `Pause`, `Next`, `Previous` | Transport. Between two tracks `Play` and `Pause` wait for the next one, 3 seconds at most, and are dropped if an external input is chosen meanwhile |
| `InputInternal`, `InputBluetooth`, `InputUsb`, `InputOptical`, `InputCoax`, `InputArc` | Switches the input |
| `InputOptical2`, `InputCoax2`, `InputRca`, `InputRca2`, `InputXlr` | Inputs of the larger models (optional commands) |
| `Input:<name>` | Any input by its name on the device, or by its tag: `Input:Turntable`, `Input:SPDIF1`. A tag goes before a name |
| `ScreenOn`, `ScreenOff` | The device's screen |
| `DirectionUp`, `DirectionDown`, `DirectionLeft`, `DirectionRight`, `Select`, `Back`, `Home`, `Menu`, `Info` | Navigation keys (optional commands). The arrows repeat while held |
| `Reboot` | Restarts the device (optional command) |

An input the device does not have is refused, and the reply says so.

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| The state shows unavailable | The Eversolo does not answer: it is off or the address is wrong. Check the address on the device under Settings -> Network |
| `PowerOn` does nothing | It needs the MAC address. Press **Check** with the device on, or enter it. Across VLANs see Requirements |
| A volume key is refused | The device's volume is locked (fixed output level) |
| The Hub shows no state | Set the device's state source to the plugin |
| An input is refused | The device has no such input. Use `Input:<name>` with the name shown on the device |

## Tested and not tested

The host tests run the plugin against a fake Eversolo (its HTTP API with the bare status line and the connection closed after each answer) and a fake Hub, with the answers of a DMP-A6 on firmware 1.6.40 and the input list of a DMP-A10. The fake device is not the device: it answers what the tests make it answer.

No real Eversolo was used to test this version. The code is the same as in 0.1.1; version 0.1.2 changes the maintainer details and the documentation only.

Not tested: any real Eversolo or firmware, Zidoo players, and a `PowerOn` across VLANs.

## Sources

- The device's HTTP API is the one the Eversolo app uses on port 9529. Eversolo publishes no specification that this plugin is based on; it is written from the answers of the devices named above.
- Wake-on-LAN: the magic packet (six bytes of `FF`, then the MAC address sixteen times) on UDP port 9.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by Eversolo, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the Eversolo products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Maintainer**: Meir Miyara
- **Device API**: the local HTTP API of Eversolo streamers.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **Repository**: [mase1981/hng-intg-eversolo](https://github.com/mase1981/hng-intg-eversolo)
- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-eversolo/issues)
- **Maintainer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)
