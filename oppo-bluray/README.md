# OPPO / Magnetar Blu-ray IP Control (`oppo-bluray`)

TCP/IP network control and live two-way power state plugin for **Harmony-NG** (`v4-time64` and Linux) supporting **OPPO Digital** and **Magnetar** Blu-ray players.

## Supported Players & Protocols

| Brand / Model Series | TCP Port | Protocol Format | Testing Status |
| --- | --- | --- | --- |
| **OPPO UDP-203 / UDP-205** | `23` | `#CODE\r` | Tested on physical hardware (OPPO UDP-203) |
| **OPPO BDP-103 / BDP-103D / BDP-105 / BDP-105D** | `48360` | `REMOTE CODE` (no line ending) | Untested on physical hardware |
| **OPPO BDP-93 / BDP-95** | `48360` | `REMOTE CODE` (no line ending) | Untested on physical hardware |
| **OPPO BDP-83 / BDP-83SE** | `19999` | `REMOTE CODE` (no line ending) | Untested on physical hardware |
| **Magnetar UDP800 / UDP900** | `8102` | `#CODE\r\n` + Wake-on-LAN | Untested on physical hardware |

## Prerequisites & Connection Notes

- **Static IP / DHCP Reservation:** Assign a static IP address to the player in your router so Harmony-NG can reconnect reliably.
- **Quick Start / Network Standby:** Enable **Network Control** and **Quick Start** / **Network Standby** in the player's Network Setup menu so the player stays reachable over TCP while powered off.
- **Magnetar PowerOn & Wake-on-LAN:** Magnetar players drop off the network in standby. The plugin learns the player's MAC address automatically while powered on (or uses the optional `mac` config field), sends a Wake-on-LAN packet on `PowerOn`, and retries `PON` every second for up to 60 seconds. *(Note: Older Magnetar UDP900 units may not support network wake and require infrared for `PowerOn`.)*
- **Single TCP Connection Limit:** OPPO and Magnetar players only accept one active TCP control client at a time. While this plugin holds its connection open, other apps or integrations (such as Home Assistant or the mobile app) cannot connect simultaneously.

## Configuration Fields
-- `host` (required): Player IPv4 address (for example, `192.168.1.50`).
-- `port` (required): TCP control port (`23`, `48360`, `19999`, or `8102`).
-- `mac` (optional): Player MAC address (`AA:BB:CC:DD:EE:FF`) for Wake-on-LAN; auto-learned after the first successful connection.

## Live Two-Way Power State (`v1.1.0`)

- **Plugin State Reporting:** When a device has **State Source** set to **Plugin** (`"stateSource": "plugin"`), the plugin monitors `#QPW` responses (`@OK ON` / `@OK OFF`) during initial connect, after power commands, on external infrared `command_sent` events, and during the 15-second idle keep-alive poll.
- **Real-Time Sync:** Power state (`"on"` / `"off"`) and availability (`true` / `false`) are reported directly to the Hub so remotes and the Web UI stay synchronized even when the player is switched on or off from its front panel or physical remote.
- **Upgrading Existing `v1.0.0` Devices:** If you already configured an `oppo-bluray` device under `v1.0.0`, open that device in the Hub Web UI / Device Studio and set its **State Source** to **Plugin** to enable live two-way power state reporting.

## Supported Commands

Any arbitrary 3-letter uppercase OPPO/Magnetar protocol code (such as `ZOM` or `PUP`) can also be passed directly as a command name (for example, `PLUGIN:oppo-bluray:ZOM`).

| Command Name | Code |  | Command Name | Code |
| --- | --- | --- | --- | --- |
| `PowerOn` | `PON` |  | `Setup` | `SET` |
| `PowerOff` | `POF` |  | `VolumeUp` | `VUP` |
| `PowerToggle` | `POW` |  | `VolumeDown` | `VDN` |
| `Play` | `PLA` |  | `Mute` | `MUT` |
| `Pause` | `PAU` |  | `Input` | `INP` |
| `Stop` | `STP` |  | `Resolution` | `HDM` |
| `Next` | `NXT` |  | `HDR` | `HDR` |
| `Previous` | `PRE` |  | `Dimmer` | `DIM` |
| `FastForward` | `FWD` |  | `PureAudio` | `PUR` |
| `Rewind` | `REV` |  | `Red` | `RED` |
| `Eject` | `EJT` |  | `Green` | `GRN` |
| `Home` | `HOM` |  | `Yellow` | `YLW` |
| `TopMenu` | `TTL` |  | `Blue` | `BLU` |
| `PopUpMenu` | `MNU` |  | `Number0` | `NU0` |
| `Return` | `RET` |  | `Number1` | `NU1` |
| `DirectionUp` | `NUP` |  | `Number2` | `NU2` |
| `DirectionDown` | `NDN` |  | `Number3` | `NU3` |
| `DirectionLeft` | `NLT` |  | `Number4` | `NU4` |
| `DirectionRight` | `NRT` |  | `Number5` | `NU5` |
| `Select` | `SEL` |  | `Number6` | `NU6` |
| `Info` | `OSD` |  | `Number7` | `NU7` |
| `Audio` | `AUD` |  | `Number8` | `NU8` |
| `Subtitle` | `SUB` |  | `Number9` | `NU9` |
