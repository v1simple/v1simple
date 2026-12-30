# Check installed firmware

[Equipment](../BENCH_TESTING.md) · [Choose a check](#choose-a-check) · [JBV1](#jbv1) · [Results and recovery](#results-and-recovery)

`behavior-bench.sh` uses the firmware already installed. It can change settings, reboot the board and operate the connected tablet. **Maintenance and reboots interrupt alerts.** Use a parked test setup.

## Before starting

- Connect one board by USB. Close serial monitors. Have its Maintenance Wi-Fi, USB-reported Git revision and image identifier ready.
- Install Chrome. Grant the Mac camera, Bluetooth and, for audio, microphone access. Build [v1replay](../../tools/v1replay/README.md) with `tools/v1replay/scripts/build.sh` for replay. **Keep physical detectors off and other boards away from replay.**
- Use a new absolute output path outside Git for each run. Recordings, app screens and settings are private. Keep the original files.
- Run from the repository root. Replace the shell variables with your values. The wrapper prepares Python dependencies.

```sh
./behavior-bench.sh run --suite clearance --port "$dut_port" \
  --git "$installed_git" --image "$installed_image" --out-dir "$new_run"
```

Use `--ssid` and `--base-url` for custom Maintenance connections. Add `--headed` to watch Chrome. The runner checks the website against the selected USB board before editing settings. Avoid concurrent edits.

## Choose a check

| `--suite` | What it checks | Free space per cycle |
| --- | --- | ---: |
| `clearance` | Check clearing at 0 and 3 seconds of persistence. At 3 seconds, also check that a new alert replaces the previous one. | 5 GB |
| `colors` | Saved colors, preview and reboot retention | 7 GB |
| `all` (default) | Colors and clearance only | 12 GB |
| `profiles` | Create, edit, reject duplicates, reboot and delete. Leave `bench-test` unused. No camera needed. | 1 GB |
| `warning` | Visible `VOL 0` onset, blink and expiry. No microphone needed. | 5 GB |
| `audio` | Ka and X speech, detector-zero suppression, speaker-zero silence and recovery | 12 GB |
| `acceptance` | Profiles, colors, clearance and audio | 24 GB |

For `audio`, `warning` and `acceptance`, use `--real-v1-off` and a qualified image. Supply `--release-package` for the standard release package or keep `firmware.bin`, its ELF and `identity.json` together with the matching CI result. For sound, start with audible voice volume and fix the microphone at the speaker. The runner caps voice volume at 50/100.

```sh
./behavior-bench.sh run --suite audio --port "$dut_port" \
  --git "$installed_git" --image "$installed_image" --firmware "$firmware_bin" \
  --microphone "$microphone" --real-v1-off --out-dir "$new_run"
```

`--cycles N` runs separate cycles with restoration between them. Allow space for every cycle. A failed or incomplete cycle stops the campaign.

## JBV1

Unlock the tablet, authorize ADB and install the [Android observer](../../tools/android-observer/README.md). Start on disconnected Main. Enable the board’s proxy and disable local OBD and Auto-Push. Use the observer APK from the local build or specify its SHA-256 with `--android-observer-apk-sha256`.

```sh
./behavior-bench.sh run --suite jbv1 --port "$dut_port" \
  --android-serial "$android_serial" --jbv1-version 2026.11.30 \
  --git "$installed_git" --image "$installed_image" --real-v1-off --out-dir "$new_run"
```

The core check recognizes 2026.11.04 (2026110400) and 2026.11.30 (2026113000). The runner checks the installed build. Each result covers the selected setup. Replay uses a simulated detector. The runner restores only the changes it can identify. It does not back up the app database.

| Suite | Observation | GB |
| --- | --- | ---: |
| `jbv1` | Ka alerts, mute, mode, voltage, clear, reappearance and reconnect | 12 |
| `jbv1-timing` | Timed phone and board observations. Sampling intervals are not latency limits. | 12 |
| `jbv1-settings` | Priority and mute-button preferences after a cold restart | 1 |
| `jbv1-controls` / `jbv1-soft-mute` | Volume and mute controls / soft mute alone | 16 / 12 |
| `jbv1-programming` | Quick Change settings, readback and restoration | 1 |
| `jbv1-sweeps` | Enable Custom Frequencies, read sweeps and restore | 1 |
| `jbv1-profiles` / `jbv1-quiet-handoff` | Profile editor Save / local and phone volume control | 1 |
| `jbv1-sweep-writes` | Write, read back and restore all six sweep slots | 1 |
| `jbv1-background` / `jbv1-live-interruption` / `jbv1-dut-reset` | App backgrounding, interrupted connection or board reset | 12 |
| `jbv1-alerts` / `jbv1-multiple-alerts` / `jbv1-dark-display` | Stationary mute policy, multiple threats or dark mode | 12 |

**Programming prerequisites**

- Set the settings-strip hold to **V1 Quick Change** and check the **Unknown** label. For the release configuration, `--jbv1-quick-change-bands` exercises X and K. Use the profile editor for front Laser.
- Every suite from `jbv1-profiles` through `jbv1-dark-display` in the table requires `--detector-model`. Use the approved two-slot Gen2 4.1038 model (Advanced Logic, `7FFFFFFFFFFF`, volume 4/0) except for `jbv1-sweep-writes`, which requires six slots. Use the original JSON or a saved `original_model` envelope.
- Profiles need the generated `Unknown.G2` profile. Select an option with `--jbv1-profile-option` (default `laser`). Both sweep suites require the generated `Unknown.G2` **sweep set** to be absent. Leave uncertain or externally edited entries untouched.
- `--jbv1-alert-policy installed` uses the saved Silent Ride switches. `unmuted` temporarily disables X, K and Laser muting. Check restoration after the run.

See `./behavior-bench.sh run --help` for options and [the runner](../../scripts/behavior_bench.py) for the checks each case requires.

## JBV1 release check

Use a clean checkout and install the standard app from the [local release package](../DEVELOPMENT.md#local-package). Use JBV1 2026.11.30 (2026113000). The default Android location is simulated and stationary. Supply `--replay-address` if needed to identify a changed last-connected detector.

```sh
./behavior-bench.sh release --package "$package" --port "$dut_port" \
  --android-serial "$android_serial" --real-v1-off \
  --detector-model "$two_slot_model" --sweep-write-model "$six_slot_model" \
  --out-dir "$new_run"
```

Read `qualification.json` for the [cases run](../../scripts/jbv1_release.py), app version, source, image digest, results and restoration. The full run verifies installed bytes before and after. It allows one retry for a camera gap or missing timing sample after verified restoration. Report first attempts separately and keep both results.

Only the full run can return `READY`. Use `--case` for a local selection (`SELECTED_CASES_PASS`). Posting status requires an explicit `--status-repository` and matching package and checkout revisions. Exit codes are 0 for success, 1 for failure and 2 for inconclusive.

## Results and recovery

Read `result.json`. `PASS` requires all selected checks and verified restoration. `FAIL` records a contradiction. `INCOMPLETE` means a required observation or recovery is missing.

Both `audio` and `acceptance` collect evidence for review. A complete run with verified restoration returns `CAPTURED` and leaves the product verdict pending for the whole suite. Compare the original WAV, camera frames and replay times before judging speech.

**Interrupted run** — Reconnect the same board. Use the original run directory. Restore checks the recorded identity and changes only settings owned by the run. A conflicting edit blocks replacement. For a campaign, it targets the interrupted cycle.

```sh
./behavior-bench.sh restore --out-dir "$existing_run"
```

Check `restoration-result.json` separately. Recovery cannot change the original verdict. Check interrupted programming and tablet state independently. Never repeat an uncertain Save or delete an unverified profile.

**Offline review** — For one display or warning run, use `./behavior-bench.sh analyze --out-dir "$existing_run"`. Keep the original results for audio, profiles, acceptance, JBV1 and campaigns. [How to read camera results](CAMERA_FIELDS.md)
