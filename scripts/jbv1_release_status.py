"""Check that the newest JBV1 commit status covers the app in the downloaded CI package."""
import argparse
import json
from pathlib import Path
import re
import subprocess

from package_release_artifacts import package_inventory
from release_delivery import expected_inventory
from write_release_manifests import APP_IMAGE, UPDATE_IMAGE

APP_BUILD = ("2026.11.30", "2026113000")
STATUS_CONTEXT = "bench/jbv1"


def status_description(app_digest):
    if not re.fullmatch("[0-9a-f]{64}", app_digest):
        raise ValueError("Missing release application SHA-256")
    return f"JBV1 {APP_BUILD[0]} app sha256 {app_digest}"


def require_status(pages, actor_id, app_digest):
    if type(actor_id) is not int or actor_id < 1:
        raise ValueError("A trusted bench status publisher ID is required")
    for page in pages:
        for entry in page:
            if entry["context"] == STATUS_CONTEXT:
                if (entry["state"] != "success" or entry["creator"]["id"] != actor_id
                        or entry["description"] != status_description(app_digest)):
                    raise ValueError("Latest JBV1 bench status does not qualify this standard application")
                return
    raise ValueError("Missing JBV1 bench commit status")


def verify(directory, repository, source_sha, actor_id):
    if not re.fullmatch(r"[\w.-]+/[\w.-]+", repository, flags=re.ASCII) or not re.fullmatch("[a-f0-9]{40}", source_sha):
        raise ValueError("Expected a repository and full release commit SHA")
    receipt = json.loads((directory / "qualification.json").read_bytes())
    assets = expected_inventory(json.dumps(receipt["assets"]))
    if (receipt["source_sha"] != source_sha or package_inventory(directory) != assets
            or assets[APP_IMAGE] != assets[UPDATE_IMAGE]):
        raise ValueError("Release checkout and package must match the CI qualification")
    raw = subprocess.check_output(["gh", "api", "--hostname", "github.com", "--paginate", "--slurp",
                                   f"repos/{repository}/commits/{source_sha}/statuses?per_page=100"], timeout=60)
    require_status(json.loads(raw), actor_id, assets[APP_IMAGE]["sha256"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--source-sha", required=True)
    parser.add_argument("--actor-id", type=int, required=True)
    args = parser.parse_args()
    verify(args.package, args.repository, args.source_sha, args.actor_id)
