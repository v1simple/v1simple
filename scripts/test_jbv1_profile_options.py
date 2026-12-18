import base64
import json
import hashlib
import unittest
from copy import deepcopy
from dataclasses import FrozenInstanceError, replace
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from behavior_state import Incomplete
from jbv1_profile_contract import _save_context, grade_profile_save
from jbv1_profile_editor import (
    CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE, ProfileNavigation, admit_sorter_inventory,
    read_profile_catalog, read_profile_editor,
)
from jbv1_profile_options import KA_BAND, LASER, OPTIONS, _set_bit, record_matches, require_option, select_option
from jbv1_profiles import Owner, SAVE_TARGET, owned_save_source, profile_checks, run_profiles
from test_jbv1_controls import command
from test_jbv1_profile_contract import fixture as laser_fixture
from test_jbv1_profile_editor import catalog, editor, find, snap
from test_jbv1_programming_contract import MODEL, accepted_reply, action, observation, queued_reply


def ka_editor(enabled=True, association="Current", *, name="Unknown"):
    root = editor(association)
    find(root, "etName").set("text", name)
    find(root, "cbKaBand").set("text", "Ka")
    find(root, "cbKaBand").set("checked", str(enabled).lower())
    return root


def ka_fixture(*, enabled=False, model=MODEL, offset=0, sequence=1, tx=1):
    # The selected literal is independent of the option encoder under test.
    target = [127 if enabled else 123, 255, 255, 255, 255, 255]
    expected = {**deepcopy(model), "userBytes": target}
    baseline = queued_reply(model["userBytes"], offset+120, tx)
    returned = queued_reply(target, offset+245, tx+1)
    events = [{"state": "session_transport", "active": True},
        command(0x11, (), model, offset+100, sequence), baseline, accepted_reply(baseline, offset+130),
        command(0x13, target, expected, offset+205, sequence+1),
        command(0x11, (), expected, offset+240, sequence+2), returned, accepted_reply(returned, offset+250)]
    def native(label, when, value):
        row = observation(label+"-"+str(offset), offset+when, screen="programming")
        row["foreground_activity"] = PACKAGE+"/.V1SettingsActivity"
        row["fields"] = read_profile_editor(snap(ka_editor(value)), option=KA_BAND)
        return row
    before = native("ka-baseline", 160, not enabled)
    source = native("ka-source", 180, enabled)
    final = native("ka-final", 280, enabled)
    control = action(source, enabled)
    control["host_bounds_ns"] = [offset+200, offset+210]
    description = {"package": PACKAGE, "resource-id": PACKAGE+":id/btSave", "text": "SAVE",
        "content-desc": "", "class": "android.widget.Button", "bounds": "[10,20][110,80]"}
    context = [{"selector": {"package": PACKAGE, "resource_id": PACKAGE+":id/"+suffix,
        "text": text, "visible": True, **({"checked": value} if value is not None else {})}}
        for suffix, text, value in (("etName","Unknown",None),("cbKaBand","Ka",enabled),
            ("rbV4","Gen2 (v4.1)",True),("rbUSA","USA",True),("rbAdvLogic","Adv Logic",True))]
    receipt = control["control_receipt"]
    receipt.update(context_validated="true", context_count="5", context_mode="positive_context",
        request_target_base64=base64.b64encode(json.dumps({"path":[description], "selector":SAVE_TARGET,
            "target_steps":0,"checkable_target":False,"context":context}).encode()).decode())
    for prefix in ("target_", "anchor_"):
        receipt.update({prefix+key.replace("-","_"):value for key,value in description.items()})
    control["target"].update(resource_id=description["resource-id"],text="SAVE")
    return events, before, control, [before,source,final], expected


def grade(data, *, model=MODEL, **kwargs):
    events, before, control, rows, _ = data
    return grade_profile_save(events,before,control,rows,original_model=model,baseline_event_index=1,
        receipt_deadline_ns=kwargs.pop("receipt_deadline_ns",300),
        workflow_deadline_ns=kwargs.pop("workflow_deadline_ns",400),save_target=SAVE_TARGET,
        observed_until_ns=kwargs.pop("observed_until_ns",300),option=KA_BAND,**kwargs)


def inventory(model=MODEL, *, named_byte=0x5F):
    rows = read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY))
    entries = []
    for row in rows:
        root = ka_editor(name=row["name"][:-3])
        if row["name"] != GENERATED_KEY:
            for control,bit,inverse in (("cbXBand",0,False),("cbKBand",1,False),
                    ("cbKaBand",2,False),("cbLaser",3,False),("rbMvZero",4,True),
                    ("cbMemoLoud",5,False),("cbXKMuteRear",6,True),("cbKuBand",7,True)):
                find(root,control).set("checked",str(bool(named_byte & (1 << bit)) is not inverse).lower())
            find(root,"rbMvLever").set("checked",str(bool(named_byte & 16)).lower())
        fields = read_profile_editor(snap(root),option=KA_BAND)
        entries.append({"catalog_name":row["name"],"witness":{"fields":fields}})
    return rows, admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=KA_BAND)


class SaveFlow:
    """Real Owner/Save/grade/seal, with synthetic native and replay transport."""
    def __init__(self, directory, *, lost_first=False):
        self.root=Path(directory);self.now=190;self.calls=[];self.phase=0;self.lost_first=lost_first
        self.off=ka_fixture();self.on=ka_fixture(enabled=True,model=self.off[-1],offset=1000,sequence=4,tx=3)
        self.rows,self.sorter=inventory()
        self.runner=SimpleNamespace(directory=self.root,replay=SimpleNamespace(events=deepcopy(self.off[0][:4]),health_problem=lambda:None),
            pump=lambda:None,wait=lambda seconds:None)
        self.driver=SimpleNamespace(directory=self.root/'android',observations=[],actions=[],semantic_click=self.click)
        self.driver.directory.mkdir()
        for data in (self.off,self.on):
            for row in data[3]:
                raw=snap(ka_editor(row['fields']['ka_enabled'])).raw_xml.encode()
                row['ui_xml_path']=row['source_id']+'.xml'
                row['ui_xml_sha256']=hashlib.sha256(raw).hexdigest()
                (self.driver.directory/row['ui_xml_path']).write_bytes(raw)
            data[2]['raw_source']['sha256']=data[3][1]['ui_xml_sha256']
        self.driver.observations.append(self.off[1])
        seed=self.root/'jbv1/fixture-original.json';seed.parent.mkdir()
        seed.write_text(json.dumps(MODEL))
        self.proof={'upstream_anchor_index':1,'sorter_inventory':self.sorter,'fixture_source':{
            'selected_model_path':'jbv1/fixture-original.json','selected_model_sha256':hashlib.sha256(seed.read_bytes()).hexdigest()}}
        self.nav=SimpleNamespace(driver=self.driver,option=KA_BAND,proof=self.proof,save=lambda:None,
            wait=self.wait,reopened=self.reopened,leave_catalog=lambda **kwargs:None,
            catalog=lambda **kwargs:{'fields':{'catalog':self.rows}},inventory=lambda *args,**kwargs:self.sorter)
        self.initial={'model':deepcopy(MODEL),'wire':{'baseline_event_index':1,'transport_generation':1}}
        self.owner=Owner(self.runner,self.nav,self.initial,self.rows,
            {'fields':self.off[1]['fields']},{'identity':{}},option=KA_BAND)

    def click(self,label,selector,**kwargs):
        self.calls.append((label,selector,kwargs))
        if selector.resource_id.endswith('/cbKaBand'):
            self.phase+=1
            data=self.off if self.phase==1 else self.on
            self.now=190 if self.phase==1 else 1190
            if kwargs['expected_checked'] is not (self.phase==1) or kwargs['checkable_target'] is not True:
                raise AssertionError('actual opposite checkbox guard changed')
            self.driver.observations.append(data[3][1])
            return {'host_bounds_ns':[self.now-20,self.now-15]}
        if not selector.resource_id.endswith('/btSave'):raise AssertionError('unexpected input')
        data=self.off if self.phase==1 else self.on
        if kwargs['value'] is not (self.phase==2):raise AssertionError('wrong Save state')
        if kwargs['context'][1].resource_id!=PACKAGE+':id/cbKaBand':raise AssertionError('wrong native target context')
        if self.phase==1:self.runner.replay.events=deepcopy(self.off[0])
        else:self.runner.replay.events.extend(deepcopy(self.on[0][1:]))
        control=deepcopy(data[2]);self.driver.actions.append(control)
        if self.lost_first and self.phase==1:
            control.update(outcome='error',error_code='uncertain_dispatch')
            receipt=control['control_receipt']
            for key in ('accepted','action_attempted','context_validated','context_mode','context_count'):receipt.pop(key,None)
            receipt['response_admitted']=False
            raise Incomplete('actual Save reply lost')
        return control

    def wait(self,expected,label,**kwargs):
        if expected.get('screen')=='profiles_catalog':return {'fields':{'screen':'profiles_catalog'}}
        row=(self.off if self.phase==1 else self.on)[3][1]
        for key,value in expected.items():
            if row['fields'].get(key)!=value:raise AssertionError('staged editor mismatch: '+key)
        return row

    def reopened(self,label,*,deadline_ns,expected_model):
        data=self.off if expected_model['userBytes'][0]==123 else self.on
        self.now=300 if data is self.off else 1300
        final=data[3][-1]
        if final not in self.driver.observations:self.driver.observations.append(final)
        return {'wire':{'model':deepcopy(expected_model),'wire':{'baseline_event_index':5 if data is self.off else 12,
                'transport_generation':1}},
            'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
            'catalog':{'fields':{'screen':'profiles_catalog','catalog':self.rows}}}

    def change(self,initial,logical,enabled,**kwargs):
        with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:self.now):
            return self.owner.change(initial,logical,enabled,**kwargs)

    def seal(self, *, lifecycle_completed=True):
        final={'events':[*self.runner.replay.events,{'state':'stopping','sessionTransportActive':True},{'state':'stopped'}],
            'graceful_stop_confirmed':True,'returncode':0,'lifecycle_completed':lifecycle_completed}
        folder=self.root/'jbv1/replay';folder.mkdir()
        raw=json.dumps(final).encode();(folder/'behavior_replay_result.json').write_bytes(raw)
        self.runner.replay=None
        return self.owner.seal(hashlib.sha256(raw).hexdigest())


class ProfileOptionTests(unittest.TestCase):
    def test_registry_is_immutable_and_excludes_unselected_routes(self):
        self.assertIs(select_option("laser"),LASER)
        self.assertIs(select_option("ka-band"),KA_BAND)
        with self.assertRaises(TypeError): OPTIONS["priority"] = KA_BAND
        with self.assertRaises(FrozenInstanceError): KA_BAND.bit = 3
        for value in ("unselected", "cbKaBand", True, None):
            with self.subTest(value=value), self.assertRaises(ValueError): select_option(value)
        for value in (replace(KA_BAND),replace(KA_BAND,caption=""),replace(KA_BAND,bit=True),LASER.record()):
            with self.subTest(value=value), self.assertRaises(ValueError): require_option(value)
        tampered=KA_BAND.record();tampered["inverse"]=0
        self.assertFalse(record_matches(tampered,KA_BAND))

    def test_exact_bit_encoder_preserves_all_other_bytes_and_inverse_semantics(self):
        source=[127,254,253,252,251,250]
        self.assertEqual(KA_BAND.target(source,False),[123,254,253,252,251,250])
        self.assertEqual(KA_BAND.target(KA_BAND.target(source,False),True),source)
        self.assertEqual(LASER.target(source,False),[119,254,253,252,251,250])
        self.assertEqual(_set_bit(source,1,4,True,inverse=True),[127,238,253,252,251,250])
        self.assertEqual(_set_bit(source,1,4,False,inverse=True),source)
        self.assertEqual(source,[127,254,253,252,251,250])
        for bad in (0,1,None,"false"):
            with self.assertRaises(ValueError): KA_BAND.target(source,bad)
        for source in ([True]*6,[127]*5,[256]*6,tuple([127]*6)):
            with self.assertRaises(ValueError): KA_BAND.target(source,False)

    def test_selected_actual_caption_visibility_and_native_capability_required(self):
        self.assertEqual(read_profile_editor(snap(ka_editor()),option=KA_BAND)["user_bytes"],[127,255,255,255,255,255])
        for attr,value in (("text",""),("text","KA"),("enabled","false"),
                           ("clickable","false"),("actions",""),("checked","unknown")):
            with self.subTest(attr=attr,value=value):
                root=ka_editor();find(root,"cbKaBand").set(attr,value)
                with self.assertRaises(Incomplete):read_profile_editor(snap(root),option=KA_BAND)
        root=ka_editor();root.append(deepcopy(find(root,"cbKaBand")))
        with self.assertRaises(Incomplete):read_profile_editor(snap(root),option=KA_BAND)

    def test_navigation_preserves_default_and_binds_ka_target_in_same_five_node_context(self):
        calls=[]
        driver=SimpleNamespace(semantic_click=lambda *args,**kwargs:calls.append((args,kwargs)))
        nav=ProfileNavigation(driver,option=KA_BAND)
        nav.stage_option(True)
        nav.save(read_profile_editor(snap(ka_editor(False)),option=KA_BAND))
        self.assertEqual(calls[0][0][1].resource_id,PACKAGE+":id/cbKaBand")
        self.assertEqual(calls[0][0][1].text,"Ka")
        self.assertIs(calls[0][1]["expected_checked"],True)
        context=calls[1][1]["context"]
        self.assertEqual([item.resource_id.rsplit("/",1)[1] for item in context],
            ["etName","cbKaBand","rbV4","rbUSA","rbAdvLogic"])
        self.assertIs(context[1].checked,False)
        with self.assertRaises(Incomplete):nav.stage_laser(True)
        ProfileNavigation(driver).stage_laser(True)
        self.assertEqual(calls[-1][0][1].resource_id,PACKAGE+":id/cbLaser")

    def test_ka_off_and_on_have_independent_full_payload_and_native_proofs(self):
        off=ka_fixture()
        self.assertEqual(grade(off)["result"],"PASS")
        self.assertEqual(off[-1]["userBytes"],[123,255,255,255,255,255])
        on=ka_fixture(enabled=True,model=off[-1])
        self.assertEqual(grade(on,model=off[-1])["result"],"PASS")
        self.assertEqual(on[-1],MODEL)
        self.assertEqual(grade(off)["check"],"jbv1_profile_ka_band_save")
        self.assertEqual(profile_checks(LASER), profile_checks())
        self.assertEqual(profile_checks()[1],"jbv1_profile_laser_write")
        self.assertEqual(profile_checks(KA_BAND)[1],"jbv1_profile_ka_band_write")
        self.assertEqual(grade_profile_save(*laser_fixture()[:3],laser_fixture()[3],original_model=MODEL,
            baseline_event_index=1,receipt_deadline_ns=300,workflow_deadline_ns=400,save_target=SAVE_TARGET,
            observed_until_ns=300)["result"],"PASS")

    def test_ka_context_cannot_be_substituted_with_laser_or_other_checked_state(self):
        for suffix,text,checked in (("cbLaser","Laser",False),("cbKaBand","Ka",True),
                                   ("cbKaBand","",False),("cbKaPriority","Ka",False)):
            data=ka_fixture();receipt=data[2]["control_receipt"]
            raw=json.loads(base64.b64decode(receipt["request_target_base64"]))
            raw["context"][1]["selector"].update(resource_id=PACKAGE+":id/"+suffix,text=text,checked=checked)
            receipt["request_target_base64"]=base64.b64encode(json.dumps(raw).encode()).decode()
            self.assertEqual(grade(data)["result"],"INCOMPLETE")
        self.assertFalse(_save_context(ka_fixture()[2],False,True,option=KA_BAND))

    def test_ka_other_bit_mode_sweeps_later_ui_and_unknown_tail_never_pass(self):
        for variation in ("laser","other_byte","mode","sweeps","later_ui","unknown_tail","native_value"):
            with self.subTest(variation=variation):
                data=ka_fixture()
                if variation=="laser": data[0][4]["modelState"]["userBytes"][0]=119
                elif variation=="other_byte":data[0][4]["modelState"]["userBytes"][1]=254
                elif variation=="mode":data[0][4]["modelState"]["mode"]=24
                elif variation=="sweeps":data[0][4]["modelState"]["sweepDefinitions"][0]["upperMHz"]+=1
                elif variation=="later_ui":data[3][-1]["fields"]["profile_mode"]=2
                elif variation=="native_value":data[3][1]["fields"]["ka_enabled"]=True
                else:
                    data[0].append({"state":"notification_accepted","hostMonotonicNs":None})
                    self.assertEqual(grade(data,event_end_index=8)["result"],"INCOMPLETE")
                    continue
                self.assertNotEqual(grade(data)["result"],"PASS")

    def test_unchanged_deadlines_and_missing_or_late_independent_reply_never_pass(self):
        for variation in ("receipt","workflow","reply","late_ui"):
            data=ka_fixture()
            kwargs={}
            if variation=="receipt":
                kwargs["receipt_deadline_ns"]=210
                data[0][4]["hostMonotonicNs"]=211
            elif variation=="workflow":kwargs.update(workflow_deadline_ns=260,receipt_deadline_ns=260,observed_until_ns=260)
            elif variation=="reply":data[0].pop()
            else: data[3][-1]["host_bounds_ns"]=[301,310]
            self.assertNotEqual(grade(data,**kwargs)["result"],"PASS")

    def test_owner_binds_option_and_full_payload_for_live_effect_and_uncertain_save(self):
        with TemporaryDirectory() as directory:
            data=ka_fixture()
            rows,sorter=inventory()
            driver=SimpleNamespace(observations=data[3],actions=[data[2]],directory=Path(directory)/"android")
            driver.directory.mkdir()
            runner=SimpleNamespace(directory=directory,replay=SimpleNamespace(events=data[0],health_problem=lambda:None),pump=lambda:None)
            nav=SimpleNamespace(driver=driver,option=KA_BAND,proof={"upstream_anchor_index":1,"sorter_inventory":sorter},save=lambda:None)
            initial={"model":deepcopy(MODEL),"wire":{"baseline_event_index":1,"transport_generation":1}}
            owner=Owner(runner,nav,initial,rows,{"fields":data[1]["fields"]},{},option=KA_BAND)
            intent={"id":1,"enabled":False,"restoring":False,"option":KA_BAND.record(),
                "before_ui":data[1],"before_model":deepcopy(MODEL),"target_user_bytes":[123,255,255,255,255,255],
                "action":data[2],"pending_ns":190,"receipt_deadline_ns":300,"event_start_index":4}
            owner.data["intents"].append(intent)
            self.assertEqual(owner.current(),data[-1])
            self.assertIsNone(owned_save_source(intent,data[3]))
            receipt=intent["action"]["control_receipt"]
            intent["action"].update(outcome="error",error_code="uncertain_dispatch")
            for key in ("accepted","action_attempted","context_validated","context_mode","context_count"):receipt.pop(key,None)
            receipt["response_admitted"]=False
            self.assertEqual(owner.current(),data[-1])
            for variation in ("descriptor","nonowned_bit","stale_context"):
                changed=deepcopy(intent)
                if variation=="descriptor":changed["option"]=LASER.record()
                elif variation=="nonowned_bit":changed["target_user_bytes"][1]=254
                else:changed["action"]["raw_source"]["sha256"]="0"*64
                owner.data["intents"]=[changed]
                with self.subTest(variation=variation),self.assertRaises(Incomplete):owner.current()
            owner.data["option"]["bit"]=3
            with self.assertRaises(Incomplete):owner.current()

    def test_pairwise_gate_includes_future_ka_target_and_masks_k_only(self):
        rows,current=inventory()
        self.assertEqual(current["target_normalized_key"],[121,255,255,255,255,255])
        self.assertTrue(record_matches(current["option"],KA_BAND))
        for collision in (123,121,127,125):
            with self.subTest(collision=collision),self.assertRaises(Incomplete):inventory(named_byte=collision)
        with self.assertRaises(ValueError):admit_sorter_inventory(rows,current["entries"],MODEL,after_catalog=rows,
            option=replace(KA_BAND))

    def test_unknown_option_refuses_before_android_or_any_input(self):
        runner=SimpleNamespace(args=SimpleNamespace(jbv1_profile_option="unselected"),journal=None)
        with patch("jbv1_profiles.AndroidDevice.select") as select,self.assertRaises(ValueError):run_profiles(runner)
        select.assert_not_called()

    def test_real_owner_two_save_epochs_restore_and_final_raw_reprojection_seal(self):
        with TemporaryDirectory() as directory:
            flow=SaveFlow(directory)
            changed=flow.change(flow.initial,{'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
            flow.change(changed['wire'],changed['editor'],True,restoring=True)
            flow.owner.restore()
            self.assertEqual(flow.owner.current(),MODEL)
            self.assertEqual(flow.owner.data['restoration'],'verified')
            self.assertEqual(len(flow.calls),4)
            self.assertEqual([call[1].resource_id.rsplit('/',1)[1] for call in flow.calls],
                ['cbKaBand','btSave','cbKaBand','btSave'])
            self.assertEqual([intent['target_user_bytes'][0] for intent in flow.owner.data['intents']],[123,127])
            clocks=[(i['closed_ns'],i['receipt_deadline_ns'],i['workflow_deadline_ns']) for i in flow.owner.data['intents']]
            results=flow.seal()
            self.assertEqual([row['result'] for row in results],['PASS','PASS'])
            self.assertEqual(clocks,[(i['closed_ns'],i['receipt_deadline_ns'],i['workflow_deadline_ns']) for i in flow.owner.data['intents']])
            self.assertEqual(flow.owner.data['qualification_evidence'],'verified')

    def test_complete_save_epochs_cannot_qualify_an_incomplete_source_lifecycle(self):
        with TemporaryDirectory() as directory:
            flow = SaveFlow(directory)
            logical = {"witness": flow.off[1], "fields": flow.off[1]["fields"], "association_witness": None}
            changed = flow.change(flow.initial, logical, False)
            flow.change(changed["wire"], changed["editor"], True, restoring=True)
            flow.owner.restore()
            with self.assertRaises(Incomplete):
                flow.seal(lifecycle_completed=False)
            self.assertEqual(flow.owner.data["qualification_evidence"], "unverified")
            self.assertFalse(flow.owner.data["collection_completed"])

    def test_uncertain_applied_ka_save_owns_original_only_compensation_without_promotion(self):
        with TemporaryDirectory() as directory:
            flow=SaveFlow(directory,lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
            self.assertEqual(flow.owner.current()['userBytes'][0],123)
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
            self.assertEqual(flow.owner.current(),MODEL)
            self.assertEqual(flow.owner.data['restoration'],'verified')
            self.assertEqual(len(flow.calls),4)
            self.assertEqual(flow.owner.data['intents'][0]['status'],'not_verified')
            with self.assertRaises(Incomplete):flow.seal()
            self.assertEqual(flow.owner.data['qualification_evidence'],'unverified')
            self.assertEqual(flow.owner.data['intents'][0]['result']['result'],'INCOMPLETE')

    def test_persisted_ka_body_with_unchanged_wire_gets_one_cleanup_only_original_save(self):
        with TemporaryDirectory() as directory:
            flow=SaveFlow(directory,lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
            # Save's app-body effect preceded its asynchronous wire apply.
            flow.runner.replay.events=deepcopy(flow.off[0][:4])
            flow.on=ka_fixture(enabled=True,model=MODEL,offset=1000,sequence=2,tx=3)
            ordinary=flow.reopened
            def reopened(label,**kwargs):
                if label!='profile_preservation_read':return ordinary(label,**kwargs)
                final=flow.off[3][-1]
                flow.driver.observations.append(final)
                return {'wire':deepcopy(flow.initial),
                    'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
                    'catalog':{'fields':{'screen':'profiles_catalog','catalog':flow.rows}}}
            flow.nav.reopened=reopened
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now), \
                    patch.object(flow.owner,'grade',side_effect=AssertionError('cleanup-only Save cannot qualify a changed bit')):
                flow.owner.restore()
            last=flow.owner.data['intents'][-1]
            self.assertTrue(last['body_only_compensation'])
            self.assertEqual(last['status'],'preservation_verified')
            self.assertEqual(last['preservation_result']['result'],'PASS')
            self.assertEqual(last['result']['result'],'INCOMPLETE')
            self.assertEqual(flow.owner.current(),MODEL)
            self.assertEqual(flow.owner.data['restoration'],'verified')
            self.assertEqual(len(flow.calls),4)


if __name__ == "__main__":unittest.main()
