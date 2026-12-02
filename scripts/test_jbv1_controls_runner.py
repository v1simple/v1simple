"""Real-app volume orchestration with fake native input and literal ESP evidence."""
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
import jbv1_controls_runner as subject
import test_jbv1_controls as packets
from behavior_state import BehaviorFailure, Incomplete

MODEL = {**deepcopy(packets.MODEL),"savedMainVolume":4,"savedMutedVolume":2}


class Clock:
    def __init__(self): self.value=1_000_000_000
    def __call__(self):
        self.value+=1_000_000
        return self.value


class Runner:
    def __init__(self,directory,clock):
        self.directory,self.clock=Path(directory),clock
        self.model=deepcopy(MODEL)
        self.sequence=1
        self.replay=SimpleNamespace(events=[packets.command(1,(),self.model,clock(),1),
                                          packets.display(self.model,clock())],poll=lambda:None,health_problem=lambda:None)
        self.save=False
        self.lose_reply=False
        self.break_unrelated=False
        self.suppress_feedback=False
    def pump(self):
        self.replay.events.append(packets.display(self.model,self.clock()))


class Driver:
    def __init__(self,runner):
        self.runner=runner
        self.directory=runner.directory/"jbv1"/"android"
        self.directory.mkdir(parents=True)
        self.session_id,self.boot_id="session","boot"
        self.observations,self.actions=[],[]
        self.inputs=0
        self.bad_range=False
    def observe(self,label,**kwargs):
        model=self.runner.model
        begin=self.runner.clock()
        nodes=''
        for channel,resource in subject.SLIDERS.items():
            level=model[subject.CHANNEL_KEYS[channel]]
            maximum=10 if self.bad_range else 9
            nodes+=(f'<node package="{subject.PACKAGE}" resource-id="{subject.PACKAGE}:id/{resource}" '
                    f'class="android.widget.SeekBar" text="" enabled="true" visible-to-user="true" '
                    f'actions="16908349" range-type="0" range-min="0" range-max="{maximum}" '
                    f'range-current="{level}" bounds="[20,20][300,50]"/>')
        raw='<hierarchy>'+nodes+'</hierarchy>'
        number=len(self.observations)+1
        path=self.directory/f"ui-{number:05d}.xml"
        path.write_text(raw)
        record={"session_id":self.session_id,"boot_id":self.boot_id,"package":subject.PACKAGE,
            "foreground_activity":subject.PACKAGE+"/.V1Screen","source_id":str(number),
            "ui_xml_path":path.name,"ui_xml_sha256":hashlib.sha256(raw.encode()).hexdigest(),
            "host_bounds_ns":[begin,self.runner.clock()],"field_errors":{},
            "fields":{"screen":"volume","app_muted":False,
                      "main_volume":model["mainVolume"],"mute_volume":model["mutedVolume"]}}
        self.observations.append(record)
        return record
    def semantic_set_progress(self,label,selector,value):
        saved=json.loads((self.runner.directory/subject.RECOVERY_FILE).read_text())
        assert saved["intents"][-1]["status"]=="intent_recorded"
        assert "action" not in saved["intents"][-1]
        self.observe("native_pre_input")
        self.inputs+=1
        start=self.runner.clock()
        resource=selector.resource_id.rsplit('/',1)[-1]
        channel=next(key for key,name in subject.SLIDERS.items() if name==resource)
        self.runner.model[subject.CHANNEL_KEYS[channel]]=value
        save=self.runner.save
        if save:
            self.runner.model.update(savedMainVolume=self.runner.model["mainVolume"],
                                     savedMutedVolume=self.runner.model["mutedVolume"])
        if self.runner.break_unrelated and label=="detector_volume":
            self.runner.model["mode"]=119
        self.runner.sequence+=1
        payload=(self.runner.model["mainVolume"],self.runner.model["mutedVolume"],0xF6 if save else 0xF2)
        self.runner.replay.events.append(packets.command(0x39,payload,self.runner.model,self.runner.clock(),self.runner.sequence))
        if not self.runner.suppress_feedback or label.startswith("restore"):
            self.runner.replay.events.append(packets.display(self.runner.model,self.runner.clock()))
        action={"session_id":self.session_id,"boot_id":self.boot_id,"kind":label,"value":value,
            "host_bounds_ns":[start,self.runner.clock()],"input_method":"semantic_set_progress",
            "control_receipt":{"control_action":"set_progress","target_package":subject.PACKAGE,
                "target_resource_id":selector.resource_id,"requested_value":value,
                "response_admitted":True,"action_attempted":True,"accepted":True}}
        self.actions.append(action)
        if self.runner.lose_reply and label=="detector_volume":
            self.runner.lose_reply=False
            raise Incomplete("input reply lost after dispatch")
        return action


def once(runner,driver,action,judge,**kwargs):
    driver.observe(kwargs["label"])
    return judge(deadline_ns=runner.clock()+1,observed_until_ns=runner.clock())


class ControlsRunnerTests(unittest.TestCase):
    def test_initial_inactive_transport_does_not_retire_the_later_admitted_baseline(self):
        with tempfile.TemporaryDirectory() as directory:
            clock,runner,driver,proof,recovery=self.setup_case(directory)
            runner.replay.events[:0]=[{"state":"session_transport","active":False},
                                      {"state":"session_transport","active":True}]
            self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,20)
            self.assertEqual(runner.model,MODEL)
            self.assertEqual(proof["checks"][0]["result"],"PASS")

    def test_unknown_time_retirement_after_the_baseline_still_blocks_input(self):
        with tempfile.TemporaryDirectory() as directory:
            clock,runner,driver,proof,recovery=self.setup_case(directory)
            with patch.object(subject.time,"monotonic_ns",clock):
                owner=subject._Volumes(runner,driver,proof,recovery,deepcopy(MODEL))
                runner.replay.events.append({"state":"session_transport","active":False})
                with self.assertRaisesRegex(Incomplete,"transport retired"):
                    owner.change("main",5)
            self.assertEqual(driver.inputs,0)

    def test_transient_unrelated_or_generation_change_between_cases_blocks_the_next_input(self):
        for kind in ("model","generation"):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as directory:
                clock,runner,driver,proof,recovery=self.setup_case(directory)
                with patch.object(subject.time,"monotonic_ns",clock),patch.object(subject,"_wait_transaction",once):
                    owner=subject._Volumes(runner,driver,proof,recovery,deepcopy(MODEL))
                    self.assertEqual(owner.change("main",5)["result"],"PASS")
                    altered=deepcopy(runner.model)
                    if kind=="model":altered["mode"]=119
                    runner.sequence+=1
                    changed=packets.command(1,(),altered,clock(),runner.sequence)
                    if kind=="generation":changed["transportGeneration"]=2
                    runner.replay.events.append(changed)
                    runner.sequence+=1
                    runner.replay.events.append(packets.command(1,(),runner.model,clock(),runner.sequence))
                    with self.assertRaises(Incomplete):
                        owner.change("main",6)
                    self.assertEqual(driver.inputs,1)

    def setup_case(self,directory):
        clock=Clock();runner=Runner(directory,clock);driver=Driver(runner)
        proof={"identity":{"git":"fixture","image":"fixture"},"checks":[]}
        recovery=Path(directory)/"jbv1-android-recovery.json"
        recovery.write_text('{}')
        return clock,runner,driver,proof,recovery
    def run_case(self,runner,driver,proof,recovery):
        module=SimpleNamespace(run_app_volume=lambda *args:{"check":"jbv1_app_volume_range","result":"PASS"})
        with patch.object(subject.time,"monotonic_ns",runner.clock),patch.object(subject,"_wait_transaction",once),\
             patch.dict(sys.modules,{"jbv1_app_volume":module}):
            subject.run_controls(runner,driver,proof,recovery,deepcopy(MODEL))
    def test_twenty_native_cases_use_real_packets_and_restore_all_four_before_app_volume(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,20)
            self.assertEqual(runner.model,MODEL)
            self.assertEqual([row['result'] for row in proof['checks']],['PASS','PASS','PASS'])
            journal=json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(journal['restoration'],'verified')
            for channel in ('main','muted'):
                self.assertEqual({row['value'] for row in journal['intents'] if row['channel']==channel},set(range(10)))
            for row in journal['intents']:
                self.assertTrue(row['closed_ns']<row['response_deadline_ns'])
                self.assertEqual(row['result']['result'],'PASS')
                self.assertFalse(row['result']['saved_values_independently_returned'])
    def test_actual_unexpected_save_is_failure_but_owned_ui_cleanup_restores_all_four(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            runner.save=True
            with self.assertRaises(BehaviorFailure):self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,2)
            self.assertEqual(runner.model,MODEL)
            self.assertEqual(proof['checks'][0]['result'],'FAIL')
            self.assertEqual(proof['checks'][-1]['result'],'PASS')
            journal=json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertTrue(journal['intents'][0]['actual_effects'][-1]['save'])
            self.assertEqual(journal['restoration'],'verified')
    def test_reply_loss_never_repeats_original_input_and_compensates_once(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            runner.lose_reply=True
            with self.assertRaises(Incomplete):self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,2)
            self.assertEqual([row['kind'] for row in driver.actions],['detector_volume','restore_detector_volume'])
            self.assertEqual(runner.model,MODEL)
            self.assertEqual(proof['checks'][-1]['result'],'PASS')
    def test_conflicting_unrelated_model_is_not_overwritten_or_claimed_restored(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            runner.break_unrelated=True
            with self.assertRaises(BehaviorFailure):self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,1)
            self.assertEqual(runner.model['mode'],119)
            self.assertEqual(proof['checks'][-1]['result'],'INCOMPLETE')
            self.assertEqual(json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())['restoration'],'unverified')
    def test_native_range_mismatch_or_distinct_saved_pair_refuses_before_input(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            driver.bad_range=True
            with self.assertRaises(Incomplete):self.run_case(runner,driver,proof,recovery)
            self.assertEqual(driver.inputs,0)
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            with self.assertRaises(Incomplete):
                subject.run_controls(runner,driver,proof,recovery,{**MODEL,'savedMainVolume':7})
            self.assertEqual(driver.inputs,0)
    def test_missing_actual_feedback_cannot_pass_even_if_slider_and_model_change(self):
        with tempfile.TemporaryDirectory() as directory:
            _,runner,driver,proof,recovery=self.setup_case(directory)
            runner.suppress_feedback=True
            with self.assertRaises(Incomplete):self.run_case(runner,driver,proof,recovery)
            self.assertEqual(proof['checks'][0]['result'],'INCOMPLETE')
            self.assertEqual(runner.model,MODEL)


if __name__=='__main__':unittest.main()
