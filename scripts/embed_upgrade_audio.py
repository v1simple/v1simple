"""Embed the two stock band clips added after the original LittleFS inventory."""
# ruff: noqa: F821 -- PlatformIO injects Import and env.
from pathlib import Path

Import("env")

root = Path(env.subst("$PROJECT_DIR"))
include = Path(env.subst("$BUILD_DIR")) / "include"
output = include / "stock_upgrade_audio.generated.h"
lines = ["#pragma once", "#include <stdint.h>", "namespace stock_upgrade_audio {"]
for band in ("ku", "photo"):
    samples = (root / "tools/freq_audio/mulaw" / f"band_{band}.mul").read_bytes()
    if not samples:
        raise ValueError(f"Stock {band} voice clip is empty")
    lines.append(f"constexpr uint8_t {band}[] = {{")
    for offset in range(0, len(samples), 24):
        lines.append("    " + ", ".join(f"0x{v:02x}" for v in samples[offset:offset + 24]) + ",")
    lines.append("};")
lines.append("}")
content = "\n".join(lines) + "\n"
if not output.exists() or output.read_text() != content:
    include.mkdir(parents=True, exist_ok=True)
    output.write_text(content)
env.AppendUnique(CPPPATH=[str(include)])
