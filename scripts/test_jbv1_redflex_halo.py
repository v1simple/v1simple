"""Inverse Redflex Halo through the existing fresh Save/read/restore owner."""
import base64
from copy import deepcopy
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from behavior_state import Incomplete
from jbv1_profile_options import LASER, KA_BAND, CHECKED_CONTEXT_OPTIONS, REDFLEX_HALO, IMF_OFF_OPTIONS
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profiles import Owner, SAVE_TARGET, change_and_restore_option, profile_checks
from jbv1_profile_contract import grade_profile_save
from test_jbv1_profile_editor import catalog, editor, find, snap
from test_jbv1_profile_options import SaveFlow
from test_jbv1_programming_contract import MODEL, action, observation, queued_reply, accepted_reply
from test_jbv1_controls import command


def halo_editor(enabled=False, *, name='Unknown', option=REDFLEX_HALO):
    root = editor('Current'); find(root,'etName').set('text',name)
    find(root,option.control).set('text',option.caption)
    find(root,option.control).set('checked',str(enabled).lower())
    if option in IMF_OFF_OPTIONS:
        find(root,'cbIntersectionMgmtFilter').set('text','Intersection Mgmt Filter')
    return root


def fixture(*, enabled=True, model=MODEL, offset=0, sequence=1, tx=1,
            option=REDFLEX_HALO, on_bytes=(127,255,255,239,255,255), off_bytes=(127,255,255,255,255,255)):
    # Expected bytes are independent per-case literals, never the registry encoder.
    target = list(on_bytes) if enabled else list(off_bytes)
    result = {**deepcopy(model),'userBytes':target}
    baseline = queued_reply(model['userBytes'],offset+120,tx)
    returned = queued_reply(target,offset+245,tx+1)
    events = [{'state':'session_transport','active':True},command(0x11,(),model,offset+100,sequence),
        baseline,accepted_reply(baseline,offset+130),command(0x13,target,result,offset+205,sequence+1),
        command(0x11,(),result,offset+240,sequence+2),returned,accepted_reply(returned,offset+250)]
    def native(label,when,value):
        row=observation(label+'-'+str(offset),offset+when,screen='programming')
        row['foreground_activity']=PACKAGE+'/.V1SettingsActivity'
        row['fields']=read_profile_editor(snap(halo_editor(value,option=option)),option=option)
        return row
    before=native('before',160,not enabled);source=native('source',180,enabled);final=native('final',280,enabled)
    control=action(source,enabled);control['host_bounds_ns']=[offset+200,offset+210]
    description={'package':PACKAGE,'resource-id':PACKAGE+':id/btSave','text':'SAVE','content-desc':'',
        'class':'android.widget.Button','bounds':'[10,20][110,80]'}
    context=[{'selector':{'package':PACKAGE,'resource_id':PACKAGE+':id/'+suffix,'text':text,'visible':True,
        **({'checked':value} if value is not None else {})}} for suffix,text,value in
        (('etName','Unknown',None),(option.control,option.caption,enabled),('rbV4','Gen2 (v4.1)',True),
         ('rbUSA','USA',True),('rbAdvLogic','Adv Logic',True))]
    if option in IMF_OFF_OPTIONS:
        context.append({'selector':{'package':PACKAGE,'resource_id':PACKAGE+':id/cbIntersectionMgmtFilter',
            'text':'Intersection Mgmt Filter','checked':False,'visible':True}})
    extra = {}
    if option in CHECKED_CONTEXT_OPTIONS:
        blank = context[1]
        blank['selector'].update(class_name='android.widget.CheckBox', enabled=True)
        blank.update(description={'package':PACKAGE,'resource-id':PACKAGE+':id/'+option.control,'text':'',
            'content-desc':'','class':'android.widget.CheckBox','bounds':'[0,0][20,20]'},checkable=True,checked=enabled)
        extra={'context_mode':'checked_context','context_root':{'package':PACKAGE,'class':'android.widget.FrameLayout',
            'resource-id':'','text':'','content-desc':'','bounds':'[0,0][800,1340]'}}
    receipt=control['control_receipt'];receipt.update(context_validated='true',context_count=str(len(context)),context_mode='positive_context',
        request_target_base64=base64.b64encode(json.dumps({'path':[description],'selector':SAVE_TARGET,
            'target_steps':0,'checkable_target':False,'context':context,**extra}).encode()).decode())
    if option in CHECKED_CONTEXT_OPTIONS:
        receipt.update(context_mode='checked_context',checked_context_blank_count='1',
            checked_context_cache_clear_count='2',display_id='0',context_root_bounds=extra['context_root']['bounds'])
    for prefix in ('target_','anchor_'):receipt.update({prefix+k.replace('-','_'):v for k,v in description.items()})
    control['target'].update(resource_id=PACKAGE+':id/btSave',text='SAVE')
    return events,before,control,[before,source,final],result


def inventory(named_halo=False, *, original_enabled=False, model=MODEL, option=REDFLEX_HALO):
    rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
    for row in rows:
        root=halo_editor(named_halo if row['name']!=GENERATED_KEY else original_enabled,name=row['name'][:-3],option=option)
        if row['name']!=GENERATED_KEY and not named_halo:find(root,'cbMemoLoud').set('checked','false')
        entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(root),option=option)}})
    return rows,admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=option)


class HaloFlow(SaveFlow):
    def __init__(self,directory,*,lost_first=False,original_enabled=False,
                 option=REDFLEX_HALO,on_bytes=(127,255,255,239,255,255), off_bytes=(127,255,255,255,255,255)):
        self.root=Path(directory);self.now=190;self.calls=[];self.phase=0;self.lost_first=lost_first
        self.option=option
        self.original=deepcopy(MODEL);self.original['userBytes']=list(on_bytes) if original_enabled else list(off_bytes)
        self.off=fixture(enabled=not original_enabled,model=self.original,option=option,on_bytes=on_bytes,off_bytes=off_bytes)
        self.on=fixture(enabled=original_enabled,model=self.off[-1],offset=1000,sequence=4,tx=3,option=option,on_bytes=on_bytes,off_bytes=off_bytes)
        self.rows,self.sorter=inventory(original_enabled=original_enabled,model=self.original,option=option)
        self.runner=SimpleNamespace(directory=self.root,replay=SimpleNamespace(events=deepcopy(self.off[0][:4]),health_problem=lambda:None),
            pump=lambda:None,wait=lambda seconds:None)
        self.driver=SimpleNamespace(directory=self.root/'android',observations=[],actions=[],semantic_click=self.click)
        self.driver.directory.mkdir()
        for data in (self.off,self.on):
            for row in data[3]:
                raw=snap(halo_editor(row['fields'][option.field],option=option)).raw_xml.encode()
                row.update(ui_xml_path=row['source_id']+'.xml',ui_xml_sha256=hashlib.sha256(raw).hexdigest())
                (self.driver.directory/row['ui_xml_path']).write_bytes(raw)
            data[2]['raw_source']['sha256']=data[3][1]['ui_xml_sha256']
        self.driver.observations.append(self.off[1])
        seed=self.root/'jbv1/fixture-original.json';seed.parent.mkdir();seed.write_text(json.dumps(self.original))
        self.proof={'upstream_anchor_index':1,'sorter_inventory':self.sorter,'fixture_source':{
            'selected_model_path':'jbv1/fixture-original.json','selected_model_sha256':hashlib.sha256(seed.read_bytes()).hexdigest()}}
        self.nav=SimpleNamespace(driver=self.driver,option=option,proof=self.proof,save=lambda:None,
            wait=self.wait,reopened=self.reopened,leave_catalog=lambda **kwargs:None,
            catalog=lambda **kwargs:{'fields':{'catalog':self.rows}},inventory=lambda *args,**kwargs:self.sorter)
        self.initial={'model':deepcopy(self.original),'wire':{'baseline_event_index':1,'transport_generation':1}}
        self.owner=Owner(self.runner,self.nav,self.initial,self.rows,{'fields':self.off[1]['fields']},{'identity':{}},option=option)

    def click(self,label,selector,**kwargs):
        self.calls.append((label,selector,kwargs))
        if selector.resource_id.endswith('/'+self.option.control):
            self.phase+=1;data=self.off if self.phase==1 else self.on;self.now=190 if self.phase==1 else 1190
            if kwargs['expected_checked'] is not data[1]['fields'][self.option.field] or kwargs['checkable_target'] is not True:
                raise AssertionError('actual original inverse checkbox guard changed')
            self.driver.observations.append(data[3][1]);return {'host_bounds_ns':[self.now-20,self.now-15]}
        if not selector.resource_id.endswith('/btSave'):raise AssertionError('unselected input')
        data=self.off if self.phase==1 else self.on
        if kwargs['value'] is not data[3][1]['fields'][self.option.field] or kwargs['context'][1].resource_id!=PACKAGE+':id/'+self.option.control:
            raise AssertionError('wrong Halo Save value/context')
        if self.phase==1:self.runner.replay.events=deepcopy(self.off[0])
        else:self.runner.replay.events.extend(deepcopy(self.on[0][1:]))
        control=deepcopy(data[2]);self.driver.actions.append(control)
        if self.lost_first and self.phase==1:
            control.update(outcome='error',error_code='uncertain_dispatch')
            for key in ('accepted','action_attempted','context_validated','context_mode','context_count'):control['control_receipt'].pop(key,None)
            control['control_receipt']['response_admitted']=False
            raise Incomplete('applied Halo Save reply lost')
        return control

    def reopened(self,label,*,deadline_ns,expected_model):
        data=self.off if expected_model['userBytes']==self.off[-1]['userBytes'] else self.on
        self.now=300 if data is self.off else 1300
        final=data[3][-1]
        if final not in self.driver.observations:self.driver.observations.append(final)
        return {'wire':{'model':deepcopy(expected_model),'wire':{'baseline_event_index':5 if data is self.off else 12,'transport_generation':1}},
            'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
            'catalog':{'fields':{'screen':'profiles_catalog','catalog':self.rows}}}


class RedflexHaloTests(unittest.TestCase):
    def grade(self,data,model=MODEL):
        return grade_profile_save(data[0],data[1],data[2],data[3],original_model=model,baseline_event_index=1,
            receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
            observed_until_ns=1300,option=REDFLEX_HALO)

    def test_inverse_literal_targets_and_old_check_names_remain_exact(self):
        self.assertEqual(REDFLEX_HALO.target(MODEL['userBytes'],True),[127,255,255,239,255,255])
        self.assertEqual(REDFLEX_HALO.target([127,255,255,239,255,255],False),MODEL['userBytes'])
        self.assertEqual(profile_checks(REDFLEX_HALO)[1],'jbv1_profile_redflex_halo_write')
        self.assertEqual(profile_checks(LASER)[1],'jbv1_profile_laser_write')
        self.assertEqual(profile_checks(KA_BAND)[1],'jbv1_profile_ka_band_write')

    def test_actual_original_unchecked_projects_false_and_toggle_changes_only_byte3_bit4(self):
        original=read_profile_editor(snap(halo_editor()),option=REDFLEX_HALO)
        self.assertIs(original['redflex_halo_enabled'],False);self.assertEqual(original['user_bytes'],MODEL['userBytes'])
        changed=read_profile_editor(snap(halo_editor(True)),option=REDFLEX_HALO)
        self.assertIs(changed['redflex_halo_enabled'],True);self.assertEqual(changed['user_bytes'],[127,255,255,239,255,255])
        self.assertNotIn('redflex_halo_enabled',read_profile_editor(snap(editor('Current'))))

    def test_blank_offscreen_disabled_wrong_caption_or_duplicate_never_authorizes_new_option(self):
        for key,value in (('text',''),('text','Redflex halo'),('enabled','false'),('visible-to-user','false'),('actions','')):
            root=halo_editor();find(root,'cbRedflexHalo').set(key,value)
            with self.subTest(key=key),self.assertRaises(Incomplete):read_profile_editor(snap(root),option=REDFLEX_HALO)
        root=halo_editor();root.append(deepcopy(find(root,'cbRedflexHalo')))
        with self.assertRaises(Incomplete):read_profile_editor(snap(root),option=REDFLEX_HALO)

    def test_fresh_native_context_and_whole6_readback_are_independent(self):
        data=fixture();self.assertEqual(self.grade(data)['result'],'PASS')
        self.assertEqual(self.grade(fixture(enabled=False,model=data[-1],offset=1000,sequence=4,tx=3),data[-1])['result'],'PASS')
        data[0][4]['modelState']['userBytes'][1]=254
        self.assertNotEqual(self.grade(data)['result'],'PASS')

    def test_future_target_tie_is_refused_even_before_any_input(self):
        self.assertEqual(inventory()[1]['target_normalized_key'],[125,255,255,239,255,255])
        with self.assertRaises(Incomplete):inventory(named_halo=True)

    def test_original_value_must_be_observed_bool_and_agree_with_independent_bytes(self):
        for value in (None,0,True,'false'):
            owner=SimpleNamespace(option=REDFLEX_HALO,change=Mock())
            with self.subTest(value=value),self.assertRaises(Incomplete):
                change_and_restore_option(owner,{'model':deepcopy(MODEL)},{'fields':{'redflex_halo_enabled':value}})
            owner.change.assert_not_called()

    def test_generalized_helper_keeps_existing_Ka_off_on_targets_and_default_Laser_values(self):
        with TemporaryDirectory() as directory:
            flow=SaveFlow(directory)
            logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                change_and_restore_option(flow.owner,flow.initial,logical)
            self.assertEqual([row['target_user_bytes'][0] for row in flow.owner.data['intents']],[123,127])
            self.assertEqual([row['enabled'] for row in flow.owner.data['intents']],[False,True])
        changed={'wire':{'model':'returned'},'editor':{'fields':'fresh'}}
        owner=SimpleNamespace(option=LASER,change=Mock(side_effect=[changed,'restored']))
        self.assertEqual(change_and_restore_option(owner,{'model':deepcopy(MODEL)},
            {'fields':{'laser_enabled':True}}),'restored')
        self.assertIs(owner.change.call_args_list[0].args[2],False)
        self.assertIs(owner.change.call_args_list[1].args[2],True)
        self.assertEqual(owner.change.call_args_list[1].kwargs,{'restoring':True})

    def test_lost_applied_Save_compensates_original_only_without_promoting_failed_epoch(self):
        with TemporaryDirectory() as directory:
            flow=HaloFlow(directory,lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
            self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)
            with self.assertRaises(Incomplete):flow.seal()
            self.assertEqual(flow.owner.data['intents'][0]['status'],'not_verified')

    def test_owned_Halo_body_without_wire_change_gets_one_cleanup_only_original_Save(self):
        with TemporaryDirectory() as directory:
            flow=HaloFlow(directory,lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            flow.runner.replay.events=deepcopy(flow.off[0][:4])
            flow.on=fixture(enabled=False,model=MODEL,offset=1000,sequence=2,tx=3)
            ordinary=flow.reopened
            def reopened(label,**kwargs):
                if label!='profile_preservation_read':return ordinary(label,**kwargs)
                final=flow.off[3][-1];flow.driver.observations.append(final)
                return {'wire':deepcopy(flow.initial),'editor':{'witness':final,'fields':final['fields'],'association_witness':None},
                    'catalog':{'fields':{'screen':'profiles_catalog','catalog':flow.rows}}}
            flow.nav.reopened=reopened
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now), \
                 patch.object(flow.owner,'grade',side_effect=AssertionError('preservation cannot qualify the failed change')):
                flow.owner.restore()
            last=flow.owner.data['intents'][-1]
            self.assertIs(last['enabled'],False);self.assertTrue(last['body_only_compensation'])
            self.assertEqual(last['status'],'preservation_verified');self.assertEqual(last['result']['result'],'INCOMPLETE')
            self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)


    def test_both_observed_originals_toggle_and_restore_through_real_owner_and_raw_seal(self):
        for original_enabled in (False, True):
            with self.subTest(original_enabled=original_enabled), TemporaryDirectory() as directory:
                flow=HaloFlow(directory,original_enabled=original_enabled)
                logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
                with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                    change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
                expected_first=[127,255,255,255 if original_enabled else 239,255,255]
                self.assertEqual([r['target_user_bytes'] for r in flow.owner.data['intents']],
                    [expected_first,flow.original['userBytes']])
                self.assertEqual([r['enabled'] for r in flow.owner.data['intents']],
                    [not original_enabled,original_enabled])
                self.assertEqual(flow.owner.current(),flow.original)
                self.assertEqual(flow.owner.data['restoration'],'verified')
                self.assertEqual([r['result'] for r in flow.seal()],['PASS','PASS'])

    def test_encoder_preserves_all_nonowned_bits_in_nondefault_full_bytes(self):
        original=[127,218,165,183,201,227]
        self.assertFalse(REDFLEX_HALO.value(original))
        changed=REDFLEX_HALO.target(original,True)
        self.assertEqual(changed,[127,218,165,167,201,227])
        self.assertEqual(REDFLEX_HALO.target(changed,False),original)
        self.assertEqual(original,[127,218,165,183,201,227])

    def test_missing_independent_accepted_six_byte_readback_cannot_qualify(self):
        data=fixture()
        data[0].pop()
        self.assertNotEqual(self.grade(data)['result'],'PASS')

    def test_future_target_tie_also_refuses_for_observed_original_on(self):
        rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
        original={**deepcopy(MODEL),'userBytes':[127,255,255,239,255,255]}
        for row in rows:
            raw=halo_editor(row['name']==GENERATED_KEY,name=row['name'][:-3])
            entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(raw),option=REDFLEX_HALO)}})
        with self.assertRaises(Incomplete):
            admit_sorter_inventory(rows,entries,original,after_catalog=rows,option=REDFLEX_HALO)

if __name__=='__main__':unittest.main()
