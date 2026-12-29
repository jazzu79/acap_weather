# ACAP_Weather

An ACAP (Axis Camera Application Platform) application for AXIS network cameras (AXIS OS 11.0–13.x, `aarch64`) that fetches live weather data from [Open-Meteo](https://open-meteo.com/) and renders a customizable weather overlay on the main video stream using `axoverlay` and Cairo.

## Features

- **Live weather data** (temperature, humidity, cloud cover, wind speed & direction, WMO weather condition) via Open-Meteo — no API key required.
- **Multi-language support** (**English**, **Polski**, **Deutsch**) — switchable from the web UI or the ACAP `Language` parameter (`en`, `pl`, `de`), covering the web interface, video overlay, weather descriptions, wind directions, status logs, and Open-Meteo geocoding.
- **Flexible location selection** — search by city/town name (Open-Meteo / GeoNames geocoding) or enter exact `lat, lon` GPS coordinates.
- **Customizable video overlay** (`axoverlay` + Cairo) — choose screen corner, font size, background transparency (`0–100%`), toggle visibility, and display crisp vector weather icons.
- **Embedded web configuration UI** (`html/index.html`) — built-in city search, instant data fetch button, live progress bar, refresh countdown, activity log, and overlay preview.
- **Automated versioning & builds** — `bump_version.sh` and Docker-based `build.sh` using `acap-native-sdk:aarch64`.

## Downloads

### Signed ACAP Package (Recommended)

Download the latest Axis-signed `.eap` package from the **[GitHub Releases](https://github.com/jazzu79/acap_weather/releases/latest)** page:

- **[signed_ACAP_Weather_1_0_8_aarch64.eap](https://github.com/jazzu79/acap_weather/releases/download/v1.0.8/signed_ACAP_Weather_1_0_8_aarch64.eap)** — ready for direct installation in the AXIS camera web UI (*Apps → Add app*).

### Legacy Unsigned Builds

Earlier unsigned `aarch64` builds are archived in [`releases/`](releases/).

## Build Requirements

- Docker with the `acap-native-sdk:aarch64` image

## Building from Source

```bash
./build.sh
```

Or specify an explicit version:

```bash
./build.sh --version=1.0.8
```

### Optional Camera Deployment

To deploy directly with `./build.sh --install`, create a local `.eap-install.cfg` file (ignored by Git):

```ini
axis_device_ip=<CAMERA_IP>
user=<USERNAME>
password=<PASSWORD>
```

## License

[MIT](LICENSE)
