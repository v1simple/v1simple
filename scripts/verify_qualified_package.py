"""Validate the local package and reconstruct its installer before changing refs."""
import json
from pathlib import Path
import sys
import tarfile

import check_public_snapshot_privacy as privacy
from release_inputs import same_inputs
import package_release_artifacts as package
from release_delivery import expected_inventory

ROOT = Path(__file__).resolve().parents[1]


def check_privacy(folder: Path, tested: str, tag: str, app: dict) -> None:
    terms = privacy.load_local_terms()

    def check(name, content):
        issues = privacy.scan_path_and_blob(name.encode(), content, terms)
        if issues:
            raise ValueError(f"package privacy check failed: {issues[0].rule}")

    # stage_installer compares all licenses with their checked repository files.
    for name in (*package.RELEASE_IMAGES, *package.INSTALLER_ASSETS, "qualification.json", "firmware-gate.json"):
        if name != package.sources.ARCHIVE_NAME:
            check(name, (folder / name).read_bytes())

    # Scan project sources inside the archive without extracting paths to disk.
    source = None
    with tarfile.open(folder / package.sources.ARCHIVE_NAME, "r|gz") as archive:
        for entry in archive:
            if entry.isfile() and not entry.name.startswith(package.sources.FRAMEWORK_DIR + "/"):
                data = archive.extractfile(entry).read()
                check(entry.name.removeprefix("v1simple/"), data)
                if entry.name == package.sources.RECEIPT_NAME:
                    source = json.loads(data)
    if not source or (source["source_sha"], source["tag"], source["firmware_sha256"]) != (tested, tag, app["sha256"]):
        raise ValueError("corresponding source differs from the qualified firmware")


def verify(folder: Path, sha: str, tag: str, site: Path, root: Path = ROOT) -> dict:
    receipt = json.loads((folder / "qualification.json").read_bytes())
    tested = receipt["source_sha"]
    if receipt["tag"] != tag or not same_inputs(root, tested, sha):
        raise ValueError("candidate package differs from the selected commit or release version")
    expected = expected_inventory(json.dumps(receipt["assets"]))
    if package.package_inventory(folder) != expected:
        raise ValueError("candidate package bytes differ from the qualified attachments")

    app = expected[package.manifests.APP_IMAGE]
    gate = package.validate_receipt(
        json.loads((folder / "firmware-gate.json").read_bytes()),
        source_sha=tested, firmware_sha256=app["sha256"], firmware_size=app["size"],
    )
    if gate["version"] != tag.removeprefix("v"):
        raise ValueError("firmware gate version differs from the selected tag")
    check_privacy(folder, tested, tag, app)
    package.manifests.validate_release_images(
        folder, package.read_partitions(package.manifests.DEFAULT_PARTITIONS)
    )
    package.stage_installer(folder, pages_dir=site)
    for name in package.INSTALLER_ASSETS:
        if package.sha256_file(site / name) != expected[name]["sha256"]:
            raise ValueError(f"Staged asset differs: {name}")
    package.run_checked([sys.executable, "scripts/check_web_installer_page.py",
                         "--site-dir", str(site), "--expected-version", tag])
    print(f"Verified {len(expected)} assets, source {tested}, candidate {sha}, version {tag}, firmware {app['sha256']}")
    return expected
