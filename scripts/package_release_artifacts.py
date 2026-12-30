#!/usr/bin/env python3
"""Build the validated release bundle from production build outputs."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from build_context import FlashPolicy, Partition, read_partitions, resolve
from check_release_firmware_version import require_release_firmware_version
from firmware_gate_receipt import validate_receipt
import stage_release_licenses as licenses
import stage_release_source as sources
import write_release_manifests as manifests
from prepare_release import write_outputs
from verify_esp32s3_framework import sha256_file


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_RELEASE_DIR = ROOT / "release"
RELEASE_IMAGES = (manifests.APP_IMAGE, *sources.FRESH_INSTALL_INPUTS)
INSTALLER_ASSETS = (
    manifests.FRESH_MANIFEST, manifests.UPDATE_MANIFEST, manifests.FRESH_IMAGE,
    manifests.UPDATE_IMAGE, sources.ARCHIVE_NAME,
)
RELEASE_ASSETS = tuple(sorted((
    *RELEASE_IMAGES, *INSTALLER_ASSETS, *licenses.ROOT_FILES,
    *(Path(relative).name for relative in licenses.LICENSE_FILES),
)))


def run_checked(command: list[str]) -> None:
    completed = subprocess.run(command, cwd=ROOT, check=False)
    if completed.returncode != 0:
        raise RuntimeError(
            f"release command failed with exit {completed.returncode}: {command[0]}"
        )


def require_empty_directory(path: Path) -> None:
    if path.exists() and any(path.iterdir()):
        raise ValueError(f"release output directory is not empty: {path}")
    path.mkdir(parents=True, exist_ok=True)


def package_inventory(directory: Path) -> dict:
    return {name: {"size": (directory / name).stat().st_size, "sha256": sha256_file(directory / name)}
            for name in RELEASE_ASSETS}


def copy_build_outputs(build_dir: Path, release_dir: Path) -> None:
    for name in RELEASE_IMAGES:
        source = build_dir / name
        if not source.is_file() or source.stat().st_size == 0:
            raise ValueError(f"production build output is missing or empty: {source}")
        shutil.copyfile(source, release_dir / name)
    shutil.copyfile(
        release_dir / manifests.APP_IMAGE,
        release_dir / manifests.UPDATE_IMAGE,
    )


def merge_fresh_image(
    release_dir: Path,
    *,
    flash: FlashPolicy,
    partitions: dict[str, Partition],
) -> None:
    esptool = shutil.which("esptool")
    if esptool is None:
        raise ValueError("esptool is not available on PATH")
    command = [
        esptool,
        "--chip",
        "esp32s3",
        "merge-bin",
        "-o",
        str(release_dir / manifests.FRESH_IMAGE),
        "--flash-mode",
        flash.mode,
        "--flash-freq",
        flash.frequency,
        "--flash-size",
        flash.size,
    ]
    for name, region in manifests.fresh_image_layout(partitions):
        command.extend((hex(region.offset), str(release_dir / name)))
    run_checked(command)


def stage_installer(release_dir: Path, *, pages_dir: Path | None = None) -> Path:
    if pages_dir is None:
        pages_dir = release_dir / "pages"
    pages_dir.mkdir()

    template = (ROOT / "web-installer" / "index.html").read_text(encoding="utf-8")
    source_logo = "../interface/static/branding/v1simple-logo-transparent.png"
    source_guide = "../interface/static/first-use.html"
    if template.count(source_logo) != 1:
        raise ValueError("installer template must contain exactly one source logo path")
    if template.count(source_guide) != 1:
        raise ValueError("installer template must contain exactly one first-use guide link")
    (pages_dir / "index.html").write_text(
        template.replace(source_logo, "v1simple-logo-transparent.png").replace(source_guide, "first-use.html"),
        encoding="utf-8",
    )
    shutil.copyfile(ROOT / "interface" / "static" / "first-use.html", pages_dir / "first-use.html")
    shutil.copyfile(
        ROOT / "web-installer" / "preserve-install.mjs",
        pages_dir / "preserve-install.mjs",
    )
    shutil.copyfile(
        ROOT / "interface" / "static" / "branding" / "v1simple-logo-transparent.png",
        pages_dir / "v1simple-logo-transparent.png",
    )
    for name in INSTALLER_ASSETS:
        shutil.copyfile(release_dir / name, pages_dir / name)
    for relative in (*licenses.ROOT_FILES, *licenses.LICENSE_FILES):
        destination = pages_dir / relative
        destination.parent.mkdir(exist_ok=True)
        shutil.copyfile(release_dir / destination.name, destination)
    errors = licenses.staged_errors(ROOT, release_dir, pages_dir)
    if errors:
        raise ValueError("\n".join(errors))
    return pages_dir


def package_release(
    *,
    build_dir: Path,
    release_dir: Path,
    version: str,
    environment: str,
    partitions_path: Path,
    flash: FlashPolicy,
    arduino_source_dir: Path,
) -> str:
    require_empty_directory(release_dir)
    copy_build_outputs(build_dir, release_dir)
    require_release_firmware_version(release_dir / manifests.APP_IMAGE, version)
    run_checked(
        [
            sys.executable,
            "scripts/generate_web_bundle.py",
            "verify-firmware",
            str(release_dir / manifests.APP_IMAGE),
        ]
    )
    partitions = read_partitions(partitions_path)
    tested = sources.stage_source(ROOT, build_dir, arduino_source_dir, release_dir, version, partitions)
    merge_fresh_image(
        release_dir,
        flash=flash,
        partitions=partitions,
    )
    run_checked(
        [
            sys.executable,
            "scripts/check_release_image_info.py",
            "--image",
            str(release_dir / manifests.FRESH_IMAGE),
            "--env",
            environment,
            "--flash-mode", flash.mode,
            "--flash-freq", flash.frequency,
            "--flash-size", flash.size,
        ]
    )
    manifests.write_manifests(release_dir, version, partitions)
    for relative in (*licenses.ROOT_FILES, *licenses.LICENSE_FILES):
        shutil.copyfile(ROOT / relative, release_dir / Path(relative).name)
    pages_dir = stage_installer(release_dir)
    run_checked(
        [
            sys.executable,
            "scripts/check_web_installer_page.py",
            "--site-dir",
            str(pages_dir),
            "--expected-version",
            version,
        ]
    )
    return tested


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--github-output", type=Path, help="Emit the validated standard attachment hashes")
    parser.add_argument("--qualification", action="store_true", help="Record the qualified commit and attachment hashes")
    parser.add_argument("--firmware-gate", type=Path, help="Include matching full CI evidence in the qualified artifact")
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--release-dir", type=Path, default=DEFAULT_RELEASE_DIR)
    parser.add_argument("--env", default=os.environ.get("PIO_ENV", "waveshare-349"))
    parser.add_argument("--partitions", type=Path)
    parser.add_argument("--arduino-source-dir", type=Path)
    parser.add_argument("--pio", default=os.environ.get("PIO_CMD", "pio"))
    parser.add_argument("--flash-mode")
    parser.add_argument("--flash-freq")
    parser.add_argument("--flash-size")
    args = parser.parse_args()

    try:
        if args.firmware_gate and not args.qualification:
            raise ValueError("--firmware-gate requires --qualification")
        if (args.github_output or args.qualification) and (args.env != "waveshare-349" or args.build_dir is not None):
            raise ValueError("public installer requires the standard production build directory")
        explicit = (args.flash_mode, args.flash_freq, args.flash_size)
        if any(explicit) and not all(explicit):
            raise ValueError("standalone packaging needs all three explicit flash policy fields")
        context = None if all(explicit) and args.build_dir and args.partitions else resolve(ROOT, args.env, args.pio)
        if context is None and args.arduino_source_dir is None:
            raise ValueError("standalone packaging requires --arduino-source-dir from the production build")
        flash = FlashPolicy(*explicit) if all(explicit) else context.flash
        tested = package_release(
            build_dir=(args.build_dir or Path(context.build_dir)).resolve(),
            release_dir=args.release_dir.resolve(),
            version=args.version,
            environment=args.env,
            partitions_path=(args.partitions or Path(context.partitions)).resolve(),
            flash=flash,
            arduino_source_dir=(args.arduino_source_dir or Path(context.arduino_dir)).resolve(),
        )
        if args.qualification:
            receipt = {"source_sha": tested, "tag": args.version,
                       "assets": package_inventory(args.release_dir)}
            if args.firmware_gate:
                raw_gate = args.firmware_gate.read_bytes()
                app = receipt["assets"][manifests.APP_IMAGE]
                gate = validate_receipt(json.loads(raw_gate), source_sha=receipt["source_sha"],
                                        firmware_sha256=app["sha256"], firmware_size=app["size"])
                if gate["version"] != args.version.removeprefix("v"):
                    raise ValueError("firmware gate version differs from the qualified package")
                (args.release_dir / "firmware-gate.json").write_bytes(raw_gate)
            (args.release_dir / "qualification.json").write_text(json.dumps(receipt) + "\n", encoding="utf-8")
        if args.github_output:
            write_outputs(args.github_output, {"expected": json.dumps(package_inventory(args.release_dir))})
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"[release-package] {exc}", file=sys.stderr)
        return 1

    print(f"[release-package] validated release and installer bundles for {args.version}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
