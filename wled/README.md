# WLED Plugin

Controls [WLED](https://kno.wled.ge) lights over WLED's own WebSocket: no Home Assistant and no
account needed. The same connection tells the Hub what was changed elsewhere, in the WLED app or
with a button on the light. One plugin serves up to 16 lights.

Written for WLED 0.14 and newer.

## Setup

1. Device Studio > Add Device > **WLED Light**. Set the light's address and save. One Hub device per
   light.
2. Set the device's **State source** to the plugin (`"stateSource": "plugin"`) to see on, off, the
   brightness and the colour. In a Combined device `wled` has to be the main plugin for that; its
   commands work in any (one that is not the main plugin gives up its connection an hour after the
   last command).

| Field | Default | What |
|---|---|---|
| `host` | | Address of the light. Give it a fixed address in your router. A host name works when the Hub's DNS server knows it; `.local` names usually do not |
| `port` | 80 | WLED's web port |
| `brightness_step` | 5 | 1 to 100. Percent per press of `BrightnessUp` / `BrightnessDown`, and per repeat while held |

## Commands

| Command | Action |
|---|---|
| `PowerOn` `PowerOff` `PowerToggle` | Power |
| `Brightness` | A slider from 0 to 100 %. 0 switches the light off, any other value switches it on |
| `BrightnessUp` `BrightnessDown` | One step on tap or press, then on every repeat while held. Down stops at 1 %. On a light that is off, Up switches it on as bright as it was, and Down does nothing |
| `White` | A slider from 2000 K (warm) to 6500 K (cold). Switches the light on |
| `Color` | A slider over the colour wheel, 0 to 360 degrees, always in full colour. Switches the light on |
| `Preset` | A list to choose from: Preset 1 to 10, by the preset's number in WLED |
| `Preset1` ... `Preset8` | The same as buttons. They are in the plugin's catalogue: add the ones you need. `PLUGIN:wled:Preset:<number>` reaches every preset up to 250 |
| `PresetNext` `PresetPrevious` | The next or previous preset the light has, round the end |
| `EffectNext` `EffectPrevious` | The next or previous effect, round the end. Effects that need a matrix are left out on a strip |

The plugin needs a Hub with the capabilities `plugin_controls` and `plugin_light_color`. No release up to
4.1.3 has them, and those Hubs refuse to install it. A touchscreen remote draws the sliders and the list once
it has the matching firmware and was synced.

A playlist is a preset in WLED, so the preset commands start it too. A preset is loaded only after
live data (E1.31, DDP, Hyperion) ended.

## How it behaves

- **One connection per light**, kept open. One that drops is made again after a second, then less
  often, up to every 30 s. A light without power does not slow down the others.
- A connection on which WLED says nothing for 1.2 s after a question is made again at once: often only
  that connection hangs, and the new one tells whether the light took the last commands.
- A light that has power again is found within 30 s, or at once when a key is pressed for it.
- **A command succeeds** when the light said something after it that does not contradict it. One that
  was lost, because the light has no power or no memory for it, fails with a reason that a sequence
  step with `stopOnError` sees.
- **Commands wait** up to 3.5 s for a light that is not connected. They are not sent later than that,
  and of a held key only the first step waits. Every command has its answer within 5 s, the time a
  sequence of an activity waits; a sequence that a key starts goes on after 2 s.
- **Presets** are read from the light for a preset command when they were last read more than 10 s
  ago, or when the preset is not among them, **effects** once per connection. Numbers without a
  preset, and the places WLED keeps free for removed effects, are left out.
- After a preset the next command waits until WLED loaded it, usually a fraction of a second and at
  most 2.5 s.
- An effect or a colour goes to the segments that are selected in WLED, or to the main one when none
  is. The first selected one decides what is shown, and whether the light has colours at all: do not
  select segments with and without colours together.
- White and Color set the first colour of the segment. An effect or a palette that brings its own
  colours does not show it: choose the effect Solid to see it as it is.
- A white is mixed from red, green and blue, in the colours WLED itself takes for a number of kelvin.
  Both sliders switch off a white LED of its own, or a warm and a cold one, unless WLED is set to
  calculate it from the colour. A light without red, green and blue refuses them.
- They switch the light on, not a segment that is off by itself.
- WLED takes only a few connections at a time and closes the oldest one when there are more (every
  open WLED page and Home Assistant have one each). The plugin then connects again.
- The plugin reads the Hub's device list once a minute, and at once when a device was saved on a Hub
  that tells its plugins (4.1.3).
- Log: `/tmp/plugins/wled.log`. It names lights by their Hub device id, without their address.

## Device state

| Field | Value |
|---|---|
| `available` | `false` 5 s after the connection was lost. For a light that is switched off at the wall that is 6 to 16 s later, or sooner when a command is sent |
| `power` | `on` or `off`, as the light said: a command shows once WLED confirmed it |
| `level` | The brightness, 0.01 to 1. Null while the light is off |
| `color_temp` | The white, 0 for 2000 K to 1 for 6500 K, when the colour is close to one. Else null, and while the light is off |
| `hue` | The colour, 0 to 1 for 0 to 360 degrees, when it is no such white. Null for black, for a light without colours, and while it is off |

A change is reported within about two seconds (WLED tells of changes once a second, and the Hub takes
one report per second), and everything again every 25 s.

## Not in this plugin

Pale colours, a second colour, palettes and effect speed: a plugin has no control for them. The names of the
presets: the choices of a list are fixed in the plugin's manifest.

## Test

`test_fake_wled.py` runs the plugin against fake WLED controllers and a fake Hub:

```bash
PLUGINS=wled BEARSSL_DIR=../harmony-hub-control/build/tmp/bearssl bash scripts/run_host_tests.sh
```
