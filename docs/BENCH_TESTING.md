# Bench testing

| Goal | Tool | Effect on the board |
| --- | --- | --- |
| [Check installed firmware](behavior/UNATTENDED_BENCH.md) | `./behavior-bench.sh run` | Uses the installed image. Tests can change settings, reboot the board and operate a connected tablet. |
| [Build and record a replay](DEVELOPMENT.md#verify-a-change) | `./bench.sh --replay --camera` | **Flashes firmware** from a clean checkout. Select the board with `DEVICE_PORT` first. |
| [Read a recording](behavior/CAMERA_FIELDS.md) | Open `visual_fields_result.json` beside `replay/` | Offline. No board required. |

Use a parked setup. Maintenance and reboots interrupt alerts. For [controlled replay](../tools/v1replay/README.md), switch off the physical detector and keep other boards out of range.

## Raw replay

Start the board in Maintenance. The host must be able to join **V1-Simple** and reach [192.168.35.5](http://192.168.35.5) to read settings before upload. **COMPLETE** confirms capture. Check the separate [visual comparison](behavior/CAMERA_FIELDS.md) for the screen result.

## Recordings

Keep recordings, settings and tablet screens outside Git. Give `behavior-bench.sh run` a new absolute directory with `--out-dir`. Raw replay creates a separate directory per run under `~/.local/share/v1simple/bench/<board>/runs/`. Set `BENCH_ARTIFACT_ROOT` to use another private location. Use a path without symlinks.

Keep the board and firmware identity, input source and independent observations with each result. For example, check the microphone recording to confirm which words the driver heard. Report missing measurements separately from observed failures. Restore the equipment and verify its original settings.

## Equipment

This example shows one way to connect the board, detector, tablet, cameras and speed simulator. Choose the equipment for the check you plan to run.

![Example bench layout with two V1Simple boards, detector, tablet, cameras, CAN adapter and power controls](images/bench-layout.svg)

| Check | Example equipment |
| --- | --- |
| Display and saved data | Waveshare ESP32-S3-Touch-LCD-3.49 V2 with microSDHC, plus a V1 board for comparison |
| Pairing and live Ka | Valentine One Gen2 with a camera aimed at its display |
| Phone control | Android tablet running JBV1 |
| Simulated speed | CANable 2.0 at 500 kbit/s, J1962 harness and powered OBDLink CX |
| Screen and speech | Global-shutter camera at 720p and nominal 200 fps, USB microphone recording mono 16-bit PCM at 22.05 kHz |
