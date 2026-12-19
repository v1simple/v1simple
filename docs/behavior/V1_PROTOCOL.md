# Detector packets and Apply

The [Bluetooth callback](../../src/ble_connection.cpp) records the detector
session, time and ingress sequence on arrival. The [queue](../../src/modules/ble/ble_queue_module.cpp)
reassembles B2CE byte streams and B4E0 indexed chunks. It keeps the first
receipt time even when the frame spans several notifications. A gap invalidates
unfinished frames. A session change invalidates queued work for the old session.

## Radar on screen

The [parser](../../src/packet_parser.cpp) accepts Gen2 `respAlertData` (`0x43`)
from the V1 on D6 and D8, including before version discovery. Both require
seven data bytes, valid framing and the applicable checksum. `infV1Busy`
remains D8-only.

A canonical searching display packet with a lit Ka, K or X lamp can take the
screen immediately, including Quiet Screen. The live painter follows the
transmitted bands, arrows, strength, counter, mute and blink images. With no
supported row it paints `--.---` and clears secondary cards. All transmitted
arrows remain visible when the priority direction is unknown. Live ALP and V1
laser retain their existing precedence. During lamp-only radar a screen tap
toggles V1 audio mute. Frequency-based mute and voice still require detailed
evidence. The lamps never publish an alert table. The parser tracks the manual
mute target across packets so a clear and reappearance between touch polls, or
a detector session reset, cancels a pending tap.

A newer positive display whose lamps exclude the detailed priority's band
withdraws the table from presentation, including its frequency and display
hold. K and Ku share the same lamp. Direction, elapsed time, and a compatible
band alone cannot establish an emitter change. After a contradiction a blank
image or a return to the earlier band cannot reinstate the old numbers. The
next complete detailed publication supplies identity again. A count-zero table
clears the preceding radar indication. The next affirmative display can take
the screen again even while the phone pauses detailed updates.

The parser retains the last renderable priority of the aggregate V1 encounter,
including display-owned laser. When that encounter clears, it records the clear
packet's receipt time and a revision before later frames can replace the live
snapshot. The pipeline consumes each completed encounter at most once and uses
that source timestamp for the configured persistence window. A delayed drain
cannot restart the window. Resetting the detector session invalidates this
history; switching slots cannot revive a completed encounter from the previous
policy. A newer live encounter still owns display and voice. Completed history
is display-only and never queues a voice announcement for an obsolete alert.

## Phone handoff

The [proxy tests](../../test/test_ble_proxy_alert_stream) follow commands and
notifications across phone and detector changes. Both sessions must still
match at delivery. A connected phone can stop the detailed alert stream.
Stop alone cannot clear an alert.

With the stream paused, clearance by display alone requires a successful
stop from the same phone, known Gen2 firmware with the 4.1039+ capability
and a later steady All-Bogeys A display. Both raw images must be `0x77`,
with zero strength and band/arrow images, scanning on, display on, non-Euro
mode 1, display-active off and no mute. The last table and any newer positive
partial row must be over 1,500 ms old at display receipt. Restarting the
stream or replacing either session ends this exception.

## Apply and readback

[Auto-Push](../../src/modules/auto_push/auto_push_module.cpp) executes commands.
The [settings coordinator](../../src/modules/settings_operation/settings_operation_coordinator.cpp)
tracks the operation across retries and restarts.

1. Capture the current detector state. Validate the session, capabilities,
   competing owners and requested settings before writing. For a region change
   with custom sweeps, disable custom filtering and verify the region first.
2. Request sections, maximum index and definitions separately. Each reply must
   have entered after its own request began. A reply during the write counts.
   An older queued reply cannot become fresh through late parsing.
3. The [command worker](../../src/ble_commands.cpp) checks permission again
   before writing. `IN_FLIGHT` means admitted. The actual pre-write sequence
   excludes packets received while waiting for the worker. Polling keeps the
   original boundary. An unsent retry samples a new one.
4. Write the used definitions. The last used index commits. Require a changed
   revision, fresh ingress and canonical result zero before readback.
5. Read every index including disabled entries. Preserve unowned definitions
   exactly. The detector can calibrate requested frequencies within the same
   section. Verify any final user bytes and require the same live session
   before reporting success.

[Alert reception](../../test/test_ble_queue_alert_integration) · [Command transport](../../test/test_ble_command_transport) · [Auto-Push](../../test/test_auto_push_module) · [Apply lifecycle](../../scripts/test_settings_apply_lifecycle.py)
