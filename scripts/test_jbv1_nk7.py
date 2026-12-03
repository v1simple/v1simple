"""One NK7 literal table reuses the existing Halo Save/Owner fixture."""
from copy import deepcopy
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from behavior_state import Incomplete
from jbv1_profile_options import REDFLEX_NK7, select_option
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, admit_sorter_inventory,
    admit_profile_baseline, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor

ON = (127, 255, 255, 223, 255, 255)
OPTION = REDFLEX_NK7


def grade(data, model=MODEL):
    return grade_profile_save(*data[:4], original_model=model, baseline_event_index=1,
        receipt_deadline_ns=1300, workflow_deadline_ns=1400, save_target=SAVE_TARGET,
        observed_until_ns=1300, option=OPTION)


class RedflexNK7Tests(unittest.TestCase):
    def test_independent_literal_mapping_preserves_every_nonowned_bit(self):
        self.assertEqual(OPTION.target(MODEL['userBytes'], True), list(ON))
        self.assertEqual(OPTION.target(list(ON), False), MODEL['userBytes'])
        original = [127, 218, 165, 183, 201, 227]
        changed = OPTION.target(original, True)
        self.assertEqual(changed, [127, 218, 165, 151, 201, 227])
        self.assertEqual(OPTION.target(changed, False), original)
        self.assertEqual(profile_checks(OPTION)[1], 'jbv1_profile_redflex_nk7_write')

    def test_fresh_caption_checked_value_and_native_capability_are_required(self):
        for enabled, values in ((False, MODEL['userBytes']), (True, list(ON))):
            fields = read_profile_editor(snap(halo_editor(enabled, option=OPTION)), option=OPTION)
            self.assertIs(fields[OPTION.field], enabled)
            self.assertEqual(fields['user_bytes'], values)
        for key, value in (('text', ''), ('text', 'Redflex NK 7'), ('enabled', 'false'),
                           ('visible-to-user', 'false'), ('actions', ''), ('checked', 'unknown')):
            raw = halo_editor(option=OPTION); find(raw, OPTION.control).set(key, value)
            with self.subTest(key=key), self.assertRaises(Incomplete):
                read_profile_editor(snap(raw), option=OPTION)
        raw = halo_editor(option=OPTION); raw.append(deepcopy(find(raw, OPTION.control)))
        with self.assertRaises(Incomplete): read_profile_editor(snap(raw), option=OPTION)

    def test_independent_Save_whole_six_query_both_directions_and_missing_reply(self):
        first = fixture(option=OPTION, on_bytes=ON)
        self.assertEqual(grade(first)['result'], 'PASS')
        returned = fixture(enabled=False, model=first[-1], offset=1000, sequence=4, tx=3,
                           option=OPTION, on_bytes=ON)
        self.assertEqual(grade(returned, first[-1])['result'], 'PASS')
        first[0].pop()
        self.assertNotEqual(grade(first)['result'], 'PASS')
        wrong = fixture(option=OPTION, on_bytes=ON)
        wrong[0][4]['modelState']['userBytes'][1] = 254
        self.assertNotEqual(grade(wrong)['result'], 'PASS')

    def test_real_owner_cold_reprojection_seal_and_original_return_for_both_baselines(self):
        for original in (False, True):
            with self.subTest(original=original), TemporaryDirectory() as directory:
                flow = HaloFlow(directory, original_enabled=original, option=OPTION, on_bytes=ON)
                logical = {'witness':flow.off[1], 'fields':flow.off[1]['fields'], 'association_witness':None}
                with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda:flow.now):
                    change_and_restore_option(flow.owner, flow.initial, logical); flow.owner.restore()
                self.assertEqual([r['target_user_bytes'] for r in flow.owner.data['intents']],
                    [MODEL['userBytes'] if original else list(ON), flow.original['userBytes']])
                self.assertEqual([r['enabled'] for r in flow.owner.data['intents']], [not original, original])
                self.assertEqual(flow.owner.current(), flow.original)
                self.assertEqual(flow.owner.data['restoration'], 'verified')
                self.assertEqual([r['result'] for r in flow.seal()], ['PASS', 'PASS'])

    def test_future_target_collision_is_refused_for_both_baselines(self):
        for original in (False, True):
            rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY)); entries = []
            model = {**deepcopy(MODEL), 'userBytes':list(ON) if original else MODEL['userBytes']}
            for row in rows:
                raw = halo_editor(original if row['name'] == GENERATED_KEY else not original,
                                  name=row['name'][:-3], option=OPTION)
                entries.append({'catalog_name':row['name'], 'witness':{
                    'fields':read_profile_editor(snap(raw), option=OPTION)}})
            with self.subTest(original=original), self.assertRaisesRegex(Incomplete, 'target would create'):
                admit_sorter_inventory(rows, entries, model, after_catalog=rows, option=OPTION)

    def test_lost_applied_Save_restores_once_without_promoting_failed_epoch(self):
        with TemporaryDirectory() as directory:
            flow = HaloFlow(directory, lost_first=True, option=OPTION, on_bytes=ON)
            with self.assertRaises(Incomplete):
                flow.change(flow.initial, {'witness':flow.off[1], 'fields':flow.off[1]['fields'],
                    'association_witness':None}, True)
            with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda:flow.now): flow.owner.restore()
            self.assertEqual(flow.owner.current(), MODEL)
            self.assertEqual(len(flow.calls), 4)
            self.assertEqual(flow.owner.data['intents'][0]['status'], 'not_verified')
            with self.assertRaises(Incomplete): flow.seal()


    def test_Gatso_remains_unselected_and_actual_profile_gate_refuses_41039(self):
        with self.assertRaises(ValueError): select_option('gatso-rt4')
        rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
        fields = read_profile_editor(snap(halo_editor(option=OPTION)), option=OPTION)
        model = {**deepcopy(MODEL), 'v1Version':'4.1039'}
        with self.assertRaisesRegex(Incomplete, 'complete original generated fixture'):
            admit_profile_baseline(rows, fields, model)

if __name__ == '__main__': unittest.main()
