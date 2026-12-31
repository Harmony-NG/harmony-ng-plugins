# Epson Projector

Controls network-connected Epson projectors over **PJLink** (TCP 4352), Epson's **ESC/VP.net** (TCP 3629) and **Epson Web Control** (HTTP), whichever the projector answers: power, inputs, AV mute and Wake-on-LAN, with **live state** (power, input and mute) reported to Harmony-NG. No IR emitter is needed.

Epson Home Cinema / EH-TW, LS and QB laser, and EB / PowerLite projectors with network control are covered by these protocols. Tested with an Epson QB1000 (PJLink class 2); other models and the ESC/VP.net and Web Control paths without a PJLink port are untested on real hardware.

The plugin links the Hub's BearSSL only for MD5 (PJLink authentication and Web Control Digest). It uses no TLS.

## Requirements

- Harmony-NG 4.1.0 or later (Linux 6.18 Hub system). A Hub older than 4.1.3 does not send the `command_sent` event: the plugin then notices a change made by another remote at its next poll, up to 10 seconds later.
- The projector and the Hub on the same LAN, with **network control enabled** on the projector.
- For power on from standby: set the projector's **Standby / Network** option to *Communication On* (the wording varies by model). A projector that closes its network in standby cannot be woken over the network, except with Wake-on-LAN where the model listens for it. The QB1000 does not wake from a magic packet; it is switched on by `PowerOn` over the network with *Communication On*.

## Setup

1. Install the plugin and add a device of the type `projector` with the plugin `epson-projector`.
2. Enter the projector's IP address or host name, then press **Check**: it reads the model and tells which protocol answered. It never changes anything on the projector.
3. Add the inputs you use (for example HDMI 1 with the command `InputHdmi1`) to the device's input list.
4. To see live state in the Hub, set the device's **State source** to **Plugin**. The plugin reports state only for such devices (read from the Hub's device list, every minute and when it changes), and controls every projector either way. Up to 4 projectors: a fifth one in the Hub's list is not served, and the log says so. Check and commands for a projector that is not in the list still work, two at a time.

| Field | Meaning |
| --- | --- |
| IP Address or Host Name | The projector's address. |
| Port | `0`: the default of the protocol (4352, 3629, 80). In `auto` mode the port applies to PJLink. |
| Protocol | `auto` (default), `pjlink`, `escvpnet` or `webcontrol`. An unknown value is treated as `auto`. |
| PJLink password | Only if set on the projector. |
| Web Control password | Only if set on the projector; also the ESC/VP.net monitor password. Leave it empty if none is set. It is a password of at most 16 characters for ESC/VP.net. |
| MAC address | Optional, for Wake-on-LAN. Without it the plugin uses the MAC it learned from the Hub's ARP table. |

## Commands

| Command | Notes |
| --- | --- |
| `PowerOn` / `PowerOff` / `PowerToggle` | Wake-on-LAN is sent first when the projector is not on and a MAC address is known. |
| `InputHdmi1`, `InputHdmi2`, `InputComputer1`, `InputComputer2`, `InputVideo`, `InputSVideo`, `InputUsb`, `InputLan`, `InputScreenMirroring`, `InputHdbaset` | Only inputs the projector has work. PJLink: `%1INPT`; ESC/VP.net and Web Control: `SOURCE`. `InputSVideo` needs ESC/VP.net or Web Control, `InputHdbaset` needs PJLink. An input sent while the projector warms up, or while a `PowerOn` waits for the cool-down, is held and set once the projector is on. |
| `AvMuteOn` / `AvMuteOff` / `AvMuteToggle` | PJLink `%1AVMT 31` / `30`; `MUTE ON` / `OFF`. |
| `Raw:<command>` | One PJLink command (`%1POWR ?`) or ESC/VP21 verb (`LAMP?`); anything else is refused. |

## Behaviour

- **State**: warm-up counts as *on*, cool-down as *off*. A projector that cannot be read for three polls in a row is *unknown*. The input is left out while the projector is off, and when it is not in the device's input list (one log line says so). Polling every 10 s, every 2 s for 30 s after a command; a heartbeat at least every 25 s.
- **PowerOn during cool-down** is acknowledged at once and sent when cooling ends, for up to 2 minutes; if the projector never gets there it is only logged, and the state report shows it. A `PowerOff` cancels it. An **input** that arrives while the projector warms up, or right after a `PowerOn`, is held the same way and set when the projector is on. The plugin polls the projector while a command is held, also when the device's **State source** is not **Plugin**.
- After a **magic packet** the `PowerOn` is tried again for up to 30 seconds while the projector's network starts, and gets no answer when the projector still does not respond.
- With **ESC/VP.net** every command waits for the `:` of the projector before the next one goes out, for as long as Epson allows: 40 seconds for a power on, 10 for a power off, 5 for an input and 3 for the rest. While a power on is open, the projector is reported as on.
- **Check** only reads. A device the plugin already knows keeps its settings; a new projector that asks for a password is told to save the device with it and press Check again. `PowerToggle` on a device whose **State source** is not **Plugin** asks the projector first.
- **Replies**: `ok: false` with a short reason only when nothing was done (no connection, refused by the projector, wrong password). A refused command is not sent again. A command that was sent but not answered gets no reply, since it may have worked.
- **Protocols**: PJLink opens one connection per command; ESC/VP.net keeps one open; Web Control sends one HTTP request per query (HTTP/1.0, Digest for the user `EPSONWEB`, and the `Referer` of the projector's own page, which it requires). `auto` tries PJLink, then ESC/VP.net, then Web Control, locks on the first that answers, and tries again after three failed polls.
- Nothing is written to the data folder except the learned MAC address.

## Not supported

- Lamp or light-source hours, serial number, firmware and error status (Harmony-NG has no sensor state).
- **Colour mode.** It is planned for a later version. It needs a Hub release that has controls for plugin devices (a select), which no release has yet (4.1.3 is the latest).
- Inputs that Epson publishes no single code for: HDMI 3 and 4, Component (the code depends on the model), SDI and WirelessHD. `Raw:` can still send one.
- Projectors without a network port.

## Sources

The codes in the plugin come from Epson's own documents:

- PJLink input numbers: the PJLink pages of the [L895E](https://files.support.epson.com/docid/cpd6/cpd65465/EN/Monitoring/Concepts/pjlink.html), the [994F](https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Concepts/pjlink.html) and the [W56S+](https://files.support.epson.com/docid/cpd6/cpd65395/EN/Monitoring/Concepts/pjlink.html).
- ESC/VP21 source codes: the [command list of the 994F](https://files.support.epson.com/docid/cpd6/cpd65864/EN/Monitoring/Reference/esc_vp21_command_list.html) and the [guide for home projectors](https://www.epson.com.au/d/pub/epson/drivers/h_escvp21_e_h.pdf).
- ESC/VP21 times of the commands: the [command guide](https://www.epson.co.nz/d/pub/epson/techtips/escvp21%20command%20guide.pdf), section 4.2.
- ESC/VP.net header and status codes: the [ESC/VP.net specification](https://support.atlona.com/hc/en-us/article_attachments/360074216753), section 5.
- PJLink: the class 1 and 2 specification of the JBMIA.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed by, sponsored by or in partnership with Seiko Epson Corporation. Epson and its product names are trademarks of their respective owners and are used only to identify compatible devices. The plugin uses only public protocols and published documentation (the PJLink specification of the JBMIA, Epson's ESC/VP21 and ESC/VP.net command documentation, and the projector's own Web Control interface) and contains no vendor code.

## Tests

`test_fake_epson.py`, `test_fake_epson_web.py`, `test_fake_epson_rules.py` and `test_fake_epson_review.py` run the plugin under the fake Hub (`scripts/fake_hub.py`) against fake projectors (`fake_epson.py` for PJLink and ESC/VP.net, `fake_web.py` for Web Control): the manifest against the code, the wire bytes of every command for each protocol, authentication, standby, refused, stalled and closed connections, stale answers, Digest with and without `qop`, a stale nonce, chunked and oversized answers, queued and cancelled commands, Wake-on-LAN, the report rate and the pairing check. The review test covers the points of the maintainer's review: held inputs, the ESC/VP.net header and timing, the refusal page of Web Control, the wake retry and the CPU use of a stalled Hub.
