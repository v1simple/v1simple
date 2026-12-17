"""Run the actual multiple entry function through the full shared collector."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import test_jbv1_multiple_alerts as helpers
import jbv1_multiple_alerts as subject

import test_jbv1_alerts_runtime as flow
NS=subject.NS


def resolved():
    return {"schemaVersion":2,"origin":"external","samples":[
        {"sourceIndex":index,"offsetSeconds":index/3,"phase":f"external_{index//360}",
         "muted":False,"scenarioArrowBlink":False,"alerts":subject._expected_alerts(index//360,resolved=True)}
        for index in range(2520)]}


class MultipleCollectorFlowTests(unittest.TestCase):
    def test_evidence_retains_wrong_warning_and_missing_clear_across_both_connects(self):
        def snapshot(index):
            if index == 6:
                return flow.ui(blank=False)
            return flow.ui(frequency="24.199", band="K band", status="1", secondary="L")

        with tempfile.TemporaryDirectory() as value, patch.object(
                subject, "grade_android_phase", side_effect=AssertionError("graded a warning during capture")):
            root = Path(value)
            runner, proof, state, error = flow.CollectorFlowTests().exercise(root, subject.collector,
                make_resolved=resolved, make_bundle=helpers.bundle, make_snapshot=snapshot,
                run_case=subject.run_multiple_alerts, proof_file=subject.PROOF_FILE, evidence_only=True)
            self.assertIsNone(error, str(error))
            self.assertTrue(proof["collection_completed"])
            self.assertEqual(state["query"], 2)
            self.assertEqual(len(proof["phases"]), 6)
            self.assertEqual(proof["original_wire"]["witness"]["fields"]["frequency"], "24.199")
            self.assertIsNone(proof["final_wire"]["witness"]["fields"]["primary_idle_observed"])
            for phase in proof["phases"]:
                for read in ("native", "settled_native"):
                    self.assertEqual(phase[read]["result"], "CAPTURED")
            with subject._collector_case():
                self.assertEqual(subject.collector._raw_observations(root, proof), proof["android_observations"])
            self.assertEqual(state["calls"].count("target_admission"), 1)
            self.assertIsNone(runner.replay)

    def test_wire_needs_selected_connection_and_fresh_six_byte_reply(self):
        from test_jbv1_programming_contract import accepted_reply, queued_reply
        connection = {"action": {"host_bounds_ns": [10, 20]}, "after_event_index": 1, "deadline_ns": 100}
        queued = queued_reply(flow.MODEL["userBytes"], 40, 1)
        events = [{"state": "session_transport", "active": True}, flow.command(0x11, when=30),
                  queued, accepted_reply(queued, 50)]
        expected = {"screen": "v1", "connected": True, "mode": "L"}
        witness = {"host_bounds_ns": [60, 70], "fields": {**expected, "profile_label": "Unknown"}}

        def read(rows=events, observation=witness, boundary=connection, capture_only=True):
            replay = SimpleNamespace(events=rows, health_problem=lambda: None)
            runner = SimpleNamespace(replay=replay, pump=lambda: None)
            driver = SimpleNamespace(observe=lambda *args, **kwargs: observation)
            with patch.object(subject.collector.time, "monotonic_ns", side_effect=[55, 100]):
                return subject.collector._wire_baseline(runner, driver, flow.MODEL, boundary,
                                                        capture_only=capture_only, label="wire")

        self.assertEqual(read()["readback_ns"], 50)
        with self.assertRaises(subject.Incomplete):
            read(capture_only=False)
        for field, value in (("screen", "other"), ("connected", False), ("mode", "A"), ("profile_label", "Other")):
            with self.subTest(field=field), self.assertRaises(subject.Incomplete):
                read(observation={**witness, "fields": {**witness["fields"], field: value}})
        with self.assertRaises(subject.Incomplete):
            read(rows=events[:-1])
        with self.assertRaises(subject.Incomplete):
            read(boundary={**connection, "after_event_index": 2})
        with self.assertRaises(subject.Incomplete):
            read(observation={**witness, "host_bounds_ns": [60, 101]})

    def test_entry_runs_real_two_row_case_all_six_advances_and_unique_analyzer_checks(self):
        def snapshot(index):
            alerts=subject.phase_alerts(index)
            if not alerts:return helpers.helpers.ui()
            # At handoff the app is allowed to keep its own selected identity.
            # This raw UI fixture deliberately differs from source priority.
            selected=next(row for row in alerts if row["priority"])
            if index==4:selected=next(row for row in alerts if not row["priority"])
            return helpers.helpers.ui(frequency=f"{selected['frequencyMHz']/1000:.3f}",band="Ka band",
                status=str(len(alerts)),secondary="L")
        released = []
        def run_shared(runner):
            runner.args.suite = "jbv1-multiple-alerts"
            runner.args.finalizer = object()
            def close(completed, *, after_recording):
                self.assertTrue(completed)
                self.assertIsNone(runner.replay)
                self.assertIs(after_recording, runner.observe_replay_target)
                released.append(True)
                after_recording()
            runner.camera.release = close
            return subject.run_multiple_alerts(runner)
        with tempfile.TemporaryDirectory() as value:
            root=Path(value)
            runner,proof,state,error=flow.CollectorFlowTests().exercise(root,subject.collector,
                make_resolved=resolved,make_bundle=helpers.bundle,make_snapshot=snapshot,
                run_case=run_shared,proof_file=subject.PROOF_FILE)
            self.assertIsNone(error,str(error))
            self.assertTrue(proof["collection_completed"])
            self.assertEqual(released, [True])
            self.assertTrue(runner.capture_finished)
            self.assertEqual(state["calls"].count("target_admission"), 1)
            self.assertEqual([(row["name"],row["phase_index"]) for row in proof["stages"]],list(subject.STAGES))
            self.assertEqual([row["phase"]["phase_index"] for row in proof["phases"]],list(range(1,7)))
            self.assertEqual([item for item in state["calls"] if isinstance(item,tuple)],[("advance",i) for i in range(1,7)])
            self.assertEqual([len(row["phase"]["accepted_bundle"]) for row in proof["phases"]],[2,3,3,3,2,2])
            handoff=proof["phases"][3]["native"]
            self.assertEqual(handoff["observed_app_primary_frequency"],"34.700")
            self.assertEqual(handoff["source_priority_frequency"],"34.850")
            self.assertFalse(handoff["app_primary_matches_source_priority"])
            self.assertEqual(proof["phases"][1]["native"]["witness"]["fields"]["counter"],"2")
            self.assertEqual(state["query"],2)
            self.assertEqual(proof["source_audit"]["non_target_device_ids"],list(range(8)))
            self.assertEqual(state["calls"].count("source_finish"),1)
            self.assertIsNone(runner.replay)
            runner.plan["capture_completed"]=True
            (root/"observations.json").write_text(json.dumps(runner.plan))
            class Frames:
                def __init__(self,*args):pass
                def native_observations(self,start,end,reader):
                    assert reader is subject.observe_multiple
                    stage=next(row for row in proof["stages"] if row["window_ns"]==[start,end])
                    alerts=subject.phase_alerts(stage["phase_index"])
                    primary=next((row for row in alerts if row["priority"]),None)
                    secondary=next((row for row in alerts if not row["priority"]),None)
                    fields={"band":"ka","frequency":f"{primary['frequencyMHz']/1000:.3f}","direction":primary["direction"],
                            "counter":str(len(alerts)),"physical_muted":False} if primary else {}
                    cards=[[True,f"{secondary['frequencyMHz']/1000:.3f}",secondary["direction"]],[False,None,None]] if secondary else [[False,None,None],[False,None,None]]
                    return [{"host_monotonic_ns":start+n*NS//3,"guards":{"counter":200,"status":200},
                        "activity":{key:0 for key in ("frequency_vertical","main_bars","card0","card1","arrows")},
                        "primary_frequency":None,"frequency_grid":[[1]],"cards":deepcopy(cards),
                        "ble_badge":{"state":"readable","color":"red" if stage["name"]=="before_phone" else "green"},**fields} for n in range(3)]
            with patch.object(subject.collector,"find_user_bytes_baseline",side_effect=state["wire_helper"]):
                analyzed=subject.analyze_multiple_alerts(root,frames_factory=Frames)
            combined=runner.checks+analyzed
            self.assertEqual({row["check"] for row in combined},set(subject.CHECKS[:-1]))
            self.assertEqual(len(combined),len(subject.CHECKS)-1)
            self.assertTrue(all(row["result"]=="PASS" for row in combined))


if __name__=="__main__":unittest.main()
