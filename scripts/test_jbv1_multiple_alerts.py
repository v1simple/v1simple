"""Literal source, native-policy and independent secondary-card controls."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import jbv1_multiple_alerts as subject
from jbv1 import observation_record
import test_jbv1_alerts as helpers
NS = subject.NS


def record(index=2, *, frequency="34.700", counter=None, **changes):
    snapshot = helpers.ui(frequency=frequency,band="Ka band",status=counter or str(len(subject.phase_alerts(index))),secondary="L")
    fields = subject.read_alert_fields(snapshot)
    fields.update(changes)
    return observation_record(snapshot,session_id="multiple",source_id="ui-00001",fields=fields)


def bundle(index, *, when=10*NS,sequence=1,global_start=1):
    source = {"state":"stimulus_requested","sourceIndex":index*360,"stimulusSequence":sequence,
        "requestedHostMonotonicNs":when,"replayOffsetSeconds":index*120,
        "expected":{"phase":f"external_{index}","alerts":subject._expected_alerts(index),"muted":False,
            "displayOn":True,"modeChar":"L","mainVolume":4,"muteVolume":0,"arrowBlink":False,
            "bandBlink":False,"bogeyCounterBlink":False},"notifications":[]}
    events = [source]
    packets = subject.phase_packets(index)
    for ordinal,packet in enumerate(packets):
        table = ordinal < len(packets)-1
        source["notifications"].append({"ordinal":ordinal,"channel":"display_short",
            "kind":"alert_row" if table else "display_frame","bytesHex":packet.hex().upper(),
            **({"alertRowIndex":ordinal+1 if subject.phase_alerts(index) else 0,
                "alertRowCount":len(subject.phase_alerts(index))} if table else {})})
        common = {"globalTxSequence":global_start+ordinal,"stimulusSequence":sequence,"emissionOrdinal":ordinal,
            "characteristic":"B2CE","payloadHex":packet.hex().upper(),"payloadSha256":hashlib.sha256(packet).hexdigest()}
        events.extend([{**common,"state":"notification_requested","hostMonotonicNs":when+1+ordinal*2},
                       {**common,"state":"notification_accepted","hostMonotonicNs":when+2+ordinal*2}])
    return events


class SourceTests(unittest.TestCase):
    def test_complete_two_row_literal_table_then_priority_display(self):
        packets = subject.phase_packets(2)
        self.assertEqual([packet[3] for packet in packets],[0x43,0x43,0x31])
        self.assertEqual(packets[0][5:-2],bytes.fromhex("12878CAF002280"))
        self.assertEqual(packets[1][5:-2],bytes.fromhex("228822009A8200"))
        self.assertEqual(packets[-1][5:10],bytes.fromhex("5B5B3F2222"))
        for index in range(7):
            result = subject.accepted_alert_phase(bundle(index),index)
            self.assertIsNotNone(result)
            self.assertFalse(result["notification_acceptance_is_dut_ack"])

    def test_reorder_keeps_both_identities_and_handoff_changes_only_declared_state(self):
        a,b = subject.phase_alerts(2)
        self.assertEqual(subject.phase_alerts(3),[b,a])
        self.assertEqual([row["frequencyMHz"] for row in subject.phase_alerts(4)],[34850,34700])
        self.assertEqual(subject.phase_packets(3)[-1],subject.phase_packets(2)[-1])
        self.assertEqual(subject.phase_packets(4)[-1][8:10],bytes.fromhex("8282"))
        self.assertEqual(subject.phase_packets(5)[0][5],0x11)

    def test_three_packets_may_be_queued_before_first_accept_but_both_orders_remain_strict(self):
        events=bundle(2)
        for ordinal in range(3):
            events[1+2*ordinal]["hostMonotonicNs"]=10*NS+1+ordinal
            events[2+2*ordinal]["hostMonotonicNs"]=10*NS+10+ordinal
        self.assertEqual(subject.accepted_alert_phase(events,2)["accepted_ns"],10*NS+12)
        for mutate in (lambda e:e[3].update(hostMonotonicNs=10*NS),
                       lambda e:e[4].update(hostMonotonicNs=10*NS+9),
                       lambda e:e[6].update(hostMonotonicNs=10*NS+11-1)):
            changed=deepcopy(events);mutate(changed)
            with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(changed,2)

    def test_missing_row_wrong_priority_hash_and_queue_order_are_refused(self):
        def missing(events):events[0]["notifications"].pop(1)
        def priority(events):events[0]["expected"]["alerts"][0]["priority"] = False
        def count(events):events[0]["notifications"][0]["alertRowCount"] = 1
        def checksum(events):events[2]["payloadSha256"] = "0"*64
        def order(events):events[2],events[4] = events[4],events[2]
        def omitted(events):events.pop(4)
        def invalid_offset(events):events[0]["replayOffsetSeconds"] = float("nan")
        for mutate in (missing,priority,count,checksum,order,invalid_offset):
            with self.subTest(mutate=mutate.__name__):
                events = bundle(2);mutate(events)
                with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,2)
        events=bundle(2);omitted(events)
        self.assertIsNone(subject.accepted_alert_phase(events,2))

    def test_complete_resolved_rows_counts_offsets_and_typed_priorities_are_pinned(self):
        doc = {"schemaVersion":2,"origin":"external","samples":[
            {"sourceIndex":index,"offsetSeconds":index/3,"phase":f"external_{index//360}",
             "muted":False,"scenarioArrowBlink":False,"alerts":subject._expected_alerts(index//360,resolved=True)}
            for index in range(2520)]}
        with tempfile.TemporaryDirectory() as value:
            path = Path(value)/"scenario.json"
            def check(document):
                raw=json.dumps(document).encode();path.write_bytes(raw);digest=hashlib.sha256(raw).hexdigest()
                events=[{"state":"configured","scenarioSha256":digest,"totalSamples":len(document["samples"]),"scenarioOrigin":"external","blinkProfile":"steady"},
                    {"state":"scenario_resolved","sha256":digest,"sampleCount":len(document["samples"]),"byteCount":len(raw),"origin":"external"}]
                return subject._scenario(path,events)
            self.assertEqual(check(doc),hashlib.sha256(path.read_bytes()).hexdigest())
            for mutate in (lambda d:d["samples"].pop(),lambda d:d["samples"][720]["alerts"].reverse(),
                           lambda d:d["samples"][720]["alerts"][0].update(priority=1),
                           lambda d:d["samples"][720].update(offsetSeconds=0),
                           lambda d:d["samples"][720].update(offsetSeconds=float("nan")),
                           lambda d:d["samples"][720]["alerts"].pop()):
                changed=deepcopy(doc);mutate(changed)
                with self.assertRaises(subject.Incomplete):check(changed)


class NativePolicyTests(unittest.TestCase):
    def grade(self,row,index=2,close=21*NS):
        return subject.grade_android_phase([row],index,start_ns=19*NS,deadline_ns=22*NS,observed_until_ns=close)

    def test_app_priority_is_observed_instead_of_forced_to_source(self):
        for frequency,matches in (("34.850",True),("34.700",False)):
            result=self.grade(record(4,frequency=frequency),4)
            self.assertEqual(result["result"],"PASS")
            self.assertEqual(result["app_primary_matches_source_priority"],matches)
            self.assertFalse(result["app_ranking_preference_qualified"])

    def test_counter_other_identity_unknown_and_after_close_cannot_prove_multi(self):
        for row in (record(counter="1"),record(frequency="34.999"),record(frequency=None),
                    record(connected=False),record(band="k")):
            self.assertEqual(self.grade(row)["result"],"INCOMPLETE")
        self.assertEqual(self.grade(record(),close=19*NS+1)["result"],"INCOMPLETE")

    def test_clear_remains_positive_empty_priority_not_retained_table_absence(self):
        snapshot=helpers.ui(extra=helpers.xml_node("tvFreq","34.700"))
        row=observation_record(snapshot,session_id="multiple",source_id="ui-00001",fields=subject.read_alert_fields(snapshot))
        self.assertFalse(row["fields"]["has_alert"])
        self.assertEqual(subject.grade_android_phase([row],6,start_ns=19*NS,deadline_ns=21*NS)["result"],"PASS")
        snapshot=helpers.ui(frequency="34.700",band="Ka band",status="L",secondary="L")
        row=observation_record(snapshot,session_id="multiple",source_id="ui-00001",fields=subject.read_alert_fields(snapshot))
        self.assertEqual(subject.grade_android_phase([row],6,start_ns=19*NS,deadline_ns=21*NS)["result"],"INCOMPLETE")


class PhysicalTests(unittest.TestCase):
    def test_independent_secondary_identity_direction_and_unused_slot(self):
        rows=[{"cards":[[True,"34.850","REAR"],[False,None,None]]}]
        self.assertEqual(subject.grade_cards(rows,2)["result"],"PASS")
        self.assertEqual(subject.grade_cards(rows,3)["result"],"PASS")
        self.assertEqual(subject.grade_cards(rows,4)["result"],"FAIL")
        for cards,result in (([[True,"34.700","FRONT"],[False,None,None]],"FAIL"),
                             ([[True,"34.850",None],[False,None,None]],"INCOMPLETE"),
                             ([[True,"34.850","REAR"],[True,"34.700","FRONT"]],"FAIL"),
                             ([[False,None,None],[False,None,None]],"INCOMPLETE")):
            self.assertEqual(subject.grade_cards([{"cards":cards}],2)["result"],result)
        self.assertEqual(subject.grade_cards([{"cards":[[False,None,None],[False,None,None]]}],5)["result"],"PASS")
        self.assertEqual(subject.grade_cards(rows,5)["result"],"FAIL")

    def test_wrong_or_incomplete_exposure_does_not_disappear_in_aggregate(self):
        good={"cards":[[True,"34.850","REAR"],[False,None,None]]}
        wrong={"cards":[[True,"34.700","REAR"],[False,None,None]]}
        self.assertEqual(subject.grade_cards([good,wrong,{"cards":None}],2)["result"],"FAIL")
        self.assertEqual(subject.grade_cards([],2)["result"],"INCOMPLETE")

    def test_pixel_decoder_receives_only_image_registration(self):
        import numpy as np
        with (patch.object(subject,"observe_registered_jbv1_primary",return_value={"frequency":"34.700"}) as primary,
             patch("read_replay_fields.registered_pixels",return_value="registered") as registration,
             patch("read_replay_fields.read_pixels",return_value={"cards":[[True,"34.850","REAR"],[False,None,None]],"cardActivityPixels":[900,0]}) as cards):
            rgb=np.zeros((2,2,3),dtype=np.uint8)
            result=subject.observe_multiple(rgb,{"id":"registration"})
            primary.assert_called_once_with("registered")
            registration.assert_called_once_with(rgb,{"id":"registration"})
            cards.assert_called_once_with("registered")
            self.assertEqual(result["cards"][0][1],"34.850")


class ReuseTests(unittest.TestCase):
    def test_shared_case_hooks_are_bound_only_inside_each_operation(self):
        original = {name: getattr(subject.collector, name) for name in ("PROOF_FILE", "STAGES", "CHECKS", "FIXTURE_SUITE", "RECOVERY_MARKER")}
        with subject._collector_case():
            for name in original:
                self.assertIs(subject.collector.recipe_value(name, getattr(subject.collector, name)), getattr(subject, name))
                self.assertIs(getattr(subject.collector, name), original[name])
        for name,value in original.items():
            self.assertIs(getattr(subject.collector,name),value)
        self.assertEqual(subject.collector.PROOF_FILE,"alerts.json")
        self.assertEqual([item[1] for item in subject.STAGES],[0,0,1,2,3,4,5,6])
        self.assertEqual(set(subject.alert_scenario()["samples"][720]),{"offsetSeconds","phaseIndex","muteState","alerts"})

    def test_normal_and_multiple_recipes_are_independent_during_concurrent_work(self):
        from concurrent.futures import ThreadPoolExecutor
        from threading import Barrier
        barrier = Barrier(2)
        defaults = {name: getattr(subject.collector, name) for name in (
            "CHECKS", "PROOF_FILE", "STAGES", "SCOPE", "FIXTURE_SUITE", "RECOVERY_MARKER",
            "phase_expected", "alert_scenario", "read_alert_fields", "grade_android_phase",
            "phase_packets", "accepted_alert_phase", "_scenario")}
        def observe():
            module = subject.collector
            expected = module.phase_expected(2)
            return {"checks": module.recipe_value("CHECKS", module.CHECKS),
                    "proof": module.recipe_value("PROOF_FILE", module.PROOF_FILE),
                    "marker": module.recipe_value("RECOVERY_MARKER", module.RECOVERY_MARKER),
                    "suite": module.recipe_value("FIXTURE_SUITE", module.FIXTURE_SUITE),
                    "stages": module.recipe_value("STAGES", module.STAGES),
                    "scenario": module.alert_scenario(), "expected": expected,
                    "packets": module.phase_packets(2)}
        normal = observe()
        with subject._collector_case():
            multiple = observe()
        self.assertNotEqual(normal["checks"], multiple["checks"])
        self.assertNotEqual(normal["packets"], multiple["packets"])
        self.assertNotEqual(normal["scenario"], multiple["scenario"])
        def ordinary_worker():
            barrier.wait(timeout=5)
            self.assertEqual(observe(), normal)
            source = subject.collector.accepted_alert_phase(helpers.bundle(2), 2)
            self.assertIsNotNone(source)
            barrier.wait(timeout=5)
            barrier.wait(timeout=5)
            self.assertEqual(observe(), normal)
        def multiple_worker():
            try:
                with subject._collector_case():
                    barrier.wait(timeout=5)
                    self.assertEqual(observe(), multiple)
                    source = subject.collector.accepted_alert_phase(bundle(2), 2)
                    self.assertIsNotNone(source)
                    # A nested projection exception restores this worker's
                    # outer recipe while the ordinary worker is still active.
                    def failed_projection(_index):
                        raise RuntimeError("projection failed")
                    with self.assertRaisesRegex(RuntimeError, "projection failed"):
                        with subject.collector.recipe_override({"phase_expected": failed_projection}):
                            subject.collector.phase_expected(2)
                    self.assertEqual(observe(), multiple)
                    barrier.wait(timeout=5)
                    raise RuntimeError("multiple analysis failed")
            except RuntimeError as error:
                self.assertEqual(str(error), "multiple analysis failed")
            self.assertEqual(observe(), normal)
            barrier.wait(timeout=5)
        with ThreadPoolExecutor(max_workers=2) as pool:
            one = pool.submit(ordinary_worker)
            two = pool.submit(multiple_worker)
            one.result(timeout=10)
            two.result(timeout=10)
        for name, original in defaults.items():
            self.assertIs(getattr(subject.collector, name), original)

    def test_shared_case_hooks_return_after_source_or_analysis_exception(self):
        with patch.object(subject.collector,"run_alert_matrix",side_effect=subject.Incomplete("uncertain source")):
            with self.assertRaises(subject.Incomplete):subject.run_multiple_alerts(SimpleNamespace())
        self.assertEqual(subject.collector.PROOF_FILE,"alerts.json")
        self.assertEqual(subject.collector.RECOVERY_MARKER,"jbv1-alerts-recovery.json")
        with self.assertRaises(FileNotFoundError):subject.analyze_multiple_alerts(Path("absent-test-directory"))
        self.assertEqual(subject.collector.FIXTURE_SUITE,"jbv1-alerts")

    def test_raw_reprojection_rejects_filled_native_counter_or_priority(self):
        with tempfile.TemporaryDirectory() as value:
            directory=Path(value);(directory/"jbv1/android").mkdir(parents=True)
            snapshot=helpers.ui(frequency="34.700",band="Ka band",status="2",secondary="L")
            row=observation_record(snapshot,session_id="multiple",source_id="ui-00001",fields=subject.read_alert_fields(snapshot))
            row["ui_xml_path"]="ui-00001.xml"
            (directory/"jbv1/android/ui-00001.xml").write_text(snapshot.raw_xml)
            with subject._collector_case():
                self.assertEqual(subject.collector._raw_observations(directory,{"android_observations":[row]}),[row])
            for key,value in (("counter","1"),("frequency","34.850"),("visible_table_frequency_texts",["34.850"])):
                changed=deepcopy(row);changed["fields"][key]=value
                with self.assertRaises(subject.Incomplete), subject._collector_case():
                    subject.collector._raw_observations(directory,{"android_observations":[changed]})


class RecordedAnalysisContextTests(unittest.TestCase):
    def setUp(self):
        from android import parse_ui
        from jbv1 import SELECTED_APP_BUILD
        from jbv1_location import FIXED_STATIONARY, GPS_FIXTURE
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        (self.directory / "jbv1/android").mkdir(parents=True)
        captured = helpers.ui(frequency="34.700", band="Ka band", status="2", secondary="L",
                              extra=helpers.xml_node("tvSpeed", "0"))
        captured.raw_xml = captured.raw_xml.replace("2026.11.04 711", "2026.11.30 711")
        captured.nodes = parse_ui(captured.raw_xml)
        build_token = SELECTED_APP_BUILD.set(("2026.11.30", "2026113000"))
        location_token = FIXED_STATIONARY.set(True)
        try:
            self.row = observation_record(captured, session_id="multiple", source_id="ui-00001",
                                          fields=subject.read_alert_fields(captured))
        finally:
            FIXED_STATIONARY.reset(location_token)
            SELECTED_APP_BUILD.reset(build_token)
        self.row["ui_xml_path"] = "ui-00001.xml"
        (self.directory / "jbv1/android/ui-00001.xml").write_text(captured.raw_xml)
        identity = {"git": "123abcd", "image": "abcdef123"}
        self.proof = {"identity": identity, "app_version": "2026.11.30",
                      "fixed_location": deepcopy(GPS_FIXTURE), "android_observations": [self.row]}
        self.admission = {"schema": 1, "package": subject.PACKAGE, "identity": identity,
            "version_name": "2026.11.30", "version_code": "2026113000", "boot_id": "boot",
            "observation_backend": "observer", "observer_apk_sha256": "a"*64}
        self.write()

    def write(self):
        (self.directory / "jbv1/multiple-alerts.json").write_text(json.dumps(self.proof))
        (self.directory / "jbv1-android-recovery.json").write_text(json.dumps(self.admission))

    def test_passive_analysis_reconstructs_recorded_build_and_location_for_raw_xml(self):
        from jbv1 import SELECTED_APP_BUILD
        from jbv1_location import FIXED_STATIONARY
        original_build, original_fixed = SELECTED_APP_BUILD.get(), FIXED_STATIONARY.get()
        def analyze(directory, *, frames_factory=None, admitted_proof=None):
            self.assertEqual(SELECTED_APP_BUILD.get(), ("2026.11.30", "2026113000"))
            self.assertIs(FIXED_STATIONARY.get(), True)
            return subject.collector._raw_observations(directory, admitted_proof)
        with patch.object(subject, "_analyze_multiple_alerts", side_effect=analyze):
            rows = subject.analyze_multiple_alerts(self.directory)
        self.assertEqual(rows, [self.row])
        self.assertEqual(rows[0]["fields"]["stationary_speed"], "0")
        self.assertEqual(SELECTED_APP_BUILD.get(), original_build)
        self.assertIs(FIXED_STATIONARY.get(), original_fixed)
        with patch.object(subject, "_analyze_multiple_alerts", side_effect=RuntimeError("analysis failed")):
            with self.assertRaisesRegex(RuntimeError, "analysis failed"):
                subject.analyze_multiple_alerts(self.directory)
        self.assertEqual(SELECTED_APP_BUILD.get(), original_build)
        self.assertIs(FIXED_STATIONARY.get(), original_fixed)

    def test_passive_multiple_regrade_does_not_inherit_an_ordinary_alert_policy(self):
        silent = subject.collector.SILENT_RIDE.set(True)
        cases = subject.collector.ALERT_CASES.set(subject.collector.POLICY_CASES)
        try:
            def analyze(directory, *, frames_factory=None, admitted_proof=None):
                self.assertIs(subject.collector.SILENT_RIDE.get(), False)
                self.assertEqual(subject.collector.ALERT_CASES.get(), subject.collector.CASES)
                return subject.collector._raw_observations(directory, admitted_proof)
            with patch.object(subject, "_analyze_multiple_alerts", side_effect=analyze):
                self.assertEqual(subject.analyze_multiple_alerts(self.directory), [self.row])
            self.assertIs(subject.collector.SILENT_RIDE.get(), True)
            self.assertEqual(subject.collector.ALERT_CASES.get(), subject.collector.POLICY_CASES)
        finally:
            subject.collector.ALERT_CASES.reset(cases)
            subject.collector.SILENT_RIDE.reset(silent)

    def test_unknown_build_mismatched_admission_or_forged_location_is_rejected(self):
        for fault in ("unsupported", "version_disagreement", "identity", "row_boot", "row_observer", "location", "policy", "missing"):
            with self.subTest(fault=fault):
                original_proof, original_admission = deepcopy(self.proof), deepcopy(self.admission)
                if fault == "unsupported": self.admission["version_code"] = "unqualified"
                if fault == "version_disagreement": self.proof["app_version"] = "2026.11.04"
                if fault == "identity": self.admission["identity"] = {"git": "fffffff", "image": "fffffffff"}
                if fault == "row_boot": self.proof["android_observations"][0]["boot_id"] = "another-boot"
                if fault == "row_observer": self.proof["android_observations"][0]["observer_apk_sha256"] = "b"*64
                if fault == "location": self.proof["fixed_location"]["motion"] = "moving"
                if fault == "policy": self.proof["alert_policy"] = "installed"
                self.write()
                if fault == "missing": (self.directory / "jbv1-android-recovery.json").unlink()
                with patch.object(subject, "_analyze_multiple_alerts") as analyze, self.assertRaises(subject.Incomplete):
                    subject.analyze_multiple_alerts(self.directory)
                analyze.assert_not_called()
                self.proof, self.admission = original_proof, original_admission



class AnalyzerTests(unittest.TestCase):
    def exercise(self,directory,*,wrong_secondary=False,missing_stage=False):
        # Existing collector source/raw/connection admission is delegated here;
        # these controls exercise this case's eight-window physical aggregate.
        (directory/"jbv1").mkdir()
        phases={index:{"accepted_ns":(index*4+1)*NS,"request":{"requestedHostMonotonicNs":(index*4+1)*NS-10}}
                for index in range(7)}
        stages=[];rows=[]
        for number,(name,index) in enumerate(subject.STAGES):
            start=(1.1+number*.9)*NS if index == 0 else (index*4+2)*NS
            start=int(start)
            if name == "connected_clear":start=23*NS//10
            fields=subject.phase_expected(index)
            if subject.phase_alerts(index):fields.update(frequency="34.700",primary_label="34.700")
            row={"source_id":f"ui-{number+1:05d}","host_bounds_ns":[start-20,start-10],"fields":fields,
                 "boot_id":"boot", "package":subject.PACKAGE, "observer_apk_sha256":"a"*64}
            rows.append(row)
            stages.append({"name":name,"phase_index":index,"window_ns":[start,start+NS],"app_source_id":row["source_id"]})
        proof={"collection_completed":True,"identity":{"git":"g","image":"i"},"stages":stages[:-1] if missing_stage else stages,
               "app_version":"2026.11.04", "android_observations":rows}
        (directory/"jbv1-android-recovery.json").write_text(json.dumps({"schema":1,"identity":proof["identity"],
            "package":subject.PACKAGE,"version_name":"2026.11.04","version_code":"2026110400",
            "boot_id":"boot","observation_backend":"observer","observer_apk_sha256":"a"*64}))
        from jbv1_fixture import copy_model
        selected=directory/"input-model.json";selected.write_text(json.dumps(helpers.MODEL))
        runner=SimpleNamespace(directory=directory,args=SimpleNamespace(detector_model=str(selected)),
            plan={"capture_completed":True,"identity":proof["identity"]})
        proof["fixture"]=copy_model(runner,subject.FIXTURE_SUITE,loader=subject.load_multiple_model)
        (directory/"jbv1/multiple-alerts.json").write_text(json.dumps(proof))
        class Frames:
            def __init__(self,*args):pass
            def native_observations(self,start,end,observer):
                self_observer=subject.observe_multiple
                assert observer is self_observer
                stage=next(row for row in stages if row["window_ns"] == [start,end])
                alerts=subject.phase_alerts(stage["phase_index"])
                priority=next((item for item in alerts if item["priority"]),None)
                secondary=next((item for item in alerts if not item["priority"]),None)
                extra={"band":"ka","frequency":f"{priority['frequencyMHz']/1000:.3f}","direction":priority["direction"],
                       "counter":str(len(alerts)),"physical_muted":False} if priority else {}
                cards=[[True,f"{secondary['frequencyMHz']/1000:.3f}",secondary["direction"]],[False,None,None]] if secondary else [[False,None,None],[False,None,None]]
                if wrong_secondary and stage["phase_index"] == 3:cards[0][1]="34.999"
                return [{"host_monotonic_ns":start+n*NS//3,"guards":{"counter":200,"status":200},
                    "activity":{key:0 for key in ("frequency_vertical","main_bars","card0","card1","arrows")},
                    "primary_frequency":None,"frequency_grid":[[1]],"ble_badge":{"state":"readable","color":"red" if stage["name"] == "before_phone" else "green"},
                    "cards":deepcopy(cards),**extra} for n in range(3)]
        with (patch.object(subject.collector,"_source_admission",return_value=([],phases,{"result":"PASS"})),
              patch.object(subject.collector,"_raw_observations",return_value=rows),
              patch.object(subject.collector,"_regrade_native",return_value={"check":subject.CHECKS[1],"result":"PASS"})):
            return subject.analyze_multiple_alerts(directory,frames_factory=Frames)

    def test_all_primary_secondary_and_proxy_exposures_are_required(self):
        for wrong,result in ((False,"PASS"),(True,"FAIL")):
            with tempfile.TemporaryDirectory() as value:
                checks=self.exercise(Path(value),wrong_secondary=wrong)
                self.assertEqual([row["check"] for row in checks],list(subject.CHECKS[:4]))
                self.assertEqual(checks[2]["result"],result)
                self.assertEqual(checks[3]["result"],"PASS")

    def test_incomplete_phase_list_cannot_become_complete_matrix(self):
        with tempfile.TemporaryDirectory() as value,self.assertRaises(subject.Incomplete):
            self.exercise(Path(value),missing_stage=True)


if __name__ == "__main__":
    unittest.main()
