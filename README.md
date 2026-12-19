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
| 0.3 to under 4 seconds | Open brightness and volume sliders. Repeat to save and close. |
| Two short presses, releases less than 0.6 seconds apart | Toggle stealth. |
| 4 to under 10 seconds | Enter Maintenance, even during an alert. |
| 10 seconds or longer | Request OBD pairing. Check the OBD badge for the result. |

A live alert closes the sliders. Practice the controls in **First use** in Maintenance or the installer.

## Change settings

**You won’t get alerts from V1Simple in Maintenance or while it reboots. No exceptions.**

1. Hold **BOOT** for 4 seconds and release.
2. Join **V1-Simple** with password **setupv1simple** or use your saved credentials. Stay connected even without internet.
3. Open the address on the display, usually [192.168.35.5](http://192.168.35.5). Change the default password in **Settings**.
4. Choose **Exit** or hold **BOOT** for 4 seconds and release. Drive resumes with fresh detector data.

[Install and recover](docs/INSTALLATION.md) · [Back up profiles](docs/USB_PROFILES.md) · [How it works](docs/behavior/README.md) · [Build and test](docs/DEVELOPMENT.md) · [Get help](CONTRIBUTING.md)

Independent project, unaffiliated with Valentine Research, Inc. [MIT license](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md)
