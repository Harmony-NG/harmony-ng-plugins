# Player for Roon

Controls a [Roon](https://roon.app) zone over Roon's extension API ([node-roon-api](https://github.com/RoonLabs/node-roon-api) is its reference), straight from a Harmony-NG Hub: no Home Assistant or other bridge needed. The zone's state, title, artist, album and time go to the Hub. An independent, unofficial project: not made or endorsed by Roon Labs.

## Supported Devices

Any zone that your Roon Server has. The plugin talks to the Roon Server, not to the player. Several devices can share one server, one for each zone.

## Features

- **Transport** - play, pause, stop, next, previous, seek, shuffle, repeat and Roon Radio. `PowerOff` pauses a zone that plays, for activities that end.
- **State** - playing, paused or idle, title, artist, album and time, on a Hub that takes media fields (capability `device_state_media`).
- **One connection** stays open for commands and for the zones' state, and reconnects by itself.

### Not supported

- **Volume.** A zone's level in Roon can be that of an amplifier with nothing behind it to turn it down. Put the volume keys on the device that sets the level in your room.
- Finding the Roon Server on the network: you enter its address.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

- The plugin registers as the extension **Harmony Hub** and talks to the server over one WebSocket connection. When it drops, it connects again after half a second, then after 5 s and less often, up to once a minute; a key press tries again within a second. The Hub is told when an outage lasts 4 s. Keys pressed meanwhile wait up to 5 s, then they are dropped (no burst when Roon comes back). After 2 s without a message the plugin asks Roon for a sign of life before it sends a key.
- Roon removes a zone when its player is off: the device is then not available and its commands are refused. In a group, both devices show what the group plays, and Roon applies a command for one to all of it.
- Roon gives the Hub a token when you press Enable. It stays in the plugin's data folder on the Hub and is never written to the log. To take the access away, disable or remove the extension in Roon.
- The plugin reads the Hub's device list once a minute, so a changed setting takes up to a minute to count, or until the next key press.
- The plugin answers every command, so a sequence step with `stopOnError` stops when a setting is missing, Roon has not allowed the Hub, or Roon does not have the zone. A command that waits for the connection counts as accepted.
- Log: `/tmp/plugins/roon.log`.

### State

Set the device's **State source** to the plugin (`"stateSource": "plugin"`).

| Field | From |
|-------|------|
| `available` | Connected, and Roon has the zone |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title`, `artist`, `album` | The three lines Roon shows |
| `elapsed`, `duration` | Seconds; live radio has none |
| `volume`, `muted`, `input`, `app` | Always null |

### The app on a screen remote

The remote app **Player for Roon** (in the Hub's remote plugins) shows what plays with its cover, chooses a zone, moves the music and browses. It asks this plugin through the Hub's `plugin.call`, on Hub software that has it. For lists and covers the plugin asks Roon for the `browse` and `image` services, so Roon may ask to **Enable** the extension again after an update from a version without them.

## Requirements

- Harmony-NG 4.0.0 or later; the song fields need a Hub with the capability `device_state_media`.
- A Roon Server that the Hub can reach on TCP port 9330 (by default).

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **Player for Roon**.
2. Device Studio -> Add Device -> **Roon Zone**. Set the address of the Roon Server and the zone, then save.
3. Press **Connect**. The first time, open Roon within 50 seconds, go to **Settings -> Extensions** and press **Enable** next to **Harmony Hub**.
4. The Hub then says whether it found the zone. When it did not, or the zone is still empty, it lists the zones that Roon has.

## Configuration

| Field | Default | What |
|-------|---------|------|
| `host` | | Address of the Roon Server. An IP address is best: a name has to be looked up within half a second |
| `port` | 9330 | |
| `zone` | | The zone's name as Roon shows it (case does not matter for A to Z), or an output or zone ID |
| `seek_step` | 10 | Seconds per seek: `SeekBack` and `SeekForward`, and each repeat of a held `Rewind` or `FastForward` |

All devices must use the same address and port.

## Commands

| Command | Action |
|---------|--------|
| `PlayPause`, `Play`, `Pause`, `Stop` | Transport. Live radio cannot pause: `Pause` stops it |
| `Next`, `Previous` | Next or previous track |
| `SeekBack`, `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind`, `FastForward` | Tapped: Previous or Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Shuffle on or off |
| `RepeatToggle` | The next kind of repeat |
| `RadioToggle` | Roon Radio on or off |
| `PowerOff` | Pauses a zone that plays |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| Connect does not find Roon | Check the server address; Roon must be running |
| Keys are refused: not enabled | In Roon open Settings -> Extensions and press **Enable** next to **Harmony Hub** |
| The zone is not available | Its player is off, so Roon removed the zone |

## Tested and not tested

The host tests run the plugin against a fake Roon Server and a fake Hub: registration, commands, seeks with a slow server, zones that go, come back and are grouped, reconnects, the state reports, activities in two rooms, and the app's questions (choosing and moving, lists, covers). The fake is not Roon: it answers what the tests make it answer.

Not tested: this version with a real Roon Server. The only code change is the version that the plugin tells Roon; a host test checks that it equals the manifest's.

## Sources

- Roon's extension API, with [node-roon-api](https://github.com/RoonLabs/node-roon-api) (Apache License 2.0, Roon Labs) as the reference for the discovery and message format. Roon's [terms](https://roon.app/en/termsandconditions) govern your Roon software.
- Cover handling: `stb_image` and `stb_image_write` by Sean Barrett and others, public domain or MIT ([nothings/stb](https://github.com/nothings/stb)).

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by Roon Labs, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the Roon Labs products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Maintainer**: Meir Miyara
- **API**: the Roon extension API.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **Repository**: [mase1981/hng-intg-roon](https://github.com/mase1981/hng-intg-roon)
- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-roon/issues)
- **Maintainer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)
