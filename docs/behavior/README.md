# Behavior traces for maintenance

These notes explain maintained behavior paths, including the five failures
repaired in `daf32ed`: how input reaches its final consumer, what changes at
that boundary, and the exact limits of the tests.
Use them to give a bounded agent enough context to handle one behavior without
rediscovering the repository. They are source navigation and executable
contracts; source and observed behavior remain authoritative.

Read [AGENTS.md](../../AGENTS.md) and
[Valentine's philosophy](../VALENTINE_PHILOSOPHY.md) first. Each trace covers its
named path and operating conditions.

## Choose the behavior

| Symptom or change | Trace to read | What the fix closes |
|---|---|---|
| Profile frequency-box controls, automatic mute ownership, or applied app policy | [In-the-Box](IN_THE_BOX.md) | Explicit audio choices, complete-table classification, manual precedence, and detector-specific persistence. |
| USB profile replacement or an unrelated slot edit changes volume/dark-mode overrides | [USB profiles](USB_PROFILES.md) | v4 carries the complete slot modifier state through export, validation, replacement and modeled NVS reload. Legacy imports have explicit defaults. |
| Older Gen2 detailed alert rows disappear, including before version discovery | [V1 protocol: detailed alerts](V1_PROTOCOL.md) | Documented D6 and D8 alert destinations reach the alert table; origin, checksum and payload validation remain enforced. |
| Custom-sweep apply times out even though a reply arrived during the send | [V1 protocol: AutoPush](V1_PROTOCOL.md) | The three refresh requests and final commit use a boundary captured before sending; older queued replies remain ineligible. |
| A new unidentified ALP engagement keeps the preceding gun name | [ALP sessions](ALP_SESSIONS.md) | The final display setter retains a known gun only within the same nonzero session generation. |
| Correct visible fields fail after an admitted camera translation/scale | [Camera fields](CAMERA_FIELDS.md) | Every pixel reader consumes the registered pose; genuinely wrong content still fails. |
| Saved colors, reboot retention, or alerts/cards that remain visible | [Unattended bench](UNATTENDED_BENCH.md) | Actual browser Save, independent readback, physical pixels and bounded clear/reappearance scenarios, with automatic settings restoration. |
| JBV1 connection, preferences, detector programming, profile Save, full volume ranges, separate soft mute, or proxy handoff | [Unattended bench](UNATTENDED_BENCH.md) | Real Android app control, cold-restart preference restoration, independent command/readback evidence, physical display checks and preserving cleanup. |
| Sliders, recovered auto-off, power input, shutdown snapshots, or retrying storage writes | [Runtime and recovery boundaries](RUNTIME_RECOVERY.md) | Live policies continue across presentation ownership; uncertain storage cannot authorize a replacement; power input is independent of supply reporting. |

Each trace follows the entrypoint, admission rules, state owner, downstream
consumer, terminal outcome and alternate paths that can overwrite the result.
Its regression section distinguishes production code from test substitutes.

## Maintenance transfer and log lifecycles

`src/modules/wifi/maintenance_write_routes.h` declares each maintenance POST
route's body reader, size limit and query/multipart admission. Both socket
preflight and typed route registration use that table; domain services retain
payload validation and mutation.

The pinned NetworkClient repair in `scripts/patch_arduino_network_progress.py`
services an enrolled task watchdog only when bytes move. Plain/raw/multipart
request bodies, response headers, static files, streamed JSON and cached JSON
share this transport. Buffer reads own receive progress, including single-byte
form readers and bounded error-response drains. A stalled read/write uses a
2500 ms idle deadline and closes its socket; partial transfers cannot restart
an idle window through an outer retry. The plain-body, protocol-line and multipart upload-byte readers
also bound their idle waits and close incomplete connections.
`test_http_transfer_lifecycle.py` compiles these production owners against
simulated sockets, time and watchdog state; it does not measure physical WiFi
scheduling or reset behavior.

`ProductEventLog::pruneRetention` admits a writer only after a clean directory
scan and successful metadata accounting. It selects the retained paths without
deleting files, so a failed preflight preserves existing logs. Approved pruning
runs in a second scan under the same SD lock; a later failure may leave some
approved old files removed, but never admits the writer. Child-open failure
cannot masquerade as EOF, and a failed scan leaves logging disabled until a successful later boot.
Resume appends to the existing log without using read-open failure as evidence
of absence. `test_product_event_log` covers failure, disabled admission,
recovery, oldest-first reclamation and the 2 MiB/file-count bounds.

BLE bond recovery records an unfinished restore in NVS before writing the first
bond. On a later boot, `restoreOrBackupBleBondsAtBoot` resumes missing records
before proxy advertising, preserving newer pairing keys already in NVS. The
backup writer rejects snapshots captured before recovery started. Until recovery
finishes, existing bonds remain usable, but backup replacement, automatic bond
deletion and NimBLE's oldest-bond eviction are deferred. Missing storage or a
bond set that exceeds available capacity can leave recovery pending; the complete
SD source is retained rather than silently reduced. Normal completed recovery
releases these guards, including intentional deletion. `test_ble_bond_backup_writer`
models separate volatile and durable tables, interrupted writes, reboot, storage
failure and snapshot delivery; it does not establish physical flash durability.

Bond schema migration binds its pending marker to the exact SD archive before
asking NimBLE to clear bonds. A failed clear retains the old schema and blocks
radio and backup admission until the original archive is available for a retry.
After the new schema is recorded, boot completes restoration from that archive
before enabling the radio, including after power loss between clear and restore.
A legacy pending marker without archive identity requires manual review before
destructive continuation. `test_ble_bond_bootstrap.py` exercises the actual
startup, writer and restore owners against modeled NVS and NimBLE outcomes.

## Where the proof ends

Delayed settings recovery also reconciles connection admission. If provisional
OBD-disabled settings already completed the V1 cycle, a recovered saved OBD
adapter reenters the ordinary V1 settling phase before its initial connection.
This does not replay the BLE connection callback, detector capture or AutoPush.
Early recovery and teardown retain their existing gates; ordinary mid-session
user toggles still wait for the next V1 cycle. `test_settings_runtime_recovery.py`
runs the actual recovery/dispatch methods with the real coordinator and OBD
state machine through late, early, disconnected, teardown, proxy-only and
unpaired cases. Its BLE links and peripheral replies are scripted; it does not
qualify physical OBD connection behavior.

A passing layer establishes that layer's stated behavior:

| Evidence | Establishes | Requires separate evidence |
|---|---|---|
| Real parser/queue with injected bytes | Admission, ordering and decoded state under those inputs | Physical BLE callback scheduling and detector-version interoperability |
| Real settings import/reload with mocked storage | Schema rules, serialized state and modeled transaction/reload behavior | Physical USB transfer, flash durability and post-reboot device readback |
| Real AutoPush owner with injected transport replies | Request ordering, freshness, verification and terminal owner state | Actual detector writes and outer durable-operation recapture |
| ALP runtime, pipeline and real display setter | Session identity, composed owner, retained text state and expiry | Physical UART reception, panel pixels and speaker behavior |
| Procedural camera pixels | Reader geometry and mismatch controls | Actual optics, rendered font, acquisition and video decoding |
| Retained original video plus timing and stimulus witnesses | The observed fields and transitions in that recording | Other modes, omitted stimuli, RF performance or vehicle environments |

For example, a replay with zero persistence and continuing idle packets cannot
qualify a nonzero hold that must expire without another packet. A replay that
contains no ALP events cannot qualify the ALP repair. Storage readback does not
establish that a detector applied the stored settings.

## Focused verification

From the repository root, serialize PlatformIO invocations:

```sh
python3 scripts/run_native_tests_serial.py --env native-sanitized \
  test_usb_profile_document test_usb_profile_protocol \
  test_ble_queue_alert_integration test_auto_push_module test_alp_display_session
python3 scripts/test_usb_profiles.py
V1_BEHAVIOR_PYTHON="$(./scripts/bench_python.sh --visual)"
PYTHONPATH=scripts "$V1_BEHAVIOR_PYTHON" -m unittest scripts.test_read_replay_fields
"$V1_BEHAVIOR_PYTHON" scripts/test_camera_preflight.py
```

These commands exercise host fixtures. They do not flash or run a physical
bench. Choose the relevant subset for a later small change; the individual
traces name the exact regressions. Keep full release qualification for release
work. A tool that fails before running cases supplies no product result.

### Verification while writing this guide

On 2026-09-25, with production code at `daf32ed` and the two test improvements
described in the traces:

- Five native suites passed **164 cases**: USB document 32, USB protocol 21,
  alert queue/parser 6, AutoPush 102, and ALP composition 3. Changed fixtures were
  rerun after their edits.
- USB host tests passed **26 cases**; pixel-reader tests passed **9 cases**;
  camera preflight's direct runner passed its **10 test functions**.
- The six-case alert suite failed three D6 cases with only the pre-fix parser
  substituted in an isolated copy, including the new normal B4E0 input path.
- A fresh read of five eligible frames from a retained original video matched
  all **20 primary fields**. Cards were not applicable in those samples. This
  checked actual decoding, not a new capture or a complete replay review.

These are dated results, not substitutes for verifying a later source change.

## Bounded agent assignment

Copy this and fill in the bracketed fields. Assign one behavior per agent;
share a production file only when one agent owns its edits.

```text
Investigate [specific observed symptom] in [read-only / repair] mode.
Read AGENTS.md, docs/VALENTINE_PHILOSOPHY.md and [one trace path].
Use the trace's owner functions and tests to start; recheck them in this checkout.
Follow the actual entrypoint to the final consumer, including validation,
queued work, persistence/reload, presentation setters or result publication
that can change the outcome. Read each relevant caller and downstream owner.

Allowed edit scope: [named production/test files, or none].
Preserve [specific unaffected contract and compatibility cases from the trace].
Use [specific existing suite/command] and add a regression only when it closes
a consequential missing boundary. Use the real owning code across the failure
boundary. Identify every hardware/service/storage substitute.

Before repairing, reproduce a factual failure through the normal entrypoint
and record expected versus actual output. Then show the same trigger passing
and the unchanged controls still passing. If this cannot be demonstrated,
report the unproven condition and the next exact observation needed.

Return: cause and owner; input-to-output path; changed behavior; actual test
results; what the fix closes; what remains untested. Identify an out-of-scope
owner before handing its work back. Update the trace if the contract changed.
Keep private device evidence outside public files. Device operations need
their own stated task scope; do not infer them from a host-test request.
```

The trace replaces repeated discovery, not engineering judgment. A report is
useful when another person can identify the failing boundary, reproduce it,
and understand the limits of the result. More findings or more checks are not
the objective.
