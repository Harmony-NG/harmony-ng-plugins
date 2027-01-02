# Zigbee2MQTT Plugin

Controls Zigbee2MQTT lights, switches, plugs and covers directly over MQTT 3.1.1 (plain TCP or TLS)
without Home Assistant. One plugin manages up to 32 Hub devices across up to 8 MQTT brokers; devices
on the same broker share a single connection.

## Setup

1. Device Studio > Add Device > **Zigbee2MQTT Device**.
2. Enter the MQTT broker `host` (and `port`, `username`, `password`, or `use_tls` if needed), plus the
   Zigbee2MQTT `base_topic` and the device/group `friendly_name`.
3. Optionally press **Test Connection** to verify broker reachability and credentials.
4. Set **State source** to the plugin (`"stateSource": "plugin"`) to track `available` and `power`
   from MQTT state messages and `<base_topic>/bridge/state`.

| Field | Default | Description |
|---|---|---|
| `host` | | MQTT broker IP address or hostname |
| `port` | `1883` | MQTT broker port (`8883` automatically enables TLS) |
| `use_tls` | `false` | Connect over TLS (auto-enabled when `port` is `8883`) |
| `username` | | Optional MQTT username |
| `password` | | Optional MQTT password (never logged or written to status files) |
| `base_topic` | `"zigbee2mqtt"` | Zigbee2MQTT MQTT base topic |
| `friendly_name` | | Zigbee2MQTT device or group friendly name (e.g. `"Living Room Lamp"`) |
| `brightness_step` | `10` | Percent step (1–100) for `BrightnessUp` / `BrightnessDown` |
| `transition` | `0` | Transition duration in seconds (`0` omits `"transition"`) |

## Commands

### Default commands

| Command | Payload published to `<base_topic>/<friendly_name>/set` |
|---|---|
| `PowerOn` | `{"state":"ON"}` |
| `PowerOff` | `{"state":"OFF"}` |
| `PowerToggle` | `{"state":"TOGGLE"}` |
| `Brightness` | Slider 0–100 % (supports `"by"` delta). `0` sends `{"state":"OFF"}`; >0 sends `{"state":"ON","brightness":1..254}` |
| `BrightnessUp` / `BrightnessDown` | Repeatable while held; sends `{"brightness_step":±round(step*254/100)}` |
| `White` | Slider 2000–6500 K (supports `"by"` delta); sends `{"state":"ON","color_temp":153..500}` |
| `Color` | Slider 0–360°; sends `{"state":"ON","color":{"hue":deg,"saturation":100}}` |

When `transition > 0`, `"transition":<seconds>` is included on power, brightness, white, and color payloads.

### Optional commands

`BrightnessMin`, `BrightnessMax`, `ColorTempWarm` (370 mireds), `ColorTempNeutral` (250 mireds),
`ColorTempCool` (153 mireds), `Blink` (`{"effect":"blink"}`), `Breathe` (`{"effect":"breathe"}`),
`Open` (`{"state":"OPEN"}`), `Close` (`{"state":"CLOSE"}`), `StopCover` (`{"state":"STOP"}`).

## Topic layout

- **Subscribe**: `<base_topic>/<friendly_name>` and `<base_topic>/bridge/state` (QoS 0).
- **Publish**: `<base_topic>/<friendly_name>/set` (QoS 0).
- Both plain (`online`/`offline`) and JSON (`{"state":"online"}`) bridge state payloads are accepted.
- Incoming QoS 1 `PUBLISH` messages are acknowledged with `PUBACK`.

## TLS and key pinning

TLS uses the Hub's shared `libbearssl.so.0` with trust-on-first-use (TOFU) public key pinning.
Each broker's pinned SHA-256 key fingerprint is stored in `HARMONY_PLUGIN_DATA/pin-<host>-<port>`
(`/data/harmony/plugin-data/zigbee2mqtt/` on the Hub). If a broker presents a different key later, the
connection is refused; remove its pin file to trust a rotated certificate.

## Testing

```sh
BEARSSL_DIR=/path/to/bearssl WORK=/tmp/hnp_test_z2m PLUGINS=zigbee2mqtt ./scripts/run_host_tests.sh
```
