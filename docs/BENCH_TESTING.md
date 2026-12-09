# Bench testing

The bench checks what a driver would see and hear on the release firmware.

![Top view of the bench with the V2 and V1 displays at left, the V1G2 detector and Android tablet at right, the Plugable USB hub above the tablet, and the cameras, CAN and power equipment below.](images/bench-layout.svg)

## Equipment

- V1Simple V2 running the candidate firmware and an optional V1 board for comparison.
- Valentine One Gen2 detector and an Android tablet running JBV1.
- Plugable USBC-HUB7BC USB hub for both display boards, the detector camera, and the microphone.
- OBDLink CX and a CAN adapter that supplies known vehicle speeds.
- USB-controlled power switches, two cameras to watch the display and detector, and a microphone to capture alerts.

## Method

1. Verify the target board and installed firmware. Record the starting settings.
2. Apply a repeatable input. For example, cut detector power while changing the simulated speed, then check whether the V2 display shows the new speed.
3. Compare the expected response with the camera, microphone or device readback. Mark each check **pass**, **fail** or **incomplete** if evidence is missing. The V1 comparison does not determine the V2 result.
4. Restore the starting state and keep the original observation alongside any retry.

[Bench setup and test commands](behavior/UNATTENDED_BENCH.md)
