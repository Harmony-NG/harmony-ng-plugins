# Zigbee2MQTT Plugin for Harmony-NG

Control Zigbee2MQTT lights, switches, plugs, and covers by **reusing the Hub's built-in MQTT connection** via the Hub's `mqtt_publish` datagram IPC (`HARMONY_HUB_SOCKET`). This plugin does not open its own broker connection, store credentials, or require BearSSL.

Requires **Harmony-NG 4.9.0+** with MQTT enabled and connected in **Hub Settings**.

## Setup & Check

1. Configure and connect MQTT in **Hub Settings** (pointing at the same broker Zigbee2MQTT uses).
2. Add a **Zigbee2MQTT Device** and optionally press **Check MQTT** — the plugin verifies via the Hub's local `/api/status` that `mqtt.v2` is enabled and `mqtt.connected` is `true`.
3. Set `base_topic` (default `zigbee2mqtt`) and `friendly_name` (the Zigbee2MQTT device or group name).

## Configuration Fields

| Field | Default | Notes |
| --- | --- | --- |
| `base_topic` | `zigbee2mqtt` | Leading/trailing `/` are stripped. Wildcards (`+`, `#`), control chars, and `//` are rejected. |
| `friendly_name` | _(required)_ | Zigbee2MQTT device or group friendly name. Wildcards (`+`, `#`), control chars, leading/trailing `/`, and `//` are rejected. |
| `brightness_step` | `10` | Percent per press/repeat for `BrightnessUp` / `BrightnessDown` (`1`–`100`). |
| `transition` | `0` | Transition time in seconds for power/brightness/color commands (`0`–`3600`; `0` omits it). |
| `qos` | `0` | MQTT QoS for published commands (`0` or `1`). |
| `retain` | `false` | Whether to set the MQTT retain flag on published commands. |

## Topic Layout

All commands publish JSON payloads to:

```text
<base_topic>/<friendly_name>/set
```

Topics exceeding 255 bytes, payloads exceeding 2048 bytes, or topics colliding with the Hub's own MQTT base topic are refused.

## Commands

- **Default:**
  - `PowerOn` (`{"state":"ON"}`), `PowerOff` (`{"state":"OFF"}`), `PowerToggle` (`{"state":"TOGGLE"}`)
  - `Brightness` (slider `0`–`100`, `stateField: "level"`, supports `by` delta via native `brightness_step`)
  - `BrightnessUp`, `BrightnessDown` (repeatable while held; sends `{"brightness_step": ±delta}`)
  - `White` (slider `2000`–`6500` K, `stateField: "color_temp"`, supports `by` delta when last value is known)
  - `Color` (slider `0`–`360`, `stateField: "hue"`; sends `{"state":"ON","color":{"hue":deg,"saturation":100}}`)
- **Optional:**
  - `BrightnessMin` (`brightness: 1`), `BrightnessMax` (`brightness: 254`)
  - `ColorTempWarm` (`2700 K` / `370 mireds`), `ColorTempNeutral` (`4000 K` / `250 mireds`), `ColorTempCool` (`6500 K` / `154 mireds`)
  - `Blink` (`{"effect":"blink"}`), `Breathe` (`{"effect":"breathe"}`)
  - `Open` (`{"state":"OPEN"}`), `Close` (`{"state":"CLOSE"}`), `StopCover` (`{"state":"STOP"}`)

`transition` is omitted for `Blink`, `Breathe`, `Open`, `Close`, and `StopCover`.

## State Reporting & Limits

- **With `plugin_mqtt_subscribe` (Harmony-NG PR #1502+):** The plugin tracks up to **32** devices, subscribes through the Hub's MQTT connection to `<base_topic>/<friendly_name>` and `<base_topic>/bridge/state` (deduplicated per base topic, up to 48 total subscriptions), and listens for forwarded `mqtt_message` events. Confirmed devices report live `available` (tied to `mqtt.connected` and `bridge/state`), `power` (`on`/`off`/`unknown`), `level`, `color_temp`, and `hue` without `"assumed": true`. Subscriptions are updated on `config_changed` and cleaned up on shutdown (`mqtt_unsubscribe_all`).
- **Without `plugin_mqtt_subscribe` (Harmony-NG 4.9.0 publish-only IPC):** The plugin falls back automatically (also up to **32** devices) with:
  - `available`: `true` when the Hub reports `mqtt.connected: true` and `mqtt.v2: true`, else `false`.
  - `assumed`: `true`
  - `power`: `"unknown"` (so the activity engine never relies on unconfirmed power state)
  - `level` / `color_temp` / `hue`: last-sent values normalized to `0.0`–`1.0` (`color_temp` and `hue` are mutually exclusive; `null` when unknown or unavailable).
- `White` with a `by` delta makes no change and replies with an error when no color temperature is known.
