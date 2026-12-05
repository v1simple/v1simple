# V1Simple

A free touchscreen for the **Valentine One Gen 2** on the **Waveshare ESP32-S3-Touch-LCD-3.49**, V1 or V2.
See alerts over Bluetooth, save detector profiles, and customize colors and audio.

## Get started

1. [Install standard firmware](https://www.v1simple.com/) with a desktop browser and USB-C data cable.
   Choose **Erase and fresh install** for a new board or **Update and preserve data** for an existing standard installation.
   For a soldered power button, use [car-install](docs/INSTALLATION.md#car-install-update).
2. Press **RESET**. Power on your V1 Gen 2 with Bluetooth enabled. Drive connects automatically.
3. Hold **BOOT** for 4 to under 10 seconds and release to enter Maintenance. V1Simple alerts stop during Maintenance and reboot.
4. Join **V1-Simple**, password **setupv1simple**. Use your saved credentials if changed or restored from SD.
   Stay connected if warned of no internet. In Maintenance only, open [192.168.35.5](http://192.168.35.5) or the displayed address. Change the default password in **Settings**.
5. Choose **Exit** or hold **BOOT** for 4 seconds. Maintenance WiFi closes. Drive shows fresh alerts when ready.

**Other BOOT controls in Drive**

- **0.3 to under 4 seconds, then release** — open brightness and volume sliders. Repeat to save and close. A live alert takes the screen.
- **Two short releases less than 0.6 seconds apart** — toggle stealth.
- **10 seconds or longer, then release** — stay in Drive and request OBD pairing. The OBD badge shows progress or why pairing could not start.

Choose **First use** in Maintenance or the installer to practice in your browser, then check your display.
The dashboard’s **Proxy display label** replaces **PROXY** with a preset or up to 8 printable ASCII characters while a phone is connected. Disconnect to see the profile name.

## Updating

A preserving update keeps settings, WiFi networks, profiles and audio. Fresh install erases internal data even with **Erase device** off. SD data is preserved.
[Recover an interrupted update](docs/INSTALLATION.md#upgrading-existing-device-data)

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
