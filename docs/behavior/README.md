# How V1Simple works

[Startup](../../src/main.cpp) connects storage, settings and the two operating modes.
Only one mode runs at a time.

- **[Drive](../../src/drive_runtime.cpp)** receives detector reports, selects speed, applies audio rules and updates the display.
- **[Maintenance](../../src/maintenance_runtime.cpp)** serves the [web interface](../../interface/src/routes) and handles settings and profile changes.

The Dashboard has two proxy settings. The **advertising name** identifies V1Simple
to phone apps. The default `V1-Proxy` follows the detector’s Bluetooth name when
available. The **Proxy display label** replaces the profile name on the V1Simple
screen while a phone is connected.

## Follow a change

| Task | Start here | Check with |
| --- | --- | --- |
| Follow a detector packet through Bluetooth, parsing and Apply | [V1 protocol](V1_PROTOCOL.md) | [Alert reception](../../test/test_ble_queue_alert_integration) and [Auto-Push](../../test/test_auto_push_module) |
| Change what appears or sounds during an alert | [Display and speaker rules](../VALENTINE_PHILOSOPHY.md) and [display code](../../src/modules/display) | [Display pipeline](../../test/test_display_pipeline_module) and [voice playback](../../test/test_voice_playback_coordinator) |
| Trace a saved OBD connection or a volume change when speed returns | [Speed and volume recovery](RUNTIME_RECOVERY.md#speed-and-volume) | [OBD runtime](../../test/test_obd_runtime) and [volume changes](../../test/test_volume_fade_startup) |
| Track laser direction and gun identity | [ALP sessions](ALP_SESSIONS.md) | [ALP display](../../test/test_alp_display_session) |
| Change frequency-based muting | [In-the-Box controls](IN_THE_BOX.md) | [Audio policy](../../test/test_in_the_box_runtime) |
| Edit, import or restore profiles | [USB profiles](../USB_PROFILES.md) | [Host commands](../../scripts/test_usb_profiles.py) and [stored documents](../../test/test_usb_profile_document) |
| Trace power, shutdown or a settings retry | [Runtime and recovery](RUNTIME_RECOVERY.md) | [Drive policy](../../scripts/test_drive_runtime_policies.py) and [recovery](../../scripts/test_settings_runtime_recovery.py) |

## Maintenance transfer and log lifecycles

| Behavior | Source and focused test |
|---|---|
| Maintenance POST limits and stalled transfers | The [route table](../../src/modules/wifi/maintenance_write_routes.h) sets body and admission rules. The [transport patch](../../scripts/patch_arduino_network_progress.py) credits watchdog progress when bytes move and closes a stalled socket after 2,500 ms. [HTTP transfer fixture](../../scripts/test_http_transfer_lifecycle.py) |
| SD event-log retention | [ProductEventLog](../../src/modules/event_log/product_event_log.cpp) scans before pruning. A failed scan blocks the writer until a successful boot. A later deletion failure can leave approved files removed. [Retention and recovery tests](../../test/test_product_event_log/test_product_event_log.cpp) |
| Interrupted BLE bond restore | The [bond store](../../src/ble_bond_backup_store.cpp) resumes missing records before advertising and preserves newer keys. Backup replacement and automatic deletion wait for recovery. [Bond writer tests](../../test/test_ble_bond_backup_writer/test_ble_bond_backup_writer.cpp) |
| Bond schema migration | [BLE startup](../../src/ble_client.cpp) requires the original SD archive to resume a pending migration. A legacy marker without archive identity requires manual review. [Bootstrap tests](../../scripts/test_ble_bond_bootstrap.py) |
| An OBD adapter appears in settings recovered after the V1 cycle | [Drive settings recovery](../../src/drive_recovered_settings.cpp) returns an eligible adapter to the ordinary settling phase. [Runtime recovery fixture](../../scripts/test_settings_runtime_recovery.py) exercises admission with scripted peers. |

## Checking the result

[Build and test](../DEVELOPMENT.md) explains how to run the host checks.
Read back the detector to confirm programming. Use [bench scenarios](UNATTENDED_BENCH.md)
and [camera fields](CAMERA_FIELDS.md) to compare the visible output with a recorded input.
