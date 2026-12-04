#!/usr/bin/env python3
"""Run the offline Android adapter policy fixtures with the bench Python and a host JDK."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest


MODULES = (
    "test_android_checked_context",
    "test_android_row_click",
    "test_android_row_schema",
    "test_android_show_on_screen",
    "test_android_show_on_screen_native",
)


def check_jdk() -> None:
    java_home = os.environ.get("JAVA_HOME")
    for name in ("javac", "java"):
        tool = str(Path(java_home) / "bin" / name) if java_home else shutil.which(name)
        if not tool:
            raise SystemExit(f"[android-host] {name} is missing; set JAVA_HOME to a working JDK.")
        try:
            subprocess.run([tool, "-version"], check=True, timeout=10)
        except (OSError, subprocess.SubprocessError) as error:
            raise SystemExit(
                f"[android-host] {tool} failed ({error}); set JAVA_HOME to a working JDK."
            ) from error


def main() -> int:
    check_jdk()
    loader = unittest.TestLoader()
    suite = unittest.TestSuite()
    for module in MODULES:
        tests = loader.loadTestsFromName(module)
        if loader.errors:
            raise SystemExit("\n".join(loader.errors))
        count = tests.countTestCases()
        if count == 0:
            raise SystemExit(f"[android-host] {module} discovered zero cases.")
        print(f"[android-host] {module}: {count} cases", flush=True)
        suite.addTests(tests)

    expected = suite.countTestCases()
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if result.skipped or result.testsRun != expected:
        print(f"[android-host] Expected all {expected} cases to run without skips.", file=sys.stderr)
        return 1
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
