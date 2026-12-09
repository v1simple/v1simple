"""Shared-runner preference transactions and interrupted preserving cleanup."""
import base64
import json
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).resolve().parent/"bench"))
import jbv1_preferences as subject
from android import parse_ui
from behavior_state import BehaviorFailure, Incomplete
from test_jbv1_settings import action, dialog, node, snapshot


class Device:
    def __init__(self,*,persistent=True,lose_reply=False,foreign_value=False,stuck_process=False):
        self.serial,self.adb = "fixture-tablet","fixture-adb"
        self.screen,self.priority,self.mute = "main",False,"Fixture mode A"
        self.pid,self.next_pid = 101,102
        self.persistent,self.lose_reply,self.foreign_value,self.stuck_process = persistent,lose_reply,foreign_value,stuck_process
        self.inputs,self.process_queries,self.force_stops = [],[],0
        self.reads = 0

    def info(self):
        return SimpleNamespace(serial=self.serial,boot_id="boot-one")

    def package_info(self,package):
        return SimpleNamespace(version_name="2026.11.04",version_code="2026110400")

    def launch(self,package):
        if self.pid is None:
            self.pid,self.next_pid = self.next_pid,self.next_pid+1
        self.screen = "main"

    def force_stop(self,package):
        self.force_stops += 1
        if not self.stuck_process:
            self.pid = None
        if not self.persistent:
            self.priority,self.mute = False,"Fixture mode A"

    def process_state(self,package):
        result = {"package":package,"pid":self.pid,"returncode":0 if self.pid else 1,
                  "stdout":str(self.pid) if self.pid else "","stderr":"","boot_id":"boot-one",
                  "host_start_ns":time.monotonic_ns(),"host_end_ns":time.monotonic_ns()}
        self.process_queries.append(result)
        return result

    def snapshot(self,*,deadline_ns=None):
        self.reads += 1
        if self.reads > 500:
            raise AssertionError("test navigation did not leave "+self.screen)
        when = time.monotonic_ns()
        ui = snapshot(when,priority=self.priority,mute=self.mute,unrelated=self.foreign_value)
        if self.screen == "dialog":
            ui = dialog(when,selected=self.mute)
            ui.raw_xml = ui.raw_xml.replace("</hierarchy>",node("android:id/button2","CANCEL",clickable="true")+"</hierarchy>")
        elif self.screen != "v1":
            if self.screen == "main":
                contents = node(subject.PACKAGE+":id/btConnect","Connect",clickable="true")+node(
                    subject.PACKAGE+":id/btOptions","Menu",clickable="true")
                ui.foreground_activity = subject.PACKAGE+"/.MainActivity"
            elif self.screen == "menu":
                contents = node(subject.PACKAGE+":id/tvSettings","Settings",clickable="true")
            elif self.screen == "settings":
                contents = node("android:id/title","General")
            else:
                contents = node("android:id/title","V1")
            ui.raw_xml = "<hierarchy>"+contents+"</hierarchy>"
        else:
            # Actual app's Home control sits above its preference hierarchy.
            ui.raw_xml = ui.raw_xml.replace("</hierarchy>",node(subject.PACKAGE+":id/miHome",content_desc="Home",clickable="true")+"</hierarchy>")
            ui.raw_xml = ui.raw_xml.replace('content_desc="Home"','content-desc="Home"')
        ui.nodes = parse_ui(ui.raw_xml)
        return ui


class Driver:
    def __init__(self,device,directory,**kwargs):
        self.device,self.reader = device,kwargs["read_fields"]
        self.observations,self.actions = [],[]

    def _record(self,ui,label):
        record = {"fields":self.reader(ui),"label":label}
        self.observations.append(record)
        return record

    def semantic_click(self,label,selector,**kwargs):
        device = self.device
        ui = device.snapshot()
        matches = [n for n in ui.nodes if selector.matches(n)]
        if len(matches) != 1:
            raise Incomplete("test device semantic anchor is missing or duplicated")
        device.inputs.append((label,selector.text,kwargs))
        before = device.priority
        if kwargs.get("checkable_target"):
            if kwargs.get("expected_checked") is not before:
                raise Incomplete("test device stale checked guard")
            device.priority = not device.priority
            if device.lose_reply:
                device.lose_reply = False
                raise Incomplete("test device lost input reply after one actual toggle")
        elif selector.resource_id.endswith(":id/btOptions"):
            device.screen = "menu"
        elif selector.resource_id.endswith(":id/tvSettings"):
            device.screen = "settings"
        elif selector.text == "General":
            device.screen = "general"
        elif selector.text == "V1":
            device.screen = "v1"
        elif selector.text == "V1 mute button action":
            device.screen = "dialog"
        elif selector.text == "CANCEL":
            device.screen = "v1"
        elif selector.resource_id.endswith(":id/miHome"):
            device.screen = "main"
        record = action(time.monotonic_ns(),before=before)
        self.actions.append(record)
        return record

    def validated_touch(self,label,selector,*,context,expected_checked,**kwargs):
        device = self.device
        ui = device.snapshot()
        if device.screen != "dialog" or selector.text == device.mute or expected_checked is not False:
            raise Incomplete("test device choice guard failed")
        if any(sum(item.matches(node) for node in ui.nodes) != 1 for item in context):
            raise Incomplete("test device choice context is partial")
        device.inputs.append((label,selector.text,kwargs))
        payload = [{"selector":{k:v for k,v in vars(item).items() if v is not None},
                    "checkable":item.checked is not None,"checked":item.checked or False} for item in context]
        device.mute,device.screen = selector.text,"v1"
        record = action(time.monotonic_ns())
        record["input_method"] = "validated_touch"
        record["control_receipt"].update(control_action="validated_touch",target_role="choice",
            anchor_resource_id="android:id/text1",anchor_text=selector.text,target_resource_id="android:id/text1",
            target_text=selector.text,target_checked="false",context_validated="true",context_count="3",choice_count="2",
            down_attempts="1",up_attempts="1",down_accepted="true",up_accepted="true",
            request_target_base64=base64.b64encode(json.dumps({"context":payload}).encode()).decode())
        self.actions.append(record)
        return record


class PreferenceRecipeTests(unittest.TestCase):
    def test_enum_refusal_requires_proven_zero_input_before_trying_a_fresh_dialog(self):
        original = Driver.validated_touch
        for down_attempts in ("0", "1"):
            with self.subTest(down_attempts=down_attempts), tempfile.TemporaryDirectory() as directory:
                device, runner = Device(), self.runner(directory)
                calls = []
                def refuse_first(driver, *args, **kwargs):
                    calls.append(args[0])
                    if len(calls) == 1:
                        raise subject.AndroidControlError("controller_rejected_or_uncertain", {
                            "response_admitted": True, "control_action": "validated_touch",
                            "control_error": "target_not_unique", "action_attempted": "false",
                            "down_attempts": down_attempts, "up_attempts": "0"})
                    return original(driver, *args, **kwargs)
                first, second, third = self.patches(device)
                with first, second, third, patch.object(Driver, "validated_touch", refuse_first):
                    if down_attempts == "0":
                        subject.run_preferences(runner)
                        self.assertEqual(len(calls), 2)
                    else:
                        with self.assertRaises(subject.AndroidControlError):
                            subject.run_preferences(runner)
                        self.assertEqual(len(calls), 1)

    def runner(self,directory):
        return SimpleNamespace(directory=Path(directory),journal=object(),expected={"git":"fixture","image":"fixture"},
            args=SimpleNamespace(android_serial="fixture-tablet",adb="fixture-adb",android_observation="observer",
                                 android_observer_apk_sha256="a"*64),checks=[],plan={},pump=lambda:None)

    def patches(self,device):
        return (patch.object(subject.AndroidDevice,"select",return_value=device),
                patch.object(subject,"Jbv1Driver",Driver),patch.object(subject,"_prepare_awake"))

    def test_complete_recipe_verifies_saved_targets_then_restores_original_and_leaves_main(self):
        with tempfile.TemporaryDirectory() as directory:
            device,runner = Device(),self.runner(directory)
            p1,p2,p3 = self.patches(device)
            with p1,p2,p3:
                checks = subject.run_preferences(runner)
                self.assertEqual(checks[0]["result"],"PASS")
                self.assertTrue(device.priority)
                self.assertEqual(device.mute,"Fixture mode B")
                proof = json.loads((Path(directory)/"jbv1/preferences.json").read_text())
                self.assertEqual(proof["intended_persistence"]["result"],"PASS")
                self.assertEqual(subject.restore_preferences(runner),"verified")
            self.assertFalse(device.priority)
            self.assertEqual(device.mute,"Fixture mode A")
            self.assertEqual(device.screen,"main")
            writes = [row for row in device.inputs if row[0] in ("priority_preference","mute_action_preference")]
            self.assertEqual(len(writes),4)
            self.assertEqual(len([row for row in runner.checks if row["check"] == "jbv1_settings_restoration"]),1)
            owner = subject.SettingsJournal.load(directory,binding=json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())["binding"])
            self.assertEqual(owner.value["restoration"],"verified")

    def test_lost_input_reply_is_not_retried_and_recovery_resolves_owned_actual_value(self):
        with tempfile.TemporaryDirectory() as directory:
            device,runner = Device(lose_reply=True),self.runner(directory)
            p1,p2,p3 = self.patches(device)
            with p1,p2,p3:
                with self.assertRaisesRegex(Incomplete,"lost input reply"):
                    subject.run_preferences(runner)
                self.assertTrue(device.priority)
                self.assertEqual(subject.restore_preferences(runner),"verified")
            writes = [row for row in device.inputs if row[0] == "priority_preference"]
            self.assertEqual(len(writes),2)  # One uncertain change and one owned restoring change.
            self.assertFalse(device.priority)
            self.assertEqual(device.screen,"main")

    def test_session_only_target_values_cannot_pass_saved_preference_qualification(self):
        with tempfile.TemporaryDirectory() as directory:
            device,runner = Device(persistent=False),self.runner(directory)
            p1,p2,p3 = self.patches(device)
            with p1,p2,p3:
                with self.assertRaises(BehaviorFailure):
                    subject.run_preferences(runner)
                self.assertEqual(subject.restore_preferences(runner),"verified")
            proof = json.loads((Path(directory)/"jbv1/preferences.json").read_text())
            self.assertFalse(proof["collection_completed"])
            saved = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(saved["intended_persistence"]["result"],"FAIL")
            self.assertEqual(saved["restoration"],"verified")

    def test_cleanup_refuses_unrelated_changes_before_issuing_preference_writes(self):
        with tempfile.TemporaryDirectory() as directory:
            device,runner = Device(),self.runner(directory)
            p1,p2,p3 = self.patches(device)
            with p1,p2,p3:
                subject.run_preferences(runner)
                device.foreign_value = True
                before = len([row for row in device.inputs if row[0] in ("priority_preference","mute_action_preference")])
                with self.assertRaises(Incomplete):
                    subject.restore_preferences(runner)
                after = len([row for row in device.inputs if row[0] in ("priority_preference","mute_action_preference")])
            self.assertEqual(before,after)
            self.assertFalse(any(row["check"] == "jbv1_settings_restoration" for row in runner.checks))

    def test_actual_process_must_disappear_before_a_restart_can_be_claimed(self):
        with tempfile.TemporaryDirectory() as directory:
            device,runner = Device(stuck_process=True),self.runner(directory)
            p1,p2,p3 = self.patches(device)
            with p1,p2,p3:
                with self.assertRaisesRegex(Incomplete,"did not stop"):
                    subject.run_preferences(runner)
            proof = json.loads((Path(directory)/"jbv1/preferences.json").read_text())
            self.assertFalse(proof["collection_completed"])
            self.assertEqual(proof["lifecycle"][0]["stopped"]["pid"],101)


if __name__ == "__main__":
    unittest.main()
