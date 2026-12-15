"""An initial Connect may be admitted afresh only after a proven zero-input refusal."""
from copy import deepcopy
from dataclasses import replace
from pathlib import Path
import hashlib
import json
import tempfile
import time
import unittest
from unittest.mock import Mock

import test_bench_android as fixtures
import jbv1_alerts as alerts
from android import AndroidControlError, AndroidDevice, AndroidObservationDeadline, CONTROL_COMPONENT


NO_INPUT = {"control_error":"foreground_package_changed", "action_attempted":"false",
            "accepted":"unknown", "before_ns":"0", "action_start_ns":"0", "action_end_ns":"0",
            "target_base64":"", "target_actions":""}


class InitialConnectTests(unittest.TestCase):
    def after_refusal(self, *screens):
        token = alerts.SELECTED_APP_BUILD.set(("2026.11.30", "2026113000"))
        self.addCleanup(alerts.SELECTED_APP_BUILD.reset, token)
        driver = self.setup_driver([dict(NO_INPUT), {}, {}])
        read = driver.device.snapshot
        driver.device.launch = Mock()
        pending = iter(screens)

        def snapshot(**kwargs):
            if len(self.requests) == 1:
                fields = next(pending, None)
                if fields == "deadline":
                    raise AndroidObservationDeadline("insufficient_observer_budget")
                if fields:
                    now = time.monotonic_ns()
                    return replace(first[0], host_start_ns=now, host_end_ns=now,
                                   nodes=(), raw_xml="<hierarchy/>", **fields)
            row = read(**kwargs)
            first.append(row)
            return row

        first = []
        driver.device.snapshot = snapshot
        return driver

    def test_refused_connect_on_launcher_reopens_once_then_requires_fresh_main(self):
        launcher = {"foreground_activity": "com.zui.launcher/.drawer.DrawerLauncher"}
        driver = self.after_refusal(launcher, launcher)
        deadline = time.monotonic_ns() + 60*alerts.NS
        first = alerts._first_connect(driver, deadline)
        driver.device.launch.assert_called_once_with(alerts.PACKAGE)
        self.assertTrue((driver.directory/"initial-connect-launcher.json").is_file())
        self.assertEqual(len(set(self.requests)), 2)
        self.assertEqual([a["control_receipt"]["action_attempted"] for a in driver.actions], ["false", True])
        final = driver.semantic_click("final_read_connect", alerts.CONNECT)
        proof = {"connections":[{"action":first, "deadline_ns":deadline}, {"action":final, "deadline_ns":deadline}],
                 "android_actions":driver.actions}
        self.assertEqual(alerts._verify_connect_inputs(self.root, proof, driver.observations), proof["connections"])

    def test_refused_connect_never_acts_on_changed_or_unready_screen(self):
        launcher = {"foreground_activity": "com.zui.launcher/.drawer.DrawerLauncher"}
        for fields in ({**launcher, "boot_id":"changed"}, {**launcher, "observer_apk_sha256":"b"*64},
                       {"foreground_activity":alerts.PACKAGE+"/.V1Screen"}, {"foreground_activity":"other/.Screen"},
                       launcher):
            with self.subTest(fields=fields):
                driver = self.after_refusal(fields, "deadline")
                with self.assertRaises(alerts.Incomplete) as error:
                    alerts._first_connect(driver, time.monotonic_ns() + 60*alerts.NS)
                self.assertEqual(len(self.requests), 1)
                self.assertEqual(driver.device.launch.call_count, int(fields == launcher))
                if fields == launcher:
                    self.assertIn("DrawerLauncher", str(error.exception))

    def setup_driver(self, responses):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.fake = fake = fixtures.FakeAdb()
        fake.foregrounds = [fixtures.FOREGROUND.replace("example.app", alerts.PACKAGE)]
        fake.xml = (fixtures.XML.replace("example.app", alerts.PACKAGE)
                    .replace("id/mute", "id/btConnect").replace('text="Mute"', 'text="Connect"'))
        fake.uptimes = ["20.00 0", "20.25 0"]
        for response in responses:
            fake.uptimes.extend(["20.00 0", "20.25 0", "20.25 0"])
            if "control_error" not in response:
                fake.uptimes.append("20.50 0")
        self.requests = []
        def runner(command, **kwargs):
            if command[-1] == CONTROL_COMPONENT:
                self.requests.append(command[command.index("request") + 1])
                fake.control_overrides = responses.pop(0)
                if fake.control_overrides.pop("lost_reply", False):
                    fake.control_timeout = True
            return fake(command, **kwargs)
        device = AndroidDevice("test-device", runner=runner, observation_backend="observer", observer_apk_sha256="a"*64)
        driver = alerts.Jbv1Driver(device, self.root/"jbv1/android", session_id="test", package=alerts.PACKAGE,
                                   read_fields=alerts.read_alert_fields)
        driver.observe("initial_main")
        return driver

    def before_dispatch(self, *, changed="com.zui.launcher/.drawer.DrawerLauncher",
                        launcher=None, after_launch=None, responses=None):
        token = alerts.SELECTED_APP_BUILD.set(("2026.11.30", "2026113000"))
        self.addCleanup(alerts.SELECTED_APP_BUILD.reset, token)
        driver = self.setup_driver([{}, {}] if responses is None else responses)
        main = self.fake.foregrounds[0]
        # A complete, valid Main snapshot, then the foreground changes on
        # the final check before a controller request can be constructed.
        self.fake.foregrounds = [main, main, fixtures.FOREGROUND.replace("example.app/.MainActivity", changed), main]
        self.fake.uptimes[:0] = ["20.00 0", "20.25 0"]
        driver.device.launch = Mock()
        read = driver.device.snapshot
        snapshots = []

        def snapshot(**kwargs):
            if len(snapshots) == 1:
                now = time.monotonic_ns()
                fields = {"foreground_activity": changed, "host_start_ns": now, "host_end_ns": now,
                          "nodes": (), "raw_xml": "<hierarchy/>", **(launcher or {})}
                row = replace(snapshots[0], **fields)
            else:
                row = read(**kwargs)
                if len(snapshots) == 2 and after_launch:
                    row = replace(row, **after_launch)
            snapshots.append(row)
            return row

        driver.device.snapshot = snapshot
        return driver

    def test_connect_foreground_changed_before_dispatch_uses_fresh_button_once(self):
        driver = self.before_dispatch()
        deadline = time.monotonic_ns() + 60*alerts.NS
        first = alerts._first_connect(driver, deadline)
        self.assertEqual(len(self.requests), 1)
        driver.device.launch.assert_called_once_with(alerts.PACKAGE)
        change = json.loads((driver.directory/"initial-connect-foreground.json").read_text())
        self.assertFalse(change["input_attempted"])
        self.assertEqual(change["observed_foreground"], "com.zui.launcher/.drawer.DrawerLauncher")
        self.assertTrue((driver.directory/"initial-connect-launcher.json").is_file())
        self.assertGreater(driver.observations[-1]["host_bounds_ns"][0], change["host_end_ns"])
        final = driver.semantic_click("final_read_connect", alerts.CONNECT)
        proof = {"connections":[{"action":first, "deadline_ns":deadline}, {"action":final, "deadline_ns":deadline}],
                 "android_actions":driver.actions, "android_observations":driver.observations}
        rows = alerts._raw_observations(self.root, proof)
        self.assertEqual(alerts._verify_connect_inputs(self.root, proof, rows), proof["connections"])
        self.assertEqual(len(self.requests), 2)

    def test_connect_pre_dispatch_change_refuses_wrong_session_or_screen(self):
        for args in ({"changed":"other/.Screen"}, {"changed":alerts.PACKAGE+"/.V1Screen"},
                     {"launcher":{"boot_id":"changed"}}, {"launcher":{"observer_apk_sha256":"b"*64}},
                     {"launcher":{"foreground_activity":"other/.Screen"}}, {"launcher":{"host_start_ns":1}},
                     {"after_launch":{"boot_id":"changed"}}, {"after_launch":{"observer_apk_sha256":"b"*64}},
                     {"after_launch":{"foreground_activity":alerts.PACKAGE+"/.V1Screen"}},
                     {"after_launch":{"host_start_ns":1}}):
            with self.subTest(args=args):
                driver = self.before_dispatch(**args)
                with self.assertRaises((alerts.Incomplete, alerts.AndroidError)):
                    alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
                self.assertEqual(self.requests, [])
                self.assertEqual(driver.device.launch.call_count, int("after_launch" in args))

    def test_connect_before_dispatch_is_bounded_by_enrollment_and_prior_input(self):
        for case in ("old_app", "prior_action", "previous_launch", "expired", "wrong_observer"):
            with self.subTest(case=case):
                driver = self.before_dispatch()
                deadline = time.monotonic_ns()+60*alerts.NS
                if case == "old_app":
                    token = alerts.SELECTED_APP_BUILD.set(("2026.11.04", "2026110400"))
                    self.addCleanup(alerts.SELECTED_APP_BUILD.reset, token)
                elif case == "prior_action":
                    driver.actions.append({"kind":"connect"})
                elif case == "previous_launch":
                    (driver.directory/"initial-connect-launcher.json").touch()
                elif case == "expired":
                    deadline = time.monotonic_ns()-1
                else:
                    driver.observations[0]["observer_apk_sha256"] = "b"*64
                with self.assertRaises(alerts.AndroidForegroundChangedBeforeControl):
                    alerts._first_connect(driver, deadline)
                self.assertEqual(self.requests, [])
                driver.device.launch.assert_not_called()

    def test_second_foreground_change_stops_without_clicking(self):
        driver = self.before_dispatch()
        self.fake.foregrounds[-1:] = self.fake.foregrounds[:3]
        with self.assertRaises(alerts.AndroidForegroundChangedBeforeControl):
            alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
        self.assertEqual(self.requests, [])
        driver.device.launch.assert_called_once_with(alerts.PACKAGE)

    def test_connect_after_pre_dispatch_change_never_repeats_uncertain_input(self):
        driver = self.before_dispatch(responses=[{"lost_reply":True}])
        with self.assertRaises(AndroidControlError):
            alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
        self.assertEqual(len(self.requests), 1)
        driver.device.launch.assert_called_once_with(alerts.PACKAGE)

    def test_fresh_connect_retains_zero_input_and_both_accepted_buttons(self):
        driver = self.setup_driver([NO_INPUT, {}, {}])
        deadline = time.monotonic_ns() + 60*alerts.NS
        first = alerts._first_connect(driver, deadline)
        final = driver.semantic_click("final_read_connect", alerts.CONNECT)
        self.assertEqual(len(set(self.requests)), 3)
        proof = {"connections":[{"action":first, "deadline_ns":deadline}, {"action":final, "deadline_ns":deadline}],
                 "android_actions":driver.actions}
        self.assertEqual(alerts._verify_connect_inputs(self.root, proof, driver.observations), proof["connections"])
        self.assertEqual([a["control_receipt"]["action_attempted"] for a in driver.actions], ["false", True, True])

        for mutate in (lambda p: p["android_actions"][0]["control_receipt"].update(action_attempted="true"),
                       lambda p: p["android_actions"][0].update(boot_id="wrong-boot"),
                       lambda p: p["android_actions"][0].update(source_id="old-source"),
                       lambda p: p["android_actions"][0]["target"].update(text="Other"),
                       lambda p: p["android_actions"][1].update(source_id=driver.actions[0]["source_id"]),
                       lambda p: p["android_actions"].append(driver.actions[0])):
            broken = deepcopy(proof)
            mutate(broken)
            with self.subTest(change=mutate), self.assertRaises(alerts.Incomplete):
                alerts._verify_connect_inputs(self.root, broken, driver.observations)
        renewed = driver.directory/"action-00002-response.txt"
        accepted = renewed.read_bytes()
        contradicted = accepted.replace(b"accepted=true", b"accepted=false")
        renewed.write_bytes(contradicted)
        mismatch = deepcopy(proof)
        mismatch["android_actions"][1]["raw_control_response"].update(
            size_bytes=len(contradicted), sha256=hashlib.sha256(contradicted).hexdigest())
        with self.assertRaisesRegex(alerts.Incomplete, "original accepted controller reply"):
            alerts._verify_connect_inputs(self.root, mismatch, driver.observations)
        renewed.write_bytes(accepted)
        raw = driver.directory/"action-00001-response.txt"
        original = raw.read_bytes()
        duplicate = original + b"INSTRUMENTATION_RESULT: action_attempted=false\n"
        raw.write_bytes(duplicate)
        ambiguous = deepcopy(proof)
        ambiguous["android_actions"][0]["raw_control_response"].update(
            size_bytes=len(duplicate), sha256=hashlib.sha256(duplicate).hexdigest())
        with self.assertRaisesRegex(alerts.Incomplete, "invalid initial Connect controller reply"):
            alerts._verify_connect_inputs(self.root, ambiguous, driver.observations)
        raw.write_bytes(original)
        raw.write_bytes(raw.read_bytes().replace(b"action_attempted=false", b"action_attempted=true"))
        with self.assertRaisesRegex(alerts.Incomplete, "original changed"):
            alerts._verify_connect_inputs(self.root, proof, driver.observations)
        raw.unlink()
        with self.assertRaises(FileNotFoundError):
            alerts._verify_connect_inputs(self.root, proof, driver.observations)

    def test_attempted_or_uncertain_input_never_repeats(self):
        for updates in ({"action_attempted":"true"}, {"accepted":"true"}, {"control_error":"other"},
                        {"action_start_ns":"100"}, {"target_base64":"other"}):
            with self.subTest(updates=updates):
                driver = self.setup_driver([{**NO_INPUT, **updates}])
                with self.assertRaises((alerts.Incomplete, AndroidControlError)):
                    alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
                self.assertEqual(len(self.requests), 1)

    def test_lost_reply_is_retained_and_never_repeats(self):
        driver = self.setup_driver([{"lost_reply":True}])
        with self.assertRaises(AndroidControlError) as error:
            alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
        self.assertEqual(error.exception.code, "uncertain_dispatch")
        self.assertEqual(len(self.requests), 1)
        self.assertEqual(driver.actions[0]["error_code"], "uncertain_dispatch")

    def test_expired_initial_window_does_not_send_a_second_request(self):
        driver = self.setup_driver([dict(NO_INPUT)])
        with self.assertRaisesRegex(alerts.Incomplete, "expired"):
            alerts._first_connect(driver, time.monotonic_ns()-1)
        self.assertEqual(len(self.requests), 1)

    def test_second_refusal_stops_and_first_remains(self):
        driver = self.setup_driver([NO_INPUT, NO_INPUT])
        with self.assertRaises(AndroidControlError):
            alerts._first_connect(driver, time.monotonic_ns()+60*alerts.NS)
        self.assertEqual(len(driver.actions), 2)
        self.assertTrue((driver.directory/"action-00001-response.txt").is_file())

    def test_initial_success_never_repeats(self):
        driver = self.setup_driver([{}])
        self.assertIs(alerts._first_connect(driver,time.monotonic_ns()+60*alerts.NS), driver.actions[0])
        self.assertEqual(len(self.requests), 1)
