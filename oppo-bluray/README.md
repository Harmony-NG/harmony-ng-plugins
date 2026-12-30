# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control plugin for **Harmony-NG** (`v4-time64` and Linux platforms) supporting **OPPO Digital** and **Magnetar** Blu-ray players.

## Supported Hardware & Default Ports

| Brand / Model Series | TCP Port | Wire Format | Testing Status |
| :--- | :--- | :--- | :--- |
| **OPPO UDP-203 / UDP-205** | `23` | `#<CODE>\r` | Tested on physical UDP-203 |
| **OPPO BDP-103 / BDP-105 / BDP-93 / BDP-95** | `48360` | `REMOTE <CODE>` (no line end) | Untested on physical hardware |
| **OPPO BDP-83 / BDP-83SE** | `19999` | `REMOTE <CODE>` (no line end) | Untested on physical hardware |
| **Magnetar UDP800 / UDP900** | `8102` | `#<CODE>\r\n` | Untested on physical hardware |

## Player Network Setup

1. **Static IP / DHCP Reservation.** Assign a static IP address to the player in your router so Harmony-NG can reconnect reliably.
2. **Enable Network Control & Quick Start / Network Standby.** Every OPPO and Magnetar player requires **Quick Start** or **Network Standby** (plus **Network Control** where present) enabled in the player's network settings to remain reachable over TCP while in standby.
3. **Magnetar Cold Wake (`PowerOn`).** Magnetar players drop off the network in standby unless woken via Wake-on-LAN. The plugin automatically learns the player's MAC address while connected (or you can enter `mac` manually in Device Studio) and sends a Wake-on-LAN packet followed by `#PON\r\n` retries when `PowerOn` is triggered while offline. Note that some older Magnetar UDP900 units do not support network wake-on-LAN and require infrared for `PowerOn`.
4. **Single TCP Connection Limit.** OPPO and Magnetar players accept only **one** active TCP control session at a time. Because `oppo-bluray` maintains a persistent connection with an idle keep-alive (`#QPW` / `REMOTE QPW`), another integration (such as Home Assistant or a mobile control app) cannot control the player over TCP simultaneously.

## Configuration Fields

* **`host`** (required): Player IPv4 address (for example, `192.168.1.50`).
* **`port`** (required): TCP control port (`23`, `48360`, `19999`, or `8102`).
* **`mac`** (optional): Player MAC address (`AA:BB:CC:DD:EE:FF`) for Wake-on-LAN; auto-learned after the first successful connection.

## Supported Commands

Any three-character OPPO/Magnetar protocol code (such as `ZOM`, `PUP`, `SHF`, or `RPT`) is also accepted directly as a command name (for example, `PLUGIN:oppo-bluray:ZOM`).

| Command Name | Code | Command Name | Code |
| :--- | :--- | :--- | :--- |
| `PowerOn` | `PON` | `Select` | `SEL` |
| `PowerOff` | `POF` | `Info` | `OSD` |
| `PowerToggle` | `POW` | `Audio` | `AUD` |
| `Play` | `PLA` | `Subtitle` | `SUB` |
| `Pause` | `PAU` | `Setup` | `SET` |
| `Stop` | `STP` | `VolumeUp` | `VUP` |
| `Next` | `NXT` | `VolumeDown` | `VDN` |
| `Previous` | `PRE` | `Mute` | `MUT` |
| `FastForward` | `FWD` | `Input` | `SRC` |
| `Rewind` | `REV` | `Resolution` | `HDM` |
| `Eject` | `EJT` | `HDR` | `HDR` |
| `Home` | `HOM` | `Dimmer` | `DIM` |
| `TopMenu` | `TTL` | `PureAudio` | `PUR` |
| `PopUpMenu` | `MNU` | `Red` | `RED` |
| `Return` | `RET` | `Green` | `GRN` |
| `DirectionUp` | `NUP` | `Yellow` | `YLW` |
| `DirectionDown` | `NDN` | `Blue` | `BLU` |
| `DirectionLeft` | `NLT` | `Number0`–`Number9` | `NU0`–`NU9` |
| `DirectionRight` | `NRT` | | |
