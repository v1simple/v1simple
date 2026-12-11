import hashlib
import json
import unittest
from copy import deepcopy
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import Mock, patch

from android import parse_ui
from behavior_state import Incomplete
from jbv1_profile_editor import (
    CATALOG_ACTIVITY,
    read_profile_catalog,
    read_profile_editor,
)
from jbv1_profiles import (
    Navigation,
    Owner,
    load_detector_model,
    owned_save_source,
    read_fields,
    run_profiles,
)
from test_jbv1_profile_contract import MODEL, fixture
from test_jbv1_profile_editor import catalog, editor, node, snap


class ProfileRuntimeTests(unittest.TestCase):
    def test_profile_menu_labels_are_exact_and_activity_scoped(self):
        import xml.etree.ElementTree as ET
        package = "com.johnboysoftware.jbv1"
        for activity, correct in (("MainActivity","Profiles"),("V1Screen","PROFILES")):
            for variation in ("correct","wrong_case","wrong_text","hidden","duplicate"):
                with self.subTest(activity=activity,variation=variation):
                    root=ET.Element("hierarchy")
                    label=correct if variation not in ("wrong_case","wrong_text") else (correct.swapcase() if variation=="wrong_case" else "Profile")
                    target=node(root,"tvProfiles",text=label,**{"class":"android.widget.TextView","visible-to-user":"false" if variation=="hidden" else "true"})
                    if variation=="duplicate":root.append(deepcopy(target))
                    snapshot=snap(root,package+"/."+activity);snapshot.nodes=parse_ui(snapshot.raw_xml)
                    result=read_fields(snapshot)
                    self.assertIs(result["profiles_menu_visible"],variation=="correct")
                    self.assertEqual(result["profiles_menu_text"],correct if variation=="correct" else None)

    def test_connected_menu_click_uses_fresh_scoped_observed_text(self):
        driver=SimpleNamespace(actions=[],observe=Mock(return_value={"fields":{"screen":"v1","connected":True}}),
            semantic_click=Mock(return_value={"host_bounds_ns":[100,110]}),device=SimpleNamespace())
        nav=Navigation(SimpleNamespace(),driver,{},Path("unused"));nav.save=Mock()
        nav.wait=Mock(side_effect=[{"fields":{"profiles_menu_text":"PROFILES","profiles_menu_visible":True}},
                                  {"fields":{"screen":"profiles_catalog"}}])
        nav.catalog(deadline_ns=1000)
        self.assertEqual(driver.semantic_click.call_args.args[1].text,"PROFILES")

    def test_idless_toolbar_uses_existing_semantic_selector_tap(self):
        action = {"host_bounds_ns": [100,110]}
        driver = SimpleNamespace(observe=Mock(return_value={"fields": {"screen": "programming"}}),
            tap=Mock(return_value=action), semantic_click=Mock(side_effect=AssertionError("id-less toolbar is not a native action16 anchor")),
            device=SimpleNamespace())
        nav = Navigation(SimpleNamespace(), driver, {}, Path("unused"))
        nav.save = Mock()
        nav.wait = Mock(return_value={"fields": {"screen": "profiles_catalog"}})
        nav.catalog(deadline_ns=1000)
        nav.leave_catalog(deadline_ns=1000)
        self.assertEqual(driver.tap.call_count,2)
        driver.semantic_click.assert_not_called()
        for call in driver.tap.call_args_list:
            selector=call.args[1]
            self.assertEqual(selector.content_desc,"Navigate up")
            self.assertEqual(selector.class_name,"android.widget.ImageButton")
            self.assertEqual(selector.package,"com.johnboysoftware.jbv1")
            self.assertTrue(selector.visible)

    def owner(self, directory):
        data = fixture()
        events, before, action, observations, expected = data
        driver = SimpleNamespace(observations=observations, actions=[action], directory=Path(directory)/"android")
        driver.directory.mkdir()
        runner = SimpleNamespace(directory=directory, replay=SimpleNamespace(events=events, health_problem=lambda: None),
                                 pump=lambda: None, wait=lambda _: None)
        proof = {"upstream_anchor_index": 1}
        seed=Path(directory)/"jbv1/fixture-original.json"
        seed.parent.mkdir()
        seed.write_text(json.dumps(MODEL))
        proof["fixture_source"]={"selected_model_path":"jbv1/fixture-original.json",
                                 "selected_model_sha256":hashlib.sha256(seed.read_bytes()).hexdigest()}
        nav = SimpleNamespace(runner=runner, driver=driver, proof=proof, save=lambda: None)
        fields = read_profile_editor(snap(editor("Current")))
        logical = {"fields": fields}
        rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
        original = {"model": deepcopy(MODEL), "wire": {"baseline_event_index": 1, "transport_generation": 1}}
        owner = Owner(runner, nav, original, rows, logical, {"identity": {"git": "fixture", "image": "a"*64}})
        intent = {"id": 1, "restoring": False, "enabled": False, "before_ui": before,
            "before_model": deepcopy(MODEL), "target_user_bytes": expected["userBytes"], "action": action,
            "event_start_index": 4, "pending_ns": 190, "receipt_deadline_ns": 300,
            "workflow_deadline_ns": 400, "closed_ns": 300, "event_end_index": 8,
            "association_witness": None, "baseline": original["wire"], "status": "verified",
            "result": {"result": "PASS"}}
        owner.data["intents"].append(intent)
        return owner, nav, data, rows, fields

    def test_live_owner_requires_exact_actual_save_and_model_history(self):
        with TemporaryDirectory() as directory:
            owner, _, data, _, _ = self.owner(directory)
            self.assertEqual(owner.current(), data[-1])
        for alteration in ("unowned13", "wrong_source", "wrong_context", "nonowned_model", "retired", "generation"):
            with self.subTest(alteration=alteration), TemporaryDirectory() as directory:
                owner, _, data, _, _ = self.owner(directory)
                changed = deepcopy(data[0])
                if alteration == "unowned13": owner.data["intents"] = []
                elif alteration == "wrong_source": owner.data["intents"][0]["action"]["source_id"] = "missing"
                elif alteration == "wrong_context": owner.data["intents"][0]["action"]["control_receipt"]["context_validated"] = "false"
                elif alteration == "nonowned_model": changed[-3]["modelState"]["mainVolume"] = 8
                elif alteration == "retired": changed.append({"state": "session_transport", "active": False})
                else: changed[-3]["transportGeneration"] = 2
                with self.assertRaises(Incomplete): owner.current(changed)

    def test_request_only_uncertain_save_can_compensate_actual_effect_but_never_qualifies(self):
        with TemporaryDirectory() as directory:
            owner, _, data, _, _ = self.owner(directory)
            intent = owner.data["intents"][0]
            action = intent["action"]
            action.update(outcome="error", error_code="uncertain_dispatch")
            receipt = action["control_receipt"]
            for key in ("accepted", "action_attempted", "context_validated", "context_mode", "context_count"):
                receipt.pop(key, None)
            receipt["response_admitted"] = False
            self.assertIsNotNone(owned_save_source(intent, data[3]))
            self.assertEqual(owner.current(), data[-1])
            self.assertEqual(owner.grade(intent)["result"], "INCOMPLETE")
            action["raw_source"]["sha256"] = "c"*64
            with self.assertRaises(Incomplete): owner.current()

    def test_failed_live_qualification_stays_failed_after_independent_preservation(self):
        with TemporaryDirectory() as directory:
            owner, nav, data, rows, fields = self.owner(directory)
            owner.data["intents"][0].update(status="not_verified", result={"result": "FAIL", "reason": "original failure"})
            changed_fields = deepcopy(fields)
            changed_fields["user_bytes"] = data[-1]["userBytes"]
            changed_fields["laser_enabled"] = False
            nav.reopened = Mock(return_value={"wire": {"model": data[-1]}, "editor": {"fields": changed_fields},
                "catalog": {"fields": {"screen": "profiles_catalog", "catalog": rows}}})
            nav.catalog = Mock(return_value={"fields": {"catalog": rows}})
            nav.leave_catalog = Mock()
            restored = {"wire": {"model": MODEL}, "editor": {"fields": fields}}
            with patch.object(owner, "current", side_effect=[data[-1], MODEL]), patch.object(owner, "change", return_value=restored) as change:
                owner.restore()
            self.assertEqual(change.call_count, 1)
            self.assertTrue(change.call_args.kwargs["restoring"])
            self.assertEqual(owner.data["restoration"], "verified")
            self.assertEqual(owner.data["intents"][0]["result"]["result"], "FAIL")

    def test_existing_uncertain_original_save_is_not_repeated(self):
        with TemporaryDirectory() as directory:
            owner, nav, data, rows, fields = self.owner(directory)
            owner.data["intents"].append({"id": 2, "restoring": True})
            nav.reopened = Mock(return_value={"wire": {"model": data[-1]}, "editor": {"fields": fields},
                "catalog": {"fields": {"screen": "profiles_catalog", "catalog": rows}}})
            with patch.object(owner, "current", return_value=data[-1]), patch.object(owner, "change") as change, self.assertRaises(Incomplete):
                owner.restore()
            change.assert_not_called()

    def test_saved_body_changed_with_wire_original_gets_cleanup_only_original_save(self):
        with TemporaryDirectory() as directory:
            owner, nav, data, rows, fields = self.owner(directory)
            owner.data["intents"][0].update(status="not_verified", result={"result": "INCOMPLETE", "reason": "write not observed"})
            changed = deepcopy(fields)
            changed["user_bytes"] = data[-1]["userBytes"]
            changed["laser_enabled"] = changed["checked"]["cbLaser"] = False
            read = {"wire": {"model": MODEL}, "editor": {"fields": changed},
                    "catalog": {"fields": {"screen": "profiles_catalog", "catalog": rows}}}
            nav.reopened = Mock(return_value=read)
            nav.catalog = Mock(return_value={"fields": {"catalog": rows}})
            nav.leave_catalog = Mock()
            returned = {"wire": {"model": MODEL}, "editor": {"fields": fields}}
            with patch.object(owner, "current", return_value=MODEL), patch.object(owner, "change", return_value=returned) as change:
                owner.restore()
            self.assertEqual(change.call_count, 1)
            self.assertTrue(change.call_args.kwargs["body_only"])
            self.assertTrue(change.call_args.kwargs["restoring"])
            self.assertEqual(owner.data["restoration"], "verified")
            self.assertEqual(owner.data["intents"][0]["result"]["result"], "INCOMPLETE")

    def test_body_only_save_is_once_and_never_invokes_one_bit_grader(self):
        with TemporaryDirectory() as directory:
            owner, nav, data, rows, fields = self.owner(directory)
            owner.data["intents"][0].update(status="not_verified", result={"result": "INCOMPLETE"})
            changed_fields = deepcopy(fields)
            changed_fields["user_bytes"] = data[-1]["userBytes"]
            changed_fields["laser_enabled"] = changed_fields["checked"]["cbLaser"] = False
            logical = {"fields": changed_fields, "witness": data[1], "association_witness": None}
            restored = {"wire": {"model": MODEL}, "editor": {"fields": fields},
                        "catalog": {"fields": {"screen": "profiles_catalog", "catalog": rows}}}
            nav.wait = Mock(side_effect=[{"fields": fields}, {"fields": {"screen": "profiles_catalog"}}])
            nav.leave_catalog = Mock()
            nav.reopened = Mock(return_value=restored)
            off_to_on = fixture(data[-1], True)
            save = off_to_on[2]
            save["host_bounds_ns"] = [500, 510]
            owner.driver.semantic_click = Mock(side_effect=[{"host_bounds_ns": [170, 180]}, save])
            with patch.object(owner, "current", return_value=MODEL), patch.object(owner, "grade", side_effect=AssertionError("cleanup cannot qualify a one-bit write")), patch("jbv1_profiles.time.monotonic_ns", return_value=190):
                owner.change({"model": MODEL, "wire": {"baseline_event_index": 1}}, logical, True, restoring=True, body_only=True)
            self.assertEqual(owner.driver.semantic_click.call_count, 2)
            self.assertEqual(owner.driver.semantic_click.call_args_list[1].args[1].resource_id, "com.johnboysoftware.jbv1:id/btSave")
            last = owner.data["intents"][-1]
            self.assertEqual(last["status"], "preservation_verified")
            self.assertEqual(last["result"]["result"], "INCOMPLETE")
            self.assertEqual(last["preservation_result"]["result"], "PASS")

    def test_seal_rejects_tampered_final_artifact_and_never_promotes_live_failure(self):
        with TemporaryDirectory() as directory:
            owner, _, data, _, _ = self.owner(directory)
            folder = Path(directory)/"jbv1/replay"
            folder.mkdir(parents=True)
            path = folder/"behavior_replay_result.json"
            final = {"events": [*data[0], {"state": "stopping", "sessionTransportActive": True}, {"state": "stopped"}],
                     "graceful_stop_confirmed": True, "returncode": 0}
            raw = json.dumps(final).encode()
            path.write_bytes(raw)
            owner.runner.replay = None
            owner.data["restoration"] = "verified"
            digest = hashlib.sha256(raw).hexdigest()
            path.write_bytes(raw+b" ")
            with self.assertRaises(Incomplete): owner.seal(digest)
            self.assertEqual(owner.data["restoration"], "unverified")
            path.write_bytes(raw)
            owner.driver.observations = []
            owner.data["restoration"] = "verified"
            owner.data["intents"][0].update(status="not_verified", result={"result": "FAIL"})
            with patch.object(owner, "current", return_value=MODEL), self.assertRaises(Incomplete):
                owner.seal(digest)
            self.assertEqual(owner.data["qualification_evidence"], "unverified")
            self.assertEqual(owner.data["intents"][0]["result"]["result"], "FAIL")
            self.assertEqual(owner.data["restoration"], "verified")

    def test_seed_hash_or_selected_fixture_refuses_before_android_selection(self):
        with TemporaryDirectory() as directory:
            path = Path(directory)/"fixture.json"
            raw = json.dumps({"original_model": {**MODEL, "userBytes": [255]*6}}).encode()
            path.write_bytes(raw)
            runner = SimpleNamespace(journal=SimpleNamespace(value={"baseline": {"device": {"proxy_ble": True},
                "obd": {"enabled": False}, "slots": {"enabled": False}}}),
                args=SimpleNamespace(detector_model=str(path), detector_model_sha256=hashlib.sha256(raw).hexdigest()))
            with patch("jbv1_profiles.AndroidDevice.select") as select:
                with self.assertRaises(Incomplete): run_profiles(runner)
                select.assert_not_called()


class DetectorModelInputTests(unittest.TestCase):
    def test_canonical_and_owned_envelope_retain_exact_caller_model(self):
        for value in (MODEL,{"schema":1,"original_model":MODEL,"restoration":"unverified"}):
            with self.subTest(envelope="original_model" in value),TemporaryDirectory() as temporary:
                path=Path(temporary)/"model.json";path.write_text(json.dumps(value))
                result=load_detector_model(path)
                self.assertEqual(result["model"],MODEL)
                self.assertEqual(result["source"]["sha256"],hashlib.sha256(path.read_bytes()).hexdigest())
                self.assertIn("caller-supplied",result["source"]["authority"])

    def test_changed_input_invalid_model_and_ambiguous_envelope_refused(self):
        for value in ([],{**MODEL,"original_model":MODEL},{**MODEL,"mode":True},
                      {**MODEL,"userBytes":[255]*6},{**MODEL,"sweepDefinitions":MODEL["sweepDefinitions"]*2}):
            with self.subTest(value=value),TemporaryDirectory() as temporary:
                path=Path(temporary)/"model.json";path.write_text(json.dumps(value))
                with self.assertRaises(ValueError):load_detector_model(path)
        with TemporaryDirectory() as temporary:
            path=Path(temporary)/"model.json";path.write_text(json.dumps(MODEL))
            with self.assertRaises(ValueError):load_detector_model(path,expected_sha256="0"*64)
            link=Path(temporary)/"link.json";link.symlink_to(path)
            with self.assertRaises(ValueError):load_detector_model(link)
