# PlayStation 3 (BD remote) (`ps3`)

Control a PlayStation 3 over Bluetooth. The Hub pairs with the console as Sony's BD Remote
Control (pairing profile `ps3`) and sends its keys, holds included. The plugin is data only: the
archive holds `manifest.json` and nothing else (`"platform": "any"`). Its `output_definition`
names the transport (`bluetooth-bd-v1`), and its device's commands are that transport's key codes
(`PS3:<hex>`). The Hub's own Bluetooth stack sends them; no program runs.

1. Install the plugin from the marketplace and add a device from it.
2. On the PS3: **Settings > Accessory Settings > Manage Bluetooth Devices > Register New Device**,
   then pair the Hub under **Bluetooth** as a PS3 remote.
3. Use the commands (PS, DirectionUp, Select, Circle, Triangle, Play...) in activities like any
   device's.

## With the PS3 Blu-ray remote plugin

`ps3-bd-remote` (input) and `ps3` (output) share one code space: a BD remote key's code is the
same code the Hub sends to the console. An activity can pass the BD remote straight through to
the PS3 device (harmony-ng `docs/API.md` 6.2c): each key goes out as its own code, holds included,
and a key with a binding of its own keeps it. `scripts/check_bd_plugins.py` checks that this
plugin has a command for every code of every bluetooth-bd-v1 input plugin.
