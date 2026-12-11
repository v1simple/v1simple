#!/usr/bin/env python3
"""Record a successful full CI gate against its exact source and firmware bytes."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import sys

from check_release_firmware_version import BOOT_VERSION_RE, SEMVER_RE
from stage_release_source import clean_source_sha

GATE = "scripts/ci-test.sh"
SCHEMA = 1


def validate_receipt(receipt: object, *, source_sha: str, firmware_sha256: str, firmware_size: int) -> dict:
    if not isinstance(receipt, dict):
        raise ValueError("firmware gate receipt must be an object")
    if (receipt.get("schema") != SCHEMA or receipt.get("gate") != GATE
            or receipt.get("result") != "PASS"):
        raise ValueError("receipt does not establish a successful full firmware gate")
    if not re.fullmatch(r"[0-9a-f]{40}", source_sha) or receipt.get("source_sha") != source_sha:
        raise ValueError("firmware gate source differs from the selected candidate")
    if (not re.fullmatch(r"[0-9a-f]{64}", firmware_sha256)
            or type(firmware_size) is not int or firmware_size <= 0
            or receipt.get("firmware") != {"sha256": firmware_sha256, "size": firmware_size}):
        raise ValueError("firmware gate image differs from the selected candidate")
    if not isinstance(receipt.get("completed_utc"), str):
        raise ValueError("firmware gate completion time is missing")
    completed = datetime.fromisoformat(receipt["completed_utc"])
    if completed.tzinfo is None or completed.utcoffset().total_seconds() != 0:
        raise ValueError("firmware gate completion time must be UTC")
    if not isinstance(receipt.get("version"), str) or not SEMVER_RE.fullmatch(receipt["version"]):
        raise ValueError("firmware gate version is invalid")
    return receipt


def write_receipt(repo: Path, firmware: Path, output: Path, source_sha: str, *, expected_version: str = "") -> dict | None:
    if clean_source_sha(repo) != source_sha:
        raise ValueError("source changed during the firmware gate")
    image = firmware.read_bytes()
    versions = BOOT_VERSION_RE.findall(image)
    if len(versions) != 1:
        raise ValueError("firmware must contain one boot version record")
    version = versions[0].decode("ascii")
    if expected_version:
        if not SEMVER_RE.fullmatch(expected_version) or version != expected_version:
            raise ValueError("firmware boot version differs from the selected stable release version")
    elif version == "0.0.0-dev":
        # The build stamps this marker on ordinary untagged firmware.
        output.unlink(missing_ok=True)
        return None
    receipt = {
        "schema": SCHEMA,
        "gate": GATE,
        "result": "PASS",
        "source_sha": source_sha,
        "firmware": {"sha256": hashlib.sha256(image).hexdigest(), "size": len(image)},
        "version": version,
        "completed_utc": datetime.now(timezone.utc).isoformat(),
    }
    validate_receipt(receipt, source_sha=source_sha,
                     firmware_sha256=receipt["firmware"]["sha256"], firmware_size=len(image))
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_suffix(output.suffix + ".tmp")
    temporary.write_text(json.dumps(receipt, indent=2) + "\n")
    temporary.replace(output)
    return receipt


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--firmware", type=Path, required=True)
    parser.add_argument("--source-sha", required=True)
    parser.add_argument("--expected-version", default="", help="Stable version selected for a release build")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    try:
        receipt = write_receipt(args.repo, args.firmware, args.out or args.repo / ".artifacts/firmware-gate.json",
                                args.source_sha, expected_version=args.expected_version)
    except (OSError, ValueError, UnicodeError) as exc:
        print(f"[firmware-gate] {exc}", file=sys.stderr)
        return 1
    if receipt is None:
        print("[firmware-gate] development image (0.0.0-dev); release receipt skipped")
    else:
        print("[firmware-gate] full CI success is bound to the exact source and firmware image")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
