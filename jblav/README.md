# JBL MA AV Receivers

Control JBL MA series receivers from a Harmony-NG Hub over the local network, with power, input, volume, mute and surround mode reported back. No IR emitter.

> **Not tested on a real device.** I do not own this receiver. The plugin was tested only against a fake device that answers as the sources below describe. If you own one, please try it and tell me what works and what does not in a [GitHub issue](https://github.com/mase1981/hng-intg-jblav/issues).

For the Unfolded Circle Remote there is the [Unfolded Circle integration](https://github.com/mase1981/uc-intg-jblav).

## Supported Devices

JBL MA510, MA710, MA7100HP and MA9100HP (JBL IP control protocol 1.7). HDMI 5 and 6, Phono, party mode, DRC, Dolby Surround and DTS Neural:X are for the MA710 and up; Dolby Pro Logic II for the MA510.

## Features

- **Power** - on, off, toggle.
- **Volume** - up, down, mute on, off and toggle.
- **Inputs** - TV (ARC), HDMI 1 to 6, coax, optical, analog 1 and 2, phono, Bluetooth, network.
- **Surround modes** - Dolby Surround, DTS Neural:X, stereo 2.0 and 2.1, all stereo, native, Dolby Pro Logic II.
- **Menu keys** - directions, select, menu, back, display dim.
- **Settings** - treble and bass in 1 dB steps, room EQ, dialog enhancement, Dolby audio mode, party mode, DRC, reboot and factory reset.
- **Live state** - power, input, mute, volume, sound mode, read from the device and reported to the Hub.

### Not supported

- **Setting the volume to a chosen number** - Harmony-NG buttons cannot send a number, so there is no SetVolume command. Use volume up and down.
- Treble and bass levels and the model are not shown on the Hub: its state report has no place for them.
- A treble or bass level is stepped; it cannot be set to a number directly.
- A treble or bass level is read as 0 to 12 (6 is 0 dB), as in the Unfolded Circle integration. A unit that reports any other value, such as a negative number, is treated as not known: the tone keys answer with an error until it reports a level again.
- `FactoryReset` erases the receiver's settings. It is an optional command: do not put it on a remote button unless you mean it.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

Binary frames over TCP port 50000, one request at a time, polled every 10 seconds; in standby only the model and power are asked. The unit's own messages are read as they come.

## Requirements

- Harmony-NG 4.1.0 or later.
- The receiver reachable from the Hub on TCP port 50000, with IP control on.

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **JBL MA AV Receivers** from the Marketplace.
2. Add a device with the plugin **JBL MA AV Receivers** (device type `jblav`).

## Configuration

| Field | Meaning |
|-------|---------|
| **IP Address or Host Name** | The address of the receiver. |
| **Port** | `0` uses 50000. |
| **Wire trace** | `1` keeps the last lines sent and received; the command `TraceDump` writes them to the plugin log. |

The **Check** button next to the address asks the device for an answer; it only reads, nothing is changed on the device.

To see the device's state in the Hub, open the device's settings and set **State source** to **Plugin**.

## Commands

| Command | Sends |
|---|---|
| `PowerOn` | `23 00 01 01 0D` |
| `PowerOff` | `23 00 01 00 0D` |
| `PowerToggle` | `23 00 01 <on or off> 0D` |
| `VolumeUp` | `23 06 01 {volume+1} 0D` |
| `VolumeDown` | `23 06 01 {volume-1} 0D` |
| `MuteOn` | `23 07 01 01 0D` |
| `MuteOff` | `23 07 01 00 0D` |
| `MuteToggle` | `23 07 01 <not muted> 0D` |
| `InputTv` | `23 05 01 01 0D` |
| `InputHdmi1` | `23 05 01 02 0D` |
| `InputHdmi2` | `23 05 01 03 0D` |
| `InputHdmi3` | `23 05 01 04 0D` |
| `InputHdmi4` | `23 05 01 05 0D` |
| `InputHdmi5` | `23 05 01 06 0D` |
| `InputHdmi6` | `23 05 01 07 0D` |
| `InputCoax` | `23 05 01 08 0D` |
| `InputOptical` | `23 05 01 09 0D` |
| `InputAnalog1` | `23 05 01 0A 0D` |
| `InputAnalog2` | `23 05 01 0B 0D` |
| `InputPhono` | `23 05 01 0C 0D` |
| `InputBluetooth` | `23 05 01 0D 0D` |
| `InputNetwork` | `23 05 01 0E 0D` |
| `SurroundDolbySurround` | `23 08 01 01 0D` |
| `SurroundDtsNeuralX` | `23 08 01 02 0D` |
| `SurroundStereo20` | `23 08 01 03 0D` |
| `SurroundStereo21` | `23 08 01 04 0D` |
| `SurroundAllStereo` | `23 08 01 05 0D` |
| `SurroundNative` | `23 08 01 06 0D` |
| `SurroundDolbyProLogic2` | `23 08 01 07 0D` |
| `DirectionUp` | `23 04 03 01 0E 99 0D` |
| `DirectionDown` | `23 04 03 01 0E 59 0D` |
| `DirectionLeft` | `23 04 03 01 0E 83 0D` |
| `DirectionRight` | `23 04 03 01 0E 43 0D` |
| `Select` | `23 04 03 01 0E 21 0D` |
| `Menu` | `23 04 03 01 0E CA 0D` |
| `Back` | `23 04 03 01 0E A1 0D` |
| `DisplayDim` | `23 04 03 01 0E C9 0D` |
| `TrebleUp` | `23 0B 01 {treble+1} 0D` |
| `TrebleDown` | `23 0B 01 {treble-1} 0D` |
| `BassUp` | `23 0C 01 {bass+1} 0D` |
| `BassDown` | `23 0C 01 {bass-1} 0D` |
| `RoomEqOn` | `23 0D 01 01 0D` |
| `RoomEqOff` | `23 0D 01 00 0D` |
| `DialogEnhancedOn` | `23 0E 01 01 0D` |
| `DialogEnhancedOff` | `23 0E 01 00 0D` |
| `DolbyAudioModeOn` | `23 0F 01 01 0D` |
| `DolbyAudioModeOff` | `23 0F 01 00 0D` |
| `DolbyAudioModeToggle` | `23 0F 01 <not dolby> 0D` |
| `PartyModeOn` | `23 09 01 01 0D` |
| `PartyModeOff` | `23 09 01 00 0D` |
| `DrcOn` | `23 10 01 01 0D` |
| `DrcOff` | `23 10 01 00 0D` |
| `Reboot` | `23 52 02 AA AA 0D` |
| `FactoryReset` | `23 53 02 AA AA 0D` |
| `TraceDump` | Writes the wire trace (setting Wire trace = 1) to the plugin log |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| No state, or the state shows unknown | Check the address, and that a VLAN or firewall does not block the device's port. |

## Sources

- JBL MA series IP control protocol, version 1.7 (published by JBL / Harman).
- [uc-intg-jblav](https://github.com/mase1981/uc-intg-jblav), my integration for the Unfolded Circle Remote.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by JBL, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the JBL products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Developer**: Meir Miyara
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-jblav/issues)
- **Developer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)

---

**Made with care for the Harmony-NG community**

**Thank You**: Meir Miyara
