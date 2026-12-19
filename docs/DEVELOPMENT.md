# Building and maintaining V1Simple

[Installation](INSTALLATION.md) · [Firmware guide](behavior/README.md) · [Contributing](../CONTRIBUTING.md)

Run commands from the repository root.

## Build from source

Use `interface/package.json`’s Node.js version and pinned [pioarduino Core](../config/host_tools.json). The first build needs network access.

```sh
python3 -m pip install "$(python3 scripts/host_tools.py get pioarduino_requirement)"
```

```sh
./build.sh          # build the web interface and default firmware
./build.sh --upload # update firmware and web interface, preserving stored data
./build.sh --all    # build, flash LittleFS and firmware, then monitor serial
```

**`--all` overwrites LittleFS.** Check SD-backed profiles first. Ordinary build/upload leaves `data/` untouched.

- `PIO_CMD` selects PlatformIO. `--env` selects firmware and filesystem. Production builds honor `PIO_CMD`/`PIO_ENV`.
- Filesystem writes (`--upload-fs`, `--all`, `--reset`) check staged audio and capacity. Without `--skip-web`, install the version printed by `python3 scripts/host_tools.py get littlefs-python` in the selected interpreter. `pio pkg install` prepares packages. Missing dependencies print install instructions.
- `--skip-web` and direct `pio run` reuse a verified frontend. If stale, run `npm run build` in `interface/`. Filesystem reuse also verifies the staged audio manifest.
- `./build.sh --clean --all` prints the tag version, next candidate, or `include/config.h` without tags. Both editions follow this rule. Boot logs include the Git commit when available. Direct PlatformIO uses development versioning.

## Verify a change

Choose a suite from the [firmware guide](behavior/README.md). Run native
suites serially. Omit the suite names for a full run.

```sh
python3 scripts/run_native_tests_serial.py --env native-sanitized test_display_pipeline_module
python3 scripts/run_native_tests_serial.py --env native_car
(cd interface && npm run lint && npm test && npm run build)
```

<details>
<summary>Full Linux and macOS checks</summary>

From a clean checkout, run Linux preflight (Docker or Podman) and native macOS replay in parallel.

```sh
./scripts/run_clean_linux_ci.sh --engine docker --preflight-only
./scripts/run_macos_replay_tests.sh
```

Pinned Ubuntu amd64 runs CI bootstrap, cold PlatformIO acquisition and interpreter checks, the three-attempt retry, npm install/audit, audio, event-log retention and offline Android tests. Keep `.artifacts/clean-linux-*` for SHA, environment, commands, timings and exit codes. Diagnose the first failed stage in bootstrapped Ubuntu. Repeat cold preflight after bootstrap, acquisition, lockfile or toolchain changes.

Repeat a macOS suite with `./scripts/run_macos_replay_tests.sh swift` or `./scripts/run_macos_replay_tests.sh lifecycle`. Set `DEVELOPER_DIR` to override the Xcode pin in `config/host_tools.json` or local developer tools.

The five offline Android modules require JDK 17+ only. Linux bootstrap installs it. On macOS set `JAVA_HOME` if `java` or `javac` is unavailable.

```sh
bench_python="$(./scripts/bench_python.sh --visual)"
PYTHONPATH=scripts/bench:scripts "$bench_python" scripts/run_android_host_tests.py
```

To reproduce GitHub's Ubuntu gate, start Docker and run this from a clean
checkout:

```sh
./scripts/run_clean_linux_ci.sh --engine docker
```

The script uses the declared Ubuntu x86-64 image and tool versions, tests the
exact commit in an isolated clone, and checks the built web interface pages. Keep
the native macOS gate for the Swift, Bluetooth and recorder checks. Tests and
analysis failures stop the gate.

```sh
./scripts/ci-test.sh  # full local gate, required for direct pushes to main
```

</details>

<details>
<summary>Device uploads, replay and camera checks</summary>

```sh
# Uploads a test application; without DEVICE_PORT it can select the first compatible port.
DEVICE_PORT=/dev/cu.usbmodemXXXX ./scripts/run_device_tests.sh --quick
# Uploads the current checkout's application, then collects replay/camera evidence.
DEVICE_PORT=/dev/cu.usbmodemXXXX ./bench.sh --replay --camera
```

Replace the example port with the intended DUT's USB port before either upload.
For checks of firmware already installed on the device, use
[behavior-bench.sh](../behavior-bench.sh) with its installed git and image
identities and explicit `--port`; see the
[unattended behavior bench](behavior/UNATTENDED_BENCH.md) for setup and suites.
To reanalyze a retained recording without a device, replace the example path with
the existing private run directory:

```sh
./behavior-bench.sh analyze --out-dir "$HOME/private-bench/retained-run"
```

Automated tests establish code behavior. Device tests and bench runs establish
only what happened on the connected setup. Camera evidence establishes visible
screen behavior for that recorded run. None proves every detector, power, RF,
or vehicle environment.

The bench collector preserves replay input, delivery, timing, serial, firmware
identity, settings snapshot, and camera artifacts. After `COMPLETE` confirms raw
capture, a separate report checks sampled stable display fields against the
recording and prints `VISUAL_FIELDS_PASS`, `FAIL`, or `INCONCLUSIVE`. The report
lives beside `replay/` as `visual_fields_result.json`; a mismatch or inconclusive
reading returns a nonzero status without rewriting the completed raw capture.
This is not a verdict on every video frame or profile-based hold timing. An
unavailable maintenance snapshot makes a collection incomplete, not a product
failure.

The raw bench requires an ESP32-S3 USB Serial/JTAG device with a unique USB
serial number. Set `DEVICE_PORT` when several compatible devices are attached.
An unavailable explicit port stops collection. The collector rechecks that port
and its serial at the upload boundary, then finds the same serial after upload
even if the device reappears at a different path. Raw and preserving benches
share one DUT lease across Wi-Fi, USB reopen, upload and restoration.

Preview old camera videos with `python3 scripts/cleanup_camera_videos.py`; add
`--apply` to remove them. The command keeps 14 days of video under
`.artifacts/bench`, preserves reports, logs, timing files and still images, and
records removals beside each affected run. It skips unfinished runs, symlinks,
and open or recently modified videos; deletion requires a working `lsof`.
If cleanup is interrupted between deletion and recording it, the record retains
that file as pending rather than reporting an unverified removal.
The command runs once; schedule it locally for recurring cleanup.

</details>

## Before committing

### Contributor forks

Keep your fork as `origin` and add the official repository as `upstream`.
Use the Git name `contributor` and your GitHub-provided `noreply` email address.
[Find your GitHub commit email](https://docs.github.com/en/account-and-profile/how-tos/email-preferences/setting-your-commit-email-address).

```sh
git remote add upstream https://github.com/v1simple/v1simple.git
git fetch upstream main
git config --local user.name contributor
git config --local user.email 'YOUR_GITHUB_NOREPLY_EMAIL'
python3 scripts/check_public_commit_metadata.py --identity-only
```

After staging your changes, check the diff and scan the proposed snapshot
before committing.

```sh
git diff --cached --check
python3 scripts/check_public_snapshot_privacy.py --index
```

Before pushing your branch to your fork, check the outgoing commit metadata
and content.

```sh
python3 scripts/check_public_commit_metadata.py --revision upstream/main..HEAD
python3 scripts/check_public_snapshot_privacy.py --history-tip HEAD --history-base upstream/main
```

### Official publisher checkouts

The publisher setup is for checkouts with the official repository as `origin`.
Set up the repository privacy boundary once per official clone, and verify it
before working or committing.

```sh
./scripts/setup-hooks.sh
./scripts/check_local_privacy_setup.py  # quick local identity, hook, index, and destination check
```

Never bypass the hooks or remote checks. The local checker requires an
owner-only private-term list at `~/.config/v1simple/privacy_terms.txt`; keep
site-specific names, addresses, networks, and device identifiers there, never
in this repository.

## Publish a release

Run the checks relevant to your change, then push the clean, reviewed commit
to request publication.

```sh
git push origin HEAD:release-candidate
```

GitHub CI qualifies the exact commit and saves the versioned standard package.
After CI passes, Release advances `main` to that commit and publishes the saved
package. The Release summary links to the public release and verified installer.
A failed CI run leaves the candidate on `release-candidate`. See
[Release recovery](#release-recovery) for CI retries and interrupted deliveries.

<details>
<summary>Build a local release package</summary>

Use a clean checkout without untracked files or ignored source inputs.
Run `python3 scripts/prepare_release.py --prepare` and set `release_version`
to the printed `selected` value without a leading `v`. Use a new or empty
destination directory.

```sh
V1_RELEASE_VERSION="${release_version:?Set release_version first}" ./scripts/build_production_artifacts.sh
release_sha="$(git rev-parse HEAD)"
python3 scripts/package_release_artifacts.py --version "v${release_version}" \
  --release-dir "../v1simple-release-v${release_version}-${release_sha}"
```

Packaging verifies four image hashes, partition layout and embedded version, and includes [corresponding source](ARDUINO_ESP32_REBUILD.md). Old `release/` output may be stale. For car use `PIO_ENV=esp32-s3-car-install`, `--env esp32-s3-car-install` and a `-car` destination. [Installation and recovery](INSTALLATION.md#upgrading-existing-device-data)

Without PlatformIO, supply `--build-dir`, `--partitions`, `--flash-mode`, `--flash-freq`, `--flash-size` and the installed `--arduino-source-dir`. Otherwise packaging uses the selected PlatformIO interpreter.

</details>

<details>
<summary>Exercise the release package with JBV1</summary>

Install the standard application from the extracted `qualified-standard-release`
artifact. Use a clean bench checkout and an Android device running JBV1
`2026.11.30` (version code `2026113000`). Connect one DUT to the replay source
and switch the physical detector off.

```sh
./behavior-bench.sh release --package "$package" --port "$dut_port" \
  --android-serial "$android_serial" --real-v1-off \
  --detector-model "$two_slot_model" --sweep-write-model "$six_slot_model" \
  --out-dir "$private_run_directory"
```

The command compares the installed application bytes with the package, runs
the 16 JBV1 suites including the 19 selectable profile editor cases and both
stationary alert configurations, and repeats
the byte comparison after the final case. Its private `qualification.json`
records the source commit, application digest, app version, elapsed time and
per-case results. Exit code 0 means every required case passed with verified
restoration. Exit code 1 indicates a behavior failure and 2 an inconclusive run.
The default location is a stationary point on I-95 in Jacksonville. At that
point the installed-settings case reads JBV1’s **Mute while stationary**
switch before presenting an alert. Each X, K, and Laser observation must show
zero speed and the muted row or priority warning selected by that switch.
The unmuted case temporarily clears the three band switches and verifies
their original values after a cold restart.
The run permits one fresh attempt after verified restoration when a camera
window has a frame gap or the tablet observed the expected timing sequence
but lacked a complete post-request sample. Both attempts are retained.
Independent cases continue after an inconclusive measurement with verified
restoration. An unresolved case keeps the overall result inconclusive.
To repeat individual cases locally, pass `--case` with each case name from
the receipt, for example `--case jbv1-timing --case jbv1-sweep-writes`.
A successful selection records `SELECTED_CASES_PASS`. Only the full command
can produce a release-ready decision or post a commit status.
If the DUT last used a different detector, supply `--replay-address` with the
known Bluetooth address of the controlled replay. The runner can then account
for a change to the last-connected address when a fresh capture on that DUT
identifies the selected peer and boot. Other settings still have to match.
The receipt records the bench revision separately for comparisons against older
firmware. Posting a status with `--status-repository OWNER/REPO` requires the
bench checkout to match the package revision.

</details>

## Release recovery

Review the Linux, macOS, CodeQL and Code Quality results after the push.
For a direct push to `main`, the push hook requires the full local gate to
have passed on the exact commit, including documentation-only changes.

<details>
<summary>CI retries, release recovery and installer verification</summary>

**Retry unchanged CI inputs.** Set `run`, `attempt`, `sha` to run ID, attempt and full commit. Save evidence under a new external `receipts` directory. Download the Linux artifact if available.

```sh
mkdir -p "$receipts"
gh run view "$run" --attempt "$attempt" --json headSha,event,conclusion,jobs \
  > "$receipts/run-$run-attempt-$attempt.json"
gh run view "$run" --attempt "$attempt" --log-failed > "$receipts/run-$run-attempt-$attempt.log"
gh run download "$run" --name "ci-test-log-$sha-attempt-$attempt" \
  --dir "$receipts/run-$run-attempt-$attempt"
```

When authorized, use `gh run rerun "$run" --job "$job"` for one job’s `databaseId` and dependents, or `gh run rerun "$run" --failed` for several. Keep passing jobs. If the fix changes the candidate, check the affected behavior and push the new commit to `release-candidate` for fresh CI.

**Publish or resume.** Default is the next patch after the newest strict semantic-version tag. Set `FIRMWARE_VERSION` to exactly the next minor or major for that increment. Release verifies embedded version and reserves an annotated tag on the CI commit. Release and Pages recheck remote `main` and tags after reservation and before publication. Concurrent pushes can leave unused tags or arrive after the last check.

- **Interrupted draft or repeated CI** — resume the original Release run for the reserved commit.
- **Already public** — compare standard attachments byte-for-byte. A match skips release writes. Missing, extra or different assets stop recovery. Intentional changes need a new version.
- **Interrupted Pages** — rebuild from verified attachments and checkout. Legacy retries retain their workflow. Verify legacy bytes read-only first.

**After publication**, independently verify tag→commit and stable/latest identity. Download all assets, compare sizes/digests and record SHA-256. Compare canonical Pages files with GitHub and qualified installer files. Fresh `manifest.json` writes `merged-firmware.bin` at zero. Preserving `manifest-update.json` writes `firmware-update.bin` at 131072 with its exact size and SHA-256. Match those bytes inside the merged image. Match corresponding-source receipt to tag, commit and app hash. Recheck identity. Repeat if served bytes change. Audit car separately. [Changelog](../CHANGELOG.md)

</details>
