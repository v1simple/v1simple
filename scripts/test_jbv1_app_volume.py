"""System-volume widget ranges and independence from actual detector traffic."""
from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parent/"bench"))
import jbv1_app_volume as subject
from android import AndroidObservationDeadline, parse_ui
from behavior_state import BehaviorFailure, Incomplete
from jbv1 import SUPPORTED_VERSION
from test_jbv1_settings import node


MODEL = {"mode":119,"mainVolume":4,"mutedVolume":0,"savedMainVolume":4,"savedMutedVolume":0,
         "userBytes":[1,2,3,4,5,6],"sweepDefinitions":[]}


def ui(level=6,*,volume=True,main=4,mute=0,app_muted=False,patch=None):
    def slider(resource,value,maximum):
        return node(subject.PACKAGE+":id/"+resource,**{"class":"android.widget.SeekBar","actions":"16908349",
            "range-type":"0","range-min":"0.0","range-max":str(float(maximum)),"range-current":str(float(value))})
    contents = node(subject.PACKAGE+":id/tvJBV1info",SUPPORTED_VERSION+" fixture")+node(subject.PACKAGE+":id/tvV1C","GN2")
    if volume:
        contents += slider("sbAlert",level,15)+slider("sbAlertV1",main,9)+slider("sbAlertV1Muted",mute,9)
        contents += node(subject.PACKAGE+":id/tvAlertV1",str(main))+node(subject.PACKAGE+":id/tvAlertV1Muted",str(mute))
        contents += node(subject.PACKAGE+":id/ivSound",clickable="true")+node(subject.PACKAGE+":id/ivClose",clickable="true")
        if app_muted:
            contents += node(subject.PACKAGE+":id/tvAutoVolumeMode","APP MUTED")
    else:
        contents += node(subject.PACKAGE+":id/tvStatus","L")+node(subject.PACKAGE+":id/audioButton",clickable="true")
    raw = "<hierarchy>"+contents+"</hierarchy>"
    raw = patch(raw) if patch else raw
    start = time.monotonic_ns()
    return SimpleNamespace(raw_xml=raw,nodes=parse_ui(raw),host_start_ns=start,host_end_ns=start+1,
        foreground_activity=subject.PACKAGE+"/.V1Screen",boot_id="boot-one",observation_backend="observer",
        observer_apk_sha256="a"*64)


def callback(when,*,sequence=1,model=None,generation=0,command=1):
    return {"state":"detector_command","hostMonotonicNs":when,"commandID":command,"commandSequence":sequence,
            "transportGeneration":generation,"accepted":True,"modelState":deepcopy(MODEL if model is None else model)}


def packet(when,*,main=4,mute=0,muted=False):
    data = bytearray((0xAA,0xD8,0xEA,0x31,0x09,0,0,0,0,0,int(muted),0,main*16+mute))
    data.extend((sum(data)%256,0xAB))
    return {"state":"notification_accepted","characteristic":"B2CE","hostMonotonicNs":when,"payloadHex":data.hex()}


class AppVolumeEvidenceTests(unittest.TestCase):
    def test_original_range_and_all_levels_are_observed_without_expected_value_input(self):
        for level in range(16):
            fields = subject.read_app_volume(ui(level))
            self.assertEqual(fields,{"app_volume":level,"main_volume":4,"mute_volume":0,"app_muted":False})
            levels = subject.all_levels(level)
            self.assertEqual(sorted(levels),list(range(16)))
            self.assertEqual(levels[-1],level)
            self.assertTrue(all(a != b for a,b in zip([level]+levels,levels)))
        for bad in (True,-1,16,6.0):
            with self.assertRaises(ValueError):subject.all_levels(bad)

    def test_partial_wrong_range_action_pair_or_mute_cannot_supply_a_readback(self):
        changes = [lambda xml:xml.replace('range-current="6.0"','range-current="unknown"',1),
                   lambda xml:xml.replace('range-max="15.0"','range-max="25.0"',1),
                   lambda xml:xml.replace('actions="16908349"','actions="16"',1),
                   lambda xml:xml.replace('text="4"','text="5"',1)]
        for change in changes:
            with self.assertRaises(Incomplete):subject.read_app_volume(ui(patch=change))
        self.assertIs(subject.read_app_volume(ui(app_muted=True))["app_muted"],True)
        with self.assertRaises(Incomplete):subject.read_app_volume(ui(volume=False))

    def grade(self,events):
        return subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,start_event_index=0,
            end_event_index=len(events),generation=0,muted=False,deadline_ns=300)

    def test_fresh_actual_callback_and_checksum_valid_current_pair_are_both_required(self):
        self.assertEqual(self.grade([callback(150),packet(160)])["result"],"PASS")
        for events in ([],[callback(150)],[packet(160)],[callback(80),packet(160)],
                       [callback(150),{**packet(160),"payloadHex":"00"}]):
            self.assertEqual(self.grade(events)["result"],"INCOMPLETE")

    def test_forbidden_commands_all_model_fields_pair_and_mute_are_independent_controls(self):
        for command in (0x39,0x34,0x35):
            self.assertEqual(self.grade([callback(150,command=command),packet(160)])["result"],"FAIL")
        for key,value in (("mode",56),("savedMainVolume",5),("userBytes",[9]),("sweepDefinitions",[[1,2]])):
            model = {**MODEL,key:value}
            self.assertEqual(self.grade([callback(150,model=model),packet(160)])["result"],"FAIL")
        for wrong in (packet(170,main=5),packet(170,mute=1),packet(170,muted=True)):
            self.assertEqual(self.grade([callback(150),packet(160),wrong])["result"],"FAIL")

    def test_retirement_generation_or_missing_identity_cannot_be_hidden_by_later_correct_traffic(self):
        for events in ([callback(150,generation=1),packet(160)],
                       [callback(150,generation=True),packet(160)],
                       [callback(150),packet(160),{"state":"session_transport","active":False,
                         "observerHostMonotonicNs":10000},{"state":"session_transport","active":True}]):
            self.assertEqual(self.grade(events)["result"],"INCOMPLETE")

    def test_closed_lexical_and_native_time_bounds_exclude_later_intentional_core_controls(self):
        events = [callback(150),packet(160),callback(400,sequence=2,command=0x39)]
        kwargs = {"start_event_index":0,"generation":0,"muted":False,"deadline_ns":300}
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=2,**kwargs)["result"],"PASS")
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=3,**kwargs)["result"],"PASS")
        events[-1]["hostMonotonicNs"] = 170
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=3,**kwargs)["result"],"FAIL")
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=2,**kwargs)["result"],"PASS")
        events[-1] = {"state":"session_transport","active":False,"observerHostMonotonicNs":10000}
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=3,**kwargs)["result"],"INCOMPLETE")
        self.assertEqual(subject.grade_independence(events,{"host_bounds_ns":[90,100]},MODEL,
            end_event_index=2,**kwargs)["result"],"PASS")


class Device:
    def __init__(self,*,lose_reply=False,close_error=False,foreign_level=False,model_drift=False):
        self.level,self.volume,self.lose_reply = 6,True,lose_reply
        self.inputs,self.opens,self.closes = [],0,0
        self.close_error,self.foreign_level,self.model_drift = close_error,foreign_level,model_drift
        self.main = 4

    def snapshot(self,*,deadline_ns=None):return ui(self.level,volume=self.volume,main=self.main)
    def package_info(self,package):return SimpleNamespace(version_name=SUPPORTED_VERSION,version_code="1")
    def info(self):return SimpleNamespace(serial="fixture-tablet",boot_id="boot-one")


class Driver:
    def __init__(self,device):self.device = device
    def _record(self,snapshot,label):return {}
    def semantic_set_progress(self,label,selector,target):
        self.device.inputs.append(target)
        self.device.level = target
        if self.device.model_drift:
            self.device.main = 5
        if self.device.lose_reply:
            self.device.lose_reply = False
            if self.device.foreign_level:
                self.device.level = 15
            raise Incomplete("one actual progress input lost its reply")
        now = time.monotonic_ns()
        return {"input_method":"semantic_set_progress","host_bounds_ns":[now,now+1],"control_receipt":{
            "control_action":"set_progress","accepted":True,"action_attempted":True,"response_admitted":True,
            "target_resource_id":subject.PACKAGE+":id/sbAlert","target_package":subject.PACKAGE,"boot_id":"boot-one",
            "observer_apk_sha256":"a"*64,"requested_value":target}}
    def semantic_click(self,label,selector):
        if selector.resource_id.endswith(":id/ivClose"):
            self.device.volume = False
            self.device.closes += 1
            if self.device.close_error:
                self.device.close_error = False
                raise Incomplete("one actual close input lost its reply")
        else:
            self.device.volume = True
            self.device.opens += 1
        return {}


class AppVolumeCollectionTests(unittest.TestCase):
    def runner(self,directory):
        replay = SimpleNamespace(events=[callback(time.monotonic_ns()-1000),packet(time.monotonic_ns()-900)],health_problem=lambda:"")
        def pump():
            when = time.monotonic_ns()
            replay.events.extend((callback(when,sequence=len(replay.events)+1),packet(when+1)))
        return SimpleNamespace(directory=Path(directory),expected={"git":"fixture","image":"fixture"},replay=replay,pump=pump)

    def test_complete_collection_visits_every_changed_level_and_reopens_before_independent_readback(self):
        with tempfile.TemporaryDirectory() as directory:
            device = Device()
            result = subject.run_app_volume(self.runner(directory),Driver(device),MODEL)
            self.assertEqual(result["result"],"PASS")
            self.assertEqual(device.inputs,subject.all_levels(6))
            self.assertEqual((device.opens,device.closes),(16,16))
            self.assertEqual(device.level,6)
            journal = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal["restoration"],"verified")
            self.assertEqual(len(journal["checks"]),16)
            self.assertTrue(all(row["readback"]["label"] == "app_volume_reopened" for row in journal["checks"]))
            for intent in journal["intents"]:
                self.assertLessEqual(intent["start_event_index"],intent["end_event_index"])
                self.assertGreaterEqual(intent["closed_ns"],intent["action"]["host_bounds_ns"][1])
            self.assertGreaterEqual(journal["end_event_index"],journal["intents"][-1]["end_event_index"])

    def test_uncertain_applied_slider_input_is_not_repeated_and_original_is_restored(self):
        with tempfile.TemporaryDirectory() as directory:
            device = Device(lose_reply=True)
            with self.assertRaisesRegex(Incomplete,"lost its reply"):
                subject.run_app_volume(self.runner(directory),Driver(device),MODEL)
            self.assertEqual(device.inputs,[7,6])
            self.assertEqual(device.level,6)
            journal = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal["collection_error"],"Incomplete")
            self.assertEqual(journal["restoration"],"verified")

    def test_interruption_after_dialog_close_is_observed_and_original_restored_without_repeating_close(self):
        with tempfile.TemporaryDirectory() as directory:
            device = Device(close_error=True)
            with self.assertRaisesRegex(Incomplete,"close input lost"):
                subject.run_app_volume(self.runner(directory),Driver(device),MODEL)
            self.assertEqual(device.inputs,[7,6])
            self.assertEqual(device.level,6)
            journal = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal["restoration"],"verified")

    def test_cleanup_does_not_overwrite_an_unowned_current_system_volume(self):
        with tempfile.TemporaryDirectory() as directory:
            device = Device(lose_reply=True,foreign_level=True)
            with self.assertRaises(Incomplete):
                subject.run_app_volume(self.runner(directory),Driver(device),MODEL)
            self.assertEqual(device.inputs,[7])
            self.assertEqual(device.level,15)
            journal = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal["restoration"],"unverified")

    def test_owned_system_volume_is_restored_even_when_the_independent_detector_pair_drifted(self):
        with tempfile.TemporaryDirectory() as directory:
            device = Device(model_drift=True)
            with self.assertRaises(BehaviorFailure):
                subject.run_app_volume(self.runner(directory),Driver(device),MODEL)
            self.assertEqual(device.inputs,[7,6])
            self.assertEqual((device.level,device.main),(6,5))
            journal = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal["collection_error"],"BehaviorFailure")
            self.assertEqual(journal["restoration"],"verified")


if __name__ == "__main__":unittest.main()
