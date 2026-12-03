"""Direct blank native checkboxes reuse the selected checked-context Owner."""
import base64
from copy import deepcopy
import json
import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

from android import AndroidDevice, AndroidError, ActionResult, CONTROL_COMPONENT, parse_ui
from behavior_state import Incomplete
from jbv1 import Jbv1Driver, observation_record
from jbv1_profile_options import (REAR_LASER, FAST_LASER_DETECTION, STARTUP_SEQUENCE, KA_PRIORITY, CHECKED_CONTEXT_OPTIONS,
    LASER, KA_BAND, DRIVESAFE_3D, select_option)
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import _save_context, grade_profile_save
from jbv1_profiles import Navigation, SAVE_TARGET, change_and_restore_option, profile_checks, read_fields
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor
from test_jbv1_ka_priority import CheckedFake, sdk_editor
from test_jbv1_profile_contract import cf_action
from test_jbv1_profile_editor import editor
from test_jbv1_bench import snapshot

ON=(127,255,255,255,255,255)
CASES=((REAR_LASER,(127,251,255,255,255,255)),
       (FAST_LASER_DETECTION,(127,223,255,255,255,255)),
       (STARTUP_SEQUENCE,(127,255,254,255,255,255)))
NONOWNED_OFF={REAR_LASER:(127,251,165,219,203,227),
              FAST_LASER_DETECTION:(127,223,165,219,203,227),
              STARTUP_SEQUENCE:(127,255,164,219,203,227)}


def data(option,off,**kwargs):
    return fixture(option=option,on_bytes=ON,off_bytes=off,**kwargs)


def grade(rows,option,model):
    return grade_profile_save(*rows[:4],original_model=model,baseline_event_index=1,
        receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
        observed_until_ns=1300,option=option)


class DirectBlankCheckboxTests(unittest.TestCase):
    def test_literal_mappings_both_states_nonowned_bytes_and_selected_checks(self):
        self.assertEqual(CHECKED_CONTEXT_OPTIONS,(KA_PRIORITY,REAR_LASER,FAST_LASER_DETECTION,STARTUP_SEQUENCE))
        for option,off in CASES:
            with self.subTest(option=option.key):
                self.assertIs(option.inverse,False);self.assertEqual(option.caption,'')
                self.assertEqual(option.target(list(ON),False),list(off))
                self.assertEqual(option.target(list(off),True),list(ON))
                original=[127,255,165,219,203,227]
                self.assertEqual(option.target(original,False),list(NONOWNED_OFF[option]))
                self.assertEqual(option.target(list(NONOWNED_OFF[option]),True),original)
                self.assertEqual(profile_checks(option)[1],'jbv1_profile_'+option.key.replace('-','_')+'_write')
        self.assertIs(select_option('startup-sequence'),STARTUP_SEQUENCE)
        with self.assertRaises(ValueError):select_option('resting-display')

    def test_full_logical_body_and_native_blank_target_state_are_read_independently(self):
        for option,off in CASES:
            for state,expected in ((False,list(off)),(True,list(ON))):
                fields=read_profile_editor(snap(halo_editor(state,option=option)),option=option)
                self.assertIs(fields[option.field],state);self.assertEqual(fields['user_bytes'],expected)
            for attrs in ({'text':option.label},{'checked':'unknown'},{'class':'android.widget.RadioButton'},
                    {'checkable':'false'},{'visible-to-user':'false'},{'enabled':'false'},{'actions':''}):
                raw=halo_editor(True,option=option);find(raw,option.control).attrib.update(attrs)
                with self.subTest(option=option.key,attrs=attrs),self.assertRaises(Incomplete):
                    read_profile_editor(snap(raw),option=option)
            for kind in ('missing','duplicate'):
                raw=halo_editor(True,option=option);target=find(raw,option.control)
                if kind=='missing':raw.remove(target)
                else:raw.append(deepcopy(target))
                with self.subTest(option=option.key,kind=kind),self.assertRaises(Incomplete):
                    read_profile_editor(snap(raw),option=option)

    def test_five_blank_Save_nodes_and_actual_native_ACK_are_selected_only_for_blank_options(self):
        for option,off in CASES:
            calls=[];nav=ProfileNavigation(SimpleNamespace(semantic_click=lambda *a,**k:calls.append((a,k))),option=option)
            fields=read_profile_editor(snap(halo_editor(False,option=option)),option=option)
            nav.stage_option(True);nav.save(fields)
            target=calls[0][0][1]
            self.assertEqual(target.text,'');self.assertIs(target.checked,True);self.assertIs(target.enabled,True)
            self.assertEqual(target.class_name,'android.widget.CheckBox')
            save=calls[1][1];self.assertEqual(save['context_mode'],'checked_context')
            self.assertEqual(len(save['context']),5);self.assertEqual(save['context'][1].resource_id,PACKAGE+':id/'+option.control)
            baseline={**deepcopy(MODEL),'userBytes':list(ON)}
            rows=data(option,off,enabled=False,model=baseline)
            self.assertEqual(grade(rows,option,baseline)['result'],'PASS')
            back=data(option,off,enabled=True,model=rows[-1],offset=1000,sequence=4,tx=3)
            self.assertEqual(grade(back,option,rows[-1])['result'],'PASS')
            for key,value in (('context_mode','positive_context'),('context_count','6'),
                    ('checked_context_blank_count','0'),('checked_context_cache_clear_count','1'),('display_id','1')):
                bad=data(option,off,enabled=False,model=baseline);bad[2]['control_receipt'][key]=value
                with self.subTest(option=option.key,key=key):self.assertNotEqual(grade(bad,option,baseline)['result'],'PASS')
            bad=data(option,off,enabled=False,model=baseline);receipt=bad[2]['control_receipt']
            payload=json.loads(base64.b64decode(receipt['request_target_base64']))
            payload['context'][1]['selector']['resource_id']=PACKAGE+':id/cbKaPriority'
            receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
            self.assertNotEqual(grade(bad,option,baseline)['result'],'PASS')
        for option,count in ((LASER,5),(KA_BAND,5),(DRIVESAFE_3D,6)):
            calls=[];nav=ProfileNavigation(SimpleNamespace(semantic_click=lambda *a,**k:calls.append(k)),option=option)
            nav.save(read_profile_editor(snap(halo_editor(False,option=option)),option=option))
            self.assertEqual(len(calls[0]['context']),count);self.assertNotIn('context_mode',calls[0])

    def test_same_real_owner_both_original_states_two_saves_cold_return_and_final_seal(self):
        for option,off in CASES:
            for original in (True,False):
                with self.subTest(option=option.key,original=original),TemporaryDirectory()as directory:
                    flow=HaloFlow(directory,original_enabled=original,option=option,on_bytes=ON,off_bytes=off)
                    logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
                    with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                        change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
                    self.assertEqual([i['target_user_bytes']for i in flow.owner.data['intents']],
                        [list(off)if original else list(ON),flow.original['userBytes']])
                    saves=[k for label,_,k in flow.calls if label=='save_generated_profile']
                    self.assertEqual(len(saves),2)
                    self.assertTrue(all(k['context_mode']=='checked_context'and len(k['context'])==5 for k in saves))
                    self.assertEqual(flow.owner.current(),flow.original);self.assertEqual(flow.owner.data['restoration'],'verified')
                    self.assertEqual([i['result']for i in flow.seal()],['PASS','PASS'])

    def test_each_future_target_collision_refuses_both_original_states_and_foreign_wire_byte_fails(self):
        for option,off in CASES:
            for original in (True,False):
                model={**deepcopy(MODEL),'userBytes':list(ON)if original else list(off)}
                rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
                for row in rows:
                    raw=halo_editor(original if row['name']==GENERATED_KEY else not original,name=row['name'][:-3],option=option)
                    entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(raw),option=option)}})
                with self.subTest(option=option.key,original=original),self.assertRaisesRegex(Incomplete,'target would create'):
                    admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=option)
            bad=data(option,off,enabled=False);bad[0][4]['modelState']['userBytes'][4]=253
            self.assertNotEqual(grade(bad,option,MODEL)['result'],'PASS')

    def test_lost_Save_and_owned_body_without_wire_change_restore_only_original_without_promotion(self):
        for option,off in CASES:
            for body_only in (False,True):
                with self.subTest(option=option.key,body_only=body_only),TemporaryDirectory()as directory:
                    flow=HaloFlow(directory,original_enabled=True,lost_first=True,option=option,on_bytes=ON,off_bytes=off)
                    with self.assertRaises(Incomplete):flow.change(flow.initial,
                        {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
                    if body_only:
                        flow.runner.replay.events=deepcopy(flow.off[0][:4])
                        flow.on=data(option,off,enabled=True,model=MODEL,offset=1000,sequence=2,tx=3)
                        for row in flow.on[3]:
                            source=flow.driver.directory/(row['source_id']+'.xml')
                            self.assertEqual(source.read_text(),snap(halo_editor(row['fields'][option.field],option=option)).raw_xml)
                            row.update(ui_xml_path=source.name,ui_xml_sha256=hashlib.sha256(source.read_bytes()).hexdigest())
                        flow.on[2]['raw_source']['sha256']=flow.on[3][1]['ui_xml_sha256']
                        ordinary=flow.reopened
                        def reopened(label,**kwargs):
                            if label!='profile_preservation_read':return ordinary(label,**kwargs)
                            final=flow.off[3][-1];flow.driver.observations.append(final)
                            return {'wire':deepcopy(flow.initial),'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
                                'catalog':{'fields':{'screen':'profiles_catalog','catalog':flow.rows}}}
                        flow.nav.reopened=reopened
                    with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
                    self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)
                    if body_only:
                        last=flow.owner.data['intents'][-1]
                        self.assertTrue(last['body_only_compensation']);self.assertEqual(last['status'],'preservation_verified')
                        self.assertEqual(last['result']['result'],'INCOMPLETE')
                    with self.assertRaises(Incomplete):flow.seal()

    def test_real_driver_adapter_blank_toggle_and_Save_each_have_one_actual_control_and_raw_source(self):
        for option,_ in CASES:
            for checked in (False,True):
                for operation in ('toggle','save'):
                    with self.subTest(option=option.key,checked=checked,operation=operation),TemporaryDirectory()as directory:
                        fake=CheckedFake();fake.xml=sdk_editor(checked,option=option)
                        fake.foregrounds=['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                        fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
                        dev=AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
                        driver=Jbv1Driver(dev,Path(directory)/'android',session_id='selected-profile',package=PACKAGE,
                            read_fields=lambda s:read_profile_editor(s,option=option))
                        nav=ProfileNavigation(driver,option=option)
                        if operation=='toggle':
                            record=nav.stage_option(checked)
                            self.assertEqual(record['control_receipt']['target_role'],'checkable')
                            self.assertIs(record['control_receipt']['expected_checked'],checked)
                        else:
                            fields=read_profile_editor(SimpleNamespace(raw_xml=fake.xml,foreground_activity=PACKAGE+'/.V1SettingsActivity'),option=option)
                            record=nav.save(fields);self.assertTrue(_save_context(record,checked,3,option=option))
                            payload=json.loads(base64.b64decode(record['control_receipt']['request_target_base64']))
                            self.assertEqual(len(payload),14);self.assertEqual(payload['context_mode'],'checked_context')
                        controls=[r[0]for r in fake.calls if r[0][-1:]==[CONTROL_COMPONENT]]
                        self.assertEqual(len(controls),1);self.assertEqual(len(driver.actions),1)
                        self.assertTrue(record['control_receipt']['accepted']);self.assertIn('raw_control_response',record)
                        self.assertEqual((driver.directory/record['raw_source']['path']).read_text(),fake.xml)

    def test_actual_sdk_admits_visible_24px_Startup_and_refuses_hidden_positive_anchor_before_dispatch(self):
        option=STARTUP_SEQUENCE
        for checked in (False,True):
            for operation,hidden in (('toggle',None),('save',None),('save','anchor'),('toggle','target'),('save','target')):
                with self.subTest(checked=checked,operation=operation,hidden=hidden),TemporaryDirectory()as directory:
                    raw=ET.fromstring(sdk_editor(checked,option=option))
                    raw.find('node').set('bounds','[0,0][800,1340]')
                    find(raw,option.control).set('bounds','[479,1316][795,1340]')
                    visible_xml=ET.tostring(raw,encoding='unicode')
                    if hidden:find(raw,'rbUSA'if hidden=='anchor'else option.control).set('visible-to-user','false')
                    fake=CheckedFake();fake.xml=ET.tostring(raw,encoding='unicode')
                    fake.foregrounds=['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                    fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
                    dev=AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
                    driver=Jbv1Driver(dev,Path(directory)/'android',session_id='selected-profile',package=PACKAGE,
                        read_fields=lambda s:read_profile_editor(s,option=option))
                    nav=ProfileNavigation(driver,option=option)
                    fields=read_profile_editor(SimpleNamespace(raw_xml=visible_xml,
                        foreground_activity=PACKAGE+'/.V1SettingsActivity'),option=option)
                    if hidden:
                        with self.assertRaises(AndroidError):
                            nav.stage_option(checked)if operation=='toggle'else nav.save(fields)
                        self.assertFalse(any(call[0][-1:]==[CONTROL_COMPONENT]for call in fake.calls))
                        self.assertEqual(driver.actions,[])
                        continue
                    record=nav.stage_option(checked)if operation=='toggle'else nav.save(fields)
                    controls=[call[0]for call in fake.calls if call[0][-1:]==[CONTROL_COMPONENT]]
                    self.assertEqual(len(controls),1)
                    payload=json.loads(base64.b64decode(record['control_receipt']['request_target_base64']))
                    if operation=='toggle':
                        self.assertEqual(payload['path'][-1]['bounds'],'[479,1316][795,1340]')
                        self.assertIs(record['control_receipt']['expected_checked'],checked)
                    else:
                        self.assertEqual(payload['context_root']['bounds'],'[0,0][800,1340]')
                        self.assertEqual(payload['context'][1]['description']['bounds'],'[479,1316][795,1340]')
                        self.assertTrue(_save_context(record,checked,3,option=option))
                    self.assertEqual((driver.directory/record['raw_source']['path']).read_text(),fake.xml)

    def test_association_projection_is_logical_only_for_actual_generated_Current_CF_panel(self):
        option=STARTUP_SEQUENCE
        raw=editor('Current');find(raw,'cbCustomFrequencies').set('checked','true')
        find(raw,option.control).set('visible-to-user','false')
        with self.assertRaises(Incomplete):read_profile_editor(snap(raw),option=option)
        fields=read_profile_editor(snap(raw),option=option,association_peek=True)
        self.assertIs(fields[option.field],True);self.assertIs(fields['visible_controls'][option.control],False)
        for kind in ('CF_off','other_association','other_name','missing','duplicate','wrong_class','unknown_checked'):
            bad=deepcopy(raw);target=find(bad,option.control)
            if kind=='CF_off':find(bad,'cbCustomFrequencies').set('checked','false')
            elif kind=='other_association':find(bad,'spSweepSet')[0].set('text','Other')
            elif kind=='other_name':find(bad,'etName').set('text','Other')
            elif kind=='missing':bad.remove(target)
            elif kind=='duplicate':bad.append(deepcopy(target))
            elif kind=='wrong_class':target.set('class','android.widget.RadioButton')
            else:target.set('checked','unknown')
            with self.subTest(kind=kind),self.assertRaises(Incomplete):
                read_profile_editor(snap(bad),option=option,association_peek=True)

    def test_actual_association_and_final_Owner_raw_grade_join_only_owned_hidden_peek_sources(self):
        option=STARTUP_SEQUENCE
        with TemporaryDirectory()as directory:
            flow=HaloFlow(directory,original_enabled=True,option=option,on_bytes=ON,off_bytes=CASES[-1][1])
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                change_and_restore_option(flow.owner,flow.initial,
                    {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None})
                flow.owner.restore()
            identity=flow.off[1]
            class Device:
                opened=False
                missing=False
                now=1_000_000
                observation_backend='observer'
                def snapshot(self,*,deadline_ns=None):
                    self.now+=100
                    raw=halo_editor(True,option=option)
                    find(raw,'cbCustomFrequencies').set('checked',str(self.opened).lower())
                    find(raw,'cbCustomFrequencies').set('bounds','[10,20][110,80]')
                    if self.opened and self.missing:raw.remove(find(raw,option.control))
                    elif self.opened:find(raw,option.control).set('visible-to-user','false')
                    else:raw.remove(find(raw,'spSweepSet'))
                    ui=snapshot(self.now,self.now+10,boot=identity['boot_id'],xml=snap(raw).raw_xml)
                    ui.foreground_activity=PACKAGE+'/.V1SettingsActivity';ui.nodes=parse_ui(ui.raw_xml)
                    ui.observer_apk_sha256=identity['observer_apk_sha256']
                    ui.observation_backend='observer'
                    return ui
                def semantic_click(self,selector,**kwargs):
                    if selector.resource_id!=PACKAGE+':id/cbCustomFrequencies' or kwargs['expected_checked']is not self.opened:
                        raise AssertionError('unowned association input')
                    ui=self.snapshot();when=ui.host_end_ns+10
                    source=observation_record(ui,session_id=identity['session_id'],source_id='source',
                        fields=read_fields(ui,option=option,association_peek=True))
                    receipt=cf_action(source,not self.opened,when)['control_receipt']
                    target=next(node for node in ui.nodes if node.resource_id==selector.resource_id)
                    self.opened=not self.opened
                    return ActionResult(when,when+10,ui,target,input_method='semantic_click',control_receipt=receipt)
            driver=Jbv1Driver(Device(),Path(directory)/'peek',session_id=identity['session_id'],package=PACKAGE,
                read_fields=lambda ui:read_fields(ui,option=option))
            original_reader=driver.read_fields
            nav=Navigation(flow.runner,driver,{},Path(directory)/'peek-proof.json',option=option)
            before=driver.observe('before_peek')
            logical=nav.association(before,deadline_ns=10**18)
            self.assertIs(driver.read_fields,original_reader);self.assertFalse(driver.device.opened)
            self.assertEqual([a['value']for a in driver.actions],[True,False])
            self.assertEqual(logical['fields']['user_bytes'],list(ON))
            for row in driver.observations:
                source=driver.directory/row['ui_xml_path'];(flow.driver.directory/source.name).write_bytes(source.read_bytes())
            flow.driver.observations.extend(deepcopy(driver.observations))
            flow.owner.data['restoration_readback']['editor']=logical
            self.assertEqual([x['result']for x in flow.seal()],['PASS','PASS'])
            hidden=next(row for row in flow.driver.observations if row.get('label')=='profile_association_visible')
            hidden['label']='unowned_hidden_editor'
            with self.assertRaises(Incomplete):
                flow.owner.seal(flow.owner.data['final_source']['sha256'])
            driver.device.missing=True
            with self.assertRaises(Incomplete):
                nav.association(driver.observe('before_failed_peek'),deadline_ns=10**18)
            self.assertIs(driver.read_fields,original_reader)
            self.assertEqual(len(driver.actions),3)
            self.assertIs(driver.observation_errors[-1]['ui_admitted'],False)


if __name__=='__main__':unittest.main()
