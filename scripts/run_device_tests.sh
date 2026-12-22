#!/usr/bin/env bash
#
# run_device_tests.sh — Run the device test suite on connected ESP32-S3.
#
# Usage:
#   ./scripts/run_device_tests.sh              # Boot, heap, and event bus
#   ./scripts/run_device_tests.sh --quick      # Boot and heap
#
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

MODE="device"
SUITE_COOLDOWN_SECONDS="${DEVICE_SUITE_COOLDOWN_SECONDS:-5}"
OUT_DIR_OVERRIDE=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --quick)
      MODE="quick"
      ;;
    --cooldown-seconds)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --cooldown-seconds" >&2
        exit 2
      fi
      SUITE_COOLDOWN_SECONDS="$2"
      shift
      ;;
    --out-dir)
      if [[ $# -lt 2 ]]; then
        echo "Missing value for --out-dir" >&2
        exit 2
      fi
      OUT_DIR_OVERRIDE="$2"
      shift
      ;;
    -h|--help)
      echo "Usage: $0 [--quick] [--cooldown-seconds N] [--out-dir PATH]"
      echo ""
      echo "Modes:"
      echo "  (default)  Run boot, heap, and event-bus suites"
      echo "  --quick    Run boot and heap suites"
      echo "Options:"
      echo "  --cooldown-seconds N"
      echo "             Wait N seconds between suites (default: ${DEVICE_SUITE_COOLDOWN_SECONDS:-5})"
      echo "  --out-dir PATH"
      echo "             Write all run artifacts to PATH (must be empty)"
      echo ""
      echo "Environment:"
      echo "  DEVICE_SUITE_COOLDOWN_SECONDS"
      echo "             Default cooldown if --cooldown-seconds is not provided"
      exit 0
      ;;
    *)
      echo "Usage: $0 [--quick] [--cooldown-seconds N] [--out-dir PATH]" >&2
      echo "" >&2
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
  shift
done

if ! [[ "$SUITE_COOLDOWN_SECONDS" =~ ^[0-9]+$ ]]; then
  echo "Invalid cooldown value '$SUITE_COOLDOWN_SECONDS' (expected integer seconds)." >&2
  exit 2
fi

PIO_CMD="${PIO_CMD:-pio}"
if ! command -v "$PIO_CMD" >/dev/null 2>&1; then
  echo "PlatformIO is required but not found in PATH." >&2
  exit 1
fi
source "$ROOT_DIR/scripts/platformio_ca_bundle.sh"
export PIO_CMD SSL_CERT_FILE REQUESTS_CA_BUNDLE

PIO_TEST_VERBOSITY="${PIO_TEST_VERBOSITY:--vvv}"

# If DEVICE_PORT is set, keep using that exact path.
TEST_PORT="${DEVICE_PORT:-}"
PORT_LOCKED=0
if [[ -n "$TEST_PORT" ]]; then
  PORT_LOCKED=1
fi

detect_usb_port() {
  local detected=""

  shopt -s nullglob
  local usb_ports=(
    /dev/cu.usbmodem*
    /dev/tty.usbmodem*
    /dev/ttyACM*
    /dev/ttyUSB*
    /dev/cu.usbserial*
    /dev/cu.SLAB_USBtoUART*
    /dev/tty.SLAB_USBtoUART*
  )
  shopt -u nullglob

  if [[ ${#usb_ports[@]} -gt 0 ]]; then
    detected="${usb_ports[0]}"
  else
    detected="$("$PIO_CMD" device list | awk '/^\/dev\// {print $1}' \
      | grep -E 'usbmodem|ttyACM|ttyUSB|usbserial|SLAB_USBtoUART' \
      | head -n1 || true)"
  fi

  if [[ -n "$detected" ]]; then
    echo "$detected"
    return 0
  fi

  return 1
}

wait_for_port() {
  local port="$1"
  local timeout_s="${2:-20}"
  local elapsed=0

  while (( elapsed < timeout_s )); do
    if [[ -e "$port" ]]; then
      return 0
    fi
    sleep 1
    elapsed=$((elapsed + 1))
  done

  return 1
}

resolve_test_port() {
  if [[ "$PORT_LOCKED" -eq 1 ]]; then
    echo "$TEST_PORT"
    return 0
  fi

  detect_usb_port || return 1
}

ensure_port_unlocked() {
  local port="$1"

  if ! command -v lsof >/dev/null 2>&1; then
    return 0
  fi

  local pids
  pids="$(lsof -t "$port" 2>/dev/null | tr '\n' ' ' | xargs || true)"
  if [[ -n "$pids" ]]; then
    echo "Serial port '$port' is currently in use by another process." >&2
    echo "Close the serial monitor (or kill the process) and retry." >&2
    echo "Port owner(s):" >&2
    # shellcheck disable=SC2086
    ps -o pid=,command= -p $pids >&2 || true
    return 1
  fi

  return 0
}

if [[ -z "$TEST_PORT" ]]; then
  TEST_PORT="$(detect_usb_port || true)"
fi

if [[ -z "$TEST_PORT" ]]; then
  echo "No USB serial device detected for hardware tests." >&2
  echo "Connect the ESP32-S3 in bootloader mode and retry." >&2
  echo "Or set DEVICE_PORT explicitly, for example:" >&2
  echo "  DEVICE_PORT=/dev/cu.usbmodemXXXX ./scripts/run_device_tests.sh --quick" >&2
  exit 1
fi

if [[ "$PORT_LOCKED" -eq 1 ]]; then
  echo "==> Using fixed device port: $TEST_PORT"
else
  echo "==> Auto-detected initial device port: $TEST_PORT"
fi

timestamp="$(date +%Y%m%d_%H%M%S)"
OUT_DIR="$OUT_DIR_OVERRIDE"
if [[ -z "$OUT_DIR" ]]; then
  OUT_DIR="$ROOT_DIR/.artifacts/test_reports/device_$timestamp"
fi
mkdir -p "$OUT_DIR"
# Refuse reuse before truncating evidence or starting PlatformIO. A prior suite
# report must never stand in for a current invocation that failed to produce one.
if [[ -n "$(ls -A "$OUT_DIR")" ]]; then
  echo "Device test output directory must be empty: $OUT_DIR" >&2
  echo "Choose a new directory; existing evidence has been preserved." >&2
  exit 1
fi
MAIN_LOG="$OUT_DIR/device.log"
METRICS_NDJSON="$OUT_DIR/metrics.ndjson"
MANIFEST_JSON="$OUT_DIR/manifest.json"
SUITE_INDEX_TSV="$OUT_DIR/suite_index.tsv"
: > "$MAIN_LOG"
: > "$METRICS_NDJSON"
printf "suite\tstatus\tjson\txml\tlog\tmetric_count\n" > "$SUITE_INDEX_TSV"

GIT_SHA="${DEVICE_GIT_SHA:-$(git rev-parse HEAD 2>/dev/null || echo unknown)}"
GIT_REF="$(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
RUN_ID="device_${timestamp}_${GIT_SHA}"
BOARD_ID="${DEVICE_BOARD_ID:-unknown}"
STRESS_CLASS="core"

# Boot must run first to prove the board is alive before later suites.
CORE_SUITES=(
  test_device_boot
  test_device_heap
)

CONCURRENCY_SUITES=(
  test_device_event_bus
)

SUITES=()
case "$MODE" in
  quick)
    SUITES=("${CORE_SUITES[@]}")
    echo "==> Quick mode: core suites only (safe)"
    ;;
  device)
    SUITES=("${CORE_SUITES[@]}" "${CONCURRENCY_SUITES[@]}")
    echo "==> Device mode: boot, heap, and event bus"
    ;;
esac

echo "==> Planned suite order:"
for suite in "${SUITES[@]}"; do
  echo "    - $suite"
done
echo "==> Inter-suite cooldown: ${SUITE_COOLDOWN_SECONDS}s"

summarize_json() {
  python3 - "$1" "$2" "$3" <<'PY'
import json
import sys

json_path, expected_suite, transport_status = sys.argv[1:]
try:
    with open(json_path, encoding="utf-8") as f:
        report = json.load(f)
    # PlatformIO includes skipped suites outside the selected filter.
    suites = [s for s in report["test_suites"]
              if s["env_name"] == "device" and s["status"] != "SKIPPED"]
    if not suites:
        print(f"Suite '{expected_suite}' produced no executed test evidence.", file=sys.stderr)
        raise ValueError(f"expected suite {expected_suite!r} did not execute any tests")
    if len(suites) != 1 or suites[0]["test_name"] != expected_suite:
        raise ValueError(f"expected only device suite {expected_suite!r}")
    suite = suites[0]
    cases = [case["status"] for case in suite["test_cases"]]
    duration = float(suite["duration"])
except (KeyError, OSError, TypeError, ValueError) as error:
    print(f"  Device Test Summary: FAIL\n  FAILED: {error}")
    sys.exit(1)

# A transport exit can be tolerated only after every case is accounted for.
counts = {
    "testcase_nums": len(cases),
    "failure_nums": cases.count("FAILED"),
    "error_nums": cases.count("ERRORED"),
    "skipped_nums": cases.count("SKIPPED"),
}
passed = (suite["status"] == "PASSED" and "PASSED" in cases
          and all(status in ("PASSED", "SKIPPED") for status in cases)
          and all(type(suite.get(key)) is int and suite[key] == value for key, value in counts.items()))

print(f"\n{'='*60}")
print(f"  Device Test Summary: {transport_status if passed else 'FAIL'}")
print(f"  Suites: 1  Tests: {len(cases)}"
      f"  Failures: {counts['failure_nums']}  Errors: {counts['error_nums']}")
print(f"  Duration: {duration:.3f}s")
print(f"{'='*60}\n")
if not passed:
    print(f"  FAILED: {expected_suite} lacks a complete passing report")
    sys.exit(1)
PY
}

extract_suite_metrics() {
  local suite="$1"
  local suite_log="$2"
  local metric_count

  if ! metric_count="$(python3 "$ROOT_DIR/tools/extract_device_metrics.py" \
      "$suite_log" "$METRICS_NDJSON" \
      --run-id "$RUN_ID" \
      --git-sha "$GIT_SHA" \
      --suite "$suite" 2>>"$MAIN_LOG")"; then
    echo "Failed to extract structured metrics from suite '$suite'." >&2
    return 1
  fi

  echo "${metric_count:-0}"
}

write_manifest() {
  local base_result="$1"
  python3 - "$MANIFEST_JSON" "$SUITE_INDEX_TSV" "$RUN_ID" "$GIT_SHA" "$GIT_REF" "$BOARD_ID" "$STRESS_CLASS" "$base_result" <<'PY'
import csv
import datetime
import json
import sys
from pathlib import Path

manifest_path = Path(sys.argv[1])
index_path = Path(sys.argv[2])
run_id = sys.argv[3]
git_sha = sys.argv[4]
git_ref = sys.argv[5]
board_id = sys.argv[6]
stress_class = sys.argv[7]
base_result = sys.argv[8]

suite_rows = []
tracks = []
with index_path.open("r", encoding="utf-8") as handle:
    reader = csv.DictReader(handle, delimiter="\t")
    for row in reader:
        suite_rows.append(row)
        if row.get("suite"):
            tracks.append(row["suite"])

payload = {
    "schema_version": 1,
    "run_id": run_id,
    "timestamp_utc": datetime.datetime.now(datetime.UTC).replace(microsecond=0).isoformat().replace("+00:00", "Z"),
    "git_sha": git_sha,
    "git_ref": git_ref,
    "run_kind": "device_suite",
    "board_id": board_id,
    "env": "device",
    "lane": "device-tests",
    "suite_or_profile": "device_suite_collection",
    "stress_class": stress_class,
    "result": base_result,
    "base_result": base_result,
    "metrics_file": "metrics.ndjson",
    "tracks": tracks,
    "suite_results": suite_rows,
}

manifest_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
PY
}

run_suite() {
  local suite="$1"
  local index="$2"
  local total="$3"
  local run_port

  # After a previous test, give USB CDC time to stabilize before re-detecting
  if (( index > 1 )) && (( SUITE_COOLDOWN_SECONDS > 0 )); then
    echo "    Waiting ${SUITE_COOLDOWN_SECONDS}s for USB CDC port to stabilize..."
    sleep "$SUITE_COOLDOWN_SECONDS"
  fi

  # USB CDC may return under a different path after reset.
  run_port="$(resolve_test_port || true)"
  if [[ -z "$run_port" ]]; then
    echo "    Port not found, waiting up to 15s for USB CDC re-enumeration..."
    local waited=0
    while (( waited < 15 )); do
      sleep 1
      waited=$((waited + 1))
      run_port="$(detect_usb_port || true)"
      if [[ -n "$run_port" ]]; then
        break
      fi
    done
    if [[ -z "$run_port" ]]; then
      echo "Unable to locate a USB serial device before suite '$suite'." >&2
      echo "Device may need manual reset (BOOT+RESET buttons)." >&2
      return 1
    fi
  fi

  if ! wait_for_port "$run_port" 20; then
    echo "Timed out waiting for port '$run_port' before suite '$suite'." >&2
    return 1
  fi

  if ! ensure_port_unlocked "$run_port"; then
    return 1
  fi

  echo ""
  echo "==> [$index/$total] Running $suite on $run_port"

  local suite_json="$OUT_DIR/${suite}.json"
  local suite_xml="$OUT_DIR/${suite}.xml"
  local suite_log="$OUT_DIR/${suite}.log"
  local suite_status="PASS"
  local metric_count="0"

  # The uploader already resets the ESP32-S3 into the test application.
  # The test monitor's extra DTR/RTS reset can select native USB download mode.
  set +e
  "$PIO_CMD" test -e device -f "$suite" \
    --no-reset --monitor-rts 0 --monitor-dtr 0 \
    --upload-port "$run_port" \
    --test-port "$run_port" \
    --json-output-path "$suite_json" \
    --junit-output-path "$suite_xml" "$PIO_TEST_VERBOSITY" | tee "$suite_log"
  local cmd_status=${PIPESTATUS[0]}
  set -e

  cat "$suite_log" >> "$MAIN_LOG"
  metric_count="$(extract_suite_metrics "$suite" "$suite_log")" || return 1

  if [[ $cmd_status -ne 0 && "${DEVICE_FAIL_CLOSED_TRANSPORT:-0}" == "1" ]]; then
    suite_status="INFRA_ERROR"
  fi
  if ! summarize_json "$suite_json" "$suite" "$suite_status"; then
    suite_status="FAIL"
  fi

  printf "%s\t%s\t%s\t%s\t%s\t%s\n" \
    "$suite" "$suite_status" "$suite_json" "$suite_xml" "$suite_log" "$metric_count" >> "$SUITE_INDEX_TSV" || return 1

  if [[ "$suite_status" == "FAIL" ]]; then
    if [[ $cmd_status -ne 0 ]]; then
      echo "Suite '$suite' failed (exit $cmd_status)." >&2
      echo "Last 40 log lines:" >&2
      tail -n 40 "$suite_log" >&2 || true
      return "$cmd_status"
    fi
    return 1
  fi
  if [[ "$suite_status" == "INFRA_ERROR" ]]; then
    echo "Suite '$suite' had a nonzero transport exit despite passing assertions; fail-closed mode rejects the run." >&2
    return "$cmd_status"
  fi
  if [[ $cmd_status -ne 0 ]]; then
    echo "Warning: Suite '$suite' exited $cmd_status but all assertions passed (infra error)." >&2
  fi
}

failed_suite=""
total_suites="${#SUITES[@]}"
suite_index=1

for suite in "${SUITES[@]}"; do
  if ! run_suite "$suite" "$suite_index" "$total_suites"; then
    failed_suite="$suite"
    break
  fi
  suite_index=$((suite_index + 1))
done

base_result="PASS"
if [[ -n "$failed_suite" ]]; then
  base_result="FAIL"
fi
write_manifest "$base_result"

if [[ -n "$failed_suite" ]]; then
  echo "" >&2
  echo "Device test run stopped at: $failed_suite" >&2
  echo "Raw evidence written to: $OUT_DIR"
  echo "Manifest: $MANIFEST_JSON"
  exit 1
fi

echo ""
echo "All requested device suites passed."
echo "Raw evidence written to: $OUT_DIR"
echo "Manifest: $MANIFEST_JSON"
