# Installation and recovery

## Hardware and safety

- Waveshare ESP32-S3-Touch-LCD-3.49, board revision V1 or V2
- Valentine One Gen 2 with BLE enabled

### Board revision — read before ordering

Waveshare discontinued the V1 board and says shipments switched to V2 after
2026-06-08. The firmware supports both revisions with automatic detection and
routing at boot:

| Board | Backlight | Panel reset |
|---|---|---|
| V1 | GPIO8 | GPIO21 |
| V2 | GPIO42 | EXIO5 |

Detection samples GPIO21 and EXIO5 as complementary reset/TE candidates before
enabling the display outputs. If the revision cannot be identified safely, the
firmware leaves the swapped candidates passive and the screen dark.

Identify the revision before flashing:

| | V1 | V2 |
|---|---|---|
| PCB silkscreen | Rev1.0 | **Rev1.1** |
| QC sticker on the case | none | **V2** |

The revision numbering is confusing: silkscreen `Rev1.1` is the *newer* V2
board. Waveshare documents the revision change at
<https://docs.waveshare.com/ESP32-S3-Touch-LCD-3.49>.

### Safety

Use the board's USB connection for the documented bench, flash, and test path.
The `esp32-s3-car-install` build only changes firmware shutdown behavior; it is
not vehicle-power wiring guidance. Any vehicle installation needs a separately
verified, protected power supply and wiring.

The cased board is sold with and without a lithium cell. A lithium battery left
in a parked vehicle can exceed its rated temperature range. Choosing a
no-battery variant for a permanently mounted install avoids that; this project
does not verify thermal behavior in any configuration.

## Install and configure

Follow [Get started](../README.md#get-started) to flash, connect the detector, open Maintenance and return to Drive.
For a soldered power button, use the [car-install update](#car-install-update). Both browser options install standard firmware with automatic shutdown.

## Upgrading existing device data

- **Update and preserve data** writes only the application, including its web interface. The bootloader, partition table, NVS, LittleFS and SD card stay intact.
  Use it on an existing standard installation with the supported partition layout. A layout change requires release-specific instructions.
- **Erase and fresh install** clears internal settings, saved networks and fallback profiles, even with **Erase device** off.
  SD data is preserved. A valid SD backup can restore settings at boot.

Older supported profile and Auto-Push data migrate atomically at boot. For a catalog over 10 profiles, delete unused entries in **Profiles** and restart.
Apply or Auto-Push programs the detector. Firmware supplies missing stock Ku and Photo announcements when updating an older sound library. [USB profile migration and readback](USB_PROFILES.md#upgrading-existing-device-data)

**Interrupted update.** The board has one app slot and cannot roll back automatically. Hold **Power + GEAR** while connecting USB-C to re-enter the bootloader.
Choose **Retry preserving update** to reuse the verified download, or **Update and preserve data** if you closed the installer.
For car-install, repeat the command below. After the update, restart, open Maintenance and check settings and profiles.

### Car-install update

The car-install edition keeps software shutdown disabled for a soldered power
button. Check out the release tag you want and install the [build
prerequisites](DEVELOPMENT.md#build-from-source). Connect the board with a
USB-C data cable. Run this command from the root of that checkout.

```sh
./build.sh --car --upload
```

The build selects `esp32-s3-car-install` and uploads firmware with its embedded
web interface. On the supported partition layout, NVS settings, LittleFS files
(including internal profiles and audio), and SD-card contents survive the update. Use
this command as written for an update. The `--all` option also writes the
filesystem, and `--reset` erases flash.
