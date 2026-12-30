# Building and maintaining V1Simple

Run commands from the repository root. [Firmware guide](behavior/README.md) · [Contributing](../CONTRIBUTING.md) · [Installation](INSTALLATION.md)

## Build from source

Use the Node.js version in [package.json](../interface/package.json). The first build needs internet access. Install the pinned PlatformIO Core in your Python environment.

```sh
python3 -m pip install "$(python3 scripts/host_tools.py get pioarduino_requirement)"
./build.sh
```

- `./build.sh --upload` updates the firmware and web interface over USB.
- **`--all` and `--upload-fs` overwrite LittleFS. `--reset` erases flash.** [Back up profiles](USB_PROFILES.md) first.
- For filesystem writes, run `pio pkg install` and install the `littlefs-python` version from `python3 scripts/host_tools.py get littlefs-python`. The build checks audio and capacity.
- `--clean` removes `.pio/build`, `interface/build` and `interface/.svelte-kit`. `--reset` includes this cleanup.
- `--skip-web` and direct `pio run` reuse a verified frontend. Use `--skip-web` only without `--clean` or `--reset`. If the frontend is stale, run `(cd interface && npm run build)`.
- `PIO_CMD` selects PlatformIO. `--env` selects the edition. Production builds use `PIO_ENV`.

## Verify a change

Choose the [relevant suite](behavior/README.md). The native runner executes suites serially. Without a suite name it runs all eligible suites for that environment. The `native_car` runner selects only `test_car_mode_*`.

```sh
python3 scripts/run_native_tests_serial.py --env native-sanitized test_display_pipeline_module
python3 scripts/run_native_tests_serial.py --env native_car
(cd interface && npm run lint && npm test && npm run build)
```

| Check | Command |
| --- | --- |
| Committed `HEAD` in a clean Linux checkout | `./scripts/run_clean_linux_ci.sh --engine docker`. Add `--preflight-only` for setup and a subset of tests. |
| macOS replay | `./scripts/run_macos_replay_tests.sh`. Append `swift` or `lifecycle` for one suite. |
| macOS recorder self-tests | `./scripts/run_macos_replay_tests.sh recorders` |
| Offline Android checks, JDK 17+ | `PYTHONPATH=scripts/bench:scripts "$(./scripts/bench_python.sh --visual)" scripts/run_android_host_tests.py` |
| Firmware qualification, including both hardware builds | `./scripts/ci-test.sh` |
| CI, privacy, packaging, installer or delivery tooling changes | `./scripts/ci-test.sh --release-tools` |
| Bench tooling, replay or detector protocol changes | `./scripts/ci-test.sh --bench-tools` (offline, with JDK 17+, Swift and FFmpeg) |

Run the relevant checks independently. Neither tools command qualifies firmware
or clears an existing qualification. On Ubuntu, run
`./scripts/bootstrap_linux_validation.sh bench` for the offline tools. On macOS, the
offline suite also checks the native replay and recording tools.

For [installed firmware](behavior/UNATTENDED_BENCH.md), use `behavior-bench.sh`. The following commands **upload code**. Set `DEVICE_PORT` to the intended board first.

```sh
DEVICE_PORT=/dev/cu.usbmodemXXXX ./scripts/run_device_tests.sh --quick
DEVICE_PORT=/dev/cu.usbmodemXXXX ./bench.sh --replay --camera
```

[Camera results](behavior/CAMERA_FIELDS.md) · [Bench equipment](BENCH_TESTING.md)

## Before committing

### Contributor forks

Keep your fork as `origin`. Set up `upstream` once and use your [GitHub noreply address](https://docs.github.com/en/account-and-profile/how-tos/email-preferences/setting-your-commit-email-address).

```sh
git remote add upstream https://github.com/v1simple/v1simple.git
git fetch upstream main
git config --local user.name contributor
git config --local user.email 'YOUR_GITHUB_NOREPLY_EMAIL'
python3 scripts/check_public_commit_metadata.py --identity-only
```

After staging, run `git diff --cached --check` and `python3 scripts/check_public_snapshot_privacy.py --index`. Before pushing to your fork, check outgoing commits.

```sh
python3 scripts/check_public_commit_metadata.py --revision upstream/main..HEAD
python3 scripts/check_public_snapshot_privacy.py --history-tip HEAD --history-base upstream/main
```

### Official publisher checkouts

With the official repository as `origin`, run `./scripts/setup-hooks.sh` once per clone. Keep site-specific identifiers in the owner-only `~/.config/v1simple/privacy_terms.txt`. Run `./scripts/check_local_privacy_setup.py` before work and before committing. Never bypass hooks or remote checks.

## Publish a release

Build and qualify locally once. GitHub checks public history and delivers the
saved package. A direct push to `main` requires a successful local gate for the
same release inputs. README, changelog, guide and other
[non-product changes](../scripts/release_inputs.py) keep the tested revision
and firmware hash. Privacy checks still apply to every push.

### Local package

Use a clean checkout without untracked or ignored source inputs. On the
[supported Ubuntu image](../config/host_tools.json), run
`./scripts/bootstrap_linux_validation.sh ci` to install the firmware validation tools.
Use the resulting Python environment on your PATH. The gate installs frontend dependencies.

Run `python3 scripts/prepare_release.py --prepare` and set `release_version` to
the numeric version shown as `selected`. Use a new or empty output directory.

```sh
PIO_ENV=waveshare-349 V1_CANDIDATE_VERSION="${release_version:?Set release_version first}" ./scripts/ci-test.sh
package="../v1simple-release-v${release_version}-$(git rev-parse --short HEAD)"
python3 scripts/package_release_artifacts.py --env waveshare-349 \
  --version "v${release_version}" --qualification \
  --firmware-gate .artifacts/firmware-gate.json \
  --release-dir "$package"
```

Package the build produced by the gate. The package records the commit and
attachment hashes in `qualification.json` and binds the app image to the
successful gate in `firmware-gate.json`.

For a standalone production package, use
`./scripts/bootstrap_linux_validation.sh release` on Ubuntu or install the
release packages with `python3 scripts/host_tools.py packages release | xargs python3 -m pip install`
and run `npm ci` in `interface/`. Run `./scripts/build_production_artifacts.sh`
with `V1_RELEASE_VERSION` set to the selected number and package with
`--version`, `--env` and `--release-dir`. For car-install, use
`esp32-s3-car-install` as both the build’s `PIO_ENV` and the package’s `--env`,
with a separate `-car` destination. [Corresponding source](ARDUINO_ESP32_REBUILD.md) · [JBV1 release check](behavior/UNATTENDED_BENCH.md#jbv1-release-check)

### Deliver the tested package

GitHub runs the Release workflow from `main`. Before the first delivery, verify
that the workflow on `main` uses `transfer_release.py` to download the draft.

Use the saved package directory and an authenticated GitHub CLI. Stage once
before pushing the reviewed candidate. Staging checks the package locally and
uploads only its listed files to an unpublished `qualified-vX.Y.Z` draft.

```sh
python3 scripts/transfer_release.py stage "$package"
git push origin HEAD:release-candidate
```

CI checks identities, commit messages, paths, secrets and personal data.
Keep site-specific privacy terms local. Release verifies the draft checksum,
tested source, firmware receipt, attachments and installer before advancing
`main`. The release tag identifies the reviewed commit. The packaged source
and firmware keep the original build commit.

Keep the staging draft for retries until the public release and Pages are
verified. Never publish the staging draft. A different package for the same
version requires resolving the existing draft first.

## Release recovery

- **Privacy check failed** — Inspect the finding. Treat exposed credentials as compromised. Removing a file from the latest commit leaves earlier copies in history.
- **Release interrupted** — Check whether `main` already points to the candidate and whether the tag was reserved. Resume the original Release run for that commit. The default version increments the patch. `FIRMWARE_VERSION` can select the next minor or major.
- **Already published** — Compare all assets byte for byte. Stop on missing, extra or changed content. Intentional changes need a new version.
- **Pages interrupted** — Rebuild from verified attachments and the matching checkout. Check tag, commit, latest release and [corresponding source](ARDUINO_ESP32_REBUILD.md).

Verify both hosted manifests against the package. `manifest.json` writes `merged-firmware.bin` at zero. `manifest-update.json` writes `firmware-update.bin` at `0x20000`. Check the size, SHA-256 and matching app bytes in the merged image. Verify car-install separately.
