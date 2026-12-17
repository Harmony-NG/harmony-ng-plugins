# PS3 Blu-ray remote (`ps3-bd-remote`)

Use a Sony PS3 Blu-ray remote (the PlayStation 3's Bluetooth remote) as a Harmony Hub input.

This is a data-only remote plugin: the archive holds `manifest.json` and nothing else. Its
`remote_definition` (transport `bluetooth-bd-v1`) tells the Hub how to read the handset's key
reports. There is no program, so it runs on every Hub platform (`"platform": "any"`).

After installing it from the marketplace, pair the handset under **Remotes** (or
`POST /api/bt-bd-remote {"action":"pair"}`), holding START + ENTER until its light blinks. Its
keys then go through the remote key map like the Harmony remote's.

Harmony-NG firmware before the change that made the Hub firmware generic carried a built-in copy
of this plugin and installed it on first boot. A Hub updated from such firmware keeps that copy as
an ordinary installed plugin; an update from this catalog replaces it in place.

## Button layout

`remote_definition.mapper.layout` holds the handset's button positions (`width`, `height`,
`hotspots`: pixel centres on the photo whose SHA-256 is `remote_definition.mapper.image`), so an
app can draw the button-mapping screen from the manifest the Hub reports. Keep every button in
`buttons` in `layout.hotspots`; `scripts/check_bd_plugins.py` runs from the host tests.
