# Bench testing

[Check installed firmware](behavior/UNATTENDED_BENCH.md) · [Read a recording](behavior/CAMERA_FIELDS.md) · [Build and upload](DEVELOPMENT.md#verify-a-change)

![Bench layout with two V1Simple boards, the detector, tablet, cameras, CAN adapter and power controls](images/bench-layout.svg)

## Equipment

| What we check | Equipment |
| --- | --- |
| Display and saved data | Waveshare ESP32-S3-Touch-LCD-3.49 V2, V1 comparison board and Gigastone 8 GB microSDHC |
| Pairing and live Ka | Valentine One Gen2 and a Razer Kiyo aimed at its display |
| Controlled alerts | Mac running [v1replay](../tools/v1replay/README.md) with the physical detector off |
| Phone control | Lenovo Tab One TB305FU running JBV1 |
| Simulated speed | CANable 2.0 at 500 kbit/s, J1962 harness and powered OBDLink CX |
| Screen and speech | ELP global-shutter camera at 720p, nominal 200 fps, and Antlion ModMic USB recording mono 16-bit PCM at 22.05 kHz |
| Power and control | Plugable USBC-HUB7BC and Atolla CH-207U3 hubs, DSD TECH SH-UR04A relay, 12 V supply and Flipper Zero remote |

## Method

Identify the board, firmware and source of the input. Compare the expected behavior with an independent observation. For example, listen to the microphone recording to confirm the words a driver hears. A playback request alone cannot confirm them.

Keep the recording or readback with the result. Distinguish a contradictory observation from a missing measurement. Restore the equipment and verify its original settings.
