"""Photo Verifier Save, readback and restoration from the original off state."""
from copy import deepcopy
from functools import partial
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from behavior_state import Incomplete
from jbv1_profile_contract import grade_profile_save
from jbv1_profile_editor import read_profile_editor
from jbv1_profile_options import LASER, PHOTO_VERIFIER
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_jbv1_profile_editor import editor, find, snap
from test_jbv1_profile_options import SaveFlow
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor, inventory


PHOTO_ON = (127, 255, 255, 127, 255, 255)
photo_editor = partial(halo_editor, option=PHOTO_VERIFIER)
photo_fixture = partial(fixture, option=PHOTO_VERIFIER, on_bytes=PHOTO_ON)
photo_flow = partial(HaloFlow, option=PHOTO_VERIFIER, on_bytes=PHOTO_ON)


class PhotoVerifierTests(unittest.TestCase):
    def grade(self,data,model=MODEL):
        return grade_profile_save(data[0],data[1],data[2],data[3],original_model=model,baseline_event_index=1,
            receipt_deadline_ns=1300,workflow_deadline_ns=1400,save_target=SAVE_TARGET,
            observed_until_ns=1300,option=PHOTO_VERIFIER)

    def test_inverse_literal_targets_and_write_check(self):
        self.assertEqual(PHOTO_VERIFIER.control, 'cbPhotoVerifier')
        self.assertEqual(PHOTO_VERIFIER.caption, 'Photo Verifier')
        self.assertEqual(PHOTO_VERIFIER.target(MODEL['userBytes'],True),[127,255,255,127,255,255])
        self.assertEqual(PHOTO_VERIFIER.target([127,255,255,127,255,255],False),MODEL['userBytes'])
        self.assertEqual(profile_checks(PHOTO_VERIFIER)[1],'jbv1_profile_photo_verifier_write')

    def test_actual_original_unchecked_projects_false_and_toggle_changes_only_byte3_bit7(self):
        original=read_profile_editor(snap(photo_editor()),option=PHOTO_VERIFIER)
        self.assertIs(original['photo_verifier_enabled'],False);self.assertEqual(original['user_bytes'],MODEL['userBytes'])
        changed=read_profile_editor(snap(photo_editor(True)),option=PHOTO_VERIFIER)
        self.assertIs(changed['photo_verifier_enabled'],True);self.assertEqual(changed['user_bytes'],[127,255,255,127,255,255])
        self.assertNotIn('photo_verifier_enabled',read_profile_editor(snap(editor('Current'))))

    def test_blank_offscreen_disabled_wrong_caption_or_duplicate_never_authorizes_new_option(self):
        for key,value in (('text',''),('text','Photo verifier'),('enabled','false'),('actions','')):
            root=photo_editor();find(root,'cbPhotoVerifier').set(key,value)
            with self.subTest(key=key),self.assertRaises(Incomplete):read_profile_editor(snap(root),option=PHOTO_VERIFIER)
        root=photo_editor();root.append(deepcopy(find(root,'cbPhotoVerifier')))
        with self.assertRaises(Incomplete):read_profile_editor(snap(root),option=PHOTO_VERIFIER)

    def test_fresh_native_context_and_whole6_readback_are_independent(self):
        data = photo_fixture()
        receipt = data[2]['control_receipt']
        self.assertEqual((receipt['context_count'], receipt['context_mode']), ('5', 'positive_context'))
        self.assertEqual(self.grade(data)['result'], 'PASS')
        restored = photo_fixture(enabled=False, model=data[-1], offset=1000, sequence=4, tx=3)
        self.assertEqual(self.grade(restored, data[-1])['result'], 'PASS')
        data[0][4]['modelState']['userBytes'][1]=254
        self.assertNotEqual(self.grade(data)['result'],'PASS')

    def test_future_target_tie_is_refused_even_before_any_input(self):
        self.assertEqual(inventory(option=PHOTO_VERIFIER)[1]['target_normalized_key'], [125,255,255,127,255,255])
        with self.assertRaises(Incomplete):
            inventory(True, option=PHOTO_VERIFIER)

    def test_original_value_must_be_observed_bool_and_agree_with_independent_bytes(self):
        for value in (None,0,True,'false'):
            owner=SimpleNamespace(option=PHOTO_VERIFIER,change=Mock())
            with self.subTest(value=value),self.assertRaises(Incomplete):
                change_and_restore_option(owner,{'model':deepcopy(MODEL)},{'fields':{'photo_verifier_enabled':value}})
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

    def test_real_Owner_inverse_forward_restore_reprojection_and_seal(self):
        with TemporaryDirectory() as directory:
            flow = photo_flow(directory)
            logical={'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None}
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):
                change_and_restore_option(flow.owner,flow.initial,logical);flow.owner.restore()
            self.assertEqual([row['target_user_bytes'] for row in flow.owner.data['intents']],
                [[127,255,255,127,255,255],[127,255,255,255,255,255]])
            self.assertEqual([row['enabled'] for row in flow.owner.data['intents']],[True,False])
            self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(flow.owner.data['restoration'],'verified')
            self.assertEqual([row['result'] for row in flow.seal()],['PASS','PASS'])

    def test_lost_applied_Save_compensates_original_only_without_promoting_failed_epoch(self):
        with TemporaryDirectory() as directory:
            flow = photo_flow(directory, lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            with patch('jbv1_profiles.time.monotonic_ns',side_effect=lambda:flow.now):flow.owner.restore()
            self.assertEqual(flow.owner.current(),MODEL);self.assertEqual(len(flow.calls),4)
            with self.assertRaises(Incomplete):flow.seal()
            self.assertEqual(flow.owner.data['intents'][0]['status'],'not_verified')

    def test_owned_Photo_body_without_wire_change_gets_one_cleanup_only_original_Save(self):
        with TemporaryDirectory() as directory:
            flow = photo_flow(directory, lost_first=True)
            with self.assertRaises(Incomplete):flow.change(flow.initial,
                {'witness':flow.off[1],'fields':flow.off[1]['fields'],'association_witness':None},True)
            flow.runner.replay.events=deepcopy(flow.off[0][:4])
            flow.on = photo_fixture(enabled=False, model=MODEL, offset=1000, sequence=2, tx=3)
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


if __name__=='__main__':unittest.main()
