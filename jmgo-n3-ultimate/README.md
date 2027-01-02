# JMGO N3 Ultimate

Native BLE wake and TCP remote control for the JMGO N3 Ultimate projector.
Includes an isolated Google TV Remote v2 TLS worker for discrete HDMI1/HDMI2.
No separate plugin, ESP32, MQTT, cloud service or persistent ADB is required.

## Setup

1. Install this plugin. Create a JMGO device with its LAN host (IP or DNS name)
   and **projector Bluetooth MAC**, not its Wi-Fi, Ethernet or
   remote MAC. Native TCP control uses fixed port 9005; no port field is needed.
   Old saved port settings are ignored.
2. To find the Bluetooth MAC, temporarily enable ADB debugging on the projector,
   connect with Android platform-tools and run
   `adb shell settings get secure bluetooth_address`. Enter the MAC in the
   displayed order; the plugin reverses the six bytes internally.
   Disable debugging again afterwards. If the command returns null, check the
   Bluetooth adapter address in the projector's system information.
3. Use distinct `PowerOn` and `PowerOff` power commands. `Wake` always sends
   advertisements; `PowerOn` first tests the TCP listener and does not send BLE
   when it is already reachable, unless a PowerOff key was
   submitted within the previous 30 seconds. Wake requests during the first
   15 seconds after the final shutdown key are deferred without blocking;
   duplicate requests coalesce and another PowerOff cancels the deferred wake.
   Connectivity is not measured or reported as verified power state.
4. Set the device's **power-on delay** to at least 15000 ms as an initial
   value. This is the activity's delay, independent of the plugin's boot timer.
   Increase it if the Google TV remote service is not ready consistently.
   The plugin's TCP probes indicate transport availability, not UI readiness.

## Direct HDMI input (recommended)

Upgrade the existing JMGO device in place (keep its ID and power commands).
On the device editor use **Pair with JMGO** while the projector is powered on.
Enter the six-character PIN shown on the projector. On first startup the plugin generates a private identity in the background.
RSA generation can take minutes on the Hub; wait for "remote identity ready"
in the plugin log before pairing. If the client identity cannot be saved, the
worker keeps it in memory instead of generating more keys. Free Hub storage
or restore write access, then retry pairing to save the same key; TLS commands
are unavailable until it is saved. Native BLE/TCP controls remain available.

Pair using the same hostname/IP as the device configuration. Credentials are
separate from the Android TV plugin, and existing Android TV pairing is not
imported. The worker stores its private client key and paired projector public
key fingerprint in /data/harmony/plugin-data/jmgo-n3-ultimate/. Do not share
this directory. A projector reset or changed configured host requires pairing
again. The control service is TCP 6466; pairing is TCP 6467.

| Command | Plugin keyCode |
| --- | --- |
| HDMI 1 | `PLUGIN:jmgo-n3-ultimate:InputHdmi1` |
| HDMI 2 | `PLUGIN:jmgo-n3-ultimate:InputHdmi2` |
| Connect (optional) | `PLUGIN:jmgo-n3-ultimate:Connect` |
| Home, Back, Left | `PLUGIN:jmgo-n3-ultimate:Home`, `Back`, `Left` (same prefix) |
| Legacy HDMI 1 | `PLUGIN:jmgo-n3-ultimate:LegacyInputHdmi1` |

Existing InputHdmi1 commands now select the input over TLS, so activity
references can stay unchanged. An existing device may need the new HDMI2
command added manually (the manifest is a template, not a device migration).
The default command list includes both discrete inputs. Assign `InputHdmi1`
and `InputHdmi2` to separate buttons in a custom remote layout as desired;
the default web remote has one Input role. The plugin does not modify saved
layouts. For existing devices, add missing commands from the catalogue.
The plugin attempts Connect after PowerOn, and a direct
input requested during wake is deferred until the native startup wait ends.
Connection failures are retried before sending for up to 25 seconds; a failed
write is not blindly repeated. Input selection is not acknowledged by the TV.
PowerOff cancels queued direct commands for the same projector, but never
interrupts initial key generation. A changed projector key requires re-pairing;
a connection with a changed key is not retried. Native power
and key tap commands continue to use the BLE/TCP implementation.

The direct link is
`content://android.media.tv/passthrough/com.mediatek.tis%2F.HdmiInputService%2FHW2`
for HDMI1 and HW3 for HDMI2.

## Legacy HDMI1 fallback

The native `LegacyInputHdmi1` command is a **nine-key Google TV home-screen
navigation macro**, not a discrete input. It is known to work from that
screen; do not send it from arbitrary applications or menus. The projector
does not expose its current input over the known port 9005 key protocol.
Prefer the direct input commands.

Automatic HDMI switching is removed entirely. The obsolete saved
`auto_hdmi1` field is ignored. An explicit legacy HDMI1 request arriving
while waking is deferred until two consecutive TCP connects succeed and
the minimum startup delay (default 15000 ms from BLE wake) has elapsed.
The maximum readiness wait defaults to 60000 ms after the BLE burst.
Minimum delay must not exceed the timeout. No active input is verified.

PowerOff during boot is deferred until the control port is available and
cancels a queued HDMI macro. A refused connection, unreachable host, or
connection timeout during the PowerOff probe is logged as an unknown-state
no-op; no power keys are sent and no shutdown history is created. Other errors
are reported. The power-off probe allows three seconds for connection retries. The plugin
tolerates individual failed BLE advertisements, retries one failed key
release, and drops expired or released navigation repeats.

## Implementation

- Shared `common/plugin.h` and standard `build_c`.
- Google TV TLS/POLO code adapted from MIT-licensed Harmony-NG android-tv
  at commit 8b54e16297a575ea9d3ea359c8067c84a572dabc. The Hub requires
  firmware-provided libbearssl.so.0; generic Linux builds link BearSSL statically.
  Blocking TLS and RSA work is isolated in a forked child with a bounded local queue;
  only the JMGO plugin is registered. No cross-plugin IPC.
- Nonblocking wake, TCP probes, key taps and delays. Hostname lookup uses
  the shared bounded resolver (up to one second per lookup); literal IPv4
  addresses avoid that lookup. IPv4 only; multicast and all-ones broadcast
  destinations are rejected.
- BT advertising uses the same hub_btstack IPC as switch2-wake. The generic
  Linux build targets are enabled; actual radio support depends on the
  platform's Harmony-NG Bluetooth backend and is not hardware-verified.
- Standard sent completion policy, not verified or acknowledged. The
  plugin cannot verify actual power or input from successful packet writes.

## Protocol and license

Derived from the MIT-licensed JMGON3Ult-MQTT-Remote ESP32 source. The [sanitized protocol source and original MIT license](https://github.com/ChronosWing/harmony-ng-jmgo-n3-ultimate/tree/v0.3.1/protocol-reference) are included in the contributor's standalone v0.3.1 release. The original license and protocol
bytes are retained except for the example projector MAC. Local secret
configuration and history are excluded. See LICENSE.

Tests cover virtual-clock/network faults, startup identity generation, real
loopback TLS pairing, authenticated HDMI and ping traffic through the daemon,
pin mismatch, deadlines, and TCP/Unix-datagram integration. The proprietary
port-9005 Left (0x15), Back (0x04), and Home (0x03) were manually verified
by the contributor, independent of this build. Home uses a 100ms press and
keeps the same connection open for 1s after release; Left supports repeat.
A 3s wake after shutdown failed on hardware (occasionally requiring the
physical remote), whereas 10s worked. General operation of v0.3.3 was
confirmed on the physical projector, including Home/Back and both HDMI
commands in a custom layout. Controlled measurements of the new 15s grace
and long standby remain outstanding. Run the upstream
host tests for this plugin:
`PLUGINS=jmgo-n3-ultimate scripts/run_host_tests.sh`.
