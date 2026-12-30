#!/usr/bin/env python3
"""Require immutable full-SHA refs for external GitHub workflow actions."""

from __future__ import annotations

import re
import sys
from pathlib import Path

import host_tools

ROOT = Path(__file__).resolve().parents[1]
WORKFLOWS_DIR = ROOT / ".github" / "workflows"
PINNED_ACTION_RE = re.compile(r"^[^@\s]+@[0-9a-f]{40}$")


def check_workflow(name: str, text: str, runner: str) -> list[str]:
    errors = []
    for number, line in enumerate(text.splitlines(), 1):
        entry = re.match(r"^\s*(?:-\s*)?uses\s*:(.*)", line)
        if not entry:
            continue
        value = re.sub(r"\s+#.*$", "", entry[1]).strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in {"'", '"'}:
            value = value[1:-1].strip()
        if not value.startswith("./") and not PINNED_ACTION_RE.fullmatch(value):
            errors.append(f"{name}:{number}: external action must use a 40-character lowercase commit SHA: {value}")
    if any(job != runner for job in re.findall(r"runs-on:\s*(\S+)", text)):
        errors.append(f"{name}: jobs must pin {runner}")
    if any(command in text for command in ("bootstrap_linux_validation.sh", "build_production_artifacts.sh",
                                           "package_release_artifacts.py", "ci-test.sh", "test_built_pages.sh",
                                           "actions/setup-node@", "actions/setup-python@", "pio run", "npm run build")):
        errors.append(f"{name}: consume the package qualified locally")
    return errors


def main() -> int:
    paths = sorted((*WORKFLOWS_DIR.glob("*.yml"), *WORKFLOWS_DIR.glob("*.yaml")))
    if not paths:
        sys.exit(f"[workflow-pins] no workflow files found under {WORKFLOWS_DIR}")
    runner = host_tools.load().get("linux_runner")
    errors = []
    for path in paths:
        errors.extend(check_workflow(path.name, path.read_text(encoding="utf-8"), runner))
    if errors:
        sys.exit("\n".join(errors))
    print(f"[workflow-pins] validated actions and runner in {len(paths)} workflows")
    return 0


if __name__ == "__main__":
    sys.exit(main())
