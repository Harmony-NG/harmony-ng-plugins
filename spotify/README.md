# Player for Spotify

Controls what plays on a [Spotify Connect](https://www.spotify.com/connect/) speaker straight from the Hub, over
Spotify's Web API and with your own account: no Home Assistant or other bridge needed. What plays goes to the Hub,
with title, artist, album and time. Not made or endorsed by Spotify.

It needs **Spotify Premium**, an app of your own on Spotify's developer site (free, a few minutes) and the internet: a
key goes to Spotify and from there to the speaker, which takes about a second.

## Setup

1. Sign in on [developer.spotify.com/dashboard](https://developer.spotify.com/dashboard) with your Spotify account and
   create an app. Any name and description will do. As **Redirect URI** add exactly `http://127.0.0.1:8898/`, and choose
   **Web API** if it asks what you use. Copy the app's **Client ID**. The Client Secret is not needed.
2. Device Studio > Add Device > **Spotify Speaker**. Paste the Client ID and save.
3. Press **Connect**. The answer has a link: open it in a browser and agree. The browser then ends on a page that does
   not load. That is right: copy the address of that page. To sign in with another account than the one that owns the app,
   add that account to the app's **User Management** on Spotify's developer site first: Spotify refuses it otherwise.
4. Paste it into **Address after signing in**, save, and press **Connect** again, within 10 minutes. The answer lists the
   speakers that Spotify knows now.
5. Set the speaker and save.

| Field | Default | What |
|---|---|---|
| `client_id` | | The Client ID of your app, 32 letters and digits |
| `sign_in` | | The address from step 4. It works once; what is in the field later does not matter |
| `speaker` | | The speaker's name in Spotify (case does not matter for A to Z) |
| `address` | | Only for a speaker that Spotify forgets while it is off, see below: its address, port and path, such as `192.168.1.20:9590/zc` |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

Several devices can share the account, one for each speaker, all with the same Client ID.

**Spotify ends a sign-in after 180 days.** Connect tells the date. After it the keys are refused with a reason, and
steps 3 and 4 are to be done again.

## Commands

| Command | Action |
|---|---|
| `Play` | Goes on with the music. When it is on another speaker, or on none, it comes to this one |
| `PlayPause` `Pause` | Transport |
| `Next` | Next song |
| `Previous` | The start of the song, or in its first 5 seconds the song before |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Off, on |
| `RepeatToggle` | Off, all, one |
| `PowerOff` | Pauses the speaker when it plays, for activities that end |

An account has one player, on one speaker at a time. All commands but `Play` do nothing on a speaker that
does not have the music.

**There is no volume, mute or power.** A speaker's level can be that of an amplifier with nothing behind it to turn it
down. Put those keys on the device that sets the level in your room.

## How it behaves

- **A speaker that is missing.** Spotify lists a speaker only after it was used, and may forget it while it is off. `Play`
  waits up to 8 seconds for one that is starting. When it stays missing, pick it once in the Spotify app, or let the Hub
  sign it in, see [A speaker that Spotify forgets](#a-speaker-that-spotify-forgets).
- **Unnamed Speaker 1a2b**: Spotify lists some speakers without their name, only with an id. This is its beginning.
- **How much it asks.** Spotify allows an account a number of questions, for all of your apps together, and
  does not say how many or in what time. So the plugin asks nothing unless an activity with a Spotify Speaker runs, the app on a remote is
  open, or a key was pressed. Then it asks every 15 seconds while music plays and when a song ends, every 5 seconds while
  the app shows it, once a minute otherwise, and shortly after a key. After 4000 questions in a day it asks no more by
  itself; keys go on.
- **Keys and other remotes.** What a key does depends on what plays, and somebody can have used a phone since the last look. So
  a key that seems to have nothing to do looks first, and so does one that turns something around (`PlayPause`,
  `ShuffleToggle`, `RepeatToggle`) when the last look is older than 5 seconds. That takes one more question.
- **When Spotify asks for a break** it gets one: 30 seconds, or 15 minutes when its limit is used up, and twice as long with
  each one in a row, up to 2 hours. Keys are refused
  meanwhile with a reason; only the pause at the end of an activity waits for up to 30 seconds.
- **The sign-in** is kept in the plugin's data folder on the Hub, for the system user only. It is never on a command line and
  never in the log. The Hub's own `hub_fetch` talks to Spotify and checks its certificate.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when a setting or
  the sign-in is missing. A command that waits counts as accepted.
- Log: `/tmp/plugins/spotify.log`.

## A speaker that Spotify forgets

Some speakers sign out of Spotify when they are switched off, and are missing until somebody picks them in the Spotify
app. The app then gives them a sign-in over your network. With the speaker's **address** in the device the Hub does that
itself, when an activity with this device runs or `Play` is pressed, and Spotify does not list the speaker. It starts no
music.

1. Find the address, port and path: speakers announce them as `_spotify-connect._tcp`. `avahi-browse -rt
   _spotify-connect._tcp` on Linux or any mDNS browser shows them; the path is called `CPath`. Give the speaker a fixed
   address in your router.
2. Put it into the device, save, and press **Connect**. This needs one more right in Spotify (`streaming`), so Connect gives a
   new link the first time: steps 3 and 4 again.
3. When the Hub and the speaker are in different networks, the firewall has to let the Hub reach that port.

- It works with speakers that answer `"tokenType": "accesstoken"` to `http://<address>?action=getInfo`. Others take only a
  sign-in from Spotify's own apps, and Connect says so. Tested with an Eversolo DMP-A10 and DMP-A6.
- A speaker that somebody else uses is left alone, only `Play` takes it over. Nothing is sent when another name answers at the
  address than the one in the device.
- As with the Spotify app, the speaker gets a sign-in that is good for an hour, over plain http in your own network.

## Device state

Set the device's **State source** to the plugin (`"stateSource": "plugin"`).

| Field | From |
| :--- | :--- |
| `available` | Signed in, and Spotify lists the speaker. While nothing is asked (see above) it counts as there |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title` `artist` `album` | Of the song; of a podcast the episode, who makes it, and the show (Hubs with the capability `device_state_media`) |
| `elapsed` `duration` | Seconds |
| `volume` `muted` `input` `app` | Always null |

## The app on a screen remote

A remote with a screen can show what plays with its cover, choose a speaker and browse. That is a separate app for the
remote; it asks this plugin through the Hub's `plugin.call` (Hub software that has it; `"apps": true` in the manifest lets
apps in), and the questions and answers are described at the top of [app.h](app.h).

- **The speaker** is that of the Spotify Speaker device in the activity that runs. Without such an activity it is the one of
  the only Spotify Speaker device, or none when there are several.
- **Another speaker** that is chosen in the app belongs to that activity's device: its commands and state follow. Choosing
  moves no music, that takes a `Play`. The choice ends with `PowerOff`, another activity or a restart.
- **Browsing**: playlists, liked songs, albums, artists, what was played last, and top songs. Music starts only with Play Now
  or Shuffle. Of playlists that are not your own Spotify does not show the songs; they can be played. What comes next can
  only be looked at: Spotify has no way to jump to it.
- **Short answers.** The radio brings a remote 200 to 450 bytes a second, and everything else on it waits meanwhile. An answer
  has at most 440 bytes; speakers and lists come in parts of up to 360. A cover is made small first and comes in parts of
  180 bytes.

## Test

`scripts/run_host_tests.sh` runs `test_fake_spotify.py` against a fake Spotify and a fake Hub, in ten parts: signing in and
renewing it, the keys, several speakers, signing a speaker in, the app, its lists, how much is asked, trouble, the limit of a day,
and a Hub that is still starting.

## Disconnecting your account

1. Open [spotify.com/account/apps](https://www.spotify.com/account/apps/) and click **Remove Access** on the app you made.
   Spotify then gives the Hub no new access. What it already has ends within an hour.
2. To delete the sign-in from the Hub too, delete the Spotify Speaker devices in Device Studio, then **Settings > Plugins >
   Uninstall**. That deletes the plugin, its data folder with the sign-in, and its log. The Client ID and the address from
   step 4 go with the devices.

## Privacy

The plugin talks to Spotify from your Hub, with the app and the account that are yours. Nothing goes to the people who made
it: there is no server of theirs, no statistics, no advertising and no cookies.

- **What it reads from Spotify:** what plays, the speakers, the queue, your playlists, liked songs, albums, followed artists,
  what was played last, top songs, and your user id, to tell your playlists from others.
- **What it keeps:** the sign-in, in its data folder on the Hub, until you uninstall it. The Client ID and the speaker are in the
  device's settings. Songs and lists are only in memory. A copy of the Hub's whole `/data/harmony` has the sign-in in it.
- **Who else gets something:** the Hub shows what plays, and passes it to the remotes, apps and home automation that you
  connected to it. A speaker whose `address` you set gets your user id and a sign-in for an hour.

What Spotify itself does with your data is in [its privacy policy](https://www.spotify.com/legal/privacy-policy/).

## Not a Spotify product: terms of use

This plugin is an independent, unofficial project. It is not made, sponsored or endorsed by Spotify, and is not affiliated
with Spotify AB. Spotify is a trademark of Spotify AB.

You use it with your own Spotify developer app and Premium account, so
[Spotify's developer terms](https://developer.spotify.com/terms) and
[policy](https://developer.spotify.com/policy) apply to you: among other things for personal use only, and never in a
business. By using the plugin you also agree that

- it comes as it is, without any warranty, as the [license](../LICENSE) says. Nobody here promises anything in Spotify's name,
  and all implied warranties for Spotify's platform, service and content are excluded, such as merchantability, fitness for a
  particular purpose and non-infringement;
- you do not change Spotify's platform, service or content or make works derived from them, and do not decompile, reverse-engineer
  or disassemble them, as far as the law lets this be forbidden;
- Spotify and other third parties are not liable for this plugin. Questions about it belong here, not to Spotify;
- Spotify is a third party beneficiary of these terms and may enforce them itself.
