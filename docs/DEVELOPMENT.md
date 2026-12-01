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

A build from a clean release tag displays that tag’s version. An ordinary
untagged build, modified checkout or source archive displays `0.0.0-dev`.
The same rule applies to the car installation build.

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

To reproduce GitHub's Ubuntu gate, start Docker and run this from a clean
checkout:

```sh
./scripts/run_clean_linux_ci.sh --engine docker
```

The script uses the declared Ubuntu x86-64 image and tool versions, tests the
exact commit in an isolated clone, and checks the built web interface pages. Keep
the native macOS gate for the Swift, Bluetooth and recorder checks. Package
acquisition gets at most three attempts for recognized transient download
failures; tests and analysis failures stop the gate.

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
Ordinary pushes and IDE Sync use the same verified privacy gate. Patch is the
default and is derived from the newest strict semantic-version tag. To select
the next minor or major, change `FIRMWARE_VERSION` in the reviewed product
change to exactly that next version. Arbitrary version jumps are rejected.

Release builds inject the selected version, verify it in the firmware binary,
and reserve an annotated tag on the exact commit that passed CI. Release and
Pages eligibility checks reread remote `main` and tags after reservation and
immediately before each hosted publication. Git omits an unchanged branch from
a tag push, and GitHub Release and Pages operations occur separately from ref
reads. An intervening push can leave an unused, append-only version tag. If a
check sees newer `main`, the run skips a new GitHub Release and Pages. The
original run may repair assets for an already public Release at its own tag.
New commits may still arrive after the last remote check while a hosted action
is underway. [CHANGELOG.md](../CHANGELOG.md) is the curated summary. Generated
notes and history live in GitHub Releases.
