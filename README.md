# V1Simple

A free, customizable touchscreen for your **Valentine One Gen 2**. See alerts,
save detector profiles, and adjust colors and audio. V1Simple connects over
Bluetooth and runs on the **Waveshare ESP32-S3-Touch-LCD-3.49**, revision V1 or V2.

**[Install standard V1Simple →](https://www.v1simple.com/)** — use a desktop browser
and a USB-C data cable. No programming or build tools needed.
For the soldered-power-button edition, follow the
[car-install update instructions](docs/INSTALLATION.md#car-install-update).

## Get started

1. **Install standard firmware.** Open the [browser installer](https://www.v1simple.com/) and follow
   its preparation steps. For a new device, choose **Erase and fresh install**.
   For an existing standard installation, choose **Update and preserve data**.
2. **Start the display.** Press **RESET** after installation. Power on your V1
   Gen 2 with Bluetooth enabled; V1Simple scans for it automatically.
3. **Customize.** Hold **BOOT** for four seconds, then release. The device
   restarts into maintenance mode. V1Simple alerts stop when you enter Maintenance
   and resume when Drive is ready. Join **V1-Simple** WiFi with password
   **setupv1simple**, then open **[http://192.168.35.5](http://192.168.35.5)**.
4. **Return to the display.** Click **Exit** at the top of the web page. The
   device restarts into normal operation and disconnects the maintenance WiFi.

Use your saved WiFi credentials if changed or restored from SD. If your phone
or computer says this network has no internet, stay connected. Change the default
password in **Settings** during first setup. The web page is only available in
maintenance mode.

By default, the profile-name area shows **PROXY** while a phone is connected to the proxy.
Use **Proxy display label** on the maintenance dashboard to pick a preset or enter
up to eight printable ASCII characters. Disconnecting restores the current profile name.

For quick brightness and volume changes, briefly press **BOOT**, use the
screen sliders, then press **BOOT** again to save and close.

Choose **First use** in the maintenance menu or the browser installer's finish
steps to practice reading alerts and learn the controls. The examples stay in
your browser and do not change device settings; the guide ends with checks on
your actual display.

## Updating

For the car-install edition, use the [car-install update instructions](docs/INSTALLATION.md#car-install-update).
For standard firmware, **Update and preserve data** updates both firmware and the web interface while
keeping settings, WiFi networks, profiles, and stored audio on supported existing
installations. **Fresh install erases internal saved data**, even with the
optional erase checkbox off. SD-card contents remain intact.

If a browser update is interrupted, retry **Update and preserve data**. See
[installation and recovery](docs/INSTALLATION.md) for the button sequence,
board identification, and upgrade details.

## Get help

- Start with [installation and recovery](docs/INSTALLATION.md) for setup or update problems.
- Use [GitHub Issues](https://github.com/v1simple/v1simple/issues) for questions and bugs.
  For a bug, include the firmware version shown in the Maintenance Dashboard and the board revision if known.
- [Report suspected vulnerabilities privately](https://github.com/v1simple/v1simple/security/advisories/new).

## Before mounting in a vehicle

Start with USB power. Vehicle installations need a verified, protected supply
and wiring. Consider the no-battery board: a lithium cell in a parked vehicle
can overheat. This project does not verify vehicle power or thermal behavior.

[Build and test](docs/DEVELOPMENT.md) ·
[Contributing](CONTRIBUTING.md) ·
[USB profile backup](docs/USB_PROFILES.md) ·
[Security](SECURITY.md)

MIT licensed; see [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY_NOTICES.md).
Independent project; not affiliated with or endorsed by Valentine Research, Inc.
