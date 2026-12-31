# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control and live two-way power state plugin for **Harmony-NG** (`v4-time64` and Linux) supporting **OPPO Digital** and **Magnetar** Blu-ray players.

## Supported Players & Wire Protocols

- **OPPO UDP-203 / UDP-205** — TCP port `23` (`#<CODE>\r` framing). Tested on physical hardware (OPPO UDP-203) with **Network Standby** enabled.
- **OPPO BDP-103 / BDP-103D / BDP-105 / BDP-105D** — TCP port `48360` (`REMOTE <CODE>` framing, no line ending). Untested on physical hardware.
- **OPPO BDP-93 / BDP-95** — TCP port `48360` (`REMOTE <CODE>` framing, no line ending). Untested on physical hardware.
- **OPPO BDP-83 / BDP-83SE** — TCP port `19999` (`REMOTE <CODE>` framing, no line ending). Untested on physical hardware.
- **Magnetar UDP800 / UDP900** — TCP port `8102` (`#<CODE>\r\n` framing + Wake-on-LAN). Untested on physical hardware.

## Prerequisites & Connection Notes

- **Quick Start / Network Standby:** Enable **Network Control** and **Quick Start** / **Network Standby** in the player's Network Setup menu so the player stays reachable over TCP while powered off.
- **Magnetar PowerOn & Wake-on-LAN:** Magnetar players drop off the network in standby. The plugin learns the player's MAC address automatically while powered on (or uses the optional `mac` config field), sends a Wake-on-LAN packet on `PowerOn`, and retries `PON` every second for up to 60 seconds. *(Note: Older Magnetar UDP900 units may not support network wake and require infrared for `PowerOn`.)*
- **Single TCP Connection Limit:** OPPO and Magnetar players only accept one active TCP control client at a time. While this plugin holds its connection open, other apps or integrations (such as Home Assistant or the mobile app) cannot connect simultaneously.

## Live Two-Way Power State (`v1.1.0`)

- When a device has **State Source** set to **Plugin** (`"stateSource": "plugin"`), the plugin monitors `#QPW` responses (`@OK ON` / `@OK OFF`) during initial connect, after power commands, on external infrared `command_sent` events, and during the 15-second idle keep-alive poll.
- Power state (`"on"` / `"off"`) and availability (`true` / `"false"`) are reported directly to the Hub so remotes and the Web UI stay synchronized even when the player is toggled from its front panel or physical remote.
- **Upgrading from `v1.0.0`:** If you already configured an OPPO or Magnetar device under `v1.0.0`, open that device in the Hub Web UI / Device Studio and set its **State Source** to **Plugin** (`"stateSource": "plugin"`) so it begins receiving live power state updates immediately.

## Supported Commands

All 46 standard commands are supported (`PowerOn` -> `PON`, `PowerOff` -> `POF`, `PowerToggle` -> `POW`, `Play` -> `PLA`, `Pause` -> `PAU`, `Stop` -> `STP`, `Next` -> `NXT`, `Previous` -> `PRE`, `FastForward` -> `FWD`, `Rewind` -> `REV`, `Eject` -> `EJT`, `Home` -> `HOM`, `TopMenu` -> `TTL`, `PopUpMenu` -> `MNU`, `Return` -> `RET`, `DirectionUp` -> `NUP`, `DirectionDown` -> `NDN`, `DirectionLeft` -> `NLT`, `DirectionRight` -> `NRT`, `Select` -> `SEL`, `Info` -> `OSD`, `Audio` -> `AUD`, `Subtitle` -> `SUB`, `Setup` -> `SET`, `VolumeUp` -> `VUP`, `VolumeDown` -> `VDN`, `Mute` -> `MUT`, `Input` -> `INP`, `Resolution` -> `HDM`, `HDR` -> `HDR`, `Dimmer` -> `DIM`, `PureAudio` -> `PUR`, `Red` -> `RED`, `Green` -> `GRN`, `Yellow` -> `YLW`, `Blue` -> `BLU`, and `Number0`–`Number9` -> `NU0`–`NU9`). Any arbitrary 3-letter uppercase OPPO/Magnetar protocol code (such as `ZOM` or `PUP`) can also be passed directly as a command name.
