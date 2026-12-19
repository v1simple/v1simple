# USB profile backup and restore

USB backup and restore cover v1simple’s profiles and three Auto-Push slots. Save changes local data. Apply and Auto-Push program the detector.

```sh
./profiles.sh status
./profiles.sh backup .artifacts/usb-profiles/original.json
./profiles.sh set-slot 1 --persistence 2
./profiles.sh restore .artifacts/usb-profiles/original.json
```

CLI slots **0, 1, 2** match WebUI slots **1, 2, 3**. The example changes only Slot 2’s persistence (2 seconds, range **0–5**).

| Command | Result |
| --- | --- |
| `backup FILE` | Creates a private (0600), byte-exact export. |
| `load FILE` or `restore FILE` | Replaces the catalog and all slots, removing profiles absent from the file. |
| `set-slot`, `load`, `restore` | Backs up under `.artifacts/usb-profiles/` and prints the path first. Override with `--backup-before FILE`. Existing files and symlinks are protected. |
| `maintenance` / `normal` | Maintenance ends Drive alerts through reboot and parked work. Older firmware waits for idle. `normal` resumes Drive. |

Bulk commands return to the starting mode. Busy Drive work can delay or refuse automatic Maintenance entry. To stay parked, put `--stay-maintenance` before the command. Mode changes verify new boot and firmware identity. Current Drive also requires `driveReady`.

Close serial monitors. With multiple devices use `./profiles.sh --port DEVICE status`. Requires `V1USB1` firmware and bench Python or Python 3 with `pyserial==3.5`.

## Reading the result

Transfers verify offsets and CRC. `readback_verified` confirms the entire stored bundle. `normal_consumer_verified` checks active slot, persistence and Auto-Push enabled after return to Drive. It stays false in Maintenance. `backup_pending` means the storage commit succeeded with SD backup deferred.

## Upgrading existing device data

Keep existing profiles. Boot migrates schemas 1–3 to 4, preserving profiles, slot presentation, Auto-Push state and explicit detector choices. Distinct legacy slot choices get separate profiles. Interrupted migration recovers or retries.

| USB bundle | Restore behavior |
| --- | --- |
| v1 | Moves slot-owned detector choices into profiles. |
| v2–3 | Use the imported profiles’ volume and dark-mode policies. These bundles omitted slot overrides. |
| v4–5 | Preserve each override flag and value, including zero volume and explicit dark-mode off. |
| v1–4 | Use standard In-the-Box frequency edges with every mute/unmute action off. |
| v5 (current) | Carries schema-4 profiles with independent `inTheBox` app audio policy, with per-band actions and six independent, inclusive MHz boxes. Detector settings retain their schema-3 meaning. Detector custom sweeps are separate. |

Update firmware and client together. The client validates v1–5 and sends v5. Older clients reject v5 exports, older firmware rejects v5 replacements. USB excludes credentials, unrelated settings and detector records. HTTP/SD v24 adds the proxy display label, v23 preserves profile definitions and v21–22 restore complete catalogs with inactive In-the-Box defaults. Detector addresses retain their last successfully applied policy. Applying all actions off disables it.

A bundle holds **10 profiles, 128 KiB**. UTF-8 byte limits are 64 for profile names, 4096 for descriptions and 20 for slot display names. SD case comparison applies on both stores (`École` and `école` collide). Keep both stores connected for case-only replacements. Conflicts block recovery and preserve both copies.

Above ten profiles, delete unused entries in Maintenance and restart. Existing Auto-Push slots remain available. New saves, full export/import, migration and live Apply require the catalog to fit.

## How a replacement works

The [host](../scripts/usb_profiles.py) edits a complete export. A persistence
change touches only `slots[n].alertPersist`. The [protocol](../src/usb_profile_protocol.cpp)
accepts bulk writes in Maintenance, checks sequential offsets, length and CRC,
and replays the last identical reply so a commit retry applies once.

The [document reader](../src/usb_profile_document.cpp) checks the whole catalog
and all three slots before [restore](../src/settings_backup_doc.cpp) replaces
them together. Compare all fields after reload, keeping slot order. The catalog
can arrive in a different order.

An enabled volume override needs both values in 0–9. Disabled uses 255/255.
[Auto-Push](../src/modules/auto_push/auto_push_module.cpp) uses these values
only when the profile requests temporary or saved volume. Enabled dark-mode
override with `darkMode=false` turns the display on. Disabled also stores false.
Direct Apply uses the profile’s own values.

[Compatibility fixtures](../test/fixtures/usb_profiles/README.md) · [Storage recovery](behavior/RUNTIME_RECOVERY.md) · [Host tests](../scripts/test_usb_profiles.py)
