#!/usr/bin/env python3
"""Android adapter regressions using a fake ADB boundary; no hardware access."""

from __future__ import annotations

import subprocess
import base64
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))

from android import (  # noqa: E402
    AndroidDevice, AndroidError, AndroidControlError, AndroidObservationDeadline, AndroidObservationTransient,
    OBSERVER_PACKAGE, CONTROL_COMPONENT, Selector, parse_ui,
)


BOOT = "12345678-1234-5678-1234-567812345678"
XML = ('<?xml version="1.0"?><hierarchy rotation="0">'
       '<node text="Mute" resource-id="example.app:id/mute" content-desc="Mute alert" '
       'package="example.app" class="android.widget.Button" enabled="true" '
       'clickable="true" checked="false" selected="false" bounds="[10,20][110,80]" />'
       '</hierarchy>')
FOREGROUND = "mResumedActivity: ActivityRecord{abc u0 example.app/.MainActivity t10}"
PNG = b"\x89PNG\r\n\x1a\nfixtureIEND\xaeB`\x82"


class FakeAdb:
    def __init__(self):
        self.calls = []
        self.remote_files = {}
        self.devices = "List of devices attached\ntest-device device product:fixture\n"
        self.xml = XML
        self.boots = [BOOT]
        self.foregrounds = [FOREGROUND]
        self.uptimes = ["20.00 10.00", "20.25 10.00"]
        self.dump_status = b"UI hierchary dumped to: "
        self.dump_writes = True
        self.fail_args = None
        self.timeout_args = None
        self.png = PNG
        self.observer_version = "1.1"
        self.observer_code = "2"
        self.observer_path = "/data/app/~~fixture/org.v1simple.observer-fixture/base.apk"
        self.observer_hash = "a" * 64
        self.observer_overrides = {}
        self.observer_timeout = False
        self.observer_sequence = []
        self.observer_hashes = []
        self.control_overrides = {}
        self.control_timeout = False
        self.screen_timeout = "2147483647"
        self.screen_timeout_noop = False

    def __call__(self, command, **kwargs):
        self.calls.append((command, kwargs))
        if command[1:3] == ["-s", "test-device"]:
            args = command[3:]
        else:
            args = command[1:]
        if args == self.timeout_args:
            raise subprocess.TimeoutExpired(command, kwargs["timeout"])
        if args == self.fail_args:
            return SimpleNamespace(returncode=1, stdout=b"", stderr=b"private device output")
        output = b""
        if args == ["devices", "-l"]:
            output = self.devices.encode()
        elif args == ["shell", "cat", "/proc/sys/kernel/random/boot_id"]:
            output = self.boots[0].encode()
            if len(self.boots) > 1:
                self.boots.pop(0)
        elif args == ["shell", "cat", "/proc/uptime"]:
            output = self.uptimes[0].encode()
            if len(self.uptimes) > 1:
                self.uptimes.pop(0)
        elif args == ["shell", "dumpsys", "activity", "activities"]:
            output = self.foregrounds[0].encode()
            if len(self.foregrounds) > 1:
                self.foregrounds.pop(0)
        elif args[:3] == ["shell", "rm", "-f"]:
            self.remote_files.pop(args[3], None)
        elif args[:3] == ["shell", "uiautomator", "dump"]:
            if self.dump_writes:
                self.remote_files[args[3]] = self.xml.encode()
            output = self.dump_status + args[3].encode()
        elif args[:2] == ["shell", "cat"]:
            if args[2] not in self.remote_files:
                return SimpleNamespace(returncode=1, stdout=b"", stderr=b"missing")
            output = self.remote_files[args[2]]
        elif args[:3] == ["shell", "dumpsys", "package"]:
            if args[3] == OBSERVER_PACKAGE:
                output = f"versionCode={self.observer_code}\nversionName={self.observer_version}\n".encode()
            else:
                output = b"Package [example.app]:\n versionCode=42 minSdk=24\n versionName=1.2\n"
        elif args == ["shell", "pm", "path", OBSERVER_PACKAGE]:
            output = ("package:" + self.observer_path).encode()
        elif args[:2] == ["shell", "sha256sum"]:
            if self.observer_hashes:
                self.observer_hash = self.observer_hashes.pop(0)
            output = (self.observer_hash + "  " + self.observer_path).encode()
        elif args[:3] == ["shell", "am", "instrument"]:
            if args[-1] == CONTROL_COMPONENT:
                if self.control_timeout:
                    raise subprocess.TimeoutExpired(command, kwargs["timeout"])
                fields = {"request": args[args.index("request") + 1], "control_protocol": "2",
                          "control_version": "1.1", "control_action": args[args.index("action") + 1],
                          "device_start_ns": "20300000000", "before_ns": "20320000000",
                          "action_start_ns": "20330000000", "action_end_ns": "20340000000",
                          "device_end_ns": "20350000000", "action_attempted": "true", "accepted": "true",
                          "target_base64": args[args.index("target_base64") + 1],
                          "target_enabled": "true", "target_visible": "true", "target_clickable": "true",
                          "target_long_clickable": "true" if 'long-clickable="true"' in self.xml else "false"}
                fields.update(self.control_overrides)
                finish_code = 0 if fields.get("control_error") else -1
                output = ("\n".join("INSTRUMENTATION_RESULT: " + key + "=" + value for key, value in fields.items())
                          + f"\nINSTRUMENTATION_CODE: {finish_code}\n").encode()
                return SimpleNamespace(returncode=0, stdout=output, stderr=b"")
            if self.observer_timeout:
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])
            fields = {"request": args[args.index("request") + 1], "observer_protocol": "1",
                      "observer_version": "1.1", "device_start_ns": "20100000000",
                      "device_end_ns": "20200000000", "node_count": str(self.xml.count("<node")),
                      "xml_base64": base64.b64encode(self.xml.encode()).decode()}
            fields.update(self.observer_overrides)
            if self.observer_sequence:
                fields.update(self.observer_sequence.pop(0))
            finish_code = 0 if fields.get("observer_error") else -1
            output = ("\n".join("INSTRUMENTATION_RESULT: " + key + "=" + value for key, value in fields.items())
                      + f"\nINSTRUMENTATION_CODE: {finish_code}\n").encode()
        elif args == ["shell", "settings", "get", "system", "screen_off_timeout"]:
            output = self.screen_timeout.encode()
        elif args[:5] == ["shell", "settings", "put", "system", "screen_off_timeout"]:
            if not self.screen_timeout_noop:
                self.screen_timeout = args[5]
        elif args[:4] == ["shell", "cmd", "package", "resolve-activity"]:
            output = b"priority=0\nexample.app/.MainActivity\n"
        elif args[:3] == ["shell", "am", "start"]:
            output = b"Starting: Intent\nStatus: ok\n"
        elif args[:2] == ["shell", "getprop"]:
            output = {"ro.product.model": b"Test tablet", "ro.build.version.release": b"15",
                      "ro.build.version.sdk": b"35"}[args[2]]
        elif args == ["exec-out", "screencap", "-p"]:
            output = self.png
        elif args[:3] not in (["shell", "input", "tap"], ["shell", "input", "swipe"], ["shell", "input", "keyevent"],
                             ["shell", "am", "force-stop"]):
            raise AssertionError(f"unexpected fake ADB command: {command}")
        return SimpleNamespace(returncode=0, stdout=output, stderr=b"")


class AndroidTests(unittest.TestCase):
    def setUp(self):
        self.fake = FakeAdb()
        self.device = AndroidDevice.select("test-device", runner=self.fake)

    def args(self):
        return [command[3:] for command, _kwargs in self.fake.calls if command[1:3] == ["-s", "test-device"]]

    def test_requires_explicit_serial_and_bounded_timeout(self):
        for serial in ("", "-device", "two devices"):
            with self.assertRaises(ValueError):
                AndroidDevice(serial, runner=self.fake)
        for timeout in (0, -1, float("inf"), float("nan")):
            with self.assertRaises(ValueError):
                AndroidDevice("test-device", runner=self.fake, timeout_s=timeout)
        for _command, kwargs in self.fake.calls:
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 15)
            self.assertNotIn("shell", kwargs)

    def test_rejects_missing_unauthorized_offline_and_duplicate_selected_device(self):
        for listing in ("", "test-device unauthorized", "test-device offline",
                        "test-device device\ntest-device device"):
            self.fake.devices = "List of devices attached\n" + listing
            with self.assertRaises(AndroidError):
                AndroidDevice.select("test-device", runner=self.fake)

    def test_explicit_serial_disambiguates_other_devices(self):
        self.fake.devices += "another-device device\n"
        self.assertEqual(AndroidDevice.select("test-device", runner=self.fake).serial, "test-device")

    def test_info_package_and_app_lifecycle_are_pinned(self):
        info = self.device.info()
        self.assertEqual((info.sdk, info.model, info.boot_id), (35, "Test tablet", BOOT))
        package = self.device.package_info("example.app")
        self.assertEqual((package.version_name, package.version_code), ("1.2", "42"))
        self.device.launch("example.app")
        self.device.force_stop("example.app")
        self.assertIn(["shell", "am", "start", "-W", "-n", "example.app/.MainActivity"], self.args())
        for package in ("example.app;reboot", "example app", "-a", "example.app/Activity"):
            with self.assertRaises(ValueError):
                self.device.launch(package)

    def test_snapshot_is_fresh_bounded_and_cleans_remote_file(self):
        snapshot = self.device.snapshot()
        self.assertEqual(snapshot.boot_id, BOOT)
        self.assertEqual(snapshot.foreground_activity, "example.app/.MainActivity")
        self.assertLessEqual(snapshot.host_start_ns, snapshot.host_end_ns)
        self.assertEqual((snapshot.device_uptime_before_s, snapshot.device_uptime_after_s), (20, 20.25))
        self.assertEqual(snapshot.select_unique(Selector(resource_id="example.app:id/mute")).center, (60, 50))
        self.assertEqual(self.fake.remote_files, {})
        args = self.args()
        dump_index = next(index for index, value in enumerate(args) if value[:3] == ["shell", "uiautomator", "dump"])
        remote = args[dump_index][3]
        self.assertEqual(args[dump_index - 1], ["shell", "rm", "-f", remote])
        self.assertEqual(args[-1], ["shell", "rm", "-f", remote])
        self.device.snapshot()
        paths = [value[3] for value in self.args() if value[:3] == ["shell", "uiautomator", "dump"]]
        self.assertEqual(len(set(paths)), 2)

    def test_failed_dump_never_reuses_old_xml(self):
        self.fake.remote_files["/sdcard/window_dump.xml"] = XML.encode()
        self.fake.dump_writes = False
        with self.assertRaises(AndroidError):
            self.device.snapshot()
        self.assertEqual(set(self.fake.remote_files), {"/sdcard/window_dump.xml"})

    def test_dump_status_failure_does_not_read_xml_and_still_cleans(self):
        self.fake.dump_status = b"ERROR: null root node"
        with self.assertRaisesRegex(AndroidError, "fresh hierarchy"):
            self.device.snapshot()
        self.assertEqual(self.fake.remote_files, {})
        self.assertFalse(any(value[:2] == ["shell", "cat"] and value[2].endswith(".xml") for value in self.args()))

    def test_reboot_and_uptime_rollback_reject_observation(self):
        cases = (("boots", [BOOT, "87654321-1234-5678-1234-567812345678"]),
                 ("uptimes", ["20 0", "19 0"]))
        for attribute, values in cases:
            with self.subTest(attribute=attribute):
                fake = FakeAdb()
                setattr(fake, attribute, values)
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake).snapshot()
                self.assertEqual(fake.remote_files, {})

    def test_semantic_selection_rejects_empty_missing_and_ambiguous(self):
        snapshot = self.device.snapshot()
        for selector in (Selector(), Selector(text="Absent")):
            with self.assertRaises(AndroidError):
                snapshot.select_unique(selector)
        self.fake.xml = XML.replace("</hierarchy>", XML[XML.index("<node"):XML.index("</hierarchy>")] + "</hierarchy>")
        with self.assertRaisesRegex(AndroidError, "2 nodes"):
            self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:3] == ["shell", "input", "tap"] for value in self.args()))

    def test_tap_redumps_instead_of_using_previous_node_coordinates(self):
        self.device.snapshot()
        self.fake.xml = XML.replace("[10,20][110,80]", "[100,200][200,300]")
        action = self.device.tap(Selector(text="Mute", package="example.app"))
        self.assertEqual(action.node.center, (150, 250))
        self.assertEqual(self.args()[-1], ["shell", "input", "tap", "150", "250"])
        self.assertEqual(sum(value[:3] == ["shell", "uiautomator", "dump"] for value in self.args()), 2)

    def test_bounded_hold_uses_fresh_semantic_coordinates(self):
        self.device.long_press(Selector(text="Mute"), duration_ms=900)
        self.assertEqual(self.args()[-1], ["shell", "input", "swipe", "60", "50", "60", "50", "900"])
        count = len(self.fake.calls)
        for value in (-1, 0, 5001, True, 1.5):
            with self.assertRaises(ValueError):
                self.device.long_press(Selector(text="Mute"), duration_ms=value)
        self.assertEqual(count, len(self.fake.calls))

    def test_long_press_rejects_stale_disabled_or_ambiguous_targets(self):
        self.device.snapshot()
        self.fake.xml = XML.replace("[10,20][110,80]", "[100,200][200,300]")
        self.device.long_press(Selector(text="Mute"))
        self.assertEqual(self.args()[-1], ["shell", "input", "swipe", "150", "250", "150", "250", "900"])
        delivered = sum(value[:3] == ["shell", "input", "swipe"] for value in self.args())
        for xml in (XML.replace('enabled="true"', 'enabled="false"'),
                    XML.replace('</hierarchy>', XML[XML.index('<node'):XML.index('</hierarchy>')] + '</hierarchy>')):
            self.fake.xml = xml
            with self.assertRaises(AndroidError):
                self.device.long_press(Selector(text="Mute"))
        self.assertEqual(sum(value[:3] == ["shell", "input", "swipe"] for value in self.args()), delivered)

    def test_tap_rejects_disabled_not_clickable_and_empty_bounds(self):
        for old, new in (("enabled=\"true\"", "enabled=\"false\""),
                         ("clickable=\"true\"", "clickable=\"false\""),
                         ("[10,20][110,80]", "[10,20][10,20]")):
            self.fake.xml = XML.replace(old, new)
            with self.assertRaises(AndroidError):
                self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:3] == ["shell", "input", "tap"] for value in self.args()))

    def test_preference_label_can_explicitly_target_nearest_clickable_ancestor(self):
        label = ('<node text="General" enabled="true" clickable="false" '
                 'bounds="[20,20][100,40]"/>')
        self.fake.xml = XML.replace('/></hierarchy>', '>' + label + '</node></hierarchy>')
        with self.assertRaises(AndroidError):
            self.device.tap(Selector(text="General"))
        action = self.device.tap(Selector(text="General"), clickable_ancestor=True)
        self.assertEqual(action.node.text, "Mute")
        self.assertEqual(action.matched_node.text, "General")
        self.assertEqual(action.matched_node.parent_index, 0)
        self.assertEqual(self.args()[-1], ["shell", "input", "tap", "60", "50"])
        self.fake.xml = self.fake.xml.replace('enabled="true"', 'enabled="false"', 1)
        with self.assertRaises(AndroidError):
            self.device.tap(Selector(text="General"), clickable_ancestor=True)

    def test_invalid_xml_and_bounds_fail_without_tapping(self):
        for xml in ("not XML", "<node/>", "<hierarchy/>", XML.replace("[10,20][110,80]", "bad"),
                    XML.replace("[10,20][110,80]", "[10,20][1,2]")):
            with self.assertRaises(AndroidError):
                parse_ui(xml)

    def test_subprocess_timeout_and_errors_do_not_echo_private_output(self):
        self.fake.timeout_args = ["shell", "am", "force-stop", "example.app"]
        with self.assertRaisesRegex(AndroidError, "deadline"):
            self.device.force_stop("example.app")
        self.fake.timeout_args = None
        self.fake.fail_args = ["shell", "am", "force-stop", "example.app"]
        with self.assertRaises(AndroidError) as caught:
            self.device.force_stop("example.app")
        self.assertNotIn("private device output", str(caught.exception))

    def test_single_snapshot_deadline_is_not_reset_for_each_command(self):
        now = [0]
        def advancing(command, **kwargs):
            result = self.fake(command, **kwargs)
            now[0] += 2_000_000_000
            return result
        device = AndroidDevice("test-device", runner=advancing, timeout_s=3,
                               clock_ns=lambda: now[0])
        with self.assertRaisesRegex(AndroidError, "deadline"):
            device.snapshot()
        timeouts = [kwargs["timeout"] for _command, kwargs in self.fake.calls][-2:]
        self.assertEqual(timeouts, [3, 1])

    def test_screenshot_is_atomic_and_failure_preserves_prior_file(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "screen.png"
            result = self.device.screenshot(path)
            self.assertEqual(path.read_bytes(), PNG)
            self.assertEqual(result["path"], str(path))
            self.fake.png = PNG[:-1]
            with self.assertRaises(AndroidError):
                self.device.screenshot(path)
            self.assertEqual(path.read_bytes(), PNG)
            self.assertEqual(list(Path(directory).iterdir()), [path])

    def observer(self, **kwargs):
        return AndroidDevice("test-device", runner=self.fake, observation_backend="observer", **kwargs)

    def semantic_device(self):
        self.fake.xml = XML.replace('clickable="true"', 'clickable="true" long-clickable="true"')
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        return self.observer(observer_apk_sha256="a" * 64)

    def control_calls(self):
        return [value for value in self.args() if value[-1:] == [CONTROL_COMPONENT]]

    def test_semantic_long_click_is_explicit_single_dispatch_with_exact_target_and_receipt(self):
        device = self.semantic_device()
        result = device.semantic_long_click(Selector(resource_id="example.app:id/mute"))
        self.assertEqual(result.input_method, "semantic_long_click")
        self.assertEqual(len(self.control_calls()), 1)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))
        receipt = result.control_receipt
        self.assertTrue(receipt["accepted"])
        self.assertTrue(receipt["action_attempted"])
        self.assertEqual(receipt["target_resource_id"], "example.app:id/mute")
        self.assertEqual(receipt["observer_apk_sha256"], "a" * 64)
        self.assertLessEqual(result.snapshot.host_end_ns, result.host_start_ns)
        self.assertLessEqual(result.host_start_ns, result.host_end_ns)
        self.assertEqual(receipt["action_start_ns"], 20330000000)
        self.assertTrue(all(isinstance(value, (str, int, bool)) for value in receipt.values()))

    def test_semantic_target_text_is_only_sent_as_bounded_base64_not_remote_shell_text(self):
        device = self.semantic_device()
        private_text = "Mute $(`a`) ' &quot; quote"
        self.fake.xml = self.fake.xml.replace('text="Mute"', 'text="' + private_text + '"')
        result = device.semantic_long_click(Selector(resource_id="example.app:id/mute"))
        command = self.control_calls()[0]
        encoded = command[command.index("target_base64") + 1]
        decoded = json.loads(base64.b64decode(encoded))
        self.assertEqual(decoded["text"], result.node.text)
        self.assertFalse(any("$(`a`)" in argument for argument in command))

    def test_semantic_control_refuses_wrong_backend_or_nonactionable_ambiguous_foreign_node(self):
        with self.assertRaisesRegex(AndroidError, "explicit observer"):
            self.device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])
        for old, new in (('long-clickable="true"', 'long-clickable="false"'),
                         ('enabled="true"', 'enabled="false"'),
                         ('clickable="true"', 'clickable="true" visible-to-user="false"'),
                         ('package="example.app"', 'package="other.app"')):
            with self.subTest(new=new):
                device = self.semantic_device()
                self.fake.xml = self.fake.xml.replace(old, new)
                with self.assertRaises(AndroidError):
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(self.control_calls(), [])
        device = self.semantic_device()
        second = self.fake.xml[self.fake.xml.index("<node"):self.fake.xml.index("</hierarchy>")]
        self.fake.xml = self.fake.xml.replace("</hierarchy>", second.replace('text="Mute"', 'text="Other"') + "</hierarchy>")
        with self.assertRaisesRegex(AndroidError, "ambiguous"):
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])

    def test_semantic_controller_rejection_and_false_acceptance_never_fall_back_or_retry(self):
        device = self.semantic_device()
        self.fake.control_overrides = {"control_error": "target_changed", "action_attempted": "false", "accepted": "unknown"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(caught.exception.control_receipt["control_error"], "target_changed")
        self.assertEqual(len(self.control_calls()), 1)
        self.fake.calls.clear()
        device = self.semantic_device()
        self.fake.control_overrides = {"accepted": "false"}
        result = device.semantic_long_click(Selector(text="Mute"))
        self.assertFalse(result.control_receipt["accepted"])
        self.assertEqual(len(self.control_calls()), 1)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_uncertain_timeout_stops_only_helper_and_never_redispatches(self):
        device = self.semantic_device()
        self.fake.control_timeout = True
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(caught.exception.control_receipt["input_method"], "semantic_long_click")
        self.assertEqual(len(self.control_calls()), 1)
        self.assertEqual(self.args()[-1], ["shell", "am", "force-stop", OBSERVER_PACKAGE])
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_invalid_nonce_protocol_target_or_clock_is_not_retried(self):
        for overrides in ({"request": "0" * 32}, {"control_protocol": "1"}, {"control_action": "click"},
                          {"target_base64": base64.b64encode(b"{}").decode()},
                          {"target_long_clickable": "false"}, {"action_attempted": "false"},
                          {"action_start_ns": "20390000000"}, {"device_end_ns": "22000000000"}):
            with self.subTest(overrides=overrides):
                self.fake = FakeAdb()
                device = self.semantic_device()
                self.fake.control_overrides = overrides
                with self.assertRaises(AndroidControlError):
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(len(self.control_calls()), 1)
                self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_invalid_control_response_retains_private_raw_but_admits_only_host_identity(self):
        device = self.semantic_device()
        self.fake.control_overrides = {"request": "0" * 32, "accepted": "true"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        error = caught.exception
        self.assertFalse(error.control_receipt["response_admitted"])
        self.assertNotIn("accepted", error.control_receipt)
        self.assertNotEqual(error.control_receipt["request"], "0" * 32)
        self.assertIn("INSTRUMENTATION_RESULT: accepted=true", error.raw_control_response)
        self.assertEqual(error.node.resource_id, "example.app:id/mute")
        self.assertLessEqual(error.snapshot.host_end_ns, error.host_start_ns)
        self.assertLessEqual(error.host_start_ns, error.host_end_ns)
        self.assertNotIn(error.raw_control_response, str(error))

    def test_semantic_only_pre_input_transient_read_can_retry_then_one_controller_dispatch(self):
        device = self.semantic_device()
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        with patch("android.time.sleep"):
            result = device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(len(self.control_calls()), 1)
        self.assertEqual([row["code"] for row in result.observation_retries], ["root_unavailable"])
        self.assertTrue(all(row["host_end_ns"] <= result.host_start_ns for row in result.observation_retries))

    def test_semantic_changed_boot_before_dispatch_never_calls_controller(self):
        device = self.semantic_device()
        self.fake.boots = [BOOT, BOOT, "87654321-1234-5678-1234-567812345678"]
        with self.assertRaisesRegex(AndroidError, "session changed"):
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])

    def test_semantic_click_accepts_clickable_not_long_clickable_target_and_records_distinct_action(self):
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        result = self.observer().semantic_click(Selector(resource_id="example.app:id/mute"))
        self.assertEqual(result.input_method, "semantic_click")
        self.assertEqual(result.control_receipt["control_action"], "click")
        self.assertEqual(result.control_receipt["target_clickable"], "true")
        self.assertEqual(result.control_receipt["target_long_clickable"], "false")
        self.assertEqual(len(self.control_calls()), 1)
        call = self.control_calls()[0]
        self.assertEqual(call[call.index("action") + 1], "click")
        self.assertEqual(call[call.index("control_protocol") + 1], "2")
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_click_rejects_nonclickable_long_clickable_node_without_dispatch(self):
        device = self.semantic_device()
        self.fake.xml = self.fake.xml.replace('clickable="true" long', 'clickable="false" long')
        with self.assertRaises(AndroidError):
            device.semantic_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])

    def test_old_long_click_only_helper_is_rejected_before_any_click_dispatch(self):
        self.fake.observer_version, self.fake.observer_code = "1.0", "1"
        with self.assertRaisesRegex(AndroidError, "version"):
            self.observer().semantic_click(Selector(text="Mute"))
        self.assertFalse(any("instrument" in value or "input" in value for value in self.args()))

    def test_semantic_click_rejection_timeout_or_wrong_action_never_falls_back(self):
        for overrides, timeout in (({"accepted": "false"}, False),
                                   ({"control_error": "target_not_actionable", "action_attempted": "false"}, False),
                                   ({"control_action": "long_click"}, False), ({}, True)):
            with self.subTest(overrides=overrides, timeout=timeout):
                self.fake = FakeAdb()
                self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
                self.fake.control_overrides, self.fake.control_timeout = overrides, timeout
                if overrides == {"accepted": "false"}:
                    result = self.observer().semantic_click(Selector(text="Mute"))
                    self.assertFalse(result.control_receipt["accepted"])
                else:
                    with self.assertRaises(AndroidControlError) as caught:
                        self.observer().semantic_click(Selector(text="Mute"))
                    self.assertEqual(caught.exception.control_receipt["input_method"], "semantic_click")
                self.assertEqual(len(self.control_calls()), 1)
                self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_helper_identity_changes_are_fatal_before_and_after_single_action(self):
        for hashes, dispatched in ((["a" * 64, "b" * 64], 0), (["a" * 64, "a" * 64, "b" * 64], 1)):
            with self.subTest(dispatched=dispatched):
                self.fake = FakeAdb()
                device = self.semantic_device()
                self.fake.observer_hashes = hashes
                with self.assertRaises(AndroidError) as caught:
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(len(self.control_calls()), dispatched)
                if dispatched:
                    self.assertIsInstance(caught.exception, AndroidControlError)
                    self.assertEqual(caught.exception.control_receipt["action_attempted"], "true")

    def test_observer_backend_returns_full_request_matched_hierarchy_and_exact_apk_identity(self):
        snapshot = self.observer(observer_apk_sha256="a" * 64).snapshot()
        self.assertEqual(snapshot.raw_xml, XML)
        self.assertEqual(snapshot.observation_backend, "observer")
        self.assertEqual(snapshot.observer_apk_sha256, "a" * 64)
        self.assertEqual((snapshot.observer_protocol, snapshot.observer_version), ("1", "1.1"))
        self.assertEqual((snapshot.device_observation_start_ns, snapshot.device_observation_end_ns),
                         (20100000000, 20200000000))
        self.assertFalse(any(value[:2] == ["shell", "uiautomator"] for value in self.args()))
        self.assertFalse(any(value[:3] == ["shell", "rm", "-f"] for value in self.args()))

    def test_observer_rejects_stale_partial_protocol_error_and_out_of_bounds_results(self):
        cases = ({"request": "0" * 32}, {"observer_protocol": "2"},
                 {"observer_error": "observation_failed"}, {"xml_base64": "not base64"},
                 {"node_count": "2"}, {"device_start_ns": "21000000000", "device_end_ns": "22000000000"},
                 {"xml_base64": base64.b64encode(b"x" * 196609).decode()})
        for overrides in cases:
            with self.subTest(keys=tuple(overrides)):
                fake = FakeAdb()
                fake.observer_overrides = overrides
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake, observation_backend="observer").snapshot()
                self.assertFalse(any("uiautomator" in command for command, _kwargs in fake.calls))

    def test_observer_version_hash_and_owned_apk_path_are_fail_closed(self):
        for attribute, value in (("observer_version", "2.0"), ("observer_code", "3"),
                                 ("observer_path", "/data/app/example.app-fixture/base.apk"),
                                 ("observer_path", "/data/app/../org.v1simple.observer-fixture/base.apk")):
            with self.subTest(attribute=attribute, value=value):
                fake = FakeAdb()
                setattr(fake, attribute, value)
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake, observation_backend="observer").snapshot()
                self.assertFalse(any("instrument" in command for command, _kwargs in fake.calls))
        with self.assertRaisesRegex(AndroidError, "selected build"):
            self.observer(observer_apk_sha256="b" * 64).snapshot()

    def test_observer_timeout_stops_only_owned_helper_and_never_retries_action(self):
        self.fake.observer_timeout = True
        with self.assertRaises(AndroidError):
            self.observer().tap(Selector(text="Mute"))
        self.assertEqual(self.args()[-1], ["shell", "am", "force-stop", OBSERVER_PACKAGE])
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_hidden_or_offscreen_observer_nodes_cannot_receive_input(self):
        for xml in (XML.replace('enabled="true"', 'enabled="true" visible-to-user="false"'),
                    XML.replace("[10,20][110,80]", "[-10,20][110,80]")):
            self.fake.xml = xml
            with self.assertRaises(AndroidError):
                self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_snapshot_centrally_retries_transient_without_inventing_an_observation(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
        device = self.observer(observer_apk_sha256="a" * 64)
        with patch("android.time.sleep"):
            snapshot = device.snapshot()
        self.assertEqual(snapshot.raw_xml, XML)
        self.assertEqual([row["code"] for row in snapshot.observation_retries], ["root_unavailable"])
        self.assertEqual(snapshot.boot_id, BOOT)
        self.assertEqual(snapshot.observer_apk_sha256, "a" * 64)
        self.assertEqual(sum("instrument" in value for value in self.args()), 2)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_foreground_transition_is_reread_as_one_fresh_complete_snapshot(self):
        other = FOREGROUND.replace(".MainActivity", ".OtherActivity")
        self.fake.foregrounds = [FOREGROUND, other, other, other]
        self.fake.uptimes = ["20.00 0", "20.05 0", "20.10 0", "20.25 0"]
        with patch("android.time.sleep"):
            snapshot = self.device.snapshot()
        self.assertEqual(snapshot.foreground_activity, "example.app/.OtherActivity")
        self.assertEqual([row["code"] for row in snapshot.observation_retries], ["foreground_changed"])
        self.assertEqual(snapshot.raw_xml, XML)

    def test_tap_and_hold_retry_only_pre_input_reads_and_dispatch_once(self):
        for hold in (False, True):
            with self.subTest(hold=hold):
                fake = FakeAdb()
                fake.observer_sequence = [{"observer_error": "root_unavailable"},
                                          {"observer_error": "hierarchy_changed"}, {}]
                fake.uptimes = ["20.00 0"] * 3 + ["20.25 0"]
                device = AndroidDevice("test-device", runner=fake, observation_backend="observer")
                with patch("android.time.sleep"):
                    result = (device.long_press(Selector(text="Mute")) if hold
                              else device.tap(Selector(text="Mute")))
                commands = [command[3:] for command, _kwargs in fake.calls]
                inputs = [value for value in commands if value[:2] == ["shell", "input"]]
                self.assertEqual(inputs, [["shell", "input", "swipe", "60", "50", "60", "50", "900"]]
                                 if hold else [["shell", "input", "tap", "60", "50"]])
                self.assertEqual([row["code"] for row in result.observation_retries],
                                 ["root_unavailable", "hierarchy_changed"])
                self.assertTrue(all(row["host_start_ns"] <= row["host_end_ns"] <= result.host_start_ns
                                    for row in result.observation_retries))
                self.assertEqual(sum("instrument" in value for value in commands), 3)
                self.assertEqual(commands[-1], inputs[0])

    def test_uncertain_input_failure_is_never_redispatched(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
        self.fake.timeout_args = ["shell", "input", "tap", "60", "50"]
        with patch("android.time.sleep"), self.assertRaises(AndroidError):
            self.observer().tap(Selector(text="Mute"))
        self.assertEqual(sum(value == self.fake.timeout_args for value in self.args()), 1)
        self.assertEqual(self.args()[-1], self.fake.timeout_args)

    def test_permanent_protocol_failure_after_transient_never_dispatches_input(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {"observer_protocol": "2"}]
        self.fake.uptimes = ["20.00 0"] * 2
        with patch("android.time.sleep"), self.assertRaises(AndroidError) as caught:
            self.observer().tap(Selector(text="Mute"))
        self.assertNotIsInstance(caught.exception, AndroidObservationTransient)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))
        self.assertEqual(sum("instrument" in value for value in self.args()), 2)

    def test_boot_and_exact_helper_identity_cannot_change_between_pre_input_reads(self):
        for changed in ("boot", "hash"):
            with self.subTest(changed=changed):
                fake = FakeAdb()
                fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
                fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
                if changed == "boot":
                    fake.boots = [BOOT, BOOT, "87654321-1234-5678-1234-567812345678"]
                else:
                    fake.observer_hashes = ["a" * 64, "b" * 64]
                device = AndroidDevice("test-device", runner=fake, observation_backend="observer")
                with patch("android.time.sleep"), self.assertRaisesRegex(AndroidError, "identity changed"):
                    device.tap(Selector(text="Mute"))
                self.assertFalse(any("input" in command for command, _kwargs in fake.calls))

    def test_reboot_during_transient_read_is_permanent(self):
        self.fake.observer_overrides = {"observer_error": "root_unavailable"}
        self.fake.boots = [BOOT, "87654321-1234-5678-1234-567812345678"]
        with self.assertRaises(AndroidError) as caught:
            self.observer().snapshot()
        self.assertNotIsInstance(caught.exception, AndroidObservationTransient)

    def test_outer_snapshot_deadline_clips_every_read_and_expired_deadline_starts_none(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, clock_ns=lambda: 10_000_000_000)
        device.snapshot(deadline_ns=12_000_000_000)
        # The independent rm cleanup has its own allowance; all observation commands share the outer bound.
        for command, kwargs in fake.calls[:-1]:
            self.assertLessEqual(kwargs["timeout"], 2)
        count = len(fake.calls)
        with self.assertRaises(AndroidObservationDeadline) as caught:
            device.snapshot(deadline_ns=10_000_000_000)
        self.assertEqual(caught.exception.code, "expired_first_read")
        self.assertEqual(len(fake.calls), count)

    def test_insufficient_observer_budget_has_narrow_type_before_instrumentation_starts(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                               clock_ns=lambda: 10_000_000_000)
        with self.assertRaises(AndroidObservationDeadline) as caught:
            device.snapshot(deadline_ns=11_000_000_000)
        self.assertEqual(caught.exception.code, "insufficient_observer_budget")
        self.assertFalse(any("instrument" in command or "input" in command for command, _kwargs in fake.calls))

    def test_identity_protocol_and_adb_failures_are_not_observation_budget_results(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                               observer_apk_sha256="b" * 64, clock_ns=lambda: 10_000_000_000)
        with self.assertRaises(AndroidError) as caught:
            device.snapshot(deadline_ns=11_000_000_000)
        self.assertNotIsInstance(caught.exception, AndroidObservationDeadline)
        for overrides, timeout in (({"observer_protocol": "2"}, False), ({}, True)):
            fake = FakeAdb()
            fake.observer_overrides = overrides
            fake.observer_timeout = timeout
            device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                                   clock_ns=lambda: 10_000_000_000)
            with self.assertRaises(AndroidError) as caught:
                device.snapshot(deadline_ns=20_000_000_000)
            self.assertNotIsInstance(caught.exception, AndroidObservationDeadline)

    def test_transient_pre_input_reads_do_not_reset_operation_deadline(self):
        fake = FakeAdb()
        fake.observer_overrides = {"observer_error": "root_unavailable"}
        now = [10_000_000_000]

        def advancing_runner(command, **kwargs):
            result = fake(command, **kwargs)
            now[0] += 500_000_000
            return result

        device = AndroidDevice("test-device", runner=advancing_runner, timeout_s=5,
                               observation_backend="observer", clock_ns=lambda: now[0])
        with patch("android.time.sleep"), self.assertRaisesRegex(AndroidError, "deadline"):
            device.tap(Selector(text="Mute"))
        self.assertLessEqual(now[0], 15_000_000_000)
        self.assertFalse(any("input" in command for command, _kwargs in fake.calls))

    def test_screen_timeout_and_wake_are_narrow_and_restore_never_value(self):
        self.assertEqual(self.device.screen_timeout_ms(), 2147483647)
        self.assertEqual(self.device.set_screen_timeout_ms(1800000), 1800000)
        self.assertEqual(self.device.set_screen_timeout_ms(2147483647), 2147483647)
        self.assertEqual(self.device.set_screen_timeout_ms(0), 0)
        self.device.wake()
        self.assertEqual(self.args()[-1], ["shell", "input", "keyevent", "224"])
        writes = [value for value in self.args() if value[:3] == ["shell", "settings", "put"]]
        self.assertEqual(len(writes), 3)
        self.assertTrue(all(value[3:5] == ["system", "screen_off_timeout"] for value in writes))
        for value in (-1, 2147483648, True, 1.5, "1000"):
            with self.assertRaises(ValueError):
                self.device.set_screen_timeout_ms(value)
        for raw in ("null", "-1", "01", "2147483648", "1.5"):
            self.fake.screen_timeout = raw
            with self.assertRaises(AndroidError):
                self.device.screen_timeout_ms()

    def test_timeout_setting_uncertain_write_or_wrong_readback_is_never_retried(self):
        write = ["shell", "settings", "put", "system", "screen_off_timeout", "1800000"]
        self.fake.timeout_args = write
        with self.assertRaises(AndroidError):
            self.device.set_screen_timeout_ms(1800000)
        self.assertEqual(self.args(), [write])
        self.fake.calls.clear()
        self.fake.timeout_args = None
        self.fake.screen_timeout_noop = True
        with self.assertRaisesRegex(AndroidError, "independent readback"):
            self.device.set_screen_timeout_ms(1800000)
        self.assertEqual(self.args(), [write, ["shell", "settings", "get", "system", "screen_off_timeout"]])


if __name__ == "__main__":
    unittest.main()
