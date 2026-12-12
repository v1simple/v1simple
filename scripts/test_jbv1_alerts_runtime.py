"""Full collector flow through real phase waits, holds and the six-stage loop."""
from copy import deepcopy
import base64
import hashlib
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import test_jbv1_alerts as helpers
from test_jbv1_alerts import MODEL, NS, P, bundle, command, ui, xml_node
import jbv1_alerts as subject
from android import ActionResult, UiSnapshot, parse_ui


class CollectorFlowTests(unittest.TestCase):
    def exercise(self,root,module=subject,*,make_resolved=None,make_bundle=None,make_snapshot=None,
                 run_case=None,replay_executable="fake",proof_file=None,evidence_only=False):
        clock=SimpleNamespace(value=100*NS)
        def tick(delta=20_000_000):
            clock.value+=delta
            return clock.value
        state={"phase":0,"connected":False,"events":[],"calls":[],"query":0}
        selected=root/"selected.json";selected.write_text(json.dumps(MODEL))
        class Replay:
            def __init__(self,executable,out_dir,scenario,**kwargs):
                self.out_dir=Path(out_dir);self.out_dir.mkdir()
                self.events=state["events"];self.control_requests=[];self.sequence=0;self.global_sequence=1
                self.command_sequence=1
                resolved=(make_resolved or helpers.ScenarioPresetTests().resolved)()
                raw=json.dumps(resolved).encode();(self.out_dir/"replay_scenario.json").write_bytes(raw)
                digest=hashlib.sha256(raw).hexdigest()
                warm=module.phase_packets(0)[1]
                self.events.extend([
                    {"state":"configured","scenarioSha256":digest,"totalSamples":2520,"scenarioOrigin":"external","blinkProfile":"steady"},
                    {"state":"scenario_resolved","sha256":digest,"sampleCount":2520,"byteCount":len(raw),"origin":"external"},
                    {"state":"notification_accepted","globalTxSequence":1,"hostMonotonicNs":tick(),"payloadHex":warm.hex().upper()},
                    command(when=tick(),seq=1),{"state":"session_transport","active":True},
                    {"state":"advertising_state","hiddenAfterSubscribe":True,"hideAfterSubscribeConfigured":True,
                     "displaySubscribed":True,"advertising":False}])
            def start(self):state["calls"].append("source_start")
            def health_problem(self):return None
            def emit(self):
                self.sequence+=1
                self.events.extend((make_bundle or bundle)(state["phase"],sequence=self.sequence,when=tick(),global_start=self.global_sequence+1))
                self.global_sequence+=len(module.phase_packets(state["phase"]))
                tick()
            def release_after_idle(self,*args,**kwargs):self.emit();return {"released":True}
            def next_change(self):
                old=state["phase"];state["phase"]+=1
                before=tick();after=tick();index=len(self.events)
                control={"control":"next_change","control_sequence":state["phase"],"from_phase":f"external_{old}",
                    "expected_phase":f"external_{state['phase']}","request_before_ns":before,"request_after_ns":after,
                    "after_event_index":index}
                self.control_requests.append(control);state["calls"].append(("advance",state["phase"]))
                self.emit()
                if state["phase"]==2:
                    for device_id in range(8):
                        self.command_sequence+=1
                        rejected=command(1,when=tick(),seq=self.command_sequence)
                        raw=bytes((0xAA,0xD0+device_id,0xE6,1,1));raw+=bytes((sum(raw)%256,0xAB))
                        rejected.update(commandHex=raw.hex().upper(),accepted=False,rejectionReason="invalidRequestHeader")
                        self.events.append(rejected)
                return control
            def query(self):
                self.command_sequence+=1
                self.events.append(command(0x11,when=tick(),seq=self.command_sequence))
            def finish(self,completed):
                state["calls"].append("source_finish")
                self.events.extend([{"state":"stopping","sessionTransportActive":True},
                    {"state":"session_transport","active":False},{"state":"stopped"}])
                result={"events":self.events,"control_requests":self.control_requests,"graceful_stop_confirmed":True,
                    "lifecycle_completed":completed,"controlled_phases_completed":completed,"completion_kind":"controlled_phases",
                    "errors":[],"returncode":0}
                (self.out_dir/"behavior_replay_result.json").write_text(json.dumps(result));return result
        class Device:
            adb="adb";observation_backend="observer"
            def info(self):return SimpleNamespace(serial="synthetic",boot_id="boot")
            def package_info(self,*args):return SimpleNamespace(version_name="2026.11.04",version_code="2026110400")
            def launch(self,*args):state["calls"].append("launch")
            def force_stop(self,*args):state["connected"]=False;state["calls"].append("cold_stop")
            def snapshot(self,**kwargs):
                if state["connected"]:
                    phase=state["phase"]
                    if make_snapshot is not None:snap=make_snapshot(phase)
                    elif phase in (1,3,5):
                        band,frequency,*_=module.CASES[(phase-1)//2]
                        snap=ui(frequency=f"{frequency/1000:.3f}" if frequency else "LASER",
                            band={"x":"X band","k":"K band","laser":"LASER"}[band],status="1",secondary="L")
                    else:snap=ui()
                else:
                    snap=ui();snap.foreground_activity=P+"/.MainActivity"
                    snap.raw_xml=('<hierarchy>'+xml_node("btConnect","Connect").replace('class="android.widget.TextView"',
                        'class="android.widget.Button" clickable="true" content-desc=""')+'</hierarchy>')
                    snap.nodes=parse_ui(snap.raw_xml)
                start,end=tick(),tick()
                return UiSnapshot(snap.nodes,snap.raw_xml,start,end,start/NS,end/NS,snap.foreground_activity,"boot",
                    observation_backend="observer",observer_apk_sha256="a"*64,observer_protocol="1",observer_version="1.12")
            def semantic_click(self,selector):
                snapshot=self.snapshot();node=snapshot.select_unique(selector)
                desc={"package":P,"resource-id":node.resource_id,"text":node.text,"content-desc":node.content_desc,
                    "class":node.class_name,"bounds":"[1,1][20,20]"}
                predicates={key:value for key,value in vars(selector).items() if value is not None}
                payload=base64.b64encode(json.dumps({"path":[desc],"target_steps":0,"selector":predicates}).encode()).decode()
                receipt={"accepted":True,"action_attempted":True,"response_admitted":True,"control_action":"click",
                    "action_id":"16","boot_id":"boot","observer_apk_sha256":"a"*64,"request_target_base64":payload}
                for prefix in ("anchor_","target_"):
                    receipt.update({prefix+key.replace('-','_'):value for key,value in desc.items()})
                start,end=tick(),tick()
                state["connected"]=True;runner.replay.query();state["calls"].append("connect")
                return ActionResult(start,end,snapshot,node,input_method="semantic_click",control_receipt=receipt)
        normal={"git":"g","image":"i","boot":"dut","mode":"normal","slot":0,"persist":0,"enabled":False}
        runner=SimpleNamespace(directory=root,camera=SimpleNamespace(mark=lambda *args,**kwargs:None),capture_finished=False,
            journal=SimpleNamespace(value={"baseline":{"device":{"proxy_ble":True},"obd":{"enabled":False},"slots":{"enabled":False}}}),
            args=SimpleNamespace(evidence_only=evidence_only,detector_model=str(selected),android_observation="observer",android_observer_apk_sha256="a"*64,
                android_serial="synthetic",adb="adb",replay_executable=replay_executable),expected={"git":"g","image":"i"},
            plan={"identity":{"git":"g","image":"i"}},checks=[],replay=None,browser_open=lambda:None,save_display=lambda *args:None,
            http=SimpleNamespace(request=lambda *args:{"activeSlot":0,"slots":[{"alertPersist":0}]}),
            mode=lambda *args:normal,status=lambda:normal,pump=lambda:None,
            observe_replay_target=lambda:state["calls"].append("target_admission"),wait=lambda seconds:tick(round(seconds*NS)))
        def wire(events,model,*,before_ns,after_event_index=0):
            rows=[(index,row) for index,row in enumerate(events) if index>=after_event_index
                  and row.get("state")=="detector_command" and row.get("commandID")==0x11 and row["hostMonotonicNs"]<before_ns]
            if not rows:raise module.Incomplete("fake independent read not yet available")
            index,row=rows[-1];state["query"]+=1
            return {"baseline_event_index":index,"query":row,"original_model":deepcopy(model),"readback_ns":row["hostMonotonicNs"]+1}
        error=None
        with (patch.object(module.AndroidDevice,"select",return_value=Device()),patch.object(module,"_prepare_awake"),
              patch("behavior_capture.ReplaySession",Replay),patch.object(module.time,"monotonic_ns",side_effect=lambda:tick()),
              patch.object(module,"find_user_bytes_baseline",side_effect=wire)):
            try:(run_case or module.run_alert_matrix)(runner)
            except Exception as exc:error=exc
        proof=json.loads((root/"jbv1"/(proof_file or module.PROOF_FILE)).read_text())
        state["wire_helper"]=wire
        return runner,proof,state,error

    def test_real_collector_traverses_all_six_named_phases_and_finishes_original_source(self):
        with tempfile.TemporaryDirectory() as value:
            runner,proof,state,error=self.exercise(Path(value))
            self.assertIsNone(error,str(error))
            self.assertTrue(proof["collection_completed"])
            self.assertEqual([(row["name"],row["phase_index"]) for row in proof["stages"]],list(subject.STAGES))
            self.assertEqual([row["phase"]["phase_index"] for row in proof["phases"]],list(range(1,7)))
            self.assertTrue(all(row["native"]["result"]==row["settled_native"]["result"]=="PASS" for row in proof["phases"]))
            self.assertEqual([item for item in state["calls"] if isinstance(item,tuple)],[("advance",i) for i in range(1,7)])
            self.assertEqual(state["calls"].count("connect"),2)
            self.assertEqual(state["calls"].count("cold_stop"),1)
            self.assertEqual(state["calls"].count("source_finish"),1)
            self.assertLess(state["calls"].index("source_finish"),state["calls"].index("target_admission"))
            self.assertEqual(state["query"],2)
            self.assertIsNone(runner.replay)
            self.assertEqual([row["check"] for row in runner.checks],[subject.CHECKS[4]])
            self.assertEqual(proof["checks"][0]["result"],"PASS")
            self.assertEqual(proof["source_audit"]["non_target_device_ids"],list(range(8)))
            self.assertEqual(proof["original_wire"]["original_model"],MODEL)
            self.assertEqual(proof["final_wire"]["original_model"],MODEL)
            runner.plan["capture_completed"]=True
            (Path(value)/"observations.json").write_text(json.dumps(runner.plan))
            class Frames:
                def __init__(self,*args):pass
                def native_observations(self,start,end,reader):
                    assert reader is subject.observe_jbv1_primary
                    stage=next(row for row in proof["stages"] if row["window_ns"]==[start,end])
                    index=stage["phase_index"];extra={}
                    if index in (1,3):
                        band,frequency,*_=subject.CASES[(index-1)//2]
                        extra={"band":band,"frequency":f"{frequency/1000:.3f}","direction":"FRONT","counter":"1","physical_muted":False}
                    return [{"host_monotonic_ns":start+n*NS//3,"guards":{"counter":200,"status":200},
                        "activity":{key:0 for key in ("frequency_vertical","main_bars","card0","card1","arrows")},
                        "primary_frequency":None,"frequency_grid":[[1]],
                        "ble_badge":{"state":"readable","color":"red" if stage["name"]=="before_phone" else "green"},**extra} for n in range(3)]
            with patch.object(subject,"find_user_bytes_baseline",side_effect=state["wire_helper"]):
                analyzed=subject.analyze_alert_matrix(Path(value),frames_factory=Frames)
            combined=runner.checks+analyzed
            self.assertEqual({row["check"] for row in combined},set(subject.CHECKS[:-1]))
            self.assertEqual(len(combined),len(subject.CHECKS)-1)
            self.assertTrue(all(row["result"]=="PASS" for row in combined))

    def test_evidence_only_keeps_source_and_return_checks_but_captures_every_phase(self):
        with tempfile.TemporaryDirectory() as value:
            runner,proof,state,error=self.exercise(Path(value),evidence_only=True)
            self.assertIsNone(error,str(error))
            self.assertTrue(proof["collection_completed"])
            self.assertEqual(len(proof["phases"]),6)
            for row in proof["phases"]:
                for read in ("native","settled_native"):
                    self.assertEqual(row[read]["result"],"CAPTURED")
                    self.assertIn("source_id",row[read]["witness"])
            self.assertEqual(state["query"],2)
            self.assertIsNone(runner.replay)

    def test_reversing_live_stage_name_and_index_fails_after_one_advance(self):
        with tempfile.TemporaryDirectory() as value:
            reversed_live_stages = tuple((index, name) for name, index in subject.STAGES[2:])
            with subject.recipe_override({"STAGES": subject.STAGES[:2] + reversed_live_stages}):
                runner,proof,state,error=self.exercise(Path(value))
            self.assertIsInstance(error,ValueError)
            self.assertIn("phase must be 0..6",str(error))
            self.assertEqual([item for item in state["calls"] if isinstance(item,tuple)],[("advance",1)])
            self.assertFalse(proof["collection_completed"])
            self.assertEqual(proof["phases"],[])
            self.assertIsNone(runner.replay)
            self.assertEqual(proof["checks"][0]["result"],"PASS")


if __name__ == "__main__":
    unittest.main()
