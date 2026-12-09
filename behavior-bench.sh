#!/usr/bin/env bash
# Prepare host dependencies before opening or changing the DUT.
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
"$ROOT_DIR/scripts/bench_python.sh" >/dev/null
"$ROOT_DIR/scripts/bench_python.sh" --visual >/dev/null
BENCH_PYTHON="$("$ROOT_DIR/scripts/bench_python.sh" --browser)"
unset PYTHONHOME PYTHONPATH
export PYTHONNOUSERSITE=1
if [[ "${1:-}" == "release" ]]; then
    shift
    exec "$BENCH_PYTHON" "$ROOT_DIR/scripts/jbv1_release.py" "$@"
fi
exec "$BENCH_PYTHON" "$ROOT_DIR/scripts/behavior_bench.py" "$@"
