"""Complete a draft or reconstruct Pages from a verified public Release."""

from __future__ import annotations

import hashlib
import json
import re
import sys
from time import sleep
from urllib.error import HTTPError, URLError
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

import package_release_artifacts as package
from github_release import ReleaseError, numeric_id, signature


def expected_inventory(raw):
    expected = json.loads(raw)
    if set(expected) != set(package.RELEASE_ASSETS):
        raise ReleaseError("package expectation differs from the release attachment set")
    for name, item in expected.items():
        if type(item["size"]) is not int or item["size"] <= 0 or not re.fullmatch("[0-9a-f]{64}", item["sha256"]):
            raise ReleaseError(f"invalid package expectation for {name}")
    return expected


def metadata_matches(item, expected):
    digest = item.get("digest")
    return (item["state"] == "uploaded" and item["size"] == expected["size"]
            and (digest is None or digest == "sha256:" + expected["sha256"]))


def verified_assets(api, release_id, expected, directory=None, *, download=True):
    assets = api.assets(release_id, expected)
    missing = sorted(expected.keys() - assets.keys())
    if missing:
        raise ReleaseError("missing Release assets: " + ", ".join(missing))
    snapshot = {}
    for name, wanted in expected.items():
        item = assets[name]
        if not metadata_matches(item, wanted):
            raise ReleaseError(f"{name}: expected {wanted}, observed {item['state']} size {item['size']} "
                               f"digest {item.get('digest')}")
        if download:
            observed = api.content(item, directory / name if directory else None)
            if observed != wanted:
                raise ReleaseError(f"{name}: expected {wanted}, downloaded {observed}")
        snapshot[name] = [item["id"], item["size"], item.get("digest")]
    return hashlib.sha256(json.dumps(snapshot, sort_keys=True).encode()).hexdigest()


def require_public(api, tag, release_id):
    release = api.by_id(release_id, tag)
    if release["draft"]:
        raise ReleaseError(f"{tag} is a draft while recovering its public installer")
    latest = api.check_release(api.get("/latest"), tag)
    if latest["draft"] or numeric_id(latest) != release_id:
        raise ReleaseError(f"{tag} is no longer the latest stable Release")


def complete_release(api, tag, sha, expected, directory, require_current):
    require_current()
    release = api.lookup(tag)
    if (release is None or release["draft"]) and package.package_inventory(directory) != expected:
        raise ReleaseError("local attachment bytes changed after packaging")
    if release is None:
        require_current()
        prefix = f"https://github.com/{api.repository}/releases/download/{tag}"
        body = ("This firmware uses Arduino-ESP32 under LGPL-2.1-or-later.\n"
                f"Download the [license]({prefix}/LGPL-2.1.txt) and "
                f"[corresponding source with rebuild instructions]({prefix}/{package.sources.ARCHIVE_NAME}).")
        created = api.change("POST", "", {"tag_name": tag, "target_commitish": sha, "name": tag,
                                          "draft": True, "generate_release_notes": True, "body": body})
        release = api.confirm_creation(tag, sha, created)

    release_id = numeric_id(release)
    observed_public = not release["draft"]

    def still_draft():
        nonlocal observed_public
        current = api.by_id(release_id, tag)
        if observed_public and current["draft"]:
            raise ReleaseError(f"previously public Release {tag} became draft")
        observed_public = not current["draft"]
        require_current()
        return current["draft"]

    if release["draft"]:
        assets = api.assets(release_id, expected)
        for name, wanted in expected.items():
            item = assets.get(name)
            if item is not None and metadata_matches(item, wanted) and api.content(item) == wanted:
                continue
            if not still_draft():
                break
            if item is not None:
                api.change("DELETE", f"/assets/{numeric_id(item)}")
                if name in api.assets(release_id, expected):
                    raise ReleaseError(f"could not confirm draft asset removal: {name}")
                if not still_draft():
                    break
            acknowledged = api.change("POST", "", upload=(release, directory / name))
            uploaded = api.assets(release_id, expected).get(name)
            if uploaded is None or not metadata_matches(uploaded, wanted):
                raise ReleaseError(f"could not confirm draft asset upload: {name}")
            if acknowledged is not None and numeric_id(acknowledged) != numeric_id(uploaded):
                raise ReleaseError(f"draft asset ID changed after upload: {name}")
        # Resolve a lost publish acknowledgement by reading the same release ID.
        draft_snapshot = verified_assets(api, release_id, expected)
        if still_draft():
            if verified_assets(api, release_id, expected, download=False) != draft_snapshot:
                raise ReleaseError("draft attachments changed before publication")
            if still_draft():
                api.change("PATCH", f"/{release_id}", {"draft": False, "make_latest": "true"})
    require_current()
    require_public(api, tag, release_id)
    snapshot = verified_assets(api, release_id, expected)
    require_current()
    return release_id, snapshot


def recover_pages(api, receipt, directory, require_current):
    tag, release_id, expected = receipt["tag"], receipt["release_id"], receipt["assets"]
    require_current()
    require_public(api, tag, release_id)
    directory.mkdir(parents=True, exist_ok=False)
    if verified_assets(api, release_id, expected, directory) != receipt["snapshot"]:
        raise ReleaseError("public asset IDs or metadata changed since package verification")
    package.manifests.validate_release_images(directory, package.read_partitions(package.manifests.DEFAULT_PARTITIONS))
    pages = package.stage_installer(directory)
    for name in package.INSTALLER_ASSETS:
        if package.sha256_file(pages / name) != expected[name]["sha256"]:
            raise ReleaseError(f"staged installer differs from public attachment: {name}")
    package.run_checked([sys.executable, "scripts/check_web_installer_page.py",
                         "--site-dir", str(pages), "--expected-version", tag])
    require_current()


def confirm_pages(api, receipt, require_current):
    require_public(api, receipt["tag"], receipt["release_id"])
    current = verified_assets(api, receipt["release_id"], receipt["assets"], download=False)
    if current != receipt["snapshot"]:
        raise ReleaseError("public asset IDs or metadata changed before deployment")
    require_current()


def verify_live_installer(api, receipt, site_url, require_current):
    site = urlsplit(site_url)
    if site.scheme != "https" or not site.hostname or site.username or site.query or site.fragment:
        raise ReleaseError("Pages did not return a public HTTPS installer URL")
    require_current()
    require_public(api, receipt["tag"], receipt["release_id"])
    for name in package.INSTALLER_ASSETS:
        url = site_url.rstrip("/") + "/" + name
        for delay in (0, 2, 4, 8, 16, 30):
            if delay:
                sleep(delay)
            try:
                request = Request(url, headers={"Cache-Control": "no-cache"})
                with urlopen(request, timeout=30) as response:
                    if signature(response) == receipt["assets"][name]:
                        break
            except HTTPError as error:
                if error.code not in {404, 429, 500, 502, 503, 504}:
                    raise ReleaseError(f"public installer request for {name} failed with HTTP {error.code}") from error
            except URLError:
                continue
        else:
            raise ReleaseError(f"public installer does not serve the qualified {name}")
    require_current()
