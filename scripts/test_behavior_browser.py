"""Browser write-admission checks and optional actual-built-page integration.

Ordinary invocation needs only the standard library. To exercise Chrome against
the existing production web build, set BEHAVIOR_BROWSER_LIVE_TESTS=1 and use the
bench Python with requirements-bench-browser.txt installed. No DUT is contacted.
"""
from __future__ import annotations

from contextlib import contextmanager
from copy import deepcopy
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import os
from pathlib import Path
import re
import socket
import tempfile
import threading
import time
import unittest
from urllib.parse import urlencode, urlsplit, parse_qsl

from bench.behavior_browser import (
    BrowserDriver, COLOR_CONTROLS, DISPLAY_FIELDS, SaveWriteGuard, TOGGLES,
    canonical_display, form_values, normalize_base_url, target_display,
)

ROOT = Path(__file__).resolve().parents[1]
HEADERS = {"x-v1simple-request": "maintenance-ui",
           "content-type": "application/x-www-form-urlencoded;charset=UTF-8"}


def baseline():
    values = {key: index + 1 for index, key in enumerate(COLOR_CONTROLS)}
    values.update({key: False for key in TOGGLES})
    values["brightness"] = 200
    return values


class BrowserWriteTests(unittest.TestCase):
    def test_schema_matches_all_shipping_ui_submission_fields(self):
        source = (ROOT / "interface/src/lib/utils/colors.js").read_text()
        fields = re.search(r"export const COLOR_PARAM_ORDER = \[(.*?)\];", source, re.S)
        self.assertIsNotNone(fields)
        self.assertEqual(set(re.findall(r"'([^']+)'", fields[1])), DISPLAY_FIELDS)
        self.assertEqual(len(DISPLAY_FIELDS), 39)

    def test_missing_or_invalid_snapshot_field_refuses_admission(self):
        for key, value in (("freq", 0), ("freq", 65536), ("freq", True),
                           ("brightness", 256), ("brightness", 0),
                           ("freqUseBandColor", 1)):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                canonical_display({**baseline(), key: value})
        value = baseline()
        del value["bar6"]
        with self.assertRaises(ValueError):
            canonical_display(value)

    def test_snapshot_accepts_read_only_compatibility_aliases(self):
        value = {**baseline(), "barS1": 123, "wifiIcon": 456}
        self.assertEqual(canonical_display(value), baseline())

    def test_patch_cannot_touch_other_settings(self):
        for patch in ({}, {"stealthEnabled": True}, {"freq": 0}, {"freq": False}):
            with self.subTest(patch=patch), self.assertRaises(ValueError):
                target_display(baseline(), patch)

    def test_target_keeps_every_unedited_field(self):
        original = baseline()
        before, target = target_display(original, {"freq": 0xF800, "bar3": 0x7E0})
        self.assertEqual(before, original)
        self.assertEqual(target, {**original, "freq": 0xF800, "bar3": 0x7E0})

    def guard(self):
        guard = SaveWriteGuard("http://127.0.0.1:18765", baseline())
        guard.armed = True
        return guard

    def test_only_one_correct_ui_post_is_forwarded(self):
        guard = self.guard()
        body = urlencode(form_values(baseline()))
        self.assertTrue(guard.admit("POST", guard.base_url + "/api/display/settings", HEADERS, body))
        self.assertFalse(guard.admit("POST", guard.base_url + "/api/display/settings", HEADERS, body))
        self.assertEqual(guard.forwarded, 1)
        self.assertEqual(guard.blocked, ["duplicate_write"])

    def test_unexpected_or_unarmed_writes_never_reach_device(self):
        body = urlencode(form_values(baseline()))
        for method, suffix, headers, request_body in (
            ("POST", "/api/quiet/settings", HEADERS, "stealthEnabled=true"),
            ("POST", "/api/display/settings?reset=1", HEADERS, body),
            ("PUT", "/api/display/settings", HEADERS, body),
            ("POST", "/api/display/settings", {}, body),
            ("POST", "/api/display/settings", HEADERS, body + "&freq=1"),
            ("POST", "/api/display/settings", HEADERS, body.replace("freq=2", "freq=999")),
            ("POST", "/api/display/settings", HEADERS, "bad"),
        ):
            with self.subTest(method=method, suffix=suffix):
                guard = self.guard()
                self.assertFalse(guard.admit(method, guard.base_url + suffix, headers, request_body))
                self.assertEqual(guard.forwarded, 0)
        guard = self.guard()
        guard.armed = False
        self.assertFalse(guard.admit("POST", guard.base_url + "/api/display/settings", HEADERS, body))

    def test_other_origins_are_blocked_even_for_reads(self):
        guard = self.guard()
        self.assertFalse(guard.admit("GET", "http://example.invalid/", {}, None))
        self.assertTrue(guard.admit("GET", guard.base_url + "/api/status", {}, None))

    def test_base_url_refuses_credentials_paths_and_invalid_ports(self):
        self.assertEqual(normalize_base_url("http://127.0.0.1:18765/"), "http://127.0.0.1:18765")
        for value in ("file:///tmp/test", "http://user:secret@localhost", "http://localhost/colors",
                      "http://localhost?token=secret", "http://localhost#x", "http://localhost:invalid"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                normalize_base_url(value)


@contextmanager
def built_page_server(mode="normal"):
    """Serve unmodified built Svelte assets with modeled device HTTP/storage."""
    state = {"display": baseline(), "posts": [], "mode": mode}
    if mode == "baseline_drift":
        state["display"]["freq"] = 77

    class Handler(SimpleHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def send_json(self, value, status=200):
            body = json.dumps(value).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = urlsplit(self.path).path
            if path == "/api/display/settings":
                if mode == "initial_read_failure":
                    self.send_json({"error": "fixture"}, 503)
                else:
                    self.send_json(state["display"])
            elif path == "/api/quiet/settings":
                if mode == "slow_quiet_read" and state["posts"]:
                    time.sleep(.5)
                if mode == "failed_quiet_read" and state["posts"]:
                    self.send_json({"error": "fixture"}, 503)
                    return
                self.send_json({"stealthEnabled": False})
            elif path == "/api/status":
                self.send_json({"maintenanceBoot": True, "device": {"uptime": 10, "heap_free": 100000}})
            elif path == "/api/device/settings":
                self.send_json({"isDefaultPassword": False})
            elif path.startswith("/api/"):
                self.send_json({})
            else:
                if path in ("/colors", "/audio", "/autopush", "/devices"):
                    self.path = path + ".html"
                super().do_GET()

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length).decode()
            state["posts"].append({"path": self.path, "body": raw,
                                   "ui_header": self.headers.get("X-V1Simple-Request")})
            if self.path != "/api/display/settings":
                self.send_json({"error": "unexpected"}, 400)
                return
            if mode == "rejected_save":
                self.send_json({"error": "fixture"}, 503)
                return
            values = dict(parse_qsl(raw))
            decoded = {key: values[key] == "true" if key in TOGGLES else int(values[key])
                       for key in DISPLAY_FIELDS}
            if mode != "ignored_save":
                state["display"] = decoded
            if mode == "lost_response":
                self.connection.shutdown(socket.SHUT_RDWR)
                self.connection.close()
                return
            self.send_json({"success": True})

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
                     "set BEHAVIOR_BROWSER_LIVE_TESTS=1 for the real browser / local fixture checks")
class BuiltPageBrowserTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not importlib.util.find_spec("playwright"):
            raise RuntimeError("Install requirements-bench-browser.txt for requested browser tests")
        if not (ROOT / "interface/build/colors.html").is_file():
            raise RuntimeError("Build the production web assets before requested browser tests")

    def exercise(self, mode, patch, *, evidence_only=False):
        with tempfile.TemporaryDirectory(prefix="behavior-browser-") as directory, built_page_server(mode) as (url, state):
            with BrowserDriver(url, directory, timeout_ms=20000, evidence_only=evidence_only,
                               channel=os.environ.get("BEHAVIOR_BROWSER_CHANNEL", "chrome")) as driver:
                result = driver.save_display(patch, baseline())
            records = list(Path(directory).glob("*.json"))
            self.assertEqual(len(records), 1)
            self.assertEqual(json.loads(records[0].read_text()), result)
            return result, deepcopy(state)

    @contextmanager
    def editor(self):
        with tempfile.TemporaryDirectory() as directory, built_page_server() as (url, state):
            with BrowserDriver(url, directory, timeout_ms=15000,
                               channel=os.environ.get("BEHAVIOR_BROWSER_CHANNEL", "chrome")) as driver:
                page = driver._browser.new_context(service_workers="block").new_page()
                page.set_default_timeout(driver.timeout_ms)
                yield page, url, state

    def test_display_blur_validation_and_theme_reset_preserve_the_correct_fields(self):
        from playwright.sync_api import expect
        with self.editor() as (page, url, state):
            page.on("dialog", lambda dialog: dialog.accept())
            page.route("**/api/display/settings/reset", lambda route: route.fulfill(json={"success": True}))
            page.goto(url + "/colors")
            page.get_by_role("button", name="Show all settings").click()
            brightness = page.get_by_role("slider", name="Screen brightness")
            brightness.fill("100")
            wifi = page.get_by_role("checkbox", name="Show WiFi status")
            wifi.uncheck()
            color = page.get_by_role("textbox", name="Ka Band color hex", exact=True)
            color.fill("O7E0")
            color.press("Tab")
            save = page.get_by_role("button", name="Save display settings")
            expect(save).to_be_disabled()
            expect(color).to_have_value("O7E0")
            color.fill("07E0")
            color.press("Tab")
            expect(save).to_be_enabled()
            page.get_by_role("button", name="Reset Defaults").click()
            expect(page.get_by_text("Colors reset to defaults!")).to_be_visible()
            expect(brightness).to_have_value("100")
            expect(wifi).not_to_be_checked()
            save.click()
            expect(page.get_by_text("Colors saved!", exact=False)).to_be_visible()
            self.assertEqual(state["display"]["brightness"], 100)
            self.assertTrue(state["display"]["hideWifiIcon"])
            self.assertEqual(state["display"]["bandKa"], baseline()["bandKa"])

    def test_slot_rename_in_another_tab_preserves_saved_persistence(self):
        from playwright.sync_api import expect
        fixtures = json.loads((ROOT / "interface/src/test/fixtures/wifi-api.json").read_text())["scenarios"]
        slots = fixtures["autopush_routes"]["GET /api/autopush/slots"][0]["body"]
        slots["schemaVersion"] = 4
        for slot in slots["slots"]:
            slot.update(color=0x400a, volumeConfigured=False, volume=0, muteVolume=0,
                        darkModeConfigured=False, darkMode=False)
        profiles = fixtures["v1_profile_routes"]["GET /api/v1/profiles"][0]["body"]
        writes = []

        def update(route):
            fields = dict(parse_qsl(route.request.post_data, keep_blank_values=True))
            writes.append(fields)
            current = slots["slots"][int(fields["slot"])]
            if "alertPersist" in fields:
                current["alertPersist"] = int(fields["alertPersist"])
            if "name" in fields:
                current["name"] = fields["name"]
            route.fulfill(json={"success": True})

        with self.editor() as (first, url, state):
            second = first.context.new_page()
            first.context.route("**/api/autopush/slots", lambda route: route.fulfill(json=slots))
            first.context.route("**/api/v1/profiles", lambda route: route.fulfill(json=profiles))
            first.context.route("**/api/autopush/slot", update)
            for page in (first, second):
                page.goto(url + "/autopush")
                page.get_by_role("button", name="Edit", exact=True).first.click()
            first.get_by_label("Slot name").fill("Renamed")
            persistence = second.get_by_label("Alert persistence value (seconds)")
            persistence.fill("")
            save = second.get_by_role("button", name="Save slot")
            expect(save).to_be_disabled()
            persistence.fill("5")
            color = second.get_by_title("RGB565 hex (or RGB888)")
            color.fill("0000")
            color.press("Tab")
            expect(save).to_be_disabled()
            color.fill("400A")
            color.press("Tab")
            save.click()
            expect(second.get_by_text("Slot saved!")).to_be_visible()
            first.get_by_role("button", name="Save slot").click()
            expect(first.get_by_text("Slot saved!")).to_be_visible()
            self.assertEqual(len(writes), 2)
            self.assertNotIn("alertPersist", writes[1])
            self.assertEqual(writes[1]["expectedProfile"], "Road Trip")
            self.assertEqual(slots["slots"][0]["name"], "RENAMED")
            self.assertEqual(slots["slots"][0]["alertPersist"], 5)
            self.assertEqual(state["posts"], [])

    def test_devices_recover_and_reject_oversize_utf8_before_post(self):
        from playwright.sync_api import expect
        with self.editor() as (page, url, state):
            endpoint = "**/api/v1/devices"
            page.route(endpoint, lambda route: route.fulfill(status=503, json={}), times=1)
            page.goto(url + "/devices")
            failure = page.get_by_text("Failed to load saved devices.")
            expect(failure).to_be_visible()
            devices = [{"address": "AA:BB:CC:DD:EE:01", "name": "Recovered", "defaultProfile": 2}]
            page.route(endpoint, lambda route: route.fulfill(json={"devices": devices}))
            page.get_by_role("button", name="Refresh").click()
            expect(page.get_by_text("Recovered", exact=True)).to_be_visible()
            expect(failure).not_to_be_visible()
            page.get_by_role("button", name="Rename").click()
            name = page.get_by_role("textbox", name="Device name")
            name.fill("道" * 11)
            name.press("Enter")
            expect(page.get_by_role("button", name="Save", exact=True)).to_be_disabled()
            expect(page.get_by_text("Device names can use at most 32 UTF-8 bytes.")).to_be_visible()
            self.assertEqual(state["posts"], [])

    def test_audio_edit_during_save_cannot_be_silently_discarded_on_exit(self):
        from playwright.sync_api import expect
        fixtures = json.loads((ROOT / "interface/src/test/fixtures/wifi-api.json").read_text())
        audio = fixtures["scenarios"]["audio_settings_success"]["GET /api/audio/settings"][0]["body"]
        pending = []
        def respond(route):
            if route.request.method == "GET":
                route.fulfill(json=audio)
            else:
                pending.append(route)

        with self.editor() as (page, url, state):
            page.route("**/api/audio/settings", respond)
            page.goto(url + "/audio")
            slider = page.get_by_role("slider", name=re.compile("^Volume Level"))
            slider.fill("0")
            save = page.get_by_role("button", name="Save Audio Settings")
            with page.expect_request(lambda r: r.method == "POST" and r.url.endswith("/api/audio/settings")):
                save.click()
            slider.fill("35")
            self.assertEqual(len(pending), 1)
            self.assertEqual(dict(parse_qsl(pending[0].request.post_data)), {"voiceVolume": "0"})
            audio["voiceVolume"] = 0
            pending[0].fulfill(json={"success": True})
            expect(page.get_by_text("Unsaved audio changes.")).to_be_visible()
            expect(slider).to_have_value("35")
            page.once("dialog", lambda dialog: dialog.dismiss())
            page.get_by_role("button", name="Exit maintenance").click()
            expect(page.get_by_text("Exit canceled.", exact=False)).to_be_visible()
            expect(save).to_be_enabled()
            self.assertEqual(state["posts"], [])

    def test_actual_page_edits_every_field_and_submits_once(self):
        patch = {key: (index + 100) for index, key in enumerate(COLOR_CONTROLS)}
        patch.update({key: True for key in TOGGLES})
        patch["brightness"] = 121
        result, state = self.exercise("normal", patch)
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(state["display"], patch)
        self.assertEqual(result["readback"], patch)
        self.assertEqual(len(state["posts"]), 1)
        self.assertEqual(state["posts"][0]["ui_header"], "maintenance-ui")

    def test_failed_initial_read_does_not_send_a_save(self):
        result, state = self.exercise("initial_read_failure", {"freq": 0xF800})
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertEqual(result["reason"], "initial_display_read_failed")
        self.assertEqual(state["posts"], [])

    def test_changed_baseline_does_not_overwrite_the_device(self):
        result, state = self.exercise("baseline_drift", {"freq": 0xF800})
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertEqual(result["reason"], "baseline_changed_before_edit")
        self.assertEqual(state["posts"], [])

    def test_committed_save_with_lost_response_is_not_repeated(self):
        result, state = self.exercise("lost_response", {"freq": 0xF800})
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertEqual(result["mutation_outcome"], "possibly_committed")
        self.assertTrue(result["readback_matches"], result)
        self.assertEqual(state["display"]["freq"], 0xF800)
        self.assertEqual(len(state["posts"]), 1)

    def test_ignored_write_shows_readback_mismatch_instead_of_success(self):
        result, state = self.exercise("ignored_save", {"freq": 0xF800})
        self.assertEqual(result["terminal_message"],
                         "The device reports different display settings. Review the values before saving again.")
        self.assertEqual(result["result"], "FAIL", result)
        self.assertEqual(result["reason"], "display_save_readback_mismatch")
        self.assertFalse(result["readback_matches"])
        self.assertEqual(result["readback"], baseline())
        self.assertEqual(state["display"], baseline())
        self.assertEqual(len(state["posts"]), 1)

    def test_capture_records_actual_display_message_and_readback_without_crediting_lost_response(self):
        for mode, status, message in (
                ("slow_quiet_read", 200, "Colors saved! Previewing on display..."),
                ("failed_quiet_read", 200, "Failed to load quiet screen setting. Retry before changing it."),
                ("ignored_save", 200, "The device reports different display settings. Review the values before saving again."),
                ("rejected_save", 503, "Failed to save colors"),
                ("lost_response", None, "Save response was lost. Current display settings reloaded.")):
            with self.subTest(mode=mode):
                result, state = self.exercise(mode, {"freq": 0xF800}, evidence_only=True)
                self.assertEqual(result["result"], "CAPTURED" if status == 200 else "INCOMPLETE", result)
                self.assertEqual(result["readback"], state["display"])
                self.assertEqual(len(state["posts"]), 1)
                self.assertEqual(result["status_messages"], [message])
                self.assertEqual(result["terminal_message"], message)
                self.assertEqual(result["request_body"], state["posts"][0]["body"])
                self.assertEqual(result["post_status"], status)
                if status == 200:
                    self.assertEqual(result["mutation_outcome"], "responded")


if __name__ == "__main__":
    unittest.main()
