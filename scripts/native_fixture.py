"""Shared compiler selection and source extraction for native firmware fixtures."""
import os
import shlex
import shutil


def cxx() -> list[str]:
    override = os.environ.get("CXX", "").strip()
    return shlex.split(override) if override else [shutil.which("clang++") or "c++"]


def function(source: str, signature: str) -> str:
    if source.count(signature) != 1:
        raise AssertionError(f"Missing or ambiguous runtime boundary: {signature}")
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise AssertionError(f"Unclosed function: {signature}")


def between(source: str, start: str, end: str) -> str:
    if source.count(start) != 1 or source.count(end) != 1:
        raise AssertionError(f"Owner boundary missing or ambiguous: {start!r}, {end!r}")
    first, last = source.index(start), source.index(end)
    if first >= last:
        raise AssertionError(f"Owner boundaries reversed: {start!r}, {end!r}")
    return source[first:last]
