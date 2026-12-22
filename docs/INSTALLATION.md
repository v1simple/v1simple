# Installation and recovery

[First setup and controls](../README.md#get-started) · [USB profile backup](USB_PROFILES.md)

## Hardware and safety

Use a Waveshare ESP32-S3-Touch-LCD-3.49 and a Bluetooth-enabled Valentine One Gen 2.

| Board | Marking | Backlight | Panel reset |
| --- | --- | --- | --- |
| V1 | PCB Rev1.0, no sticker | GPIO8 | GPIO21 |
| V2 | PCB Rev1.1, V2 sticker | GPIO42 | EXIO5 |

Firmware detects the board at boot. An unknown revision leaves both reset pins passive and the display dark. [Board documentation](https://docs.waveshare.com/ESP32-S3-Touch-LCD-3.49)

Set up over USB. Verify vehicle wiring and power protection separately. A lithium cell can overheat in a parked vehicle. Consider a battery-free board for permanent mounting. Vehicle thermal behavior is unverified.

## Upgrading existing device data

The [web installer](https://www.v1simple.com/) installs standard firmware with automatic shutdown. For a soldered power button, use [car-install](#car-install-update).

| Choice | What changes |
| --- | --- |
| **Update and preserve data** | Writes the app and web interface at `0x20000`. Keeps settings, profiles, audio, bootloader and partition table. Requires the supported standard layout. |
| **Erase and fresh install** | Writes from zero. **Clears internal settings, networks and profiles even with Erase device off.** |

Both keep SD contents. A valid SD backup can restore settings at boot. Boot also migrates [profiles and slots](USB_PROFILES.md#upgrading-existing-device-data) and restores missing stock Ku/Photo audio.

### Interrupted update

If the web installer shows **Update failed**, check the rest of the message.

- **“The update may be incomplete.”** Disconnect USB-C. Hold **Power + GEAR** while reconnecting, then choose **Retry preserving update** to write the same verified firmware. If you reopened the installer, choose **Update and preserve data**.
- **No incomplete-update warning.** Choose **Retry preserving update** to retry the download or device selection.

There is no automatic rollback. Avoid **Erase and fresh install** during recovery because it clears internal data. For car-install, repeat the command below.

Restart and check the Dashboard version, settings and profiles.

### Car-install update

Check out the release tag, install the [build tools](DEVELOPMENT.md#build-from-source), connect USB-C and run from the repository root.

```sh
./build.sh --car --upload
```

This edition disables software shutdown. On the supported layout it writes the bootloader, partition table and app, preserving settings, profiles, audio and SD. **`--all` overwrites LittleFS. `--reset` erases flash.**
