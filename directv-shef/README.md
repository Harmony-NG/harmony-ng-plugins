# DIRECTV SHEF Plugin for Harmony-NG (`directv-shef`)

Local network control, direct channel tuning, Genie multi-room client routing, and live Now Playing (`device_state_media` / Now Playing v2) reporting for **DIRECTV** receivers over the **SHEF 2.5** HTTP protocol (port `8080`), with zero cloud dependencies.

Requires Harmony-NG **`4.0.1+`** (`min_harmony_version: "4.0.1"`, `platform: "v4-time64"`).

---

## Supported Hardware

| Family | Models | Notes |
| :--- | :--- | :--- |
| **Genie 2 Server + Clients** | `HS17` + `C31`, `C41`, `C41W`, `C51`, `C61`, `C61K`, `C71KW` (Gemini) | Set `client_addr` to the client's 12-character MAC address (with or without colons) to target a specific room/client through the server's IP. Note that headless `HS17` (`clientAddr=0`) returns HTTP 500 on `/tv/getTuned`; power state still tracks via `/info/mode`. |
| **Genie DVR + Genie Mini** | `HR34`, `HR44`, `HR54` + Genie Mini clients | Leave `client_addr` empty (or `0`) for the main Genie DVR, or enter a Genie Mini's `clientAddr` to control that client. |
| **Standalone HD / DVR Receivers** | `H21`, `H23`, `H24`, `H25`, `HR20`–`HR24`, `H44` (including commercial/DTV modes) | Leave `client_addr` empty (`""` or `"0"`). No `clientAddr` query parameter is sent. |

---

## Enabling External Device Access on DIRECTV

Before adding the receiver in Harmony-NG, enable SHEF local network access on your DIRECTV receiver:

1. Press **Menu** on the DIRECTV remote.
2. Go to **Settings → Whole-Home → External Device**.
3. Set:
   - **External Access**: **Allow**
   - **Current Program**: **Allow**
   - **Recordings**: **Allow**

Assign the receiver (or HS17/HR54 server) a static DHCP lease on your router so its IP address does not change.

### Configuration Fields

| Field | Key | Default | Description |
| :--- | :--- | :--- | :--- |
| **IP Address** | `host` | — | Receiver or Genie server IPv4 address / hostname. |
| **SHEF Port** | `port` | `8080` | SHEF HTTP port (default `8080`). |
| **Client Address** | `client_addr` | `""` | Optional 12-hex-digit MAC of a Genie Mini / Gemini client (colons are stripped automatically, e.g. `ac:91:9b:15:f8:71` → `AC919B15F871`). Leave blank or `0` for standalone/main receivers. |

Use **Discover** (`start_pair`) in the Harmony-NG Web UI to query `/info/getVersion` and `/info/getLocations`, confirming the receiver's SHEF version (`2.5`) and listing every connected Genie client name and `clientAddr` (for example, `LIVING RM DTV` → `AC919B15F871`). `client_addr` is intentionally left blank so you can keep it empty for standalone or main Genie DVR receivers (`HR34`/`HR44`/`HR54`), or copy a Genie Mini / Gemini address from the listed rooms.

---

## SHEF Command Reference

Command names and endpoints follow the [DIRECTV SHEF Command Set (DTV-MD-0359)](https://github.com/mikecarlton/directv-control). All default commands use `PLUGIN:directv-shef:<command>` and map to `/remote/processKey` with `hold=keyPress` (HS17 / C71KW Gemini clients auto-repeat or double-trigger on `keyDown`/`keyUp` during a single tap). One-shot keys (`Select`, `Guide`, `Menu`, `Back`, `Exit`, digits, power, transport, `Tune:...`) act once on `tap`/`press` and ignore `repeat`/`release`; repeatable navigation, channel, and seek keys (`DirectionUp`/`Down`/`Left`/`Right`, `ChannelUp`/`Down`, `Rewind`/`FastForward`) send `keyPress` per Hub repeat datagram.

### Standard Remote Keys (44 Default Commands)

| Category | Harmony Command | SHEF `key` | Notes |
| :--- | :--- | :--- | :--- |
| **Power** | `PowerToggle` | `power` | Toggles receiver/client power |
| | `PowerOn` | `poweron` | Discrete power on |
| | `PowerOff` | `poweroff` | Discrete power off |
| **Navigation** | `DirectionUp` | `up` | Repeats while held (`keyPress` per repeat) |
| | `DirectionDown` | `down` | Repeats while held (`keyPress` per repeat) |
| | `DirectionLeft` | `left` | Repeats while held (`keyPress` per repeat) |
| | `DirectionRight` | `right` | Repeats while held (`keyPress` per repeat) |
| | `Select` | `select` | Confirm / OK |
| | `Menu` | `menu` | Main menu |
| | `Back` | `back` | Previous screen |
| | `Exit` | `exit` | Exit to live TV |
| **Guide & DVR** | `Guide` | `guide` | Program guide |
| | `Info` | `info` | Program info banner |
| | `List` | `list` | Recorded playlist / DVR list |
| | `Active` | `active` | Active / interactive menu |
| **Transport** | `Play` | `play` | Play |
| | `Pause` | `pause` | Pause |
| | `PlayPause` | `play` / `pause` | Toggles play/pause (`play` when `"paused"`, `pause` otherwise) |
| | `Stop` | `stop` | Stop |
| | `Rewind` | `rew` | Rewind |
| | `FastForward` | `ffwd` | Fast forward |
| | `Record` | `record` | Record current program |
| | `Replay` | `replay` | Instant replay (skip back) |
| | `Advance` | `advance` | 30-second advance (skip forward) |
| **Channel & Display** | `ChannelUp` | `chanup` | Channel / page up |
| | `ChannelDown` | `chandown` | Channel / page down |
| | `ChannelPrev` | `prev` | Return to previous channel |
| | `Format` | `format` | Aspect ratio / video format |
| **Color Keys** | `Red` | `red` | Red soft key |
| | `Green` | `green` | Green soft key |
| | `Yellow` | `yellow` | Yellow soft key |
| | `Blue` | `blue` | Blue soft key |
| **Number Pad** | `Number0` – `Number9` | `0` – `9` | Digits 0–9 |
| | `Dash` | `dash` | Subchannel separator (`-`) |
| | `Enter` | `enter` | Confirm channel entry |

### Dynamic Commands

| Command Format | SHEF Endpoint | Example |
| :--- | :--- | :--- |
| `Tune:<major>` | `/tv/tune?major=<major>` | `Tune:231` tunes directly to channel `231`. |
| `Tune:<major>-<minor>` | `/tv/tune?major=<major>&minor=<minor>` | `Tune:4-1` tunes directly to subchannel `4-1`. |
| `Key:<raw>` | `/remote/processKey?key=<raw>&hold=...` | Sends any raw SHEF key name directly. |

---

## Live Metadata, Now Playing v2 & Hub Events

### `device_state_media` & Now Playing v2 (`capabilities: ["media_source"]`)

When the device's **State source** is set to **Plugin** in Harmony-NG, `directv-shef` polls `/info/mode` and `/tv/getTuned` (aborting any in-flight poll immediately if a button command arrives so remote responsiveness is never delayed) and reports live state over `HARMONY_HUB_SOCKET`:

| Harmony Field | Standby (`mode: 1`) | Active (`mode: 0`) | Offline / Unreachable |
| :--- | :--- | :--- | :--- |
| `available` | `true` | `true` | `false` |
| `power` | `"off"` | `"on"` | `"unknown"` |
| `playing` | `"idle"` | `"playing"` (or `null` when unwatched in Now Playing v2) | `null` |
| `app` (≤ 32 bytes) | `null` | Channel & callsign (e.g. `206 ESPNHD`, or `4-2 KNBC-DT2`; `minor: 65535` is omitted) | `null` |
| `title` (≤ 127 bytes) | `null` | Program `title`, or `null` when SHEF `title` is empty (never duplicated from `app`) | `null` |
| `artist` (≤ 127 bytes) | `null` | `episodeTitle` (with channel/recording fallback when `episodeTitle` is empty) | `null` |
| `album` (≤ 127 bytes) | `null` | Recording status / network / channel context | `null` |
| `elapsed` | `null` | Validated playback position in seconds | `null` |
| `duration` | `null` | Program `duration` in seconds | `null` |
| `controls` (Now Playing v2) | `null` | `["Play", "Pause", "PlayPause", "Stop", "Previous", "Next"]` when watched | `null` |

- **Now Playing v2 (`now_playing` capability + `media_watch`):** On Hubs advertising `"now_playing"` in `GET /api/status`, the plugin uses adaptive `media_watch` polling. While unwatched (`active: false` or before `media_watch`), it sends lightweight `available` / `power` heartbeats without inventing media state (`title`, `artist`, `playing`, and `controls` stay `null`). When `media_watch` arrives with `active: true`, it immediately polls `/tv/getTuned` and emits live metadata plus standard `controls` (`Play` → `play`, `Pause` → `pause`, `PlayPause` → `pause`, `Stop` → `stop`, `Previous` → `replay`, `Next` → `advance`, including marked `"control"` datagrams). When `media_watch` flips back to `active: false`, media fields and `controls` are cleared while keeping `available: true` and `power: "on"`.
- **Seamless fallback on v4.1.0 Hubs:** When `GET /api/status` does not advertise `"now_playing"`, the plugin automatically falls back to standard `device_state_media` reporting on `poll_interval`.
- **Sanitization, empty-title & elapsed anti-churn:**
  - Empty `title` from SHEF is emitted as `null` (never duplicated from `app`).
  - C0 (`0x00`–`0x1F`) and C1 (`0x7F`–`0x9F`) control characters are stripped and runs of whitespace are collapsed before UTF-8 safe truncation.
  - Elapsed anti-churn suppresses redundant state datagrams during smooth `1 s/s` playback progression, while seeks/jumps (e.g., `+120 s` or channel changes) emit an immediate state update.
  - **HS17 `offset > duration` quirk:** DIRECTV HS17 servers sometimes report a bogus `offset` exceeding `duration` on live TV (for example, `offset: 41853` on a `7200`-second program). The plugin detects `offset > duration` and discards the invalid `offset` (computing from `startTime` when valid or reporting `null`) instead of showing corrupt progress on the remote.

### Hub-Pushed `events` (`config_changed`, `command_sent`)

`manifest.json` subscribes to `"events": ["config_changed", "command_sent"]` when `HARMONY_EVENTS` is advertised by the Hub:
- **`config_changed`:** Refreshes `GET /api/inventory` immediately when device configuration changes (`files` includes `"devices"`) instead of waiting 30–60 s. When all `directv-shef` devices are removed, the plugin emits a single empty `{"states": []}` report.
- **`command_sent`:** Parsed via top-level `event` inspection so nested `"command"` payloads from IR or other plugins are safely ignored and never re-dispatched to SHEF receivers.

---

## Combining with `android-tv` on a C71KW Gemini

The **DIRECTV C71KW (Gemini)** runs Android TV for streaming apps (Netflix, YouTube, Prime Video, etc.) while Live TV, DVR playback, channel tuning, and client power state are exposed through the **HS17 Genie 2** SHEF server using the Gemini's `client_addr`.

To control both in a single Harmony-NG device:

1. Create a **`Combined`** device in Harmony-NG.
2. Add **`directv-shef` as the first (primary) plugin** on the Combined device — a Combined device takes its state only from its first (primary) plugin, so putting `android-tv` first causes `directv-shef` to report no state for that device. Add your `directv-shef` commands (`Guide`, `List`, `Record`, `ChannelUp`/`ChannelDown`, `Tune:...`, `Number0`–`Number9`, DVR transport) using the HS17 IP and the Gemini's `client_addr`, and set **State source** to `directv-shef` for live TV Now Playing metadata and power state.
3. Add **`android-tv`** second for streaming app launches (`app:netflix`, `app:youtube`), Google Assistant / Search, and Android TV Home/Back when using third-party apps.

---

## Storage Footprint & Hub Compatibility

- **Zero flash wear:** All sockets and pairing status files live under `/tmp/plugins/`.
- **Compact footprint & flash/RAM optimization:** Single static-free C binary linked against the Hub's shared uClibc-ng (`manifest.json` < 32 KB, total unpacked plugin well below the 500 KB Hub limit). Hub MIPS builds pass `-no-pie -Wl,-z,max-page-size=4096` to minimize ELF page alignment padding in flash and RAM.
- **Hub platform compatibility (`v4-time64` only):**
  - Requires **`min_harmony_version: "4.0.1"`** and **`platform: "v4-time64"`** (Bootlin 2026.08-1, uClibc-ng 1.0.59, 64-bit `time_t`): install `directv-shef-v4-time64.tar.gz`.
  - Legacy **`v4`** (32-bit `time_t`, Bootlin 2017.05) is retired and no longer supported or packaged.

---

## Building, Testing & Installing

### Host Build, ASan & Automated Tests (Linux / WSL)

```bash
PLUGINS=directv-shef BEARSSL_DIR=/path/to/bearssl bash scripts/run_host_tests.sh
```

Or run the mock SHEF 2.5 + mock Hub + `scripts/fake_hub.py` suite directly:

```bash
gcc -std=c99 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Icommon directv-shef/directv_shef.c -o /tmp/directv_shef_host
python3 directv-shef/test_directv_shef.py /tmp/directv_shef_host
```

### Cross-Compiling & Packaging for Harmony-NG Hub

```bash
PLUGINS=directv-shef bash build_plugins.sh
```

This builds `directv-shef/bin/directv_shef` (`v4-time64`, compiled with `-no-pie -Wl,-z,max-page-size=4096`) and packages `dist/directv-shef-plugin-v4-time64.tar.gz`.

### Installing via Harmony-NG Web UI

1. Open the Harmony-NG Hub Web UI in your browser (`4.0.1+`, `v4-time64`).
2. Navigate to **Settings → Plugins** and install **DIRECTV IP Control (SHEF)** from the marketplace (or upload `dist/directv-shef-plugin-v4-time64.tar.gz`).
3. Add a new **DIRECTV Receiver / Genie Client** device, enter its IP address (and optional `client_addr`), click **Discover** (`start_pair`) to verify connectivity and discover Genie clients, and set **State source** to **Plugin** to enable live Now Playing reporting.
