#!/bin/bash
# Reproduce the GitHub Ubuntu gate from an exact clean local commit.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
# Only base Python is needed to read image/download identities before launch.
IMAGE="$(python3 "$ROOT_DIR/scripts/host_tools.py" get linux_image)"
NODE_VERSION="$(python3 "$ROOT_DIR/scripts/host_tools.py" get node)"
NODE_SHA256="$(python3 "$ROOT_DIR/scripts/host_tools.py" get node_sha256)"
ENGINE=""
RUN_FULL_GATE=true

usage() {
  cat <<'EOF'
Usage: scripts/run_clean_linux_ci.sh [options]

  --engine docker|podman  Select the available container engine.
  --image IMAGE           Override the declared Ubuntu image.
  --preflight-only        Run the focused release preflight without the full gate.
  --help                  Show this message.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --engine)
      ENGINE="${2:-}"
      shift 2
      ;;
    --image)
      IMAGE="${2:-}"
      shift 2
      ;;
    --preflight-only)
      RUN_FULL_GATE=false
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if ! python3 "$ROOT_DIR/scripts/check_tracked_source_state.py" --repo "$ROOT_DIR"; then
  echo "[clean-linux] refusing to run anything other than an exact clean commit." >&2
  exit 1
fi

if [[ -z "$ENGINE" ]]; then
  if command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    ENGINE=docker
  elif command -v podman >/dev/null 2>&1 && podman info >/dev/null 2>&1; then
    ENGINE=podman
  else
    echo "[clean-linux] no running Docker or Podman engine is available." >&2
    exit 1
  fi
fi
if [[ "$ENGINE" != "docker" && "$ENGINE" != "podman" ]]; then
  echo "[clean-linux] --engine must be docker or podman." >&2
  exit 2
fi
if ! "$ENGINE" info >/dev/null 2>&1; then
  echo "[clean-linux] $ENGINE is installed but its engine is unavailable." >&2
  exit 1
fi

SOURCE_SHA="$(git -C "$ROOT_DIR" rev-parse HEAD)"
SOURCE_ORIGIN="$(git -C "$ROOT_DIR" remote get-url origin)"
RUN_STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
mkdir -p "$ROOT_DIR/.artifacts"
OUTPUT_DIR="$(mktemp -d "$ROOT_DIR/.artifacts/clean-linux-${SOURCE_SHA:0:12}-$RUN_STAMP-XXXXXX")"
printf 'source_commit=%s\ncontainer_image=%s\nengine=%s\nfull_gate=%s\n' \
  "$SOURCE_SHA" "$IMAGE" "$ENGINE" "$RUN_FULL_GATE" > "$OUTPUT_DIR/launch.txt"

echo "[clean-linux] source: $SOURCE_SHA"
echo "[clean-linux] image:  $IMAGE"
echo "[clean-linux] output: $OUTPUT_DIR"

start="$SECONDS"
result=0
"$ENGINE" run --rm --platform linux/amd64 --pull=always \
  -e "SOURCE_SHA=$SOURCE_SHA" \
  -e "SOURCE_ORIGIN=$SOURCE_ORIGIN" \
  -e "V1_CLEAN_LINUX_IMAGE=$IMAGE" \
  -e "V1_NODE_VERSION=$NODE_VERSION" \
  -e "V1_NODE_SHA256=$NODE_SHA256" \
  -e "RUN_FULL_GATE=$RUN_FULL_GATE" \
  -v "$ROOT_DIR:/source:ro" \
  -v "$OUTPUT_DIR:/host-artifacts" \
  "$IMAGE" /bin/bash -lc '
    set -euo pipefail
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install --no-install-recommends --yes \
      build-essential ca-certificates curl git python3 python3-pip python3-venv xz-utils
    node_archive="node-v${V1_NODE_VERSION}-linux-x64.tar.xz"
    curl --fail --location --silent --show-error \
      "https://nodejs.org/dist/v${V1_NODE_VERSION}/${node_archive}" \
      --output "/tmp/${node_archive}"
    printf "%s  %s\n" "$V1_NODE_SHA256" "/tmp/${node_archive}" | sha256sum --check --strict
    tar -xJf "/tmp/${node_archive}" -C /usr/local --strip-components=1
    git clone --no-hardlinks /source /work/repo
    test "$(git -C /work/repo rev-parse HEAD)" = "$SOURCE_SHA"
    git -C /work/repo remote set-url origin "$SOURCE_ORIGIN"
    cd /work/repo
    retain_reports() {
      if [[ -d .artifacts/test_reports ]]; then
        cp -R .artifacts/test_reports /host-artifacts/test_reports
      fi
    }
    trap retain_reports EXIT
    export V1_VALIDATION_MANIFEST=/host-artifacts/linux-validation-environment.txt
    export V1_PIO_VENV=/opt/v1-pio-venv
    export V1_SWIFT_ROOT="/opt/swift-$(python3 scripts/host_tools.py get swift)"
    stage() {
      local name="$1" start="$SECONDS" result=0
      shift
      printf "[clean-linux] Running %s:" "$name"
      printf " %q" "$@"
      printf "\n"
      "$@" 2>&1 | tee "/host-artifacts/$name.log" || result=$?
      printf "[clean-linux] %s exit=%s elapsed=%ss\n" "$name" "$result" "$((SECONDS - start))"
      return "$result"
    }
    stage bootstrap ./scripts/bootstrap_linux_validation.sh ci
    export PATH="$V1_SWIFT_ROOT/usr/bin:$V1_PIO_VENV/bin:$PATH"
    if [[ "$RUN_FULL_GATE" == "true" ]]; then
      PLATFORMIO_RUN_JOBS=1 ./scripts/ci-test.sh 2>&1 | tee /host-artifacts/ci-test.log
      ./scripts/test_built_pages.sh 2>&1 | tee /host-artifacts/browser.log
    else
      stage platformio-retry python3 scripts/test_bootstrap_platformio_packages.py
      stage validation-interpreter python3 scripts/test_linux_validation_environment.py
      stage npm-install npm --prefix interface ci
      stage npm-audit npm --prefix interface audit --audit-level=high
      visual_python="$(./scripts/bench_python.sh --visual)"
      stage audio-grader "$visual_python" -m unittest discover -v -s scripts -p "test_behavior_audio_reanalysis.py"
      stage product-event-log python3 scripts/run_native_tests_serial.py --env native-sanitized test_product_event_log
      stage android-host env PYTHONPATH=scripts/bench:scripts "$visual_python" scripts/run_android_host_tests.py
    fi
  ' 2>&1 | tee "$OUTPUT_DIR/run.log" || result=$?

printf '[clean-linux] source=%s exit=%s elapsed=%ss\n' \
  "$SOURCE_SHA" "$result" "$((SECONDS - start))" | tee -a "$OUTPUT_DIR/launch.txt"
exit "$result"
