# Apple TV Plugin for Harmony-NG

Native C daemon that controls **Apple TV HD and Apple TV 4K (tvOS 13 and later)** over the local network using Apple's **Companion Link** protocol (`_companion-link._tcp`).

## Features
- **mDNS ephemeral port discovery**: Automatically resolves the Apple TV's dynamic Companion TCP port (`_companion-link._tcp.local.`) from its configured IP or `.local` hostname, and re-discovers if the Apple TV reboots onto a new port. An optional manual `port` overrides mDNS for cross-subnet setups.
- **4-digit PIN pairing (`Pair-Setup`)**: Standard SRP-6a + Ed25519 pairing directly from the Harmony-NG Hub UI (`pin_display`), saving per-host credentials under `/data/harmony/plugin-data/apple-tv/` so multiple Apple TVs can be controlled independently.
- **Encrypted sessions (`Pair-Verify`)**: X25519 + Ed25519 + ChaCha20-Poly1305 encrypted OPACK frames (`E_OPACK`) using the Hub's shared `libbearssl.so.0`.
- **Held buttons**: D-pad, Select, Menu, Home, Volume, and Playback buttons send Companion press (`_hBtS = 1`) and release (`_hBtS = 2`) events with automatic 600 ms safety release if a release datagram is lost.
- **Power management & Wake-on-LAN**: `PowerOn` sends Companion `Wake`, `PowerOff` sends `Sleep`, and `PowerToggle` asks for the power state (`FetchAttentionState`) and sends one of the two. A command that the Apple TV does not acknowledge is sent once more over a new connection. `PowerOn` also sends a Wake-on-LAN packet when the connection turns out to be dead or the Apple TV is unreachable, to a configured or ARP-learned MAC address; so does `PowerToggle`, unless it is turning the Apple TV off. When the Apple TV does not tell its power state, `PowerToggle` sends the opposite of the last power command it acknowledged, and `Wake` if there was none since the plugin started.
- **Live power status**: the Hub shows whether the Apple TV is on or off, also when it was switched with its own remote. See [State in the Hub](#state-in-the-hub).
- **Media Control**: discrete `Play` and `Pause` (`Stop` pauses) with Companion `_mcc`, so an activity's Play never pauses what is playing; `Play` falls back to the PlayPause toggle when nothing is playing. `SkipForward` / `SkipBackward` / `FastForward` / `Fwd` / `Rewind` / `Rev` skip 10 seconds (`SkipBy`), `NextTrack` / `Next` / `PreviousTrack` / `Previous` / `Prev` change tracks.
- **App Switcher**: `AppSwitcher` double-clicks Home in one go, as a double press of the Siri Remote's TV button.
- **Network pairing and remote keys** (Hubs with network device pairing): found on the network over mDNS, connected while an activity uses it, takes over the keys and activity steps of an infrared Apple TV it replaces, and maps the remote's keys (Menu opens Home, Exit goes back) with an App Switcher button on screen remotes.
- **App & deep-link launching**: Launch built-in aliases (`app:youtube`, `app:netflix`, `app:prime`, `app:disney`, `app:plex`, `app:spotify`, `app:appletv`, `app:music`, `app:infuse`, `app:hulu`, `app:max`), any bundle ID (`app:com.example.app`), or URL (`https://...`).

## Pair in Harmony-NG Setup

1. Wake the Apple TV. Connect it and the Hub to the same local network.
2. In Setup, choose **Apple TV** under devices and install the plugin if prompted.
3. Enter its IP address from **Settings > Network** or its local hostname. Setup discovers the Companion port automatically. If you know the port and discovery is unavailable, enter it under **More settings**.
4. Select **Pair with Apple TV** and type all four digits shown on the television, including any leading zero. Save the device once pairing succeeds.
5. Test **Home**. If you changed the address or port during pairing, start pairing again for that Apple TV.

The Hub stores pairing credentials separately from the device settings. A different plugin with the same `apple-tv` id may use an incompatible pairing format. This update does not migrate private Companion credentials.

## Pair in the Hub web interface
1. Ensure your Apple TV is awake and on the same local network as the Harmony-NG Hub (for automatic mDNS port discovery).
2. Add an **Apple TV** device (or use the **Apple TV** template) and enter its **Hostname / IP Address**. Leave **Companion Port** at `0` for mDNS auto-discovery.
3. Click **Pair with Apple TV** in the Hub UI and enter the **4-digit PIN** displayed on the Apple TV screen.

## Configuration Fields
| Field | Type | Required | Description |
|---|---|---|---|
| `host` | String | **Yes** | IP address or hostname of the Apple TV (e.g., `192.168.1.50`). |
| `port` | Number | No | Companion TCP port (`0` = auto-discover via mDNS). |
| `mac` | String | No | MAC address for Wake-on-LAN fallback (learned automatically while online). |

## State in the Hub
In the device's settings, set **Where its state comes from** to **Its plugin reports it** (API: `"stateSource": "plugin"` in `device-save`). The Hub then shows whether that Apple TV is on or off, also when it was switched with its own remote. Other devices are not followed: the plugin only connects to them for a command.

- **On** is awake, idle or with the screensaver; **off** is asleep. The state is what the Apple TV says, never a guess from a command: until it says so, or when it cannot be reached, it is "unknown".
- The plugin keeps one connection to each of these Apple TVs, also while it sleeps, and does not close it at the end of an activity (`Disconnect`). A lost connection is made again after 5, 10, 30, 60, 120 and then every 300 s. After 30 s without a connection the state is "unknown", never "off".
- After a `PowerOn`, `PowerOff` or `PowerToggle` the state follows when the Apple TV shows the result, after 8 s at most.
- An Apple TV that is connected but does not say whether it is on is asked again after 2 and 4 s, and then less often. When it stays silent, the plugin makes a new connection after 6, 15, 60 and then every 300 s, but not while keys are used. The plugin log says so.
- An Apple TV that loses its power or network without a word can show its last state for almost 6 minutes.
- Nothing in the background wakes the Apple TV on purpose: no key, no Wake and no Wake-on-LAN.
- At most 8 devices on 4 Apple TVs. One more is logged and gets no state; the devices that have one keep it.
- The plugin reads the Hub's device list when it starts and when the Hub says that a device was saved (`config_changed`, Hub 4.1.3 and later), never on a timer. On an older Hub a change counts after the plugin or the Hub restarts.
- A command for a device that is missing from the list, or that has another address there, makes the plugin read the list once more: once for each Apple TV until the next `config_changed`.

## Supported Commands (`PLUGIN:apple-tv:<command>`)
- **Navigation**: `Up` (`DirectionUp`), `Down` (`DirectionDown`), `Left` (`DirectionLeft`), `Right` (`DirectionRight`), `Select` (`OK`, `Enter`), `Menu` (`Back`, `Return`, `Exit`), `Home` (`TopMenu`, `TV`), `Guide`, `Siri` (`Voice`, `Search`), `Screensaver`.
- **Media & Volume**: `PlayPause`, `Play`, `Pause` (`Stop`), `SkipForward` (`FastForward`, `Fwd`), `SkipBackward` (`SkipBack`, `Rewind`, `Rev`), `NextTrack` (`Next`), `PreviousTrack` (`Previous`, `Prev`), `AppSwitcher`, `VolumeUp`, `VolumeDown`, `Mute`, `ChannelUp`, `ChannelDown`, `ControlCenter`.
- **Power & Session**: `PowerOn`, `PowerOff`, `PowerToggle`, `WakeOnLan`, `Connect`, `Disconnect`.
- **Apps & URLs**: `app:<alias>`, `app:<bundle_id>`, `launch:<bundle_id>`, `https://...`, `http://...`.

## Limitations
- Targets **Companion Link** (tvOS 13+); legacy Apple TV 2/3 (DMAP) is not supported.
- Arbitrary keyboard text entry requires MRP-over-AirPlay-2 tunneling and is not included.
- Only the power state is reported. Volume, mute, playback and the app in front are not.

## Attribution
This plugin is based on the protocol documentation and reverse-engineering work of the open-source [**pyatv**](https://pyatv.dev/documentation/) project:
- **[pyatv Documentation](https://pyatv.dev/documentation/)** ([postlund/pyatv](https://github.com/postlund/pyatv), MIT License): Companion Link protocol framing, Pair-Setup / Pair-Verify cryptographic flow, OPACK binary serialization, `_hidC` button codes, `_launchApp`, and `FetchAttentionState` specifications.

This is an independent C implementation written from the documented protocol specifications. No upstream code from `pyatv` is copied.
