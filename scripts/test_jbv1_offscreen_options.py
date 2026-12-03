"""Three independent hidden logical controls, with unchanged visible input guards."""
from copy import deepcopy
import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

from android import AndroidDevice, AndroidError, CONTROL_COMPONENT
from behavior_state import Incomplete
from jbv1 import Jbv1Driver
from jbv1_profile_options import (OPTIONS, RESTING_DISPLAY, BSM_PLUS, K_VERIFIER, REVEAL_OPTIONS)
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profiles import change_and_restore_option
from test_jbv1_ka_priority import CheckedFake, sdk_editor
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET
from test_android_show_on_screen import Fake as ShowFake, controls

ORIGINAL=(127,255,255,255,255,255)
CASES=((RESTING_DISPLAY,ORIGINAL,(127,255,253,255,255,255)),
       (BSM_PLUS,(127,255,251,255,255,255),ORIGINAL),
       (K_VERIFIER,ORIGINAL,(127,253,255,255,255,255)))


def show_editor(option, *, after=False):
    tree=ET.fromstring(sdk_editor(True,option=option));frame=tree[0]
    scroll=ET.SubElement(frame,'node',{'package':PACKAGE,'resource-id':PACKAGE+':id/sv',
        'class':'android.widget.ScrollView','text':'','content-desc':'','bounds':'[0,229][800,1340]',
        'visible-to-user':'true','enabled':'true','password':'false','scrollable':'true','actions':'4096,8192'})
    for item in list(frame):
        if item is scroll or item.get('resource-id') in {PACKAGE+':id/'+x for x in ('etName','rbV4','btSave')}:
            continue
        frame.remove(item);scroll.append(item)
    target=find(tree,option.control);scroll.remove(target);scroll.append(target)
    target.attrib.update({'visible-to-user':str(after).lower(),'actions':'16,16908342','password':'false',
        'bounds':'[479,1304][795,1340]'if after else'[479,1454][795,1340]'})
    return ET.tostring(tree,encoding='unicode')


class HiddenFlow(HaloFlow):
    """Existing real Owner/Save/cold/seal flow, with only Android/replay I/O modeled."""
    def __init__(self,directory,*,option,on_bytes,off_bytes,original_enabled,lost_first=False):
        self.visible=False;self.show_failure=None
        super().__init__(directory,option=option,on_bytes=on_bytes,off_bytes=off_bytes,
                         original_enabled=original_enabled,lost_first=lost_first)
        self.driver.device=SimpleNamespace(snapshot=self.snapshot)
        self.driver.semantic_show_on_screen=self.show
        for data in (self.off,self.on):
            for row in (data[3][0],data[3][-1]):
                raw=halo_editor(row['fields'][option.field],option=option)
                find(raw,option.control).set('visible-to-user','false')
                find(raw,option.control).set('bounds','[479,1454][795,1340]')
                ui=snap(raw);row['fields']=read_profile_editor(ui,option=option)
                path=self.driver.directory/row['ui_xml_path'];path.write_text(ui.raw_xml)
                row['ui_xml_sha256']=hashlib.sha256(path.read_bytes()).hexdigest()

    def snapshot(self,*args,**kwargs):
        model=self.off[-1] if self.phase==1 else self.original
        raw=halo_editor(self.option.value(model['userBytes']),option=self.option)
        find(raw,self.option.control).set('visible-to-user',str(self.visible).lower())
        if not self.visible:find(raw,self.option.control).set('bounds','[479,1454][795,1340]')
        if self.show_failure=='foreign':find(raw,'etName').set('text','Other')
        return snap(raw)

    def show(self,label,selector,**kwargs):
        self.calls.append((label,selector,kwargs))
        self.driver.device.snapshot()
        if self.show_failure=='uncertain':raise Incomplete('lost layout reply; no retry')
        self.visible=True
        self.driver.device.snapshot()
        receipt={key:True for key in ('response_admitted','action_attempted','accepted','show_readback_verified')}
        if self.show_failure=='refused':receipt['accepted']=False
        return {'control_receipt':receipt}

    def reopened(self,*args,**kwargs):
        self.visible=False
        return super().reopened(*args,**kwargs)


class OffscreenOptionTests(unittest.TestCase):
    def test_literals_both_direct_inverse_states_and_nonowned_bits(self):
        self.assertEqual(REVEAL_OPTIONS,(RESTING_DISPLAY,BSM_PLUS,K_VERIFIER))
        base=[127,239,165,219,203,227]
        other=((RESTING_DISPLAY,True,[127,239,167,219,203,227]),
               (BSM_PLUS,True,[127,239,161,219,203,227]),
               (K_VERIFIER,False,[127,237,165,219,203,227]))
        for option,on,off in CASES:
            self.assertEqual(option.target(list(off),True),list(on))
            self.assertEqual(option.target(list(on),False),list(off))
        for option,value,target in other:
            self.assertEqual(option.target(base,value),target)
            self.assertEqual(option.target(target,not value),base)

    def test_every_selected_route_can_read_hidden_logical_payload_without_input_authority(self):
        for option in OPTIONS.values():
            with self.subTest(option=option.key):
                raw=halo_editor(option.value(MODEL['userBytes']),option=option)
                find(raw,option.control).set('visible-to-user','false')
                find(raw,option.control).set('bounds','[479,1454][795,1340]')
                fields=read_profile_editor(snap(raw),option=option)
                self.assertEqual(fields['user_bytes'],MODEL['userBytes'])
                self.assertIs(fields['visible_controls'][option.control],False)
                self.assertEqual(len(fields['checked']),45)

    def test_real_owner_both_originals_hidden_cold_reads_two_saves_full_final_reprojection(self):
        for option,on,off in CASES:
            for original in (False,True):
                with self.subTest(option=option.key,original=original),TemporaryDirectory()as directory:
                    flow=HiddenFlow(directory,option=option,on_bytes=on,off_bytes=off,original_enabled=original)
                    logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
                    with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                        change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
                    self.assertEqual([x[0] for x in flow.calls],['reveal_profile_'+option.key,'stage_profile_'+option.key,
                        'save_generated_profile','reveal_profile_'+option.key,'stage_profile_'+option.key,'save_generated_profile'])
                    self.assertEqual([x['target_user_bytes']for x in flow.owner.data['intents']],
                        [list(off)if original else list(on),list(on)if original else list(off)])
                    self.assertEqual(flow.owner.current(),flow.original)
                    self.assertEqual(flow.owner.data['restoration'],'verified')
                    self.assertEqual([x['result']for x in flow.seal()],['PASS','PASS'])

    def test_layout_foreign_refused_or_uncertain_never_reaches_value_or_Save_and_hook_returns(self):
        for option,on,off in CASES:
            for failure in ('foreign','refused','uncertain'):
                with self.subTest(option=option.key,failure=failure),TemporaryDirectory()as directory:
                    flow=HiddenFlow(directory,option=option,on_bytes=on,off_bytes=off,original_enabled=True)
                    flow.show_failure=failure;original=flow.driver.device.snapshot
                    with self.assertRaises(Incomplete):flow.change(flow.initial,
                        {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
                    self.assertEqual(flow.phase,0)
                    self.assertEqual(len(flow.calls),1)
                    self.assertEqual(flow.owner.data['intents'],[])
                    self.assertEqual(flow.driver.device.snapshot,original)

    def test_no_reveal_for_named_catalog_or_already_visible_or_old_options(self):
        for option,on,off in CASES:
            fields=read_profile_editor(snap(halo_editor(True,option=option)),option=option)
            driver=SimpleNamespace(semantic_show_on_screen=lambda *a,**k:self.fail('unneeded layout input'))
            nav=ProfileNavigation(driver,option=option)
            self.assertIsNone(nav.ensure_visible(fields,True))
            fields['name']='Other';fields['visible_controls'][option.control]=False
            with self.assertRaises(Incomplete):nav.ensure_visible(fields,True)
        for option in OPTIONS.values():
            if option not in REVEAL_OPTIONS:
                self.assertIsNone(ProfileNavigation(SimpleNamespace(),option=option).ensure_visible({},False))

    def test_each_future_target_tie_and_wrong_model_byte_remain_terminal(self):
        for option,on,off in CASES:
            for original in (False,True):
                rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
                model={**deepcopy(MODEL),'userBytes':list(on)if original else list(off)}
                for row in rows:
                    raw=halo_editor(original if row['name']==GENERATED_KEY else not original,
                        name=row['name'][:-3],option=option)
                    entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(raw),option=option)}})
                with self.assertRaisesRegex(Incomplete,'target would create'):
                    admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=option)
            original={**deepcopy(MODEL),'userBytes':list(off)}
            data=fixture(model=original,option=option,on_bytes=on,off_bytes=off)
            self.assertEqual(grade_profile_save(*data[:4],original_model=original,baseline_event_index=1,
                receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
                observed_until_ns=1300,option=option)['result'],'PASS')
            data[0][4]['modelState']['userBytes'][5]=254
            grade=grade_profile_save(*data[:4],original_model=original,baseline_event_index=1,
                receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
                observed_until_ns=1300,option=option)
            self.assertNotEqual(grade['result'],'PASS')

    def test_lost_Save_restores_original_only_but_cannot_promote_failure(self):
        for option,on,off in CASES:
            with self.subTest(option=option.key),TemporaryDirectory()as directory:
                flow=HiddenFlow(directory,option=option,on_bytes=on,off_bytes=off,original_enabled=True,lost_first=True)
                with self.assertRaises(Incomplete):flow.change(flow.initial,
                    {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},False)
                with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
                self.assertEqual(flow.owner.current(),flow.original)
                self.assertEqual(len(flow.owner.data['intents']),2)
                with self.assertRaises(Incomplete):flow.seal()

    def test_actual_sdk_hidden_value_click_and_Save_still_dispatch_zero_controls(self):
        for option,on,off in CASES:
            for operation in ('toggle','save'):
                with self.subTest(option=option.key,operation=operation),TemporaryDirectory()as directory:
                    fake=CheckedFake();raw=ET.fromstring(sdk_editor(True,option=option))
                    find(raw,option.control).set('visible-to-user','false')
                    find(raw,option.control).set('bounds','[479,1454][795,1340]')
                    fake.xml=ET.tostring(raw,encoding='unicode')
                    fake.foregrounds=['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                    dev=AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
                    driver=Jbv1Driver(dev,Path(directory)/'android',session_id='hidden-profile',package=PACKAGE,read_fields=lambda x:{})
                    nav=ProfileNavigation(driver,option=option)
                    with self.assertRaises(AndroidError):
                        if operation=='toggle':nav.stage_option(True)
                        else:nav.save(read_profile_editor(snap(raw),option=option))
                    self.assertFalse(any(c[-1:]==[CONTROL_COMPONENT]for c,_ in fake.calls))

    def test_real_driver_SDK_SHOW_rejoins_all45_and_retains_both_raw_sources(self):
        for option,on,off in CASES:
            for changed in (False,True):
                with self.subTest(option=option.key,changed=changed),TemporaryDirectory()as directory:
                    fake=ShowFake(checked=True);fake.xml=show_editor(option);fake.after_xml=show_editor(option,after=True)
                    if changed:
                        bad=ET.fromstring(fake.after_xml);find(bad,'etName').set('text','Other')
                        fake.after_xml=ET.tostring(bad,encoding='unicode')
                    fake.foregrounds=['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                    dev=AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
                    driver=Jbv1Driver(dev,Path(directory)/'android',session_id='reveal-profile',package=PACKAGE,
                        read_fields=lambda ui:read_profile_editor(ui,option=option))
                    nav=ProfileNavigation(driver,option=option)
                    fields=read_profile_editor(snap(ET.fromstring(fake.xml)),option=option)
                    if changed:
                        with self.assertRaises(AndroidError):nav.ensure_visible(fields,True)
                        record=driver.actions[0]
                        self.assertNotEqual(record['control_receipt'].get('show_readback_verified'),True)
                        self.assertEqual((driver.directory/record['raw_show_after_xml']['path']).read_text(),fake.after_xml)
                    else:
                        record=nav.ensure_visible(fields,True)
                        self.assertIs(record['control_receipt']['show_readback_verified'],True)
                        self.assertEqual(record['control_receipt']['show_checked_count'],45)
                        for key in ('raw_source','after_source','raw_control_response'):
                            evidence=record[key]
                            self.assertEqual(hashlib.sha256((driver.directory/evidence['path']).read_bytes()).hexdigest(),evidence['sha256'])
                    self.assertEqual(len(controls(fake)),1)
                    self.assertEqual(len(driver.actions),1)
                    self.assertEqual(driver.device.snapshot.__func__,AndroidDevice.snapshot)


if __name__=='__main__':unittest.main()
