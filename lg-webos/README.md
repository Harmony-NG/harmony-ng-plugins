# LG webOS TV Plugin

Controls LG TVs with webOS (2014 and later) over the TV's SSAP WebSocket: remote buttons,
volume, channels, inputs, apps, text, power, Wake-on-LAN.

## Setup

1. Device Studio > Add Device > **LG webOS TV**. Enter the TV's host name or IP address (give the TV
   a fixed address or a DNS name in your router).
2. Press **Pair with TV**, then choose **Accept** on the TV. The TV gives the Hub a client key,
   kept in `/data/harmony/plugin-data/lg-webos/key-<ip>`.

The plugin connects with TLS on port 3001 and falls back to port 3000 (older firmware). It sends
LG's signed app manifest and, when newer firmware refuses it, the unsigned one.

## Commands

| Command | Action |
|---|---|
| `Up` `Down` `Left` `Right` `Select` `Back` `Exit` `Home` `Menu` `QuickSettings` `Info` `Guide` `Captions` | remote buttons (pointer input socket) |
| `VolumeUp` `VolumeDown` `VolumeMute` `ChannelUp` `ChannelDown` | buttons; volume, channels and arrows repeat while held |
| `Play` `Pause` `Stop` `FastForward` `Rewind` `Record` `0`-`9` `Red` `Green` `Yellow` `Blue` `Input` `Netflix` `Amazon` | buttons |
| `<BUTTON>` | any webOS button name in capitals (`ASPECT_RATIO`, `SCREEN_REMOTE`, ...) |
| `Volume` | set the volume to the command's value (0-100; the command has `range` [0, 100]) |
| `HDMI 1`-`HDMI 4` | switch input |
| `app:<name or id>` | `youtube`, `netflix`, `prime`, `disney`, `spotify`, `plex`, `appletv`, `livetv`, `browser`, `hdmi1`-`hdmi4`, or a webOS app id |
| `text:<text>` | type into the text field on screen |
| `channel:<number>` | open a channel |
| `toast:<text>` | show a notification on the TV |
| `ssap:<uri> [<json>]` | any SSAP request, e.g. `ssap:audio/setMute {"mute":true}` |
| `PowerOn` | on: nothing; screen off: screen on; standby or off the network: Wake-on-LAN |
| `PowerOff` | `system/turnOff` |
| `PowerToggle` | on: turn off; screen off: screen on; standby or off the network: Wake-on-LAN |
| `Connect` / `Disconnect` | open or close the connection, nothing sent |
| `WakeOnLan` | the magic packet only |

## Live power, volume, input and app

Set the device's **State source** to **Plugin** and pair the TV. The plugin then stays connected
and reports the TV's power, volume, input and app to the Hub, also when they are changed with the TV's own
remote.

- **On** when the TV says `Active`; **off** when it says `Active Standby`, `Suspend` or `Power Off`.
  While it is shutting down or starting nothing is reported until it is done (about 4 s).
- A lost connection is never taken as off. The plugin connects again by itself (after 1 s, later
  every 30 s, every 5 s while the TV is off); after 30 s without the TV its power is **unknown**.
  A TV that said it is off, and then leaves the network, stays off.
  A TV that falls silent while it is on is asked after 20 s, and while it owes the answer its state is not
  repeated; after 15 s more the connection is made again.
- When the plugin starts while the TV is off the network, the power is unknown until the TV is on.
- **Volume** (0-100) while the TV is on. It is not known, never 0 instead, when the TV cannot tell it:
  with a soundbar or receiver on ARC/eARC the TV says `volumeSyncable: false`, and its own number then only
  counts the presses. Take the volume from the soundbar's own plugin.
- **Input**: HDMI 1-4 and Live TV, by the name in the device's own **Inputs** list, found by the command behind
  it (`HDMI 2`, `app:livetv`), or by the names `HDMI 1`-`HDMI 4`, `TV`, `Live TV` for an entry without one. An
  app that is in the list (`app:netflix`) counts as an input too. What is not in the list is not reported as an
  input: the Hub does not take it. Without a list it is `HDMI 1`-`HDMI 4` or `Live TV`, never an app.
- **App**: the app in front, also one that is in the list, with the name that the TV gives it (`Netflix`,
  `Home`, at most 32 bytes). It is only shown and has no effect on activities. An app without a name is not
  reported.
- While the TV changes from one app to another it can name none for a moment: the last one stays for 3 s.
- After `Disconnect` the plugin connects again.
- One TV: with several LG TVs, the first one in the device list. A command for another TV takes the
  connection for 30 s.
- A TV without `getPowerState` stays unknown: leave its state source as it was.

## Switching inputs while the TV starts

A TV that is still starting drops or ignores an input change. `HDMI 1`-`HDMI 4` therefore read
the TV's current input, switch, and read it again until it shows that input (60 s at most,
checked once more after 4 s). `PowerOff`, `PowerToggle`, `Disconnect`, pairing, app and channel
commands, and remote buttons other than volume and mute end the wait. A short Power-On Delay
on the device is enough.

## Wake-on-LAN

Turn on **Settings > General > Devices > TV Management > Turn on via Wi-Fi** (or **Mobile TV
On**; the name varies by year). The plugin learns the TV's MAC while it is on; or set **MAC
Address** on the device. Most models wake from Ethernet; some from Wi-Fi.

With these settings (or Quick Start+) a TV in standby still accepts the plugin's connection.
`PowerOn` and `PowerToggle` therefore ask the TV for its power state (`getPowerState`) and send
Wake-on-LAN when it reports standby. A TV too old to report it is taken as on.

## Notes

- TLS: the TV's self-signed certificate is accepted on the first connection and its key is
  pinned (`tv-<ip>.pin`); a different key later is refused (delete the file to trust a new one).
- Needs Hub firmware with the shared BearSSL (`libbearssl.so.0`).
- Protocol and manifest as in [aiowebostv](https://github.com/home-assistant-libs/aiowebostv)
  (Apache-2.0); `lg_manifest.h` is generated from its `handshake.py`.
