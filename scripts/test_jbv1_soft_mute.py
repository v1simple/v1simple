"""Popup mute / actual clear-new policy OFF controls; no hardware access."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).resolve().parent/"bench"))
sys.path.insert(0,str(Path(__file__).resolve().parent))
import jbv1_soft_mute as subject
from android import parse_ui
from behavior_state import BehaviorFailure,Incomplete
import test_jbv1_controls as packets
from test_jbv1_bench import phase_events

MODEL={**deepcopy(packets.MODEL),"mutedVolume":0,"savedMutedVolume":0}


def xml(muted=False,phase=1,text=None,visible=None):
    memo=("User Mute" if muted and phase in (1,3) else "") if text is None else text
    visible=bool(memo) if visible is None else visible
    values=[("tvJBV1info","2026.11.04 synthetic",True),("tvV1C","GN2",True),
            ("tvPriorityMute",memo,visible)]
    if phase in (1,3):
        values += [("tvStatus","1",True),("tvStatus2","L",True),
                   ("tvPriorityFrequency","34.850" if phase==3 else "34.700",True),("tvPriorityBand","Ka band",True)]
    else:values += [("tvStatus","L",True)]
    nodes=''.join(f'<node package="{subject.PACKAGE}" resource-id="{subject.PACKAGE}:id/{key}" '
                  f'class="android.widget.TextView" text="{value}" visible-to-user="{str(shown).lower()}" '
                  'bounds="[0,0][100,30]"/>' for key,value,shown in values)
    return '<hierarchy>'+nodes+'</hierarchy>'


def record(source,when,muted=False,phase=1,text=None):
    raw=xml(muted,phase,text)
    nodes=parse_ui(raw)
    return {"session_id":"fixture-session","boot_id":"fixture-boot","package":subject.PACKAGE,
        "foreground_activity":subject.PACKAGE+"/.V1Screen","source_id":source,"host_bounds_ns":[when,when+10],
        "ui_xml_path":source+".xml","ui_xml_sha256":hashlib.sha256(raw.encode()).hexdigest(),"field_errors":{},
        "fields":{**subject._read_v1_nodes(nodes),**subject.read_soft_mute_fields(SimpleNamespace(nodes=nodes))}}


def gesture(when):
    return {"session_id":"fixture-session","boot_id":"fixture-boot","kind":"esp_mute_on","value":True,
        "host_bounds_ns":[when,when+10],"input_method":"validated_window_touch",
        "control_receipt":{"control_action":"validated_window_touch","target_role":"popup","target_package":subject.PACKAGE,
            "target_resource_id":subject.PACKAGE+":id/rl","accepted":True,"response_admitted":True,"action_attempted":True}}


def latched_phase(index,when,muted):
    events=phase_events(index,when)
    events[0]["sourceIndex"]=index
    raw=bytearray.fromhex(events[-1]["payloadHex"])
    raw[10]=raw[10]&0xFE|int(muted);raw[-2]=sum(raw[:-2])%256
    events[-1]["payloadHex"]=raw.hex().upper()
    events[0]["notifications"][1]["bytesHex"]=events[-1]["payloadHex"]
    return events


class Clock:
    def __init__(self):self.value=1_100_000_000
    def __call__(self):self.value+=1_000_000;return self.value


class Runner:
    def __init__(self,directory):
        self.directory=Path(directory);self.clock=Clock();self.muted=False;self.phase=1;self.sequence=1
        self.loss=False;self.no_input=False;self.unknown=False;self.reset_error=False;self.reset_apply=True;self.inputs=0;self.reset_count=0
        out=self.directory/"jbv1"/"replay";out.mkdir(parents=True)
        doc={"schemaVersion":2,"origin":"fixture","samples":[{"sourceIndex":i,"phase":f"external_{i}","muted":False,
            "alerts":phase_events(i)[0]["expected"]["alerts"]} for i in range(5)]}
        path=out/"replay_scenario.json";path.write_text(json.dumps(doc));digest=hashlib.sha256(path.read_bytes()).hexdigest()
        events=[{"state":"scenario_resolved","sha256":digest,"byteCount":path.stat().st_size,"sampleCount":5,"origin":"fixture"},
                {"state":"configured","scenarioSha256":digest,"totalSamples":5,"scenarioOrigin":"fixture","blinkProfile":"steady"},
                *latched_phase(1,1_000_000_000,False),packets.command(1,(),MODEL,self.clock(),1),packets.display(MODEL,self.clock())]
        self.replay=SimpleNamespace(out_dir=out,events=events,control_requests=[{"control_sequence":1}],
            fixture_recovery_requests=[],health_problem=lambda:None,reset_fixture_soft_mute=self.reset)
        self.camera=SimpleNamespace(mark=lambda *a,**k:None)
    def pump(self):self.replay.events.append(packets.display(MODEL,self.clock(),self.muted))
    def wait(self,seconds):self.clock.value+=round(seconds*1e9)
    def off(self):
        self.muted=False;self.sequence+=1
        self.replay.events += [packets.command(0x35,(),MODEL,self.clock(),self.sequence),packets.display(MODEL,self.clock())]
    def advance(self,index,*,off=False,premature_false=False):
        controls=self.replay.control_requests
        last=[e for e in self.replay.events if e.get("state")=="stimulus_requested"][-1]
        control={"control":"next_change","control_sequence":index,"from_phase":f"external_{index-1}","expected_phase":f"external_{index}",
                 "after_event_index":len(self.replay.events),"after_stimulus_sequence":last["stimulusSequence"],
                 "request_before_ns":self.clock(),"request_after_ns":self.clock()}
        controls.append(control);self.phase=index
        if premature_false:self.muted=False
        events=latched_phase(index,self.clock(),self.muted);self.replay.events.extend(events)
        self.clock.value=events[-1]["hostMonotonicNs"]
        if off:self.off()
        return {**subject.accepted_phase(self.replay.events,index),"control":deepcopy(control)}
    def reset(self):
        self.reset_count+=1
        self.assert_failed_before_reset=json.loads((self.directory/subject.RECOVERY_FILE).read_text())["result"]["result"]
        before=self.clock()
        if self.reset_apply:self.muted=False
        receipt={"control":"reset_fixture_soft_mute","scope":"recovery_only_not_app_command","request_before_ns":before,
                 "request_after_ns":self.clock(),"write_attempts":1,"bytes_written":1,"transport_outcome":"command_written",
                 "app_command_emitted":False,"source_phase":f"external_{self.phase}"}
        self.replay.fixture_recovery_requests.append(receipt)
        if self.reset_error:
            error=Incomplete("uncertain fixture reset");error.fixture_recovery_receipt={**receipt,"transport_outcome":"uncertain"};raise error
        return receipt


class Driver:
    def __init__(self,runner):
        self.runner=runner;self.directory=runner.directory/"jbv1"/"android";self.directory.mkdir()
        self.session_id,self.boot_id="fixture-session","fixture-boot";self.actions=[];self.observations=[]
    def observe(self,label,**kwargs):
        source="ui-"+str(len(self.observations)+1)
        text="Unknown memo" if self.runner.muted and self.runner.unknown else None
        row=record(source,self.runner.clock(),self.runner.muted,self.runner.phase,text)
        row["host_bounds_ns"][1]=self.runner.clock()
        (self.directory/row["ui_xml_path"]).write_text(xml(self.runner.muted,self.runner.phase,text))
        self.observations.append(row);return row
    def validated_window_touch(self,label,selector,*,context,value):
        saved=json.loads((self.runner.directory/subject.RECOVERY_FILE).read_text())
        assert saved["intents"][-1]["status"]=="intent_recorded" and len(context)==4
        if self.runner.no_input:raise Incomplete("popup disappeared before input")
        self.observe("before_input");action=gesture(self.runner.clock());self.runner.inputs+=1
        self.runner.muted=True;self.runner.sequence+=1
        self.runner.replay.events += [packets.command(0x34,(),MODEL,self.runner.clock(),self.runner.sequence),
                                      packets.display(MODEL,self.runner.clock(),True)]
        action["host_bounds_ns"][1]=self.runner.clock();self.actions.append(action)
        if self.runner.loss:
            action["control_receipt"]["response_admitted"]=False
            raise Incomplete("input receipt lost")
        return action


def wait(runner,driver,expected,**kwargs):
    deadline=kwargs.get("deadline_ns",runner.clock()+45_000_000_000)
    runner.deadlines=getattr(runner,"deadlines",[])+[(kwargs["label"],deadline)]
    result=None
    for _ in range(4):
        observed=driver.observe(kwargs["label"]);runner.pump()
        if kwargs.get("judge"):
            result=kwargs["judge"](deadline_ns=deadline,observed_until_ns=None)
            if result["result"]!="INCOMPLETE":return result
        else:
            result=subject.grade_state([observed],expected,session_id=driver.session_id,boot_id=driver.boot_id,
                package=subject.PACKAGE,start_ns=kwargs["start_ns"],deadline_ns=deadline)
            if result["result"]=="PASS":return result
    if not kwargs.get("judge"):subject._require_pass(result)
    return result


class PolicyTests(unittest.TestCase):
    def setup_case(self,directory):
        runner=Runner(directory);driver=Driver(runner);proof={"identity":{"git":"fixture","image":"fixture"},"checks":[]}
        return runner,driver,proof
    def patches(self,runner):
        return patch.object(subject.time,"monotonic_ns",runner.clock),patch.object(subject,"_wait_app",wait)
    def start(self,runner,driver,proof):
        a,b=self.patches(runner)
        with a,b:return subject.start_soft_mute(runner,driver,proof,MODEL)
    def finish(self,runner,driver,proof,clear,new):
        a,b=self.patches(runner)
        with a,b:return subject.finish_soft_mute_policy(runner,driver,proof,MODEL,clear_phase=clear,new_phase=new)
    def restore(self,runner,driver,proof):
        a,b=self.patches(runner)
        with a,b:return subject.restore_soft_mute(runner,driver,proof,MODEL)
    def grade(self,runner,driver,proof,clear,new,**patches):
        data=proof["soft_mute"];intent=deepcopy(data["intents"][1]);intent.update(patches.pop("intent",{}))
        return subject.grade_policy_unmute(patches.pop("events",runner.replay.events),driver.observations,intent,data["intents"][0],MODEL,
            controls=patches.pop("controls",runner.replay.control_requests),clear_phase=patches.pop("clear_phase",clear),
            new_phase=patches.pop("new_phase",new),scenario_path=runner.replay.out_dir/"replay_scenario.json",
            deadline_ns=runner.clock(),**patches)
    def test_real_popup_and_policy35_pass_with_one_input_and_distinct_phase3_window(self):
        for origin in ("clear","new"):
            with self.subTest(origin=origin),tempfile.TemporaryDirectory() as directory:
                r,d,p=self.setup_case(directory);intent=self.start(r,d,p)
                self.assertEqual(intent["status"],"intent_recorded");self.assertEqual(len(r.replay.control_requests),1)
                clear=r.advance(2,off=origin=="clear");new=r.advance(3,off=origin=="new")
                result=self.finish(r,d,p,clear,new)
                self.assertEqual(result["result"],"PASS");self.assertEqual(r.inputs,1);self.assertEqual(r.reset_count,0)
                self.assertEqual([w["phase_index"] for w in p["soft_mute"]["windows"]],[1,1,3])
                self.assertFalse(result["manual_undo_qualified"])
                self.assertEqual(result["action"]["input_method"],"authored_policy_stimulus")
                self.assertEqual(result["action"]["host_bounds_ns"],[clear["control"]["request_before_ns"],new["control"]["request_after_ns"]])
                self.assertEqual(result["off_observed_interval"],"after_clear_before_new_request" if origin=="clear" else "after_new_bundle_accepted")
                used=[deadline for label,deadline in r.deadlines if label=="policy_new_ka_readback"]
                self.assertEqual(used,[intent["response_deadline_ns"]])
    def test_absent35_cannot_pass_and_recovery_reset_is_separate_once_only(self):
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p);clear=r.advance(2);new=r.advance(3)
            with self.assertRaises(Incomplete):self.finish(r,d,p,clear,new)
            closed=p["soft_mute"]["intents"][1]["closed_ns"]
            self.assertEqual(self.restore(r,d,p),"verified");self.assertEqual(r.reset_count,1)
            self.assertEqual(r.assert_failed_before_reset,"INCOMPLETE")
            self.assertEqual(p["checks"][-1]["result"],"INCOMPLETE");self.assertFalse(p["soft_mute"]["collection_completed"])
            self.assertEqual(p["soft_mute"]["intents"][1]["closed_ns"],closed)
            self.assertFalse(any(e.get("commandID")==0x35 for e in r.replay.events))
            self.assertEqual(self.restore(r,d,p),"verified");self.assertEqual(r.reset_count,1)
    def test_fixture_false_before_actual35_is_failure_even_if_later_command_and_ui_match(self):
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p);clear=r.advance(2,premature_false=True);new=r.advance(3,off=True)
            with self.assertRaises(BehaviorFailure):self.finish(r,d,p,clear,new)
            self.assertIn("before any actual app OFF",p["checks"][-1]["reason"])
    def test_missing_malformed_late_rejected_or_retired35_cannot_qualify(self):
        for case in ("missing","rejected","payload","generation","retired","late"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as directory:
                r,d,p=self.setup_case(directory);self.start(r,d,p);clear=r.advance(2);new=r.advance(3,off=case!="missing")
                d.observe("fresh_new")
                if case not in ("missing","retired"):
                    off=next(e for e in r.replay.events if e.get("commandID")==0x35)
                    if case=="rejected":off["accepted"]=False
                    elif case=="payload":off["payloadHex"]="01"
                    elif case=="generation":off["transportGeneration"]=2
                    elif case=="late":off["hostMonotonicNs"]=p["soft_mute"]["intents"][1]["response_deadline_ns"]+1
                if case=="retired":r.replay.events.append({"state":"session_transport","active":False})
                self.assertNotEqual(self.grade(r,d,p,clear,new)["result"],"PASS")
    def test_actual_controls_and_source_bundles_are_required_not_caller_labels(self):
        for case in ("control_missing","control_changed","bundle","order","sample","deadline"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as directory:
                r,d,p=self.setup_case(directory);self.start(r,d,p);clear=r.advance(2);new=r.advance(3,off=True);d.observe("fresh_new")
                kw={}
                if case=="control_missing":kw["controls"]=r.replay.control_requests[:2]
                elif case=="control_changed":new=deepcopy(new);new["control"]["request_before_ns"]+=1
                elif case=="bundle":new=deepcopy(new);new["accepted_bundle"][0]["payloadHex"]="00"
                elif case=="order":new=deepcopy(new);new["control"]["control_sequence"]=2
                elif case=="sample":new["request"]["sourceIndex"]=2
                elif case=="deadline":kw["intent"]={"response_deadline_ns":1}
                self.assertNotEqual(self.grade(r,d,p,clear,new,**kw)["result"],"PASS")
    def test_intervening_changed_then_restored_model_before_clear_is_still_a_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p)
            r.sequence+=1;r.replay.events.append(packets.command(0x36,(1,),{**MODEL,"mode":119},r.clock(),r.sequence))
            r.sequence+=1;r.replay.events.append(packets.command(0x36,(3,),MODEL,r.clock(),r.sequence))
            clear=r.advance(2);new=r.advance(3,off=True);d.observe("fresh_new")
            self.assertEqual(self.grade(r,d,p,clear,new)["result"],"FAIL")
    def test_unknown_memo_or_lost_on_receipt_keeps_incomplete_and_restores_only_owned_fixture(self):
        for case in ("unknown","lost","no_input"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as directory:
                r,d,p=self.setup_case(directory)
                setattr(r,{"unknown":"unknown","lost":"loss","no_input":"no_input"}[case],True)
                with self.assertRaises(Incomplete):self.start(r,d,p)
                self.assertEqual(self.restore(r,d,p),"verified")
                self.assertEqual(r.inputs,0 if case=="no_input" else 1)
                self.assertEqual(r.reset_count,0 if case=="no_input" else 1)
                self.assertEqual(p["checks"][-1]["result"],"INCOMPLETE")
    def test_unowned_mute_model_conflict_and_uncertain_reset_refuse_retry(self):
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p);r.reset_error=True;r.reset_apply=False
            with self.assertRaises(Incomplete):self.restore(r,d,p)
            with self.assertRaises(Incomplete):self.restore(r,d,p)
            self.assertEqual(r.reset_count,1)
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p);r.reset_error=True
            with self.assertRaises(Incomplete):self.restore(r,d,p)
            self.assertEqual(self.restore(r,d,p),"verified");self.assertEqual(r.reset_count,1)
            self.assertEqual(p["checks"][-1]["result"],"INCOMPLETE")
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);r.no_input=True
            with self.assertRaises(Incomplete):self.start(r,d,p)
            r.muted=True;r.replay.events.append(packets.command(0x34,(),MODEL,r.clock(),2))
            with self.assertRaises(Incomplete):self.restore(r,d,p)
            self.assertEqual(r.reset_count,0)
        with tempfile.TemporaryDirectory() as directory:
            r,d,p=self.setup_case(directory);self.start(r,d,p)
            r.replay.events += [packets.command(0x36,(1,),{**MODEL,"mode":119},r.clock(),3),
                                packets.command(0x36,(3,),MODEL,r.clock(),4)]
            with self.assertRaises(Incomplete):self.restore(r,d,p)
            self.assertEqual(r.reset_count,0)


class ReaderTests(unittest.TestCase):
    def test_actual_user_mute_and_hidden_empty_are_observed_but_unknown_is_retained(self):
        for text,visible,wanted in (("User Mute",True,True),("Muted until new",True,True),("",False,False),
                                    ("User Mute",False,None),("USER MUTE",True,None),("Unknown",True,None),("",True,None)):
            fields=subject.read_soft_mute_fields(SimpleNamespace(nodes=parse_ui(xml(text=text,visible=visible))))
            self.assertIs(fields["user_muted"],wanted);self.assertEqual(fields["user_mute_text"],text)


class VisualTests(unittest.TestCase):
    def evidence(self,directory):
        t=PolicyTests();r,d,p=t.setup_case(directory);t.start(r,d,p);clear=r.advance(2);new=r.advance(3,off=True);t.finish(r,d,p,clear,new)
        r.advance(4)
        replay=r.replay.out_dir/"behavior_replay_result.json"
        replay.write_text(json.dumps({"lifecycle_completed":True,"events":r.replay.events,"control_requests":r.replay.control_requests,
                                      "fixture_recovery_requests":r.replay.fixture_recovery_requests}))
        p.update(collection_completed=True,android_actions=d.actions,replay_sha256=hashlib.sha256(replay.read_bytes()).hexdigest())
        (r.directory/"jbv1"/"round-trip.json").write_text(json.dumps(p))
        (r.directory/"observations.json").write_text(json.dumps({"identity":p["identity"],"capture_completed":True}))
        return r,d,p
    def frames(self,proof,variant=None):
        class Frames:
            def __init__(self,path):pass
            def native_observations(self,start,end,observe):
                stage=next(w for w in proof["soft_mute"]["windows"] if w["window_ns"]==[start,end])
                value={"frequency":"34.850" if stage["phase_index"]==3 else "34.700","band":"ka","direction":"FRONT","counter":"1",
                       "physical_muted":stage["name"]=="muted","guards":{"counter":150,"status":150},"ble_badge":{"state":"readable","color":"green"}}
                rows=[{**deepcopy(value),"host_monotonic_ns":start+i*100_000_000,"frame_seq":i+1} for i in range(3)]
                if stage["name"]=="after":
                    if variant=="oldfreq":rows[1]["frequency"]="34.700"
                    if variant=="muted":rows[1]["physical_muted"]=True
                    if variant=="unknown":rows[1]["physical_muted"]=None
                    if variant=="link":rows[1]["ble_badge"]["color"]="red"
                return rows
        return Frames
    def test_after_window_is_phase3_and_all_frames_remain_required(self):
        for variant,wanted in ((None,"PASS"),("oldfreq","FAIL"),("muted","FAIL"),("unknown","INCOMPLETE"),("link","FAIL")):
            with self.subTest(variant=variant),tempfile.TemporaryDirectory() as directory:
                _,_,p=self.evidence(directory)
                self.assertEqual(subject.analyze_soft_mute(directory,frames_factory=self.frames(p,variant))["result"],wanted)
    def test_final_control_records_raw_ui_or_fixture_recovery_cannot_be_replaced_by_stored_pass(self):
        for case in ("control","raw","reset","replay_reset","window"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as directory:
                r,d,p=self.evidence(directory)
                if case=="control":
                    path=r.replay.out_dir/"behavior_replay_result.json";data=json.loads(path.read_text());data["control_requests"][1]["request_before_ns"]+=1
                    path.write_text(json.dumps(data));p["replay_sha256"]=hashlib.sha256(path.read_bytes()).hexdigest()
                elif case=="raw":
                    row=p["soft_mute"]["original_ui"];path=d.directory/row["ui_xml_path"];path.write_text(path.read_text().replace('34.700','34.750'))
                elif case=="reset":p["soft_mute"]["fixture_recovery"]={"scope":"recovery_only_not_app_command"}
                elif case=="replay_reset":
                    path=r.replay.out_dir/"behavior_replay_result.json";data=json.loads(path.read_text());data["fixture_recovery_requests"]=[{"control":"reset_fixture_soft_mute"}]
                    path.write_text(json.dumps(data));p["replay_sha256"]=hashlib.sha256(path.read_bytes()).hexdigest()
                elif case=="window":p["soft_mute"]["windows"][2]["phase_index"]=1
                (r.directory/"jbv1"/"round-trip.json").write_text(json.dumps(p));(r.directory/"jbv1"/"soft-mute.json").write_text(json.dumps(p["soft_mute"]))
                with self.assertRaises((Incomplete,BehaviorFailure)):subject.analyze_soft_mute(directory,frames_factory=self.frames(p))


if __name__=="__main__":unittest.main()
