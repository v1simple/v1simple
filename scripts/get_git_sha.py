#!/usr/bin/env python3
"""Inject build metadata supplied outside the tracked source tree.

GIT_SHA is applied only to build_metadata.cpp so incremental builds stay
cached. Release may also supply V1_RELEASE_VERSION; that selected semantic
version must reach every translation unit that consumes FIRMWARE_VERSION.
"""
import os
import re
import subprocess
from pathlib import Path

Import("env")  # noqa: F821  — PlatformIO SCons global

STABLE_VERSION = re.compile(r"(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)")
source = Path(env.subst("$PROJECT_DIR")).resolve()
release_version = os.environ.get("V1_RELEASE_VERSION", "")
if release_version and not STABLE_VERSION.fullmatch(release_version):
    print(f"Error: invalid V1_RELEASE_VERSION: {release_version!r}")
    env.Exit(2)


def project_git(*args):
    return subprocess.check_output(["git", "-C", str(source), *args],
                                   text=True, stderr=subprocess.DEVNULL).strip()


version = release_version or "0.0.0-dev"
sha = "unknown"
epoch = env["ENV"].get("SOURCE_DATE_EPOCH")
try:
    # Source archives may have been unpacked under a different Git project.
    if (source / ".git").exists() and Path(project_git("rev-parse", "--show-toplevel")).resolve() == source:
        sha = project_git("rev-parse", "--short=7", "HEAD")
        if epoch is None:
            epoch = project_git("show", "-s", "--format=%ct", "HEAD")
        if not release_version:
            tags = project_git("tag", "--points-at", "HEAD", "--sort=-v:refname").splitlines()
            exact = next((t[1:] for t in tags if t.startswith("v") and STABLE_VERSION.fullmatch(t[1:])), None)
            if exact and not project_git("status", "--porcelain", "--untracked-files=normal"):
                version = exact
except (OSError, subprocess.CalledProcessError):
    pass
# Arduino diagnostics embed __FILE__ in the flashed image. Map both macros
# and debug paths so neither the checkout nor the package root identifies the builder.
if release_version:
    packages = env.subst("$PROJECT_PACKAGES_DIR")
    env.AppendUnique(CCFLAGS=[f"-ffile-prefix-map={source}=.", f"-ffile-prefix-map={packages}=packages"])
if epoch is not None:
    env["ENV"]["SOURCE_DATE_EPOCH"] = epoch
    # GCC expands __DATE__ and __TIME__ in these Arduino core objects.
    # SCons does not include the subprocess environment in their build signatures.
    env.Depends(["$BUILD_DIR/FrameworkArduino/chip-debug-report.cpp.o",
                 "$BUILD_DIR/FrameworkArduino/firmware_msc_fat.c.o"], env.Value(epoch))
env.Append(CPPDEFINES=[("FIRMWARE_VERSION", '\\"' + version + '\\"')])


def inject_git_sha(env, node):
    """SCons per-source callback: add -DGIT_SHA only for build_metadata.cpp."""
    src = str(node.srcnode())
    if os.path.basename(src) == "build_metadata.cpp":
        clone = env.Clone()
        clone.Append(CPPDEFINES=[("GIT_SHA", '\\"' + sha + '\\"')])
        return clone.Object(node)
    return node

env.AddBuildMiddleware(inject_git_sha)
