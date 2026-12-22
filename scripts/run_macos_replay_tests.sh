#!/bin/bash
# Run native replay and recorder checks from the local and hosted gates.
set -euo pipefail
cd -P "$(dirname "$0")/.."

if [[ "$(uname -s)" != Darwin ]]; then
  echo "[macos-replay] Native macOS is required." >&2
  exit 1
fi

if [[ -z "${DEVELOPER_DIR:-}" ]]; then
  qualified_xcode="$(python3 scripts/host_tools.py get macos_developer_dir)"
  if [[ -d "$qualified_xcode" ]]; then
    export DEVELOPER_DIR="$qualified_xcode"
  elif [[ -d /Applications/Xcode.app/Contents/Developer ]]; then
    export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
  fi
fi

run_check() {
  local name="$1" start="$SECONDS" result=0
  shift
  printf '[macos-replay] Running %s\n' "$name"
  "$@" || result=$?
  printf '[macos-replay] %s exit=%s elapsed=%ss\n' "$name" "$result" "$((SECONDS - start))"
  return "$result"
}

swift_tests() {
  local module_cache="$PWD/tools/v1replay/.build/module-cache"
  mkdir -p "$module_cache"
  CLANG_MODULE_CACHE_PATH="$module_cache" SWIFTPM_MODULECACHE_OVERRIDE="$module_cache" \
    run_check swift xcrun swift test --package-path tools/v1replay
}

lifecycle_tests() {
  run_check lifecycle python3 tools/v1replay/Tests/test_peripheral_lifecycle.py
}

recorder_tests() {
  local module_cache="$PWD/tools/v1replay/.build/camera-module-cache"
  local camera="scripts/bench/camera_recorder.swift"
  local audio="scripts/bench/audio_recorder.swift"
  mkdir -p "$module_cache"
  xcrun swiftc -warnings-as-errors -module-cache-path "$module_cache" -typecheck "$camera"
  xcrun swift -module-cache-path "$module_cache" "$camera" --self-test-timing
  xcrun swift -module-cache-path "$module_cache" "$camera" --self-test-writer
  xcrun swift -module-cache-path "$module_cache" "$camera" --self-test-raw-frames
  xcrun swiftc -warnings-as-errors -module-cache-path "$module_cache" -typecheck "$audio"
  xcrun swift -module-cache-path "$module_cache" "$audio" --self-test
}

usage() {
  echo "Usage: scripts/run_macos_replay_tests.sh [all|swift|lifecycle|recorders]" >&2
  exit 2
}

[[ $# -le 1 ]] || usage
case "${1:-all}" in
  all) swift_tests; lifecycle_tests ;;
  swift) swift_tests ;;
  lifecycle) lifecycle_tests ;;
  recorders) recorder_tests ;;
  *) usage ;;
esac
