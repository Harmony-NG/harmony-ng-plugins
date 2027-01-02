# Player for Spotify

Controls what plays on a [Spotify Connect](https://www.spotify.com/connect/) speaker straight from a Harmony-NG Hub, over Spotify's Web API and with your own Spotify account: no Home Assistant or other bridge needed. What plays is reported to the Hub, with title, artist, album and time. An independent, unofficial project, made for Spotify users and not by Spotify.

It needs **Spotify Premium**, **an app of your own** on Spotify's developer site (free, a few minutes) and the internet: a key goes to Spotify and from there to the speaker, which takes about a second.

## Supported Devices

Any speaker or player that Spotify lists as a Connect device for your account. The plugin does not talk to the speaker itself, only to Spotify. What it controls is the playback of your account.

## Your own Spotify developer app

The plugin ships no credentials: no Client ID, no Client Secret, no shared redirect address and no hosted service. Every user makes an app of their own, and the plugin signs in to Spotify with it (OAuth with PKCE, no Client Secret).

1. Sign in on [developer.spotify.com/dashboard](https://developer.spotify.com/dashboard) with your Spotify account and create an app. As **Redirect URI** add exactly `http://127.0.0.1:8898/` (Spotify accepts HTTP for a loopback address, and the address must match character for character), and choose **Web API** if it asks what you use. Copy the app's **Client ID**.
2. Read Spotify's [Developer Terms](https://developer.spotify.com/terms) and [Developer Policy](https://developer.spotify.com/policy). You accept them when you create the app; the app and its use are yours.
3. The plugin asks for two rights only: to see your playback (`user-read-playback-state`) and to control it (`user-modify-playback-state`).
4. An app in Spotify's personal tier serves its owner and up to five more accounts that you add under **User Management**. To sign in with another account than the one that owns the app, add it there first: Spotify refuses it otherwise.

## Features

- **Transport** - play, pause, next, previous, seek, shuffle and repeat. `PowerOff` pauses a speaker that plays, for activities that end.
- **State** - playing, paused or idle, title, artist, album and time, on a Hub that takes media fields (capability `device_state_media`); of a podcast the episode, who makes it, and the show.
- **Several devices** can share the account, one for each speaker, all with the same Client ID.
- **Few requests** - see How It Works.

### Not supported

- **Volume, mute and power.** A speaker's level can be that of an amplifier with nothing behind it to turn it down. Put those keys on the device that sets the level in your room.
- Browsing your playlists, liked songs, albums, artists, recently played and top songs: the plugin does not ask for the rights that needs.
- Signing a speaker in to Spotify from the Hub. A speaker that Spotify forgets while it is off has to be picked once in the Spotify app again.
- A cover in the Hub's state: the Hub has no field for it. The interface for a remote app passes on Spotify's own picture unchanged, and only when it is not longer than 32 KB.
- A remote app: the plugin can answer an app for screen remotes through the Hub's `plugin.call`, but no such app is published at the moment.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## Known limits

As Spotify states them (read on 2027-01-01, see Sources):

- **Premium.** The playback endpoints the plugin uses (start and transfer playback) say: "This API only works for users who have Spotify Premium." The owner of the app needs Premium too.
- **Who may use your app.** In the personal tier: "The app owner and up to five other Spotify users you add in User Management." Use by more people needs a registered business, which this plugin is not for.
- **Personal use only.** Spotify's terms allow an app for "private personal use" and say "commercial uses are not permitted". Do not use the plugin in a business.
- **Quota.** Spotify does not publish how many requests an account may send. When it answers 429 it says how long to wait; the plugin waits that long. A used-up quota stops the plugin until you press **Connect**.
- **Sign-in.** A sign-in ends after 180 days (Connect tells the date); then the keys are refused with a reason, and you sign in again.
- **Other accounts.** An account that is not in the app's User Management is refused (403).

## How It Works

- **A speaker that is missing.** Spotify lists a speaker only after it was used, and may forget it while it is off. `Play` waits up to 8 seconds for one that is starting. When it stays missing, pick it once in the Spotify app.
- **How much it asks.** The plugin asks nothing unless an activity with a Speaker for Spotify runs, an app on a remote is open, or a key was pressed. Then it asks every 15 seconds while music plays and when a song ends, every 5 seconds while an app shows it, once a minute otherwise, and shortly after a key. After 4000 requests in a day it asks no more by itself; keys go on.
- **Keys and other remotes.** What a key does depends on what plays, and somebody can have used a phone since the last look. So a key that seems to have nothing to do looks first, and so does one that turns something around (`PlayPause`, `ShuffleToggle`, `RepeatToggle`) when the last look is older than 5 seconds. That takes one more request.
- **When Spotify asks for a break** (429) it gets one: 30 seconds, and twice as long with each one in a row, up to 2 hours. When Spotify says to wait longer (its `Retry-After`, on a Hub whose `hub_fetch` passes it on), it waits that long, up to a day. Keys are refused meanwhile with a reason.
- **When the quota is used up** (429 with the reason `QUOTA_EXCEEDED`) the plugin stops: it sends nothing more until you press **Connect** in the device's settings. Spotify's guidance is to stop and not to retry automatically.
- **The sign-in** is kept in the plugin's data folder on the Hub, for the system user only. It is never on a command line and never in the log. The Hub's own `hub_fetch` talks to Spotify and checks its certificate. When Spotify refuses the refresh token (`invalid_grant`) the plugin deletes it.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when a setting or the sign-in is missing. A command that waits counts as accepted.
- Log: `/tmp/plugins/spotify.log`.

### State

Set the device's **State source** to the plugin.

| Field | From |
|-------|------|
| `available` | Signed in, and Spotify lists the speaker. While nothing is asked (see above) it counts as there |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title`, `artist`, `album` | Of the song; of a podcast the episode, who makes it, and the show |
| `elapsed`, `duration` | Seconds |
| `volume`, `muted`, `input`, `app` | Always null |

## Requirements

- Harmony-NG 4.0.0 or later; the song fields need a Hub with the capability `device_state_media`.
- Spotify Premium for the account that owns the app, and a Spotify developer app of your own.
- A Hub that can reach Spotify's servers (`api.spotify.com`, `accounts.spotify.com` and its servers for covers).

## Installation

1. Make your developer app (see above) and copy its Client ID.
2. In the Hub's web app go to **Settings -> Plugins** and install **Player for Spotify**.
3. Device Studio -> Add Device -> **Speaker for Spotify**. Paste the Client ID and save.
4. Press **Connect**. The answer has a link: open it in a browser and agree. The browser then ends on a page that does not load. That is right: copy the address of that page.
5. Paste it into **Address after signing in**, save, and press **Connect** again, within 10 minutes. The answer lists the speakers that Spotify knows now.
6. Set the speaker and save.

## Configuration

| Field | Default | What |
|-------|---------|------|
| `client_id` | | The Client ID of your app, 32 letters and digits |
| `sign_in` | | The address from step 5. It works once; what is in the field later does not matter |
| `speaker` | | The speaker's name in Spotify (case does not matter for A to Z) |
| `seek_step` | 10 | Seconds per seek: `SeekBack` and `SeekForward`, and each repeat of a held `Rewind` or `FastForward` |

## Commands

| Command | Action |
|---------|--------|
| `Play` | Goes on with the music. When it is on another speaker, or on none, it comes to this one |
| `PlayPause`, `Pause` | Transport |
| `Next` | Next song |
| `Previous` | The start of the song, or in its first 5 seconds the song before |
| `SeekBack`, `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind`, `FastForward` | Tapped: Previous or Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Off, on |
| `RepeatToggle` | Off, all, one |
| `PowerOff` | Pauses the speaker when it plays, for activities that end |

An account has one player, on one speaker at a time. All commands but `Play` do nothing on a speaker that does not have the music.

## Disconnecting your account

1. Open [spotify.com/account/apps](https://www.spotify.com/account/apps/) and click **Remove Access** on the app you made. Spotify then gives the Hub no new access. The plugin deletes its copy of the sign-in the next time Spotify refuses it.
2. To delete the sign-in from the Hub at once, delete the Speaker for Spotify devices in Device Studio, then **Settings -> Plugins -> Uninstall**. That deletes the plugin, its data folder with the sign-in, and its log.

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| Spotify refuses (403) | The account is not Premium, or it is not in your app's User Management |
| The speaker is not listed | Pick it once in the Spotify app, then press Connect again |
| Keys are refused with a reason about a break | Spotify asked the plugin to wait; it goes on by itself |
| Keys are refused: the limit is used up | Spotify's quota is used up. Press Connect when you want it to try again |
| Keys are refused after months | The sign-in ended after 180 days: do steps 4 and 5 again |

## Privacy

The plugin talks to Spotify from your Hub, with the app and the account that are yours. Nothing goes to the maintainer: there is no server of mine, no statistics, no advertising and no cookies.

- **What it reads from Spotify:** what plays, the speakers, and the queue when an app on a remote asks for it. It asks for no right to your playlists, library or followed artists.
- **What it keeps:** the sign-in, in its data folder on the Hub, until you uninstall it or Spotify refuses it. The Client ID and the speaker are in the device's settings. Songs are only in memory. A copy of the Hub's whole `/data/harmony` has the sign-in in it.
- **Who else gets something:** the Hub shows what plays, and passes it to the remotes, apps and home automation that you connected to it.

What Spotify itself does with your data is in [its privacy policy](https://www.spotify.com/legal/privacy-policy/).

## Tested and not tested

The host tests run the plugin against a fake Spotify and a fake Hub in nine parts: signing in and renewing it, the keys, several speakers, the app interface, its queue, how much is asked, trouble (breaks, the stop after a used-up quota, and Connect taking it up again), the limit of a day, and a Hub that is still starting. They also check the names in the manifest, the two rights that Connect asks for, and that a cover is passed on unchanged. The fake is not Spotify: it answers what the tests make it answer.

Not tested: this build with a real Spotify account, a real 429 from Spotify, and podcasts on a Hub. Spotify has not confirmed that this use of its Web API is accepted.

## Sources

- Spotify [Web API](https://developer.spotify.com/documentation/web-api), its [authorization guide](https://developer.spotify.com/documentation/web-api/concepts/authorization) (PKCE), [rate limits](https://developer.spotify.com/documentation/web-api/concepts/rate-limits), [access tiers](https://developer.spotify.com/documentation/web-api/concepts/access-tiers) and [redirect URIs](https://developer.spotify.com/documentation/web-api/concepts/redirect_uri).
- Playback endpoints: [start playback](https://developer.spotify.com/documentation/web-api/reference/start-a-users-playback) and [transfer playback](https://developer.spotify.com/documentation/web-api/reference/transfer-a-users-playback).
- Spotify [Developer Terms](https://developer.spotify.com/terms), [Developer Policy](https://developer.spotify.com/policy) and [Design and Branding Guidelines](https://developer.spotify.com/documentation/design). The name "Player for Spotify" follows the guideline that an app may suggest it is "for Spotify" and must not imply endorsement.

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by Spotify, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the Spotify products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Maintainer**: Meir Miyara
- **API**: the Spotify Web API.
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **Repository**: [mase1981/hng-intg-spotify](https://github.com/mase1981/hng-intg-spotify)
- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-spotify/issues)
- **Maintainer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)
