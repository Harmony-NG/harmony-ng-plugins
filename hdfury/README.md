# HDFury VRRooM

Control your **HDFury VRRooM** from a Harmony-NG Hub. Input switching, EDID, HDCP, eARC, CEC, HDR and front display settings, with the selected input, video signal and audio mode reported back to the Hub - all over the local network. The plugin talks to the VRRooM's text control port (**TCP 2222**). No IR emitter required.

The same VRRooM control as the [Unfolded Circle integration](https://github.com/mase1981/uc-intg-hdfury), as a native Harmony-NG plugin.

## Supported Devices

The **HDFury VRRooM**, reachable from the Hub over the network on TCP port 2222.

On a real VRRooM only the read-only queries, the front display (OLED) on and off, and one input switch to HDMI 1 and back to HDMI 0 were sent, each restored. Every other command was tested against a fake unit that answers as the protocol document says.

Other HDFury models (VERTEX2, VERTEX, DIVA, Maestro, ARCANA2, Dr.HDMI 8K) are not supported by this plugin and have not been tested with it.

## Features

- **Inputs** - switch the VRRooM between its four HDMI inputs.
- **EDID and HDCP** - choose the EDID mode, the EDID audio setting and the HDCP mode.
- **eARC** - choose how eARC and ARC are handled.
- **Picture, control and display** - HDR custom, HDR disable, CEC, auto switching and the front display (OLED), each on and off.
- **Hotplug and reboot** - trigger a hotplug or restart the unit from the Hub.
- **Live state** - the selected input, the video signal and the audio mode are read from the unit and reported to the Hub, also when they change outside the Hub.
- **Gentle on the unit** - one connection per unit and one request at a time, with a quiet gap between requests.
- **Wire trace** - optional log of what was sent and received, for problem reports.
- **Up to 8 units** per Hub whose State source is Plugin.

### Not supported

- Power on and off: the plugin has no power commands for the VRRooM. The Hub shows the unit as on while it answers.
- Firmware version, output and display details and eARC status in the Hub (Harmony-NG has no sensor state).
- Drop-down selectors for input, EDID, HDCP or eARC: no released Harmony-NG version has them for plugin devices (4.1.3 is the latest), so every choice is its own command.
- Other HDFury models.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

Control is **fully local** over the network. The Hub's device list gives the plugin each unit's address, settings and input list; the plugin reads the unit's state about every 20 seconds and reports it to the Hub.

- The VRRooM is controlled with short text commands over one TCP connection. The next request goes out only after the reply, or its time limit, and a short quiet gap.
- **Check** only reads. When it fails, the message says what the plugin saw, for example that it could not connect.
- A command the unit refuses is answered as refused. It is sent once and not repeated.
- A command the unit does not answer counts as done after a short wait; the next state read shows what happened.
- A unit that stops answering is shown as unavailable and asked less often. It comes back by itself.
- The input is matched to the commands in the device's input list.

## Requirements

- Harmony-NG 4.1.0 or later.
- An HDFury VRRooM on the network, reachable from the Hub on TCP port 2222.
- A **static IP** or DHCP reservation for the unit (strongly recommended).

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **HDFury**.
2. Add a device with the plugin **HDFury** (device type `hdfury`).

## Configuration

| Field | Meaning |
|-------|---------|
| **IP Address or Host Name** | The unit's address or host name. |
| **Port** | `0` uses the default (2222). |
| **Wire trace** | `1` keeps the last lines sent and received; the command `TraceDump` writes them to the plugin log. |

The **Check** button next to the address asks the unit for an answer; it only reads, nothing is changed on the unit.

To see the unit's state in the Hub, open the device's settings and set **State source** to **Plugin**. Add the input commands you need (`InputHdmi0` to `InputHdmi3`) to the device's input list; the plugin matches the unit's input to those commands.

## Commands

| Command | Notes |
|---------|-------|
| `InputHdmi0`, `InputHdmi1`, `InputHdmi2`, `InputHdmi3` | Select HDMI input 0 to 3 (`set inseltx0 0` to `set inseltx0 3`). |
| `EDIDModeAutomix`, `EDIDModeCustom`, `EDIDModeFixed`, `EDIDModeCopytx0`, `EDIDModeCopytx1` | EDID mode (`set edidmode automix`, `custom`, `fixed`, `copytx0`, `copytx1`). |
| `EDIDAudioStereo`, `EDIDAudio51`, `EDIDAudioFull`, `EDIDAudioAudioout`, `EDIDAudioEarcout` | EDID audio (`set edidaudio stereo`, `51`, `full`, `audioout`, `earcout`). |
| `HDCPAuto`, `HDCP14` | HDCP mode (`set hdcp auto`, `1.4`). |
| `EARCForceAutoearc`, `EARCForceManualearc`, `EARCForceHdmi`, `EARCForceAutoarc`, `EARCForceManualarc` | eARC mode (`set earcforce autoearc`, `manualearc`, `hdmi`, `autoarc`, `manualarc`). |
| `HdrcustomOn`, `HdrcustomOff` | HDR custom (`set hdrcustom on`, `off`). |
| `HdrdisableOn`, `HdrdisableOff` | HDR disable (`set hdrdisable on`, `off`). |
| `CecOn`, `CecOff` | CEC (`set cec on`, `off`). |
| `AutoswOn`, `AutoswOff` | Auto switching (`set autosw on`, `off`). |
| `OledOn`, `OledOff` | Front display (`set oled on`, `off`). |
| `Hotplug` | Trigger a hotplug (`hotplug`). |
| `RebootDevice` | Restart the unit (`reboot`). |
| `TraceDump` | Write the wire trace to the plugin log (needs **Wire trace** = `1`). |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| Check says "No answer from the device: not connected" | Check the address and port, and that a VLAN or firewall does not block TCP 2222. |
| Check says "No answer from the device: connected" | The unit accepted the connection and did not answer. Close other programs that control it, then try again, or restart the unit. |
| No state, or the unit shows as unavailable | Press **Check**, and make sure **State source** is set to **Plugin**. |
| Input is not shown in the Hub | The input must be in the device's input list, with its command (for example `InputHdmi1`). |
| A command is answered as refused by the device | The unit did not accept it. |

## Sources

- The commands come from HDFury's [VRRooM command reference](https://www.hdfury.com/docs/HDfuryVRRoom.pdf).
- The command names follow my [Unfolded Circle integration](https://github.com/mase1981/uc-intg-hdfury).

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by HDFury, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the HDFury products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Developer**: Meir Miyara
- **Protocol**: HDFury VRRooM text control protocol.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-hdfury/issues)
- **Developer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)

---

**Made with care for the Harmony-NG community**

**Thank You**: Meir Miyara
