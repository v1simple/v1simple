"""Two independent literals reuse the established IMF-off HaloFlow contract."""
import base64
from copy import deepcopy
import json
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from behavior_state import Incomplete
from jbv1_profile_options import DRIVESAFE_3DHD, EKIN, IMF_OFF_OPTIONS
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor
from types import SimpleNamespace

CASES=((DRIVESAFE_3DHD,(127,255,255,247,255,255),211),
       (EKIN,(127,255,255,191,255,255),155))
IMF='cbIntersectionMgmtFilter'


def grade(data,option,model=MODEL):
    return grade_profile_save(*data[:4],original_model=model,baseline_event_index=1,
        receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
        observed_until_ns=1300,option=option)


class SharedIMFOffOptionTests(unittest.TestCase):
    def test_two_literals_inverse_mapping_nonowned_retention_and_selected_check_names(self):
        self.assertEqual(len(IMF_OFF_OPTIONS),3)
        for option,on,changed_byte in CASES:
            with self.subTest(option=option.key):
                self.assertIn(option,IMF_OFF_OPTIONS)
                self.assertEqual(option.target(MODEL['userBytes'],True),list(on))
                self.assertEqual(option.target(list(on),False),MODEL['userBytes'])
                original=[127,218,165,219,203,227]
                changed=option.target(original,True)
                self.assertEqual(changed,[127,218,165,changed_byte,203,227])
                self.assertEqual(option.target(changed,False),original)
                self.assertEqual(profile_checks(option)[1],'jbv1_profile_'+option.key.replace('-','_')+'_write')

    def test_actual_checkbox_and_IMF_visible_false_predicate_for_each_new_option(self):
        for option,on,_ in CASES:
            for value,expected in ((False,MODEL['userBytes']),(True,list(on))):
                fields=read_profile_editor(snap(halo_editor(value,option=option)),option=option)
                self.assertIs(fields[option.field],value);self.assertEqual(fields['user_bytes'],expected)
                self.assertIs(fields['checked'][IMF],False)
            for target,key,value in ((IMF,'checked','true'),(IMF,'checked','unknown'),(IMF,'text',''),
                    (IMF,'visible-to-user','false'),(option.control,'enabled','false'),
                    (option.control,'text',''),(option.control,'actions','')):
                raw=halo_editor(option=option);find(raw,target).set(key,value)
                with self.subTest(option=option.key,target=target,key=key),self.assertRaises(Incomplete):
                    read_profile_editor(snap(raw),option=option)

    def test_six_native_Save_context_nodes_and_whole_query_both_directions(self):
        for option,on,_ in CASES:
            calls=[];nav=ProfileNavigation(SimpleNamespace(semantic_click=lambda *a,**k:calls.append((a,k))),option=option)
            fields=read_profile_editor(snap(halo_editor(True,option=option)),option=option)
            nav.save(fields);context=calls[0][1]['context']
            self.assertEqual(len(context),6);self.assertTrue(context[-1].resource_id.endswith('/'+IMF))
            self.assertIs(context[-1].checked,False)
            data=fixture(option=option,on_bytes=on);self.assertEqual(grade(data,option)['result'],'PASS')
            back=fixture(enabled=False,model=data[-1],offset=1000,sequence=4,tx=3,option=option,on_bytes=on)
            self.assertEqual(grade(back,option,data[-1])['result'],'PASS')
            for kind in ('missing_IMF','wrong_IMF','no_reply','foreign_byte'):
                value=fixture(option=option,on_bytes=on);receipt=value[2]['control_receipt']
                payload=json.loads(base64.b64decode(receipt['request_target_base64']))
                if kind=='missing_IMF':payload['context'].pop();receipt['context_count']='5'
                elif kind=='wrong_IMF':payload['context'][-1]['selector']['checked']=True
                elif kind=='no_reply':value[0].pop()
                else:value[0][4]['modelState']['userBytes'][4]=253
                receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
                with self.subTest(option=option.key,kind=kind):self.assertNotEqual(grade(value,option)['result'],'PASS')

    def test_same_real_owner_both_originals_two_saves_cold_reprojection_and_immutable_seal(self):
        for option,on,_ in CASES:
            for original in (False,True):
                with self.subTest(option=option.key,original=original),TemporaryDirectory()as directory:
                    flow=HaloFlow(directory,original_enabled=original,option=option,on_bytes=on)
                    logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
                    with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                        change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
                    self.assertEqual([r['target_user_bytes']for r in flow.owner.data['intents']],
                        [MODEL['userBytes']if original else list(on),flow.original['userBytes']])
                    saves=[k for label,_,k in flow.calls if label=='save_generated_profile']
                    self.assertEqual(len(saves),2);self.assertTrue(all(len(k['context'])==6 and k['context'][-1].checked is False for k in saves))
                    self.assertEqual(flow.owner.current(),flow.original);self.assertEqual(flow.owner.data['restoration'],'verified')
                    self.assertEqual([r['result']for r in flow.seal()],['PASS','PASS'])

    def test_each_future_target_tie_is_refused_for_both_original_states(self):
        for option,on,_ in CASES:
            for original in (False,True):
                rows=read_profile_catalog(snap(catalog(),CATALOG_ACTIVITY));entries=[]
                model={**deepcopy(MODEL),'userBytes':list(on)if original else MODEL['userBytes']}
                for row in rows:
                    raw=halo_editor(original if row['name']==GENERATED_KEY else not original,name=row['name'][:-3],option=option)
                    entries.append({'catalog_name':row['name'],'witness':{'fields':read_profile_editor(snap(raw),option=option)}})
                with self.subTest(option=option.key,original=original),self.assertRaisesRegex(Incomplete,'target would create'):
                    admit_sorter_inventory(rows,entries,model,after_catalog=rows,option=option)

    def test_each_lost_applied_Save_restores_original_without_qualification_promotion(self):
        for option,on,_ in CASES:
            with self.subTest(option=option.key),TemporaryDirectory()as directory:
                flow=HaloFlow(directory,lost_first=True,option=option,on_bytes=on)
                with self.assertRaises(Incomplete):flow.change(flow.initial,
                    {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
                with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
                self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)
                self.assertEqual(flow.owner.data['intents'][0]['status'],'not_verified')
                with self.assertRaises(Incomplete):flow.seal()

    def test_each_owned_body_without_wire_change_gets_only_original_preservation_Save(self):
        for option,on,_ in CASES:
            with self.subTest(option=option.key),TemporaryDirectory()as directory:
                flow=HaloFlow(directory,lost_first=True,option=option,on_bytes=on)
                with self.assertRaises(Incomplete):flow.change(flow.initial,
                    {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
                flow.runner.replay.events=deepcopy(flow.off[0][:4])
                flow.on=fixture(enabled=False,model=MODEL,offset=1000,sequence=2,tx=3,option=option,on_bytes=on)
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


if __name__=='__main__':unittest.main()
