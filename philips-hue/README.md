# Philips Hue Plugin for Harmony-NG

Controls Philips Hue lights and groups directly via the local Hue Bridge CLIP v1 REST API over HTTPS (port `443`, BearSSL with Trust-On-First-Use certificate pinning) or HTTP (e.g. port `80`).

## Pairing

1. Enter the Hue Bridge IP address or hostname in the Harmony-NG pairing screen.
2. Press the round link button on top of the Philips Hue Bridge.
3. Click **Pair with Bridge** (or press the link button within 30 seconds after starting pairing).

The plugin polls `POST /api` every 1.5 seconds until the bridge returns an application key, stores it in `plg_data_dir()/key_<host>.txt` (mode `0600`), and pins the bridge's TLS public key in `plg_data_dir()/pin_<host>.txt` on first HTTPS connection. The application key is never logged.

If a bridge's TLS certificate changes, connections are refused until the old `pin_<host>.txt` file is removed.

## Device Configuration

| Field | Type | Default | Description |
|---|---|---|---|
| `host` | string | — | Hue Bridge IPv4 address or hostname (max 63 chars; IPv4 only) |
| `port` | number | `443` | Bridge port (`443` for HTTPS, `80` for HTTP) |
| `use_tls` | boolean | `true` | Enable HTTPS/TLS (always enabled when `port == 443`; explicit `false` uses HTTP on non-443 ports; omitted on non-443 ports defaults to HTTP) |
| `target_type` | string | `"light"` | Target type: `"light"` or `"group"` |
| `target_id` | string | `"1"` | Light or group ID (`"0"` with `"group"` targets all lights) |
| `app_key` | string | — | Optional app key override (leave empty to use the paired key) |
| `brightness_step` | number | `10` | Step size in percent per press/repeat for `BrightnessUp`/`BrightnessDown` |
| `transition_ds` | number | `4` | Transition duration in deciseconds (`10` = 1 second) |

## Commands

### Default Commands
- `PowerOn` — turn light/group on
- `PowerOff` — turn light/group off
- `PowerToggle` — query current state and toggle power
- `Brightness` — slider `0–100%` (supports `by` relative adjustment; `0` turns off)
- `BrightnessUp` / `BrightnessDown` — repeatable brightness step while held
- `BrightnessMin` / `BrightnessMax` — jump to minimum (`bri: 1`) or maximum (`bri: 254`)
- `White` — color temperature slider `2000–6500 K` (supports `by` relative adjustment)
- `Color` — hue slider `0–360°` (`sat: 254`)
- `Alert` — brief visual blink (`{"alert":"select"}`)

### Optional Commands
- `ColorTempWarm` (2700 K / 370 mireds)
- `ColorTempNeutral` (4000 K / 250 mireds)
- `ColorTempCool` (6500 K / 154 mireds)
- `ColorloopOn` / `ColorloopOff`

## State Reporting

The plugin reads the Hub device list via `GET /api/inventory` (up to 16 tracked devices), refreshes immediately on `config_changed` events covering `"devices"`, and polls each device with `stateSource: "plugin"` to report `available`, `power` (`on`/`off`/`unknown`), `level` (`0.0000`–`1.0000`), `color_temp` (`0.0000`–`1.0000` for 2000–6500 K when in `ct` mode), and `hue` (`0.0000`–`1.0000` when in `hs`/`xy` mode).
