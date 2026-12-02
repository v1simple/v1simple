"""Scoped preference ownership, real XML readback and interrupted recovery."""
import json
import base64
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from xml.sax.saxutils import quoteattr
import xml.etree.ElementTree as ET

sys.path.insert(0,str(Path(__file__).resolve().parent/"bench"))
import jbv1_settings as subject


def binding():
    return {"identity":{"git":"fixture","image":"fixture"},"serial":"fixture-tablet","boot_id":"boot-one",
            "package":subject.PACKAGE,"version_name":"fixture-version","version_code":"1",
            "observation_backend":"observer","observer_apk_sha256":"a"*64}


def node(resource="",text="",children="",**attributes):
    values = {"resource-id":resource,"text":text,"package":subject.PACKAGE,"enabled":"true",
              "visible-to-user":"true","bounds":"[0,0][80,40]",**attributes}
    return "<node "+" ".join(key+"="+quoteattr(value) for key,value in values.items())+">"+children+"</node>"


def snapshot(when, *, priority=False, mute="Fixture mode A", unrelated=False, patch=None):
    def row(title,value):
        widget = (node(subject.PACKAGE+":id/switchWidget",checkable="true",checked=str(value).lower())
                  if type(value) is bool else node("android:id/summary",value))
        return node(children=node("android:id/title",title)+widget)
    xml = "<hierarchy>"+node(subject.PACKAGE+":id/toolbar",children=node(text="V1"))+node(
        subject.PACKAGE+":id/recycler_view",children=row("V1 priority enabled",priority)
        +row("V1 mute button action",mute)+row("Other observed switch",unrelated)
        +row("Other observed summary","Fixture value"))+"</hierarchy>"
    if patch:
        xml = patch(xml)
    return SimpleNamespace(raw_xml=xml,nodes=(),foreground_activity=subject.PACKAGE+"/.FixturePrefsActivity",
                           boot_id="boot-one",host_start_ns=when,host_end_ns=when+1,
                           observation_backend="observer",observer_apk_sha256="a"*64)


def action(when, *, before=False, title="V1 priority enabled"):
    return {"input_method":"semantic_click","boot_id":"boot-one","host_bounds_ns":[when,when+1],
            "control_receipt":{"control_action":"click","boot_id":"boot-one","observer_apk_sha256":"a"*64,
                "response_admitted":True,"action_attempted":True,"accepted":True,
                "anchor_package":subject.PACKAGE,"anchor_resource_id":"android:id/title","anchor_text":title,
                "target_role":"checkable","target_checkable":"true","target_resource_id":subject.PACKAGE+":id/switchWidget",
                "target_package":subject.PACKAGE,"target_checked":str(before).lower(),
                "expected_checked":before,"guard_checked":str(before).lower()}}


def change_switch(xml,**attributes):
    tree = ET.fromstring(xml)
    first = next(node for node in tree.iter() if node.get("resource-id","").endswith(":id/switchWidget"))
    first.attrib.update(attributes)
    return ET.tostring(tree,encoding="unicode")


def dialog(when, *, options=("Fixture mode A","Fixture mode B"), selected="Fixture mode A", patch=None):
    xml = "<hierarchy>"+node(subject.PACKAGE+":id/alertTitle","V1 mute button action")+node(
        subject.PACKAGE+":id/select_dialog_listview",children="".join(
        node("android:id/text1",value,checkable="true",checked=str(value == selected).lower(),
             **{"class":"android.widget.CheckedTextView"}) for value in options))+"</hierarchy>"
    ui = snapshot(when)
    ui.raw_xml = patch(xml) if patch else xml
    return ui


class PreferenceParserTests(unittest.TestCase):
    def test_reads_original_hierarchy_rows_and_preserves_unrelated_values(self):
        result = subject.read_settings_page(snapshot(10))
        self.assertEqual(result["values"],{"v1_priority_enabled":False,"v1_mute_button_action":"Fixture mode A"})
        self.assertEqual(result["observed"]["Other observed switch"],{"checked":False})
        self.assertEqual(result["observed"]["Other observed summary"],{"summary":"Fixture value"})
        # Cached projected nodes cannot replace the original source XML.
        self.assertEqual(subject.read_settings_page(snapshot(20,priority=True))["values"]["v1_priority_enabled"],True)

    def test_partial_duplicate_hidden_or_noncanonical_checked_cannot_be_read_as_false(self):
        changes = [lambda xml:xml.replace('checked="false"','checked="unknown"',1),
                   lambda xml:xml.replace('checkable="true"','checkable="false"',1),
                   lambda xml:xml.replace('text="V1 priority enabled"','text="Missing"'),
                   lambda xml:xml.replace('text="V1 mute button action"','text="Missing"'),
                   lambda xml:xml.replace('text="Fixture mode A"','text=""'),
                   lambda xml:change_switch(xml,**{"visible-to-user":"false"})]
        for change in changes:
            with self.subTest(change=change),self.assertRaises(subject.Incomplete):
                subject.read_settings_page(snapshot(10,patch=change))
        def duplicate_row(xml):
            tree = ET.fromstring(xml)
            recycler = next(node for node in tree.iter() if node.get("resource-id","").endswith(":id/recycler_view"))
            recycler.append(ET.fromstring(ET.tostring(recycler[0])))
            return ET.tostring(tree,encoding="unicode")
        duplicate = snapshot(10,patch=duplicate_row)
        with self.assertRaises(subject.Incomplete):
            subject.read_settings_page(duplicate)

    def test_wrong_page_package_or_flat_query_scope_is_not_a_settings_snapshot(self):
        for change in (lambda xml:xml.replace('text="V1"','text="Other page"'),
                       lambda xml:xml.replace('<node ','<node observation-role="resource_match" ',1)):
            with self.assertRaises(subject.Incomplete):
                subject.read_settings_page(snapshot(10,patch=change))
        ui = snapshot(10)
        ui.foreground_activity = "example.other/.Settings"
        with self.assertRaises(subject.Incomplete):
            subject.read_settings_page(ui)


class SettingsOwnershipTests(unittest.TestCase):
    def owner(self,directory,**kwargs):
        return subject.SettingsJournal.create(directory,binding=binding(),baseline_snapshot=snapshot(10),after_ns=1,**kwargs)

    def test_baseline_and_intent_are_durable_before_any_external_input(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            record = owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
            saved = json.loads((Path(directory)/subject.RECOVERY_FILE).read_text())
            self.assertEqual(saved["baseline"]["fields"]["values"]["v1_priority_enabled"],False)
            self.assertEqual(saved["intents"],[record])
            self.assertEqual(record["status"],"intent_recorded")
            self.assertIsNone(record.get("action"))
            self.assertTrue((Path(directory)/record["capture"]).is_file())

    def test_stale_partial_disabled_identity_or_unrelated_change_cannot_authorize_input(self):
        for kind in ("stale","partial","disabled","boot","helper","unrelated"):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as directory:
                owner = self.owner(directory)
                ui = snapshot(20)
                if kind == "stale":
                    ui = snapshot(10)
                elif kind == "partial":
                    ui = snapshot(20,patch=lambda xml:xml.replace('text="V1 mute button action"','text="Missing"'))
                elif kind == "disabled":
                    ui = snapshot(20,patch=lambda xml:change_switch(xml,enabled="false"))
                elif kind == "boot":
                    ui.boot_id = "boot-two"
                elif kind == "helper":
                    ui.observer_apk_sha256 = "b"*64
                else:
                    ui = snapshot(20,unrelated=True)
                with self.assertRaises(subject.Incomplete):
                    owner.intent("v1_priority_enabled",True,ui,binding=binding(),after_ns=12)
                self.assertEqual(owner.value["intents"],[])

    def test_readback_requires_exact_native_target_guard_and_post_action_capture(self):
        for kind in ("accepted","target","guard","boot","hash","early","title_only"):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as directory:
                owner = self.owner(directory)
                owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
                sent,ui = action(22),snapshot(30,priority=True)
                if kind == "accepted": sent["control_receipt"]["accepted"] = False
                elif kind == "target": sent["control_receipt"]["anchor_text"] = "Other observed switch"
                elif kind == "guard": sent["control_receipt"]["guard_checked"] = "true"
                elif kind == "boot": sent["boot_id"] = "boot-two"
                elif kind == "hash": sent["control_receipt"]["observer_apk_sha256"] = "b"*64
                elif kind == "title_only": sent["control_receipt"]["target_role"] = "anchor"
                else: ui = snapshot(22,priority=True)
                with self.assertRaises(subject.Incomplete):
                    owner.readback(1,ui,binding=binding(),action=sent,after_ns=21)

    def test_wrong_readback_is_a_retained_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
            with self.assertRaises(subject.BehaviorFailure):
                owner.readback(1,snapshot(30),binding=binding(),action=action(22),after_ns=24)
            reloaded = subject.SettingsJournal.load(directory,binding=binding())
            self.assertEqual(reloaded.value["intents"][0]["status"],"readback_mismatch")
            self.assertTrue((Path(directory)/reloaded.value["intents"][0]["readback"]).is_file())

    def test_interruption_before_input_restores_without_authorizing_a_toggle(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
            owner = subject.SettingsJournal.load(directory,binding=binding())
            self.assertEqual(owner.recovery_plan(snapshot(30),binding=binding(),after_ns=22),[])
            with self.assertRaises(subject.Incomplete):
                owner.intent("v1_priority_enabled",False,snapshot(40),binding=binding(),after_ns=32,restoring=True)

    def test_interrupted_applied_input_recovers_once_then_requires_fresh_reopen_and_restart(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
            owner = subject.SettingsJournal.load(directory,binding=binding())
            self.assertEqual(owner.recovery_plan(snapshot(30,priority=True),binding=binding(),after_ns=22),
                [{"field":"v1_priority_enabled","before":True,"target":False}])
            owner.intent("v1_priority_enabled",False,snapshot(40,priority=True),binding=binding(),after_ns=32,restoring=True)
            owner.readback(2,snapshot(50),binding=binding(),action=action(42,before=True),after_ns=44)
            self.assertEqual(owner.verify_restored(snapshot(60),binding=binding(),after_ns=52,phase="reopened"),"required")
            owner = subject.SettingsJournal.load(directory,binding=binding())
            with self.assertRaises(subject.Incomplete):
                owner.verify_restored(snapshot(60),binding=binding(),after_ns=52,phase="restarted")
            self.assertEqual(owner.verify_restored(snapshot(70),binding=binding(),after_ns=62,phase="restarted"),"verified")
            self.assertEqual(owner.recovery_plan(snapshot(80),binding=binding(),after_ns=72),[])

    def test_owned_enum_third_value_and_changed_unrelated_summary_refuse_recovery(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory,enum_choices={"v1_mute_button_action":["Fixture mode A","Fixture mode B","Fixture mode C"]})
            owner.intent("v1_mute_button_action","Fixture mode B",snapshot(20),binding=binding(),after_ns=12)
            with self.assertRaises(subject.Incomplete):
                owner.recovery_plan(snapshot(30,mute="Fixture mode C"),binding=binding(),after_ns=22)
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            owner.intent("v1_priority_enabled",True,snapshot(20),binding=binding(),after_ns=12)
            with self.assertRaises(subject.Incomplete):
                owner.recovery_plan(snapshot(30,priority=True,patch=lambda xml:xml.replace('Fixture value','Changed value')),
                                    binding=binding(),after_ns=22)

    def test_enum_authorization_is_durable_and_requires_complete_current_choice_context(self):
        for kind in ("complete","partial","duplicate","wrong_current","no_current","stale","wrong_title","wrong_parent"):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as directory:
                owner = self.owner(directory,enum_choices={"v1_mute_button_action":["Fixture mode A","Fixture mode B"]})
                owner.intent("v1_mute_button_action","Fixture mode B",snapshot(20),binding=binding(),after_ns=12)
                ui = dialog(30)
                if kind == "partial": ui = dialog(30,options=("Fixture mode A",))
                elif kind == "duplicate": ui = dialog(30,options=("Fixture mode A","Fixture mode A","Fixture mode B"))
                elif kind == "wrong_current": ui = dialog(30,selected="Fixture mode B")
                elif kind == "no_current": ui = dialog(30,selected="Absent")
                elif kind == "stale": ui = dialog(20)
                elif kind == "wrong_title": ui = dialog(30,patch=lambda xml:xml.replace('V1 mute button action','Other dialog'))
                elif kind == "wrong_parent": ui = dialog(30,patch=lambda xml:xml.replace('select_dialog_listview','other_list'))
                if kind == "complete":
                    authorized = owner.authorize_enum_dialog(1,ui,binding=binding(),after_ns=22)
                    self.assertEqual(authorized["text"],"Fixture mode B")
                    self.assertIs(authorized["checked"],False)
                    saved = subject.SettingsJournal.load(directory,binding=binding())
                    self.assertEqual(saved.value["intents"][0]["enum_dialog"],authorized["dialog_capture"])
                    self.assertTrue((Path(directory)/authorized["dialog_capture"]).is_file())
                else:
                    with self.assertRaises(subject.Incomplete):
                        owner.authorize_enum_dialog(1,ui,binding=binding(),after_ns=22)
                    self.assertNotIn("enum_dialog",owner.value["intents"][0])

    def test_enum_action_receipt_without_prior_dialog_authorization_cannot_pass_readback(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory,enum_choices={"v1_mute_button_action":["Fixture mode A","Fixture mode B"]})
            owner.intent("v1_mute_button_action","Fixture mode B",snapshot(20),binding=binding(),after_ns=12)
            sent = action(22)
            sent["control_receipt"].update(anchor_resource_id="android:id/text1",anchor_text="Fixture mode B")
            with self.assertRaises(subject.Incomplete):
                owner.readback(1,snapshot(30,mute="Fixture mode B"),binding=binding(),action=sent,after_ns=24)

    def test_enum_readback_requires_one_touch_pair_and_exact_authorized_context(self):
        for kind in ("complete","missing_context","wrong_context","failed_up","two_downs","old_click"):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as directory:
                owner = self.owner(directory,enum_choices={"v1_mute_button_action":["Fixture mode A","Fixture mode B"]})
                owner.intent("v1_mute_button_action","Fixture mode B",snapshot(20),binding=binding(),after_ns=12)
                authorization = owner.authorize_enum_dialog(1,dialog(30),binding=binding(),after_ns=22)
                sent = action(32)
                sent["input_method"] = "validated_touch"
                receipt = sent["control_receipt"]
                context = [{"selector":selector,"checkable":"checked" in selector,
                            "checked":selector.get("checked",False)} for selector in authorization["context"]]
                receipt.update(control_action="validated_touch",target_role="choice",anchor_resource_id="android:id/text1",
                    target_resource_id="android:id/text1",target_text="Fixture mode B",target_checked="false",
                    anchor_text="Fixture mode B",expected_checked=False,guard_checked="false",context_validated="true",
                    context_count="3",choice_count="2",down_attempts="1",up_attempts="1",down_accepted="true",up_accepted="true",
                    request_target_base64=base64.b64encode(json.dumps({"context":context}).encode()).decode())
                if kind == "missing_context": receipt.pop("request_target_base64")
                elif kind == "wrong_context":
                    context[1]["checked"] = False
                    receipt["request_target_base64"] = base64.b64encode(json.dumps({"context":context}).encode()).decode()
                elif kind == "failed_up": receipt["up_accepted"] = "false"
                elif kind == "two_downs": receipt["down_attempts"] = "2"
                elif kind == "old_click": sent["input_method"] = "semantic_click"
                if kind == "complete":
                    result = owner.readback(1,snapshot(40,mute="Fixture mode B"),binding=binding(),action=sent,after_ns=34)
                    self.assertEqual(result["result"],"PASS")
                else:
                    with self.assertRaises(subject.Incomplete):
                        owner.readback(1,snapshot(40,mute="Fixture mode B"),binding=binding(),action=sent,after_ns=34)

    def test_reload_rejects_version_or_original_capture_projection_changes(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            changed = binding()
            changed["version_code"] = "2"
            with self.assertRaises(subject.Incomplete):
                subject.SettingsJournal.load(directory,binding=changed)
            path = Path(directory)/owner.baseline["xml_path"]
            path.write_text(path.read_text().replace('Fixture mode A','Fixture mode B'))
            with self.assertRaises(subject.Incomplete):
                subject.SettingsJournal.load(directory,binding=binding())

    def test_stored_baseline_value_cannot_replace_the_original_captured_value(self):
        with tempfile.TemporaryDirectory() as directory:
            owner = self.owner(directory)
            stored = json.loads(owner.path.read_text())
            stored["baseline"]["fields"]["values"]["v1_priority_enabled"] = True
            subject.atomic_json(owner.path,stored)
            with self.assertRaises(subject.Incomplete):
                subject.SettingsJournal.load(directory,binding=binding())


if __name__ == "__main__":
    unittest.main()
