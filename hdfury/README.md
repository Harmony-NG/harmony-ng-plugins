# HDFury Plugin for Harmony-NG

A Harmony-NG plugin for **HDFury**: commands and live state over the local network. No IR emitter required.

The same control as the [Unfolded Circle integration](https://github.com/mase1981/uc-intg-hdfury), as a native Harmony-NG plugin.

## Supported Devices

- HDFury VRRooM

Other models of the maker are not tested.

## Features

- 33 commands: `InputHdmi0`, `InputHdmi1`, `InputHdmi2`, `InputHdmi3`, `EDIDModeAutomix`, `EDIDModeCustom`, `EDIDModeFixed`, `EDIDModeCopytx0`, `EDIDModeCopytx1`, `HDCPAuto`, `HDCP14`, `HdrcustomOn` ...
- State reports: input, signal, sound mode

### Not supported

| Source feature | Why it is not here |
|---|---|
| setup field 'model' (vrroom, vertex2, vertex, diva, maestro, arcana2, dr8k) | one spec per model; this one is 'vrroom' |
| setup field 'use_webview' (checkbox) | UC-only option, no device meaning |
| remote UI pages (7) | Harmony-NG has no integration-defined UI pages (docs/PLUGINS.md, manifest fields) |
| sensor entities (11: firmware, video_tx0, sink_tx0, audio_tx0, video_tx1, sink_tx1, audio_tx1, video_rx1, operation_mode, earc_rx, sink_audio_tx0) | Harmony-NG has no sensor entity and no state field for these values (docs/API.md 13.4) |
| select entities (5: Input, EDIDMode, HDCP, EARCForce, EDIDAudio) | no released Harmony-NG has select controls (plugin_controls, from 4.2.0; --min-hub 4.2.0 adds them); every option is a command |
| web UI view entity | UC firmware feature, no Harmony equivalent |
| models: vertex2, vertex, diva, maestro, arcana2, dr8k | separate spec per model (uc2spec --model) |
| HTTP side channel on port 80: /cmd?{name}=, /ssi/infopage.ssi | one TCP line connection only; HTTP-only values (eARC status, sink audio caps) are dropped |

## Not tested

On a real VRRooM only the read-only queries, the front display (OLED) on and off, and one input switch to HDMI 1 and back to HDMI 0 were sent, each restored. Every other command was tested against a fake unit that answers as the protocol document says.

## Known limits

- One connection per device address and one request at a time, with a quiet gap between requests.

## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!

## How It Works

One TCP connection per device carries text lines (request mode). The device is polled for its state and every command is answered once.

## Sources

- vendor command reference (https://www.hdfury.com/docs/HDfuryVRRoom.pdf)

## Requirements

- Harmony-NG 4.1.0 or later.
- The device reachable on TCP port 2222.

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **HDFury** from the plugin list.
2. Add a device with the plugin **HDFury** (device type `hdfury`).

## Configuration

| Field | Meaning |
|-------|---------|
| **IP Address or Host Name** | The device's address or host name. |
| **Port** | `0` uses the default. |
| **Wire trace** | `1` keeps the last lines sent and received; the command `TraceDump` writes them to the plugin log. |

The **Check** button next to the address asks the device for an answer; it only reads, nothing is changed on the device.

To see the device's state in the Hub, open the device's settings and set **State source** to **Plugin**.

## Commands

| Command | Notes |
|---------|-------|
| `InputHdmi0` | `set inseltx0 0` (input) |
| `InputHdmi1` | `set inseltx0 1` (input) |
| `InputHdmi2` | `set inseltx0 2` (input) |
| `InputHdmi3` | `set inseltx0 3` (input) |
| `EDIDModeAutomix` | `set edidmode automix` |
| `EDIDModeCustom` | `set edidmode custom` |
| `EDIDModeFixed` | `set edidmode fixed` |
| `EDIDModeCopytx0` | `set edidmode copytx0` |
| `EDIDModeCopytx1` | `set edidmode copytx1` |
| `HDCPAuto` | `set hdcp auto` |
| `HDCP14` | `set hdcp 1.4` |
| `HdrcustomOn` | `set hdrcustom on` |
| `HdrcustomOff` | `set hdrcustom off` |
| `HdrdisableOn` | `set hdrdisable on` |
| `HdrdisableOff` | `set hdrdisable off` |
| `CecOn` | `set cec on` |
| `CecOff` | `set cec off` |
| `EARCForceAutoearc` | `set earcforce autoearc` |
| `EARCForceManualearc` | `set earcforce manualearc` |
| `EARCForceHdmi` | `set earcforce hdmi` |
| `EARCForceAutoarc` | `set earcforce autoarc` |
| `EARCForceManualarc` | `set earcforce manualarc` |
| `OledOn` | `set oled on` |
| `OledOff` | `set oled off` |
| `AutoswOn` | `set autosw on` |
| `AutoswOff` | `set autosw off` |
| `EDIDAudioStereo` | `set edidaudio stereo` |
| `EDIDAudio51` | `set edidaudio 51` |
| `EDIDAudioFull` | `set edidaudio full` |
| `EDIDAudioAudioout` | `set edidaudio audioout` |
| `EDIDAudioEarcout` | `set edidaudio earcout` |
| `Hotplug` | `hotplug` |
| `RebootDevice` | `reboot` |
| `TraceDump` | Writes the wire trace (setting Wire trace = 1) to the plugin log |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| No state, or the state shows unknown | Check the address, and that a VLAN or firewall does not block the device's port. |

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by HDFury, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the HDFury products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Developer**: Meir Miyara
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.
