"""Keep Swift capture module caches local to a checkout and toolchain."""
from functools import lru_cache
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess


@lru_cache(maxsize=8)
def _toolchain(executable: str, developer_dir: str, toolchains: str, sdkroot: str) -> tuple[str, ...]:
    version = subprocess.check_output([executable, "--version"], stderr=subprocess.STDOUT, text=True, timeout=15).strip()
    sdk = sdkroot or subprocess.check_output(
        ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True, timeout=15
    ).strip()
    return executable, version, developer_dir, toolchains, str(Path(sdk).resolve())


def recorder_command(executable: str, source: Path, *args: str) -> list[str]:
    source = source.resolve()
    root = source.parents[2]
    toolchain = _toolchain(
        str(Path(executable).resolve()),
        os.environ.get("DEVELOPER_DIR", ""),
        os.environ.get("TOOLCHAINS", ""),
        os.environ.get("SDKROOT", ""),
    )
    digest = sha256(json.dumps((str(root), toolchain)).encode()).hexdigest()[:24]
    override = os.environ.get("BENCH_SWIFT_MODULE_CACHE", "").strip()
    cache_root = Path(override).expanduser().resolve() if override else root / "tools/v1replay/.build/recorder-cache"
    cache = cache_root / source.stem / digest
    cache.mkdir(parents=True, exist_ok=True)
    return [executable, "-module-cache-path", str(cache), str(source), *args]


def compiler_diagnostic(stderr: str) -> str:
    """Keep the leading compiler error ahead of Swift's sometimes long crash trace."""
    first = stderr.strip().splitlines()
    return "\n".join(first[:3])[:1000] if first else "Swift reported no diagnostic"
