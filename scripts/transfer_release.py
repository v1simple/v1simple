"""Move the qualified package through an unpublished draft, separate from the public release."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile, ZipInfo

from github_release import Releases, ReleaseError, numeric_id
from prepare_release import prepare_release
import package_release_artifacts as package
from verify_qualified_package import verify

FILES = (*package.RELEASE_ASSETS, "qualification.json", "firmware-gate.json")
BUNDLE = "qualified.zip"


def bundle(folder, archive):
    # Fixed ZIP metadata keeps retries identical and excludes local paths and owners.
    with ZipFile(archive, "x") as output:
        for name in FILES:
            output.writestr(ZipInfo(name), (folder / name).read_bytes())


def transfer(api, tag, archive, *, upload):
    name = "qualified-" + tag
    release = api.lookup(name)
    if upload and release is None:
        created = api.change("POST", "", {"tag_name": name, "name": name, "draft": True,
                                          "target_commitish": "main", "body": "Staging only. Do not publish."})
        release = api.confirm_creation(name, "main", created)
    if not release or not release["draft"]:
        raise ReleaseError(f"expected an unpublished {name} draft")
    rid = numeric_id(release)
    item = api.assets(rid, {BUNDLE}).get(BUNDLE)
    if upload and not item:
        api.change("POST", "", upload=(release, archive))
        item = api.assets(rid, {BUNDLE}).get(BUNDLE)
    if not item or item["state"] != "uploaded":
        raise ReleaseError(f"incomplete {name} draft")
    if not upload:
        api.content(item, archive)
    if item.get("digest") != "sha256:" + package.sha256_file(archive):
        raise ReleaseError(f"{name} draft differs from the package. Check the staged file before retrying.")


def unpack(archive, folder):
    with ZipFile(archive) as source:
        if sorted(source.namelist()) != sorted(FILES) or any(item.compress_type for item in source.infolist()):
            raise ReleaseError("unexpected qualified archive contents")
        package.require_empty_directory(folder)
        for name in FILES:
            (folder / name).write_bytes(source.read(name))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("stage", "download"))
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        archive = Path(tmp) / BUNDLE
        if args.operation == "stage":
            package.run_checked(["./scripts/check_local_privacy_setup.py"])
            tag = prepare_release(package.ROOT)["tag"]
            sha = package.sources.clean_source_sha(package.ROOT)
            bundle(args.directory, archive)
            unpack(archive, Path(tmp) / "package")
            verify(Path(tmp) / "package", sha, tag, Path(tmp) / "pages")
            os.environ["GITHUB_REPOSITORY"] = "v1simple/v1simple"
            os.environ["GITHUB_API_URL"] = "https://api.github.com"
            os.environ["GH_TOKEN"] = subprocess.check_output(["gh", "auth", "token", "--hostname", "github.com"],
                                                             text=True).strip()
            transfer(Releases(), tag, archive, upload=True)
            print(f"Staged {tag} for {sha}. No branch or release was published.")
        else:
            transfer(Releases(), os.environ["RELEASE_TAG"], archive, upload=False)
            unpack(archive, args.directory)


if __name__ == "__main__":
    main()
