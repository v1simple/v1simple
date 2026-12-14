"""Phone admission controls using parsed Android trees and local recovery files."""
import json
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from android import (AndroidInfo, AndroidObservationDeadline, AndroidReadTimeout,
                     OBSERVER_VERSION, UiSnapshot, parse_ui)
from behavior_state import Incomplete
import jbv1 as j


MAIN = j.PACKAGE + "/.MainActivity"
LIVE = j.PACKAGE + "/.V1Screen"
LAUNCHER = "com.zui.launcher/.drawer.DrawerLauncher"
OTHER = "example.other/.MainActivity"
BOOT = "11111111-2222-4333-8444-555555555555"
OBSERVER = "a" * 64
BUILD = ("2026.11.30", "2026113000")


def tree(activity=MAIN, *, count=1, boot=BOOT, observer=OBSERVER):
    start = time.monotonic_ns()
    package = activity.split("/")[0]

    def node(resource, text):
        return (f'<node package="{package}" resource-id="{package}:id/{resource}" '
                f'class="android.widget.Button" text="{text}" visible-to-user="true" '
                'enabled="true" clickable="true" bounds="[0,0][120,60]"/>')

    body = node("btConnect", "Connect") * count if activity == MAIN else ""
    xml = "<hierarchy>" + (body or node("title", "Loading")) + "</hierarchy>"
    nodes = parse_ui(xml)
    end = time.monotonic_ns()
    return UiSnapshot(nodes, xml, start, end, start / 1e9, end / 1e9, activity, boot,
                      observation_backend="observer", observer_apk_sha256=observer,
                      observer_protocol="1", observer_version=OBSERVER_VERSION)


class Phone:
    """Only the expected reads and a single process operation are available."""
    observation_backend = "observer"
    observer_apk_sha256 = OBSERVER
    serial = "fixture-device"
    adb = "adb"
    timeout_s = 15

    def __init__(self, *reads, pid=None, process_boot=BOOT):
        self.reads = iter(reads)
        self.pid, self.process_boot = pid, process_boot
        self.calls, self.deadlines = [], []

    def _boot_id(self, deadline_ns=None):
        return BOOT

    def snapshot(self, *, deadline_ns=None):
        self.calls.append("snapshot")
        self.deadlines.append(deadline_ns)
        item = next(self.reads, None)
        if item is None:
            raise AssertionError("unexpected extra phone read")
        if isinstance(item, Exception):
            raise item
        return tree(**item)

    def force_stop(self, package):
        self.calls.append(("stop", package))

    def process_state(self, package, *, deadline_ns=None):
        start = time.monotonic_ns()
        self.calls.append(("state", package))
        return dict(package=package, pid=self.pid, boot_id=self.process_boot,
                    returncode=1 if self.pid is None else 0,
                    stdout="" if self.pid is None else f"{self.pid}\n", stderr="",
                    host_start_ns=start, host_end_ns=time.monotonic_ns())


class AdmissionTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.addCleanup(j.SELECTED_APP_BUILD.reset, j.SELECTED_APP_BUILD.set(BUILD))

    def test_ready_main_uses_one_startup_read(self):
        phone = Phone({})
        with patch.object(j, "startup_snapshot", wraps=j.startup_snapshot) as first:
            ui = j.wait_for_main(phone, BOOT, self.root)
        first.assert_called_once()
        self.assertTrue(j._disconnected_main(ui))
        self.assertEqual(phone.calls, ["snapshot"])

    def test_launcher_and_incomplete_main_settle_inside_one_deadline_without_input(self):
        phone = Phone(dict(activity=LAUNCHER), dict(count=0), {})
        ui = j.wait_for_main(phone, BOOT, self.root)
        self.assertTrue(j._disconnected_main(ui))
        self.assertEqual(phone.calls, ["snapshot"] * 3)
        self.assertGreater(phone.deadlines[1], ui.host_end_ns)
        self.assertEqual(phone.deadlines[1], phone.deadlines[2])

    def test_startup_timeout_retry_keeps_original_diagnostic(self):
        phone = Phone(AndroidReadTimeout("fixture observer timeout"), {})
        self.assertTrue(j._disconnected_main(j.wait_for_main(phone, BOOT, self.root)))
        self.assertEqual(phone.calls, ["snapshot", "snapshot"])
        self.assertTrue((self.root / "jbv1-startup-timeout.json").is_file())

    def test_wait_cannot_skip_a_bad_screen_or_changed_identity_to_accept_later_main(self):
        for bad in (dict(boot="reboot"), dict(activity=LIVE), dict(activity=OTHER),
                    dict(count=2), dict(observer="b" * 64)):
            with self.subTest(bad=bad), tempfile.TemporaryDirectory() as root:
                phone = Phone(dict(count=0), bad, {})
                with self.assertRaises(Incomplete):
                    j.wait_for_main(phone, BOOT, Path(root))
                self.assertEqual(phone.calls, ["snapshot", "snapshot"])

    def test_first_complete_main_must_already_have_expected_boot(self):
        phone = Phone(dict(boot="reboot"), {})
        with self.assertRaises(Incomplete):
            j.wait_for_main(phone, BOOT, self.root)
        self.assertEqual(phone.calls, ["snapshot"])

    def test_observer_deadline_ends_wait_even_if_a_later_read_would_pass(self):
        phone = Phone(dict(count=0), AndroidObservationDeadline("insufficient_observer_budget"), {})
        with self.assertRaises((Incomplete, AndroidObservationDeadline)):
            j.wait_for_main(phone, BOOT, self.root)
        self.assertEqual(phone.calls, ["snapshot", "snapshot"])

    def test_restore_does_not_extend_wait_forever_or_consume_a_sixth_read(self):
        phone = Phone(*([dict(count=0)] * 5), {})
        with self.assertRaises(Incomplete):
            j.wait_for_main(phone, BOOT, self.root, stage="restore")
        self.assertEqual(phone.calls, ["snapshot"] * 5)
        self.assertEqual(len(list(self.root.glob("jbv1-restore-preflight-*.xml"))), 5)

    def test_foreign_activity_failure_keeps_a_redacted_diagnostic_without_xml(self):
        with self.assertRaises(Incomplete):
            j.wait_for_main(Phone(dict(activity=OTHER)), BOOT, self.root)
        [receipt] = self.root.glob("jbv1-startup-preflight-*.json")
        self.assertEqual(json.loads(receipt.read_text())["foreground_activity"], "other")
        self.assertNotIn("example.other", receipt.read_text())
        self.assertFalse(list(self.root.glob("*.xml")))


class ReturnedMainTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(j.SELECTED_APP_BUILD.reset, j.SELECTED_APP_BUILD.set(BUILD))
        prior = Path(temp.name) / "07-jbv1" / "capture"
        current = Path(temp.name) / "08-jbv1-multiple-alerts" / "capture"
        for folder in (prior, current):
            (folder / "jbv1").mkdir(parents=True)
        self.prior = prior / j.RECOVERY_FILE
        self.current = current / j.RECOVERY_FILE
        self.receipt = current / "jbv1-main-handoff.json"
        self.info = AndroidInfo(Phone.serial, "fixture", "13", 33, BOOT)
        self.runner = SimpleNamespace(
            directory=current, expected={"git": "e720346", "image": "c9134a2c7"},
            args=SimpleNamespace(android_serial=Phone.serial, android_observation="observer",
                                 android_observer_apk_sha256=OBSERVER, adb="adb"),
            plan={"shared_session": {"source_child": str(prior), "admission": "cached",
                                     "fresh_readback_verified": True}})
        owner = dict(schema=1, identity=self.runner.expected, package=j.PACKAGE,
                     serial=Phone.serial, adb="adb", boot_id=BOOT, observation_backend="observer",
                     observer_apk_sha256=OBSERVER, version_name=BUILD[0], version_code=BUILD[1],
                     baseline=dict(connected=False, foreground_activity=MAIN),
                     restoration="required", stage="launch_intent")
        self.current.write_text(json.dumps(owner))
        self.returned = dict(owner, restoration="verified", restored_boot_id=BOOT, stage="restored")
        self.prior.write_text(json.dumps(self.returned))

    def test_verified_handoff_stops_only_the_observed_main_once_and_proves_exit(self):
        phone = Phone({})
        before = self.prior.read_bytes()
        j.close_returned_main(self.runner, phone, self.info)
        self.assertEqual(phone.calls, ["snapshot", ("stop", j.PACKAGE), ("state", j.PACKAGE)])
        self.assertEqual(self.prior.read_bytes(), before)
        self.assertEqual(json.loads(self.receipt.read_text())["stage"], "readback")
        self.assert_no_stop(Phone())

    def test_lost_stop_reply_leaves_intent_and_blocks_a_second_stop(self):
        phone = Phone({})

        def lost_reply(package):
            self.assertEqual(package, j.PACKAGE)
            self.assertEqual(json.loads(self.receipt.read_text())["stage"], "stop_intent")
            raise Incomplete("lost reply")

        with patch.object(phone, "force_stop", side_effect=lost_reply) as stop:
            with self.assertRaises(Incomplete):
                j.close_returned_main(self.runner, phone, self.info)
            stop.assert_called_once_with(j.PACKAGE)
        self.assert_no_stop(Phone())

    def test_first_child_nonphone_predecessor_and_launcher_are_noops(self):
        for source in (None, str(self.runner.directory.parent / "nonphone"),
                       str(self.prior.parent)):
            with self.subTest(source=source):
                self.runner.plan["shared_session"]["source_child"] = source
                phone = Phone(dict(activity=LAUNCHER)) if source == str(self.prior.parent) else Phone()
                j.close_returned_main(self.runner, phone, self.info)
                self.assertEqual(phone.calls, ["snapshot"] if source == str(self.prior.parent) else [])

    def assert_no_stop(self, phone):
        with self.assertRaises(Incomplete):
            j.close_returned_main(self.runner, phone, self.info)
        self.assertTrue(all(call == "snapshot" for call in phone.calls), phone.calls)

    def test_prior_evidence_must_belong_to_this_phone_boot_app_and_image(self):
        for key, wrong in (("serial", "other"), ("package", "other.app"), ("boot_id", "other"),
                           ("restored_boot_id", "other"), ("restoration", "unverified"),
                           ("observer_apk_sha256", "b" * 64), ("version_name", "2026.11.04"),
                           ("version_code", "2026110400"),
                           ("identity", dict(self.runner.expected, image="different")),
                           ("identity", dict(self.runner.expected, git="different"))):
            with self.subTest(key=key, wrong=wrong):
                self.prior.write_text(json.dumps({**self.returned, key: wrong}))
                self.assert_no_stop(Phone({}))

    def test_current_recovery_must_exist_before_any_stop(self):
        self.current.unlink()
        self.assert_no_stop(Phone({}))

    def test_current_screen_must_independently_prove_same_disconnected_main(self):
        for wrong in (dict(activity=LIVE), dict(activity=OTHER), dict(count=0), dict(count=2),
                      dict(boot="reboot"), dict(observer="b" * 64)):
            with self.subTest(wrong=wrong):
                self.assert_no_stop(Phone(wrong, {}))

    def test_still_running_or_rebooted_after_stop_is_incomplete_without_second_stop(self):
        for bad in (dict(pid=812), dict(process_boot="reboot")):
            with self.subTest(bad=bad):
                self.receipt.unlink(missing_ok=True)
                phone = Phone({}, **bad)
                with self.assertRaises(Incomplete):
                    j.close_returned_main(self.runner, phone, self.info)
                self.assertEqual(phone.calls, ["snapshot", ("stop", j.PACKAGE), ("state", j.PACKAGE)])


if __name__ == "__main__":
    unittest.main()
