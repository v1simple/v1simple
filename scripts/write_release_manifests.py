#!/usr/bin/env python3
"""Write destructive-fresh and app-only preservation manifests for one release."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path

from build_context import Partition, read_partitions
from check_release_firmware_version import require_release_firmware_version


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PARTITIONS = ROOT / "partitions_v1.csv"
FRESH_MANIFEST = "manifest.json"
UPDATE_MANIFEST = "manifest-update.json"
FRESH_IMAGE = "merged-firmware.bin"
UPDATE_IMAGE = "firmware-update.bin"
APP_IMAGE = "firmware.bin"
BOOTLOADER_IMAGE = "bootloader.bin"
PARTITION_TABLE_IMAGE = "partitions.bin"
PARTITION_TABLE_OFFSET = 0x8000


def overlaps(start: int, end: int, partition: Partition) -> bool:
    return start < partition.end and partition.offset < end


def fresh_image_layout(partitions: dict[str, Partition]) -> tuple[tuple[str, Partition], ...]:
    first_partition = min(part.offset for part in partitions.values())
    return (
        (BOOTLOADER_IMAGE, Partition("bootloader", 0, PARTITION_TABLE_OFFSET)),
        (PARTITION_TABLE_IMAGE, Partition("partition table", PARTITION_TABLE_OFFSET,
                                         first_partition - PARTITION_TABLE_OFFSET)),
        (APP_IMAGE, partitions["app"]),
        ("littlefs.bin", partitions["storage"]),
    )


def validate_release_images(release_dir: Path, partitions: dict[str, Partition]) -> bytes:
    layout = fresh_image_layout(partitions)
    for name in (FRESH_IMAGE, UPDATE_IMAGE, *(name for name, _ in layout)):
        path = release_dir / name
        if not path.is_file() or path.stat().st_size == 0:
            raise ValueError(f"release image missing or empty: {path}")

    app = partitions["app"]
    update_path = release_dir / UPDATE_IMAGE
    update_end = app.offset + update_path.stat().st_size
    if update_end > app.end:
        raise ValueError(f"{UPDATE_IMAGE} exceeds app partition: {update_end:#x} > {app.end:#x}")
    for name, partition in partitions.items():
        if name != "app" and overlaps(app.offset, update_end, partition):
            raise ValueError(f"{UPDATE_IMAGE} overlaps {name} partition")
    update = update_path.read_bytes()
    if update != (release_dir / APP_IMAGE).read_bytes():
        raise ValueError(f"{UPDATE_IMAGE} is not the exact production {APP_IMAGE}")

    nvs = partitions["nvs"]
    with (release_dir / FRESH_IMAGE).open("rb") as merged:
        for name, region in sorted(layout, key=lambda component: component[1].offset):
            component = release_dir / name
            size = component.stat().st_size
            if size > region.size or (name == "littlefs.bin" and size != region.size):
                raise ValueError(f"{name} has the wrong size for the {region.name} region")
            if merged.tell() > region.offset or overlaps(region.offset, region.offset + size, nvs):
                raise ValueError(f"{name} overlaps another fresh-image region")
            while merged.tell() < region.offset:
                padding = merged.read(min(region.offset - merged.tell(), 65536))
                if not padding or padding.count(0xFF) != len(padding):
                    raise ValueError(f"{FRESH_IMAGE} needs erased padding before {name}")
            expected = update if name == APP_IMAGE else component.read_bytes()
            if merged.read(size) != expected:
                raise ValueError(f"{FRESH_IMAGE} does not contain {name} at {region.offset:#x}")
        if merged.tell() < nvs.end or merged.read(1):
            raise ValueError(f"{FRESH_IMAGE} does not end with the last qualified component")
    return update


def manifest(version: str, image: str, offset: int) -> dict[str, object]:
    return {
        "name": "V1-Simple",
        "version": version,
        "home_assistant_domain": "",
        "funding_url": "",
        # Prompt before the stock no-Improv erase. Preserving updates bypass this dialog.
        "new_install_prompt_erase": True,
        "new_install_improv_wait_time": 0,
        "builds": [
            {
                "chipFamily": "ESP32-S3",
                "parts": [{"path": image, "offset": offset}],
            }
        ],
    }


def write_manifests(release_dir: Path, version: str, partitions: dict[str, Partition]) -> None:
    update = validate_release_images(release_dir, partitions)
    require_release_firmware_version(release_dir / APP_IMAGE, version)

    documents = {
        FRESH_MANIFEST: manifest(version, FRESH_IMAGE, 0),
        UPDATE_MANIFEST: manifest(version, UPDATE_IMAGE, partitions["app"].offset),
    }
    documents[UPDATE_MANIFEST]["builds"][0]["parts"][0].update(
        {"size": len(update), "sha256": hashlib.sha256(update).hexdigest()}
    )
    for name, document in documents.items():
        (release_dir / name).write_text(
            json.dumps(document, indent=2) + "\n",
            encoding="utf-8",
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release-dir", required=True, type=Path)
    parser.add_argument("--version", required=True)
    parser.add_argument("--partitions", type=Path, default=DEFAULT_PARTITIONS)
    args = parser.parse_args()
    write_manifests(args.release_dir, args.version, read_partitions(args.partitions))
    print(
        f"[release] wrote {UPDATE_MANIFEST} at the parsed app offset and "
        f"{FRESH_MANIFEST} for the complete merged image"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
