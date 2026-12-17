"""Actual profile storage browser driver against built pages and controlled HTTP faults.

The server models storage and detector replies; these checks qualify the driver,
not a physical device. No production web asset is modified or intercepted.
"""
from contextlib import contextmanager
from copy import deepcopy
from functools import partial
from hashlib import sha256
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import os
from pathlib import Path
import socket
import sys
import tempfile
import threading
import unittest
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from behavior_browser import BrowserDriver, ProfileWriteGuard, profile_storage_document

ROOT = Path(__file__).resolve().parents[1]
HEADERS = {"x-v1simple-request": "maintenance-ui", "content-type": "application/json"}


def profile_revision(document):
    return sha256(json.dumps(document, sort_keys=True).encode()).hexdigest()[:16]


class ProfileWriteGuardTests(unittest.TestCase):
    def test_one_exact_json_write_and_duplicate_blocked(self):
        guard = ProfileWriteGuard("http://127.0.0.1:1234")
        guard.arm("/api/v1/profile/delete", {"name": "Temporary"})
        self.assertTrue(guard.admit("POST", guard.base_url + "/api/v1/profile/delete", HEADERS,
                                   '{"name":"Temporary"}'))
        self.assertFalse(guard.admit("POST", guard.base_url + "/api/v1/profile/delete", HEADERS,
                                    '{"name":"Temporary"}'))
        self.assertEqual(guard.forwarded, 1)

    def test_unarmed_wrong_origin_wrong_name_and_duplicate_member_never_forward(self):
        cases = [
            (False, "http://127.0.0.1:1234/api/v1/profile/delete", HEADERS, '{"name":"Temporary"}'),
            (True, "http://other.invalid/api/v1/profile/delete", HEADERS, '{"name":"Temporary"}'),
            (True, "http://127.0.0.1:1234/api/v1/profile/delete", HEADERS, '{"name":"Original"}'),
            (True, "http://127.0.0.1:1234/api/v1/profile/delete", HEADERS, '{"name":"Original","name":"Temporary"}'),
            (True, "http://127.0.0.1:1234/api/v1/profile/delete", {}, '{"name":"Temporary"}'),
            (True, "http://127.0.0.1:1234/api/v1/profile/delete?name=Original", HEADERS, '{"name":"Temporary"}'),
        ]
        for armed, url, headers, body in cases:
            with self.subTest(url=url, body=body, armed=armed):
                guard = ProfileWriteGuard("http://127.0.0.1:1234")
                if armed:
                    guard.arm("/api/v1/profile/delete", {"name": "Temporary"})
                self.assertFalse(guard.admit("POST", url, headers, body))
                self.assertEqual(guard.forwarded, 0)

    def test_json_boolean_is_not_numeric_alias(self):
        guard = ProfileWriteGuard("http://127.0.0.1:1234")
        guard.arm("/api/v1/profile", {"createOnly": True})
        self.assertFalse(guard.admit("POST", guard.base_url + "/api/v1/profile", HEADERS, '{"createOnly":1}'))

    def test_rearming_never_licenses_another_write(self):
        guard = ProfileWriteGuard("http://127.0.0.1:1234")
        guard.arm("/api/v1/profile/delete", {"name": "Temporary"})
        with self.assertRaises(ValueError):
            guard.arm("/api/v1/profile/delete", {"name": "Another"})


@contextmanager
def profile_server(mode="normal"):
    fixtures = json.loads((ROOT / "interface/src/test/fixtures/wifi-api.json").read_text())["scenarios"]
    capture = fixtures["v1_profile_routes"]["GET /api/v1/snapshot"][0]["body"]
    original = profile_storage_document("Original", "Preserve this profile")
    state = {"profiles": {"Original": original}, "posts": [], "capture": capture}

    class Handler(SimpleHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def send_json(self, value, status=200):
            raw = json.dumps(value).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(raw)

        def disconnect(self):
            self.connection.shutdown(socket.SHUT_RDWR)
            self.connection.close()

        def do_GET(self):
            parsed = urlsplit(self.path)
            if parsed.path == "/api/v1/profiles":
                if mode == "catalog_failure":
                    self.send_json({"error": "fixture read failure"}, 503)
                else:
                    rows = [{"name": name, "description": item["description"]}
                            for name, item in sorted(state["profiles"].items())]
                    self.send_json({"schemaVersion": 4, "detectorConfigurationOwner": "profile",
                                    "profiles": rows, "total": len(rows), "hasMore": False})
            elif parsed.path == "/api/v1/profile":
                name = parse_qs(parsed.query).get("name", [""])[0]
                if state.get("fail_profile_read"):
                    self.send_json({"error": "Profile read unavailable"}, 503)
                elif name not in state["profiles"]:
                    self.send_json({"error": "Profile not found"}, 404)
                else:
                    document = state["profiles"][name]
                    self.send_json({**document, "editRevision": profile_revision(document)})
            elif parsed.path == "/api/v1/snapshot":
                self.send_json(state["capture"])
            elif parsed.path == "/api/status":
                self.send_json({"maintenanceBoot": True, "maintenanceBootUptimeMs": 10000,
                                "device": {"hostname": "Fixture", "uptime": 10}})
            elif parsed.path == "/api/device/settings":
                self.send_json({"isDefaultPassword": False})
            elif parsed.path.startswith("/api/"):
                self.send_json({})
            else:
                if parsed.path == "/profiles":
                    self.path = "/profiles.html"
                super().do_GET()

        def do_POST(self):
            raw = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
            state["posts"].append({"path": self.path, "body": raw,
                                   "ui_header": self.headers.get("X-V1Simple-Request")})
            if self.path == "/api/v1/profile":
                payload = json.loads(raw)
                name = payload["name"]
                if payload.get("createOnly") and name in state["profiles"]:
                    error = "Profile storage busy; retry" if mode == "collision_busy" else "Profile already exists"
                    # WifiApiResponse::setErrorAndMessage supplies both fields.
                    self.send_json({"error": error, "message": error}, 409)
                    return
                edit_revision = payload.pop("editRevision", None)
                current = state["profiles"].get(name)
                if not payload.get("createOnly") and (
                        current is None or edit_revision != profile_revision(current)):
                    self.send_json({"error": "Profile changed", "code": "profile_changed"}, 409)
                    return
                if mode != "ignored_edit" or payload.get("createOnly"):
                    payload.pop("createOnly", None)
                    payload["settings"].pop("baseBytes", None)
                    payload["settings"]["bytes"] = [255] * 6
                    if payload["settings"].get("xBand") is False:
                        payload["settings"]["bytes"][0] &= ~1
                    state["profiles"][name] = payload
                if mode == "lost_create" or (mode == "lost_edit" and len(state["posts"]) == 1):
                    self.disconnect()
                else:
                    self.send_json({"success": True, "editRevision": profile_revision(state["profiles"][name])})
            elif self.path == "/api/v1/profile/delete":
                del state["profiles"][json.loads(raw)["name"]]
                self.send_json({"success": True})
            elif self.path == "/api/v1/apply" and mode == "apply_preview":
                self.send_json({"success": True, "queued": True, "operationId": 42,
                                "state": "pending_normal_boot", "rebooting": True, "target": "normal"}, 202)
            else:
                self.send_json({"error": "unexpected"}, 400)

    server = ThreadingHTTPServer(("127.0.0.1", 0), partial(Handler, directory=ROOT / "interface/build"))
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield f"http://127.0.0.1:{server.server_port}", state
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


@unittest.skipUnless(os.environ.get("BEHAVIOR_BROWSER_LIVE_TESTS") == "1",
                     "set BEHAVIOR_BROWSER_LIVE_TESTS=1 for built-page browser qualification")
class BuiltProfilesBrowserTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not importlib.util.find_spec("playwright"):
            raise RuntimeError("Install requirements-bench-browser.txt for requested browser tests")
        if not (ROOT / "interface/build/profiles.html").is_file():
            raise RuntimeError("Build production web assets before requested browser tests")

    @contextmanager
    def driver(self, mode="normal", *, evidence_only=False):
        with tempfile.TemporaryDirectory(prefix="behavior-profiles-") as directory, profile_server(mode) as (url, state):
            with BrowserDriver(url, directory, timeout_ms=15000, evidence_only=evidence_only,
                               channel=os.environ.get("BEHAVIOR_BROWSER_CHANNEL", "chrome")) as driver:
                yield driver, state

    def test_apply_preview_reads_saved_profile_and_only_apply_sends_a_write(self):
        from playwright.sync_api import expect
        with self.driver("apply_preview") as (driver, state):
            original = state["profiles"]["Original"]
            original["detector"]["customFrequencies"] = {"policy": "value", "definitions": [
                {"index": 0, "lowerMHz": 33800, "upperMHz": 33900}]}
            original["detector"]["volume"] = {"policy": "saved", "main": 7, "muted": 2}
            capture = state["capture"]
            capture["settings"].update(euro=False, customFreqs=False)
            capture["capabilities"].update(customSweeps=True, keepCurrentVolumeOnDisconnect=True)
            capture["observations"]["customFrequencies"] = {
                "sectionsAvailable": True, "maxIndexAvailable": True, "definitionsAvailable": True,
                "sections": [{"lowerMHz": 23908, "upperMHz": 24252}, {"lowerMHz": 33398, "upperMHz": 36002}],
                "maxIndex": 1, "effectiveDefinitions": [
                    {"index": 0, "lowerMHz": 23910, "upperMHz": 24250},
                    {"index": 1, "lowerMHz": 33400, "upperMHz": 36002}]}

            context = driver._browser.new_context(service_workers="block")
            try:
                page = context.new_page()
                page.set_default_timeout(driver.timeout_ms)
                writes = []
                page.on("request", lambda request: writes.append((request.method, urlsplit(request.url).path))
                        if request.method not in ("GET", "HEAD") else None)
                page.goto(driver.base_url + "/profiles", wait_until="domcontentloaded")
                row = page.locator(".surface-panel").filter(has=page.get_by_text("Original", exact=True)).first
                row.get_by_role("button", name="Edit", exact=True).click()
                editor = page.locator("#profile-editor")
                editor.get_by_role("button", name="Show all settings", exact=True).click()
                editor.get_by_label("Enable Custom Frequencies", exact=True).check()
                editor.get_by_label("Custom 0 lower MHz", exact=True).fill("33850")
                volume = editor.get_by_label("Detector volume")
                volume.select_option("temporary")
                editor.get_by_label("Main volume (0–9)", exact=True).fill("3")

                toggle = editor.get_by_role("button", name="Preview Apply", exact=True)
                preview = editor.get_by_role("region", name="Apply preview")
                expect(preview).to_be_hidden()
                toggle.click()
                expect(preview.get_by_text("Replace with 33800–33900 MHz from the saved profile.")).to_be_visible()
                expect(preview.get_by_text("Keep the detector’s existing ranges.")).to_be_visible()
                expect(preview.get_by_text("Set scanning to off.")).to_be_visible()
                expect(preview.get_by_text("Set and save main 7, muted 2 on the V1.")).to_be_visible()
                expect(preview.get_by_text("Current detector settings may differ.", exact=False)).to_be_visible()

                # An external save can advance what Apply will read without changing this draft.
                original["settings"]["customFreqs"] = True
                original["settings"]["bytes"][1] &= ~0x08
                original["detector"]["volume"] = {"policy": "temporary", "main": 6, "muted": 1}
                toggle.click()
                expect(preview).to_be_hidden()
                toggle.click()
                expect(preview.get_by_text("Set scanning to on.", exact=False)).to_be_visible()
                expect(preview.get_by_text("Temporarily set main 6, muted 1.", exact=False)).to_be_visible()
                expect(editor.get_by_label("Main volume (0–9)", exact=True)).to_have_value("3")
                expect(editor.get_by_label("Custom 0 lower MHz", exact=True)).to_have_value("33850")
                self.assertEqual(writes, [])
                self.assertEqual(state["posts"], [])

                editor.get_by_role("button", name="Apply saved profile to V1", exact=True).click()
                expect(page.get_by_text("queued as operation 42", exact=False)).to_be_visible()
                self.assertEqual(writes, [("POST", "/api/v1/apply")])
                self.assertEqual(len(state["posts"]), 1)
                post, = state["posts"]
                self.assertEqual(post["ui_header"], "maintenance-ui")
                self.assertEqual(parse_qs(post["body"]), {"profile": ["Original"], "address": [capture["address"]]})
            finally:
                context.close()

    def test_description_edit_and_copy_preserve_sparse_sweep_slots(self):
        from playwright.sync_api import expect
        with self.driver() as (driver, state):
            slots = [{"index": 0, "lowerMHz": 23910, "upperMHz": 24250},
                     {"index": 1, "lowerMHz": 0, "upperMHz": 0},
                     {"index": 2, "lowerMHz": 33800, "upperMHz": 33900}]
            state["profiles"]["Original"]["detector"]["customFrequencies"] = {
                "policy": "value", "definitions": slots}
            with driver._browser.new_context(service_workers="block") as context:
                page = context.new_page()
                page.set_default_timeout(driver.timeout_ms)
                page.goto(driver.base_url + "/profiles", wait_until="domcontentloaded")
                row = page.locator(".surface-panel").filter(has=page.get_by_text("Original", exact=True)).first
                row.get_by_role("button", name="Edit", exact=True).click()
                editor = page.locator("#profile-editor")
                editor.get_by_label("Description", exact=True).fill("Only the description changed")
                editor.get_by_role("button", name="Save Profile", exact=True).click()
                expect(page.get_by_text('Profile "Original" saved', exact=True)).to_be_visible()
                page.get_by_text("Browse saved profiles", exact=False).click()
                row.get_by_role("button", name="Copy", exact=True).click()
                page.get_by_label("Profile Name", exact=True).fill("Duplicate")
                page.get_by_role("button", name="Save", exact=True).click()
                expect(page.get_by_text('Profile "Duplicate" saved', exact=True)).to_be_visible()

                self.assertEqual([post["path"] for post in state["posts"]], ["/api/v1/profile"] * 2)
                for post, name in zip(state["posts"], ("Original", "Duplicate")):
                    payload = json.loads(post["body"])
                    self.assertEqual(payload["name"], name)
                    self.assertEqual(payload["detector"]["customFrequencies"]["definitions"], slots)
                    reopened = context.request.get(driver.base_url + "/api/v1/profile", params={"name": name})
                    self.assertTrue(reopened.ok)
                    self.assertEqual(reopened.json()["detector"]["customFrequencies"]["definitions"], slots)

    def test_complete_real_page_storage_roundtrip_preserves_original(self):
        with self.driver() as (driver, state):
            original = deepcopy(state["profiles"])
            new = profile_storage_document("Temporary", "Created")
            edited = {**new, "description": "Edited"}
            rejected = {**new, "description": "Must not replace"}
            stale = driver.prepare_profile_collision(rejected, ["Original"])
            created = driver.profile_create(new, ["Original"])
            self.assertEqual(created["result"], "PASS", created)
            changed = driver.profile_edit(new, edited)
            self.assertEqual(changed["result"], "PASS", changed)
            collision = driver.profile_collision(stale)
            self.assertEqual(collision["result"], "PASS", collision)
            self.assertEqual(collision["readback"], edited)
            driver.discard_profile_collision(stale)
            reloaded = driver.profile_reload(edited)
            self.assertEqual(reloaded["result"], "PASS", reloaded)
            deleted = driver.profile_delete(edited)
            self.assertEqual(deleted["result"], "PASS", deleted)
            self.assertEqual(state["profiles"], original)
            self.assertEqual(len(state["posts"]), 4)
            self.assertTrue(all(x["ui_header"] == "maintenance-ui" for x in state["posts"]))
            self.assertTrue(all(x["browser_closed"] for x in (created, changed, collision, reloaded, deleted)))

    def test_unrelated_conflict_does_not_prove_collision_preservation(self):
        with self.driver("collision_busy") as (driver, state):
            document = profile_storage_document("Temporary", "Created")
            stale = driver.prepare_profile_collision(document, ["Original"])
            created = driver.profile_create(document, ["Original"])
            self.assertEqual(created["result"], "PASS", created)
            before = deepcopy(state["profiles"])
            collision = driver.profile_collision(stale)
            self.assertEqual(collision["result"], "FAIL", collision)
            self.assertEqual(collision["reason"], "occupied_profile_not_rejected")
            self.assertEqual(collision["post_status"], 409)
            self.assertEqual(collision["post_count"], 1)
            self.assertTrue(collision["browser_closed"])
            self.assertEqual(state["profiles"], before)
            self.assertEqual(len(state["posts"]), 2)

    def test_capture_keeps_actual_conflict_reply_and_draft_after_one_guarded_attempt(self):
        with self.driver("collision_busy", evidence_only=True) as (driver, state):
            new = profile_storage_document("Temporary", "Created")
            edited = {**new, "description": "Edited"}
            draft = {**new, "description": "Second description"}
            stale = driver.prepare_profile_collision(draft, ["Original"])
            created = driver.profile_create(new, ["Original"])
            changed = driver.profile_edit(new, edited)
            collision = driver.profile_collision(stale)
            for receipt in (created, changed, collision):
                self.assertEqual(receipt["result"], "CAPTURED", receipt)
                self.assertTrue(receipt["browser_closed"])
                self.assertTrue((driver.artifact_dir / receipt["screenshot"]).is_file())
            self.assertEqual(collision["post_status"], 409)
            self.assertEqual(collision["response"]["error"], "Profile storage busy; retry")
            self.assertIn("Failed to save: Profile storage busy; retry", collision["status_messages"])
            self.assertEqual(collision["dialog_fields"], {"profile-name": "Temporary",
                                                        "profile-description": "Second description"})
            self.assertEqual(collision["readback"], edited)
            self.assertEqual(len(state["posts"]), 3)

    def test_capture_does_not_turn_a_lost_create_response_into_confirmation(self):
        with self.driver("lost_create", evidence_only=True) as (driver, state):
            document = profile_storage_document("Temporary", "Created")
            result = driver.profile_create(document, ["Original"])
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertEqual(result["readback"], document)
            self.assertEqual(len(state["posts"]), 1)

    def test_failed_catalog_sends_nothing(self):
        with self.driver("catalog_failure") as (driver, state):
            result = driver.profile_create(profile_storage_document("Temporary", "Created"), ["Original"])
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertEqual(state["posts"], [])

    def test_lost_create_response_never_repeats_and_retains_actual_readback(self):
        with self.driver("lost_create") as (driver, state):
            document = profile_storage_document("Temporary", "Created")
            result = driver.profile_create(document, ["Original"])
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertEqual(result["mutation_outcome"], "possibly_committed")
            self.assertEqual(result["readback"], document)
            self.assertEqual(len(state["posts"]), 1)

    def test_saved_editor_reopens_authoritative_profile_after_lost_edit_reply(self):
        from playwright.sync_api import expect
        for mode in ("normal", "lost_edit"):
            with self.subTest(mode=mode), self.driver(mode) as (driver, state):
                context = driver._browser.new_context(service_workers="block")
                page = context.new_page()
                page.set_default_timeout(driver.timeout_ms)
                errors = []
                page.on("pageerror", lambda error, errors=errors: errors.append(str(error)))
                try:
                    page.goto(driver.base_url + "/profiles", wait_until="domcontentloaded")
                    row = page.locator(".surface-panel").filter(has=page.get_by_text("Original", exact=True)).first
                    row.get_by_role("button", name="Edit", exact=True).click()
                    expect(page.get_by_text("Editing profile: Original", exact=True)).to_be_visible()
                    editor = page.locator("#profile-editor")
                    page.get_by_role("button", name="Show all settings", exact=True).click()
                    page.get_by_label("X Band", exact=True).uncheck()
                    editor.get_by_role("button", name="Save Profile", exact=True).click()
                    if mode == "lost_edit":
                        expect(page.get_by_text("The save result is unknown.", exact=False)).to_be_visible()
                        expect(editor.get_by_role("button", name="Save Profile", exact=True)).to_be_disabled()
                        editor.get_by_role("button", name="Cancel", exact=True).click()
                        state["fail_profile_read"] = True
                    else:
                        expect(page.get_by_text('Profile "Original" saved', exact=True)).to_be_visible()
                    self.assertFalse(state["profiles"]["Original"]["settings"]["xBand"])
                    edit_revision = profile_revision(state["profiles"]["Original"])
                    editor.get_by_role("button", name="Edit", exact=True).click()
                    if mode == "lost_edit":
                        expect(page.get_by_text("Failed to load:", exact=False)).to_be_visible()
                        expect(editor.get_by_role("button", name="Save Profile", exact=True)).to_have_count(0)
                        expect(page.get_by_label("X Band", exact=True)).to_be_disabled()
                        self.assertEqual(len(state["posts"]), 1)
                        state["fail_profile_read"] = False
                        editor.get_by_role("button", name="Edit", exact=True).click()
                    expect(page.get_by_label("Description", exact=True)).to_be_visible()
                    expect(page.get_by_label("X Band", exact=True)).not_to_be_checked()
                    page.get_by_label("Description", exact=True).fill("Description only")
                    editor.get_by_role("button", name="Save Profile", exact=True).click()
                    expect(page.get_by_text('Profile "Original" saved', exact=True)).to_be_visible()
                    payloads = [json.loads(item["body"]) for item in state["posts"]]
                    self.assertEqual(len(payloads), 2)
                    expected = {**payloads[0], "description": "Description only", "editRevision": edit_revision, "settings": {
                        **payloads[0]["settings"], "baseBytes": state["profiles"]["Original"]["settings"]["bytes"]}}
                    self.assertEqual(payloads[1], expected)
                    self.assertFalse(state["profiles"]["Original"]["settings"]["xBand"])
                    self.assertTrue(all(item["path"] == "/api/v1/profile" for item in state["posts"]))
                    self.assertEqual(errors, [])
                finally:
                    context.close()

    def test_success_message_does_not_hide_ignored_edit(self):
        with self.driver("ignored_edit") as (driver, state):
            original = deepcopy(state["profiles"]["Original"])
            result = driver.profile_edit(original, {**original, "description": "Ignored"})
            self.assertEqual(result["result"], "FAIL", result)
            self.assertEqual(state["profiles"]["Original"], original)
            self.assertEqual(len(state["posts"]), 1)

    def test_stale_edit_preserves_replacement_until_editor_reopens(self):
        from playwright.sync_api import expect
        with self.driver() as (driver, state):
            context = driver._browser.new_context(service_workers="block")
            try:
                page = context.new_page()
                page.set_default_timeout(driver.timeout_ms)
                page.goto(driver.base_url + "/profiles", wait_until="domcontentloaded")
                row = page.locator(".surface-panel").filter(has=page.get_by_text("Original", exact=True)).first
                row.get_by_role("button", name="Edit", exact=True).click()
                editor = page.locator("#profile-editor")
                description = editor.get_by_label("Description", exact=True)
                expect(description).to_have_value("Preserve this profile")
                old_revision = profile_revision(state["profiles"]["Original"])
                replacement = deepcopy(state["profiles"]["Original"])
                replacement["description"] = "Replacement in another tab"
                replacement["settings"]["xBand"] = False
                replacement["settings"]["bytes"][0] &= ~1
                state["profiles"]["Original"] = replacement

                description.fill("Stale description")
                save = editor.get_by_role("button", name="Save Profile", exact=True)
                save.click()
                expect(page.get_by_text("The saved profile changed.", exact=False)).to_be_visible()
                expect(save).to_be_disabled()
                expect(description).to_have_value("Stale description")
                self.assertEqual(state["profiles"]["Original"], replacement)
                self.assertEqual(len(state["posts"]), 1)
                self.assertEqual(json.loads(state["posts"][0]["body"])["editRevision"], old_revision)

                editor.get_by_role("button", name="Reopen saved profile", exact=True).click()
                expect(description).to_have_value(replacement["description"])
                description.fill("Reviewed edit")
                save.click()
                expect(page.get_by_text('Profile "Original" saved', exact=True)).to_be_visible()
                self.assertEqual(len(state["posts"]), 2)
                payload = json.loads(state["posts"][1]["body"])
                self.assertEqual(payload["editRevision"], profile_revision(replacement))
                self.assertEqual(payload["settings"]["baseBytes"], replacement["settings"]["bytes"])
                self.assertEqual(state["profiles"]["Original"], {**replacement, "description": "Reviewed edit"})
            finally:
                context.close()

    def test_external_profile_change_prevents_delete(self):
        with self.driver() as (driver, state):
            expected = deepcopy(state["profiles"]["Original"])
            state["profiles"]["Original"]["description"] = "External edit"
            result = driver.profile_delete(expected)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertEqual(state["posts"], [])

    def test_unsupported_create_or_edit_document_refused_before_write(self):
        with self.driver() as (driver, state):
            document = profile_storage_document("Temporary", "Created")
            document["settings"]["xBand"] = False
            with self.assertRaises(ValueError):
                driver.profile_create(document, ["Original"])
            before = deepcopy(state["profiles"]["Original"])
            after = deepcopy(before)
            after["settings"]["xBand"] = False
            with self.assertRaises(ValueError):
                driver.profile_edit(before, after)
            self.assertEqual(state["posts"], [])



if __name__ == "__main__":
    unittest.main()
