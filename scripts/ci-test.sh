#!/bin/bash
# Local build and qualification gate.

set -euo pipefail

# Swift records absolute module paths. Use one spelling even through a symlink.
cd -P "$(dirname "$0")/.."
ROOT_DIR="$PWD"

run_tracked_shellcheck() {
  local tracked_scripts=()
  local script
  while IFS= read -r -d '' script; do
    tracked_scripts+=("$script")
  done < <(git ls-files -z '*.sh')
  if [[ "${#tracked_scripts[@]}" -eq 0 ]]; then
    echo "No tracked shell scripts found; refusing a zero-file pass." >&2
    return 1
  fi
  shellcheck --severity=error "${tracked_scripts[@]}"
}

usage='Usage: scripts/ci-test.sh [--release-tools|--bench-tools]
  No arguments   Qualify firmware and build the production image.
  --release-tools  Test validation, packaging and delivery tools locally.
  --bench-tools    Test offline bench tools and the replay protocol.'

if (( $# > 1 )); then echo "$usage" >&2; exit 2; fi
case "${1-}" in
  -h|--help) echo "$usage"; exit 0 ;;
  --release-tools)
    ruff check scripts/ tools/
    run_tracked_shellcheck
    python3 scripts/check_workflow_action_pins.py
    python3 scripts/test_check_workflow_action_pins.py
    python3 scripts/test_build_context.py
    python3 scripts/test_check_memory_headroom.py
    python3 scripts/test_build_reset.py
    python3 scripts/test_prepare_web_build.py
    python3 scripts/test_ci_gate_contract.py
    python3 scripts/test_verify_esp32s3_framework.py
    python3 scripts/test_production_warning_contract.py
    python3 scripts/test_check_tracked_source_state.py
    python3 scripts/test_check_public_snapshot_privacy.py
    python3 scripts/test_public_privacy_hooks.py
    python3 scripts/test_check_public_commit_metadata.py
    python3 scripts/test_prepare_release.py
    python3 scripts/test_release_publication.py
    python3 scripts/test_release_delivery.py
    python3 scripts/test_release_artifacts.py
    python3 scripts/test_firmware_gate_receipt.py
    node --test scripts/test_preserve_install.mjs
    python3 scripts/test_stage_release_licenses.py
    python3 scripts/test_host_tools.py
    python3 scripts/test_bootstrap_platformio_packages.py
    python3 scripts/test_build_tool_versions.py
    python3 scripts/test_linux_validation_environment.py
    exit 0 ;;
  --bench-tools)
    python3 scripts/test_v1replay_publication_safety.py
    python3 tools/v1replay/verify/verify_protocol.py
    python3 scripts/test_run_device_tests.py
    python3 scripts/test_camera_artifacts.py
    python3 scripts/test_cleanup_camera_videos.py
    python3 scripts/test_camera_preflight.py
    BENCH_PYTHON="$(./scripts/bench_python.sh)"
    "$BENCH_PYTHON" scripts/test_bench_python.py
    python3 scripts/test_usb_profiles.py
    python3 scripts/bench/test_profile_controls_bundle.py
    python3 scripts/test_swift_recorder.py
    VISUAL_PYTHON="$(./scripts/bench_python.sh --visual)"
    "$VISUAL_PYTHON" scripts/test_bench_window.py
    "$VISUAL_PYTHON" scripts/test_maintenance_association.py
    "$VISUAL_PYTHON" scripts/test_serial_reply_readiness.py
    env PYTHONPATH=scripts \
      "$VISUAL_PYTHON" -m unittest scripts.test_read_replay_fields
    "$VISUAL_PYTHON" \
      -m unittest discover -s scripts -p 'test_behavior_*.py'
    "$BENCH_PYTHON" scripts/test_bench_android.py
    env PYTHONPATH=scripts/bench:scripts \
      "$VISUAL_PYTHON" scripts/run_android_host_tests.py
    env PYTHONPATH=scripts/bench:scripts \
      "$VISUAL_PYTHON" -m unittest discover -s scripts -p 'test_jbv1_*.py'
    if [[ "$(uname -s)" == "Darwin" ]]; then
      ./tools/v1replay/scripts/build.sh
      ./scripts/run_macos_replay_tests.sh
      ./scripts/run_macos_replay_tests.sh recorders
    fi
    exit 0 ;;
  '') [[ $# -eq 0 ]] || exit 2 ;;
  *) echo "$usage" >&2; exit 2 ;;
esac

mkdir -p "$ROOT_DIR/.artifacts"
rm -f "$ROOT_DIR/.artifacts/ci-gate-passed.sha" "$ROOT_DIR/.artifacts/firmware-gate.json"
SECONDS=0
QUALIFICATION_SHA=""
if python3 scripts/check_tracked_source_state.py >/dev/null 2>&1; then
  QUALIFICATION_SHA="$(git rev-parse HEAD)"
else
  echo "[ci] testing the current working tree; no publication marker will be written"
fi
PIO_JOBS="${PLATFORMIO_RUN_JOBS:-}"
if [[ -n "$PIO_JOBS" && ! "$PIO_JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid PLATFORMIO_RUN_JOBS: $PIO_JOBS" >&2
  echo "Expected a positive integer." >&2
  exit 2
fi

run_step() {
  echo "[run] $1"
  shift
  "$@"
}

PIO_CMD="${PIO_CMD:-pio}"
if ! command -v "$PIO_CMD" >/dev/null 2>&1; then
  echo "PlatformIO not found in PATH." >&2
  exit 1
fi
source "$ROOT_DIR/scripts/platformio_ca_bundle.sh"
export PIO_CMD SSL_CERT_FILE REQUESTS_CA_BUNDLE

CAR_BUILD_ARGS=(-e esp32-s3-car-install)
if [[ -n "$PIO_JOBS" ]]; then
  CAR_BUILD_ARGS+=(-j "$PIO_JOBS")
fi

# Toolchain
run_step "PlatformIO Core version" python3 scripts/check_platformio_core_version.py --pio "$PIO_CMD"
run_step "Workflow action pin contract" python3 scripts/check_workflow_action_pins.py

# Privacy
run_step "Public commit metadata privacy guard" python3 scripts/check_public_commit_metadata.py --revision=--all
run_step "Public publication-history privacy guard" python3 scripts/check_public_snapshot_privacy.py --all-history
run_step "v1replay source-only publication guard" python3 tools/v1replay/verify/check_publication_safety.py

# Frontend
run_step "Frontend dependencies" bash -c 'cd interface && npm ci'
run_step "Frontend dependency audit" bash -c 'cd interface && npm audit --audit-level=high'
run_step "Frontend lint and type checks" bash -c 'cd interface && npm run lint'
run_step "Frontend unit tests" bash -c 'cd interface && npm test'
# PlatformIO static analysis loads build metadata through the production
# pre-hooks, so it needs the same verified assets as the later car build.
run_step "Frontend bundle" bash -c 'cd interface && npm run build'

# Static Analysis
run_step "Firmware static analysis" "$PIO_CMD" check -e waveshare-349 --fail-on-defect=medium

run_step "LittleFS compatibility regression suite" python3 scripts/test_check_littlefs_image_compatibility.py
run_step "App-only upload offset regression suite" python3 scripts/test_force_app_upload_offset.py
run_step "Bundled web interface regression suite" python3 scripts/test_generate_web_bundle.py
run_step "Maintenance HTTP ingress contract" python3 scripts/test_maintenance_ingress_contract.py
run_step "Maintenance WiFi reconnect ownership" python3 scripts/test_wifi_client_recovery.py

# Native Tests
run_step "Native sanitizer unit tests" python3 scripts/run_native_tests_serial.py --env native-sanitized
run_step "Native car-mode unit tests" python3 scripts/run_native_tests_serial.py --env native-car
run_step "BLE bond startup authority" python3 scripts/test_ble_bond_bootstrap.py
run_step "Settings Apply lifecycle" python3 scripts/test_settings_apply_lifecycle.py
run_step "Settings runtime recovery lifecycle" python3 scripts/test_settings_runtime_recovery.py
run_step "Disconnected display scheduling lifecycle" python3 scripts/test_display_scheduler_lifecycle.py
run_step "GPS loop ingestion lifecycle" python3 scripts/test_gps_loop_ingestion.py
run_step "Drive runtime policy lifecycle" python3 scripts/test_drive_runtime_policies.py
run_step "Battery input and shutdown lifecycle" python3 scripts/test_battery_input_lifecycle.py
run_step "Power clock and voltage confirmation lifecycle" python3 scripts/test_power_runtime_lifecycle.py

# Hardware Variant Builds
run_step "Car install dependencies" "$PIO_CMD" pkg install -e esp32-s3-car-install
run_step "Car install firmware clean" "$PIO_CMD" run "${CAR_BUILD_ARGS[@]}" -t clean
run_step "Car install firmware build" "$PIO_CMD" run "${CAR_BUILD_ARGS[@]}"
CAR_BUILD_DIR="$(python3 scripts/build_context.py --pio "$PIO_CMD" --env esp32-s3-car-install --get build_dir)"
run_step "Car install image header" python3 scripts/check_release_image_info.py \
  --pio "$PIO_CMD" --env esp32-s3-car-install --image "$CAR_BUILD_DIR/firmware.bin"

# Production Build
SELECTED_VERSION="${V1_CANDIDATE_VERSION:-${V1_RELEASE_VERSION:-}}"
run_step "Production artifact build" env V1_RELEASE_VERSION="$SELECTED_VERSION" \
  ./scripts/build_production_artifacts.sh --from-local-gate
run_step "HTTP transfer lifecycle with pinned transport" python3 scripts/test_http_transfer_lifecycle.py

if [[ -n "$QUALIFICATION_SHA" && "$(git rev-parse HEAD)" == "$QUALIFICATION_SHA" ]]; then
  run_step "Tracked source state" python3 scripts/check_tracked_source_state.py
  PRODUCTION_BUILD_DIR="$(python3 scripts/build_context.py --pio "$PIO_CMD" --env "${PIO_ENV:-waveshare-349}" --get build_dir)"
  run_step "Firmware gate receipt" python3 scripts/firmware_gate_receipt.py \
    --source-sha "$QUALIFICATION_SHA" --firmware "$PRODUCTION_BUILD_DIR/firmware.bin" \
    --expected-version "$SELECTED_VERSION"
  printf '%s\n' "$QUALIFICATION_SHA" > "$ROOT_DIR/.artifacts/ci-gate-passed.sha"
else
  echo "[info] checks passed without an exact-commit publication marker"
fi

echo "Firmware checks passed in ${SECONDS}s"
