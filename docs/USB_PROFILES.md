# USB profile backup and restore

Back up the profiles and three Auto-Push slots stored on V1Simple. USB excludes credentials, other settings and detector records. **Save** edits the local profile. **Apply** and **Auto-Push** can program the detector.

## Back up

Close serial monitors. Use firmware with `V1USB1` and bench Python or Python 3 with `pyserial==3.5`. For multiple boards, put `--port DEVICE` before the command.

```sh
./profiles.sh status
./profiles.sh backup .artifacts/usb-profiles/original.json
```

Keep the export private. Choose a new filename each time. Bulk transfers use Maintenance and return to the starting mode. **Alerts stop during Maintenance and reboots.** Use `--stay-maintenance` before the command to stay parked. Run `./profiles.sh normal` to return to Drive.

## Restore or edit

**Restore replaces all profiles and slots. Profiles missing from the file are removed.** The tool saves a backup first and prints its path. `load` does the same as `restore`.

```sh
./profiles.sh restore .artifacts/usb-profiles/original.json
```

CLI slots **0, 1, 2** match dashboard slots **1, 2, 3**. For example, `./profiles.sh set-slot 1 --persistence 2` sets dashboard slot 2 to two seconds (range 0–5). It also backs up before editing.

| Result | Meaning |
| --- | --- |
| `readback_verified` | The complete stored bundle matches. |
| `normal_consumer_verified` | Drive confirmed active slot, persistence and Auto-Push state. This stays false in Maintenance. |
| `backup_pending` | Storage committed. SD backup is still pending. |

## Upgrading existing device data

Update client and firmware together. Boot migrates profile schemas 1–3 to 4, separating distinct legacy slot choices. The client reads USB v1–5 and writes v5.

- **v1** moves detector choices from slots into profiles.
- **v2–3** use profile volume and dark mode. **v4–5** keep explicit slot overrides, including zero volume and dark mode off.
- **v5** includes [In-the-Box audio rules](behavior/IN_THE_BOX.md). Older bundles default those actions off. Applied detector policies stay separate. Apply a profile with actions off to disable them.

**Limits** — 10 profiles, 128 KiB per bundle. Names, descriptions and slot labels allow 64, 4096 and 20 UTF-8 bytes respectively. Above ten profiles, remove unused entries in Maintenance and restart. Existing slots remain available.

Names differing only in case can collide. Keep both stores connected for case-only replacements. Conflicts preserve both copies and block recovery.

[Host commands](../scripts/usb_profiles.py) · [USB protocol](../src/usb_profile_protocol.cpp) · [Bundle validation](../src/usb_profile_document.cpp) · [Compatibility fixtures](../test/fixtures/usb_profiles/README.md) · [Recovery](behavior/RUNTIME_RECOVERY.md)
