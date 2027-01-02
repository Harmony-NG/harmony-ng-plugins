# Kodi Plugin

Control Kodi from Harmony-NG, with live status for power, volume, mute, play status (playing, paused or idle), title,
artist, album and position.

## Setup

1. In Kodi, turn on **Settings > Services > Control > Allow remote control from applications on other
   systems**. Note: this is not secured with a password, not even when Kodi's web server has one: whoever can reach
   the port can control Kodi. Use it on a network you trust.
2. Devices > Add Device > **Kodi** (Plugins section). Set Kodi's address and save.

| Field | Default | What |
|---|---|---|
| `host` | | Address of the box Kodi runs on. A fixed IP address is best |
| `port` | 9090 | Kodi's WebSocket port. Not 8080: that is its web server |

3. In the device settings in Harmony-NG, set the device's **State source** to the plugin.

## Commands

The 22 commands of the Kodi template, with the same names, methods and parameters:

| Commands | What is sent |
|---|---|
| `DirectionUp` `DirectionDown` `DirectionLeft` `DirectionRight` `Select` `Back` | `Input.ButtonEvent` with keymap `R1`, so Kodi's own remote settings count |
| `Home` `Info` `Menu` | `Input.Home`, `Input.Info`, `Input.ContextMenu` |
| `PlayPause` `Stop` `NextTrack` `PreviousTrack` `FastForward` `Rewind` `Subtitles` `OSD` `Fullscreen` | `Input.ExecuteAction` |
| `VolumeUp` `VolumeDown` `Mute` | `Application.SetVolume`, `Application.SetMute` |
| `UpdateLibrary` | `VideoLibrary.Scan` |
| `Refresh` (optional) | Nothing for Kodi: reads its state now |

**Hold an arrow to scroll.** In lists, Kodi scrolls faster the longer you hold it, and stops when you let go.

**Hold a volume key** to keep changing the volume. It stops when you let go.

HTTP and Bluetooth are not in this plugin: those are the Hub's own transports, and the Kodi device template has
them.

## What the Hub gets

| Field | From |
| :--- | :--- |
| `available`, `power` | `true` and `on`: connected, and everything was read. `true` and `off`: Kodi shut the system down, see below. Otherwise `false` and `unknown` |
| `playing` | `playing`, `paused` or `idle`. Unknown (null) for a video that can be a screensaver's, see below |
| `volume`, `muted` | Kodi's own, also when idle. Unknown (null) when the volume keys work on something else, see below |
| `title`, `artist`, `album` | What plays. An episode: its title, with the show as artist. Live TV: the programme, with the channel as artist; without a guide, the channel. At most 127 bytes each |
| `elapsed`, `duration` | In seconds. None for live TV and pictures, and none while something new loads; no `duration` for a stream |

### Power status

| What happens | What you see |
|---|---|
| You turn the box off through Kodi | **Off** right away. If the box still responds after a minute, it changes to **unknown** |
| You turn the box on | **Off** until Kodi is ready, then **on**. If Kodi takes more than 10 seconds to start, you see **unknown** in between |
| You restart the box or Kodi, close Kodi, or put the box to sleep | **Unknown**, then **on** as soon as Kodi is back |
| The connection is lost, for example because of a network problem or a power cut | The last status for 15 seconds, then **unknown** until Kodi is back |

Kodi announces when it shuts the box down. The plugin then shows **off**, and checks that the box no longer responds while
your router still does.

Not every box shuts down, sleeps or restarts in the same way, and some take longer than others. So the power status can
look a little different on your box. If the plugin isn't sure whether your box is on or off, it shows **unknown**.

Good to know:

- While the box is starting, you still see **off**. Wait for **on** before you press a power toggle again.
- If the box is turned off without Kodi, for example by pulling the plug, you see **unknown**, not **off**.
- You also see **unknown** if your router doesn't respond to the check.
- In rare cases **off** can be wrong, for example if the shutdown fails and the box loses its network connection.

### Volume and mute

You see Kodi's own volume. If you use a soundbar or receiver, its volume is not known to Kodi, so it's
**unknown**. Only before you first press a volume or mute key, you may still see Kodi's own value.

### Screensavers

Some screensavers play videos, and the plugin shows those as **idle**, not as playing. If the plugin connects while a
video without a title is already playing, it can't tell whether it's a screensaver, so what's playing is shown as
**unknown**. In rare cases a screensaver may still show as playing, or a video without a title as idle.

### Several players

Video counts most, then music, then pictures, also when it is paused. Music that plays on after a slideshow
ends stays. Between two tracks the old one stays until the new one is completely read, so the state does
not flicker to idle.

## Compatibility

The plugin runs on the Hub. It knows nothing of the box: no chip, maker, model or operating system, and no
code for one of them. What it needs is **Kodi 19 to 22** with port 9090 reachable from the Hub. There is no
check of the version, so an unofficial build is treated as any other Kodi.

**1. Based on Kodi's standard interface** (read in Kodi's source code, and tested against a fake Kodi; for a real one see 3):

- JSON-RPC over the WebSocket on port 9090, without a login.
- The methods `JSONRPC.SetConfiguration`, `JSONRPC.Ping`, `System.GetProperties`, `Application.GetProperties`,
  `Player.GetActivePlayers`, `Player.GetItem` and `Player.GetProperties`, and those of the commands.
- The notifications of players, volume, the screensaver and quitting. Most only make the plugin read Kodi again, so a changed or
  missing detail does little harm. Only those of the screensaver and of quitting count by themselves.

**2. Expected to work, not verified:**

- Every box on CoreELEC's [list of supported devices](https://wiki.coreelec.org/coreelec:devsupported),
  when it runs Kodi 19 to 22: those of Banana Pi, Beelink, BuzzTV, Hardkernel (Odroid), Khadas, Libre
  Computer, Minix, Radxa and Ugoos.
- Unofficial CoreELEC builds, such as P3i.
- LibreELEC, and Kodi on other Linux systems, Windows, macOS and Android.
- Kodi 23 is not a target: it changes notifications.

**3. Tested on a real device:**

| Device | System | Kodi | Result |
|---|---|---|---|
| Ugoos AM6B+ | CoreELEC, P3i build | 21.3 | In part. With a Hub (4.1.3, versions 0.1.0 to 0.1.5): connecting, a restart (unknown), a normal and a slow shutdown (both stay off), turning on again (straight from off to on), the pace of the tries after a refusal, `PowerOn` and a toggle, a film, a screensaver, 7 of the keys, and held arrows in a list, a menu and a film. With a Hub and a soundbar (version 0.1.7): short and held volume keys, a held `Mute`, and held arrows in a list. Without a Hub: connecting, the state of films, no position while a film loads, a restart, an orderly shutdown, and 16 of the 22 commands worked. Volume and mute with a soundbar are unknown, and a screensaver video is idle, as meant. Not tested: a shutdown that fails, sleep (this box offers none), music, live TV |

## How it behaves

- One connection per device, kept open. Next to the notifications it reads everything again every minute
  while something is loaded, every 5 minutes when idle, and every 5 s while winding.
- After 20 s of silence it asks Kodi for a sign of life; without one in 5 s it connects again.
- Without a connection it tries after 1 and 2 s, then every 5 s. A try that nothing answers takes 3 s more. After Kodi said
  that it goes, the first try comes after 10 s.
- The plugin tries to connect more often, for up to a minute, if **one** of these is true:
  1. Harmony-NG (4.1.3 or later) has sent a `PowerOn` command to your Kodi device.
  2. The box responds, but Kodi isn't ready yet.

  It stops as soon as Kodi is connected.
- At most one report in 2 s, and one every 25 s without a change. A shutdown, and the volume after a volume key, do
  not wait for those 2 s, only for the 1.1 s the Hub needs between two reports.
- The Hub tells when its devices were saved (`config_changed`), and the plugin reads them at once. A connection to a
  Kodi whose address did not change stays. This needs Harmony-NG 4.1.3 or later. On older versions the
  plugin reads them once a minute.

## Test

`scripts/run_host_tests.sh` runs `test_fake_kodi.py` against fake Kodis, a fake Hub and a fake router, in these parts:

- `state`: what is reported
- `keys`: the commands, compared with `devices/kodi.json`
- `scroll`: held arrows
- `sound`: what the volume keys work on
- `saver`: screensavers
- `joins`: connecting while a video or screensaver is already playing
- `loading`: a film that is loading
- `config`: a changed device list
- `races`: changes at every point while the state is being read
- `leaving`: quitting and sleep
- `outages`: lost or dead connections
- `retry`: when it tries to connect
- `shutdown`: shutdowns
- `slow`: slow and failed shutdowns
- `wakes`: turning on again after a shutdown

The shutdown parts use shorter times than the real plugin. `test_kodi.c` checks the times of a real build, the
connection attempts on a simulated clock and, where the user has permission, a real echo request.
