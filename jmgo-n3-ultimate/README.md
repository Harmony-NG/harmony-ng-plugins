# JMGO N3 Ultimate for Harmony-NG

Version 0.1.3 — adaptive startup readiness. A foreground native C
device plugin for Harmony-NG's Linux Hub, not a remote-side plugin. It replaces
the ESP32's BLE wake and LAN command transport; Harmony-NG still owns activities,
remote button mapping and Home Assistant integration. No MQTT broker, ESP32,
Home Assistant, cloud service or direct HCI ownership is required for operation.
Android ADB is an optional one-time setup tool to identify the Bluetooth MAC.

## Compatibility and provenance

- Authoritative protocol: original [JMGON3Ult-MQTT-Remote](https://github.com/ChronosWing/JMGON3Ult-MQTT-Remote) source archive,
  SHA-256 `8e7ed94204af7111f3a660b2e1373beedd4be55abe96e8ee8ca54e8f1337fcc3`,
  specifically `src/main.cpp`. The port follows its packet bytes and timings;
  the supplied archive itself is not redistributed. Original MIT license retained.
- Harmony-NG core inspected at
  [846a7b2255e3b27b1a7fba191eb614692219fe2e](https://github.com/Harmony-NG/harmony-ng/tree/846a7b2255e3b27b1a7fba191eb614692219fe2e)
  (VERSION 4.1.0), including `docs/PLUGINS.md`,
  `payload/source/hw_action.c`, `plugin_ipc.c`, `plugin_mgr.c`,
  `hub_btstack/bt_cmd.c`, `hub_btstack/bt_adv.c`, and `ble_adv_payload.h`
  (paths relative to payload/source where applicable).
- Official plugins inspected at
  [8b54e16297a575ea9d3ea359c8067c84a572dabc](https://github.com/Harmony-NG/harmony-ng-plugins/tree/8b54e16297a575ea9d3ea359c8067c84a572dabc),
  especially `template/README.md`, `template/manifest.template.json`,
  `template/my_plugin.c`, `common/plugin.h`, `switch2-wake/switch2_wake.c`,
  its manifest, and the build/CI toolchain configuration.
- Target: **v4-time64** (MIPS32 big-endian, o32 ABI, uClibc-ng time64).
  Manifest minimum Harmony-NG 4.1.0, matching inspected core version.
  Do not install on a legacy v4/time32 system. A later version number alone
  does not establish the platform; check the Hub's platform in its UI or
  the read-only API before installing. No live Hub access was performed by the build environment.
- C source has no additional runtime dependencies beyond the Hub system's
  C library/loader. Vendored cJSON from the pinned core parses real nested
  JSON. The upstream BLE parser is included only in the test harness.

## Setup

1. Keep the ESP32, existing JMGO device and HA automations intact until the
   hardware test succeeds. Export a full Harmony-NG backup.
2. Check the Hub is running Harmony-NG 4.1.0 or newer **and** platform
   `v4-time64`. Enable administrator sign-in if needed.
3. In Harmony-NG go to Settings → Plugins → Install another way →
   Upload an archive (legacy UI: Upload Archive). Select
   `jmgo-n3-ultimate-plugin-0.1.3-v4-time64.tar.gz`, **not** the source ZIP.
   This is a community development archive. It runs as root, like
   other native plugins. Do not install on a Hub you do not control.
4. In Device Studio → Add Device, select **JMGO N3 Ultimate** under Community Plugins. Set:
   - **Projector IPv4 address**: actual projector LAN IP, not the Harmony Hub
     IP or the Tesseract Cube IP. Reserve the address on your DHCP server.
   - **Projector Bluetooth MAC**: the projector's own Bluetooth adapter
     address, not its Wi-Fi/Ethernet MAC or the paired remote's MAC. See
     [Finding the correct Bluetooth MAC](#finding-the-correct-bluetooth-mac).
   - **TCP port**: 9005 (default).
   - **PowerOn also selects HDMI 1**: initially turn this OFF for isolated
     wake tests; true reproduces the ESP32 PowerOn behavior.
   - **Maximum startup readiness wait**: 60000 ms (default; 2000–180000).
     This is a timeout, not a fixed delay. After the BLE burst the plugin
     probes the configured TCP control port and starts HDMI1 after two
     consecutive successful connections, at least 1 second apart.
     No data or key is sent by a probe. The previous boot_delay_ms field
     is ignored; existing devices without the new field use the default.
5. Test from the device's command page before adding it to an activity.
   With the projector already on, run Up/Down/Right/OK, then from the
   expected home screen run InputHdmi1. Next use PowerOff and verify shutdown.
   After the projector is asleep, test Wake and watch for the actual image
   or startup indication. Test wake more than once, including after a long
   sleep. Keep the ordinary remote and ESP32 available for recovery.
6. Enable automatic HDMI1 only after standalone wake and HDMI1 work.
   Alternatively leave it off and schedule InputHdmi1 as a separate
   activity command after the projector has fully booted: allow at least
   the ~8.1 s BLE burst plus the actual boot time before sending it.
   Do not select HDMI again after the automatic macro has finished, as the
   navigation sequence may not be idempotent. A redundant same-target
   InputHdmi1 while automatic PowerOn is in progress is coalesced.
7. Configure the device power behavior to use the distinct PowerOn and
   PowerOff commands and add InputHdmi1 as an input if needed. Use the
   Hub's normal **sent** completion policy (not acked or verified).
   Test an activity with the new device before replacing the old device in
   all activities and disabling the projector's HA automations. Do not
   let both systems issue the same wake/power/menu commands.
8. If anything fails, disable this plugin in Settings and restore
   the old device/automations. To uninstall, first remove the new plugin device
   from activities and delete it (the Hub refuses uninstall while in use). No firmware files or radio settings are changed.

### Finding the correct Bluetooth MAC

The projector may display several network and Bluetooth addresses. BLE wake
uses the projector's own Bluetooth adapter address; its Wi-Fi, Ethernet, remote
and temporary advertising addresses are not interchangeable.

1. Turn the projector on and enable ADB/network debugging in its developer
   settings. Connect to the projector from a computer with
   [Android SDK Platform Tools](https://developer.android.com/tools/adb).
   Use the debugging port shown by the projector; if wireless debugging
   requires a pairing code, follow its pairing instructions. Confirm
   the projector is connected with `adb devices`.
2. Run (if several Android devices are connected, add
   `-s <projector-ip>:<debug-port>` after `adb`):

   ```sh
   adb shell settings get secure bluetooth_address
   ```

3. Enter the returned six-pair address exactly as displayed in the plugin,
   e.g. `AA:BB:CC:DD:EE:FF`. Do **not** reverse it; the plugin handles that
   automatically. A blank, null or redacted result is not a valid address.
   Do not substitute the LAN MAC; check that ADB is connected to the projector
   and that its Bluetooth adapter is enabled.
4. Test `Wake` with the projector in standby, then disable ADB debugging
   if it is not otherwise required. The plugin uses BLE and TCP, not ADB.

This method was reported working on the N3 Ultimate in the original
[project discussion](https://www.reddit.com/r/homeassistant/comments/1u3141e/control_jmgo_projectors_from_home_assistant_etc/).
The ESP32 source stored the bytes in reverse order; this native plugin accepts
the ordinary address and performs the conversion internally.

### Commands

| Command | Operation |
|---|---|
| Wake | BLE advertisements only; no TCP or HDMI macro |
| PowerOn | BLE wake, then when enabled select HDMI1 after TCP readiness checks |
| PowerOff | Power menu, Down, OK |
| InputHdmi1 | Right ×4, OK, Down, OK, Down, OK (user-corrected navigation) |
| PowerMenu | TCP power-menu press and release |
| Up / Down / Right / OK | TCP press and release (OK is one-shot) |

Only commands established by the supplied implementation are exposed. Left,
Home, Back, focus, volume, HDMI2 and direct status reads are not invented.
Aliases HDMI1, Select and Enter work in IPC but are not extra manifest buttons.

## Protocol details and real-world limitations

- BLE uses Harmony-NG's AF_UNIX SOCK_DGRAM service at
  `/tmp/hub_btstack.sock`, text `adv HEX 250\n`. Each legacy AD structure
  is 16 bytes: `0f ff 46 00 <variant 01..05> <reversed 6 MAC bytes> ff ff ff ff ff`.
  The ESP source sets manufacturer data alone and an empty scan response;
  no flags or local name have been inserted in this port. For the example
  MAC, first datagram is `adv 0FFF460001554433221102FFFFFFFFFF 250`.
  Variants are paced one every 280 ms (250 on + 30 gap), for ~8.12 s,
  normally 29 advertisements. The loop uses a monotonic clock and does not
  attempt to catch up with bursts if scheduling is delayed.
- The Hub radio daemon uses a fixed **100 ms** non-connectable advertising
  interval vs the ESP32's requested 20–40 ms and its own controller power/
  advertising mode. The plugin cannot request that interval or set ESP32
  TX power. No spoofed advertiser address, direct HCI, daemon restart or
  RF lock is used. The Hub's eight-entry queue has no per-advertisement
  acknowledgement. If other BLE plugins occupy the queue, a submitted
  advertisement may be delayed or silently dropped; the plugin cannot
  enforce the precise over-the-air gap or know that the projector heard it.
  Wake has worked on the user’s N3 Ultimate with version 0.1.1;
  other hardware and firmware combinations remain unverified.
- TCP to IPv4 port 9005 (configurable); separate short-lived connection for
  each press and release. Exact power-menu byte sequence
  `09 12 07 0a 05 08 db 0f 10 01/00`; ordinary keys
  `08 12 06 0a 04 08 KEY 10 01/00` with 120 ms hold. Keys:
  Up 13, Down 14, Right 16, OK 17 (hex). Timeout 3000 ms per packet.
  Partial writes handled; never retries a possibly-applied press. On a
  partial press failure it attempts one release. Failed macro aborts;
  no retries or invented state feedback.
- After a PowerOn wake burst, a nonblocking TCP connect-only probe runs
  immediately, then once per second after each result (each connection
  has a maximum 1 second timeout). Two consecutive successes start HDMI1;
  a failed probe resets the streak. Expiry of the configurable readiness
  timeout skips the macro and logs a failure. PowerOff cancels pending
  probes. TCP connectivity is not proof that the Android menus are ready;
  this timing strategy needs a real standby-to-on test. No assumed UI
  state or invented protocol query is used.
- HDMI1 macro is corrected per user testing: Right,300 ×3; Right,2300;
  OK,2000; Down,300; OK,2000; Down,300; OK,0 (after release).
  Menu timings and order have worked for the user on version 0.1.1.
  PowerOff: menu,250; Down,250; OK,0. They are navigation macros, NOT
  discrete idempotent commands; an unexpected menu/home position can cause
  the wrong action. No feedback is available from the ESP source to verify
  which screen, input or power state is actually active.
- Log success means submitted datagrams or complete TCP writes only. The
  official reply protocol says success is for device acknowledgement; this
  projector protocol does not read acknowledgements, so **no positive
  reply is sent**. Negative replies echo the request ID and reason to
  HARMONY_HUB_SOCKET. The Hub's ordinary activity listens for a refusal for
  up to 5 s; longer macro failures are visible in plugin logs and may be too
  late to affect the activity. Do not use acked/verified completion or a
  stopOnError step as proof of success. No stateSource is declared.
- One persistent event loop with nonblocking UNIX/TCP and monotonic
  timers; no threads, sleeps, subprocesses or listening TCP ports. One
  macro at a time globally (intended for one projector); short navigation
  taps may queue only behind navigation for the same device (max 4,
  expiry 1 s), no menu interleaving. Repeats of one-shots are ignored.
  Busy taps are refused; excess repeats are dropped. PowerOff for the
  same device interrupts an in-progress wake/boot/HDMI after finishing
  any started key's release. It sends the off macro immediately after
  cancellation; if the projector is still booting or there is an ongoing
  queued BLE transmission it may not work yet, and must be retried once
  the device is reachable. No queued HDMI survives cancellation.
- SIGTERM cancels outstanding work and makes a short best-effort release
  if a key was started. If a release fails, the key state is uncertain.
  The daemon writes no persistent config and opens no external listener.
  The supervisor captures logs at /tmp/plugins/jmgo-n3-ultimate.log.

## Updating from 0.1.2

Upload the new archive over the existing plugin (same ID and device type).
Do not delete the existing device or recreate activities. The old fixed delay
setting is no longer used; the new timeout defaults to 60 seconds if absent.
Keep automatic HDMI1 enabled if you want the readiness-triggered macro.
Test after a real standby period; the plugin log reports elapsed readiness time.

## Build

Host C compiler, make and Python 3, no Arduino/ESP SDK. For native Hub use
the exact pinned official CI toolchain, not arbitrary MIPS or glibc:

```sh
curl -fL -o toolchain.tar.xz \
  https://toolchains.bootlin.com/downloads/releases/toolchains/mips32/tarballs/mips32--uclibc--stable-2026.08-1.tar.xz
echo 'bc4529aec62251d2dc59215944354b571dd8a66c4cfb17a552663f50a6d9e290  toolchain.tar.xz' | sha256sum -c -
tar -xJf toolchain.tar.xz
make test
make test-socket       # Linux host with AF_UNIX and loopback socket permissions
make package TC_PREFIX="$PWD/mips32--uclibc--stable-2026.08-1/bin/mips-buildroot-linux-uclibc-"
```

On a normal Linux machine, the socket test makes a fresh temporary Unix
socket, mock Bluetooth service and mock TCP server bound only to loopback.
It does not need or contact a real Hub/projector. The virtual-clock C test
simulates I/O and tests the same production C state machine with original
timing settings and the official BLE AD parser. See TEST-RESULTS.md.

Installation archive uses the flat layout the official build packs
(manifest.json, bin/jmgo); also includes license notices. The source distribution
contains build recipes and tests, not the SDK or prebuilt host binaries.

## Marketplace and support

This is an independent community plugin, not an official Harmony-NG release.
For manual installation use the release archive, not GitHub’s automatically generated source ZIP.
To add the independent catalog, use Settings → Plugins → Repositories and enter:

`https://raw.githubusercontent.com/ChronosWing/harmony-ng-jmgo-n3-ultimate/main/repository.json`

Open an issue in this repository with your Harmony-NG version, platform and redacted logs.
Do not post private keys, your real device MAC addresses or local network details.
