# Player for LMS

Controls a player of [Lyrion Music Server](https://lyrion.org) (LMS, the former Logitech Media Server) straight from a Harmony-NG Hub: no Home Assistant or other bridge needed. What the player does is reported to the Hub, with title, artist, album and time. An independent, unofficial project: not made or endorsed by the Lyrion project.

## Supported Devices

Any player that your Lyrion Music Server (LMS) lists, including Squeezebox players. The plugin talks to the server, not to the player. Several devices can share one server, one for each player.

## Features

- **Transport** - play, pause, stop, next, previous, seek, shuffle and repeat. `PowerOff` pauses a player that plays, for activities that end.
- **State** - playing, paused or idle, title, artist, album and time, on a Hub that takes media fields (capability `device_state_media`).
- **Changes are told by the server** on one connection that stays open, so a change made elsewhere shows on the Hub.
- **Reconnects** by itself when the connection drops.

### Not supported

- **Volume, mute and power.** A player's level can be that of an amplifier with nothing behind it to turn it down, and turning a player on in the server can turn on what is behind it. Put those keys on the device that sets the level in your room.
- **A server with password protection.** The plugin cannot give a password.
- The command line port (9090) is not used.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

- The plugin keeps one connection to the server, on which the server tells every change by itself. Commands go on short connections of their own, one after the other.
- When the connection drops, the plugin connects again after half a second, then after 5 s and less often, up to once a minute; a key press tries again within a second. The Hub is told when an outage lasts 4 s. Keys pressed meanwhile wait up to 5 s, then they are dropped.
- A player that is off can be missing from the server: the device is then not available and its commands are refused.
- The plugin reads the Hub's device list once a minute, so a changed setting takes up to a minute to count, or until the next key press.
- The plugin answers every command, so a sequence step with `stopOnError` stops when a setting is missing or the server does not have the player. A command that waits for the connection counts as accepted.
- Log: `/tmp/plugins/lyrion.log`.

### State

Set the device's **State source** to the plugin (`"stateSource": "plugin"`).

| Field | From |
|-------|------|
| `available` | Connected, and the server has the player |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title`, `artist`, `album` | Of the track; for radio the station is the album |
| `elapsed`, `duration` | Seconds; live radio has none |
| `volume`, `muted`, `input`, `app` | Always null |

### The app on a screen remote

The remote app **Player for LMS** (in the Hub's remote plugins) shows what plays with its cover, chooses a player, browses and opens the queue. It asks this plugin through the Hub's `plugin.call`, on Hub software that has it. Music starts only with Play Now, or with a track picked in the queue.

## Requirements

- Harmony-NG 4.0.0 or later; the song fields need a Hub with the capability `device_state_media`.
- A Lyrion Music Server that the Hub can reach on its web port (TCP 9000 by default), without password protection.

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **Player for LMS**.
2. Device Studio -> Add Device -> **LMS Player**. Set the address of the server and the player, then save.
3. Turn the player on and press **Connect**. When the server does not have the player, or the player is still empty, the answer lists the players it has.

## Configuration

| Field | Default | What |
|-------|---------|------|
| `host` | | Address of the server. An IP address is best: a name has to be looked up within half a second |
| `port` | 9000 | The server's web port |
| `player` | | The player's name in the server (case does not matter for A to Z), or its ID, which looks like a MAC address |
| `seek_step` | 10 | Seconds per seek: `SeekBack` and `SeekForward`, and each repeat of a held `Rewind` or `FastForward` |

All devices must use the same address and port.

## Commands

| Command | Action |
|---------|--------|
| `PlayPause`, `Play`, `Pause`, `Stop` | Transport. `Play` is refused when the queue is empty |
| `Next` | Next track |
| `Previous` | The start of the track, or in its first 5 seconds the track before. Refused for a station that cannot go back |
| `SeekBack`, `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind`, `FastForward` | Tapped: Previous or Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Off, songs, albums |
| `RepeatToggle` | Off, all, one |
| `PowerOff` | Pauses a player that plays. The player stays on |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| The player is not available | Turn it on; press **Connect** to see the players the server has |
| Nothing connects | Check the server address and port, and that the Hub can open TCP 9000 across your networks |
| The server asks for a password | Password protection is not supported |

## Tested and not tested

The host tests run the plugin against a fake server and a fake Hub: the commands, players that go and come back, reconnects, the state reports, activities in two rooms, and the app's questions. The answers of the fake have the form of a server 9.1.1. The fake is not a real server: it answers what the tests make it answer.

Not tested: this version with a real server or player; the code is the same as before, and only the maintainer details and documentation changed.

## Sources

- [Lyrion command line and JSON-RPC reference](https://lyrion.org/reference/cli/) and the server's Bayeux (cometd) interface.
- Cover handling: `stb_image` and `stb_image_write` by Sean Barrett and others, public domain or MIT ([nothings/stb](https://github.com/nothings/stb)).

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by Lyrion, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the Lyrion products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Maintainer**: Meir Miyara
- **API**: the Lyrion Music Server interface.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **Repository**: [mase1981/hng-intg-lmserver](https://github.com/mase1981/hng-intg-lmserver)
- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-lmserver/issues)
- **Maintainer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)
