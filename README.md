# V1Simple

See your **Valentine One Gen 2** detector’s mode, band, frequency and direction at a glance. V1Simple is a free Bluetooth display for the **Waveshare ESP32-S3-Touch-LCD-3.49** (V1 or V2).

## Get started

1. **Install.** For a new standard board, open the [web installer](https://www.v1simple.com/) in a desktop browser with Web Serial. Hold **Power + GEAR** as you connect a USB-C data cable. Choose **Erase and fresh install**. [Existing boards and car-install](#updating)
2. **Drive.** Press **RESET**. Power on the detector with Bluetooth enabled. V1Simple connects automatically.
3. **Maintenance.** Hold **BOOT** for 4 seconds and release. **You won’t get alerts from V1Simple in Maintenance or while it reboots. No exceptions.**
4. Join **V1-Simple**, password **setupv1simple**, or use your saved or SD-restored credentials. Stay connected if warned of no internet. Open the displayed address (normally [192.168.35.5](http://192.168.35.5)). Change the default password in **Settings**.
5. **Return to Drive.** Choose **Exit** or hold **BOOT** for 4 seconds. Wi-Fi closes. Drive resumes on fresh detector data.

### BOOT controls in Drive

| Press, then release | Result |
| --- | --- |
| 0.3 to under 4 seconds | Open brightness and volume sliders. Repeat to save and close. Live alerts take the screen. |
| Two short releases less than 0.6 seconds apart | Toggle stealth. |
| 4 to under 10 seconds | Enter Maintenance, even during an alert. |
| 10 seconds or longer | Stay in Drive. Request OBD pairing and show the result on the OBD badge. |

Practice the controls in **First use** in Maintenance or the installer. The Dashboard’s **Proxy display label** replaces **PROXY** while a phone is connected. Disconnect to see the profile name.

## Updating

- **Existing standard board on the supported layout** — choose **Update and preserve data**. Settings, networks, profiles and audio survive.
- **Car-install with a soldered power button** — use the [car-install command](docs/INSTALLATION.md#car-install-update).
- **Fresh install** erases internal data even with **Erase device** off. SD contents survive. [Update recovery](docs/INSTALLATION.md#upgrading-existing-device-data)

## Before mounting in a vehicle

Use USB for setup. Verify vehicle wiring and power protection. A lithium cell can overheat in a parked vehicle. [Board and battery guidance](docs/INSTALLATION.md#hardware-and-safety)

## Get help

Include the Dashboard firmware version and board revision (if known) in [bug reports](https://github.com/v1simple/v1simple/issues). [Report security issues privately](https://github.com/v1simple/v1simple/security/advisories/new).

[How the firmware works](docs/behavior/README.md) · [Build and test](docs/DEVELOPMENT.md) · [Bench testing](docs/BENCH_TESTING.md) · [Contributing](CONTRIBUTING.md) · [USB profile backup](docs/USB_PROFILES.md) · [Security](SECURITY.md)

Independent project, unaffiliated with Valentine Research, Inc. [MIT license](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md)
