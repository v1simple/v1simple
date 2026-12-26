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
| **Erase and fresh install** | Writes from zero. **Clears internal settings, networks, profiles and Bluetooth pairings even with Erase device off.** |

Both keep SD contents. After an erase, boot with the original SD card to recover
its valid settings backup. If the unit already started without the card, power
off, reinsert the card and start again before changing settings or profiles.
Settings or profile changes you save without the card take priority over the
card’s settings backup.
New Bluetooth pairings merge with saved pairings when the card returns.
Boot also migrates [profiles and slots](USB_PROFILES.md#upgrading-existing-device-data)
and restores missing stock Ku/Photo audio.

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

## OBD vehicle speed

Use an OBDLink CX or vLinker FD+ with a vehicle that supplies standard OBD-II
speed. V1Simple looks for the FD+ Bluetooth LE advertisement, which can appear
as `vLinker FD-IOS`. Choosing OBD disables the phone proxy.

1. In Maintenance, select **OBD** on the Dashboard and save. Power only the
   adapter you intend to pair.
2. Choose **Exit**, wait for an idle Drive display, then hold **BOOT** for at
   least 10 seconds and release. If the badge says **USE IDLE**, wait for live
   and retained alerts to clear and try again.
3. The OBD badge on the normal Drive display shows the Bluetooth link. Check
   **Saved OBD Devices** in Maintenance to confirm the adapter was saved.

If a saved adapter loses power, turn it back on and allow the configured
**OBD Retry Interval** for reconnection. If it still cannot connect, try
pairing it again from an idle Drive display. With GPS enabled, the displayed
speed can also come from GPS.
