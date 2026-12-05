# USB profile replacement: preserving slot intent

[Commands, limits and supported formats](../USB_PROFILES.md)

## Contract and demonstrated failure

A complete replacement owns every profile and slot. Editing one slot’s persistence changes only `slots[n].alertPersist`. Keep modifiers with their flags, including zero volume and explicit dark-mode off. [Speaker contract](../VALENTINE_PHILOSOPHY.md#the-screenspeaker-contract)

USB v3 omitted five slot fields. Before `daf32ed`, restoring a 6/2 volume override could store 255/255 with the flag still set, then lose the override on reload. Comparing two v3 exports missed the loss. USB v4 made modifiers explicit. v5 keeps them and adds schema-4 profile audio policy.

## Trace: caller to durable state to consumer

| Boundary | Owner and decision |
| --- | --- |
| Host edit | [`perform()` and `Device.replace()`](../../scripts/usb_profiles.py) migrate and validate the input, save the exact original, then upload. `set-slot` copies the entire export before editing. Readback compares all fields, preserving slot order and ignoring catalog order. |
| Admission | [Protocol](../../src/usb_profile_protocol.cpp) accepts bulk commands only in Maintenance. Automatic entry waits for active work. Explicit `operator-maintenance` uses the same restart after [Drive admission](../../src/drive_runtime.cpp). The host checks a new boot, unchanged firmware and Drive readiness where supported. [Maintenance](../../src/maintenance_runtime.cpp) owns write admission. |
| Transfer | `begin → write(offset, hex) → commit` requires sequential offsets, complete length and CRC within 128 KiB. The last exact request/reply is cached so a retried commit cannot apply twice. [Runtime](../../src/usb_profile_runtime.cpp) parses through the [exact JSON reader](../../src/usb_profile_json_document.h). |
| Document | [`toRestoreDocument()`](../../src/usb_profile_document.cpp) validates field sets, types, ranges, profile references and all three slots before mutation. v1/v2 zero slot colors take the slot default. Newer formats require a nonzero color. [FatFS name comparison](../../src/profile_name.h) applies on both stores. |
| Storage | [`applyBackupDocument()`](../../src/settings_backup_doc.cpp) uses `SettingsBackupScope::ProfilesOnly` to replace catalog and slots together while retaining unrelated settings and credentials. An ordinary full backup must satisfy its own schema. |
| Readback | [`buildUsbProfileDocument()`](../../src/usb_profile_document.cpp) resolves pending transactions, snapshots the complete catalog and validates the export. After restart the host can also read active slot, persistence and Auto-Push enabled state. Slot modifiers are observable in the full export. |
| Detector | [`queueSlotPush()` and `configurePlan()`](../../src/modules/auto_push/auto_push_module.cpp) resolve eligible slot overrides. Direct profile Apply uses the profile’s own settings. A live detector operation checks fresh readback for supported commands. |

**Slot encoding.** Enabled `volumeOverride` requires both `volume` and `muteVolume` in 0–9. Disabled uses 255/255. A slot overrides volume only if the profile requests temporary or saved volume. Enabled `darkModeOverride` accepts either boolean (`darkMode=false` turns the detector display on). Disabled requires `darkMode=false`. Historical v2/v3 imports clear omitted overrides even on a device with existing overrides. [Compatibility fixtures](../../test/fixtures/usb_profiles/README.md)

**Recovery.** The settings transaction writes mirrored rollback intent before catalog replacement. The acknowledged NVS `commitGen` write commits the new generation, even if the next read or journal cleanup fails. The restore watermark selects recovery or cleanup. SD backup is deferred separately. New HTTP/SD snapshots resolve pending journals and compare the entire catalog before refreshing an older backup. [NVS generations](../../src/settings_nvs.cpp) · [Backup service](../../src/settings_backup.cpp)

An individual profile save verifies its staged payload and records per-profile rollback intent. Once the coordinator renames the intent to its committed witness, cleanup can retry without reverting the save. An isolated pending mirror waits for its peer. An isolated coordinator can serve its committed state and defers further mutation of that profile. Recovery uses validated metadata and prior payloads, honors deletions, and preserves unreadable or case-conflicting copies. Uncommitted staging bytes cannot become the live profile. [Profile store](../../src/v1_profiles.cpp) · [Path availability](../../src/storage_path_status.h) · [Related settings and credential recovery](RUNTIME_RECOVERY.md#graceful-persistence-and-interrupted-recovery)

## Executable evidence and its limits

```sh
python3 scripts/test_usb_profiles.py
python3 scripts/run_native_tests_serial.py --env native-sanitized \
  test_usb_profile_document test_usb_profile_protocol test_auto_push_module
```

| Suite | What it checks |
| --- | --- |
| [Host CLI](../../scripts/test_usb_profiles.py) | Python byte peer checks backup, migration, retries, full readback and incorrect normal-consumer status. |
| [Wire protocol](../../test/test_usb_profile_protocol/test_usb_profile_protocol.cpp) | Production dispatch against a fake backend checks offsets, CRC, maximum size, busy admission and duplicate commit. |
| [Profile documents](../../test/test_usb_profile_document/test_usb_profile_document.cpp) | Production conversion, transaction, persistence and reload on modeled storage check historical bundles against expected outputs, all override fields, rejection without mutation, rollback and committed-journal cleanup. |
| [Profile store](../../test/test_v1_profiles) and [settings persistence](../../test/test_settings_persistence) | Injected faults exercise mirror selection, unreadable inputs, interrupted promotion, delete recovery and pending backups. |
| [Auto-Push](../../test/test_auto_push_module/test_auto_push_module.cpp) | Mock BLE checks slot versus direct Apply, saved versus temporary volume, and leave-unchanged. |

Physical USB re-enumeration, storage interruption and detector effects require observations on the applicable equipment. A stored readback establishes the catalog and slot state on that device.

## Bounded follow-up task

For a changed stored value, compare the original bundle, submitted document and first export after restart. For a correct stored value with an unexpected detector command, check `configurePlan()`, the selected slot and fresh detector readback.
