# Runtime and recovery boundaries

## Screen ownership and live policy

`DriveLoopCoordinator::tick` delivers ALP input and heartbeat presence to
`PowerModule` before checking an auto-off expiry on every drive tick. A newly
arriving heartbeat therefore cancels the timer even at its expiry boundary.
Sliders retain their presentation ownership while the real parsed-frame quiet
policy runs through `DriveRuntime::processParsedPolicies`. Its existing parsed
edge, boot hold, phone ownership and detector-operation gates still apply.
The forced BLE tail drain remains active; queued V1 input can preempt sliders
on the following tick.

Slider paint is throttled. A pending brightness adjustment still reaches PWM
when BOOT closes the menu or an alert takes over, without another slider
frame. A power warning can suspend the menu and restore its pending brightness.
Only fields the user edited are staged for persistence. An edit made before
settings recovery completes stays in RAM and merges into recovered settings
before the next save. Recovery refreshes unedited sliders and preserves an
open preview's actual edits. Alert preemption schedules pending persistence
without opening storage on the presentation path.

`PowerModule::process` also reconciles recovered settings with current presence.
An armed, absent detector with a newly enabled interval starts a full interval
from recovery. Repeated ticks do not renew a running timer. Disabled auto-off
cancels it; car builds retain their no-auto-off contract.

Power captures its own 32-bit clock after battery/button work, instead of using
the earlier loop timestamp. An ALP loss during the pass therefore starts a full
inactivity interval. A slow ADC trigger also precedes the critical-warning
anchor, so that acquisition cannot confirm its own warning. After the full
five-second warning, a distinct successful low reading is still required;
an unavailable, zero or recovered reading cancels shutdown. After an unavailable
confirmation, the display returns to its current owner until another successfully
measured low voltage starts a new warning. A distinct reading
already acquired during the warning may be reused.

`test_drive_runtime_policies.py` exercises real touch, coordinator, ALP/power,
quiet policy and parser/queue owners. `test_settings_runtime_recovery.py`
executes actual failed NVS read, settings recovery and timer expiry. Peripheral
input and output are modeled; these tests do not qualify a physical ALP, GPS or
detector connection.

The ALP composition includes advancing phase clocks in normal/sliders views
and at rollover. `test_power_runtime_lifecycle.py` executes actual battery
acquisition/cache methods and PowerModule through the drive bridge and complete
maintenance tick, including acquisition delays, grace expiry, distinct low and
recovered readings, acquisition failure, rollover and the car shutdown gate.
Its ADC/rail adapters prove the software decision, not physical cell or cutoff
behavior.

## PWR input and unavailable supply sensing

On the official Waveshare
[V1](https://files.waveshare.com/wiki/ESP32-S3-Touch-LCD-3.49/ESP32-S3-Touch-LCD-3.49-Schematic.pdf)
and [V2](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-3.49-V2/blob/main/schematic/ESP32-S3-Touch-LCD-3.49%20V2.pdf)
schematics, GPIO16/SYS_OUT is pulled high and the physical PWR switch pulls it
low. This input does not identify the active supply.
`BatteryManager::powerSource` reports `Unknown`; its legacy
`isOnBattery` accessor is a conservative policy bit, not a measurement. Unknown
retains low-cell protection for valid nonzero voltage. Zero remains unavailable
ADC data. The initial sample runs at startup. Periodic attempts then run every
ten seconds, including after a failed or zero reading. A low-cell warning can
request an immediate confirmation. A failed acquisition preserves the sequence
and value of the last completed reading. Shutdown requires a successful reading
acquired after the warning started. Battery presence is a voltage heuristic.

The button remains available independently of ADC health and supply. A held
boot button must be released before a fresh hold can request shutdown. The
hardware tail attempts the latch cut, then uses its bounded sleep fallback if
the rail remains alive. The panel is commanded directly off. If sleep cannot
arm on a released input after both attempts, the hardware tail reasserts the
battery latch and checks its output register before returning. The serial
outcome records whether it verified the high output. A running portable unit
retries an unverified re-arm at one-second intervals until the expander
confirms the latch is high.

The status API publishes `battery.source` separately from the legacy
`on_battery` field. The dashboard renders `unknown` as unavailable sensing;
older responses without the new field retain compatibility. Source logs use
the classification rather than interpreting the policy bit as measured power.

`test_battery_input_lifecycle.py` runs the actual begin, voltage refresh,
button and shutdown methods with GPIO/ADC/I2C/rail/sleep adapters. It covers
held boot, later hold, ADC failure, clock wrap, cutoff, surviving external rail
and wake-input fallback. API and dashboard tests cover reporting separately.
Neither software simulation nor a schematic establishes physical cutoff,
sleep current, wake behavior or a future supply sensor's reliability.

## Graceful persistence and interrupted recovery

`PersistentBootstrap::run()` owns the shared Drive and Maintenance storage
startup sequence: mount, open profile/device catalogs, restore settings, migrate
profiles, resolve pending device deletion, adopt the last-device fallback, then
validate profile references. Drive initializes audio after the catalogs open;
both runtimes apply theme and saved brightness only after a successful restore.
Drive starts GPS after bootstrap returns. `test_settings_runtime_recovery.py`
executes both actual runtime adapters with the real stores, including unavailable
storage, fallback/deletion authority, interrupted restore and ordered display,
audio and GPS effects; hardware effects are host substitutes.

`V1SettingsOperationStore::begin()` reads the capture record and the record
shared by Apply and factory reset. Both keys must be absent for the store to
be empty. An unavailable read or corrupt record blocks new operations and
preserves the stored bytes. Drive starts that boot with local detector
commands restricted to reads and alert setup. This also blocks speed-controlled
volume writes. Alerts and companion commands remain available. A later boot
with readable records resumes the policy for the recovered operation.

A new capture records the mutation counter it observed at creation. If older
firmware subsequently starts an Apply or factory reset, the changed counter
restores that operation's status and admission on reinstall, even when its ID
is lower than the capture's. The next operation uses an ID above both records.
Older captures lack that counter. When both records exist and their order is
ambiguous, the store keeps the Apply or factory-reset result. A user who still
wants the capture can request a fresh read in Maintenance. If that older
capture still owns a return and the mutation has settled, Drive keeps local
writes blocked for the migration boot. A failed write retiring the old intent
repeats that protection on the next boot.

`SettingsOperationCoordinator::onStableConnection()` blocks ordinary connection
Auto-Push while the operation snapshot is invalid. Drive applies the detector's
In-the-Box policy before requesting that admission decision. An invalid record
leaves the detector connected and alert input available; a valid empty store
retains normal Auto-Push, and a known pending job retains its target admission.
While settings themselves are provisional, Drive still captures observations
for the identified detector and defers ordinary connection Auto-Push. After
recovery, it rechecks the live BLE session, device identity and durable
operation admission, then resolves the slot and policy from current settings.
A retired session drops the deferred request.
The coordinator owns transient operation deadlines, capture/session boundaries,
factory-send latches and maintenance-return retries. Its `process()` services
those decisions before each AutoPush executor tick; the durable store and wire
executor retain their separate responsibilities. Drive supplies snapshot and
controlled-restart effects.

`test_v1_settings_operation`, `test_wifi_autopush_api`, and
`test_settings_apply_lifecycle.py` cover retained bytes, rejected starts, API
status, connection admission, parsed alerts and recovery through fresh owners.
The lifecycle runner executes the real coordinator and the actual Drive snapshot,
connection and restart methods. NVS, BLE transport and physical restart effects
are host substitutes, not physical fault injection.

The maintenance Backup & Restore card reads `/api/settings/recovery`, a pure
in-memory `SettingsManager::recoveryStatus()` snapshot. It separates the last
internal-save result, queued/writing/retry state, and known recovery flags
(including `restorePending_`). Only an actual synchronous or deferred backup
write with successful completion bookkeeping creates a receipt in this boot;
preserving an older recovery copy may advance the existing completion marker
without creating that receipt. Publication happens before the existing SD lock
is released. A later change makes the receipt insufficient for current state,
and a reboot starts with no observed write. Mount flags and these observations
do not establish current card contents or media health; polling performs no
storage I/O or recovery. `test_settings_deferred_backup` and
`test_backup_api_restore_path` cover the owning boundaries, and
`SettingsBackupCard.test.js` covers pending/unknown labels and stale responses.

Periodic Drive saves give one checked copy of the detector catalog to a
worker. The Drive loop keeps servicing alerts and owns newly captured state.
The worker uses the existing generation, readback, and mirror transaction.
After verifying the SD commit it releases the SD lock before writing the
onboard mirror, and yields between bounded onboard writes. Completion updates
durability and leaves newer in-memory edits pending. An
explicit detector save or restart into Maintenance first settles any admitted
worker and then requires its existing durability check.

The background event writer waits for the SD mutex without blocking Drive
producers; the shutdown caller keeps its deadline, and actual file I/O failure
still disables logging.

Drive shutdown settles the detector writer, drains the event writer, saves
settings and stops deferred backup writes. It then flushes any pending detector
snapshots and recency, taking the nonblocking SD lock when applicable. A
detector-writer timeout skips final saves while the other services stop. After
the writes succeed, the shutdown tail records the current boot ID in flash and
the health journal writes `END` with the marker result. A failed marker write
produces `UNKNOWN`. A failed save or snapshot leaves the journal open while
physical shutdown proceeds. If power-off returns, the runtime revokes the
receipt, resumes event logging and appends `RESUME` for any journal end it
cancelled. The next boot checks its predecessor's ID and journal evidence.
The device persistence and Drive lifecycle tests exercise completion, pending
edits, SD and non-SD reloads, writer and lock contention, and write failures
with modeled storage.

Station connection and retry transitions live in `WifiStationLifecycle`;
`WiFiManager` retains request validation, durable credential commits, and
AP/server orchestration. Credential edits notify the lifecycle only after
successful persistence. Enable rollback restores one lifecycle state value
without copying scan-owner state. `test_wifi_client_recovery.py` exercises
the actual station owner and the manager transaction boundaries.

Saved-network Edit, Delete and Test carry the exact SSID observed for the
selected slot. A save without a slot can only create a network whose SSID is
still absent. Reorder compares every configured slot's SSID and prior priority
before writing the new order. The maintenance routes resolve storage recovery
before checking these conditions. On a conflict, Settings reads the current
catalog and waits for a new user action before trying the operation again.
The station also checks the saved identity before starting an association for
that slot and before accepting its result. A restore that replaces the slot
invalidates the older attempt. A label-only edit preserves an untouched
password, including when a different tab secured a formerly open network.
Saving labels or priorities with the same SSID and an omitted password keeps
the current connection and any pending saved-network test.

WiFi rollback discovery in `settings_nvs.cpp` distinguishes proven absence,
single-slot rollback, forget-all rollback and unavailable authority. A failed
namespace/key read or invalid header cannot be treated as absence. Set, delete,
forget-all, legacy setters, HTTP mutation admission, backup import and SD
recovery all require successful resolution before mutation. A raw journal
writer cannot replace a ready or unavailable journal. Installed legacy journals
without a mode field remain compatible when that field is proven absent.
`test_settings_persistence` covers these paths through retry and fresh-manager
reload with bounded NVS faults, including the three-read-fault HTTP regression.

Full settings restore and profile deletion reserve their local transaction in
NVS before writing a rollback journal. They authorize external writes only
after the journal copies have been verified. The journal identifies its board
and its LittleFS or SD participants. A separate witness on the SD card allows
recovery from a healthy mirror when that card's journal payload is corrupt.
Profile startup checks the participants before reconciling catalogs, including
on deferred startup retry. A detached or different card leaves the rollback
pending and blocks conflicting mutations. LittleFS never receives an SD-only
credential snapshot. An unavailable restore credential also defers saved
network Test and automatic association.

After all participants converge, recovery records completion in NVS before
removing the journal copies. A retained copy can then be cleaned up without
replaying its payload over a later acknowledged save. Credential rollback
requires proven key absence or exact value readback, including for open
networks. Tests cover missing and wrong media, interrupted preparation and
cleanup, NVS read failure and successful retry through fresh owners. These
checks model the stores and reboot boundaries.

The host fault cases in `test_settings_persistence/fault_boundary_tests.h`
recreate storage, settings and profile owners over retained NVS, SD and LittleFS
stores. They cover staging erase/clear, transaction owner blobs, partial journal
writes and completed flush/close boundaries, the cross-store settings commit,
journal cleanup, forget-all erases, and reboot around a promoted backup's
completion receipt. Readback checks settings, raw credentials, sidecars and
both profile payloads separately from acknowledgement. These are host storage
models; they do not qualify physical power-loss durability.

A focused backup regression records the current duplicate-SSID behavior. A
CRC-valid higher-ranked primary with the same SSID at distinct valid indices
and a correct primary alias wins candidate ranking, then fails transaction
admission. `restoreFromSD()` reports failure without applying the previous
candidate. Durable settings and the usable previous file survive the refusal.
The test characterizes this behavior without imposing an automatic fallback
policy.

Run the persistence regressions unattended with named case results:

```sh
python3 scripts/run_native_tests_serial.py --env native-sanitized \
  test_settings_persistence test_v1_profiles test_settings_backup_protection \
  test_settings_deferred_backup test_settings_namespace_cleanup \
  test_backup_api_restore_path test_usb_profile_document
```

Version 2 and 3 rollback journals lack a board and media witness. A legacy
credential snapshot that identifies LittleFS can recover there. Other pending
legacy journals require matching SD and LittleFS copies. An unpaired legacy
journal is preserved because earlier firmware could leave a stale SD copy
after accepting newer writes. A modern pending journal whose local NVS owner
was erased is also preserved for explicit recovery. Keep the storage and
rollback evidence together when investigating either case.

Settings mutations in `settings_setters.cpp` validate every String in the
rollback snapshot before changing live values, including scalar-only updates.
`finishSettingsMutation` moves the validated snapshot back after a failed
immediate save without another allocation; an earlier deferred mutation retains
its pending state and original retry time. WiFi priority validation uses the
same snapshot protection on early rejection. `test_settings_deferred_persist`
covers all generic mutation owners and the audio HTTP save through NVS and fresh
load, with modeled String-copy and storage-write failures. Rejected saves and
later successful saves must preserve unrelated configuration.

The pinned NimBLE NVS initializer publishes a complete-load result. Normal
boot stops before bond migration, backup, proxy advertising or client creation
if any bond, subscription or peer-identity table could not be read. The existing
visible BLE boot-error path retries on reboot; partial RAM tables cannot replace
the complete SD recovery source. Empty OUR/PEER tables initialize their recency
counters to zero without reading before the array. `test_ble_bond_bootstrap.py`
compiles the pinned loader, actual `initBLE` owner and real backup writer with
modeled NVS and radio adapters. It covers first/later read failure, every table,
empty and one-sided tables, successful retry, new pairing and intentional
bond deletion. It does not inject physical NVS faults or prove radio recovery.

Normal V1 link retirement preserves the detector's saved bond, including a
controller supervision timeout and local or peer termination. Only an explicit
PIN/key-missing disconnect queues V1Simple's deferred deletion. The main loop
waits for bond recovery before deleting and scheduling a refreshed SD snapshot.
The pinned NimBLE encryption-change handler separately owns its missing-key
recovery. `test_ble_command_transport` exercises the actual callback, deferred
runtime, and new-session admission with a modeled bond table and backup queue.

Bond backups have a fixed layout: the file length must equal its header plus
exactly the declared records. A decreased count with remaining bytes cannot
masquerade as a valid empty backup and discard a valid previous generation.
`test_ble_bond_backup_writer` follows fallback restoration, new pairing,
backup replacement and a second empty-NVS boot. Valid empty/live and unavailable
read controls remain distinct. Same-size content corruption is not detected by
this format check; physical media and radio behavior are not exercised.

## Unknown maintenance settings

Device Settings uses one readiness rule for Save and the device form after
Restore. A submitted write retires older reads. The form keeps its draft while
the device response is unavailable or incomplete, and **Retry settings** only
reads. Save submits changed fields. An AP rename can explicitly keep the
password, and an entered replacement is sent as a literal value. The settings
response keeps that value masked. Restore still refreshes saved Wi-Fi identities
separately because it can replace the catalog.

GPS, OBD and ALP configuration use independent instances of
`interface/src/lib/features/settings/immediateConfig.svelte.js`. That owner
controls loading, write admission and post-write readback through one phase per
instance; each card retains its payload validation and displayed field values.

The ALP page, GPS card and OBD card require complete valid configuration before
enabling edits. A failed initial read or post-save readback withdraws readiness
and offers Retry. Retry reads current settings; it never repeats a previous
write. Each explicit save remains locked through its fresh readback, including
when a response was lost after a possible commit. ALP handles its initial-load
rejection locally rather than leaving an unhandled asynchronous error.

OBD configuration and the saved-adapter catalog have independent readiness and
errors. An unknown catalog cannot authorize rename or forget, while a known
configuration remains usable. Catalog mutations also reread the authoritative
list before restoring controls. Existing rename drafts survive unrelated
configuration readback and are cleared only by their own completed operation.

`SettingsReadRecovery.test.js` exercises the real Svelte components with failed,
incomplete and malformed reads, repeated Retry, successful recovery, uncertain
writes and readback failure. The OBD page and settings-transition regressions
cover canonical values, rename drafts and concurrent interaction. HTTP is
modeled in these component tests; they do not establish device persistence.

## Long replies and presentation fallbacks

Acknowledged command writes in `ble_commands.cpp` use the same attribute-worker
lifetime gate as discovery and subscription. The main loop retains one copied
packet, caller owner and detector/phone generations. `IN_FLIGHT` means admitted;
`NOT_YET` means no write was admitted; only `SENT` publishes a completed write.
Another caller cannot consume the completion. A changed or canceled admitted
intent retires the session, and cleanup retains the client and characteristic
until the worker exits. A one-second command deadline starts quiescence before
the loop watchdog can expire. The existing bounded quiescence recovery still
owns an unresponsive disconnect.

Only no-response writes fitting the current ATT MTU stay on the main loop.
NimBLE can promote larger no-response writes to acknowledged long writes, so
raw and indexed phone commands share the worker path when required. No
ambiguous acknowledged write is automatically retried on the outgoing session.

Connected follow-up and settings Apply arm reply capture on first admission,
retain observations parsed before acknowledgment and qualify them against the
worker's actual pre-write ingress. Completion does not reset those captures.
An early canonical volume rejection remains attached to the completed write's
receipt. Quiet policies, tap mute, alert-stream recovery and detector reset
retain pending intent until acknowledgment or explicit cancellation; incoming
feedback alone cannot abandon an admitted command.

`DriveRuntime::processBleRuntime` services admitted alert-stream recovery on
every loop, including while sliders, preview or a power warning owns the
screen. `ConnectionStateModule::servicePendingAlertRecovery` polls or cancels
only that pending command; it neither renders nor starts a recovery request.
Initial requests retain the connection-display cadence, and the transport's
one-second timeout still retires blocked work. The `alert_recovery` fixture in
`test_drive_runtime_policies.py` executes the real BOOT touch handler, drive-loop
coordinator, extracted runtime adapters, command worker, queue/parser and
connection owner. It covers successful completion, slot release, suppressed
presentation, phone stop, timeout, retired sessions and live-alert preemption.
Radio, panel, clock and unrelated BLE service remain host substitutes.

Detector reset latches admission separately from acknowledgment. Losing that
job or its session yields an unverified result, including when persisting the
failure must be retried; reconnect never resends the destructive command.
An interrupted automatic In The Box mute retains a release obligation only
for the same known detector. Fresh feedback resolves it after reconnect;
another detector, phone ownership or an explicit local mute choice revokes it.
Detector-side manual changes while disconnected are indistinguishable from an
applied command whose acknowledgment was lost.

`test_ble_command_transport` executes the production sender, worker, connection
cleanup, notification queue and parser with a deliberately blocked transport.
Caller regressions in AutoPush, quiet/tap/connection suites and the settings
Apply lifecycle cover early replies, cancellation and completion ownership.
These host tests model NimBLE and FreeRTOS. The bench's optional
`--command-ack-hold-ms` mode supplies a separate physical ESP32/CoreBluetooth
command-acknowledgment check; it does not inject a subscription acknowledgment
failure or establish real-detector RF/audio behavior.

If an advertised, notifiable B4E0 channel rejects subscription,
`ble_subscription.cpp` returns failure into the existing quiesce/reconnect
path. Absence or a non-notifiable optional channel retains compatibility.
`test_ble_subscription` includes a scripted reconnect followed by actual long
notification queue/reassembly/parser delivery and complete sweep capture.
Radio reconnect scheduling itself is not simulated by that test.

The segment fallback includes G and Y, including lowercase, so font failure
does not drop letters from ALP labels. `test_display_rendering_frequency`
checks actual fallback canvas strokes for the labels without smooth-font calls.
`audio_voice.cpp` appends number/noun pairs atomically for the full 1–15 alert
count domain across voice entrypoints. `test_audio_worker` follows decoded
counts through the pipeline, voice builder and worker, preserving count-off,
single-bogey, mode/direction and laser controls. These host tests do not inspect
physical pixels or listen to the speaker.
