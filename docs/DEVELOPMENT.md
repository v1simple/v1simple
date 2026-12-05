# Building and maintaining V1Simple

For installation and everyday use, start with the [README](../README.md).
Run the commands below from the repository root.

## Build from source

Install the pioarduino Core version declared in [host_tools.json](../config/host_tools.json),
plus a Node.js version accepted by `interface/package.json`:

```sh
python3 -m pip install "$(python3 scripts/host_tools.py get pioarduino_requirement)"
```

From the repository root:

```sh
./build.sh          # build the web interface and default firmware
./build.sh --upload # update firmware and web interface, preserving stored data
./build.sh --all    # build, flash LittleFS and firmware, then monitor serial
```

Ordinary builds and `--upload` build the embedded web interface and firmware
without changing `data/` or running the separate audio staging and capacity
checks. PlatformIO manages its normal toolchain dependencies, including its
internal LittleFS support. The first build needs network access for project and
npm dependencies. If using an existing PlatformIO installation, set `PIO_CMD` to
its executable. The selected `--env` also reaches filesystem staging and
capacity checks. `scripts/build_production_artifacts.sh` uses `PIO_CMD` and
`PIO_ENV` for its firmware, filesystem and verification steps.

No GitHub release or version flag is needed for `./build.sh --clean --all`.
The command prints the firmware version before building. Both editions use the
tag version at a release tag, or the next candidate version calculated from the
latest release tag in the checkout’s history. With no release tag available
(including a source archive), the command uses the version in `include/config.h`.
A local build is not a published release. The serial boot log also identifies
the source commit when Git metadata is available. Direct PlatformIO builds
outside `build.sh` retain their development version behavior.

Run `V1_RELEASE_VERSION=<version> ./scripts/build_production_artifacts.sh`
on the clean release commit before packaging. Keep untracked files outside the
checkout and keep ignored build inputs out of source directories. The build
records the source commit, hashes of the four flash images, partition offsets
and sizes, and qualified Arduino inputs. The packager checks the staged images
and layout against that record, verifies the embedded firmware version, and
produces a [corresponding source archive](ARDUINO_ESP32_REBUILD.md).

Package the completed build into a new or empty directory selected by
`--release-dir`. Use the version selected by `scripts/prepare_release.py --prepare`
and the full source commit in its name, for example:

```sh
release_version=2.5.0
release_sha="$(git rev-parse HEAD)"
python3 scripts/package_release_artifacts.py --version "v${release_version}" \
  --release-dir "../v1simple-release-v${release_version}-${release_sha}"
```

The packager rejects a nonempty destination. An existing ignored `release/`
directory may contain an older package; each package belongs to its recorded
commit and build variant. For the car edition, build with
`PIO_ENV=esp32-s3-car-install`, package with `--env esp32-s3-car-install`, and
choose a separate output directory with a `-car` suffix. See
[installation and recovery](INSTALLATION.md#upgrading-existing-device-data) for
standard versus car updates, preserving versus fresh installs, and retrying an
interrupted transfer.

Read-only standalone release packaging can run without PlatformIO when supplied
`--build-dir`, `--partitions`, `--flash-mode`, `--flash-freq`, `--flash-size`
and the build's installed `--arduino-source-dir`.
Without those explicit inputs, `scripts/package_release_artifacts.py` resolves
the selected environment through its PlatformIO interpreter. Missing selected
tools fail the check; another home installation is not substituted.

Without `--skip-web`, filesystem operations (`--upload-fs`, `--all`, and `--reset`) also require
the `littlefs-python` version from `python3 scripts/host_tools.py get littlefs-python`
in the Python interpreter reported by the selected
PlatformIO executable. Before staging audio, `build.sh` checks that version and
prepares the platform and framework packages with `pio pkg install`. A missing
dependency reports the installation command for that exact Python interpreter.
These operations retain audio completeness and filesystem capacity checks.

`--skip-web` and direct `pio run` reuse only an unchanged, verified frontend
build. If it is missing or stale, run `npm run build` in `interface/` first.
For filesystem uploads, `--skip-web` also checks that existing audio staging
matches the complete audio manifest before reusing it.

`--all` overwrites internal LittleFS data. Confirm SD-backed storage before
relying on saved profiles.

## Verify a change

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

### Local checks

Before the release window, run the focused checks in parallel from a clean
checkout. Run the Linux command with Docker or Podman and the replay command on
native macOS.

```sh
./scripts/run_clean_linux_ci.sh --engine docker --preflight-only
./scripts/run_macos_replay_tests.sh
```

Linux starts with the pinned Ubuntu amd64 image and the CI bootstrap. It
acquires cold PlatformIO packages, checks the selected interpreter after that
install, exercises the three-attempt retry bound, installs and audits npm
dependencies, and runs the audio-grader, newer-first event-log retention and
offline Android suites. The console reports exit codes and elapsed time for
each completed stage. Keep the printed `.artifacts/clean-linux-*` directory
with its checkout SHA, environment, stage logs and exit status. A cold failure
stops subsequent stages. Use its stage command for diagnosis in the equivalent
bootstrapped Ubuntu environment, then repeat the cold command if bootstrap,
acquisition, the lockfile or the selected toolchain changed.

The macOS command reports separate Swift replay and peripheral lifecycle
results. Use `./scripts/run_macos_replay_tests.sh swift` or
`./scripts/run_macos_replay_tests.sh lifecycle` to repeat one suite. It uses the
hosted Xcode from `config/host_tools.json` when installed, then the local Xcode or
selected developer tools. Set `DEVELOPER_DIR` to select a particular Xcode.

The offline Android policy checks use a host JDK (17 or later), without an
Android SDK, emulator or device. The Linux CI bootstrap installs the JDK. On
macOS, set `JAVA_HOME` to an installed JDK if `java` and `javac` on `PATH` do not
work. Run the same five-module block used by the normal gate with:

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
./scripts/ci-test.sh  # complete pre-push/release code, test, and build gate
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

Audio and K-volume reanalysis also require a new `--analysis-dir` outside the
original capture, as shown in the bench guide.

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

Keep changes focused, read [AGENTS.md](../AGENTS.md), run checks proportionate to
the change, inspect the final diff, and state whether hardware or camera
evidence was collected. Run the complete gate before a push or release.

For maintenance, the [behavior traces](behavior/README.md) connect the
repaired profile, protocol, ALP and camera paths to their owners and focused
tests, with explicit limits on what each fix proves and a bounded agent prompt.

## Releases

Successful push CI for the current public `main` qualifies a release.
After the early checks, freeze the reviewed commit. Use the native privacy
check, then run `./scripts/ci-test.sh` from the clean checkout. The normal push
hook requires the full gate marker for the exact SHA, including after a
docs-only amendment. For an authorized push, review the Linux and macOS CI
results and the CodeQL and Code Quality analyses for that SHA. Release accepts
successful push-origin CI for its own repository and current `main`. A local
run or workflow dispatch is diagnostic evidence. Additional versioned local
standard and car package audits can overlap hosted CI after the exact native
gate. Use separate package destinations for each edition.

For a transient failure with unchanged SHA and inputs, save the original
attempt's logs and job IDs before retrying. Set `run`, `attempt` and `sha` to
the failing run ID, attempt number and full commit. Set `receipts` to a new
directory outside the checkout. The Linux failure artifact includes the
attempt number.

```sh
mkdir -p "$receipts"
gh run view "$run" --attempt "$attempt" --json headSha,event,conclusion,jobs \
  > "$receipts/run-$run-attempt-$attempt.json"
gh run view "$run" --attempt "$attempt" --log-failed > "$receipts/run-$run-attempt-$attempt.log"
gh run download "$run" --name "ci-test-log-$sha-attempt-$attempt" \
  --dir "$receipts/run-$run-attempt-$attempt"
```

Download the artifact if the Linux job produced one. When retry is authorized,
`gh run rerun "$run" --job "$job"` uses the failed job's `databaseId` and
includes its dependents. Use `gh run rerun "$run" --failed` when several jobs
need retry. Retain independent successes on the same inputs. If a managed scan
cannot be restarted or a run was deleted, keep the required check open until
an authoritative run supplies it. For a source, fixture or toolchain fix,
pass the focused regression first, then qualify the new SHA with the exact
native gate and its own push-origin hosted results. Retry an interrupted
publication from its original Release run to retain its release identity.

Patch is the default and is derived from the newest strict semantic-version
tag. To select the next minor or major, change `FIRMWARE_VERSION` in the
reviewed product change to exactly that next version. Arbitrary version jumps
are rejected.

Release builds inject the selected version, verify it in the firmware binary,
and reserve an annotated tag on the exact commit that passed CI. Release and
Pages eligibility checks reread remote `main` and tags after reservation and
immediately before each hosted publication. Git omits an unchanged branch from
a tag push, and GitHub Release and Pages operations occur separately from ref
reads. An intervening push can leave an unused, append-only version tag. If a
check sees newer `main`, the run skips a new GitHub Release and Pages. The
original Release run can finish its interrupted draft. Once public, it verifies
the complete standard attachment set byte for byte. Its Pages job reconstructs
the installer from those attachments and the qualified checkout. Missing,
additional or different assets stop recovery. Use a new qualified version for
an intentional change. A repeated CI completion on an already reserved commit
defers to the original Release run. Runs created before this behavior retain
their original workflow on rerun. Verify a legacy public release read-only
before choosing a separate recovery.
New commits may still arrive after the last remote check while a hosted action
is underway. [CHANGELOG.md](../CHANGELOG.md) is the curated summary. Generated
notes and history live in GitHub Releases.

After Release and Pages finish, verify public downloads in a separate read-only
run. Resolve the annotated tag to the candidate and confirm the expected stable
release and latest status. Download every expected asset, compare published
sizes and digests, and record SHA-256 for each. Download the canonical Pages
manifests and binaries and compare them with GitHub and the committed installer
files. The fresh manifest must start the merged image at offset `0`. The
preserving manifest must declare the app at `131072` with its actual length
and SHA-256, and the merged image must contain those exact app bytes at that
offset. Verify the corresponding-source receipt against the tag, commit and app
hash, then recheck public release identity. Repeat the public check if the
served bytes change. Local car packages have their own build and audit records.
