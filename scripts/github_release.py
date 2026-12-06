"""GitHub Release operations scoped to an existing repository and numeric IDs."""

from __future__ import annotations

import hashlib
import json
import os
from contextlib import nullcontext
from http.client import HTTPException
from time import sleep
from urllib.error import HTTPError
from urllib.parse import quote, urlsplit
from urllib.request import Request, urlopen


class ReleaseError(RuntimeError):
    pass


def signature(stream, destination=None):
    digest = hashlib.sha256()
    size = 0
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        size += len(block)
        digest.update(block)
        if destination is not None:
            destination.write(block)
    return {"size": size, "sha256": digest.hexdigest()}


def numeric_id(record):
    value = record["id"]
    if type(value) is not int or value < 1:
        raise ReleaseError("missing valid GitHub resource ID")
    return value


class Releases:
    def __init__(self):
        self.repository = os.environ["GITHUB_REPOSITORY"]
        self.token = os.environ.get("GH_TOKEN") or os.environ["GITHUB_TOKEN"]
        self.api = os.environ.get("GITHUB_API_URL", "https://api.github.com").rstrip("/")
        self.base = f"{self.api}/repos/{self.repository}/releases"

    def request(self, url, *, method="GET", data=None, headers=None):
        request = Request(url, method=method, data=data, headers=headers or {})
        # Asset downloads redirect to a signed delivery URL.
        request.add_unredirected_header("Authorization", f"Bearer {self.token}")
        return urlopen(request, timeout=90)

    def get(self, endpoint, *, missing_ok=False):
        try:
            with self.request(self.base + endpoint) as response:
                return json.load(response)
        except HTTPError as error:
            if missing_ok and error.code == 404:
                return None
            raise ReleaseError(f"Release lookup {endpoint} failed with HTTP {error.code}") from error

    def listing(self, endpoint):
        page = 1
        while True:
            try:
                response = self.request(f"{self.base}{endpoint}?per_page=100&page={page}")
            except OSError as error:
                raise ReleaseError(f"could not list releases{endpoint} page {page}: {error}") from error
            with response:
                items = json.load(response)
                if not isinstance(items, list):
                    raise ReleaseError(f"invalid list response for releases{endpoint}")
                yield from items
                if 'rel="next"' not in response.headers.get("Link", ""):
                    return
            page += 1

    def lookup(self, tag):
        release = self.get(f"/tags/{tag}", missing_ok=True)
        if release is None:
            matches = [row for row in self.listing("") if row["tag_name"] == tag]
            if len(matches) > 1:
                raise ReleaseError(f"ambiguous Releases for {tag}")
            release = matches[0] if matches else None
        if release is not None:
            self.check_release(release, tag)
        return release

    @staticmethod
    def check_release(release, tag):
        numeric_id(release)
        if release["tag_name"] != tag or type(release["draft"]) is not bool or release["prerelease"] is not False:
            raise ReleaseError(f"unexpected Release tag or status for {tag}")
        return release

    def by_id(self, release_id, tag, *, missing_ok=False):
        release = self.get(f"/{release_id}", missing_ok=missing_ok)
        if release is None:
            return None
        self.check_release(release, tag)
        if numeric_id(release) != release_id:
            raise ReleaseError(f"Release ID changed for {tag}")
        return release

    def confirm_creation(self, tag, sha, acknowledgement):
        release_id = None if acknowledgement is None else numeric_id(self.check_release(acknowledgement, tag))
        for delay in (0, 1, 2, 4, 8, 16, 30):
            if delay:
                sleep(delay)
            if release_id is None:
                release = self.lookup(tag)
            else:
                release = self.by_id(release_id, tag, missing_ok=True)
            if release is not None:
                if release.get("target_commitish") != sha:
                    raise ReleaseError(f"new Release {tag} targets a different commit")
                return release
        raise ReleaseError(f"could not confirm creation of the {tag} draft")

    def assets(self, release_id, expected):
        result = {}
        ids = set()
        for item in self.listing(f"/{release_id}/assets"):
            name = item["name"]
            identity = numeric_id(item)
            if name not in expected or name in result or identity in ids:
                raise ReleaseError(f"unexpected or duplicate release asset {name} (ID {identity})")
            ids.add(identity)
            result[name] = item
        return result

    def change(self, method, endpoint, body=None, *, upload=None):
        """An uncertain write must be reconciled by a GET before proceeding."""
        url = self.base + endpoint
        headers = {"Content-Type": "application/json"}
        data = None if body is None else json.dumps(body).encode()
        context = nullcontext(data)
        if upload is not None:
            release, path = upload
            url = release["upload_url"].split("{", 1)[0]
            target = urlsplit(url)
            expected_path = f"{urlsplit(self.base).path}/{numeric_id(release)}/assets"
            allowed = {urlsplit(self.api).netloc}
            if self.api == "https://api.github.com":
                allowed.add("uploads.github.com")
            if (target.scheme != urlsplit(self.api).scheme or target.netloc not in allowed
                    or target.path != expected_path or target.query or target.fragment):
                raise ReleaseError("unexpected GitHub upload URL")
            url += "?name=" + quote(path.name)
            types = {".gz": "application/gzip", ".json": "application/json",
                     ".md": "text/markdown", ".txt": "text/plain"}
            headers = {"Content-Type": types.get(path.suffix, "application/octet-stream"),
                       "Content-Length": str(path.stat().st_size)}
            context = path.open("rb")
        with context as payload:
            try:
                with self.request(url, method=method, data=payload, headers=headers) as response:
                    return None if response.status == 204 else json.load(response)
            except (OSError, HTTPException) as error:
                print(f"Rechecking {method} result after {type(error).__name__}: {error}")

    def content(self, asset, destination=None):
        try:
            with self.request(f"{self.base}/assets/{numeric_id(asset)}",
                              headers={"Accept": "application/octet-stream"}) as response:
                context = destination.open("xb") if destination is not None else nullcontext()
                with context as output:
                    return signature(response, output)
        except (OSError, HTTPException) as error:
            raise ReleaseError(f"could not read {asset['name']}: {error}") from error
