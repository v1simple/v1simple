#!/bin/bash
# Authoritative repo gate used locally and by GitHub workflows.

set -euo pipefail

# Swift records absolute module paths. Use one spelling even through a symlink.
cd -P "$(dirname "$0")/.."
ROOT_DIR="$PWD"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

usage() {
  cat <<'EOF'
Usage: scripts/ci-test.sh [--help]

  --help   Show this message.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo -e "${RED}Unknown argument: $1${NC}" >&2
      usage >&2
      exit 2
      ;;
  esac
done

mkdir -p "$ROOT_DIR/.artifacts"
rm -f "$ROOT_DIR/.artifacts/ci-gate-passed.sha" "$ROOT_DIR/.artifacts/firmware-gate.json"
START_TIME=$(date +%s)
QUALIFICATION_SHA=""
if python3 scripts/check_tracked_source_state.py >/dev/null 2>&1; then
  QUALIFICATION_SHA="$(git rev-parse HEAD)"
else
  echo "[ci] testing the current working tree; no publication marker will be written"
fi
PIO_JOBS="${PLATFORMIO_RUN_JOBS:-}"
if [[ -n "$PIO_JOBS" && ! "$PIO_JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo -e "${RED}Invalid PLATFORMIO_RUN_JOBS: $PIO_JOBS${NC}" >&2
  echo "Expected a positive integer." >&2
  exit 2
fi

section() {
  echo ""
  echo -e "${BLUE}== $1 ==${NC}"
}

run_step() {
  local label="$1"
  shift
  echo -e "${YELLOW}[run] ${label}${NC}"
  "$@"
  echo -e "${GREEN}[pass] ${label}${NC}"
}

run_camera_recorder_checks() {
  local module_cache="$ROOT_DIR/tools/v1replay/.build/camera-module-cache"
  local recorder="$ROOT_DIR/scripts/bench/camera_recorder.swift"
  local xcrun_driver=(xcrun)

  if [[ -d /Applications/Xcode.app/Contents/Developer ]]; then
    xcrun_driver=(env DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun)
  fi

  mkdir -p "$module_cache"
  "${xcrun_driver[@]}" swiftc -warnings-as-errors -module-cache-path "$module_cache" \
    -typecheck "$recorder"
  "${xcrun_driver[@]}" swift -module-cache-path "$module_cache" "$recorder" --self-test-timing
  "${xcrun_driver[@]}" swift -module-cache-path "$module_cache" "$recorder" --self-test-writer
  "${xcrun_driver[@]}" swift -module-cache-path "$module_cache" "$recorder" --self-test-raw-frames
  recorder="$ROOT_DIR/scripts/bench/audio_recorder.swift"
  "${xcrun_driver[@]}" swiftc -warnings-as-errors -module-cache-path "$module_cache" \
    -typecheck "$recorder"
  "${xcrun_driver[@]}" swift -module-cache-path "$module_cache" "$recorder" --self-test
}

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

PIO_CMD="${PIO_CMD:-pio}"
if ! command -v "$PIO_CMD" >/dev/null 2>&1; then
  echo -e "${RED}PlatformIO not found in PATH.${NC}" >&2
  exit 1
fi
source "$ROOT_DIR/scripts/platformio_ca_bundle.sh"
export PIO_CMD SSL_CERT_FILE REQUESTS_CA_BUNDLE

CAR_BUILD_ARGS=(-e esp32-s3-car-install)
if [[ -n "$PIO_JOBS" ]]; then
  CAR_BUILD_ARGS+=(-j "$PIO_JOBS")
fi

echo "============================================"
echo "Authoritative Local CI Gate"
echo "============================================"

section "Toolchain"
run_step "PlatformIO Core version" python3 scripts/check_platformio_core_version.py --pio "$PIO_CMD"
run_step "Workflow action pin contract" python3 scripts/check_workflow_action_pins.py
run_step "Workflow runner/cache regression suite" python3 scripts/test_check_workflow_action_pins.py

section "Build Contracts"
run_step "Selected build context regression suite" python3 scripts/test_build_context.py
run_step "Memory headroom regression suite" python3 scripts/test_check_memory_headroom.py
run_step "Build reset regression suite" python3 scripts/test_build_reset.py
run_step "Fresh web build preparation regression suite" python3 scripts/test_prepare_web_build.py
run_step "CI gate sequencing regression suite" python3 scripts/test_ci_gate_contract.py
run_step "ESP32-S3 framework contract regression suite" python3 scripts/test_verify_esp32s3_framework.py
run_step "Production warning contract regression suite" python3 scripts/test_production_warning_contract.py
run_step "Tracked source state regression suite" python3 scripts/test_check_tracked_source_state.py

section "Privacy"
# The guards run first, then the tests that prove the guards still work. A
# scanner that silently stopped detecting something passes its own scan.
run_step "Public commit metadata privacy guard" python3 scripts/check_public_commit_metadata.py --revision=--all
run_step "Public publication-history privacy guard" python3 scripts/check_public_snapshot_privacy.py --all-history
run_step "Snapshot scanner regression suite" python3 scripts/test_check_public_snapshot_privacy.py
run_step "Privacy hook regression suite" python3 scripts/test_public_privacy_hooks.py
run_step "v1replay source-only publication guard" python3 tools/v1replay/verify/check_publication_safety.py
run_step "v1replay publication guard regression suite" python3 scripts/test_v1replay_publication_safety.py
run_step "v1replay producer-to-firmware protocol contract" python3 tools/v1replay/verify/verify_protocol.py

section "Frontend"
run_step "Frontend dependencies" bash -c 'cd interface && npm ci'
run_step "Frontend dependency audit" bash -c 'cd interface && npm audit --audit-level=high'
run_step "Frontend lint and type checks" bash -c 'cd interface && npm run lint'
run_step "Frontend unit tests" bash -c 'cd interface && npm test'
# PlatformIO static analysis loads build metadata through the production
# pre-hooks, so it needs the same verified assets as the later car build.
run_step "Frontend bundle" bash -c 'cd interface && npm run build'

section "Static Analysis"
run_step "Firmware static analysis" "$PIO_CMD" check -e waveshare-349 --fail-on-defect=medium
run_step "Python tooling lint" ruff check scripts/ tools/
run_step "Tracked shell lint" run_tracked_shellcheck

section "Python Regression Tests"
# Safety-critical guard regressions already run inline above.
run_step "Device run output regression suite" python3 scripts/test_run_device_tests.py
run_step "Camera artifact regression suite" python3 scripts/test_camera_artifacts.py
run_step "Camera video retention regression suite" python3 scripts/test_cleanup_camera_videos.py
run_step "Camera preflight regression suite" python3 scripts/test_camera_preflight.py
BENCH_PYTHON="$(./scripts/bench_python.sh)" || exit 1
run_step "Bench Python environment regression suite" "$BENCH_PYTHON" scripts/test_bench_python.py
run_step "USB profile host regression suite" python3 scripts/test_usb_profiles.py
run_step "Profile controls bundle regression suite" python3 scripts/bench/test_profile_controls_bundle.py
run_step "Swift recorder cache regression suite" python3 scripts/test_swift_recorder.py
VISUAL_PYTHON="$(./scripts/bench_python.sh --visual)" || exit 1
run_step "Bench window regression suite" "$VISUAL_PYTHON" scripts/test_bench_window.py
run_step "Maintenance association regression suite" "$VISUAL_PYTHON" scripts/test_maintenance_association.py
run_step "Serial reply readiness regression suite" "$VISUAL_PYTHON" scripts/test_serial_reply_readiness.py
run_step "Replay visual field reader regression suite" env PYTHONPATH=scripts \
  "$VISUAL_PYTHON" -m unittest scripts.test_read_replay_fields
run_step "Unattended behavior bench regression suite" "$VISUAL_PYTHON" \
  -m unittest discover -s scripts -p 'test_behavior_*.py'
run_step "Android bench adapter regression suite" "$BENCH_PYTHON" scripts/test_bench_android.py
run_step "Offline Android policy regression suites" env PYTHONPATH=scripts/bench:scripts \
  "$VISUAL_PYTHON" scripts/run_android_host_tests.py
run_step "JBV1 app and proxy evidence regression suite" "$VISUAL_PYTHON" \
  -m unittest discover -s scripts -p 'test_jbv1_*.py'
run_step "LittleFS compatibility regression suite" python3 scripts/test_check_littlefs_image_compatibility.py
run_step "Commit metadata regression suite" python3 scripts/test_check_public_commit_metadata.py
run_step "App-only upload offset regression suite" python3 scripts/test_force_app_upload_offset.py
run_step "Bundled web interface regression suite" python3 scripts/test_generate_web_bundle.py
run_step "Release preparation regression suite" python3 scripts/test_prepare_release.py
run_step "Release publication regression suite" python3 scripts/test_release_publication.py
run_step "Release delivery regression suite" python3 scripts/test_release_delivery.py
run_step "Release artifact packaging regression suite" python3 scripts/test_release_artifacts.py
run_step "Firmware gate receipt regression suite" python3 scripts/test_firmware_gate_receipt.py
run_step "Preserve installer interaction regression suite" node --test scripts/test_preserve_install.mjs
run_step "Release license staging regression suite" python3 scripts/test_stage_release_licenses.py
run_step "Host-tool bootstrap declaration regression suite" python3 scripts/test_host_tools.py
run_step "PlatformIO package bootstrap regression suite" python3 scripts/test_bootstrap_platformio_packages.py
run_step "Exact build-tool version regression suite" python3 scripts/test_build_tool_versions.py
run_step "Linux validation environment regression suite" python3 scripts/test_linux_validation_environment.py
run_step "Maintenance HTTP ingress contract" python3 scripts/test_maintenance_ingress_contract.py
run_step "Maintenance WiFi reconnect ownership" python3 scripts/test_wifi_client_recovery.py

section "Host Tools"
if [[ "$(uname -s)" == "Darwin" ]]; then
  run_step "v1replay bench executable build" ./tools/v1replay/scripts/build.sh
  run_step "v1replay Swift and peripheral lifecycle tests" ./scripts/run_macos_replay_tests.sh
  run_step "Native camera and microphone recorder checks" run_camera_recorder_checks
else
  echo -e "${YELLOW}[skip] v1replay bench executable build requires macOS CoreBluetooth${NC}"
  echo -e "${YELLOW}[skip] v1replay Swift package tests require macOS CoreBluetooth${NC}"
  echo -e "${YELLOW}[skip] Native camera and microphone recorder checks require macOS AVFoundation${NC}"
fi

section "Native Tests"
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

section "Hardware Variant Builds"
run_step "Car install dependencies" "$PIO_CMD" pkg install -e esp32-s3-car-install
run_step "Car install firmware clean" "$PIO_CMD" run "${CAR_BUILD_ARGS[@]}" -t clean
run_step "Car install firmware build" "$PIO_CMD" run "${CAR_BUILD_ARGS[@]}"
CAR_BUILD_DIR="$(python3 scripts/build_context.py --pio "$PIO_CMD" --env esp32-s3-car-install --get build_dir)"
run_step "Car install image header" python3 scripts/check_release_image_info.py \
  --pio "$PIO_CMD" --env esp32-s3-car-install --image "$CAR_BUILD_DIR/firmware.bin"

section "Production Build"
SELECTED_VERSION="${V1_CANDIDATE_VERSION:-${V1_RELEASE_VERSION:-}}"
run_step "Production artifact build" env V1_RELEASE_VERSION="$SELECTED_VERSION" \
  ./scripts/build_production_artifacts.sh
run_step "HTTP transfer lifecycle with pinned transport" python3 scripts/test_http_transfer_lifecycle.py

END_TIME=$(date +%s)
ELAPSED=$((END_TIME - START_TIME))
mkdir -p "$ROOT_DIR/.artifacts"
if [[ -n "$QUALIFICATION_SHA" && "$(git rev-parse HEAD)" == "$QUALIFICATION_SHA" ]]; then
  run_step "Tracked source state" python3 scripts/check_tracked_source_state.py
  PRODUCTION_BUILD_DIR="$(python3 scripts/build_context.py --pio "$PIO_CMD" --env "${PIO_ENV:-waveshare-349}" --get build_dir)"
  run_step "Firmware gate receipt" python3 scripts/firmware_gate_receipt.py \
    --source-sha "$QUALIFICATION_SHA" --firmware "$PRODUCTION_BUILD_DIR/firmware.bin" \
    --expected-version "$SELECTED_VERSION"
  printf '%s\n' "$QUALIFICATION_SHA" > "$ROOT_DIR/.artifacts/ci-gate-passed.sha"
else
  echo -e "${YELLOW}[info] checks passed without an exact-commit publication marker${NC}"
fi

echo ""
echo "============================================"
echo -e "${GREEN}All CI checks passed${NC}"
echo "Elapsed: ${ELAPSED}s"
echo "============================================"
