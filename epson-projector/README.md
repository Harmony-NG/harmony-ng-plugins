# Epson Projector

Control your **network-connected Epson projectors** from a Harmony-NG Hub. Power, input switching, AV mute and Wake-on-LAN, with live power, input and mute state reported back to the Hub - all over the local network. Supports **PJLink** (TCP 4352), Epson's native **ESC/VP.net** (TCP 3629) and **Epson Web Control** (HTTP), chosen automatically or by setting. No IR emitter required.

The same projector control as the [Unfolded Circle integration](https://github.com/mase1981/uc-intg-epson), as a native Harmony-NG plugin.

## Supported Devices

Network-connected Epson projectors: the **Home Cinema / EH-TW** series, the **LS / QB laser** models (for example LS12000 and QB1000) and **EB / PowerLite** business projectors. The plugin speaks three protocols and uses the one the projector answers:

- **PJLink** (TCP 4352) - common on business and large-venue models and many home models.
- **ESC/VP.net** (TCP 3629) - Epson's native protocol, used by home cinema models that do not offer PJLink.
- **Web Control** (HTTP) - the projector's web interface, usable for control when the projector has neither of the others.

The projector must have **network control enabled** and be reachable from the Hub.

The plugin links the Hub's BearSSL only for MD5 (PJLink authentication and Web Control Digest); it uses no TLS.

## Features

- **Power** - discrete on and off, and toggle, with warm-up and cool-down handled.
- **Inputs** - HDMI 1 and 2, Computer 1 and 2, Video, S-Video, USB, LAN, Screen Mirroring and HDBaseT, as the projector offers them. Each code is one that Epson publishes (see Sources).
- **AV mute** - mute, unmute and toggle (blanks picture and sound).
- **Live state** - power, input and mute are read from the projector and reported to the Hub, also when changed with the projector's own remote.
- **Wake-on-LAN** - optional magic packet so a projector in deep standby can be switched on.
- **Auto-detect** - tries PJLink, then ESC/VP.net, then Web Control, and keeps the one that answers.
- **Raw commands** - `Raw:<command>` sends one PJLink (`%1POWR ?`) or ESC/VP21 (`LAMP?`) command for anything not listed here.
- **Up to 4 projectors** per Hub whose State source is Plugin. A fifth one in the Hub's list is not served, and the log says so. Projectors that are not in the list (a saved device without State source Plugin, or a Check of a new address) share five more places, four projectors and a Check. When all five are taken, the one that was used longest ago and has nothing to do gives its place up, so four such projectors work one after the other. Only when all five hold a command that waits is a new projector refused.

### Not supported

- Lamp or light-source hours, serial number, firmware and error status (Harmony-NG has no sensor state).
- **Colour mode.** It is planned for a later version. It needs a Hub release that has controls for plugin devices (a select), which no release has yet (4.1.3 is the latest).
- Inputs that Epson publishes no single code for: HDMI 3 and 4, Component (the code depends on the model), SDI and WirelessHD. `Raw:` can still send one.
- Projectors without a network port.

---
## Support Development

If you find this plugin useful, consider supporting development:

Your support helps maintain this plugin. Thank you!
---

## How It Works

Control is **fully local** over the projector's network connection. The Hub's device list gives the plugin each projector's address, settings and input list; the plugin polls the projector (every 10 seconds, every 2 seconds for half a minute after a command) and reports its state to the Hub.

- With **PJLink** every command opens its own short connection, as the specification asks; with **ESC/VP.net** one connection stays open; **Web Control** uses one HTTP request per query or command.
- With **ESC/VP.net** every command waits for the `:` of the projector before the next one goes out, for as long as Epson allows: 40 seconds for a power on, 10 for a power off, 5 for an input and 3 for the rest. While a power on is open, the projector is reported as on, and a Check answers at once from what the plugin knows ("Found ..., the projector is starting").
- **Check** only reads. A device the plugin already knows keeps its settings; a new projector that asks for a password is told to save the device with it and press Check again.
- While the projector warms up it is reported as **on**; while it cools down it is reported as **off**. A projector that cannot be read for three polls in a row is reported as **unknown**.
- A **PowerOn that arrives during cool-down** is acknowledged at once and sent when cooling ends (waiting at most 2 minutes). If the projector never gets there the request is dropped and the reported state shows it. An **input** that arrives while the projector warms up, or right after a `PowerOn`, is held the same way and set when the projector is on. The plugin polls the projector while a command is held, also when the device's **State source** is not **Plugin**. A `PowerOff` cancels what is held and a `PowerOn` that has not been sent yet, the last button wins; the log says so. A `PowerOn` for a projector that closed its network at the end of the cool-down, or whose last known state is old, sends the Wake-on-LAN packet when a MAC address is known.
- A **PowerOff while the projector warms up** is refused by the projector; the command answers "not possible in this state" and is not held. Send it once the warm-up ends.
- After a **magic packet** the `PowerOn` is tried again for up to 30 seconds while the projector's network starts, and gets no answer when the projector still does not respond.
- `PowerToggle` on a device whose **State source** is not **Plugin** asks the projector first, since the last state known may be old.
- The input is only reported while the projector is on, and only when it matches an input of the device's input list.
- A command the projector refuses is answered with a short reason (for example "not possible in this state"). A command that was sent but not answered gets no answer, since it may have worked; the next state report shows what happened.

## Requirements

- Harmony-NG 4.1.0 or later. A Hub older than 4.1.3 does not send the `command_sent` event: the plugin then notices a change made by another remote at its next poll, up to 10 seconds later.
- An Epson projector with **network control enabled** (PJLink, or the network/ESC/VP.net setting of your model), on the same network as the Hub.
- A **static IP** or DHCP reservation for the projector (strongly recommended).
- Optional: the **PJLink password** and the **Web Control / monitor password**, if set on the projector.

## Installation

1. Download the latest `epson-projector-v<version>-plugin-v4-time64.tar.gz` from the [**Releases**](https://github.com/mase1981/hng-intg-epson/releases) page, (the SHA-256 is in the `epson.hash` file of the same release).
2. In the Hub's web app go to **Settings -> Plugins**, choose **Install another way** and **Upload an archive**, and select the `.tar.gz`. Enter the SHA-256 from the `epson.hash` file in the checksum field: an upload without one is treated as a development install, one with the checksum is verified.
3. Add a device with the plugin **Epson Projector** (device type `projector`).

Installing from a community repository (**Settings -> Plugins -> Repositories**) is coming soon.

## Configuration

| Field | Meaning |
|-------|---------|
| **IP Address or Host Name** | The projector's address or host name. |
| **Port** | `0` uses the default of the protocol (PJLink 4352, ESC/VP.net 3629, Web Control 80). In auto mode the port applies to PJLink. |
| **Protocol** | `auto` (recommended), `pjlink`, `escvpnet` or `webcontrol`. An unknown value is treated as `auto`. |
| **PJLink password** | Only if set on the projector. |
| **Web Control password** | Only if set on the projector (the ESC/VP.net monitor password is the same one). Leave it empty if none is set. It is a password of at most 16 characters for ESC/VP.net. |
| **MAC address** | Optional. Enables Wake-on-LAN. |

The **Check** button next to the address asks the projector for its model and reports which protocol answered; it only reads, nothing is changed on the projector.

To see the projector's state in the Hub, open the device's settings and set **State source** to **Plugin**. Add the input commands you need (HDMI 1, HDMI 2, ...) to the device's input list; the plugin matches the projector's input to those commands.

## Commands

| Command | Notes |
|---------|-------|
| `PowerOn`, `PowerOff`, `PowerToggle` | Wake-on-LAN is sent first when the projector is not on and a MAC address is known. |
| `InputHdmi1`, `InputHdmi2`, `InputComputer1`, `InputComputer2`, `InputVideo`, `InputSVideo`, `InputUsb`, `InputLan`, `InputScreenMirroring`, `InputHdbaset` | Only the inputs the projector has work; the others answer with a reason. `InputSVideo` needs ESC/VP.net or Web Control. An input sent while the projector warms up, or while a `PowerOn` waits for the cool-down, is held and set once the projector is on. |
| `AvMuteOn`, `AvMuteOff`, `AvMuteToggle` | |
| `Raw:<command>` | One PJLink command (`%1` or `%2`, four capitals, a space, a short argument) or one ESC/VP21 verb (`LAMP?`, `PWR ON`). Anything else is refused. |

## Wake-on-LAN

Wake-on-LAN only works when the projector keeps its network alive in standby. Set the projector's **Standby / Network** option to *Communication On* (the wording varies by model). A projector that closes its network in standby cannot be switched on over the network at all; it needs the MAC address here and a model that listens for the magic packet. The QB1000 does not wake from a magic packet; it is switched on by `PowerOn` over the network with *Communication On*. Without a configured MAC address the plugin uses the one it learned from the Hub's ARP table while the projector was reachable.

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| No state, or the state shows unknown | The projector does not answer on any protocol. Check that network control is enabled, the address is right, and that a VLAN or firewall does not block 4352, 3629 or 80. Many models close the network in standby: set Standby / Network to *Communication On*. |
| "password rejected" | The projector has a password. Enter the PJLink password, or the Web Control / monitor password for ESC/VP.net and Web Control. |
| Input is not shown in the Hub | The input must be in the device's input list, with its command (for example `InputHdmi1`). |
| An input command answers "not possible in this state" | Most projectors only accept an input while on. |
| Works with Home Assistant but not here | Set the protocol to `escvpnet` or leave it on `auto`, and enter the monitor / Web Control password if one is set. Projectors with no network port can only be controlled by infrared. |

## Sources

The codes in the plugin come from Epson's own documents:

- PJLink input numbers: the PJLink pages of the [L895E](https://files.support.epson.com/docid/cpd6/cpd65465/EN/Monitoring/Concepts/pjlink.html), the [994F](https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Concepts/pjlink.html) and the [W56S+](https://files.support.epson.com/docid/cpd6/cpd65395/EN/Monitoring/Concepts/pjlink.html).
- ESC/VP21 source codes: the [command list of the 994F](https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Reference/esc_vp21_command_list.html), the [guide for home projectors](https://www.epson.com.au/d/pub/epson/drivers/h_escvp21_e_h.pdf), and for HDBaseT (`SOURCE 80`, EB-G6750WU only) [page 150 of that projector's manual](https://fitness.manualsonline.com/manuals/mfg/epson/ebg6150.html?p=150).
- ESC/VP21 times of the commands: the [command guide](https://www.epson.co.nz/d/pub/epson/techtips/escvp21%20command%20guide.pdf), section 4.2.
- ESC/VP.net header and status codes: the [ESC/VP.net specification](https://support.atlona.com/hc/en-us/article_attachments/360074216753), section 5.
- PJLink: the class 1 and 2 specification of the JBMIA.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed by, sponsored by or in partnership with Seiko Epson Corporation. Epson and its product names are trademarks of their respective owners and are used only to identify compatible devices. The plugin uses only public protocols and published documentation (the PJLink specification of the JBMIA, Epson's ESC/VP21 and ESC/VP.net command documentation, and the projector's own Web Control interface) and contains no vendor code.

## Credits

- **Developer**: Meir Miyara
- **Protocols**: PJLink, Epson ESC/VP.net and Epson Web Control.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-epson/issues)
- **Developer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)

---

**Made with care for the Harmony-NG community**

**Thank You**: Meir Miyara
