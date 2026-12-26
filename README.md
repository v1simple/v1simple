# V1Simple

See your Valentine One Gen 2’s mode, alerts, frequency and direction on a **Waveshare ESP32-S3-Touch-LCD-3.49** (V1 or V2). No phone required.

## Get started

1. **Install over USB.** Open the [web installer](https://www.v1simple.com/) in a desktop browser with Web Serial. Hold **Power + GEAR** while connecting a USB-C data cable.
2. **Choose the install.** On a new board, choose **Erase and fresh install**. Updating a standard board? Choose **Update and preserve data**. [Car edition or interrupted update](docs/INSTALLATION.md#upgrading-existing-device-data)
3. **Drive.** Press **RESET** and switch on the detector. V1Simple connects automatically.

[Check power and battery guidance before mounting in a vehicle.](docs/INSTALLATION.md#hardware-and-safety)

## BOOT controls in Drive

Release **BOOT** to select a command.

| Press | Result |
| --- | --- |
| 0.3 to under 4 seconds | Open the brightness and voice-volume sliders. Wait a second and repeat to save and close. |
| Two short presses, each at least 0.3 seconds, with releases less than 0.6 seconds apart | Toggle stealth. |
| 4 to under 10 seconds | Enter Maintenance, even during an alert. |
| 10 seconds or longer | Request [OBD pairing](docs/INSTALLATION.md#obd-vehicle-speed) with an OBDLink CX or vLinker FD+. Enable OBD in Maintenance first and wait for an idle Drive display. |

A live alert closes the sliders. If the OBD badge says **USE IDLE**, wait for live and retained alerts to clear and try again. Open **First use** in Maintenance or the installer for a walkthrough.

## Change settings

**V1Simple stops alerts during Maintenance and reboots.**

1. Hold **BOOT** for 4 seconds and release.
2. Join **V1-Simple** with password **setupv1simple** or use your saved credentials. Stay connected even without internet.
3. Open the address on the display, usually [192.168.35.5](http://192.168.35.5). Change the default password in **Settings**.
4. Choose **Exit** or hold **BOOT** for 4 seconds and release. Drive resumes with fresh detector data. If the browser asks you to review a save or unsaved changes, review them before choosing **Exit** again.

[Install and recover](docs/INSTALLATION.md) · [Back up profiles](docs/USB_PROFILES.md) · [How it works](docs/behavior/README.md) · [Build and test](docs/DEVELOPMENT.md) · [Changelog](CHANGELOG.md) · [Get help](CONTRIBUTING.md)

Independent project, unaffiliated with Valentine Research, Inc. [MIT license](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md)
