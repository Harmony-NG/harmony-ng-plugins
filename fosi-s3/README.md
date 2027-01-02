# Fosi Audio S3 (`fosi-s3`)

Local HTTPS control and live event-queue state for the **Fosi Audio S3** network streamer over its StreamUnlimited-style local HTTPS API (port `443`, self-signed TLS certificate, no authentication required).

> **Status:** Tested against a fake local HTTPS S3 server; real-hardware verification with a Fosi Audio S3 owner is pending.
>
> **Protocol reference:** MIT-licensed [`faiz-m/ha_fosi_s3`](https://github.com/faiz-m/ha_fosi_s3).

## Features
- **Zero-auth local HTTPS:** Uses BearSSL (`libbearssl.so.0` on the Hub, statically linked on Linux) with TLS session resumption and HTTP/1.1 keep-alive (supporting both `Content-Length` and chunked transfer encoding).
- **Pairing check:** Enter the S3's IP address and press **Check** to verify reachability and display the device name, model, and firmware version.
- **Power management:**
  - `PowerOn`: checks `powermanager:target` first; if the S3 is in `networkStandby` (or unknown), activates the configured `wake_input` (`optical`, `hdmi`, `line`, or `bluetooth`) to wake the device without clobbering the active input when it is already `online`.
  - `PowerOff`: sends `stop` on `player:player/control` so the S3's built-in `idleTimer` transitions the unit into `networkStandby`. *(Manual immediate standby is BLE-only on current Fosi Audio S3 firmware.)*
- **Volume & mute:** `VolumeUp` / `VolumeDown` with separate `volume_step` and `hold_step` (for held keys), `max_volume` ceiling, `SetVolume` (`0–100`), `MuteOn`, `MuteOff`, and `MuteToggle`.
- **State-aware playback:** `PlayPause`, `Play` (only toggles when paused/stopped), `Pause` (only toggles when playing), `Stop`, `Next`, and `Previous`. (`SeekTo` is intentionally omitted because seeking currently jumps to 0 on S3 firmware.)
- **Direct & dynamic inputs:**
  - Default direct inputs: `InputHdmi`, `InputOptical`, `InputLineIn`, `InputBluetooth`, `InputSpotify`, `InputAirPlay`, `InputGoogleCast`.
  - Optional dynamic inputs resolved via `GET /api/getRows?path=ui:`: `InputTidal`, `InputRoon`, `InputUpnp`.
- **Optional hardware controls:** `OutputAnalog` (RCA/XLR Out), `OutputOptical` (Optical Out), and `SetBrightness` (`0–100`).
- **Live event-queue state & Now Playing:** Dedicated background thread subscribes via `/api/event/modifyQueue` and long-polls `/api/event/pollQueue` (with a 500 ms floor on immediate empty replies and 5 s reconnect + queue re-creation backoff) so remote commands never block. Reports `power` (`on`/`off`), `volume`, `muted`, `playing` (`playing`/`paused`/`idle`), `app`, and (`device_state_media` Hubs) `title`, `artist`, `album`, `elapsed`, and `duration`.

## Configuration
| Key | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `host` | string | — | Fosi Audio S3 IP address or hostname |
| `port` | number | `443` | Local HTTPS API port |
| `max_volume` | number | `100` | Maximum volume ceiling (`0–100`) |
| `volume_step` | number | `2` | Volume change per key tap |
| `hold_step` | number | `2` | Volume change per repeat while held |
| `wake_input` | string | `optical` | Input activated by `PowerOn` when in standby (`optical`, `hdmi`, `line`, `bluetooth`) |

## Testing
```sh
./build_and_test.sh fosi-s3
```
