# Nintendo Switch / Switch 2 (Pro Controller) (`switch-pro`)

Control a Nintendo Switch or Nintendo Switch 2 over Classic Bluetooth. The Hub pairs with the
console as a Switch Pro Controller (VID `0x057E`, PID `0x2009`, CoD `0x002508`) and sends full
D-pad, face, shoulder, trigger, stick click, SL/SR, Plus/Minus, Home, Capture, `L+R` pairing, and
Sleep (`Home` hold 1200 ms → `A`) commands.

This plugin runs over Harmony-NG's generic **`classic-hid-device-v1`** transport:

- `manifest.json` declares the Switch Pro Controller SDP record, 203-byte HID report descriptor,
  pairing flags (`keep_bond: true`), link defaults (`auto_reconnect: false`,
  `drop_acl_on_disconnect: true`), masked neutral `0x30` idle report, 25 commands, and standard
  keyboard/consumer key maps.
- `bin/switch_pro` listens on `HARMONY_HID_SOCKET` (`/tmp/plugins/switch-pro.hid.sock`,
  `AF_UNIX` `SOCK_SEQPACKET`) and exchanges per-connection raw HID reports directly with
  `hub_btstack` — answering Nintendo Switch `0x01` subcommands (`0x02` device info, `0x10` SPI
  calibration flash reads, `0x03` report mode, `0x30` player LEDs, `0x40` IMU, `0x48` rumble, etc.)
  with `0x21` replies and streaming `0x30` full input reports with centered sticks.

## Pairing

1. Install this plugin and add a **Nintendo Switch Pro Controller** device (`device_type: switch`).
2. On the Switch or Switch 2, open **Controllers → Change Grip/Order**.
3. Pair the Hub under **Bluetooth** using the `switch-pro` plugin profile
   (`POST /api/bt-pairing` with `{"enable": true, "profile": "plugin:switch-pro", "targetDev": "<device_id>"}`).
4. Once paired, commands (`PLUGIN:switch-pro:<key>`) connect on demand (`auto_reconnect: false`).

## Commands

| Group | Commands |
| :--- | :--- |
| Navigation | `DirectionUp`, `DirectionDown`, `DirectionLeft`, `DirectionRight`, `Select` (`A`), `Back` (`B`) |
| Face & Shoulders | `A`, `B`, `X`, `Y`, `L`, `R`, `ZL`, `ZR`, `LStick`, `RStick`, `LSL`, `LSR`, `RSL`, `RSR` |
| System & Macros | `Plus`, `Minus`, `Home`, `Capture`, `PairLR` (`L+R`), `Sleep`, `PowerOff` |

## Using with `switch2-wake` (Switch 2)

A sleeping Nintendo Switch 2 ignores Classic Bluetooth connections until woken by a Bluetooth LE
wake advertisement. Pair and include the **`switch2-wake`** plugin alongside **`switch-pro`** in the
same Activity (or combined device): **`switch2-wake`** handles **PowerOn / Wake**, while
**`switch-pro`** provides navigation, button holds, and **Sleep / PowerOff**.
