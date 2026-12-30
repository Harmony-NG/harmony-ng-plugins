# LG webOS TV Plugin

Controls LG TVs with webOS (2014 and later) over the TV's SSAP WebSocket: remote buttons,
volume, channels, inputs, apps, text, power, Wake-on-LAN.

## Setup

1. Device Studio > Add Device > **LG webOS TV**. Enter the TV's host name or IP address (give the TV
   a fixed address or a DNS name in your router).
2. Press **Pair with TV**, then choose **Accept** on the TV. The TV gives the Hub a client key,
   kept in `/data/harmony/plugin-data/lg-webos/key-<ip>`.
3. For `PowerOn`, let the TV wake over the network: turn on **Settings > General > Devices > TV
   Management > Turn on via Wi-Fi** on the TV (**Networked Standby Mode** or **Mobile TV On** on some
   models; the name varies by year). A TV on Ethernet needs it too, despite the name. Without it
   `PowerOn` may not wake the TV from deep standby: the Hub sends the Wake-on-LAN magic packet, and the TV
   does not listen for it. Most models wake from Ethernet; some from Wi-Fi.
4. The magic packet needs the TV's MAC address. The plugin learns it while the TV is on; or set **MAC
   Address** on the device.

The plugin connects with TLS on port 3001 and falls back to port 3000 (older firmware). It sends
LG's signed app manifest and, when newer firmware refuses it, the unsigned one.

A TV that was just switched off can still accept the plugin's connection for a while (an LG G4: about
3 minutes). After that it can leave the network, also with **Turn on via Wi-Fi** on, and only listens for
the magic packet. Before `PowerOn` or `PowerToggle` acts, the plugin therefore connects to the TV and asks
for its power state (`getPowerState`). What it does next depends on the answer:

| The TV | `PowerOn` (behaviour) | `PowerOn` (what the plugin sends) | `PowerToggle` (behaviour) | `PowerToggle` (what the plugin sends) |
|---|---|---|---|---|
| says it is on | stays on | nothing | turns off | `system/turnOff` |
| says its screen is off | screen turns on | `turnOnScreen` | screen turns on | `turnOnScreen` |
| says it is in standby, or can't be reached | turns on | Wake-on-LAN | turns on | Wake-on-LAN |
| looks connected, but gives no usable answer | turns on, if it was off | Wake-on-LAN, after closing the connection | turns on, if it was off | Wake-on-LAN, after closing the connection |
| answers with an error (usually an older TV) | screen turns on, if it was off \* | `turnOnScreen` | turns off | `system/turnOff` |

\* Only if the TV supports this request. The plugin assumes that a TV that answers with an error is on.

Wake-on-LAN only works when the plugin knows the TV's MAC address and the TV is set to turn on over the
network.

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
| `PowerOn` | on: nothing; screen off: screen on; standby, off the network or no answer: Wake-on-LAN |
| `PowerOff` | `system/turnOff` |
| `PowerToggle` | on: turn off; screen off: screen on; standby, off the network or no answer: Wake-on-LAN |
| `Connect` / `Disconnect` | open or close the connection, nothing sent |
| `WakeOnLan` | the magic packet only |

## Live power, volume, input and app

Set the device's **State source** to **Plugin** and pair the TV. The plugin then stays connected
and reports the TV's power, volume, input and app to the Hub, also when they are changed with the TV's own
remote.

- **On** when the TV says `Active`; **off** when it says `Active Standby`, `Suspend` or `Power Off`.
  While it is shutting down or starting nothing is reported until it is done (about 4 s).
- **Lost connection**: the plugin never takes this as off. It reconnects by itself: after 1 second at first,
  then with longer waits of up to 30 seconds. After 30 seconds without contact the power is **unknown**.
- **TV switched off**: when the TV has said it is off and then leaves the network, it stays **off**. The plugin
  tries to connect every 5 seconds, to notice when the TV is on again.
- **No response while on**: after 20 seconds of silence the plugin checks whether the TV still answers.
  Without an answer within 15 seconds it reconnects.
- When the plugin starts while the TV is off the network, the power is unknown until the TV is on.
- **Volume**: 0-100, while the TV is on and plays through its own speakers. With a soundbar or receiver on
  ARC/eARC the TV often does not know the real volume (it says `volumeSyncable: false`). The plugin then
  reports the volume as not known, never as 0. Use the plugin of the soundbar or receiver for the volume
  instead.
- **Input**: the selected source, with the name it has in the device's **Inputs** list in Harmony-NG.
  - The plugin finds the entry in the **Inputs** list by its command (`HDMI 2`, `app:livetv`), so you can
    choose the name freely.
  - An app in the **Inputs** list (`app:netflix`) is reported as an input too.
  - A source that is not in the **Inputs** list is not reported, because the Hub does not accept it.
  - If the device has no **Inputs** list, only `HDMI 1`-`HDMI 4` and `Live TV` are reported.
- **App**: the app on the screen, with the name the TV gives it (`Netflix`, `Home`). If you added the
  app to the **Inputs** list, it is also used for the **Input**.
- While the TV changes from one app to another it can name none for a moment: the last one stays for 3 s.
- After `Disconnect` the plugin connects again.
- **Several LG TVs**: live status works for one TV only, the first LG TV in the device list. The others can
  still be controlled. After a command for another TV, live updates pause until 30 seconds after the last
  command to that TV.
- **Older TVs**: some cannot report whether they are on or off (they do not support `getPowerState`). Their
  power state stays **unknown**, so do not set **State source** to **Plugin** for them. Controlling the TV
  still works.

## Switching inputs while the TV starts

A TV that is still starting drops or ignores an input change. `HDMI 1`-`HDMI 4` therefore read
the TV's current input, switch, and read it again until it shows that input (60 s at most,
checked once more after 4 s). `PowerOff`, `PowerToggle`, `Disconnect`, pairing, app and channel
commands, and remote buttons other than volume and mute end the wait. A short Power-On Delay
on the device is enough.

## Notes

- TLS: the TV's self-signed certificate is accepted on the first connection and its key is
  pinned (`tv-<ip>.pin`); a different key later is refused (delete the file to trust a new one).
- Needs Hub firmware with the shared BearSSL (`libbearssl.so.0`).
- Protocol and manifest as in [aiowebostv](https://github.com/home-assistant-libs/aiowebostv)
  (Apache-2.0); `lg_manifest.h` is generated from its `handshake.py`.
