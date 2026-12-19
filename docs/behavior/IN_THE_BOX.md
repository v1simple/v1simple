# In-the-Box audio controls

A box is a frequency range. V1Simple can mute the whole detector outside those ranges or unmute it when a new alert enters one. Alerts stay visible. Boxes never change scan ranges or volume. Frequency alone cannot tell you whether an alert is false.

## When the detector mutes

Both choices start **off** for every band, including migrated profiles.

| Choice | Behavior |
| --- | --- |
| **Outside muting** | Every live radar alert must be valid, on an opted-in band and outside its enabled boxes. With no boxes enabled for a band, every valid frequency on it counts as outside. |
| **Inside unmuting** | A new encounter inside an enabled box on an opted-in band can release an existing mute. |

V1Simple releases its own box mute when the outside condition ends, including on clear, laser, unknown data or a stale table. It does this even if inside unmuting is off.

Default ranges in MHz include both endpoints, following [Valentine's published constants](https://github.com/ValentineResearch/AndroidESPLibrary2/blob/50fe7ba105b10adc69f29ac74053a17e3066c6e4/ESPLibrary2.0/ESPLib/src/main/java/com/esplibrary/utilities/V1FrequencyInfo.java).

| X | Ku | K | Ka |
| --- | --- | --- | --- |
| 10500–10550 | 13400–13500 | 24050–24250 | 33700–33900, 34600–34800, 35400–35600 |

## Ownership and persistence

- **Save** changes the profile. **Apply** stores the policy for that detector after programming. It survives reboot, slot changes and profile deletion. Apply a profile with both actions off to disable it. If `in_the_box_persist_failed` appears, the old policy remains active even if detector writes succeeded.
- **Manual control** takes precedence. A local mute change or observed detector unmute prevents automatic outside muting until the episode ends. A new inside encounter can still trigger enabled unmuting. A second detector button press with no state change is invisible to V1Simple.
- **Phone control** cancels pending box commands and ownership without sending a release. A detector session change does the same. Programming pauses new decisions.
- **Backups** carry profile definitions in schema 4, USB v5 and HTTP/SD v23 onward. The applied copy stays with the detector record.

## How decisions work

[Encounter matching](../../src/modules/in_the_box/in_the_box_module.h) pairs rows one-to-one by band and frequency within 5 MHz of the last report. Direction, order and priority can change. Jitter or a gap cannot create a new encounter. A clear ends it immediately.

[Quiet control](../../src/modules/quiet/quiet_coordinator_module.cpp) uses complete tables up to 1,500 ms old. Partial updates leave the last valid table in force. Stream loss cancels pending mutes. Decisions resume only after a fresh complete table. Retries recheck eligibility. A fresh display packet confirms the audio state through `isSoft` as in the [published mute implementation](https://github.com/ValentineResearch/AndroidESPLibrary2/blob/50fe7ba105b10adc69f29ac74053a17e3066c6e4/ESPLibrary2.0/ESPLib/src/main/java/com/esplibrary/client/ESPValentineClient.java#L896-L917).

[Frequency rules](../../test/test_in_the_box) · [Mute ownership](../../test/test_in_the_box_runtime) · [Stream gaps](../../test/test_packet_parser_stream) · [Command delivery](../../test/test_ble_command_transport)

## Focused DUT bench

`./bench.sh --replay --camera --profile-controls-qualification` runs a 100-second
capture containing the separate 89-second generated exercise. The exact phase
table is in [v1replay's profile-controls guide](../../tools/v1replay/README.md#profile-controls-qualification).
It tests the real V1Simple DUT against the BLE emulator. Physical V1 RF scanning
and speaker behavior require a physical detector test.

**This command uploads firmware.** Select the intended board with `DEVICE_PORT` and turn off nearby physical V1 detectors before loading the temporary profile.
Retain a verified USB catalog backup and the quiet/display settings. Establish
the starting applied box policy: firmware predating this feature has inactive
defaults; a current device's last-applied policy cannot be inferred from its
selected slot or exported profile catalog. If that policy is unknown, preserve
or identify it before changing it.

The fixture builder performs no device I/O and refuses to replace an existing
file/profile name or exceed the catalog limit. Against the **fresh managed
emulator only**, its known initial user bytes are `7fffffffffff`:

```sh
./profiles.sh --stay-maintenance backup .artifacts/usb-profiles/box-original.json
python3 scripts/bench/profile_controls_bundle.py \
  .artifacts/usb-profiles/box-original.json .artifacts/usb-profiles/box-enabled.json \
  --baseline-user-bytes 7fffffffffff
python3 scripts/bench/profile_controls_bundle.py \
  .artifacts/usb-profiles/box-original.json .artifacts/usb-profiles/box-inactive.json \
  --baseline-user-bytes 7fffffffffff --inactive-box-policy
```

Update to the committed candidate firmware before loading either version-5
bundle. The enabled fixture keeps the original profiles and assigns its test
profile to all three slots, preventing the emulator's saved default slot from
selecting another profile. It uses an edited K box (24050–24150 MHz), K outside
muting and inside unmuting, and detector sweeps K 24000–24200 / Ka 33900–35000 MHz.
Other box audio actions are off. Disable speed mute and volume fade for the
exercise only if needed, retaining their original settings for restoration.

```sh
./profiles.sh --stay-maintenance load .artifacts/usb-profiles/box-enabled.json
./bench.sh --replay --camera --profile-controls-qualification
```

Verify sweep write and fresh readback in `v1replay.log`, `v1_emulator_state.json` and notifications. The first snapshot precedes Auto-Push. Compare `dut_mute_command` events with the phase table and video. The emulator seeds a mute at 79 seconds. The subsequent inside alert should trigger a release from V1Simple.

Repeat with `box-inactive.json`. Both sweeps should still filter alerts, with no box commands and no release of the seeded mute.

**Restore** the original applied policy before removing the temporary profile. The inactive fixture restores defaults only if those were the starting policy. Restore the original USB bundle, quiet settings and operating mode. Verify fresh readback. A real detector would require separate scan restoration.
