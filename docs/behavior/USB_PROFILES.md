# USB profile replacement: preserving slot intent

Behavior traced at `daf32ed`. For user commands and format limits, see
[USB profiles](../USB_PROFILES.md). For maintenance work, locate the symbols
below in current source; tests and code take precedence if this map ages.

## Contract and demonstrated failure

Replacing a complete current USB bundle preserves every slot modifier, including
zero volume and an explicit dark-mode-off choice. Editing one slot's persistence
preserves other fields and other slots. This supports the
[speaker contract](../VALENTINE_PHILOSOPHY.md#the-screenspeaker-contract): user
volume is authoritative, including zero.

Before `daf32ed`, USB v3 omitted five modifier fields. Import supplied default
values while retaining the receiving device's flags. A native reproduction used
the production setter, exporter, importer, backup builder, and NVS loader:

| Slot 1 state | Main/muted | Volume override | Dark value/override | Full backup accepted |
|---|---|---|---|---|
| Before replacement | 6/2 | true | true/true | yes |
| After unchanged v3 round trip | 255/255 | true | false/true | no |
| After NVS reload | 255/255 | false | false/true | — |

Changing only slot 0 persistence reproduced the same loss in slot 1. Comparing
two exported v3 documents missed it because both omitted the damaged fields.
The original fix closed this representation loss with USB v4 and profile
schema v3. Current USB v5 retains that slot contract and adds profile-schema-v4
`inTheBox` app policies. The NVS slot representation remains unchanged.

## Trace: caller to durable state to consumer

1. **Host intent and backup.** [profiles.sh](../../profiles.sh) launches
   [usb_profiles.py](../../scripts/usb_profiles.py). `perform()` validates and
   migrates a load/restore before touching the device. In maintenance it exports
   the current bundle and saves the exact original before replacement.
   `set-slot` deep-copies that export and changes only `slots[n].alertPersist`.
   `Device.replace()` migrates older input, validates, encodes, then sends
   `begin → write(offset, hex) → commit`. `same_bundle()` compares all fields
   after migration; catalog order is ignored, slot order is preserved.
   During migration the host compares profile filenames using the device
   filesystem's Unicode case rules. In versions 1 and 2 a zero slot color
   selects the default for that slot. Current-format replacements require an
   explicit nonzero color.

2. **Mode and transport admission.** The main loop calls `usbProfiles.tick()`
   in [main.cpp](../../src/main.cpp). [UsbProfileRuntime](../../src/usb_profile_runtime.cpp)
   connects Serial, storage, and the two operating modes to
   [UsbProfileProtocol::dispatch()](../../src/usb_profile_protocol.cpp).
   Normal-mode bulk operations are rejected. `DriveRuntime::usbMaintenanceAllowed()`
   in [drive_runtime.cpp](../../src/drive_runtime.cpp) requires boot readiness,
   an available runtime and transport. Bulk tools use the guarded wire command
   `maintenance`, which also waits for V1/ALP alerts to clear. An explicit
   CLI mode switch sends `operator-maintenance` when status advertises
   `operatorEntry`. Both use the same restart handler. Maintenance writes are checked by
   `MaintenanceRuntime::usbConfigurationAllowed()` in
   [maintenance_runtime.cpp](../../src/maintenance_runtime.cpp).
   Host `Device.mode()` requires the requested mode, a changed boot ID, and
   unchanged firmware identity. A mode ACK alone does not complete the transition.

3. **Complete message before mutation.** `UsbProfileProtocol` stages at most
   128 KiB, requires sequential offsets and the full CRC before calling the
   backend, and caches the last exact request/reply. Retrying the same commit ID
   cannot apply twice. A failed or successful apply clears the transfer.
   `UsbProfileRuntime::apply()` parses through
   [UsbProfileJson::parseAndConsume()](../../src/usb_profile_json_document.h),
   then calls [applyUsbProfileDocument()](../../src/usb_profile_document.cpp).

4. **Representation and compatibility.** In that same file,
   `toRestoreDocument()` stages exact owned strings, profiles, and all three
   slots before constructing the internal restore document. It rejects missing
   or extra fields, bad types/ranges, absent profile references, and oversized
   catalogs. USB v4/v5 use `volumeOverride`, `volume`, `muteVolume`,
   `darkModeOverride`, and `darkMode` on every slot:

   | Input | Modifier meaning |
   |---|---|
   | v4/v5, volume enabled | Both volumes are 0–9; zero is a configured value. |
   | v4/v5, volume disabled | Both volumes must be 255; use profile policy. |
   | v4/v5, dark override enabled | Either true or false is an explicit choice. |
   | v4/v5, dark override disabled | Dark value must be false; use profile policy. |
   | v2/v3 | These formats omitted modifiers; import explicitly disables them instead of inheriting recipient flags. |
   | v1 | Legacy slot-owned detector choices migrate into deterministic profile variants; current modifier flags are cleared. |

   An older export cannot recover values it never recorded. The current host
   sends v5 replacements; use matching updated firmware/client. Firmware that
   predates v5 rejects that version before constructing the restore document.
   Older clients reject v5 exports. Profiles in v1–v4 inputs receive inactive
   In-the-Box defaults; v5 strictly validates and preserves the app policy.

   Profile admission uses the linked FatFS Unicode uppercase rule in
   [profile_name.h](../../src/profile_name.h), including code points whose
   uppercase form has a different UTF-8 length. Names such as `École` and
   `école` cannot coexist on SD. The same rule applies to direct saves and
   complete USB/full-backup documents, including LittleFS-only operation so
   a later SD insertion cannot merge distinct profiles. Noncolliding Unicode
   names and intentional single-profile case-only replacements with both
   configured stores present remain valid.
   Browser and host checks are preliminary; firmware admission is authoritative.

   Before startup recovery changes profile files, the profile manager checks
   live payload, rollback and save-intent filenames across both stores. A
   conflicting catalog stays unavailable and retains its files; it cannot
   silently select one of two acknowledged profiles. Metadata-only deletion history and
   uncommitted staging files do not block an intentional case-only replacement.
   This guard preserves ambiguous older data; it does not automatically rename
   or repair that data. Reconciliation skips metadata-only historical aliases
   only after validating the different live profile's exact identity, so an
   old deletion record cannot delete an acknowledged case-only replacement.
   A stale detached store returning after an offline case-only replacement can
   still present two payload identities. That conflict remains unavailable
   with both copies preserved; automatic resolution is not claimed.

5. **Transaction scope and rollback.** `applyUsbProfileDocument()` passes
   `SettingsBackupScope::ProfilesOnly` to
   [SettingsManager::applyBackupDocument()](../../src/settings_backup_doc.cpp).
   This replaces the entire catalog and all slot fields while preserving
   unrelated settings and credentials. `validateBackupDocumentForApply()`
   accepts current modifiers without a full backup envelope only for this
   explicit scope. Full restores still require their own version/schema rules.
   A USB internal document with enabled modifiers is rejected through `Full`.

   The transaction resolves pending recovery, validates and snapshots state,
   writes mirrored rollback intent before catalog changes, removes absent names,
   and writes incoming profiles. [V1ProfileManager::saveProfileUnlocked()](../../src/v1_profiles.cpp)
   writes a temporary file, promotes it, reloads/verifies it, and commits mirror
   data and reconciliation metadata. A failure rolls back through the enclosing
   settings transaction; unresolved rollback intent remains available for recovery.

   Individual saves also record checked per-profile intent before moving the
   acknowledged payload. The intent binds the prior payload and metadata to the
   existing `.bak` or `.syncbak` recovery copy. Failed verification, metadata
   writes, or mirror writes retain that authority even when removal and rename
   compensation both fail. Loads, catalog snapshots, boot recovery, and later
   mutations resolve this intent before publishing or replacing the profile.
   An unavailable or corrupt intent preserves the files and defers recovery;
   an unrelated profile can still be loaded by an already initialized owner.

   After both configured stores have the replacement and metadata, renaming the
   coordinator intent to its committed witness is the save's commit point.
   Subsequent witness propagation or cleanup failure cannot reject that save
   or restore its older payload. Ordinary completed saves reopen independently
   on either store. An isolated pending mirror participant cannot know whether
   its coordinator committed and remains unavailable until they reunite. An
   isolated coordinator retains its decision and allows authoritative reads,
   but defers another mutation of that profile until its peer returns. Distinct
   acknowledged offline edits retain their own generations and reconcile after
   their respective commit witnesses are validated.

   `test_v1_profiles` covers combined verification/compensation failure,
   metadata and mirror compensation, intent preparation and every promotion
   reset boundary, immediate load/export, fresh owners, later save/delete,
   missing peers, cleanup retry, and detached-store edits. These are production
   ownership paths over host filesystems and injected I/O faults; they do not
   establish physical flash durability or card-error frequency.

6. **Commit and reload.** `saveDeferredBackup()` in
   [settings_backup.cpp](../../src/settings_backup.cpp) persists NVS now and
   schedules SD backup separately. In [settings_nvs.cpp](../../src/settings_nvs.cpp),
   `writeSettingsToNamespace()` writes modifier values and flags;
   `persistSettingsAtomically()` advances a complete A/B namespace generation.
   `getActiveNamespace()` chooses the committed generation; the selector is a
   cache. The restore watermark distinguishes a committed catalog replacement
   from one requiring rollback. `resolveRestoreTransaction()` removes obsolete
   journals or restores the pre-transaction catalog.

   The acknowledged `commitGen` write is the settings commit point:
   `Preferences::putUInt()` reports success only after `nvs_commit` succeeds.
   A subsequent unavailable read must not reject that committed replacement
   and roll back only its profile files. The USB document regressions inject
   unreadable generation/validity entries after the acknowledged write and
   preserve the complete new bundle through boot recovery and a second load,
   both with immediate journal cleanup and a retained committed journal.
   Failed precommit writes still reject the replacement and restore its prior
   state. These tests model storage errors; they do not measure physical flash.

   New HTTP and SD backup snapshots use `prepareBackupSnapshot()` to resolve
   restore/delete journals before reading profiles. Incomplete rollback remains
   recovery-pending; an already queued pre-failure snapshot stays authoritative.
   Password-store transactions retain their own commit sequencing because these
   snapshots do not read that store. After recovery, healthy-NVS SD synchronization
   compares the complete canonical profile catalog as well as settings, so an
   older mixed backup is refreshed even when slot names did not change. An
   unreadable catalog defers the refresh. The settings persistence tests cover
   one sustained write outage, full and profiles-only restore, delete recovery,
   queued-writer ordering, and a second reset after journal cleanup.

   [SettingsManager::load()](../../src/settings.cpp) loads the selected NVS
   namespace. It disables a volume override whose stored pair is invalid; this
   is why the old malformed 255/255 state became permanent loss after reload.
   Both runtime boot paths initialize storage, recover/restore, migrate supported
   legacy profiles, and validate references before ordinary use.

   A failed read-open does not prove a missing recovery source: Arduino
   `FS::exists()` also opens the file. Profile mirror inspection and settings
   backup selection use [storage_path_status.h](../../src/storage_path_status.h)
   to distinguish explicit absence from unavailable storage. An unavailable
   candidate keeps recovery pending and preserves both copies until retry;
   genuinely missing or corrupt data can still fall back to a valid copy.
   `test_reconcile_preserves_unreadable_newer_littlefs_until_retry` and its SD
   counterpart in `test_v1_profiles` exercise profile authority through retry
   and reload. The unreadable-backup cases in `test_settings_persistence` cover
   primary/previous selection, preservation during backup service, retry and
   NVS reload. These use repeated host read failures with Arduino-style
   existence probes; they do not measure physical storage failure frequency.

   Missing names also occur between the two successful renames of a file
   promotion. Before comparing mirror generations, startup now recovers
   validated `.meta.prev`/legacy `.meta.bak` metadata on both configured stores,
   choosing the highest committed generation (deletion wins a tie), and
   validated `.prev`, `.bak`, or `.syncbak` payloads whose live
   name is absent. A tombstone prevents any payload recovery from resurrecting
   the profile. Unavailable candidates defer recovery; uncommitted `.tmp` and
   `.tmpsync` bytes are never published. When older backups coexist, the
   interrupted writer's staging name selects its matching rollback family;
   each writer clears the other's obsolete staging name before starting.

   The rename lifecycle cases in `test_v1_profiles` interrupt **every successful
   rename** in direct save/delete and mirror reconciliation, then create fresh
   managers with both stores, SD only, or LittleFS only. They verify public
   load/catalog/snapshot outcomes and convergence after the missing mirror
   returns. An acknowledged offline edit or deletion remains authoritative
   when its store is available. If only an older mirror is available, recovery
   can provide only the valid state that mirror actually retained.

   The WiFi secret reader follows the same live/validated-`.prev` selection for
   password recovery, slot merge/removal, presence checks, and restore
   snapshots. Both credential and snapshot replacement writers restore a
   selected rollback name before another write can rotate it away, including
   healing operations whose snapshot exists only in RAM. `test_settings_persistence` exercises interrupted rotation
   and slot deletion through the credential journal, another interruption
   during recovery, retained unrelated passwords, snapshot restore, and actual
   SD password recovery after removing the NVS copy. These host tests prove
   recovery of the persisted filename layouts, not physical rename durability
   or SD/brownout endurance.

7. **Stored readback and later consumption.** `buildUsbProfileDocument()` first
   resolves storage transactions, requires current profile schema, snapshots the
   complete catalog, serializes all modifiers, then validates its own output.
   Host `Device.replace()` obtains this new export and compares the complete
   bundle. After returning to normal, `perform()` checks active slot, persistence,
   and Auto-Push enabled state. **That normal status does not include modifiers.**

   On detector connection, `DriveRuntime::onV1Connected()` selects a slot and,
   when Auto-Push is enabled, calls
   [AutoPushModule::queueSlotPush()](../../src/modules/auto_push/auto_push_module.cpp).
   This loads the named profile and stages an operation. `configurePlan()` reads
   the [SettingsManager slot getters](../../src/settings_setters.cpp):
   - volume modifiers replace profile values only when the profile requests
     volume (`temporary` or `saved`); the profile still owns that command policy;
   - dark-mode override selects detector display on/off; an explicit dark-mode
     value of false requests the detector display on;
   - explicit-profile `queuePushNow()` sets `applySlotModifiers=false`, so it
     applies the named profile's own values;
   - later display/volume steps send commands and require fresh observations for
     available readback fields. Stored-bundle success does not run or prove them.

## Executable evidence and its limits

Run from the repository root; the native runner serializes the selected suites:

```sh
python3 scripts/test_usb_profiles.py
python3 scripts/run_native_tests_serial.py --env native-sanitized \
  test_usb_profile_document test_usb_profile_protocol test_auto_push_module
```

| Boundary | Real code exercised | Fixture boundary and decisive cases |
|---|---|---|
| Host edit/upload/readback | CLI operation, schema migration, CRC, retries, full comparison | [test_usb_profiles.py](../../scripts/test_usb_profiles.py) uses a Python byte peer, not firmware. `test_v4_set_slot_preserves_every_modifier_and_exact_original_backup`; `test_v4_restore_and_readback_include_values_and_override_flags`; `test_stored_readback_does_not_hide_wrong_normal_consumer`. |
| Wire dispatch | Production `UsbProfileProtocol` | [test_usb_profile_protocol](../../test/test_usb_profile_protocol/test_usb_profile_protocol.cpp) fakes Serial/backend. `test_only_complete_valid_commit_dispatches_and_duplicate_never_reapplies`, CRC/offset rejection, busy/normal admission, torn output, timeout, 128-KiB final-byte checks. |
| Serialized import through committed reload | Production setters, exporter, JSON serialization, `UsbProfileJson::parseAndConsume()`, document adapter, profile manager, transaction, NVS writer/loader, backup builder | [test_usb_profile_document](../../test/test_usb_profile_document/test_usb_profile_document.cpp) uses host filesystem/heap adapters and mocked Preferences/NVS. `test_usb_round_trip_preserves_real_slot_modifiers_and_nvs` and `test_usb_set_slot_preserves_other_slots_and_full_backup_validity` serialize the bundle, parse through the same exact-JSON/PSRAM document helper as `UsbProfileRuntime::apply()`, then import. They assert 6/2+dark-on and 0/0+explicit-dark-off before and after a fresh `SettingsManager::load()`, without SD restoring the values. Actual Serial/mode dispatch is not in this fixture. |
| Compatibility and scope | Same production document/transaction path | In that suite: `test_v2_bundle_does_not_inherit_recipient_overrides`, `test_v3_bundle_does_not_inherit_recipient_overrides`, `test_v4_explicit_disabled_overrides_replace_recipient_values`, `test_usb_modifiers_require_explicit_profiles_only_scope`, and `test_exact_v1_usb_import_is_immediately_exportable_with_same_effective_commands`. Invalid input compares files, Preferences, and exported state before/after. |
| Failed/interrupted commit | Production transaction, journal, profile replacement and reload | Same suite: `test_nvs_failure_rolls_back_created_deleted_profiles_and_settings`, `test_profile_storage_failure_during_replacement_rolls_back_catalog`, `test_interrupted_replacement_recovers_both_catalog_and_slots_from_mirrored_journal`, `test_committed_replacement_survives_reboot_and_stale_journal_cleanup`. Failure/reset points and storage are simulated. |
| Effective application policy | Production `AutoPushModule` | [test_auto_push_module](../../test/test_auto_push_module/test_auto_push_module.cpp) mocks settings, profiles, and BLE. `test_slot_modifiers_win_over_profile_without_changing_direct_profile_apply` checks sent slot versus explicit-profile display/volume commands and verified completion; `test_volume_modifier_is_dormant_when_profile_leaves_volume_unchanged` checks no volume request/send; `test_slot_volume_modifier_uses_profile_saved_policy` checks sent values, saved-policy bit, and verified readback. These are mocked command/readback checks, not proof of completed physical writes. |

The document suite also measures the maximum USB fixture at 117,187 bytes,
under the 131,072-byte cap. This is a serialized-size measurement, not a device
heap or SD latency measurement.

The Unicode collision cases in `test_v1_profiles` and
`test_usb_profile_document` explicitly model case-insensitive FatFS and
byte-sensitive LittleFS, independent of the host filesystem. They check
unchanged files, settings, credentials and slots on rejection, preserved
ambiguous recovery data, and case-only replacement/rollback with both stores
present, including an old uncommitted staging file. Native tests use the pinned
FatFS uppercase table; firmware calls the linked filesystem implementation.

**Closure:** preserved representation across serialization and production JSON
parsing, strict compatibility semantics, successful canonical full-backup
construction, modeled NVS reload, and the listed failure recovery boundaries are
exercised. Auto-Push's downstream modifier semantics are tested separately. The
suites do not form one host-to-real-detector execution.

**Remaining physical boundary:** these tests do not qualify USB re-enumeration,
real NVS/SD power interruption, modifier readback after a real reboot, detector
receipt/application, or resulting display/audio. `readback_verified` is a full
maintenance export comparison; `normal_consumer_verified` checks only the status
fields above. `backup_pending` explicitly allows deferred SD backup. To claim a
device repair, preserve an exact original bundle, change a represented modifier,
read it back after reboot, exercise its applicable consumer, then restore and
verify the original state. A no-op or a clean boot alone cannot close that gap.

## Bounded follow-up task

For a USB modifier change, begin with `usb_profiles.py`,
`usb_profile_document.cpp`, and the two document/host regression files. Follow
the transaction and NVS owners above only when the failing assertion crosses
those boundaries. For a correct stored value producing the wrong command, begin
at `configurePlan()` and the three named Auto-Push policy tests instead. Report
the first differing state, the test's actual input/output, and every mocked
boundary. Preserve values and flags together; never fix an invalid override by
silently discarding the user's choice.
