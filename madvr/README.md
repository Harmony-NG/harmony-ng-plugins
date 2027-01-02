# madVR Envy

Control a madVR Envy video processor from a Harmony-NG Hub over the local network: power, Wake-on-LAN, menus, navigation, aspect ratio and picture toggles, with power and the incoming signal reported back. No account, no IR emitter.

> **Not tested on a real device.** The plugin was tested only against a fake device that answers as the sources below describe. If you own one, please try it and tell me what works and what does not in a [GitHub issue](https://github.com/mase1981/hng-intg-madvr/issues).

For the Unfolded Circle Remote there is the [Unfolded Circle integration](https://github.com/mase1981/uc-intg-madvr).

## Supported Devices

madVR Envy video processors with IP control (TCP port 44077).

## Features

- **Power** - on (Wake-on-LAN), off (standby), toggle, full power off, restart, reload software.
- **Menus and navigation** - info, settings, configuration, profiles and test pattern menus, close, arrows, OK, back and the six colour keys.
- **Aspect ratio** - Auto, Hold and the nine fixed ratios.
- **Picture** - tone map on, off and toggle; highlight, shadow and contrast recovery, 3DLUT, screen boundaries, histogram and debug OSD toggles.
- **Utility** - force 1080p60, HDMI hotplug, refresh license, and the information queries.
- **Live feedback** - power and the incoming signal (for example `3840x2160 23.976p 2D 422`, or `No Signal`), pushed by the Envy.

### Not supported

- **Temperatures, aspect ratio, masking ratio and outgoing signal** are not shown on the Hub: its state report has no place for them. The `Get...` commands only ask; nothing displays the answer.
- **Free-text commands** - a Hub button sends a fixed command, so a raw madVR command cannot be typed into a sequence.
- **Aspect ratio selector** - replaced by one command per ratio, and the chosen ratio is not shown.
- **Polling settings** - there is nothing to poll for the Hub besides the signal.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

One TCP connection carries text lines. The Envy answers each command with `OK` or `ERROR` and announces changes by itself; the plugin sends a heartbeat and asks for the signal every 20 seconds. The MAC address is read from the Envy while it is on and kept, so that `PowerOn` can wake it later. An Envy in standby closes its control port; the Hub then shows it as off.

## Requirements

- Harmony-NG 4.1.0 or later.
- The Envy reachable from the Hub on TCP port 44077.
- For `PowerOn` from standby: the Hub on the same network segment as the Envy (Wake-on-LAN broadcast).

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **madVR Envy** from the Marketplace.
2. Add a device with the plugin **madVR Envy** (device type `madvr`).

## Configuration

| Field | Meaning |
|-------|---------|
| **IP Address or Host Name** | The address of the Envy. |
| **Port** | `0` uses 44077. |
| **MAC address** | Leave empty: the plugin reads it from the Envy while it is on. Fill it in to wake an Envy that the plugin has never seen on. |
| **Wire trace** | `1` keeps the last lines sent and received; the command `TraceDump` writes them to the plugin log. |

The **Check** button next to the address asks the device for an answer.

To see the device's state in the Hub, open the device's settings and set **State source** to **Plugin**.

## Commands

| Command | Sends |
|---|---|
| `PowerOn` | `Heartbeat` |
| `PowerOff` | `Standby` |
| `PowerToggle` | `Standby` |
| `Standby` | `Standby` |
| `FullPowerOff` | `PowerOff` |
| `Restart` | `Restart` |
| `ReloadSoftware` | `ReloadSoftware` |
| `DirectionUp` | `KeyPress UP` |
| `DirectionDown` | `KeyPress DOWN` |
| `DirectionLeft` | `KeyPress LEFT` |
| `DirectionRight` | `KeyPress RIGHT` |
| `Select` | `KeyPress OK` |
| `Back` | `KeyPress BACK` |
| `MenuInfo` | `OpenMenu Info` |
| `MenuSettings` | `OpenMenu Settings` |
| `MenuConfiguration` | `OpenMenu Configuration` |
| `MenuProfiles` | `OpenMenu Profiles` |
| `MenuTestPatterns` | `OpenMenu TestPatterns` |
| `CloseMenu` | `CloseMenu` |
| `Red` | `KeyPress RED` |
| `Green` | `KeyPress GREEN` |
| `Blue` | `KeyPress BLUE` |
| `Yellow` | `KeyPress YELLOW` |
| `Magenta` | `KeyPress MAGENTA` |
| `Cyan` | `KeyPress CYAN` |
| `AspectAuto` | `SetAspectRatioMode Auto` |
| `AspectHold` | `SetAspectRatioMode Hold` |
| `Aspect4x3` | `SetAspectRatioMode 4:3` |
| `Aspect16x9` | `SetAspectRatioMode 16:9` |
| `Aspect185` | `SetAspectRatioMode 1.85:1` |
| `Aspect200` | `SetAspectRatioMode 2.00:1` |
| `Aspect220` | `SetAspectRatioMode 2.20:1` |
| `Aspect235` | `SetAspectRatioMode 2.35:1` |
| `Aspect240` | `SetAspectRatioMode 2.40:1` |
| `Aspect255` | `SetAspectRatioMode 2.55:1` |
| `Aspect276` | `SetAspectRatioMode 2.76:1` |
| `ToneMapToggle` | `Toggle ToneMap` |
| `ToneMapOn` | `ToneMapOn` |
| `ToneMapOff` | `ToneMapOff` |
| `HighlightRecoveryToggle` | `Toggle HighlightRecovery` |
| `ShadowRecoveryToggle` | `Toggle ShadowRecovery` |
| `ContrastRecoveryToggle` | `Toggle ContrastRecovery` |
| `Lut3dToggle` | `Toggle 3DLUT` |
| `ScreenBoundariesToggle` | `Toggle ScreenBoundaries` |
| `HistogramToggle` | `Toggle Histogram` |
| `DebugOsdToggle` | `Toggle DebugOSD` |
| `GetSignalInfo` | `GetIncomingSignalInfo` |
| `GetAspectRatio` | `GetAspectRatio` |
| `GetMaskingRatio` | `GetMaskingRatio` |
| `GetTemperatures` | `GetTemperatures` |
| `GetMacAddress` | `GetMacAddress` |
| `Force1080p60` | `Force1080p60Output` |
| `Hotplug` | `Hotplug` |
| `RefreshLicense` | `RefreshLicenseInfo` |
| `TraceDump` | Writes the wire trace (setting Wire trace = 1) to the plugin log |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| Check fails | The Envy must be on, not in standby. Check the address and that no firewall or VLAN blocks TCP 44077. |
| PowerOn does nothing | Turn the Envy on once with the plugin running so it learns the MAC address, or enter the MAC address in the settings. |

## Sources

- madVR Labs, [Envy IP Control](http://madvrenvy.com/wp-content/uploads/EnvyIpControl.pdf), revision 1.1.3: port, syntax, commands and notifications.
- [uc-intg-madvr](https://github.com/mase1981/uc-intg-madvr), my integration for the Unfolded Circle Remote.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by madVR Envy, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the madVR Envy products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Developer**: Meir Miyara
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **GitHub Issues**: [Report bugs and ask for features](https://github.com/mase1981/hng-intg-madvr/issues)
- **Developer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)

---

**Made with care for the Harmony-NG community**

**Thank You**: Meir Miyara
