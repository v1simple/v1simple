"""Reuse a tested ancestor only when the inputs to the shipped package match."""

from pathlib import Path
import re
import subprocess
import sys


# Keep unknown paths in the comparison. THIRD_PARTY_NOTICES.md and the
# frequency samples under tools/ are shipped, unlike the project guides.
NON_PRODUCT = (
    "README.md", "CHANGELOG.md", "AGENTS.md", "CODE_OF_CONDUCT.md", "CONTRIBUTING.md",
    "SECURITY.md", "docs", ".github", ".githooks", "test", "scripts/test_*.py",
    "scripts/ci-test.sh", "scripts/release_inputs.py", "scripts/package_release_artifacts.py",
    "scripts/stage_release_source.py", "scripts/build_production_artifacts.sh",
    "scripts/transfer_release.py", "scripts/release_publication.py", "scripts/release_delivery.py",
    "scripts/github_release.py", "scripts/verify_qualified_package.py", "scripts/check_workflow_action_pins.py",
    "scripts/bench_python.sh", "scripts/requirements-bench*.txt", "scripts/behavior_bench.py",
    "scripts/run_android_host_tests.py", "scripts/run_macos_replay_tests.sh", "scripts/cleanup_camera_videos.py",
    "scripts/jbv1_release.py", "scripts/jbv1_release_status.py", "scripts/usb_profiles.py",
    "scripts/run_clean_linux_ci.sh", "scripts/test_built_pages.sh", "scripts/test_preserve_install.mjs",
    "bench.sh", "behavior-bench.sh", "scripts/bench", "tools/android-observer", "tools/v1replay",
)


def same_inputs(root: Path, tested: str, candidate: str) -> bool:
    if not all(isinstance(sha, str) and re.fullmatch("[0-9a-f]{40}", sha) for sha in (tested, candidate)):
        return False
    if tested == candidate:
        return True
    return (subprocess.run(["git", "merge-base", "--is-ancestor", tested, candidate], cwd=root).returncode == 0
            and subprocess.run(["git", "diff", "--quiet", "--no-ext-diff", "--ignore-submodules=none",
                                tested, candidate, "--", ".", *(":(exclude)" + p for p in NON_PRODUCT)],
                               cwd=root).returncode == 0)


if __name__ == "__main__":
    sys.exit(0 if same_inputs(Path.cwd(), *sys.argv[1:]) else 1)
