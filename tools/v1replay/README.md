# v1replay

A macOS command-line test tool that advertises the Valentine One Gen2 BLE
service and drives v1simple through the same connection and packet paths used by
hardware.

This directory is intentionally source-only. It contains no recorded input,
captures, exported packets, screenshots, videos, or replay fixtures. The demo
and multi-alert bench are generated deterministically in memory.

## Privacy boundary

Private replay input must remain outside every Git checkout. `v1replay` resolves
the supplied path and refuses to open it when any parent directory contains a
`.git` marker. It also:

- never prints input paths, filenames, source labels, notes, or timestamps;
- discards absolute timestamps after deriving relative playback offsets;
- never includes the private input path in replay evidence;
- writes path-free resolved scenario values only when `--scenario-evidence` is
  explicitly given;
- writes exports to standard output only; and
- runs a source-tree safety check before every build.

The local `.gitignore` blocks common capture, data, media, and export formats as
defense in depth. Do not bypass it with a forced Git add.

The repository's staged-snapshot privacy scanner independently enforces this
source allowlist and detects replay-shaped JSON even when it is renamed. The
tracked pre-commit and pre-push hooks both run that scanner. For an
[official publisher checkout](../../docs/DEVELOPMENT.md#official-publisher-checkouts),
activate them once per clone with `./scripts/setup-hooks.sh` from the repository
root; the script requires the official repository as `origin`. Fork contributors
should follow the [contributor-fork privacy checks](../../docs/DEVELOPMENT.md#contributor-forks)
while keeping their fork as `origin`.

## Build

```bash
cd tools/v1replay
./scripts/build.sh
```

The build needs the Xcode command-line tools and no network access. It uses
`swiftc` directly so the Bluetooth permission descriptions in `Resources/Info.plist`
can be embedded in the executable.

The first run may request Bluetooth permission for the terminal application
that launched the tool. If advertising does not start, enable that application
under System Settings → Privacy & Security → Bluetooth.

## Safe use

Generated stimuli require no data file:

```bash
.build/v1replay demo
.build/v1replay demo --paused
.build/v1replay demo --speed 4 --loop
.build/v1replay bench
.build/v1replay bench --blink-profile steady
.build/v1replay bench --blink-profile stress
.build/v1replay bench --exit-on-complete
.build/v1replay bench --reader-qualification
.build/v1replay bench --ku-qualification
.build/v1replay bench --photo-label-qualification
.build/v1replay bench --junk-qualification
.build/v1replay bench --profile-controls-qualification
.build/v1replay bench --persistence-coverage
.build/v1replay bench --scenario /external/input.json \
  --scenario-evidence /external/run/replay_scenario.json --machine-events
.build/v1replay export --bench --format csv
.build/v1replay export --synthetic --format lightblue
.build/v1replay idle
.build/v1replay crib
```

Without `--scenario`, `--reader-qualification`, `--ku-qualification`,
`--photo-label-qualification`, `--junk-qualification`,
`--profile-controls-qualification`, or `--persistence-coverage`,
`bench` uses the generated default stimulus at approximately 3 Hz. Its 276-second
Phase 0 base covers a resting lead, K and Ka ramps, a priority handoff, complete
two- and three-row alert tables, card removal and restoration, a long Ka approach,
42 seconds of X/K/Ka mute and content-change exercises, and a 32-second tail
without alerts. That tail also changes detector volume and mode settings. The
default sequence then appends the 12-second Ku qualification and the 10-second
Photo qualification described below, for a total duration of 298 seconds.
The scenario owns those idle periods, so generic
`--idle-lead` and `--idle-tail` values are not added to it. It waits for the
display subscription and the firmware's alert-data request before starting;
if either becomes unavailable during playback, its clock pauses until both are
ready again. `--no-alerts`, `--no-wait`, and `--always-alerts` are therefore
rejected for managed playback.
`--exit-on-complete` closes the peripheral and returns after the resting tail.
The unified bench instead uses `--machine-events`, keeps the peripheral alive
through the complete external evidence window, and then stops its process group.
Core and display windows use the same managed emulator in idle mode, so the
complete bench never depends on a physical V1.

The bench starts with X, K, Ka, Laser, and Ku enabled and Custom Frequencies
disabled so the generated scenario remains complete before a profile is
applied. After V1Simple writes settings, the emulator honors the individual
band switches and Custom Frequency definitions when deciding which authored
alerts to report. A filtered priority row is removed; if another row remains,
that first retained row becomes the reported priority.

`v1replay bench --reader-qualification` selects the separate 68-second generated
display exercise. It holds each X/K/Ka
primary frequency while isolating strength, mute-color, and direction changes,
then exercises every directed arrow change. A final 12-second card/blink matrix
places every band in the primary and both secondary slots, with unique alert
identities and an explicit priority row. Four seconds of clear input precede
and follow the exercise. The normal product replay remains unchanged.
The existing resolved scenario evidence
retains the exact selected values and their hash. These authored cases provide
coverage opportunities; they do not guarantee particular camera or OCR errors.
The emulator only emits stimuli; it does not analyze camera pixels.

`v1replay bench --ku-qualification` selects only the 12-second generated
exercise: idle, one steady Ku primary, then K/Ka/Ku together with K, Ka, and Ku
each taking the flashing priority role, followed by a clear. Ku remains bit 4
in alert rows and uses the physical K bit in the display image pair. The same
exercise is appended to every default bench run.

The default bench then appends a 10-second Photo exercise. It sends only the
vendor-defined representation—K-band alert rows with a nonzero Photo type—and
rotates an ordinary K alert, a Ka alert, and the Photo alert through priority.
This makes the camera capture the single-Photo presentation as well as ordinary
K/Ka primaries with Photo confined to a secondary card. The resolved scenario
and per-stimulus evidence retain each row's Photo type.

`v1replay bench --photo-label-qualification` selects a focused 32-second
exercise for camera review. It holds each of the seven named Photo subtypes
steady for four seconds using the same K-band frequency, strength, and front
direction, bracketed by two seconds of clear input. This isolates rendered
label legibility without changing detector settings.

The default bench includes a four-second junk-out transition at replay second
256: an ordinary K alert, the same priority row with its protocol junk bit set
while the counter blinks J/blank, and finally an empty alert table while that
counter blink remains. `v1replay bench --junk-qualification` selects only this
transition for a short camera capture. Both resolved-scenario and per-stimulus
evidence retain the junk bit, the two exact counter planes, and their visible
characters; the emulator does not infer a verdict from camera output.

`--persistence-coverage` selects a separate 64-second ordinary radar sequence
for observing the configured Alert persistence. It does not change that setting
or establish that persisted content was displayed correctly.

### Profile controls qualification

`v1replay bench --profile-controls-qualification --machine-events` selects a
separate 89-second generated sequence at 3 Hz (267 samples, last at 88⅔ seconds).
It does **not** apply settings. Apply this explicit test profile through
V1Simple, and establish that the complete apply/readback succeeds before the
first active row at second 12:

- Detector K, Ka, and Laser enabled; Custom Frequencies enabled.
- Detector sweep index 0: **24000–24200 MHz**; index 1: **33900–35000 MHz**.
- In-the-Box K box edited to **24050–24150 MHz**, enabled. Other boxes use
  defaults. K **Mute outside** and **Unmute inside** enabled; other bands'
  box actions disabled.
- Speed mute and volume fade disabled; Alert persistence zero. Detector mode,
  display policy, and main/muted volumes remain explicitly recorded test settings.

These sweeps fit the emulator's two reported sections and cover both required
bands. A physical V1's live reported sections must govern any physical V1 write;
the emulator's section bounds are a fixture, not a hardware capability claim.

| Replay seconds | Authored rows (MHz) | Expected behavior with that profile |
|---|---|---|
| 0–12 | Clear | Apply/readback lead; elapsed time alone does not prove apply success |
| 12–15 | K 24049 | Outside box: DUT requests mute |
| 15–18 | K 24050 | Inclusive lower edge: DUT releases its mute |
| 18–21 | K 24150 | Inclusive upper edge: stays unmuted |
| 21–24 | K 24151 | Outside edited upper edge: DUT requests mute |
| 24–27 | K 24151 priority + K 24100 | Inside secondary prevents global box mute; DUT releases |
| 27–29 | Clear | Clear encounter |
| 29–32 | K 24049 | DUT requests mute |
| 32–35 | K 24049 priority + Ka 33950 | Ka action disabled: DUT releases |
| 35–38 | Ka 33950 | Unselected band alone stays unmuted |
| 38–40 | Clear | Clear encounter |
| 40–43 | K 24049 | DUT requests mute |
| 43–46 | Laser priority + K 24049 | Laser prevents box mute; DUT releases |
| 46–48 | Clear | Clear encounter |
| 48–51 | K 24049 | DUT requests mute |
| 51–53 | Clear | DUT releases its mute on clear |
| 53–56 | K 24000 | Scan lower edge admitted; outside box requests mute |
| 56–59 | K 23999 | Scan excludes row; emitted clear releases owned mute |
| 59–62 | K 24200 | Scan upper edge admitted; outside edited box requests mute |
| 62–65 | K 24201 | Scan excludes row; emitted clear releases owned mute |
| 65–68 | Ka 33900 | Scan lower edge admitted; no Ka box action |
| 68–71 | Ka 33899 | Scan excludes row |
| 71–74 | Ka 35000 | Scan upper edge admitted; no Ka box action |
| 74–77 | Ka 35001 | Scan excludes row |
| 77–79 | Clear | Separates the following explicit starting-mute control |
| 79–82 | Ka 33950 | **One modeled detector mute ON checkpoint**; DUT should leave it muted |
| 82–85 | New K 24100 | Explicit Unmute inside must produce a DUT mute OFF request |
| 85–89 | Clear | Tail; no authored mute OFF |

All rows before second 79 are authored unmuted with no detector mute checkpoints.
The final seed remains authored muted through the tail, so the scenario cannot
fake the required DUT unmute. Received commands change the live modeled mute
state, which subsequent `infDisplayData` packets report. This preset is separate
from the default scenario and does not modify its samples.

Authored mute belongs to the current timeline sample. Looping, restarting, or
seeking therefore restores that sample's authored value when no live command
owns mute. A deliberate DUT or console override survives those transport
controls and held samples until the next authored mute edge (or an explicit
console release). The idle tail retains the last authored mute state.

With `--machine-events`, a valid DUT mute request produces
`state: "dut_mute_command"`, `schemaVersion: 1`, `muted`, and
`hostMonotonicNs`. This timestamps the peripheral's received-command callback.
Correlate it with `stimulus_requested` and notification delivery events; it is
distinct from the one authored `detector_mute` checkpoint. Resolved scenario
evidence retains the authored rows; stimulus evidence contains the rows after
the emulated detector's scan filter.

This exercise can observe real DUT profile writes/readback requests, actual BLE
mute requests, and the DUT display through camera capture. Scan exclusion and
returned soft-mute state are modeled by the emulator. It does not establish RF
reception, physical V1 speaker behavior, all-actions-off behavior, or rejection
of an invalid profile. Camera and command evidence must establish results;
generating the expected sequence alone is not a pass.

Normal bench playback defaults to the `scenario` priority blink profile. As a
provisional generated assumption, it blinks only during the authored
multi-alert intervals (93 samples total) and leaves all single-alert periods steady.
This is deliberately isolated in `BenchScenario.swift` so later external input
evidence can replace the assumption without changing firmware or packet
semantics. Physical display behavior is checked by the camera leg.
The selected priority band and arrow use their independent image1/image2 bits
in lockstep; Ku uses the physical K bit. `--blink-profile steady` is the
negative control; `--blink-profile stress` blinks every active priority band
and arrow (765 samples) as the worst-case repaint control. `--blink-arrow`
remains a legacy alias for the stress profile.

The long approach derives only the aggregate cadence, approximate durations,
and strength envelope recorded during diagnosis: roughly 95 seconds mostly at
one bar, a rise toward three bars, and a 20-second six-bar plateau. The final
part of the approach is interrupted by the separate mute exercise at seconds
201–243. Its broad direction transitions are authored deterministic
stimulus because the private input's exact direction sequence is not available.
It is not a sample-for-sample copy and no replay fixture is stored here.

Private external input can still be replayed when it is stored outside every
Git checkout:

```bash
.build/v1replay play /path/outside/any/git/replay-input.json
```

The same input can drive the managed bench transport:

```bash
.build/v1replay bench --scenario /path/outside/any/git/replay-input.json
```

Managed external playback uses the encounter's resolved offsets and idle samples,
waits for the display subscription and alert-data request, and freezes that
timeline if readiness is lost. `--scenario-evidence <output>` writes the exact
resolved sample values used for packet construction as JSON. The document and its
`scenario_resolved` machine event contain a SHA-256 hash, counts, and a generic
origin token, but never the private input path.

Relative `offsetSeconds` values are preferred. Legacy ISO-8601 `timestamp`
values are accepted for compatibility, converted to relative offsets in memory,
and discarded. Other consumed sample fields are `strength`, `frequencyGHz`,
`direction`, and `muteState`; top-level protocol fields are `band` and
`frequencyMHz`.

Generated integration inputs may override `band` per sample, set `active: false`
for a real count-zero clear, and provide `phaseIndex` from 0 through 9999. A phase
index is exposed as the generic label `external_N`; arbitrary source labels and
notes are not imported. Omitted fields preserve the legacy single-band active
row and `external` phase. These fields do not create mode or volume checkpoints.

The `export` command prints derived packet streams to standard output. Bench
export intentionally supports only the machine-readable CSV format. Keep any
redirected output outside Git as well. A later external bench runner can save:

```bash
.build/v1replay export --bench --format csv > /external/run/replay/expected.csv
```

The destination must remain outside every Git checkout. `v1replay` itself does
not create `expected.csv` or any other artifact.

### Expected bench CSV

`export --bench --format csv` emits one row per nominal 3 Hz timeline step:

```text
offset_s,phase,active_alert_count,priority_frequency_mhz,priority_band,priority_direction,priority_bars,scenario_arrow_blink,card_1_frequency_mhz,card_1_direction,card_1_bars,card_2_frequency_mhz,card_2_direction,card_2_bars
```

Frequencies are integer MHz, bands are stable `X`/`K`/`Ka`/`KU`/`LASER` tokens,
directions are `FRONT`, `SIDE`, or `REAR`, and absent priority/card fields are empty. The
`scenario_arrow_blink` column records authored scenario intent independently of
an explicit steady or stress control. Priority fields drive the main display
packet. Card fields list active secondary alerts in alert-table order with their
raw 0–8 strength projected onto the six-cell card meter as `(raw * 6 + 4) / 8`.

The CSV describes transmitted active state, not the renderer's card-grace
cache. Raw camera recordings can retain initial card appearance, persistence,
slot reuse, and removal during Phase 0.

### Playback keys

| Key | Action | Key | Action |
|---|---|---|---|
| `space` | pause or resume | `n` | step one sample |
| `.` | next strength change | `,` | previous change |
| `r` | restart | `m` | cycle mute override |
| `]` / `[` | double or halve speed | `p` | toggle display power |
| `1` | reset to 1× | `q` | quit |

## Protocol behavior

The tool advertises the V1 service, four core characteristics, and two
compatibility characteristics. B2CE subscription is transport readiness; managed
bench playback also waits for v1simple to request alert data. B4E0 remains
optional because the packets generated here fit B2CE.

The emulator retains incomplete command frames and drains complete frames in
wire order. Incoming v1simple commands require a valid checksum and the
`DA E6` request header. The connect handshake answers version, serial, voltage and all-volume
queries, and alert rows are withheld until `reqStartAlertData` unless
`--always-alerts` is selected. While managed playback is waiting for that
request, it emits idle `infDisplayData` packets with TS Holdoff cleared, as a
physical V1 does to grant accessories a transmission time slice. Those baseline
packets do not start or advance the authored encounter.

The serial reply uses the fixed synthetic identity `REPLAY0001`. ESP 3.016,
page 14 specifies ten ASCII bytes and a checksum (payload length 11); no physical
detector serial is read or retained by the emulator.

`reqBatteryVoltage` (`0x62`) returns a fixed synthetic 13.8 V in
`respBatteryVoltage` (`0x63`). ESP 3.016, page 39 encodes integer volts and the
decimal portion as two bytes: `0D 08`. This models voltage at the V1 connector;
it does not measure the host, tablet battery, or physical DUT supply. The normal
checksummed short reply is `AA D6 EA 63 03 0D 08 E5 AB`. Protocol and software
transport tests cover that reply; JBV1 displaying it requires separate app
observations.

Each active bench step sends a complete alert table with one priority row,
followed by display data derived from that row. Empty steps send an explicit
count-zero table. Generated broadcast information uses `D8 EA`; targeted
replies use `D6 EA`. `--blink-bogey` and the priority-arrow blink profiles
select deterministic live stimulus variants. `--header draft` exists only to
reproduce historical host fixtures; current firmware rejects its noncanonical
`DA E4` frames and it must not be used for device qualification.

With `--machine-events`, notification events include sequence, characteristic,
payload identity, and host monotonic time. CoreBluetooth accepting an update
does not prove that the DUT received, parsed, or rendered it.

`detector_command` records each complete request decoded at the emulated
detector, including its exact frame and payload, command sequence, transport
generation, the characteristic whose write completed it, model acceptance or
rejection, and the resulting modeled settings. It is emitted before the next
queued request changes that state. Its host monotonic timestamp is taken after
complete-frame decoding, rather than at on-air receipt. Acceptance means the
model handled the request without a syntax rejection; verify reply notifications
and result fields separately. The event does not establish durable state-file
storage or physical detector behavior. A partial frame produces no command
event. No central identifier is included.

For an event-driven external controller, give stdin a PTY: `n` steps, `.` seeks
to the next change, and `r` restarts. These use the same controls as the
interactive console; a plain pipe does not enable key input. Pausing does not
refresh the held sample. For continuous detector traffic during external UI
operations, run a scenario with generously bounded phases and repeated samples,
then seek to the next phase when its assertions complete. Wait for
`stimulus_requested` and the associated notification evidence after each action,
and use `q` for graceful shutdown and state-file flushing.

For a bench with both a DUT and a companion app, `--hide-after-subscribe` stops
the emulator's advertisement once the DUT subscribes to short notifications.
The service, replies and existing BLE link remain active. Advertising resumes
after the last short subscriber leaves, permitting upstream recovery. This
prevents the app from discovering the upstream fixture instead of the DUT;
confirm the app's actual selected device as well. The default remains visible.
`advertising_state` machine events report the local CoreBluetooth advertising
flag, whether the option is configured, display subscription and
`hiddenAfterSubscribe`, with a host monotonic timestamp. These are local stack
observations, rather than an independent on-air capture. Each snapshot reads
the current CoreBluetooth property on its owned queue; a stop request alone
cannot set the hidden observation. Asynchronous stop completion is reobserved
for up to half a second without issuing another stop request.

Host tests cover packet construction and session decisions. Physical BLE subscription,
notification delivery, firmware rendering, and visible pixels require
integration, serial, or camera evidence.

### Controlled command ACK fault

`bench --command-ack-hold-ms 7000 --machine-events` exposes B6D4 with acknowledged
writes and delays the first canonical START (0x41) ATT response by seven seconds.
Command parsing, replies, and notifications continue on the peripheral queue.
The fault is consumed once per process, so a reconnect receives normal ACKs.
Disconnect, subscription-owner loss, power loss, or stop cancels the pending
response instead of sending it into a later session. Machine events
`command_ack_held`, `command_ack_released`, and `command_ack_cancelled` retain
the command, characteristic, configured hold, and host monotonic time.

Use `--command-ack-hold-ms 0` for acknowledged writes without a delayed response.
Omitting the option retains the normal write-without-response characteristic.
The option is restricted to bench and accepts 0–10000 milliseconds; it cannot
be combined with a handshake-notification hold. The top-level `bench.sh` accepts
the same option. This exercises a physical DUT command-write timeout when used
with hardware, not a subscription timeout: CoreBluetooth owns its generated
CCCD and does not expose that subscription ACK for application delay.

Managed playback freezes its authored deadline whenever the short display
subscription or START request is missing. Both initial admission and recovery
send idle ID31 at the configured idle cadence once the short subscription is
available. This grants the accessory time slice needed to request START after
a full disconnect; the pending authored sample resumes after admission.

## Verification

```bash
python3 verify/check_publication_safety.py
python3 verify/verify_protocol.py
env DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  CLANG_MODULE_CACHE_PATH=.build/clang-cache \
  xcrun swift test --disable-sandbox
env DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  python3 Tests/test_peripheral_lifecycle.py
```

The publication check enforces the source-only tree and scans publishable text
for common local-path, timestamp, credential, and private-key markers. The
protocol verifier compiles `V1Protocol.swift`, feeds its in-memory packet matrix
to the firmware parser, and never reads external replay input. The Swift test
suite covers the scenario timeline and CSV.
The lifecycle runner compiles the actual Player, Peripheral, Session, packet
plan and evidence owners against a software CoreBluetooth module. It covers
subscription replacement, initial/reconnect START admission, frozen deadlines,
stop/restart/seek, authored mute loops and external-command precedence, and
compares requested bytes with software-accepted notifications. The admission
test's central permits START only after canonical idle ID31; the runner does
not run firmware or open a physical radio.

## Limitations

- macOS controls the BLE connection interval.
- Legacy whole-second timestamps are spread evenly within each second.
- The tool intentionally refuses all replay input stored in Git, including
  private repositories.
- A synthetic pass does not replace raw capture or real-V1 camera evidence for
  a claimed firmware fix.

## Detector settings state

Interactive `demo`, `play`, and `idle` sessions persist accepted user bytes,
mode, volume, and committed custom-sweep definitions beside the emulator
binary. A later emulator process restores that detector state and serves it on
the normal ESP readback requests, matching the durable settings behavior users
expect from a V1. Use `--state-file PATH` to select an isolated state file.

Managed bench runs always use a new run-local state file. The final file is
retained with the raw run so a profile Apply has direct evidence of what the
emulated detector stored without contaminating the next bench run.

The default sweep table has two slots. An explicit persisted table determines
the modeled capacity, from 2 through 64 contiguous indices; unused slots have
both frequency edges zero. Maximum-index and complete-table replies retain
that capacity, including unused slots. A final write commits the complete
candidate atomically, and a rejected batch leaves the active table unchanged.
Transport reset discards pending writes. A region change restores the two
default active definitions and keeps any additional slots unused. This lets
an app's six-row editor be tested with an explicitly selected six-slot fixture;
the configured capacity is a model choice, not physical-detector qualification.
