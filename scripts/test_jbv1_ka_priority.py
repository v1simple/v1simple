"""Blank Ka Priority uses the selected checked-context Save, then original return."""
import base64
from copy import deepcopy
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

from android import AndroidDevice, CONTROL_COMPONENT
from behavior_state import Incomplete
from jbv1 import Jbv1Driver
from jbv1_profile_options import KA_PRIORITY, KA_BAND, LASER, DRIVESAFE_3D, ProfileOption, require_option
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import _save_context, grade_profile_save
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_bench_android import FakeAdb
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor

ON=(127,239,255,255,255,255)


def grade(data,model=MODEL):
    return grade_profile_save(*data[:4],original_model=model,baseline_event_index=1,
        receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
        observed_until_ns=1300,option=KA_PRIORITY)


def context_mutation(data, change):
    receipt=data[2]['control_receipt']
    payload=json.loads(base64.b64decode(receipt['request_target_base64']))
    change(payload,receipt)
    receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()


class CheckedFake(FakeAdb):
    def __call__(self,command,**kwargs):
        if command[-1:]==[CONTROL_COMPONENT]:
            payload=json.loads(base64.b64decode(command[command.index('target_base64')+1]))
            if payload.get('context_mode')=='checked_context':
                for key,value in {'context_mode':'checked_context','checked_context_blank_count':'1',
                        'checked_context_cache_clear_count':'2'}.items():
                    self.control_overrides.setdefault(key,value)
        return super().__call__(command,**kwargs)


def sdk_editor(value=False, *, option=KA_PRIORITY):
    tree=halo_editor(value,option=option)
    frame=ET.Element('node',{'package':PACKAGE,'resource-id':'','class':'android.widget.FrameLayout',
        'text':'','content-desc':'','bounds':'[0,0][800,1400]','enabled':'true','visible-to-user':'true',
        'clickable':'false','checkable':'false','checked':'false','password':'false'})
    for node in list(tree):frame.append(node);tree.remove(node)
    tree.append(frame)
    for suffix,text in (('rbV4','Gen2 (v4.1)'),('rbUSA','USA'),('rbAdvLogic','Adv Logic')):
        find(tree,suffix).set('text',text)
    return ET.tostring(tree,encoding='unicode')


class KaPriorityTests(unittest.TestCase):
    def test_inverse_literal_both_originals_nonowned_bits_and_identity_selection(self):
        self.assertEqual(KA_PRIORITY.caption,'');self.assertEqual(KA_PRIORITY.label,'Ka Priority')
        self.assertEqual(KA_PRIORITY.target(MODEL['userBytes'],True),list(ON))
        self.assertEqual(KA_PRIORITY.target(list(ON),False),MODEL['userBytes'])
        baseline=[127,255,165,219,203,227]
        self.assertEqual(KA_PRIORITY.target(baseline,True),[127,239,165,219,203,227])
        self.assertEqual(KA_PRIORITY.target([127,239,165,219,203,227],False),baseline)
        self.assertEqual(profile_checks(KA_PRIORITY)[1],'jbv1_profile_ka_priority_write')
        self.assertEqual(profile_checks(LASER)[1],'jbv1_profile_laser_write')
        self.assertEqual(profile_checks(KA_BAND)[1],'jbv1_profile_ka_band_write')
        with self.assertRaises(ValueError):require_option(ProfileOption(**KA_PRIORITY.record()))

    def test_blank_actual_checkbox_projection_requires_typed_visible_enabled_direct_target(self):
        for value,target in ((False,MODEL['userBytes']),(True,list(ON))):
            fields=read_profile_editor(snap(halo_editor(value,option=KA_PRIORITY)),option=KA_PRIORITY)
            self.assertIs(fields[KA_PRIORITY.field],value);self.assertEqual(fields['user_bytes'],target)
        for attrs in ({'text':'Ka Priority'},{'text':' '},{'checked':'0'},{'checked':'unknown'},
                      {'class':'android.widget.RadioButton'},{'class':'android.widget.Switch'},
                      {'checkable':'false'},{'visible-to-user':'false'},{'enabled':'false'},
                      {'clickable':'false'},{'actions':''}):
            raw=halo_editor(option=KA_PRIORITY);find(raw,KA_PRIORITY.control).attrib.update(attrs)
            with self.subTest(attrs=attrs),self.assertRaises(Incomplete):read_profile_editor(snap(raw),option=KA_PRIORITY)
        for kind in ('missing','duplicate'):
            raw=halo_editor(option=KA_PRIORITY);node=find(raw,KA_PRIORITY.control)
            if kind=='missing':raw.remove(node)
            else:raw.append(deepcopy(node))
            with self.subTest(kind=kind),self.assertRaises(Incomplete):read_profile_editor(snap(raw),option=KA_PRIORITY)

    def test_selected_navigation_has_exact_blank_checked_target_and_five_node_mode_only_here(self):
        for option,count in ((KA_PRIORITY,5),(KA_BAND,5),(LASER,5),(DRIVESAFE_3D,6)):
            calls=[];nav=ProfileNavigation(SimpleNamespace(semantic_click=lambda *a,**k:calls.append((a,k))),option=option)
            fields=read_profile_editor(snap(halo_editor(False,option=option)),option=option)
            nav.stage_option(False);nav.save(fields)
            args,kwargs=calls[0]
            self.assertIs(kwargs['expected_checked'],False);self.assertIs(kwargs['checkable_target'],True)
            self.assertEqual(len(calls[1][1]['context']),count)
            if option is KA_PRIORITY:
                target=args[1];self.assertEqual(target.text,'');self.assertEqual(target.class_name,'android.widget.CheckBox')
                self.assertIs(target.checked,False);self.assertIs(target.enabled,True)
                self.assertEqual(calls[1][1]['context_mode'],'checked_context')
                blank=calls[1][1]['context'][1]
                self.assertEqual(blank.text,'');self.assertIs(blank.checked,False);self.assertIs(blank.enabled,True)
                self.assertEqual(blank.class_name,'android.widget.CheckBox')
            else:self.assertNotIn('context_mode',calls[1][1])

    def test_native_blank_mode_request_and_ACK_join_both_save_directions(self):
        data=fixture(option=KA_PRIORITY,on_bytes=ON)
        self.assertEqual(grade(data)['result'],'PASS')
        back=fixture(enabled=False,model=data[-1],offset=1000,sequence=4,tx=3,option=KA_PRIORITY,on_bytes=ON)
        self.assertEqual(grade(back,data[-1])['result'],'PASS')
        for key,value in (('context_mode','positive_context'),('context_count','6'),('context_count',5),('context_validated','false'),
                ('checked_context_blank_count','0'),('checked_context_blank_count',1),
                ('checked_context_cache_clear_count','1'),('checked_context_cache_clear_count',2),
                ('display_id','1'),('display_id',0),('context_root_bounds','[0,0][1,1]')):
            bad=fixture(option=KA_PRIORITY,on_bytes=ON);bad[2]['control_receipt'][key]=value
            with self.subTest(key=key,value=value):self.assertNotEqual(grade(bad)['result'],'PASS')
        for key in ('context_mode','context_count','context_validated','checked_context_blank_count',
                    'checked_context_cache_clear_count','context_root_bounds','display_id'):
            bad=fixture(option=KA_PRIORITY,on_bytes=ON);del bad[2]['control_receipt'][key]
            with self.subTest(missing=key):self.assertNotEqual(grade(bad)['result'],'PASS')

    def test_request_cannot_rename_blank_context_drop_state_use_wrong_root_or_cross_option_mode(self):
        changes=(lambda p,r:p.pop('context_mode'),lambda p,r:p.update(context_mode='positive_context'),
            lambda p,r:p.pop('context_root'),lambda p,r:p['context_root'].update(package='foreign.app'),
            lambda p,r:p['context'].pop(),lambda p,r:p['context'].append(deepcopy(p['context'][0])),
            lambda p,r:p['context'][1]['selector'].update(text='Ka Priority'),
            lambda p,r:p['context'][1]['selector'].update(checked=False),
            lambda p,r:p['context'][1]['selector'].update(class_name='android.widget.RadioButton'),
            lambda p,r:p['context'][1]['selector'].update(enabled=False),
            lambda p,r:p['context'][1].update(checkable=False),lambda p,r:p['context'][1].update(checked=False),
            lambda p,r:p['context'][1]['description'].update(text='Ka Priority'),
            lambda p,r:p['context'][1]['description'].update(package='foreign.app'),
            lambda p,r:p['context'][1]['description'].update({'resource-id':PACKAGE+':id/cbRearLaser'}))
        for change in changes:
            bad=fixture(option=KA_PRIORITY,on_bytes=ON);context_mutation(bad,change)
            with self.subTest(change=changes.index(change)):self.assertNotEqual(grade(bad)['result'],'PASS')
        for malformed in ([], None, True, 4, 'context'):
            bad=fixture(option=KA_PRIORITY,on_bytes=ON)
            bad[2]['control_receipt']['request_target_base64']=base64.b64encode(json.dumps(malformed).encode()).decode()
            with self.subTest(payload_type=type(malformed).__name__):
                self.assertFalse(_save_context(bad[2],True,3,option=KA_PRIORITY))
        for field in ('selector','description'):
            bad=fixture(option=KA_PRIORITY,on_bytes=ON)
            context_mutation(bad,lambda p,r:p['context'][1].update({field:None}))
            with self.subTest(context_field=field):self.assertFalse(_save_context(bad[2],True,3,option=KA_PRIORITY))
        ordinary=fixture()
        context_mutation(ordinary,lambda p,r:p.update(context_mode='checked_context'))
        from jbv1_profile_options import REDFLEX_HALO
        self.assertFalse(_save_context(ordinary[2],True,3,option=REDFLEX_HALO,require_native_admission=False))

    def test_real_owner_both_originals_two_saves_cold_reprojection_and_full_final_seal(self):
        for original in (False,True):
            with self.subTest(original=original),TemporaryDirectory()as directory:
                flow=HaloFlow(directory,original_enabled=original,option=KA_PRIORITY,on_bytes=ON)
                logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
                with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                    change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
                self.assertEqual([r['target_user_bytes']for r in flow.owner.data['intents']],
                    [MODEL['userBytes']if original else list(ON),flow.original['userBytes']])
                saves=[k for label,_,k in flow.calls if label=='save_generated_profile']
                self.assertEqual(len(saves),2)
                self.assertTrue(all(k['context_mode']=='checked_context' and len(k['context'])==5 for k in saves))
                self.assertEqual(flow.owner.current(),flow.original);self.assertEqual(flow.owner.data['restoration'],'verified')
                self.assertEqual([r['result']for r in flow.seal()],['PASS','PASS'])

    def test_foreign_byte_missing_wire_reply_and_original_ui_contradiction_never_qualify(self):
        for kind in ('foreign','missing_reply'):
            data=fixture(option=KA_PRIORITY,on_bytes=ON)
            if kind=='foreign':data[0][4]['modelState']['userBytes'][4]=253
            else:data[0].pop()
            with self.subTest(kind=kind):self.assertNotEqual(grade(data)['result'],'PASS')
        owner=SimpleNamespace(option=KA_PRIORITY,change=lambda *a,**k:self.fail('unadmitted input'))
        for state in (None,0,True,'false'):
            with self.subTest(state=state),self.assertRaises(Incomplete):
                change_and_restore_option(owner,{'model':deepcopy(MODEL)},{'fields':{KA_PRIORITY.field:state}})

    def test_future_named_target_tie_is_refused_before_input_for_both_original_states(self):
        for original in (False,True):
            rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
            model={**deepcopy(MODEL),'userBytes':list(ON)if original else MODEL['userBytes']}
            for row in rows:
                raw=halo_editor(original if row['name']==GENERATED_KEY else not original,name=row['name'][:-3],option=KA_PRIORITY)
                entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(raw),option=KA_PRIORITY)}})
            with self.subTest(original=original),self.assertRaisesRegex(Incomplete,'target would create'):
                admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=KA_PRIORITY)

    def test_lost_applied_save_restores_only_original_and_cannot_promote_qualification(self):
        with TemporaryDirectory()as directory:
            flow=HaloFlow(directory,lost_first=True,option=KA_PRIORITY,on_bytes=ON)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
            self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)
            self.assertEqual(flow.owner.data['intents'][0]['status'],'not_verified')
            with self.assertRaises(Incomplete):flow.seal()

    def test_owned_body_without_wire_change_gets_only_original_nonqualifying_Save(self):
        with TemporaryDirectory()as directory:
            flow=HaloFlow(directory,lost_first=True,option=KA_PRIORITY,on_bytes=ON)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            flow.runner.replay.events=deepcopy(flow.off[0][:4])
            flow.on=fixture(enabled=False,model=MODEL,offset=1000,sequence=2,tx=3,option=KA_PRIORITY,on_bytes=ON)
            ordinary=flow.reopened
            def reopened(label,**kwargs):
                if label!='profile_preservation_read':return ordinary(label,**kwargs)
                final=flow.off[3][-1];flow.driver.observations.append(final)
                return {'wire':deepcopy(flow.initial),'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
                    'catalog':{'fields':{'screen':'profiles_catalog','catalog':flow.rows}}}
            flow.nav.reopened=reopened
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now),\
                    patch.object(flow.owner,'grade',side_effect=AssertionError('preservation is not qualification')):
                flow.owner.restore()
            last=flow.owner.data['intents'][-1]
            self.assertTrue(last['body_only_compensation']);self.assertEqual(last['status'],'preservation_verified')
            self.assertEqual(last['result']['result'],'INCOMPLETE');self.assertEqual(flow.owner.current(),MODEL)
            self.assertEqual(len(flow.calls),4)

    def test_actual_driver_and_sdk_api_receive_native_blank_tuple_with_one_controller_and_raw_join(self):
        for checked in (False,True):
            with self.subTest(checked=checked),TemporaryDirectory()as directory:
                fake=CheckedFake();fake.xml=sdk_editor(checked)
                fake.foregrounds=['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
                dev=AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
                driver=Jbv1Driver(dev,Path(directory)/'android',session_id='selected-profile',package=PACKAGE,
                    read_fields=lambda s:read_profile_editor(s,option=KA_PRIORITY))
                fields=read_profile_editor(SimpleNamespace(raw_xml=fake.xml,foreground_activity=PACKAGE+'/.V1SettingsActivity'),option=KA_PRIORITY)
                record=ProfileNavigation(driver,option=KA_PRIORITY).save(fields)
                controls=[r[0]for r in fake.calls if r[0][-1:]==[CONTROL_COMPONENT]]
                self.assertEqual(len(controls),1);self.assertEqual(len(driver.actions),1)
                self.assertTrue(record['control_receipt']['accepted']);self.assertIn('raw_control_response',record)
                self.assertTrue(_save_context(record,checked,3,option=KA_PRIORITY))
                payload=json.loads(base64.b64decode(record['control_receipt']['request_target_base64']))
                self.assertEqual(len(payload),14);self.assertEqual(payload['context_mode'],'checked_context')
                blank=payload['context'][1];self.assertEqual(blank['selector']['text'],'')
                self.assertIs(blank['checked'],checked);self.assertTrue(blank['checkable'])
                self.assertEqual(sum(not row['selector']['text']for row in payload['context']),1)
                self.assertEqual(len(driver.observations),1)
                source=Path(driver.directory)/record['raw_source']['path']
                self.assertEqual(source.read_text(),fake.xml)


if __name__=='__main__':unittest.main()
