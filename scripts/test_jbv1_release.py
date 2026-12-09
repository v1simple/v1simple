"""Verify release case coverage and exact application matching without hardware."""
import copy
from contextlib import ExitStack
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import jbv1_release as release
from jbv1_release_status import require_status, status_description
from package_release_artifacts import RELEASE_ASSETS


class ReleaseTests(unittest.TestCase):
    def test_package_is_verified_again_before_only_success_status(self):
        from usb_target import UsbTarget
        for flash_changes, gaps, selected in ((False, 0, None), (True, 0, None), (False, 1, None),
                                               (False, 2, None), (False, 0, ["jbv1-sweep-writes"])):
            with self.subTest(flash_changes=flash_changes, gaps=gaps), tempfile.TemporaryDirectory() as temp, ExitStack() as stack:
                base = Path(temp).resolve()
                directory = base / "qualification"
                args = SimpleNamespace(out_dir=str(directory), package=base, detector_model="two",
                    sweep_write_model="six", status_repository=None if selected else "fixture/test",
                    cases=selected, port="port", adb="adb",
                    android_serial="tablet", android_observer_apk_sha256=None, ssid=None, base_url=None,
                    replay_address=None)
                identity = dict(source_sha="a" * 40, app_sha256="b" * 64, image="c" * 9, tag="v2.5.2")
                remaining_gaps = gaps
                def fake_suite(options, *, held_lease):
                    nonlocal remaining_gaps
                    self.assertIsNotNone(held_lease)
                    self.assertEqual("--jbv1-quick-change-bands" in options,
                                     options[options.index("--suite") + 1] == "jbv1-programming")
                    out = Path(options[options.index("--out-dir") + 1])
                    out.mkdir()
                    if remaining_gaps:
                        remaining_gaps -= 1
                        (out / "result.json").write_text(json.dumps(dict(result="INCOMPLETE", restoration="verified",
                            error="Visual analysis incomplete: native warning window has a missing source frame or timing gap")))
                        return 2
                    (out / "result.json").write_text(json.dumps(
                        dict(result="PASS", restoration="verified", error=None)))
                    return 0
                status = stack.enter_context(patch.object(release, "post_status"))
                stack.enter_context(patch.object(release, "read_package", return_value=identity))
                for loader in ("load_two_slot_model", "load_six_slot_model"):
                    stack.enter_context(patch.object(release, loader, return_value={"source":{"sha256":"d" * 64}}))
                stack.enter_context(patch.object(release.subprocess, "check_output", side_effect=["a" * 40, b""]))
                stack.enter_context(patch.object(release.bench, "DutLease"))
                stack.enter_context(patch.object(release, "find_usb_target", return_value=UsbTarget("port", "dut")))
                stack.enter_context(patch.object(release, "require_usb_target"))
                stack.enter_context(patch.object(release.AndroidDevice, "select"))
                location = stack.enter_context(patch.object(release, "jacksonville_location"))
                stack.enter_context(patch.object(release, "check_app"))
                stack.enter_context(patch.object(release, "require_normal"))
                flash = stack.enter_context(patch.object(release, "verify_flash", side_effect=[
                    None, release.Incomplete("installed bytes differ") if flash_changes else None]))
                suite = stack.enter_context(patch.object(release.bench, "main", side_effect=fake_suite))
                incomplete = flash_changes or gaps == 2
                self.assertEqual(release.run(args), 2 if incomplete else 0)
                location.assert_called_once()
                self.assertEqual(location.return_value.__enter__.return_value.call_count, suite.call_count)
                self.assertEqual(suite.call_count, len(selected or list(release.release_cases())) + int(gaps > 0))
                self.assertEqual(flash.call_count, 2)
                self.assertEqual([call.args[2] for call in status.call_args_list],
                                 [] if selected else ["pending", "error" if incomplete else "success"])
                receipt = json.loads((directory / "qualification.json").read_text())
                self.assertEqual(receipt["decision"], "INCONCLUSIVE" if incomplete else
                                 "SELECTED_CASES_PASS" if selected else "READY")
                if selected:
                    self.assertEqual(receipt["selected_cases"], selected)
                    self.assertEqual([r["directory"] for r in receipt["runs"]], selected)
                if gaps == 2:
                    self.assertEqual(receipt["incomplete_cases"], ["jbv1"])
                if gaps:
                    first, second = receipt["runs"][:2]
                    self.assertEqual((first["result"], first["attempt"], second["attempt"]), ("INCOMPLETE", 1, 2))
                    self.assertEqual(second["directory"], first["directory"] + "-retry")

    def test_camera_retry_requires_verified_return_and_no_failed_behavior(self):
        report = dict(result="INCOMPLETE", restoration="verified",
                      error="Visual analysis incomplete: native warning window has a missing source frame or timing gap")
        for change in (dict(result="FAIL"), dict(restoration="unverified"), dict(error="missing app alert"),
                       dict(checks=[{"result": "FAIL"}])):
            self.assertFalse(release.retry_camera_gap({**report, **change}, 2))

    def test_selected_cases_are_local_and_must_be_known_and_distinct(self):
        for cases, repository in ((["jbv1"], "fixture/test"), (["typo"], None),
                                  (["jbv1", "jbv1"], None), ([], None)):
            with self.subTest(cases=cases, repository=repository), tempfile.TemporaryDirectory() as tmp:
                out = Path(tmp).resolve() / "qualification"
                args = SimpleNamespace(out_dir=str(out), status_repository=repository, cases=cases)
                with patch.object(release, "read_package") as package, patch.object(release, "post_status") as status:
                    self.assertEqual(release.run(args), 2)
                    package.assert_not_called()
                    status.assert_not_called()
                self.assertEqual(json.loads((out / "qualification.json").read_bytes())["decision"], "INCONCLUSIVE")

    def test_timing_retry_requires_the_expected_sequence_and_independent_passes(self):
        report = dict(scope="jbv1-timing", error=None, result="INCOMPLETE", restoration="verified",
                      checks=[dict(check=name, result="PASS") for name in release.TIMING_CHECKS])
        android = next(row for row in report["checks"] if row["check"] == "jbv1_timing_android")
        android.update(result="INCOMPLETE", reason="observed identity lacks source-causal timing evidence",
                       observed_sequence=["clear", "34.800", "clear"], expected_sequence=["clear", "34.800", "clear"],
                       causal_errors=[{"phase_index": 1}])
        self.assertTrue(release.retry_timing_sample(report, 2))
        self.assertFalse(release.retry_timing_sample({**report, "restoration": "unverified"}, 2))
        android["observed_sequence"] = ["clear"]
        self.assertFalse(release.retry_timing_sample(report, 2))
        android["observed_sequence"] = android["expected_sequence"]
        report["checks"][0]["result"] = "FAIL"
        self.assertFalse(release.retry_timing_sample(report, 2))

    def test_only_latest_trusted_status_for_this_app_can_pass(self):
        digest = "4" * 64
        passing = {"state": "success", "context": release.STATUS_CONTEXT,
                   "creator": {"id": 73}, "description": status_description(digest)}
        require_status([[{"context": "ci"}], [passing]], 73, digest)
        for update in ({"state": "pending"}, {"state": "failure"}, {"state": "error"},
                       {"creator": {"id": 99}}, {"description": status_description("5" * 64)}):
            with self.subTest(update=update), self.assertRaises(ValueError):
                require_status([[{**passing, **update}], [passing]], 73, digest)
        with self.assertRaises(ValueError):
            require_status([[{"context": "ci"}]], 73, digest)

    def test_every_suite_and_profile_option_has_a_distinct_case(self):
        cases = list(release.release_cases())
        self.assertEqual(len(cases), len(set(cases)))
        self.assertEqual({suite for suite, _ in cases}, set(release.bench.JBV1_SUITES))
        self.assertEqual([option for suite, option in cases if suite == "jbv1-profiles"],
                         list(release.SELECTABLE_KEYS))
        self.assertEqual([option for suite, option in cases if suite == "jbv1-alerts"], ["installed", "unmuted"])
        self.assertTrue(all(option is None for suite, option in cases if suite not in {"jbv1-profiles", "jbv1-alerts"}))

    def test_package_requires_original_application_update_and_qualified_asset_inventory(self):
        with tempfile.TemporaryDirectory() as local:
            directory = Path(local)
            data = bytearray(224)
            data[0] = 0xe9
            data[176:208] = bytes(range(32))
            data.extend(b"Firmware: 2.5.2\x00")
            for name in RELEASE_ASSETS:
                (directory / name).write_bytes(data if name in (release.APP_IMAGE, release.UPDATE_IMAGE)
                                              else name.encode())
            receipt = {"source_sha": "a" * 40, "tag": "v2.5.2", "assets": release.package_inventory(directory)}
            manifest = directory / "qualification.json"
            manifest.write_text(json.dumps(receipt))
            identity = release.read_package(directory)
            self.assertEqual(identity["app_sha256"], receipt["assets"][release.APP_IMAGE]["sha256"])
            self.assertEqual(identity["image"], bytes(range(32)).hex()[:9])
            (directory / release.UPDATE_IMAGE).write_bytes(b"different image")
            with self.assertRaises(release.Incomplete):
                release.read_package(directory)
            altered = copy.deepcopy(receipt)
            altered["assets"] = release.package_inventory(directory)
            manifest.write_text(json.dumps(altered))
            with self.assertRaises(release.Incomplete):
                release.read_package(directory)
