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
        self.assertTrue(row["fields"]["has_alert"])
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
        with (patch.object(subject.collector,"observe_jbv1_primary",return_value={"frequency":"34.700"}) as primary,
             patch("read_replay_fields.registered_pixels",return_value="registered") as registration,
             patch("read_replay_fields.read_pixels",return_value={"cards":[[True,"34.850","REAR"],[False,None,None]],"cardActivityPixels":[900,0]}) as cards):
            rgb=np.zeros((2,2,3),dtype=np.uint8)
            result=subject.observe_multiple(rgb,{"id":"registration"})
            primary.assert_called_once_with(rgb,{"id":"registration"})
            registration.assert_called_once_with(rgb,{"id":"registration"})
            cards.assert_called_once_with("registered")
            self.assertEqual(result["cards"][0][1],"34.850")


class ReuseTests(unittest.TestCase):
    def test_shared_case_hooks_are_bound_only_inside_each_operation(self):
        original = {name: getattr(subject.collector, name) for name in ("PROOF_FILE", "STAGES", "CHECKS", "FIXTURE_SUITE", "RECOVERY_MARKER")}
        with subject._collector_case():
            for name in original:
                self.assertIs(getattr(subject.collector,name),getattr(subject,name))
        for name,value in original.items():
            self.assertIs(getattr(subject.collector,name),value)
        self.assertEqual(subject.collector.PROOF_FILE,"alerts.json")
        self.assertEqual([item[1] for item in subject.STAGES],[0,0,1,2,3,4,5,6])
        self.assertEqual(set(subject.alert_scenario()["samples"][720]),{"offsetSeconds","phaseIndex","muteState","alerts"})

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
            row={"source_id":f"ui-{number+1:05d}","host_bounds_ns":[start-20,start-10],"fields":fields}
            rows.append(row)
            stages.append({"name":name,"phase_index":index,"window_ns":[start,start+NS],"app_source_id":row["source_id"]})
        proof={"collection_completed":True,"identity":{"git":"g","image":"i"},"stages":stages[:-1] if missing_stage else stages}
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
