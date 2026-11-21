#!/usr/bin/env bash
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -z "${PROFILE_PYTHON:-}" ]]; then
  PROFILE_PYTHON="$ROOT_DIR/.artifacts/bench-runtime/python/bin/python3"
  if [[ -x "$PROFILE_PYTHON" ]]; then
    unset PYTHONHOME PYTHONPATH
    export PYTHONNOUSERSITE=1
  else
    PROFILE_PYTHON=python3
  fi
fi
exec "$PROFILE_PYTHON" "$ROOT_DIR/scripts/usb_profiles.py" "$@"
