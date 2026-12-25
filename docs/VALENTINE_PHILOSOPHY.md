# Valentine's Law

V1Simple gives live warnings priority. A laser warning gets the same immediate
attention as Ka. A driver can turn the speaker down to zero and still see the alert.

“Valentine’s Law” is this independent project’s interpretation of Mike Valentine’s
published work. Valentine Research has no affiliation with the project and has
not endorsed it. [Attribution](../THIRD_PARTY_NOTICES.md)

## Display priorities

1. Show the current threat promptly. Include band, strength and the number of sources.
2. Keep direction faithful to each source. An ALP laser arrow can change color
   while [V1 radar arrows](../src/modules/display/display_arrow.cpp) retain their own directions.
3. Give the driver the available evidence. Frequency alone cannot identify a false alarm.

## The screen/speaker contract

The [frame composer](../src/modules/display/render_frame_composer.cpp) selects
the first available view in this order.

1. Live ALP laser, with concurrent V1 radar on a card and duplicate V1 laser hidden.
2. Live V1 alert.
3. Held ALP alert.
4. Held V1 alert.
5. Normal view.

A live warning closes sliders and cancels preview. When it clears, the driver
can reopen the sliders. [Rendering](../src/modules/display/display_update.cpp)
skips unchanged frames and forces a redraw on mode changes.

**Warm-up exception.** [ALP](behavior/ALP_SESSIONS.md) withholds unconfirmed
startup traffic. A gun ID, LID deployment or eligible heartbeat can confirm a
session. The runtime checks the boot window and mode before accepting a heartbeat.

**Volume belongs to the driver.** If you turn the detector knob during speed
mute, V1Simple keeps your choice even if speed data drops out and returns
at low speed. Without a knob change, low speed can reduce the volume again
when valid readings resume. [Speed and volume recovery](behavior/RUNTIME_RECOVERY.md#speed-and-volume)

A new priority alert releases a volume fade. [In-the-Box](behavior/IN_THE_BOX.md)
can mute detector audio while keeping alerts visible.

**Phone control.** While a phone app is connected through the proxy,
V1Simple leaves mute and volume automation to the app. You can still tap a
live alert to mute or unmute it. V1Simple skips new voice announcements and
lets an announcement already playing finish. Disconnect to return control
to V1Simple.

## Sources

- About Radar Detectors — https://www.valentine1.com/v1-info/about-radar-detectors/
- Evaluating Radar Detector Tests — https://www.valentine1.com/v1-info/tech-reports/evaluating-radar-detector-tests/

Specification, as distributed in VR's official repositories:

- ESP Specification 3.015 §2 p.7 (request priority), p.26 (blink method and rate),
  p.27 (`infDisplayData` layout), Table 9.1 p.34 (bar graph map)
