#!/usr/bin/env python3
"""Exercise release CLI operations against disposable Git refs and a recording GitHub API."""

import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from urllib.parse import parse_qs, urlsplit

import package_release_artifacts as package
import github_release
import release_delivery
import transfer_release
import test_release_artifacts as fixtures
import release_publication as publication
from test_prepare_release import TempReleaseRepo
from types import SimpleNamespace


TAG = "v2.0.3"
BASE = "/repos/example/firmware/releases"
SCRIPTS = Path(__file__).resolve().parent


class ReleaseFixture(ThreadingHTTPServer):
    def __init__(self, tag=TAG):
        super().__init__(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server_port}"
        self.tag = tag
        self.release = None
        self.assets = {}
        self.writes = []
        self.upload_types = {}
        self.lose_response = set()
        self.hidden_draft_reads = 0
        self.hidden_draft_listings = 0
        self.fail_upload = None
        self.bad_body = None
        self.on_download = None
        self.next_id = 100
        self.thread = Thread(target=self.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.shutdown()
        self.server_close()
        self.thread.join()

    def seed(self, draft):
        self.release = dict(tag_name=self.tag, id=42, draft=draft, prerelease=False,
                            upload_url=self.url + BASE + "/42/assets{?name,label}")

    def put(self, name, data):
        self.next_id += 1
        item = dict(id=self.next_id, name=name, state="uploaded", size=len(data),
                    digest="sha256:" + hashlib.sha256(data).hexdigest())
        self.assets[name] = (item, data)
        return item

    def route(self, method, path, query, body):
        listing = [entry[0] for entry in self.assets.values()]
        if method == "GET":
            if path in ("/tags/" + self.tag, "/latest"):
                if self.release and not self.release["draft"]:
                    return 200, self.release
                return 404, {}
            if path == "":
                if self.release and self.release["draft"] and self.hidden_draft_listings:
                    self.hidden_draft_listings -= 1
                    return 200, []
                return 200, [self.release] if self.release else []
            if path == "/42":
                if self.release and self.release["draft"] and self.hidden_draft_reads:
                    self.hidden_draft_reads -= 1
                    return 404, {}
                return 200, self.release
            if path == "/42/assets":
                # Force pagination even for small packages.
                return 200, listing[:4] if query["page"] == ["1"] else listing[4:]
            if path.startswith("/assets/"):
                for item, data in self.assets.values():
                    if path == f"/assets/{item['id']}":
                        if self.on_download:
                            callback, self.on_download = self.on_download, None
                            callback()
                        return 200, data if item["name"] != self.bad_body else bytes([data[0] ^ 1]) + data[1:]
        self.writes.append((method, path, query.get("name", [""])[0]))
        if (method, path) == ("POST", ""):
            if self.release:
                return 422, {}
            self.seed(True)
            self.release.update(json.loads(body))
            return 201, self.release
        if self.release and self.release["draft"]:
            if method == "POST" and path == "/42/assets":
                name = query["name"][0]
                if name in self.assets or name == self.fail_upload:
                    return 422, {}
                return 201, self.put(name, body)
            if (method, path) == ("PATCH", "/42"):
                self.release.update(json.loads(body))
                return 200, self.release
            if method == "DELETE":
                for name, (item, _) in list(self.assets.items()):
                    if path == f"/assets/{item['id']}":
                        del self.assets[name]
                        return 204, None
        return 400, {}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def handle_request(self):
        uri = urlsplit(self.path)
        assert uri.path.startswith(BASE)
        path = uri.path[len(BASE):]
        query = parse_qs(uri.query)
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if self.command == "POST" and path == "/42/assets":
            self.server.upload_types[query["name"][0]] = self.headers.get("Content-Type")
        status, result = self.server.route(self.command, path, query, body)
        if self.command in self.server.lose_response and status in (200, 201, 204):
            self.server.lose_response.remove(self.command)
            self.close_connection = True
            return
        data = result if isinstance(result, bytes) else json.dumps(result).encode() if result is not None else b""
        self.send_response(status)
        if path == "/42/assets" and query.get("page") == ["1"] and len(self.server.assets) > 4:
            self.send_header("Link", f'<{self.server.url}{BASE}/42/assets?per_page=100&page=2>; rel="next"')
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_GET = do_POST = do_PATCH = do_DELETE = handle_request


class DeliveryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        base = Path(cls.temp.name)
        fixture = fixtures.ReleaseArtifactTests()
        cls.package = fixture.make_build(base)
        shutil.copyfile(cls.package / "firmware.bin", cls.package / "firmware-update.bin")
        fixture.write_merged_image(cls.package)
        package.manifests.write_manifests(cls.package, TAG, package.read_partitions(package.manifests.DEFAULT_PARTITIONS))
        for relative in (*package.licenses.ROOT_FILES, *package.licenses.LICENSE_FILES):
            shutil.copyfile(package.ROOT / relative, cls.package / Path(relative).name)
        (cls.package / package.sources.ARCHIVE_NAME).write_bytes(b"fixture source")
        cls.expected = package.package_inventory(cls.package)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def setUp(self):
        self.repo = TempReleaseRepo()
        self.addCleanup(self.repo.close)
        self.api = ReleaseFixture()
        self.addCleanup(self.api.close)
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.sha = self.repo.commit_all("baseline")
        self.remote = str(self.work / "remote.git")
        self.repo.git("init", "-q", "--bare", self.remote)
        self.repo.git("remote", "add", "origin", self.remote)
        self.repo.git("push", "-q", "origin", "main")
        self.env = {**os.environ, "GITHUB_REPOSITORY": "example/firmware", "GH_TOKEN": "fixture",
                    "GITHUB_API_URL": self.api.url, "EXPECTED_ASSETS": json.dumps(self.expected),
                    "BASE_SHA": self.sha, "RELEASE_SHA": self.sha, "RELEASE_RUN_ID": "12345", "RELEASE_TAG": TAG,
                    "GIT_ALLOW_PROTOCOL": "file", "GITHUB_OUTPUT": str(self.work / "output")}

    def cli(self, *args, success=True):
        output = Path(self.env["GITHUB_OUTPUT"])
        output.unlink(missing_ok=True)
        result = subprocess.run([sys.executable, "-B", str(SCRIPTS / "release_publication.py"),
                                 "--root", str(self.repo.root), *args], env=self.env, capture_output=True, text=True)
        if not success:
            self.assertNotEqual(result.returncode, 0)
            return result.stderr
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        values = dict(line.split("=", 1) for line in output.read_text().splitlines()) if output.exists() else {}
        if "tag_object" in values:
            self.env["RESERVED_OBJECT"] = values["tag_object"]
        return values

    def reserve(self, resume=""):
        args = SimpleNamespace(root=self.repo.root, remote="origin", release_sha=self.sha,
                               base_sha=self.sha, release_tag=TAG, release_run_id="12345")
        self.env["RESERVED_OBJECT"] = publication.reserve_tag(args, resume)
        return self.env["RESERVED_OBJECT"]

    def test_dirty_or_changed_checkout_cannot_reserve(self):
        self.repo.write_version("3.0.0")
        with self.assertRaises(publication.PublicationError):
            self.reserve()
        self.repo.commit_all("different commit")
        with self.assertRaises(publication.PublicationError):
            self.reserve()
        self.assertEqual(self.repo.git("ls-remote", "--tags", "origin"), "")

    def test_foreign_or_replaced_reservation_cannot_be_reused(self):
        original = self.reserve()
        self.assertEqual(self.reserve(original), original)
        self.assertEqual(self.repo.git("rev-parse", TAG + "^{}"), self.sha)
        for owner in ("12345", "99999"):
            self.repo.git("tag", "-fa", TAG, "-m", "Replacement", "-m", f"Release-Run-ID: {owner}")
            self.repo.git("push", "-q", "--force", "origin", "refs/tags/" + TAG)
            before = self.repo.git("ls-remote", "origin")
            with self.assertRaisesRegex(publication.PublicationError, "reservation"):
                self.reserve(original if owner == "12345" else "")
            self.assertEqual(self.repo.git("ls-remote", "origin"), before)

    def test_same_run_tag_swapped_during_push_is_rejected(self):
        push = publication.push

        def swap(*args):
            push(*args)
            self.repo.git("tag", "-fa", TAG, "-m", "Replacement", "-m", "Release-Run-ID: 12345")
            self.repo.git("push", "-q", "--force", "origin", "refs/tags/" + TAG)

        with patch.object(publication, "push", side_effect=swap), self.assertRaises(publication.PublicationError):
            self.reserve()

    def test_conflicting_target_and_newer_tag_block_publication(self):
        for tag in (TAG, "v3.0.0"):
            self.repo.git("tag", "-a", tag, "HEAD", "-m", "Release-Run-ID: 12345")
            self.repo.git("push", "-q", "origin", tag)
            self.sha = self.repo.add_change(tag)
            self.repo.git("push", "-q", "origin", "main")
            with self.assertRaises(publication.PublicationError if tag == TAG else publication.Superseded):
                self.reserve()
            self.repo.git("push", "-q", "origin", ":refs/tags/" + tag)
            self.repo.git("tag", "-d", tag)

    def test_main_advances_during_reservation(self):
        advanced = self.repo.add_change()
        self.repo.git("push", "-q", "origin", "main")
        self.repo.git("checkout", "-q", "--detach", self.sha)
        with self.assertRaises(publication.Superseded):
            self.reserve()
        self.assertEqual(self.repo.git("ls-remote", "--tags", "origin"), "")
        self.repo.git("-C", self.remote, "update-ref", "refs/heads/main", self.sha)
        hook = self.repo.root / ".git/hooks/pre-push"
        hook.write_text(f'#!/bin/sh\ngit -C "$2" update-ref refs/heads/main {advanced} {self.sha}\n')
        hook.chmod(0o755)
        with self.assertRaises(publication.Superseded):
            self.reserve()
        hook.unlink()
        self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", TAG + "^{}"), self.sha)
        with self.assertRaises(publication.Superseded):
            self.reserve()

    def test_push_requires_remote_confirmation_even_if_reply_is_lost(self):
        with patch.object(publication, "push"):
            with self.assertRaises(publication.PublicationError):
                self.reserve()
        git = publication.git

        def lose_reply(root, *args, **kwargs):
            result = git(root, *args, **kwargs)
            if "push" in args:
                result.returncode = 1
            return result

        with patch.object(publication, "git", side_effect=lose_reply):
            reserved = self.reserve()
        self.assertEqual(reserved, self.repo.git("-C", self.remote, "rev-parse", TAG))

    def test_missing_operation_cannot_reserve_an_unverified_commit(self):
        self.cli(success=False)
        self.assertEqual(self.repo.git("ls-remote", "--tags", "origin"), "")
        self.assertEqual(self.api.writes, [])

    def complete(self, **kwargs):
        return self.cli("--delivery", "complete", "--directory", str(self.package), **kwargs)

    def public(self):
        self.api.seed(False)
        for name in self.expected:
            self.api.put(name, (self.package / name).read_bytes())

    def test_changed_local_package_leaves_no_draft(self):
        self.reserve()
        changed = self.work / "changed"
        shutil.copytree(self.package, changed)
        (changed / "firmware-update.bin").write_bytes(b"wrong build")
        error = self.cli("--delivery", "complete", "--directory", str(changed), success=False)
        self.assertIn("local attachment bytes changed", error)
        self.assertEqual(self.api.writes, [])
        self.assertIsNone(self.api.release)

    def test_new_release_and_two_pages_attempts(self):
        self.reserve()
        self.api.lose_response = {"POST", "PATCH"}
        self.api.hidden_draft_listings = 1
        receipt = self.complete()["receipt"]
        self.assertEqual(len(self.api.writes), len(self.expected) + 2)
        self.assertIn("LGPL-2.1.txt", self.api.release["body"])
        self.assertTrue(self.api.release["generate_release_notes"])
        for name, content_type in (("firmware.bin", "application/octet-stream"), ("LICENSE", "application/octet-stream"),
                                   ("manifest.json", "application/json"), ("LGPL-2.1.txt", "text/plain"),
                                   ("THIRD_PARTY_NOTICES.md", "text/markdown"),
                                   (package.sources.ARCHIVE_NAME, "application/gzip")):
            self.assertEqual(self.api.upload_types[name], content_type, name)
        self.assertEqual(self.api.release["make_latest"], "true")
        self.env["PUBLICATION_RECEIPT"] = receipt
        original_ids = {n: a[0]["id"] for n, a in self.api.assets.items()}
        self.api.writes.clear()
        for attempt in ("first", "next"):
            site = self.work / attempt
            self.assertEqual(self.cli("--delivery", "pages", "--directory", str(site)), {"eligible": "true"})
            for name in package.INSTALLER_ASSETS:
                self.assertEqual((site / "pages" / name).read_bytes(), (self.package / name).read_bytes())
            self.assertEqual(self.cli("--delivery", "confirm"), {"eligible": "true"})
        self.assertEqual(self.complete()["receipt"], receipt)
        self.assertEqual(self.api.writes, [])
        self.assertEqual(original_ids, {n: a[0]["id"] for n, a in self.api.assets.items()})
        self.api.put("LICENSE", (self.package / "LICENSE").read_bytes())
        self.assertIn("changed", self.cli("--delivery", "confirm", success=False))

    def test_created_draft_is_confirmed_by_id_before_it_appears_in_listings(self):
        self.reserve()
        self.api.hidden_draft_reads = 1
        self.api.hidden_draft_listings = 3
        self.complete()
        self.assertEqual(self.api.hidden_draft_reads, 0)
        self.assertEqual(self.api.hidden_draft_listings, 3)
        self.assertEqual(self.api.writes.count(("POST", "", "")), 1)
        self.assertFalse(self.api.release["draft"])

    def test_staging_reuses_one_draft_and_rejects_corrupted_download(self):
        self.api.tag = "qualified-" + TAG
        with patch.dict(os.environ, self.env):
            api = github_release.Releases()
            folder = self.work / "local"
            shutil.copytree(self.package, folder)
            for filename in ("qualification.json", "firmware-gate.json"):
                (folder / filename).write_text("{}")
            (folder / "private.txt").write_text("must stay local")
            archive = self.work / transfer_release.BUNDLE
            transfer_release.bundle(folder, archive)
            transfer_release.transfer(api, TAG, archive, upload=True)
            self.assertTrue(self.api.release["draft"])
            self.api.writes.clear()
            transfer_release.transfer(api, TAG, archive, upload=True)
            received = self.work / "received.zip"
            transfer_release.transfer(api, TAG, received, upload=False)
            output = self.work / "received"
            transfer_release.unpack(received, output)
            self.assertEqual(package.package_inventory(output), self.expected)
            self.assertFalse((output / "private.txt").exists())
            self.api.bad_body = transfer_release.BUNDLE
            with self.assertRaisesRegex(github_release.ReleaseError, "differs"):
                transfer_release.transfer(api, TAG, self.work / "damaged.zip", upload=False)
            self.assertEqual(self.api.writes, [])

    def test_candidate_promotion_uses_qualified_package_and_resumes_same_tag(self):
        previous_main = self.sha
        self.repo.write_version(TAG[1:])
        tested = self.repo.commit_all("release candidate")
        self.repo.git("push", "-q", "origin", "HEAD:refs/heads/release-candidate")
        self.env.update(BASE_SHA=tested, RELEASE_SHA=tested, GITHUB_TOKEN="fixture")

        candidate = self.work / "candidate-package"
        shutil.copytree(self.package, candidate)
        with tarfile.open(candidate / package.sources.ARCHIVE_NAME, "w:gz") as archive:
            data = json.dumps({"source_sha": tested, "tag": TAG,
                               "firmware_sha256": self.expected["firmware.bin"]["sha256"]}).encode()
            entry = tarfile.TarInfo(package.sources.RECEIPT_NAME)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
        self.expected = package.package_inventory(candidate)
        self.env["EXPECTED_ASSETS"] = json.dumps(self.expected)
        (candidate / "qualification.json").write_text(json.dumps(
            {"source_sha": tested, "tag": TAG, "assets": self.expected}))
        firmware = candidate / "firmware-update.bin"
        original = firmware.read_bytes()
        firmware.write_bytes(b"incorrect artifact")
        error = self.cli("--qualified-candidate", "--directory", str(candidate), success=False)
        self.assertIn("differ from the qualified attachments", error)
        self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", "main"), previous_main)
        self.assertEqual(self.repo.git("-C", self.remote, "tag"), "")
        firmware.write_bytes(original)

        gate = candidate / "firmware-gate.json"
        receipt = {
            "schema": 1, "gate": "scripts/ci-test.sh", "result": "PASS",
            "completed_utc": "2025-01-01T00:00:00Z", "version": TAG[1:],
            "source_sha": tested, "firmware": self.expected["firmware.bin"],
        }
        for invalid, message in [
            (None, "firmware-gate.json"),
            ({"result": "FAIL"}, "successful full firmware gate"),
            ({"source_sha": previous_main}, "firmware gate source differs"),
            ({"firmware": self.expected["LICENSE"]}, "firmware gate image differs"),
            ({"version": "1.0.0"}, "gate version"),
        ]:
            with self.subTest(invalid=invalid):
                if invalid is not None:
                    gate.write_text(json.dumps({**receipt, **invalid}))
                error = self.cli("--qualified-candidate", "--directory", str(candidate), success=False)
                self.assertIn(message, error)
                self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", "main"), previous_main)
                self.assertEqual(self.repo.git("-C", self.remote, "tag"), "")
                self.assertFalse(self.api.writes)
        gate.write_text(json.dumps(receipt))
        (self.repo.root / "README.md").write_text("Instructions")
        candidate_sha = self.repo.commit_all("update docs after testing")
        self.env.update(BASE_SHA=candidate_sha, RELEASE_SHA=candidate_sha)

        self.repo.git("-C", self.remote, "update-ref", "refs/heads/release-candidate", previous_main)
        self.assertEqual(self.cli("--qualified-candidate", "--directory", str(candidate)), {})
        self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", "main"), previous_main)
        self.repo.git("push", "-q", "origin", "HEAD:refs/heads/release-candidate")
        reserved = self.cli("--qualified-candidate", "--directory", str(candidate))
        self.assertEqual(json.loads(reserved["expected"]), self.expected)
        self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", "main"), candidate_sha)
        self.assertEqual(self.repo.git("-C", self.remote, "rev-parse", TAG + "^{}"), candidate_sha)
        self.assertTrue(self.cli("--delivery", "complete", "--directory", str(candidate))["receipt"])
        self.api.writes.clear()
        self.env["RESUME_OBJECT"] = reserved["tag_object"]
        self.assertEqual(self.cli("--qualified-candidate", "--directory", str(candidate)), reserved)
        self.assertTrue(self.cli("--delivery", "complete", "--directory", str(candidate))["receipt"])
        self.assertEqual(self.api.writes, [])

    def test_live_installer_retries_stale_manifest_and_checks_every_asset(self):
        reads = []
        first = package.INSTALLER_ASSETS[0]

        def download(request, timeout):
            name = request.full_url.rsplit("/", 1)[-1]
            stale = name == first and not reads
            reads.append(name)
            return io.BytesIO(b"stale bytes" if stale else (self.package / name).read_bytes())

        receipt = {"tag": TAG, "release_id": 42, "assets": self.expected}
        with patch.object(release_delivery, "urlopen", side_effect=download), \
             patch.object(release_delivery, "sleep"), patch.object(release_delivery, "require_public"):
            release_delivery.verify_live_installer(None, receipt, "https://installer.example/", lambda: None)
        self.assertEqual(reads, [first, *package.INSTALLER_ASSETS])

    def test_partial_draft_interruption_and_uncertain_upload(self):
        self.reserve()
        self.api.seed(True)
        saved = self.api.put("LICENSE", (self.package / "LICENSE").read_bytes())
        self.api.put("CC-BY-4.0.txt", b"partial")
        self.api.lose_response = {"POST", "DELETE"}
        self.api.fail_upload = "firmware.bin"
        self.assertIn("firmware.bin", self.complete(success=False))
        self.assertTrue(self.api.release["draft"])
        confirmed = {n: a[0]["id"] for n, a in self.api.assets.items()}
        self.api.fail_upload = None
        self.complete()
        self.assertFalse(self.api.release["draft"])
        self.assertEqual(self.api.assets["LICENSE"][0], saved)
        self.assertTrue(all(self.api.assets[n][0]["id"] == i for n, i in confirmed.items()))
        self.assertEqual(sum(method == "PATCH" for method, _, _ in self.api.writes), 1)

    def test_public_disagreements_refuse_without_writes(self):
        self.reserve()
        self.public()
        name = "firmware-update.bin"
        original = self.api.assets[name]
        self.api.bad_body = name
        self.assertIn(name, self.complete(success=False))
        self.api.bad_body = None
        self.api.put(name, b"x" + original[1][1:])
        self.assertIn(name, self.complete(success=False))
        del self.api.assets[name]
        self.assertIn(name, self.complete(success=False))
        self.api.assets[name] = original
        self.api.put("extra.txt", b"unqualified")
        self.assertIn("extra.txt", self.complete(success=False))
        self.assertEqual(self.api.writes, [])

    def test_stale_inputs_skip_absent_draft_and_public(self):
        self.reserve()
        self.repo.git("commit", "--allow-empty", "-qm", "advance")
        self.repo.git("push", "-q", "origin", "main")
        self.repo.git("checkout", "-q", "--detach", self.sha)
        for draft in (None, True, False):
            if draft is not None:
                self.api.seed(draft)
            self.assertEqual(self.complete(), {})
        self.assertEqual(self.api.writes, [])

    def test_main_advances_during_public_verification(self):
        self.reserve()
        self.public()
        def advance():
            self.repo.git("commit", "--allow-empty", "-qm", "advance during download")
            self.repo.git("push", "-q", "origin", "main")
            self.repo.git("checkout", "-q", "--detach", self.sha)
        self.api.on_download = advance
        self.assertEqual(self.complete(), {})
        self.assertEqual(self.api.writes, [])

    def test_public_identity_and_late_page_faults(self):
        self.reserve()
        self.public()
        receipt = json.loads(self.complete()["receipt"])
        self.env["PUBLICATION_RECEIPT"] = json.dumps(dict(receipt, sha="a" * 40))
        self.assertIn("receipt", self.cli("--delivery", "confirm", success=False))
        self.env["PUBLICATION_RECEIPT"] = json.dumps(receipt)
        item, data = self.api.assets["partitions.bin"]
        item["state"] = "starter"
        self.assertIn("partitions.bin", self.cli("--delivery", "confirm", success=False))
        item["state"] = "uploaded"
        self.api.assets["duplicate"] = item, data
        self.assertIn("duplicate", self.cli("--delivery", "confirm", success=False))
        del self.api.assets["duplicate"]
        self.api.release["id"] = 81
        self.assertIn("ID changed", self.cli("--delivery", "confirm", success=False))
        self.assertEqual(self.api.writes, [])

    def test_signed_asset_redirect_drops_authorization(self):
        received = []
        class DeliveryHost(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                received.append(self.headers.get("Authorization"))
                if self.path.endswith("/assets/42"):
                    self.send_response(302)
                    self.send_header("Location", "/signed-download")
                    self.end_headers()
                else:
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(b"asset")

        with ThreadingHTTPServer(("127.0.0.1", 0), DeliveryHost) as host:
            thread = Thread(target=host.serve_forever, daemon=True)
            thread.start()
            try:
                with patch.dict(os.environ, self.env | {"GITHUB_API_URL": f"http://127.0.0.1:{host.server_port}"}):
                    actual = github_release.Releases().content({"id": 42, "name": "asset"})
                self.assertEqual(actual, {"size": 5, "sha256": hashlib.sha256(b"asset").hexdigest()})
                self.assertEqual(received, ["Bearer fixture", None])
            finally:
                host.shutdown()
                thread.join()


if __name__ == "__main__":
    unittest.main(verbosity=2)
