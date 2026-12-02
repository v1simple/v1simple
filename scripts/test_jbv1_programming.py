"""Programming summary evidence and preserving runtime; no hardware access."""
import base64
from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from android import parse_ui
from behavior_state import Incomplete, atomic_json
import jbv1_programming as subject
from jbv1 import SUPPORTED_VERSION
import test_jbv1_programming_contract as contract
from test_jbv1_controls import command
from test_jbv1_settings import node


def summary(text="XO", *, visible="true", duplicate=False, activity="V1Screen", metadata=True):
    prefix = subject.PACKAGE + ":id/"
    contents = node(prefix + "tvStatus", "L") + node(prefix + "tvProfileSweeps", "Unknown")
    if metadata:
        contents += node(prefix + "tvJBV1info", SUPPORTED_VERSION + " fixture") + node(prefix + "tvV1C", "GN2")
    contents += node(prefix + "tvXEnabled", text, **{"visible-to-user": visible})
    if duplicate:
        contents += node(prefix + "tvXEnabled", text)
    raw = "<hierarchy>" + contents + "</hierarchy>"
    return SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw),
                           foreground_activity=subject.PACKAGE + "/." + activity)


class ProgrammingReaderTests(unittest.TestCase):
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
        if self.no_input:
            raise Incomplete("native target unavailable before input")
        source = self.driver.observations[-1]
        action = contract.action(source, value)
        start = self.clock()
        action["host_bounds_ns"] = [start, start + 10]
        payload = json.loads(base64.b64decode(action["control_receipt"]["request_target_base64"]))
        payload["selector"] = subject._selector_dict(selector)
        action["control_receipt"]["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
        updated = deepcopy(self.model)
        updated["userBytes"][0] ^= 1
        if not self.no_wire:
            self.sequence += 1
            event = command(0x13, updated["userBytes"], updated, start + 2, self.sequence)
            if self.delayed:
                self.pending = event
            else:
                self.model = updated
                self.events.append(event)
        self.inputs.append(value)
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

    def reconnect(self, label, *, deadline_ns, expected_model=None):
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
        self.driver.observations.append(source)
        wire = subject.find_user_bytes_baseline(self.events, self.model, before_ns=source["host_bounds_ns"][0],
                                               after_event_index=index)
        return {"model": deepcopy(self.model), "witness": source, "wire": wire}

    def owner(self):
        return subject._Owner(self, self.navigation, self.initial,
                              {"identity": self.proof["identity"], "boot_id": "fixture-boot"})


class ProgrammingOwnerTests(unittest.TestCase):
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


class ProgrammingNavigationTests(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
