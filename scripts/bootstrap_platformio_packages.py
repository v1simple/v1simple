#!/usr/bin/env python3
"""Acquire the selected project's packages, retrying transient downloads only."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
MAX_ATTEMPTS = 3
ANSI_ESCAPE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
TRANSIENT_DOWNLOAD = re.compile(
    r"PackageException: Got the unrecognized status code "
    r"'(?:408|413|429|500|502|503|504|618)' when downloaded https?://\S+"
)


def transient_download_failure(output: str) -> bool:
    lines = ANSI_ESCAPE.sub("", output).strip().splitlines()
    return bool(lines and TRANSIENT_DOWNLOAD.fullmatch(lines[-1]))


def prepare_packages(environment: str) -> int:
    command = [sys.executable, "-m", "platformio", "pkg", "install",
               "--environment", environment]
    for attempt in range(1, MAX_ATTEMPTS + 1):
        print(f"[pio-bootstrap] Preparing {environment} packages (attempt {attempt}/{MAX_ATTEMPTS})",
              flush=True)
        try:
            result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, check=False)
        except OSError as error:
            print(f"[pio-bootstrap] Could not start package acquisition: {error}", file=sys.stderr)
            return 1
        print(result.stdout, end="", flush=True)
        if result.returncode == 0:
            return 0
        if attempt == MAX_ATTEMPTS or not transient_download_failure(result.stdout):
            return result.returncode
        print(f"[pio-bootstrap] Transient package download failed; retrying in {attempt}s", flush=True)
        time.sleep(attempt)
    raise AssertionError("package acquisition did not return a result")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--env", default=os.environ.get("PIO_ENV") or "waveshare-349",
                        help="Selected PlatformIO environment (default: PIO_ENV or waveshare-349)")
    return prepare_packages(parser.parse_args(argv).env)


if __name__ == "__main__":
    raise SystemExit(main())
