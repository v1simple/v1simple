"""Programming summary evidence and preserving runtime; no hardware access."""
import base64
from copy import deepcopy
from dataclasses import replace
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from android import AndroidControlTargetMissing, AndroidDevice, AndroidObservationDeadline, UiSnapshot, parse_ui
from behavior_state import Incomplete, atomic_json
import jbv1_programming as subject
from jbv1 import SUPPORTED_VERSION
import test_jbv1_programming_contract as contract
from test_jbv1_controls import command
from test_jbv1_settings import node
from test_jbv1_programming_visual import BOUNDS, fixture as laser_pixels


def summary(text="XO", *, visible="true", duplicate=False, activity="V1Screen", metadata=True, k_text="KO+V", laser_text="FL"):
    prefix = subject.PACKAGE + ":id/"
    contents = node(prefix + "tvStatus", "L") + node(prefix + "tvProfileSweeps", "Unknown")
    if metadata:
        contents += node(prefix + "tvJBV1info", SUPPORTED_VERSION + " fixture") + node(prefix + "tvV1C", "GN2")
    contents += node(prefix + "tvXEnabled", text, **{"visible-to-user": visible})
    contents += node(prefix + "tvKEnabled", k_text) + node(prefix + "tvLaserEnabled", laser_text)
    if duplicate:
        contents += node(prefix + "tvXEnabled", text)
    raw = "<hierarchy>" + contents + "</hierarchy>"
    return SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw),
                           foreground_activity=subject.PACKAGE + "/." + activity)


class ProgrammingReaderTests(unittest.TestCase):
    def test_quick_area_waits_for_two_settled_reads_before_a_single_hold(self):
        device = AndroidDevice("fixture", runner=Mock(), observation_backend="observer")
        current_time = 0
        device._clock_ns = lambda: current_time
        device._boot_id = Mock(return_value="image-boot")
        device._foreground = Mock(return_value=subject.PACKAGE + "/.V1Screen")
        device._observer_identity = Mock(return_value="b" * 64)
        device._run = Mock()
        context = tuple(subject._selector(resource, text=text) for resource, text in
                        (("tvV1C", "GN2"), ("tvProfileSweeps", "Unknown")))
        driver = Mock(device=device)
        driver.area_long_press.side_effect = lambda label, selector, **kwargs: device.area_long_press(selector, **kwargs)
        navigation = subject._Navigation(SimpleNamespace(pump=Mock(), replay=None), driver, {}, None)
        for stuck in (False, True):
            current_time = 0
            sequence = iter(((True, 200), (True, 200), (False, 200), (False, 171), (False, 171)))
            def fresh(*, deadline_ns):
                nonlocal current_time
                current_time += 1_000_000_000
                banner, y = (True, 200) if stuck else next(sequence)
                controls = node(subject.PACKAGE + ":id/llSettings", **{"class": "android.widget.LinearLayout",
                    "bounds": f"[50,{y}][250,{y+60}]"})
                controls += node(subject.PACKAGE + ":id/tvV1C", "GN2")
                controls += node(subject.PACKAGE + ":id/tvProfileSweeps", "Unknown")
                if banner:
                    controls += node(text="V1 ONLINE\nfixture")
                raw = "<hierarchy>" + node(children=controls, bounds="[0,0][400,400]") + "</hierarchy>"
                return replace(image_snapshot(current_time-1, current_time), raw_xml=raw, nodes=parse_ui(raw))
            device.snapshot = Mock(side_effect=fresh)
            device._run.reset_mock()
            with self.subTest(banner_stuck=stuck):
                if stuck:
                    with self.assertRaises(AndroidObservationDeadline) as caught:
                        navigation.hold_quick_area("fixture_hold", {"boot_id":"image-boot"}, context, 5_500_000_000)
                    self.assertEqual(caught.exception.code, "area_did_not_settle_before_hold")
                    device._run.assert_not_called()
                else:
                    result = navigation.hold_quick_area("fixture_hold", {"boot_id":"image-boot"}, context, 7_000_000_000)
                    self.assertEqual(device.snapshot.call_count, 5)
                    self.assertEqual(result.control_receipt["target_bounds"], "[50,171][250,231]")
                    self.assertEqual(device._run.call_args.args[0], ["shell","input","swipe","150","201","150","201","900"])
                    self.assertEqual(device._run.call_count, 1)

    def test_idle_exit_reopens_only_the_original_disconnected_app_before_first_input(self):
        import jbv1
        from unittest.mock import Mock
        raw = '<hierarchy>'+node(jbv1.PACKAGE+":id/btConnect", "Connect", clickable="true")+'</hierarchy>'
        main = replace(image_snapshot(10, 11), foreground_activity=jbv1.PACKAGE+"/.MainActivity",
                       raw_xml=raw, nodes=parse_ui(raw))
        launcher = replace(main, foreground_activity="com.zui.launcher/.drawer.DrawerLauncher",
                           raw_xml="<hierarchy/>", nodes=())
        selector = jbv1._selector("btConnect", text="Connect", clickable=True)
        token = jbv1.SELECTED_APP_BUILD.set(("2026.11.30", "2026113000"))
        self.addCleanup(jbv1.SELECTED_APP_BUILD.reset, token)
        for observed, already_acted, allowed in ((launcher, False, True), (launcher, True, False),
                (replace(launcher, boot_id="changed"), False, False),
                (replace(launcher, foreground_activity="unrelated/.Main"), False, False)):
            with self.subTest(observed=observed.foreground_activity, already_acted=already_acted), tempfile.TemporaryDirectory() as tmp:
                device = Mock()
                device.snapshot.return_value = main
                driver = jbv1.Jbv1Driver(device, Path(tmp)/"android", session_id="test", package=jbv1.PACKAGE,
                                         read_fields=lambda ui: {"connected": False})
                driver._record(main, "disconnected")
                if already_acted:
                    driver.actions.append({"kind": "prior"})
                driver._semantic_control = Mock(side_effect=[AndroidControlTargetMissing(observed), "clicked"])
                if allowed:
                    self.assertEqual(driver.semantic_click("connect", selector), "clicked")
                    device.launch.assert_called_once_with(jbv1.PACKAGE)
                else:
                    with self.assertRaises(AndroidControlTargetMissing):
                        driver.semantic_click("connect", selector)
                    device.launch.assert_not_called()

    def test_k_full_literals_are_observed_and_laser_text_alone_never_proves_front_enable(self):
        for text in ("KF", "KO", "KR", "KF+V", "KO+V", "KR+V", "K", "K+V", "Other"):
            fields = subject.read_programming_fields(summary(k_text=text))
            expected = False if text == "K" else None if text in ("K+V", "Other") else True
            self.assertIs(fields["k_enabled"], expected)
        for text in ("FL", "L", "FL-R", "L-R"):
            self.assertIsNone(subject.read_programming_fields(summary(laser_text=text))["laser_enabled"])
    def test_actual_main_summary_reports_enabled_and_disabled_without_expected_input(self):
        for text, expected in (("XF", True), ("XO", True), ("XR", True), ("X", False)):
            with self.subTest(text=text):
                fields = subject.read_programming_fields(summary(text))
                self.assertIs(fields["x_enabled"], expected)
                self.assertEqual(fields["x_programming_text"], text)
                self.assertEqual(fields["screen"], "v1")
                self.assertEqual(fields["programming_profile_label"], "Unknown")

    def test_missing_metadata_hidden_duplicate_unknown_or_foreign_screen_cannot_authorize_programming(self):
        for sample in (summary(metadata=False), summary(visible="false"), summary(duplicate=True),
                       summary("X?"), summary(activity="PrefsActivity")):
            with self.subTest(sample=sample.raw_xml):
                self.assertIsNone(subject.read_programming_fields(sample)["x_enabled"])

    def test_popup_button_text_is_not_a_disabled_detector_summary(self):
        sample = summary()
        sample.raw_xml = sample.raw_xml.replace("tvXEnabled", "tvX")
        self.assertIsNone(subject.read_programming_fields(sample)["x_enabled"])

    def test_quick_change_requires_the_complete_actual_visible_controls(self):
        raw = "<hierarchy>" + "".join(node(subject.PACKAGE + ":id/" + resource, text,
            **{"class": "android.widget.TextView", "clickable": "true", "actions": "16"})
            for resource, text in subject.QUICK_CONTROLS) + "</hierarchy>"
        for source, wanted in ((raw, True), (raw.replace("tvClose", "other"), False),
                               (raw.replace('actions="16"', 'actions="4"', 1), False),
                               (raw.replace('text="X"', 'text="Other"'), False)):
            sample = SimpleNamespace(raw_xml=source, nodes=parse_ui(source),
                                     foreground_activity=subject.PACKAGE + "/.V1Screen")
            fields = subject.read_programming_fields(sample)
            self.assertIs(fields["quick_change_visible"], wanted)
            self.assertIsNone(fields["x_enabled"])


class Clock:
    def __init__(self):
        self.value = 300

    def __call__(self):
        self.value += 20
        return self.value


class ProgrammingRig:
    """Real contract packets with an app source and once-only native inputs."""
    def __init__(self, directory):
        self.directory, self.clock = Path(directory), Clock()
        self.events = deepcopy(contract.case()[0][:4])
        self.model, self.sequence, self.tx = deepcopy(contract.MODEL), 1, 1
        self.inputs, self.reopens = [], 0
        self.input_cases = []
        self.unknown_fields = set()
        self.reconnect_cases = []
        self.lost_reply, self.no_input, self.fail_read = False, False, False
        self.delayed, self.no_wire, self.pending = False, False, None
        self.pump = self.deliver
        self.wait = lambda seconds: setattr(self.clock, "value", self.clock.value + 15_000_000_000)
        self.replay = SimpleNamespace(events=self.events, health_problem=lambda: "")
        self.driver = SimpleNamespace(observations=[], actions=[], observation_errors=[])
        self.driver.semantic_click = self.click
        self.proof = {"identity": {"git": "fixture", "image": "fixture"}, "checks": []}
        self.path = self.directory / "proof.json"
        self.navigation = SimpleNamespace(driver=self.driver, proof=self.proof, save=self.save,
                                          open_quick=self.open_quick, reconnect=self.reconnect)
        before = contract.observation("original", 160, True)
        before["fields"]["programming_profile_label"] = "Unknown"
        self.project(before)
        self.driver.observations.append(before)
        wire = subject.find_user_bytes_baseline(self.events, self.model, before_ns=160)
        self.initial = {"model": deepcopy(self.model), "witness": before, "wire": wire}

    def save(self):
        atomic_json(self.path, self.proof)

    def open_quick(self, before, *, deadline_ns):
        source = contract.observation("popup-" + str(len(self.driver.observations)), self.clock(), screen="v1")
        source["fields"] = {"screen": "v1", "quick_change_visible": True}
        self.driver.observations.append(source)
        return source

    def click(self, label, selector, *, value):
        saved = json.loads((self.directory / subject.RECOVERY_FILE).read_text())
        assert saved["intents"][-1]["status"] == "intent_recorded"
        assert saved["restoration"] == "required", "an earlier verified restoration survived a new mutation intent"
        assert "restoration_result" not in saved, "stale restoration result still authorizes current state"
        if self.no_input:
            raise Incomplete("native target unavailable before input")
        source = self.driver.observations[-1]
        action = contract.action(source, value)
        start = self.clock()
        action["host_bounds_ns"] = [start, start + 10]
        payload = json.loads(base64.b64decode(action["control_receipt"]["request_target_base64"]))
        case = next(case for case in subject.PROGRAMMING_CASES if selector.resource_id.endswith("/" + case["resource"]))
        for prefix in ("target_", "anchor_"):
            action["control_receipt"][prefix + "resource_id"] = selector.resource_id
            action["control_receipt"][prefix + "text"] = selector.text
        action["target"].update(resource_id=selector.resource_id, text=selector.text)
        payload["path"][0].update({"resource-id": selector.resource_id, "text": selector.text})
        payload["selector"] = subject._selector_dict(selector)
        action["control_receipt"]["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
        updated = deepcopy(self.model)
        updated["userBytes"][case["owned_bit"][0]] ^= 1 << case["owned_bit"][1]
        if not self.no_wire:
            self.sequence += 1
            event = command(0x13, updated["userBytes"], updated, start + 2, self.sequence)
            if self.delayed:
                self.pending = event
            else:
                self.model = updated
                self.events.append(event)
        self.inputs.append(value)
        self.input_cases.append(case["case_id"])
        self.driver.actions.append(action)
        if self.lost_reply:
            self.lost_reply = False
            action["control_receipt"]["response_admitted"] = False
            raise Incomplete("native input receipt lost after actual write")
        return action

    def deliver(self):
        if self.pending is not None:
            self.events.append(self.pending)
            self.model = deepcopy(self.pending["modelState"])
            self.pending = None

    def reconnect(self, label, *, deadline_ns, expected_model=None, case_id=None):
        self.reconnect_cases.append(case_id)
        self.driver.programming_case = case_id
        assert self.pending is None, "cold app stop occurred before its actual asynchronous write"
        self.reopens += 1
        if self.fail_read:
            self.fail_read = False
            raise Incomplete("cold app read interrupted")
        if expected_model is not None and not subject._same(self.model, expected_model):
            raise Incomplete("actual fresh model differs from requested read scope")
        self.sequence += 1
        index = len(self.events)
        self.events.append(command(0x11, (), self.model, self.clock(), self.sequence))
        self.tx += 1
        reply = contract.queued_reply(self.model["userBytes"], self.clock(), self.tx)
        self.events.extend([reply, contract.accepted_reply(reply, self.clock())])
        source = contract.observation("reopened-" + str(self.reopens), self.clock(), bool(self.model["userBytes"][0] & 1))
        source["fields"]["programming_profile_label"] = "Unknown"
        self.project(source)
        self.driver.observations.append(source)
        if case_id is not None and type(source["fields"].get(subject._case(case_id)["field"])) is not bool:
            raise Incomplete("selected case independent UI is unknown")
        wire = subject.find_user_bytes_baseline(self.events, self.model, before_ns=source["host_bounds_ns"][0],
                                               after_event_index=index)
        return {"model": deepcopy(self.model), "witness": source, "wire": wire}

    def project(self, observation):
        observation["fields"]["mode"] = "L"
        for case in subject.PROGRAMMING_CASES:
            observation["fields"][case["field"]] = (None if case["field"] in self.unknown_fields else
                bool(self.model["userBytes"][case["owned_bit"][0]] & (1 << case["owned_bit"][1])))

    def owner(self, *, case_ids=subject.CASE_IDS):
        return subject._Owner(self, self.navigation, self.initial,
                              {"identity": self.proof["identity"], "boot_id": "fixture-boot"}, case_ids=case_ids)


class ProgrammingOwnerTests(unittest.TestCase):
    def test_release_quick_change_requires_both_radar_writes_and_both_returns(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner(case_ids=subject.QUICK_CHANGE_BANDS)
                x = owner.run_case(rig.initial, "x")
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in owner.aggregate_checks()))
                owner.run_case(x["restoration"]["readback"], "k")
                for check in owner.aggregate_checks():
                    self.assertEqual(check["result"], "PASS")
                    self.assertEqual(check["required_cases"], ["x", "k"])
                self.assertEqual(rig.input_cases, ["x", "x", "k", "k"])
                self.assertEqual(rig.model, contract.MODEL)

    def test_three_cases_each_restore_original_before_next_and_aggregates_require_exact_complete_set(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                baseline = rig.initial
                for case_id in subject.CASE_IDS:
                    row = owner.run_case(baseline, case_id)
                    self.assertEqual(rig.model, contract.MODEL)
                    self.assertEqual(row["result"], "PASS")
                    baseline = row["restoration"]["readback"]
                    if case_id != "laser":
                        self.assertTrue(all(row["result"] == "INCOMPLETE" for row in owner.aggregate_checks()))
                self.assertTrue(all(row["result"] == "PASS" for row in owner.aggregate_checks()))
                original = deepcopy(owner.data)
                for defect in ("missing", "duplicate", "reordered", "missing_restore", "wrong_bit", "wrong_field", "wrong_selector", "stale_restore"):
                    owner.data = deepcopy(original)
                    if defect == "missing":
                        owner.data["case_results"].pop()
                    elif defect == "duplicate":
                        owner.data["case_results"][1] = deepcopy(owner.data["case_results"][0])
                    elif defect == "reordered":
                        owner.data["case_results"][0:2] = list(reversed(owner.data["case_results"][0:2]))
                    elif defect == "missing_restore":
                        owner.data["intents"].pop()
                    elif defect == "wrong_bit":
                        owner.data["intents"][2]["owned_bit"] = [0, 0]
                    elif defect == "wrong_field":
                        owner.data["intents"][2]["ui_field"] = "x_enabled"
                    elif defect == "wrong_selector":
                        owner.data["intents"][2]["save_target"] = deepcopy(owner.data["intents"][0]["save_target"])
                    else:
                        owner.data["restoration"] = "required"
                    self.assertFalse(all(row["result"] == "PASS" for row in owner.aggregate_checks()), defect)
                owner.data = original
            self.assertEqual(rig.input_cases, ["x", "x", "k", "k", "laser", "laser"])

    def test_second_case_cannot_reuse_verified_restoration_or_accept_an_old_intent_callback(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                first = owner.run_case(rig.initial, "x")
                baseline = first["restoration"]["readback"]
                rig.no_wire = True
                with self.assertRaises(Incomplete):
                    owner.change(baseline, False, case_id="k")
                self.assertEqual(owner.data["restoration"], "required")
                self.assertNotIn("restoration_result", owner.data)
                owner.restore()
                rig.sequence += 1
                rig.events.append(command(0x13, rig.model["userBytes"], rig.model, rig.clock(), rig.sequence))
                with self.assertRaises(Incomplete):
                    owner.restore()
                self.assertEqual(owner.data["restoration"], "unverified")
            self.assertEqual(rig.input_cases, ["x", "x", "k"])

    def test_unresolved_compensation_is_not_repeated_and_next_case_cannot_start_early(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                owner.change(rig.initial, False)
                with self.assertRaises(Incomplete):
                    owner.change({**rig.initial, "model": deepcopy(rig.model)}, False, case_id="k")
                rig.no_wire = True
                with self.assertRaises(Incomplete):
                    owner.restore()
                with self.assertRaises(Incomplete):
                    owner.restore()
            self.assertEqual(rig.input_cases, ["x", "x"])
    def test_async_write_is_observed_before_cold_stop_and_missing_write_is_not_retried(self):
        for missing in (False, True):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as directory:
                rig = ProgrammingRig(directory)
                rig.delayed, rig.no_wire = True, missing
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    owner = rig.owner()
                    if missing:
                        with self.assertRaises(Incomplete):
                            owner.change(rig.initial, False)
                        self.assertEqual(rig.reopens, 0)
                        self.assertEqual(owner.restore()["result"], "PASS")
                        self.assertEqual(rig.inputs, [False])
                    else:
                        self.assertEqual(owner.change(rig.initial, False)["result"], "PASS")
                        self.assertEqual(owner.restore()["result"], "PASS")
                        self.assertEqual(rig.inputs, [False, True])
                    self.assertEqual(rig.model, contract.MODEL)

    def test_actual_one_bit_write_reopen_and_original_compensation_use_real_packet_grader(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                self.assertEqual(owner.change(rig.initial, False)["result"], "PASS")
                self.assertEqual(owner.restore()["result"], "PASS")
                self.assertEqual(owner.restore()["result"], "PASS")
            self.assertEqual(rig.inputs, [False, True])
            self.assertEqual(rig.model, contract.MODEL)
            self.assertEqual(owner.data["restoration"], "verified")
            self.assertEqual(rig.reopens, 3)
            self.assertTrue(all(intent["result"]["result"] == "PASS" for intent in owner.data["intents"]))

    def test_lost_input_receipt_never_retries_write_but_actual_owned_effect_is_restored(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            rig.lost_reply = True
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                with self.assertRaises(Incomplete):
                    owner.change(rig.initial, False)
                self.assertEqual(owner.restore()["result"], "PASS")
            self.assertEqual(rig.inputs, [False, True])
            self.assertEqual(rig.model, contract.MODEL)
            self.assertEqual(owner.data["intents"][0]["status"], "not_verified")
            self.assertFalse(owner.data["collection_completed"])

    def test_interrupted_postwrite_read_is_retained_and_cleanup_uses_fresh_original_route(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            rig.fail_read = True
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                with self.assertRaises(Incomplete):
                    owner.change(rig.initial, False)
                self.assertEqual(owner.restore()["result"], "PASS")
            self.assertEqual(rig.inputs, [False, True])
            self.assertEqual(owner.data["intents"][0]["error"], "Incomplete")
            self.assertEqual(rig.model, contract.MODEL)

    def test_preinput_failure_leaves_original_and_requires_no_compensating_toggle(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            rig.no_input = True
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                with self.assertRaises(Incomplete):
                    owner.change(rig.initial, False)
                self.assertEqual(owner.restore()["result"], "PASS")
            self.assertEqual(rig.inputs, [])
            self.assertEqual(rig.model, contract.MODEL)

    def test_unowned_byte_mutation_transient_model_change_or_unknown_retirement_refuses_cleanup_input(self):
        for cause in ("user_bytes", "mode_out_and_back", "retired"):
            with self.subTest(cause=cause), tempfile.TemporaryDirectory() as directory:
                rig = ProgrammingRig(directory)
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    owner = rig.owner()
                    owner.change(rig.initial, False)
                    if cause == "user_bytes":
                        changed = deepcopy(rig.model)
                        changed["userBytes"][1] ^= 2
                        rig.events.append(command(0x13, changed["userBytes"], changed, rig.clock(), rig.sequence + 1))
                    elif cause == "mode_out_and_back":
                        rig.events.extend([command(0x36, (1,), {**rig.model, "mode": 119}, rig.clock(), rig.sequence + 1),
                                           command(0x36, (3,), rig.model, rig.clock(), rig.sequence + 2)])
                    else:
                        rig.events.append({"state": "session_transport", "active": False, "observerHostMonotonicNs": 10**15})
                    with self.assertRaises(Incomplete):
                        owner.restore()
                self.assertEqual(rig.inputs, [False])
                self.assertEqual(owner.data["restoration"], "unverified")

    def test_named_profile_stale_opposite_state_or_restoration_without_live_owner_cannot_mutate(self):
        for cause in ("named", "stale"):
            with self.subTest(cause=cause), tempfile.TemporaryDirectory() as directory:
                rig = ProgrammingRig(directory)
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    owner = rig.owner()
                    if cause == "named":
                        rig.initial["witness"]["fields"]["programming_profile_label"] = "Named profile"
                    else:
                        rig.initial["witness"]["fields"]["x_enabled"] = False
                    with self.assertRaises(Incomplete):
                        owner.change(rig.initial, False)
                self.assertEqual(rig.inputs, [])
                with self.assertRaises(Incomplete):
                    subject.restore_programming(rig)


class ProgrammingCaseScopeTests(unittest.TestCase):
    def test_x_and_k_qualify_with_unrelated_laser_unknown_but_laser_and_aggregate_do_not(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            rig.unknown_fields.add("laser_enabled")
            rig.project(rig.initial["witness"])
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                first = owner.run_case(rig.initial, "x")
                second = owner.run_case(first["restoration"]["readback"], "k")
                self.assertEqual((first["result"], second["result"]), ("PASS", "PASS"))
                with self.assertRaises(Incomplete):
                    owner.run_case(second["restoration"]["readback"], "laser")
                self.assertEqual(owner.data["case_results"][-1]["result"], "INCOMPLETE")
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in owner.aggregate_checks()))
                self.assertEqual(owner.data["restoration"], "verified")
            self.assertEqual(rig.input_cases, ["x", "x", "k", "k"])
            self.assertEqual(rig.model, contract.MODEL)
            self.assertTrue(all(row["fields"].get("laser_enabled") is None for row in rig.driver.observations))

    def test_original_equipment_can_be_restored_without_promoting_failed_case_ui_qualification(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = ProgrammingRig(directory)
            rig.unknown_fields.add("laser_enabled")
            rig.project(rig.initial["witness"])
            reconnect = rig.reconnect
            def lose_own_ui_after_original_write(label, **options):
                result = reconnect(label, **options)
                if label == "programming_x_restore":
                    result["witness"]["fields"]["x_enabled"] = None
                    raise Incomplete("own restored UI was unreadable after delivered original 13 and 12")
                return result
            rig.navigation.reconnect = lose_own_ui_after_original_write
            with patch.object(subject.time, "monotonic_ns", rig.clock):
                owner = rig.owner()
                with self.assertRaises(Incomplete):
                    owner.run_case(rig.initial, "x")
                self.assertEqual(owner.data["restoration"], "verified")
                self.assertEqual(owner.data["restored"]["model"], contract.MODEL)
                self.assertEqual(owner.data["intents"][-1]["status"], "not_verified")
                self.assertEqual(owner.data["intents"][-1]["error"], "Incomplete")
                case = owner.data["case_results"][0]
                self.assertEqual(case["restoration"]["result"], "PASS")
                self.assertEqual(case["restoration_qualification"]["result"], "INCOMPLETE")
                self.assertEqual(case["result"], "INCOMPLETE")
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in owner.aggregate_checks()))
            self.assertEqual(rig.input_cases, ["x", "x"])
            self.assertEqual(rig.model, contract.MODEL)

    def test_general_equipment_context_must_equal_every_original_field_without_unknown_substitution(self):
        for key, value in (("screen", "other"), ("connected", False), ("device_generation", "GN1"),
                ("app_info", "different app metadata"), ("programming_profile_label", "Different"), ("mode", "A"),
                ("app_info", None), ("mode", None)):
            with self.subTest(key=key, value=value), tempfile.TemporaryDirectory() as directory:
                rig = ProgrammingRig(directory)
                owner = rig.owner()
                project = rig.project
                def changed_ui(row):
                    project(row)
                    row["fields"][key] = value
                rig.project = changed_ui
                with patch.object(subject.time, "monotonic_ns", rig.clock), self.assertRaises(Incomplete):
                    owner.restore()
                self.assertEqual(owner.data["restoration"], "unverified")
                self.assertEqual(rig.inputs, [])
                self.assertEqual(rig.model, contract.MODEL)

    def test_unrelated_saved_pair_or_sweep_changes_block_general_restoration(self):
        for key in ("mainVolume", "mutedVolume", "savedMainVolume", "savedMutedVolume", "sweepDefinitions"):
            with self.subTest(key=key), tempfile.TemporaryDirectory() as directory:
                rig = ProgrammingRig(directory)
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    owner = rig.owner()
                    owner.change(rig.initial, False)
                    changed = deepcopy(rig.model)
                    if key == "sweepDefinitions":
                        changed[key][0]["upperMHz"] += 1
                    else:
                        changed[key] = (changed[key] + 1) % 10
                    rig.events.append(command(0x01, (), changed, rig.clock(), rig.sequence + 1))
                    with self.assertRaises(Incomplete):
                        owner.restore()
                self.assertEqual(rig.input_cases, ["x"])
                self.assertEqual(owner.data["restoration"], "unverified")

    def test_real_baseline_requires_only_selected_ui_bit_and_keeps_all_wire_guards(self):
        for case_id, wanted in ((None, True), ("x", True), ("k", True), ("laser", False)):
            with self.subTest(case_id=case_id), tempfile.TemporaryDirectory() as directory:
                fields = subject.read_programming_fields(summary())
                self.assertIsNone(fields["laser_enabled"])
                row = contract.observation("fresh-general", 160)
                row["fields"] = fields
                driver = SimpleNamespace(device=object(), observations=[row], actions=[], observation_errors=[])
                runner = SimpleNamespace(replay=SimpleNamespace(events=deepcopy(contract.case()[0][:4])))
                navigation = subject._Navigation(runner, driver, {}, Path(directory) / "proof.json")
                def once(*args, **options):
                    return options["judge"](deadline_ns=options["deadline_ns"], observed_until_ns=400)
                with patch.object(subject, "_wait_app", once):
                    if wanted:
                        result = navigation.baseline("case-baseline", after_event_index=0, deadline_ns=400,
                                                     expected_model=contract.MODEL, case_id=case_id)
                        self.assertEqual(result["model"], contract.MODEL)
                        self.assertIsNone(result["witness"]["fields"]["laser_enabled"])
                    else:
                        with self.assertRaises(Incomplete):
                            navigation.baseline("case-baseline", after_event_index=0, deadline_ns=400,
                                                expected_model=contract.MODEL, case_id=case_id)
        for defect in ("own_ui", "missing_reply", "nonowned_model"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                row = contract.observation("fresh-negative", 160)
                row["fields"] = subject.read_programming_fields(summary())
                events = deepcopy(contract.case()[0][:4])
                if defect == "own_ui":
                    row["fields"]["x_enabled"] = None
                elif defect == "missing_reply":
                    events.pop()
                else:
                    events[1]["modelState"]["savedMainVolume"] = 0
                driver = SimpleNamespace(device=object(), observations=[row], actions=[], observation_errors=[])
                navigation = subject._Navigation(SimpleNamespace(replay=SimpleNamespace(events=events)), driver, {},
                                                  Path(directory) / "proof.json")
                with patch.object(subject, "_wait_app", once), self.assertRaises(Incomplete):
                    navigation.baseline("negative", after_event_index=0, deadline_ns=400,
                                        expected_model=contract.MODEL, case_id="x")


class ProgrammingNavigationTests(unittest.TestCase):
    def test_sweep_inherited_reconnect_keeps_its_existing_general_baseline_signature(self):
        import jbv1_sweeps as sweeps

        with tempfile.TemporaryDirectory() as directory:
            states = iter((10, None, 11))
            device = SimpleNamespace(process_state=lambda package: {"pid": (value := next(states)),
                "returncode": 1 if value is None else 0, "boot_id": "fixture-boot"},
                force_stop=lambda package: None, launch=lambda package: None)
            row = contract.observation("sweep-general-read", 160)
            row["fields"] = sweeps.read_fields(summary())
            self.assertIsNone(row["fields"].get("laser_enabled"))
            driver = SimpleNamespace(device=device, observations=[row], actions=[], observation_errors=[], boot_id="fixture-boot")
            runner = SimpleNamespace(replay=SimpleNamespace(events=deepcopy(contract.case()[0][:4])))
            proof = {"app_lifecycle": []}
            navigation = sweeps._Navigation(runner, driver, proof, Path(directory) / "proof.json")
            navigation.wait = lambda *args, **options: None
            navigation.connect = lambda *args, **options: 0
            def once(*args, **options):
                return options["judge"](deadline_ns=options["deadline_ns"], observed_until_ns=400)
            with patch.object(sweeps, "_wait_app", once):
                result = navigation.reconnect("sweep-general", deadline_ns=10**30, expected_model=contract.MODEL)
            self.assertEqual(result["model"], contract.MODEL)
            self.assertEqual(result["wire"]["baseline_event_index"], 1)
            self.assertTrue(proof["app_lifecycle"][-1]["complete"])
            self.assertIsNone(driver.programming_case)

    def test_cold_reopen_requires_actual_stop_new_process_and_same_boot_before_any_connect(self):
        for states in ((10, 10, 11), (10, None, 10), (10, None, 11)):
            with self.subTest(states=states), tempfile.TemporaryDirectory() as directory:
                values = iter(states)
                device = SimpleNamespace(process_state=lambda package: {"pid": (value := next(values)),
                    "returncode": 1 if value is None else 0, "boot_id": "fixture-boot"},
                    force_stop=lambda package: None, launch=lambda package: None)
                driver = SimpleNamespace(device=device, observations=[], actions=[], observation_errors=[], boot_id="fixture-boot")
                proof = {"app_lifecycle": []}
                navigation = subject._Navigation(SimpleNamespace(), driver, proof, Path(directory) / "proof.json")
                connects = []
                navigation.wait = lambda *a, **kw: None
                navigation.connect = lambda *a, **kw: connects.append(True) or 0
                navigation.baseline = lambda *a, **kw: {"witness": {"source_id": "fresh"}, "wire": {"baseline_event_index": 1}}
                if states == (10, None, 11):
                    navigation.reconnect("readback", deadline_ns=10**30)
                    self.assertEqual(connects, [True])
                    self.assertTrue(proof["app_lifecycle"][-1]["complete"])
                else:
                    with self.assertRaises(Incomplete):
                        navigation.reconnect("readback", deadline_ns=10**30)
                    self.assertEqual(connects, [])


def image_snapshot(start, end, *, boot="image-boot", helper="b" * 64, text="FL", x_text="XO"):
    tree = ET.fromstring(summary(x_text, laser_text=text).raw_xml)
    for item in tree.iter("node"):
        if item.get("resource-id", "").endswith("/tvLaserEnabled"):
            item.set("bounds", f"[{BOUNDS[0]},{BOUNDS[1]}][{BOUNDS[2]},{BOUNDS[3]}]")
    raw = ET.tostring(tree, encoding="unicode")
    return UiSnapshot(nodes=parse_ui(raw), raw_xml=raw, host_start_ns=start, host_end_ns=end,
        device_uptime_before_s=start / 1e9, device_uptime_after_s=end / 1e9,
        foreground_activity=subject.PACKAGE + "/.V1Screen", boot_id=boot, observation_backend="observer",
        observer_apk_sha256=helper, observer_protocol="1", observer_version="fixture-helper",
        device_observation_start_ns=start, device_observation_end_ns=end)


class ImageDevice:
    def __init__(self, before, after, *, color=(204, 0, 0), shot_bounds=(120, 130), image=None):
        self.samples = iter((before, after))
        self.timeout_s, self.shots, self.shot_bounds = 1, 0, shot_bounds
        self.pixels = np.zeros((128, 200, 3), dtype=np.uint8)
        glyph = laser_pixels(color) if image is None else image
        self.pixels[:glyph.shape[0], :glyph.shape[1]] = glyph

    def snapshot(self, *, deadline_ns=None):
        return next(self.samples)

    def screenshot(self, path, *, deadline_ns=None):
        self.shots += 1
        self.screenshot_deadline=deadline_ns
        Image.fromarray(self.pixels).save(path)
        return {"path": str(path), "host_start_ns": self.shot_bounds[0], "host_end_ns": self.shot_bounds[1]}


class ProgrammingImageBracketTests(unittest.TestCase):
    def driver(self, directory, **options):
        device = ImageDevice(options.pop("before", image_snapshot(100, 110)),
            options.pop("after", image_snapshot(140, 150)), **options)
        driver = subject.ProgrammingDriver(device, Path(directory) / "android", session_id="image-session",
                                           package=subject.PACKAGE, read_fields=subject.read_programming_fields)
        driver.programming_case = "laser"
        return driver, device

    def test_explicit_x_k_and_equipment_phases_skip_foreign_map_laser_images(self):
        map_image = laser_pixels()
        map_image[np.max(map_image, axis=2) == 0] = (20, 100, 40)
        for phase in (None, "x", "k", "laser"):
            with self.subTest(phase=phase), tempfile.TemporaryDirectory() as directory:
                driver, device = self.driver(directory, image=map_image)
                driver.programming_case = phase
                row = driver.observe("map_behind_laser")
                self.assertEqual(device.shots, int(phase == "laser"))
                self.assertIs(row["fields"]["x_enabled"], True)
                self.assertIs(row["fields"]["k_enabled"], True)
                self.assertIsNone(row["fields"]["laser_enabled"])
                driver.revalidate_visual_observations()

    def test_independent_image_values_cover_full_ui_image_ui_bracket_and_raw_sources_rejoin(self):
        for color, expected in (((204, 0, 0), True), ((48, 48, 48), False)):
            with self.subTest(color=color), tempfile.TemporaryDirectory() as directory:
                driver, device = self.driver(directory, color=color)
                row = driver.observe("laser_read")
                self.assertEqual(device.shots, 1)
                self.assertIs(row["fields"]["laser_enabled"], expected)
                self.assertEqual(row["host_bounds_ns"], [100, 150])
                evidence = row["programming_visual"]
                self.assertEqual(evidence["screenshot"]["host_bounds_ns"], [120, 130])
                self.assertTrue(all((driver.directory / evidence[key]["path"]).exists()
                                    for key in ("before_xml", "after_xml", "screenshot")))
                driver.revalidate_visual_observations()

    def test_context_transition_partial_glyph_and_unsupported_laser_caption_remain_unknown(self):
        broken = laser_pixels()
        broken[18:21, 15:24] = 0
        for options in ({"after": image_snapshot(140, 150, x_text="X")}, {"image": broken},
                        {"before": image_snapshot(100, 110, text="FL-R")}):
            with self.subTest(options=list(options)), tempfile.TemporaryDirectory() as directory:
                driver, device = self.driver(directory, **options)
                row = driver.observe("uncertain_laser")
                self.assertIsNone(row["fields"]["laser_enabled"])
                driver.revalidate_visual_observations()
                if "before" in options:
                    self.assertEqual(device.shots, 0)

    def test_sibling_reindexing_preserves_semantic_context_and_capture_deadline(self):
        def indexed(sample,index,attribute="index"):
            tree=ET.fromstring(sample.raw_xml)
            for node in tree.iter("node"):
                if node.get("resource-id","").endswith("/tvJBV1info"):
                    node.set(attribute,str(index))
            raw=ET.tostring(tree,encoding="unicode")
            return replace(sample,raw_xml=raw,nodes=parse_ui(raw))
        with tempfile.TemporaryDirectory() as directory:
            before=indexed(image_snapshot(100,110),20)
            after=indexed(image_snapshot(140,150),19)
            driver,device=self.driver(directory,before=before,after=after)
            row=driver.observe("sibling_changed",deadline_ns=10**30)
            self.assertIs(row["fields"]["laser_enabled"],True)
            self.assertEqual(device.screenshot_deadline,10**30)
            evidence=row["programming_visual"]
            self.assertIn('index="20"',(driver.directory/evidence["before_xml"]["path"]).read_text())
            self.assertIn('index="19"',(driver.directory/evidence["after_xml"]["path"]).read_text())
            driver.revalidate_visual_observations()
        for key,value in (("text","changed"),("bounds","[1,1][40,40]"),("class","android.view.View"),
                          ("enabled","false"),("visible-to-user","false"),("actions","4")):
            with self.subTest(attribute=key),tempfile.TemporaryDirectory() as directory:
                tree=ET.fromstring(image_snapshot(140,150).raw_xml)
                for node in tree.iter("node"):
                    if node.get("resource-id","").endswith("/tvJBV1info"):
                        node.set(key,value)
                raw=ET.tostring(tree,encoding="unicode")
                after=replace(image_snapshot(140,150),raw_xml=raw,nodes=parse_ui(raw))
                driver,_=self.driver(directory,after=after)
                self.assertIsNone(driver.observe("semantic_change")["fields"]["laser_enabled"])

    def test_crossed_boot_helper_and_outside_capture_bounds_never_produce_admitted_image_state(self):
        for options in ({"after": image_snapshot(140, 150, boot="new-boot")},
                        {"after": image_snapshot(140, 150, helper="c" * 64)},
                        {"shot_bounds": (90, 130)}, {"shot_bounds": (120, 145)}):
            with self.subTest(options=list(options)), tempfile.TemporaryDirectory() as directory:
                driver, _ = self.driver(directory, **options)
                with self.assertRaises(Incomplete):
                    driver.observe("invalid_bracket")
                self.assertEqual(driver.observations, [])
                self.assertTrue(list(driver.directory.glob("laser-*-before.xml")))
                self.assertTrue(list(driver.directory.glob("laser-*-after.xml")))

    def test_source_or_stored_value_tampering_is_rejected_against_original_xml_and_pixels(self):
        for defect in ("png", "before_xml", "ordinary_xml", "laser_value", "k_value", "end_time"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                driver, _ = self.driver(directory)
                row = driver.observe("original_laser")
                evidence = row["programming_visual"]
                if defect == "png":
                    (driver.directory / evidence["screenshot"]["path"]).write_bytes(b"changed")
                elif defect == "before_xml":
                    (driver.directory / evidence["before_xml"]["path"]).write_text("<hierarchy/>")
                elif defect == "ordinary_xml":
                    (driver.directory / row["ui_xml_path"]).write_text("<hierarchy/>")
                elif defect == "laser_value":
                    row["fields"]["laser_enabled"] = False
                elif defect == "k_value":
                    row["fields"]["k_enabled"] = False
                else:
                    row["host_bounds_ns"][1] = 115
                with self.assertRaises(Incomplete):
                    driver.revalidate_visual_observations()

    def test_budget_refuses_new_screenshot_and_retains_completed_semantic_read(self):
        with tempfile.TemporaryDirectory() as directory:
            driver, device = self.driver(directory)
            with self.assertRaises(AndroidObservationDeadline):
                driver.observe("too_late_for_image", deadline_ns=200)
            self.assertEqual(device.shots, 0)
            self.assertEqual(len(driver.observations), 1)
            self.assertIsNone(driver.observations[0]["fields"]["laser_enabled"])


if __name__ == "__main__":
    unittest.main()
