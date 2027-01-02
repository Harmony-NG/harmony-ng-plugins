# Chromecast Audio Plugin

Controls Google Cast / Chromecast Audio devices on your local network using the native **CASTV2** protocol over TLS (default port `8009`).

> **Security note:** Because Cast devices rotate self-signed certificates periodically, TLS certificates are not verified or pinned; on an untrusted LAN, a man-in-the-middle attacker could impersonate a Cast device.

## Usage

1. Install the plugin on Harmony-NG (`4.2.0` or later).
2. Add a **Chromecast Audio** device and enter its IP address or hostname.
3. Optionally press **Check** to verify CASTV2 connectivity (timeout `1–30` s, default `8` s).

## Configuration Fields

| Field | Type | Default | Valid Range | Description |
|---|---|---|---|---|
| `host` | string | — | 1–63 chars | IPv4 address or hostname of the Cast device (IPv4 resolution only) |
| `port` | number | `8009` | `1–65535` | CASTV2 TLS port |
| `volume_step` | number | `5` | `1–50` | Volume step (%) per press and per repeat while held |
| `seek_step` | number | `10` | `1–300` | Seek step (seconds) per press and per repeat while held |
| `max_volume` | number | `100` | `0–100` | Maximum allowed volume |

## Commands

- **Volume:** `VolumeUp`, `VolumeDown` (repeatable while held), `SetVolume` (`0–100` slider, also supports relative `"by"` JSON delta)
- **Mute:** `MuteToggle`, `MuteOn`, `MuteOff`
- **Playback:** `PlayPause`, `Play`, `Pause`, `Stop`
- **Queue:** `Next`, `Previous`
- **Seek:** `SeekForward`, `SeekBack`, `Rewind`, `FastForward` (repeatable while held)
- **App / Power:** `StopApp`, `PowerOff` (stops the active Cast session)

## State Reporting

When `stateSource` is set to `plugin`, the plugin maintains persistent CASTV2 connections (up to 8 devices) and reports `available`, `power`, `volume`, `muted`, `playing` (`playing`/`paused`/`idle`), and `app`. On Hubs advertising `device_state_media`, it also reports `title`, `artist`, `album`, `elapsed`, and `duration`.

## TLS Note

Cast devices rotate their self-signed TLS certificates periodically. Like the `wiim` plugin, this plugin connects via BearSSL (`libbearssl.so.0` / `common/tls.h`) with `pin_path = NULL` (no certificate pinning) so certificate rotation does not break local LAN control.
