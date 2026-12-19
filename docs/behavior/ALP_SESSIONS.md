# ALP laser sessions

A new engagement starts with unknown gun and direction. The display may carry
a known label across updates only within the same nonzero session generation.
Two sessions can arrive back to back without an idle frame between them.

## From UART to alert

The [ALP runtime](../../src/modules/alp/alp_runtime_module.cpp) reads UART2 on
GPIO2 at 19200 baud, 8N1. A frame needs a recognized header and checksum
`(b0 + b1 + b2) & 0x7f`. Raw byte activity controls link silence.
[Drive](../../src/drive_runtime.cpp) uses recent **valid frames** for power presence.

Detections `98 00 E3` and `98 02 00` refresh the watchdog. A targeted B0
heartbeat in mode `01` can open a session. A gun ID alone cannot open one.
Rearming from teardown keeps the session. Opening from idle or listening
increments the generation and clears the prior identity.

| Condition | Runtime result |
|---|---|
| Raw UART silence greater than 3000 ms | Return to `IDLE`, close an open session and reset link/warm-up admission state. |
| Listening heartbeat timeout greater than 3000 ms | Return to `IDLE`. |
| Alert watchdog greater than 15000 ms without a detection rearm | Enter `TEARDOWN`; repeated targeted heartbeats do not refresh this watchdog. |
| Eight consecutive rejected frame candidates in the alert path | Enter `NOISE_WINDOW`; valid traffic or its 35000 ms maximum leads to teardown. |
| D0–D3 register frame ending in FD during alert | Enter `TEARDOWN`. |
| Teardown age greater than 5000 ms | Enter `LISTENING` and close the session; teardown housekeeping does not extend its entry time. |

`process()` evaluates state timeouts before parsing queued frames. It can close
one session and parse a trigger opening the next in the **same call**. A display
consumer can therefore observe active → active with a different generation.
After teardown timeout, heartbeat reopening is suppressed for that process pass;
an explicit detection frame can still open the next engagement immediately.

## What the driver sees

The 35-second startup window begins with the first valid frame. The runtime
withholds unconfirmed warm-up activity. Gun identification or LID deployment
can confirm it. Heartbeat confirmation depends on mode and startup timing.

An identified gun remains live through teardown. An unknown gun becomes
inactive at teardown. Targeted `01` supplies front direction. Rear requires a
recognized gun with DLI/LID `03` or `04`. Front takes precedence within the session.

The [pipeline](../../src/modules/display/display_pipeline_module.cpp) and
[painter](../../src/modules/display/display_presentation.cpp) both check
identity. An abnormal return to listening may hold context for under one
second. Normal listening modes `02`, `03` and `04` end that hold.

A session can open and close in one UART batch. The pipeline consumes the
completed event once and measures persistence from its actual close time.
A live V1 warning takes priority over that history. Only live ALP suppresses
a duplicate V1 laser warning. [Display priorities](../VALENTINE_PHILOSOPHY.md)

[Runtime tests](../../test/test_alp_runtime) · [Session tests](../../test/test_alp_display_session) · [Scheduling](../../scripts/test_display_scheduler_lifecycle.py)
