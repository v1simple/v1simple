# Runtime and recovery

## Display and power

[Drive](../../src/drive_runtime.cpp) updates ALP presence before checking
auto-off. A valid frame at expiry can cancel shutdown. If settings recover
while an armed detector is absent, a newly enabled timer starts a full
interval. Car firmware keeps auto-off disabled.

Slider edits update brightness even if a warning closes the menu before the
next paint. Only edited fields merge into recovered settings. Alert handling
continues during edits and defers storage work.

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

PWR works independently of ADC health and supply. If PWR is held at startup,
release it before holding it again to request shutdown. The hardware attempts
the latch cut, then uses its bounded sleep fallback if
the rail remains alive. The panel is commanded directly off. If sleep cannot
arm on a released input after both attempts, the hardware tail reasserts the
battery latch and checks its output register before returning. The serial
outcome records whether it verified the high output. A running portable unit
retries an unverified re-arm at one-second intervals until the expander
confirms the latch is high.

[Power lifecycle](../../scripts/test_power_runtime_lifecycle.py) · [Battery input](../../scripts/test_battery_input_lifecycle.py)

## Graceful persistence and interrupted recovery

Both modes open the catalogs and resolve pending operations before applying
stored settings. [Recovery tests](../../scripts/test_settings_runtime_recovery.py)
cover missing storage, interrupted restore and deferred startup.

| Change | When it takes effect | What a retry does |
| --- | --- | --- |
| [Settings](../../src/settings_setters.cpp) | An immediate save keeps a checked rollback copy. | Failure restores the prior values and preserves already pending edits. |
| [Detector catalog](../../src/v1_devices.cpp) | Verified primary write commits a generation. | A failed mirror stays pending. A failed primary restores the prior catalog. |
| [Single profile](../../src/v1_profiles.cpp) | The coordinator promotes verified staging data and renames its intent to a committed witness. | A pending mirror waits for its peer. Cleanup preserves the committed save. |
| [Restore](../../src/settings_backup_doc.cpp) | The acknowledged NVS `commitGen` write commits the generation. | The watermark selects rollback or cleanup. SD backup can finish separately. |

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

Version 2 and 3 rollback journals lack a board and media witness. A legacy
credential snapshot that identifies LittleFS can recover there. Other pending
legacy journals require matching SD and LittleFS copies. An unpaired legacy
journal is preserved because earlier firmware could leave a stale SD copy
after accepting newer writes. A modern pending journal whose local NVS owner
was erased is also preserved for explicit recovery. Keep the storage and
rollback evidence together when investigating either case.

If a higher-ranked backup has duplicate SSIDs at distinct indices, restore
can reject it after selection. The previous file survives but does not apply
automatically. [Storage fault cases](../../test/test_settings_persistence)

After an erase, the SD backup stays authoritative through starts without the
card. It is restored when the card returns, unless you changed a setting or
profile on the unit meanwhile. Then the unit's settings replace the backup.
[Startup cases](../../test/fixtures/settings_runtime_recovery/bootstrap.cpp)

## Detector and phone

`V1SettingsOperationStore::begin()` reads the capture record and the record
shared by Apply and factory reset. Both keys must be absent for the store to
be empty. An unavailable read or corrupt record blocks new operations and
preserves the stored bytes. Drive starts that boot with local detector
commands restricted to reads and alert setup. This also blocks speed-controlled
volume writes. Alerts and companion commands remain available. A later boot
with readable records resumes the policy for the recovered operation.

An admitted factory reset with lost acknowledgment remains unverified.
Reconnecting never resends it. An interrupted automatic mute can require a
release for that same detector. Phone ownership, a different detector or an
explicit local mute choice cancels that obligation.

A partial bond-table load stops BLE startup before advertising or backup.
Ordinary disconnects preserve the bond. A missing PIN or key schedules
deletion after recovery. [Bond startup](../../scripts/test_ble_bond_bootstrap.py)
After an erase, pairings made without the card join the card's saved list when
it returns. Newer pairings win if the table is full.

## Speed and volume

After both Bluetooth links drop, V1Simple waits for the detector to reconnect
and settle before retrying the saved OBD adapter. The first automatic attempt
at startup allows up to 12 seconds for the link. Manual pairing and later
attempts use the regular five-second connection timeout. A saved adapter
that is off or unreachable keeps retrying on the configured interval.
Repeated BLE service discovery or subscription failures can stop automatic
retry. V1Simple requests vehicle speed with OBD-II Mode 01 PID 0D.
[Connection policy](../../src/modules/obd/obd_scan_policy.h) · [OBD tests](../../test/test_obd_runtime)

[Volume Fade](../../src/modules/volume_fade/volume_fade_module.cpp) and
[Speed Mute](../../src/modules/speed_mute/speed_mute_module.cpp) need V1
firmware 4.1037 or newer. The [quiet coordinator](../../src/modules/quiet/quiet_coordinator_module.cpp)
uses temporary writes and applies the lower limit. When a limit lifts, it
reads the V1’s saved main and muted levels again unless a profile supplied
a temporary pair. A connected phone app takes control of volume.

Losing speed releases the speed limit. A knob turn during reduction or
restore still takes priority when speed returns. With a 30 mph threshold
and 3 mph hysteresis, 32 mph preserves the driver’s choice. After 33 mph,
the next drop below 30 mph can reduce volume again.
[Volume tests](../../test/test_volume_fade_startup)

## Maintenance

After **Disconnect**, [station control](../../src/modules/wifi/wifi_station_lifecycle.cpp)
rejects automatic reconnection until an explicit request. **Test** must save
the enabled setting before replacing a pending connection. A failed save
leaves that attempt alone. [Offline recovery tests](../../test/fixtures/wifi_client_recovery/recovery.cpp)
cover both **Enable** and **Test** after disconnect.

Save sends edited settings only. An incomplete response keeps the draft.
**Retry settings** reads current values without repeating a write.
If a save or deletion loses its reply, read the current state before trying again.
**Exit** waits for pending web saves. Maintenance stays open if a save cannot
be confirmed or you cancel the unsaved-changes prompt. If the reboot request
cannot save settings to internal flash, it reports the error and leaves
Maintenance open.

| Page | How to recover |
| --- | --- |
| Display | **Reload saved display settings** keeps later edits. |
| Auto-Push | **Reload saved slots** before saving, changing the default or applying. |
| Profiles | After an uncertain deletion, choose **Reload saved profiles**. For a changed profile, review the saved copy before editing again. |

GPS, OBD and ALP use [independent readback state](../../interface/src/lib/features/settings/immediateConfig.svelte.js).
The OBD adapter list has its own readiness check for rename and forget.

## Shutdown

Drive waits for the detector writer, drains events, saves settings, stops
deferred backups and flushes pending snapshots. If a writer is still busy at
timeout, settings are saved to internal flash and their SD backup resumes on
the next boot. Other SD writes and the clean marker are withheld. A failed
save leaves the journal open. A failed boot marker records `UNKNOWN`.

[Shutdown and slider tests](../../scripts/test_drive_runtime_policies.py) · [Apply and reset](../../scripts/test_settings_apply_lifecycle.py)
