# Behavior traces for maintenance

Use a trace to find the code that owns a behavior and the test that exercises it. [Repository guidance](../../AGENTS.md) sets the working rules. [Valentine’s philosophy](../VALENTINE_PHILOSOPHY.md) explains the display priorities.

## Choose the behavior

| What you see or want to change | Where to start |
|---|---|
| Frequency-box controls, automatic mute, or a manual audio choice | [In-the-Box audio controls](IN_THE_BOX.md) |
| A USB profile import or slot edit changes volume or dark-mode overrides | [USB profile format, replacement and reload](USB_PROFILES.md) |
| An older Gen2 drops a detailed alert before or after version discovery | [Detailed alert reception](V1_PROTOCOL.md#1-older-gen2-detailed-alert-reception) |
| A custom-sweep Apply times out although its reply arrived during the send | [AutoPush response freshness](V1_PROTOCOL.md#2-autopush-responses-arriving-before-write-completion) |
| An unidentified ALP engagement shows the previous gun name | [ALP session identity and display ownership](ALP_SESSIONS.md) |
| A camera shift or scale change makes correct screen fields fail verification | [Camera registration and field readers](CAMERA_FIELDS.md) |
| Check saved colors after reboot, alert/card clearing, JBV1 settings or proxy handoff | [Unattended bench scenarios and restoration](UNATTENDED_BENCH.md) |
| Sliders, recovered auto-off, power input, shutdown snapshots or storage retries | [Runtime and recovery boundaries](RUNTIME_RECOVERY.md) |

## Maintenance transfer and log lifecycles

| Behavior | Source and focused test |
|---|---|
| Maintenance POST limits and stalled transfers | The [route table](../../src/modules/wifi/maintenance_write_routes.h) sets body and admission rules. The [transport patch](../../scripts/patch_arduino_network_progress.py) credits watchdog progress when bytes move and closes a stalled socket after 2,500 ms. [HTTP transfer fixture](../../scripts/test_http_transfer_lifecycle.py) |
| SD event-log retention | [ProductEventLog](../../src/modules/event_log/product_event_log.cpp) scans before pruning. A failed scan blocks the writer until a successful boot. A later deletion failure can leave approved files removed. [Retention and recovery tests](../../test/test_product_event_log/test_product_event_log.cpp) |
| Interrupted BLE bond restore | The [bond store](../../src/ble_bond_backup_store.cpp) resumes missing records before advertising and preserves newer keys. Backup replacement and automatic deletion wait for recovery. [Bond writer tests](../../test/test_ble_bond_backup_writer/test_ble_bond_backup_writer.cpp) |
| Bond schema migration | [BLE startup](../../src/ble_client.cpp) requires the original SD archive to resume a pending migration. A legacy marker without archive identity requires manual review. [Bootstrap tests](../../scripts/test_ble_bond_bootstrap.py) |
| An OBD adapter appears in settings recovered after the V1 cycle | [Drive settings recovery](../../src/drive_recovered_settings.cpp) returns an eligible adapter to the ordinary settling phase. [Runtime recovery fixture](../../scripts/test_settings_runtime_recovery.py) exercises admission with scripted peers. |

## Where the proof ends

Host fixtures check parser decisions, reply timing, storage recovery and display state with supplied inputs. To verify detector programming, read the result from the detector. To verify a visible or audible alert, observe the panel or speaker during that input. A recording of continuing packets cannot establish how a held alert expires when packets stop.

## Focused verification

From the repository root, choose the relevant host checks. Run PlatformIO suites serially.

```sh
python3 scripts/run_native_tests_serial.py --env native-sanitized \
  test_usb_profile_document test_usb_profile_protocol \
  test_ble_queue_alert_integration test_auto_push_module test_alp_display_session
python3 scripts/test_usb_profiles.py
V1_BEHAVIOR_PYTHON="$(./scripts/bench_python.sh --visual)"
PYTHONPATH=scripts "$V1_BEHAVIOR_PYTHON" -m unittest scripts.test_read_replay_fields
"$V1_BEHAVIOR_PYTHON" scripts/test_camera_preflight.py
```

### Verification while writing this guide

At `daf32ed` on 2026-09-25, the five native suites passed 164 cases. USB host, field-reader and camera-preflight checks passed 26, 9 and 10 cases respectively. The pre-fix parser failed three D6 cases. Five retained video frames matched 20 primary fields. Cards were absent from those samples.

## Bounded agent assignment

Name the behavior to design, verify or repair, its expected outcome and the allowed edits. Assign one owner per shared file. Include the matching trace and focused check. For a repair, reproduce the observed failure through the usual entrypoint, then rerun it after the change. Report the result at the final consumer, the controls and any hardware or storage substitutes. Scope device work explicitly and keep private evidence outside the repository.
