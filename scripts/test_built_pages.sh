#!/usr/bin/env bash
# Run against the frontend produced by the Linux build.
set -euo pipefail
cd "$(dirname "$0")/.."

browser_python="$(./scripts/bench_python.sh --browser)"
"$browser_python" -m playwright install --with-deps --only-shell chromium
PYTHONPATH=scripts BEHAVIOR_BROWSER_LIVE_TESTS=1 BEHAVIOR_BROWSER_CHANNEL= \
  "$browser_python" -m unittest -v \
  test_behavior_browser.BuiltPageBrowserTests test_behavior_profiles.BuiltProfilesBrowserTests
