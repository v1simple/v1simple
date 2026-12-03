"""One layout-only reveal using the real adapter and a fake ADB boundary."""
import base64
from dataclasses import replace
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from types import SimpleNamespace
import unittest
import xml.etree.ElementTree as ET

import android as a
import jbv1
import test_bench_android as fixtures


PACKAGE = "example.app"
TARGET = a.Selector(package=PACKAGE, resource_id=PACKAGE+":id/option", text="",
    class_name="android.widget.CheckBox", checked=False, enabled=True, visible=False)
SCROLLER = a.Selector(package=PACKAGE, resource_id=PACKAGE+":id/scroll",
    class_name="android.widget.ScrollView", visible=True, enabled=True)


def editor(*, after=False, checked=False, other=True, cls="android.widget.CheckBox"):
    def node(parent, name, kind, bounds, **extra):
        return ET.SubElement(parent, "node", {"package":PACKAGE,"resource-id":PACKAGE+":id/"+name,
            "class":kind,"text":"","content-desc":"","bounds":bounds,"enabled":"true",
            "visible-to-user":"true","password":"false","clickable":"false","long-clickable":"false",
            "checkable":"false","checked":"false","scrollable":"false","actions":"4,8,64,16908342",**extra})
    hierarchy=ET.Element("hierarchy")
    root=node(hierarchy,"root","android.widget.FrameLayout","[0,0][600,800]")
    scroll=node(root,"scroll","android.widget.ScrollView","[0,100][600,800]",scrollable="true")
    node(scroll,"other","android.widget.CheckBox","[20,150][100,200]",checkable="true",checked=str(other).lower())
    row=node(scroll,"row","android.widget.LinearLayout","[0,300][600,380]" if after else "[0,900][600,800]",
             **{"visible-to-user":str(after).lower()})
    node(row,"option",cls,"[300,300][580,360]" if after else "[300,900][580,800]",
         checkable="true",checked=str(checked).lower(),clickable="true",actions="16,16908342",
         **{"visible-to-user":str(after).lower()})
    return ET.tostring(hierarchy,encoding="unicode")


def mutate(xml, resource, **attributes):
    root=ET.fromstring(xml)
    next(n for n in root.iter("node") if n.get("resource-id")==PACKAGE+":id/"+resource).attrib.update(attributes)
    return ET.tostring(root,encoding="unicode")


class Fake(fixtures.FakeAdb):
    def __init__(self, *, checked=False, cls="android.widget.CheckBox"):
        super().__init__()
        self.xml=editor(checked=checked,cls=cls)
        self.after_xml=editor(after=True,checked=checked,cls=cls)
        self.sdk="35"
        self.uptimes=["20.00 0","20.25 0","20.25 0","20.50 0","20.60 0","20.85 0"]
        self.observer_sequence=[{}, {"device_start_ns":"20610000000","device_end_ns":"20800000000"}]

    def __call__(self,command,**kwargs):
        if command[-3:]==["shell","getprop","ro.build.version.sdk"]:
            self.calls.append((command,kwargs))
            return SimpleNamespace(returncode=0,stdout=self.sdk.encode(),stderr=b"")
        if command[-1:]==[a.CONTROL_COMPONENT] and command[command.index("action")+1]=="show_on_screen":
            self.calls.append((command,kwargs))
            if self.control_timeout:
                raise subprocess.TimeoutExpired(command,kwargs["timeout"])
            encoded=command[command.index("target_base64")+1]
            payload=json.loads(base64.b64decode(encoded))
            node=a.parse_ui(self.xml)[-1]
            fields={"request":command[command.index("request")+1],"control_protocol":"4",
                "control_version":a.OBSERVER_VERSION,"control_action":"show_on_screen","action_id":"16908342",
                "target_role":"anchor","target_base64":encoded,"action_attempted":"true","accepted":"true",
                "device_start_ns":"20300000000","before_ns":"20320000000","action_start_ns":"20330000000",
                "action_end_ns":"20340000000","device_end_ns":"20350000000",
                "target_enabled":"true","target_visible":str(node.visible).lower(),"target_clickable":"true",
                "target_long_clickable":"false","target_checkable":"true","target_checked":str(node.checked).lower(),
                "target_scrollable":"false","target_actions":"16,16908342","show_scope_validated":"true",
                "show_cache_clear_count":"2","show_scroll_steps":str(len(payload["path"])-1),
                "show_root_bounds":payload["show_root"]["bounds"],"display_id":"0"}
            fields.update(self.control_overrides)
            self.xml=self.after_xml
            code=0 if fields.get("control_error") else -1
            text="\n".join("INSTRUMENTATION_RESULT: "+k+"="+v for k,v in fields.items())
            return SimpleNamespace(returncode=0,stdout=(text+f"\nINSTRUMENTATION_CODE: {code}\n").encode(),stderr=b"")
        return super().__call__(command,**kwargs)


def device(*, checked=False, cls="android.widget.CheckBox"):
    fake=Fake(checked=checked,cls=cls)
    dev=a.AndroidDevice("test-device",runner=fake,observation_backend="observer",observer_apk_sha256="a"*64)
    return dev,fake,replace(TARGET,checked=checked,class_name=cls)


def controls(fake):
    return [x[0] for x in fake.calls if x[0][-1:]==[a.CONTROL_COMPONENT]]


class ShowOnScreenTests(unittest.TestCase):
    def test_hidden_checkbox_and_radio_both_checked_values_have_one_layout_action_and_full_readback(self):
        for cls in ("android.widget.CheckBox","android.widget.RadioButton"):
            for checked in (False,True):
                with self.subTest(cls=cls,checked=checked):
                    dev,fake,target=device(checked=checked,cls=cls)
                    result=dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
                    self.assertEqual(len(controls(fake)),1)
                    receipt=result.control_receipt
                    self.assertEqual(receipt["action_id"],"16908342")
                    self.assertTrue(receipt["show_readback_verified"])
                    self.assertEqual(receipt["show_checked_count"],2)
                    self.assertEqual(receipt["show_after_xml_sha256"],hashlib.sha256(result.after_snapshot.raw_xml.encode()).hexdigest())
                    self.assertTrue(result.after_snapshot.select_unique(replace(target,visible=True)).visible)
                    payload=json.loads(base64.b64decode(receipt["request_target_base64"]))
                    self.assertEqual(len(payload),14)
                    self.assertEqual(payload["target_steps"],0)
                    self.assertEqual(payload["guard_steps"],-1)
                    self.assertEqual(payload["path"][-1]["resource-id"],SCROLLER.resource_id)
                    self.assertTrue(payload["show_scroll_selector"]["scrollable"])
                    self.assertEqual(payload["context"],[])
                    self.assertIsNone(payload["value"])
                    self.assertFalse(any("tap" in x or "swipe" in x or "keyevent" in x for x,_ in fake.calls))

    def test_exact_selector_shape_and_api31_are_zero_input_refusals(self):
        invalid=[replace(TARGET,checked=None),replace(TARGET,checked=0),replace(TARGET,visible=None),
            replace(TARGET,enabled=None),replace(TARGET,class_name="android.widget.Switch"),
            replace(TARGET,resource_id=None),replace(TARGET,resource_id="foreign.app:id/option")]
        for target in invalid:
            with self.subTest(target=target):
                dev,fake,_=device()
                with self.assertRaises(ValueError):dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
                self.assertEqual(controls(fake),[])
        dev,fake,target=device();fake.sdk="31"
        with self.assertRaises(a.AndroidError):dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
        self.assertEqual(controls(fake),[])
        dev,fake,target=device()
        with self.assertRaises(ValueError):dev.semantic_show_on_screen(target,scroll_ancestor=replace(SCROLLER,text=""))
        self.assertEqual(controls(fake),[])

    def test_missing_action_foreign_duplicate_and_wrong_nearest_scroll_refuse_before_controller(self):
        for kind in ("no_action","disabled","unknown_checked","duplicate","foreign_parent","no_scroll","wrong_scroll"):
            with self.subTest(kind=kind):
                dev,fake,target=device()
                if kind=="no_action":fake.xml=mutate(fake.xml,"option",actions="16")
                elif kind=="disabled":fake.xml=mutate(fake.xml,"option",enabled="false")
                elif kind=="unknown_checked":fake.xml=mutate(fake.xml,"option",checked="unknown")
                elif kind=="foreign_parent":fake.xml=mutate(fake.xml,"row",package="foreign.app")
                elif kind=="no_scroll":fake.xml=mutate(fake.xml,"scroll",scrollable="false")
                elif kind=="wrong_scroll":fake.xml=mutate(fake.xml,"row",**{"class":"android.widget.ScrollView"})
                elif kind=="duplicate":
                    root=ET.fromstring(fake.xml);row=list(root.iter("node"))[-2]
                    row.append(ET.fromstring(ET.tostring(list(row)[0])))
                    fake.xml=ET.tostring(root,encoding="unicode")
                with self.assertRaises(a.AndroidError):dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
                self.assertEqual(controls(fake),[])

    def test_wrong_or_incomplete_native_scope_receipts_never_qualify_or_repeat(self):
        for change in ({"show_scope_validated":"false"},{"show_cache_clear_count":"1"},
                {"show_scroll_steps":"1"},{"show_root_bounds":"[0,0][1,1]"},{"display_id":"1"},
                {"target_checked":"true"},{"target_checkable":"false"},{"target_actions":"16"},
                {"target_visible":"true"},{"accepted":"false"},{"control_error":"target_not_unique"}):
            with self.subTest(change=change):
                dev,fake,target=device();fake.control_overrides.update(change)
                with self.assertRaises(a.AndroidControlError) as caught:
                    dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
                self.assertEqual(len(controls(fake)),1)
                self.assertIsNotNone(caught.exception.raw_control_response)
                self.assertNotEqual(caught.exception.control_receipt.get("show_readback_verified"),True)

    def test_after_snapshot_is_mandatory_visible_same_context_and_every_checked_state_unchanged(self):
        for kind in ("still_hidden","target_changed","other_changed","missing_other","out_of_scroll","root_changed",
                     "root_hidden","root_disabled","detached_row"):
            with self.subTest(kind=kind):
                dev,fake,target=device()
                if kind=="still_hidden":fake.after_xml=editor()
                elif kind=="target_changed":fake.after_xml=editor(after=True,checked=True)
                elif kind=="other_changed":fake.after_xml=editor(after=True,other=False)
                elif kind=="out_of_scroll":fake.after_xml=mutate(fake.after_xml,"option",bounds="[300,790][580,850]")
                elif kind=="root_changed":fake.after_xml=mutate(fake.after_xml,"root",bounds="[0,0][700,800]")
                elif kind=="root_hidden":fake.after_xml=mutate(fake.after_xml,"root",**{"visible-to-user":"false"})
                elif kind=="root_disabled":fake.after_xml=mutate(fake.after_xml,"root",enabled="false")
                elif kind=="detached_row":
                    root=ET.fromstring(fake.after_xml);owner=root[0];scroll=owner[0];row=scroll[-1]
                    scroll.remove(row);owner.append(row);fake.after_xml=ET.tostring(root,encoding="unicode")
                elif kind=="missing_other":
                    root=ET.fromstring(fake.after_xml);scroll=list(root.iter("node"))[1]
                    scroll.remove(list(scroll)[0]);fake.after_xml=ET.tostring(root,encoding="unicode")
                with self.assertRaises(a.AndroidControlError) as caught:
                    dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
                self.assertEqual(len(controls(fake)),1)
                self.assertIsNotNone(caught.exception.after_snapshot)
                self.assertTrue(caught.exception.control_receipt["action_attempted"])

    def test_hidden_nodes_remain_ineligible_for_value_inputs_and_show_has_no_value_mode(self):
        dev,fake,target=device()
        with self.assertRaises(a.AndroidError):dev.semantic_click(target,expected_checked=False,checkable_target=True)
        with self.assertRaises(ValueError):dev._semantic_action(target,"show_on_screen",expected_checked=False,
            show_scroll_ancestor=SCROLLER,value=1)
        with self.assertRaises(ValueError):dev._semantic_action(target,"click",show_scroll_ancestor=SCROLLER)
        self.assertEqual(controls(fake),[])

    def test_uncertain_controller_and_original_deadline_consumed_by_readback_never_repeat(self):
        dev,fake,target=device();fake.control_timeout=True
        with self.assertRaises(a.AndroidControlError):dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
        self.assertEqual(len(controls(fake)),1)
        dev,fake,target=device();offset=[0];calls=[0];inventory=dev._checked_inventory
        dev._clock_ns=lambda:time.monotonic_ns()+offset[0]
        def slow_inventory(snapshot,package):
            result=inventory(snapshot,package);calls[0]+=1
            if calls[0]==2:offset[0]=int((dev.timeout_s+1)*1e9)
            return result
        dev._checked_inventory=slow_inventory
        with self.assertRaises(a.AndroidControlError) as caught:
            dev.semantic_show_on_screen(target,scroll_ancestor=SCROLLER)
        self.assertEqual(len(controls(fake)),1)
        self.assertIsNotNone(caught.exception.after_snapshot)
        self.assertNotEqual(caught.exception.control_receipt.get("show_readback_verified"),True)

    def test_real_driver_retains_both_xmls_and_raw_reply_even_when_after_checked_state_changed(self):
        for changed in (False,True):
            with self.subTest(changed=changed),tempfile.TemporaryDirectory() as directory:
                dev,fake,target=device()
                if changed:fake.after_xml=editor(after=True,other=False)
                evidence_dir=Path(directory)/"android"
                driver=jbv1.Jbv1Driver(dev,evidence_dir,session_id="show-fixture",package=PACKAGE,read_fields=lambda x:{})
                if changed:
                    with self.assertRaises(a.AndroidControlError):driver.semantic_show_on_screen("reveal",target,scroll_ancestor=SCROLLER)
                    record=driver.actions[0]
                else:record=driver.semantic_show_on_screen("reveal",target,scroll_ancestor=SCROLLER)
                self.assertEqual(len(driver.actions),1)
                self.assertEqual(len(controls(fake)),1)
                for key in ("raw_source","after_source","raw_control_response"):
                    evidence=record[key];raw=(evidence_dir/evidence["path"]).read_bytes()
                    self.assertEqual(hashlib.sha256(raw).hexdigest(),evidence["sha256"])
                self.assertIs(record["control_receipt"].get("show_readback_verified"),True if not changed else None)

    def test_real_driver_retains_unknown_after_snapshot_without_promoting_it(self):
        with tempfile.TemporaryDirectory() as directory:
            dev,fake,target=device()
            fake.observer_sequence[-1]["node_count"]="999"
            evidence_dir=Path(directory)/"android"
            driver=jbv1.Jbv1Driver(dev,evidence_dir,session_id="show-fixture",package=PACKAGE,read_fields=lambda x:{})
            with self.assertRaises(a.AndroidControlError):driver.semantic_show_on_screen("reveal",target,scroll_ancestor=SCROLLER)
            record=driver.actions[0]
            self.assertEqual(len(controls(fake)),1)
            self.assertNotIn("after_source",record)
            self.assertNotEqual(record["control_receipt"].get("show_readback_verified"),True)
            for key in ("raw_show_after_xml","raw_show_after_observer_response","raw_control_response"):
                evidence=record[key];raw=(evidence_dir/evidence["path"]).read_bytes()
                self.assertEqual(hashlib.sha256(raw).hexdigest(),evidence["sha256"])


if __name__ == "__main__":unittest.main()
