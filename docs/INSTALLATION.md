# Installation and recovery

## Hardware and safety

Waveshare ESP32-S3-Touch-LCD-3.49 and BLE-enabled Valentine One Gen 2.

### Board revision — read before ordering

- **V1** — PCB Rev1.0, no sticker. Backlight GPIO8, panel reset GPIO21.
- **V2** — PCB Rev1.1, V2 sticker. Backlight GPIO42, panel reset EXIO5.

V2 replaced V1 in shipments after June 8, 2026. Firmware probes GPIO21/EXIO5 at boot. Unknown revision keeps both pins passive and the screen dark. [Board documentation](https://docs.waveshare.com/ESP32-S3-Touch-LCD-3.49)

### Safety

Flash and test over USB. Verify protected vehicle power and wiring separately. A lithium cell can overheat in a parked vehicle. Consider a no-battery board for permanent mounting. Vehicle thermal behavior is unverified.

## Install and configure

[Get started](../README.md#get-started) covers setup and mode changes. Both browser choices install standard firmware with automatic shutdown. Use [car-install](#car-install-update) for a soldered power button.

## Upgrading existing device data

- **Update and preserve data** requires the supported standard layout. Writes only the app and web interface at `0x20000`. Preserves bootloader, partition table, NVS, LittleFS and SD. Layout changes require release-specific instructions.
- **Erase and fresh install** writes from zero, clearing internal settings, networks and fallback profiles even with **Erase device** off. SD survives. A valid SD backup can restore settings at boot.

Boot migrates supported profiles and Auto-Push slots and restores missing stock Ku/Photo announcements. Above ten profiles, delete unused entries and restart. [Profile migration and USB readback](USB_PROFILES.md#upgrading-existing-device-data)

**After a download failure**, choose **Retry preserving update** to download again.

**After an interrupted write**, one app slot prevents automatic rollback. Hold **Power + GEAR** while connecting USB-C. **Retry preserving update** reuses the verified bytes. After reopening, choose **Update and preserve data**. For car, repeat the command below. Restart and verify the Dashboard version, settings and profiles.

### Car-install update

Check out the release tag, install [prerequisites](DEVELOPMENT.md#build-from-source) and connect USB-C data. From the checkout root run

```sh
./build.sh --car --upload
```

`esp32-s3-car-install` disables software shutdown. On the supported layout, this command writes the bootloader, partition table and app. Settings, internal profiles, audio and SD are preserved. **`--all` overwrites LittleFS. `--reset` erases flash.**
