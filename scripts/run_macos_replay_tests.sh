#!/bin/bash
# Run the native replay timing checks from the local and hosted gates.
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

if [[ $# -gt 1 ]]; then
  echo "Usage: scripts/run_macos_replay_tests.sh [swift|lifecycle]" >&2
  exit 2
fi
case "${1:-all}" in
  all) swift_tests; lifecycle_tests ;;
  swift) swift_tests ;;
  lifecycle) lifecycle_tests ;;
  *) echo "Usage: scripts/run_macos_replay_tests.sh [swift|lifecycle]" >&2; exit 2 ;;
esac
