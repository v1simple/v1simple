"""Current IMF-off DriveSafe3D uses the existing inverse-option Owner fixture."""
import base64
from copy import deepcopy
import json
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from behavior_state import Incomplete
from jbv1_profile_options import DRIVESAFE_3D
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor

OPTION = DRIVESAFE_3D
ON = (127, 255, 255, 251, 255, 255)
IMF = 'cbIntersectionMgmtFilter'


def grade(data, model=MODEL):
    return grade_profile_save(*data[:4], original_model=model, baseline_event_index=1,
        receipt_deadline_ns=1300, workflow_deadline_ns=1400, save_target=SAVE_TARGET,
        observed_until_ns=1300, option=OPTION)


class DriveSafe3DTests(unittest.TestCase):
    def test_literal_inverse_full_six_and_all_nonowned_bits(self):
        self.assertEqual(OPTION.target(MODEL['userBytes'], True), list(ON))
        self.assertEqual(OPTION.target(list(ON), False), MODEL['userBytes'])
        original = [127, 218, 165, 183, 203, 227]
        self.assertEqual(OPTION.target(original, True), [127, 218, 165, 179, 203, 227])
        self.assertEqual(OPTION.target(OPTION.target(original, True), False), original)
        self.assertEqual(profile_checks(OPTION)[1], 'jbv1_profile_drivesafe_3d_write')

    def test_fresh_IMF_false_visible_caption_and_enabled_target_are_required(self):
        for enabled, values in ((False, MODEL['userBytes']), (True, list(ON))):
            fields = read_profile_editor(snap(halo_editor(enabled, option=OPTION)), option=OPTION)
            self.assertIs(fields[OPTION.field], enabled)
            self.assertIs(fields['checked'][IMF], False); self.assertEqual(fields['user_bytes'], values)
        for target, key, value in ((IMF, 'checked', 'true'), (IMF, 'checked', 'unknown'),
                (IMF, 'text', ''), (IMF, 'text', 'Intersection Management Filter'),
                (IMF, 'visible-to-user', 'false'), (OPTION.control, 'enabled', 'false'),
                (OPTION.control, 'text', ''), (OPTION.control, 'actions', '')):
            raw = halo_editor(option=OPTION); find(raw, target).set(key, value)
            with self.subTest(target=target, key=key), self.assertRaises(Incomplete):
                read_profile_editor(snap(raw), option=OPTION)
        # This models the stored-body load path where checked IMF can coexist
        # with a still-enabled target; capability alone cannot admit it.
        raw = halo_editor(option=OPTION); find(raw, IMF).set('checked', 'true')
        self.assertEqual(find(raw, OPTION.control).get('enabled'), 'true')
        with self.assertRaisesRegex(Incomplete, 'IMF-off'): read_profile_editor(snap(raw), option=OPTION)

    def test_Save_has_same_five_nodes_plus_native_IMF_false_and_refuses_staged_drift(self):
        calls = []; nav = ProfileNavigation(SimpleNamespace(semantic_click=lambda *a, **k:calls.append((a, k))), option=OPTION)
        fields = read_profile_editor(snap(halo_editor(True, option=OPTION)), option=OPTION)
        nav.stage_option(False); nav.save(fields)
        context = calls[-1][1]['context']
        self.assertEqual(len(context), 6)
        self.assertEqual([r.resource_id.rsplit('/', 1)[1] for r in context],
            ['etName', OPTION.control, 'rbV4', 'rbUSA', 'rbAdvLogic', IMF])
        self.assertEqual(context[-1].text, 'Intersection Mgmt Filter'); self.assertIs(context[-1].checked, False)
        fields['checked'][IMF] = True
        with self.assertRaises(Incomplete): nav.save(fields)
        self.assertEqual(len(calls), 2)

    def test_independent_write_query_and_both_directions_require_whole_context(self):
        first = fixture(option=OPTION, on_bytes=ON)
        self.assertEqual(grade(first)['result'], 'PASS')
        back = fixture(enabled=False, model=first[-1], offset=1000, sequence=4, tx=3, option=OPTION, on_bytes=ON)
        self.assertEqual(grade(back, first[-1])['result'], 'PASS')
        for kind in ('missing', 'wrong_state', 'wrong_caption', 'no_reply', 'nonowned_byte'):
            data = fixture(option=OPTION, on_bytes=ON)
            receipt = data[2]['control_receipt']; payload = json.loads(base64.b64decode(receipt['request_target_base64']))
            if kind == 'missing': payload['context'].pop(); receipt['context_count'] = '5'
            elif kind == 'wrong_state': payload['context'][-1]['selector']['checked'] = True
            elif kind == 'wrong_caption': payload['context'][-1]['selector']['text'] = 'IMF'
            elif kind == 'no_reply': data[0].pop()
            else: data[0][4]['modelState']['userBytes'][4] = 253
            receipt['request_target_base64'] = base64.b64encode(json.dumps(payload).encode()).decode()
            with self.subTest(kind=kind): self.assertNotEqual(grade(data)['result'], 'PASS')

    def test_existing_owner_inverts_both_originals_cold_reprojects_and_seals_original(self):
        for original in (False, True):
            with self.subTest(original=original), TemporaryDirectory() as directory:
                flow = HaloFlow(directory, original_enabled=original, option=OPTION, on_bytes=ON)
                logical = {'witness':flow.off[1], 'fields':flow.off[1]['fields'], 'association_witness':None}
                with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda:flow.now):
                    change_and_restore_option(flow.owner, flow.initial, logical); flow.owner.restore()
                self.assertEqual([r['target_user_bytes'] for r in flow.owner.data['intents']],
                    [MODEL['userBytes'] if original else list(ON), flow.original['userBytes']])
                self.assertTrue(all(r['target_user_bytes'][4] == 255 for r in flow.owner.data['intents']))
                saves = [k for label, _, k in flow.calls if label == 'save_generated_profile']
                self.assertEqual(len(saves), 2)
                self.assertTrue(all(len(k['context']) == 6 and k['context'][-1].checked is False for k in saves))
                self.assertEqual(flow.owner.current(), flow.original)
                self.assertEqual(flow.owner.data['restoration'], 'verified')
                self.assertEqual([r['result'] for r in flow.seal()], ['PASS', 'PASS'])

    def test_future_target_tie_refuses_for_both_originals(self):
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

    def test_lost_Save_restores_only_original_without_promoting_failed_qualification(self):
        with TemporaryDirectory() as directory:
            flow = HaloFlow(directory, lost_first=True, option=OPTION, on_bytes=ON)
            with self.assertRaises(Incomplete):
                flow.change(flow.initial, {'witness':flow.off[1], 'fields':flow.off[1]['fields'], 'association_witness':None}, True)
            with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda:flow.now): flow.owner.restore()
            self.assertEqual(flow.owner.current(), MODEL); self.assertEqual(len(flow.calls), 4)
            self.assertEqual(flow.owner.data['intents'][0]['status'], 'not_verified')
            with self.assertRaises(Incomplete): flow.seal()


if __name__ == '__main__': unittest.main()
