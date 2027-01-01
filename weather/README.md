# Weather

The **weather of a town** for the [Weather app](https://github.com/Harmony-NG/harmony-ng-remote-plugins/tree/main/apps/weather) on the touchscreen remotes of a Harmony-NG Hub: now, the next 6 hours and the next 5 days. The forecast comes from [Open-Meteo](https://open-meteo.com), without an account or a key.

A remote has no network of its own, so the Hub fetches the forecast. The plugin reports it as the state of its device, and the app reads that state.

## Supported Devices

There is no hardware. The plugin adds a **Weather** device for a town to the Hub, and the Weather app on a touchscreen remote shows it. Up to 4 Weather devices are read; the app shows the first one whose name has "weather" in it.

## Features

- **Now** - temperature, feels like, weather, humidity, wind and the chance of rain.
- **Next 6 hours** and **next 5 days** - weather, temperature and chance of rain; high and low for the days, with sunrise and sunset.
- **Units** - Celsius and km/h, or Fahrenheit and mph, as the device's `celsius` setting says.
- **Places** - a town, alone or with its state and country (`Paris, France`; `Leeds, UK`; `Dallas, TX, USA`; `Toronto, ON`), a ZIP or postal code (in the UK its first half, `SW1A`), or `latitude,longitude`.
- **Refresh** - a `Refresh` command reports the weather again, and fetches it first when it is older than 5 minutes. The app sends it when it opens.

### Not supported

- Alerts, radar, maps and pollen: only the values above are fetched.
- A wind unit apart from the temperature unit.
- More than 4 places.
- A town that the search does not find or finds wrongly: use its ZIP code or its coordinates. The plugin's log says when no town matches.

---
## Support Development

If you find this plugin useful, consider supporting development:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-GitHub-pink?style=for-the-badge&logo=github)](https://github.com/sponsors/mase1981)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/meirmiyara)
[![PayPal](https://img.shields.io/badge/PayPal-00457C?style=for-the-badge&logo=paypal&logoColor=white)](https://paypal.me/mmiyara)

Your support helps maintain this plugin. Thank you!
---

## How It Works

- The Hub fetches the forecast every 15 minutes with its own HTTPS client (`hub_fetch`), which checks the server's certificate, and the plugin reports it as the state of the device.
- `available` is true while there is weather less than 6 hours old. A fetch that fails is tried again after 30 seconds, then after longer and longer waits, up to 16 minutes.
- The Hub sends an event only for a state that changed, so the plugin counts the `Refresh` commands in the state: that is how the app asks for a new report.

### What is sent, and where

- `api.open-meteo.com` gets the position every 15 minutes, rounded to two decimals (about 1 km).
- `geocoding-api.open-meteo.com` gets the town's name or ZIP code once, at the start and when the town changes. With coordinates nothing is sent there.

### State

`app`, `title`, `artist` and `album` carry the text, because the Hub's state has no other text fields:

| Field | Example |
|-------|---------|
| `app` | `Home` |
| `title` | `64°F Partly Cloudy` |
| `artist` | `w1 29710000 -360 2 64 62\|10 2,65,11 2,67,12 3,69,20 51,70,40 63,68,70 195,66,80 0` |
| `album` | `8 58 10 F 404 1016\|2,71,52,10 95,71,58,80 63,66,51,0 3,62,44,20 0,64,41,0 2,68,47,10` |

- `artist`: format version, minutes since 1970, UTC offset in minutes, weather code, temperature, feels like, then the first hour and `code,temperature,chance of rain` for 6 hours. The last number counts the `Refresh` commands.
- `album`: wind, humidity, chance of rain, unit, sunrise and sunset in minutes of the day, then `code,high,low,chance of rain` for today and the next 5 days.
- A code is Open-Meteo's [weather code](https://open-meteo.com/en/docs#weather_variable_documentation), plus 100 at night.

## Requirements

- Harmony-NG 4.1.0 or later.
- The Weather app on the remote: Settings -> Remotes -> your remote -> **Themes and apps** -> Apps. This plugin only fetches the weather, the app shows it.
- The Hub must reach `api.open-meteo.com` and `geocoding-api.open-meteo.com`.

## Installation

1. In the Hub's web app go to **Settings -> Plugins** and install **Weather**.
2. Device Studio -> Add Device -> **Weather**. Enter the town.
3. In that device's settings, set where its state comes from to **Its plugin reports it**. Without this the Hub throws the weather away, and its log says `state source is assumed`.
4. Install the Weather app on the remote, then on the remote tap the gear, then Apps -> Weather.

The device has nothing to control, so it can be hidden on the remotes.

## Configuration

| Field | Default | What |
|-------|---------|------|
| **Town, ZIP code, or latitude,longitude** (`place`) | | See Features |
| **Name on the remote** (`label`) | empty | The name the remote shows. Empty: the town's name |
| **Celsius and km/h** (`celsius`) | off | On: Celsius and km/h. Off: Fahrenheit and mph |

## Commands

| Command | Action |
|---------|--------|
| `Refresh` | Reports the weather again, and fetches it first when it is older than 5 minutes |

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| The app shows no weather | Set the device's state source to **Its plugin reports it**, and check that the Hub can reach Open-Meteo |
| The wrong town | Use the ZIP code or `latitude,longitude` |
| The weather stops updating | After 6 hours without a successful fetch the plugin stops reporting it; the Hub's log shows why the fetch failed |

## Tested and not tested

The host tests run the plugin, built with the address and undefined-behaviour sanitizers, against a fake Open-Meteo and a fake Hub: rounding, units, towns, missing and damaged answers, retries, and devices that are added, changed and removed. The fake service is not Open-Meteo: it answers what the tests make it answer.

Version 1.0.2 changes the maintainer details and the documentation only; the code is the same as in 1.0.1, and it was not run on a Hub again.

Not tested: the live Open-Meteo services with this version, and the Weather app on every remote model.

## Sources

- Weather data by [Open-Meteo.com](https://open-meteo.com), licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), rounded to whole numbers here. Open-Meteo's [terms](https://open-meteo.com/en/terms) (read on 2027-01-01) allow free use for non-commercial purposes only, and list limits of fewer than 10,000 calls a day, 5,000 an hour and 600 a minute; the plugin asks once per place every 15 minutes, at most 4 places. The [license page](https://open-meteo.com/en/license) has the attribution rules. The plugin needs no account or key; a commercial use needs Open-Meteo's paid plan.
- The town search uses location data based on [GeoNames](https://www.geonames.org) (CC BY), through the Open-Meteo geocoding API.
- Weather codes: the [Open-Meteo documentation](https://open-meteo.com/en/docs#weather_variable_documentation).

## Disclaimer

This is an independent community project. It is not affiliated with, endorsed, sponsored or approved by Open-Meteo, Logitech, the Harmony-NG project or any other company or person named here.

The author does not own, and claims no rights in, the Open-Meteo products, software, firmware, protocols or APIs this plugin talks to. All product names, logos and trademarks, and all rights in the products and their interfaces, belong to their respective owners and are reserved to them. Names are used only to identify the devices the plugin works with.

The plugin is written from publicly available documentation and from the author's own integrations. Where it was tested on a real device, the README says which device and what was sent. It contains no vendor code, firmware, assets or confidential information, and it ships no credentials, keys or tokens: users bring their own.

The software is provided "as is", without warranty of any kind, express or implied, including fitness for a particular purpose and non-infringement. Use it at your own risk. The author accepts no responsibility or liability for any damage, data loss, malfunction, loss of warranty or service, or any other consequence of using it, including damage to your devices or network. Controlling a device this way may be outside what its manufacturer supports or warrants; you are responsible for following the manufacturer's terms.

If you hold rights in something used here and want it changed or removed, open an issue and it will be handled promptly.

## Credits

- **Maintainer**: Meir Miyara
- **Data**: [Open-Meteo](https://open-meteo.com) and [GeoNames](https://www.geonames.org).
- **Harmony-NG**: the Hub and plugin framework ([Harmony-NG](https://github.com/Harmony-NG)).

## License

MIT License - see the LICENSE file.

## Support & Community

- **Repository**: [mase1981/hng-intg-weather](https://github.com/mase1981/hng-intg-weather)
- **GitHub Issues**: [Report bugs and request features](https://github.com/mase1981/hng-intg-weather/issues)
- **Maintainer**: [Meir Miyara](https://www.linkedin.com/in/meirmiyara)
