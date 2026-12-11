# Bench testing

We use this bench to check what a driver would see and hear on V1Simple release firmware. For the display and detector used in a vehicle setup, see [Installation and recovery](INSTALLATION.md#hardware-and-safety).

![Top view of the bench with the V2 and V1 displays at left, the V1G2 detector and Android tablet at right, the Plugable USB hub above the tablet, and the cameras, CAN and power equipment below.](images/bench-layout.svg)

## Equipment

### Display, detector, and speed

| Product | How we use it |
| --- | --- |
| Waveshare ESP32-S3-Touch-LCD-3.49 | Runs V1Simple on a 3.49-inch, 172 × 640 touchscreen. We use the V2 board (PCB Rev1.1) for release bench checks and keep a V1 board (PCB Rev1.0) for comparison. [Waveshare documentation](https://docs.waveshare.com/ESP32-S3-Touch-LCD-3.49) |
| Gigastone 8 GB MLC microSDHC | Removable storage used to check V1Simple's SD-backed settings and profiles. [Gigastone MLC card information](https://www.gigastone.jp/mlc-v30) |
| Valentine One Gen2 | The physical Bluetooth radar and laser detector. We check pairing and reconnection, and compare its display with V1Simple during live Ka tests. [Valentine Research specifications](https://www.valentine1.com/v1-info/specifications/) |
| Lenovo Tab One (TB305FU) | 8.7-inch Android tablet running JBV1 for app compatibility and Bluetooth proxy tests. [Lenovo specifications](https://psref.lenovo.com/Detail/Tablet/Lenovo_Tab_One?M=ZAF00008US) |
| OBDLink CX | Bluetooth Low Energy OBD-II adapter. It sends the bench's simulated vehicle speed to V1Simple. [OBDLink specifications](https://support.obdlink.com/support/solutions/articles/43000746707-obdlink-cx-adapter-notes) |
| CANable 2.0 | USB-to-CAN/CAN FD adapter used with host software to simulate vehicle-speed replies. The bench speed checks use classic CAN at 500 kbit/s. [CANable documentation](https://canable.io/) |
| Flipper Zero | IR remote for the bench. [Flipper Zero product information](https://flipper.net/) |

Our Flipper Zero files and other internal bench files are kept private.

### Cameras, microphone, and power

| Product | How we use it |
| --- | --- |
| ELP USB global-shutter camera | Watches the V1Simple screen for visible alerts, clearing, and timing. We use its 1280 × 720 mode at a nominal 200 fps. The exact camera SKU and lens are unconfirmed. |
| Razer Kiyo | A second camera aimed at the Valentine One Gen2 so we can compare both displays in the same run. The Kiyo supports 1080p at 30 fps or 720p at 60 fps. [Razer specifications](https://mysupport.razer.com/app/answers/detail/a_id/3558/kw/softwares) |
| Antlion Audio ModMic USB | External microphone aimed at the V1Simple speaker to check announcements and mute behavior. The mic supports up to 48 kHz at 16 bits, and the directional capsule is rated for 100 Hz to 10 kHz. The voice tests save mono, 16-bit PCM at 22.05 kHz. [Antlion specifications](https://antlionaudio.com/products/modmic-usb) |
| Plugable USBC-HUB7BC | Powered seven-port USB 3.0 hub. On this bench it power-cycles either Waveshare board independently and connects the Kiyo and microphone. [Plugable specifications](https://plugable.com/products/USBC-HUB7BC) |
| Atolla CH-207U3 | Secondary powered USB hub for the ELP camera, relay controller, and CAN adapter. [Atolla specifications](https://atolla.us/products/atolla-7-ports-powered-usb-3-0-hub-with-european-adapterch-207u3) |
| DSD TECH SH-UR04A | Four-channel USB relay. It switches the 12 V feeds to the physical detector and OBDLink CX independently. [DSD TECH specifications](https://www.deshide.com/product-details_SH-UR04A.html) |

A Mac runs the bench tools and records video and audio. The OBD setup also uses a 12 V supply and a female J1962 OBD-II socket harness for the CX.

## Method

Start with one driver-visible expectation and write a regression against the firmware or dashboard on the Mac. Exercise event ordering directly. For a fix, run the same test against the affected source and the candidate. Keep the regression for future builds.

Use the actual unit for the final observation. Identify the board and image, apply the same input, and keep the original recording or independent readback alongside the result. A contradictory observation fails the claim. Missing input or evidence leaves it unmeasured. Restore the unit after the run.

| Behavior | What the Mac proves | What the bench observes |
| --- | --- | --- |
| Laser over an active radar alert, count enabled | The voice worker queues the laser phrase and “two bogeys.” | The microphone records the omitted count on the affected build and the spoken count on the fix. |
| Save a proxy name, then immediately tap Exit | The dashboard waits for a matching settings readback before reboot. Late settings recovery updates the Bluetooth name. | An independent scanner sees the new name in the first and subsequent advertisements after the car unit restarts. |
| Programming and sweep writes | The proxy forwards the programming bytes, all six sweep slots, commit and readback to the intended endpoints. | The Android compatibility run checks the actual editor when its interaction with the proxy needs verification. |

[Bench setup and test commands](behavior/UNATTENDED_BENCH.md)
