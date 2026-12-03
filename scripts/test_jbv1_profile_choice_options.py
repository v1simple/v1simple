"""Finite radio choices through the real Save/packet/raw-finalization owner."""
import base64
from copy import deepcopy
from dataclasses import replace
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET

from android import AndroidDevice, AndroidError, CONTROL_COMPONENT
from behavior_state import Incomplete
from jbv1 import Jbv1Driver
from jbv1_profile_contract import _save_context, grade_profile_save
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE,
    ProfileNavigation, admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_options import (CHOICE_OPTIONS, LASER, OPTIONS, SENSITIVITY_OPTIONS,
    other_values, record_matches, require_option, select_option, valid_value)
from jbv1_profiles import Owner, SAVE_TARGET, change_and_restore_option, profile_checks
from test_bench_android import FakeAdb
from test_jbv1_controls import command
from test_jbv1_profile_editor import catalog, editor, find, snap
from test_jbv1_profile_options import SaveFlow
from test_jbv1_programming_contract import MODEL, action, observation, queued_reply, accepted_reply
from test_android_show_on_screen import Fake as ShowFake, controls


# Literal full-byte encodings and native IDs are independent of target().
VALUES = {
    'ka-sensitivity': {'full': '7FFFFFFFFFFF', 'original': '7FBFFFFFFFFF', 'relaxed': '7F7FFFFFFFFF'},
    'k-sensitivity': {'full': '7FFFDFFFFFFF', 'original': '7FFFFFFFFFFF', 'relaxed': '7FFFBFFFFFFF'},
    'x-sensitivity': {'full': '7FFFFFFEFFFF', 'original': '7FFFFFFFFFFF', 'relaxed': '7FFFFFFDFFFF'},
}
CONTROLS = {
    key: dict(zip(('full', 'original', 'relaxed'), (prefix+'Full', prefix+'Original', prefix+'Relaxed')))
    for key, prefix in (('ka-sensitivity', 'rbKaSens'), ('k-sensitivity', 'rbKSens'), ('x-sensitivity', 'rbXSens'))
}


def literal(option, value):
    return list(bytes.fromhex(VALUES[option.key][value]))


def choice_editor(option, value, *, name='Unknown'):
    tree = editor('Current')
    find(tree, 'etName').set('text', name)
    for key, suffix in CONTROLS[option.key].items():
        find(tree, suffix).set('text', key.title())
        find(tree, suffix).set('checked', str(key == value).lower())
    return tree


def sdk_choice_editor(option, value, *, reveal=False, after=False):
    tree = choice_editor(option, value)
    frame = ET.Element('node', {'package': PACKAGE, 'class': 'android.widget.FrameLayout',
        'resource-id': '', 'text': '', 'content-desc': '', 'bounds': '[0,0][800,1400]',
        'enabled': 'true', 'visible-to-user': 'true', 'checkable': 'false', 'password': 'false'})
    for child in list(tree): frame.append(child); tree.remove(child)
    tree.append(frame)
    for suffix, text in (('rbV4', 'Gen2 (v4.1)'), ('rbUSA', 'USA'), ('rbAdvLogic', 'Adv Logic')):
        find(tree, suffix).set('text', text)
    if reveal:
        scroll = ET.SubElement(frame, 'node', {'package': PACKAGE, 'resource-id': PACKAGE+':id/sv',
            'class': 'android.widget.ScrollView', 'text': '', 'content-desc': '', 'bounds': '[0,229][800,1340]',
            'visible-to-user': 'true', 'enabled': 'true', 'password': 'false', 'scrollable': 'true', 'actions': '4096,8192'})
        for child in list(frame):
            if child is scroll or child.get('resource-id') in {PACKAGE+':id/'+x for x in ('etName', 'rbV4', 'btSave')}: continue
            frame.remove(child); scroll.append(child)
        target = find(tree, CONTROLS[option.key]['relaxed']); scroll.remove(target); scroll.append(target)
        target.attrib.update({'visible-to-user': str(after).lower(), 'actions': '16,16908342', 'password': 'false',
            'bounds': '[479,1304][795,1340]' if after else '[479,1454][795,1340]'})
    return tree


def choice_inventory(option, original, *, collision=None):
    rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
    entries = []
    for row in rows:
        value = collision if row['name'] != GENERATED_KEY and collision else original
        tree = choice_editor(option, value, name=row['name'][:-3])
        if row['name'] != GENERATED_KEY and collision is None:
            find(tree, 'cbMemoLoud').set('checked', 'false')
        entries.append({'catalog_name': row['name'], 'witness': {
            'fields': read_profile_editor(snap(tree), option=option)}})
    model = {**deepcopy(MODEL), 'userBytes': literal(option, original)}
    return rows, admit_sorter_inventory(rows, entries, model, after_catalog=rows, option=option)


def epoch(option, before_value, target_value, *, number=0, before_model=None):
    offset, sequence, tx = number*1000, number*3+1, number*2+1
    model = deepcopy(before_model or {**MODEL, 'userBytes': literal(option, before_value)})
    expected = {**deepcopy(model), 'userBytes': literal(option, target_value)}
    pre = queued_reply(model['userBytes'], offset+120, tx)
    post = queued_reply(expected['userBytes'], offset+245, tx+1)
    events = [{'state': 'session_transport', 'active': True}, command(0x11, (), model, offset+100, sequence),
        pre, accepted_reply(pre, offset+130), command(0x13, expected['userBytes'], expected, offset+205, sequence+1),
        command(0x11, (), expected, offset+240, sequence+2), post, accepted_reply(post, offset+250)]
    def native(label, when, value):
        row = observation(label+'-'+str(offset), offset+when, screen='programming')
        row['foreground_activity'] = PACKAGE+'/.V1SettingsActivity'
        row['fields'] = read_profile_editor(snap(choice_editor(option, value)), option=option)
        return row
    before, source, final = native('before', 160, before_value), native('source', 180, target_value), native('final', 280, target_value)
    control = action(source, target_value)
    control['host_bounds_ns'] = [offset+200, offset+210]
    save = {'package': PACKAGE, 'resource-id': PACKAGE+':id/btSave', 'text': 'SAVE',
        'content-desc': '', 'class': 'android.widget.Button', 'bounds': '[10,20][110,80]'}
    selected = CONTROLS[option.key][target_value]
    context = [{'selector': {'package': PACKAGE, 'resource_id': PACKAGE+':id/'+suffix, 'text': text,
        'visible': True, **({'checked': checked} if checked is not None else {}),
        **({'class_name': 'android.widget.RadioButton', 'enabled': True} if suffix == selected else {})}}
        for suffix, text, checked in (('etName', 'Unknown', None), (selected, target_value.title(), True),
            ('rbV4', 'Gen2 (v4.1)', True), ('rbUSA', 'USA', True), ('rbAdvLogic', 'Adv Logic', True))]
    receipt = control['control_receipt']
    receipt.update(context_validated='true', context_count='5', context_mode='positive_context',
        request_target_base64=base64.b64encode(json.dumps({'path': [save], 'selector': SAVE_TARGET,
            'target_steps': 0, 'checkable_target': False, 'context': context}).encode()).decode())
    for prefix in ('target_', 'anchor_'):
        receipt.update({prefix+k.replace('-', '_'): v for k, v in save.items()})
    control['target'].update(resource_id=PACKAGE+':id/btSave', text='SAVE')
    return events, before, control, [before, source, final], expected


class ChoiceFlow(SaveFlow):
    """Reuse the existing finalizer with three real Owner Save epochs."""
    def __init__(self, directory, option, original='original', *, lost_epoch=None):
        self.root = Path(directory); self.option = option; self.now = 190
        self.calls = []; self.phase = 0; self.lost_epoch = lost_epoch
        self.original_value = original
        self.original = {**deepcopy(MODEL), 'userBytes': literal(option, original)}
        self.schedule = [*other_values(option, original), original]
        self.epochs = []
        before_value, model = original, self.original
        for number, value in enumerate(self.schedule):
            data = epoch(option, before_value, value, number=number, before_model=model)
            self.epochs.append(data); before_value, model = value, data[-1]
        self.rows, self.sorter = choice_inventory(option, original)
        self.runner = SimpleNamespace(directory=self.root,
            replay=SimpleNamespace(events=deepcopy(self.epochs[0][0][:4]), health_problem=lambda: None),
            pump=lambda: None, wait=lambda seconds: None)
        self.driver = SimpleNamespace(directory=self.root/'android', observations=[], actions=[], semantic_click=self.click)
        self.driver.directory.mkdir()
        for data in self.epochs:
            for row in data[3]:
                raw = snap(choice_editor(option, row['fields'][option.field])).raw_xml.encode()
                row.update(ui_xml_path=row['source_id']+'.xml', ui_xml_sha256=hashlib.sha256(raw).hexdigest())
                (self.driver.directory/row['ui_xml_path']).write_bytes(raw)
            data[2]['raw_source']['sha256'] = data[3][1]['ui_xml_sha256']
        self.driver.observations.append(self.epochs[0][1])
        seed = self.root/'jbv1/fixture-original.json'; seed.parent.mkdir(); seed.write_text(json.dumps(self.original))
        self.proof = {'upstream_anchor_index': 1, 'sorter_inventory': self.sorter, 'fixture_source': {
            'selected_model_path': 'jbv1/fixture-original.json', 'selected_model_sha256': hashlib.sha256(seed.read_bytes()).hexdigest()}}
        self.nav = SimpleNamespace(driver=self.driver, option=option, proof=self.proof, save=lambda: None,
            wait=self.wait, reopened=self.reopened, leave_catalog=lambda **kwargs: None,
            catalog=lambda **kwargs: {'fields': {'catalog': self.rows}}, inventory=lambda *args, **kwargs: self.sorter)
        self.initial = {'model': deepcopy(self.original), 'wire': {'baseline_event_index': 1, 'transport_generation': 1}}
        self.logical = {'witness': self.epochs[0][1], 'fields': self.epochs[0][1]['fields'], 'association_witness': None}
        self.owner = Owner(self.runner, self.nav, self.initial, self.rows, self.logical, {'identity': {}}, option=option)

    def click(self, label, selector, **kwargs):
        self.calls.append((label, selector, kwargs))
        if selector.resource_id.rsplit('/', 1)[-1] in CONTROLS[self.option.key].values():
            self.phase += 1; data = self.epochs[self.phase-1]; self.now = 190+(self.phase-1)*1000
            target = data[3][1]['fields'][self.option.field]
            if (selector.resource_id != PACKAGE+':id/'+CONTROLS[self.option.key][target]
                    or selector.text != target.title() or selector.class_name != 'android.widget.RadioButton'
                    or selector.checked is not False or kwargs['expected_checked'] is not False
                    or kwargs['checkable_target'] is not True or kwargs['value'] != target):
                raise AssertionError('radio target lacks its exact different unchecked native identity')
            self.driver.observations.append(data[3][1]); return {'host_bounds_ns': [self.now-20, self.now-15]}
        if not selector.resource_id.endswith('/btSave'): raise AssertionError('unselected input')
        data = self.epochs[self.phase-1]; value = data[3][1]['fields'][self.option.field]
        if kwargs['value'] != value or kwargs['context'][1].resource_id != PACKAGE+':id/'+CONTROLS[self.option.key][value]:
            raise AssertionError('Save did not bind the selected radio')
        if self.phase == 1: self.runner.replay.events = deepcopy(data[0])
        else: self.runner.replay.events.extend(deepcopy(data[0][1:]))
        control = deepcopy(data[2]); self.driver.actions.append(control)
        if self.phase == self.lost_epoch:
            control.update(outcome='error', error_code='uncertain_dispatch')
            for key in ('accepted', 'action_attempted', 'context_validated', 'context_mode', 'context_count'):
                control['control_receipt'].pop(key, None)
            control['control_receipt']['response_admitted'] = False
            raise Incomplete('applied middle choice Save reply lost')
        return control

    def wait(self, expected, label, **kwargs):
        if expected.get('screen') == 'profiles_catalog': return {'fields': {'screen': 'profiles_catalog'}}
        row = self.epochs[self.phase-1][3][1]
        if any(row['fields'].get(key) != value for key, value in expected.items()):
            raise AssertionError('staged complete radio editor mismatch')
        return row

    def reopened(self, label, *, deadline_ns, expected_model):
        data = self.epochs[max(0, self.phase-1)]
        self.now = 300+max(0, self.phase-1)*1000
        final = data[3][-1]
        if final not in self.driver.observations: self.driver.observations.append(final)
        if expected_model != data[-1]: raise AssertionError('independent cold model differs from the actual source')
        return {'wire': {'model': deepcopy(expected_model), 'wire': {
            'baseline_event_index': 5+(self.phase-1)*7, 'transport_generation': 1}},
            'editor': {'witness': final, 'fields': final['fields'], 'association_witness': None},
            'catalog': {'fields': {'screen': 'profiles_catalog', 'catalog': self.rows}}}

    def run(self):
        with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda: self.now):
            change_and_restore_option(self.owner, self.initial, self.logical)
            self.owner.restore()


class ProfileChoiceOptionTests(unittest.TestCase):
    def test_registry_plain_strings_literals_typed_identity_and_boolean_defaults(self):
        self.assertEqual(tuple(CHOICE_OPTIONS), tuple(VALUES))
        for option in SENSITIVITY_OPTIONS:
            self.assertIs(select_option(option.key), option)
            self.assertNotIn(option.key, OPTIONS)
            for value, expected in VALUES[option.key].items():
                self.assertEqual(option.target(MODEL['userBytes'], value), list(bytes.fromhex(expected)))
                self.assertEqual(type(option.value(list(bytes.fromhex(expected)))), str)
                self.assertEqual(option.value(list(bytes.fromhex(expected))), value)
            with self.assertRaises(ValueError): require_option(replace(option))
            changed = option.record(); changed['mapping']['states'][0]['encoding'] = True
            self.assertFalse(record_matches(changed, option))
            for bad in (True, 1, None, 'Full', 'lever', 'off'):
                self.assertFalse(valid_value(option, bad))
                with self.assertRaises(ValueError): option.target(MODEL['userBytes'], bad)
        self.assertIs(select_option('laser'), LASER)
        self.assertEqual(profile_checks()[1], 'jbv1_profile_laser_write')
        with self.assertRaises(ValueError): select_option('auto-mute')
        with self.assertRaises(ValueError): select_option('muted-volume')

    def test_all_three_originals_each_two_other_choices_then_original_real_owner_raw_seal(self):
        for option in SENSITIVITY_OPTIONS:
            for original in VALUES[option.key]:
                with self.subTest(option=option.key, original=original), TemporaryDirectory() as directory:
                    flow = ChoiceFlow(directory, option, original); flow.run()
                    intents = flow.owner.data['intents']
                    self.assertEqual([row['enabled'] for row in intents], flow.schedule)
                    self.assertEqual([row['restoring'] for row in intents], [False, False, True])
                    self.assertEqual([row['target_user_bytes'] for row in intents], [literal(option, value) for value in flow.schedule])
                    self.assertEqual([row['baseline']['baseline_event_index'] for row in intents], [1, 5, 12])
                    for number, intent in enumerate(intents):
                        self.assertEqual(intent['before_model'], flow.original if number == 0 else flow.epochs[number-1][-1])
                        baseline = intent['result']['baseline_readbacks']
                        self.assertTrue(baseline)
                        self.assertTrue(any(row['accepted']['hostMonotonicNs'] <= intent['before_ui']['host_bounds_ns'][0] for row in baseline))
                        self.assertEqual(intent['status'], 'verified')
                    self.assertEqual(flow.owner.current(), flow.original)
                    self.assertEqual(flow.owner.data['restoration'], 'verified')
                    checks = flow.seal()
                    self.assertEqual([row['result'] for row in checks], ['PASS', 'PASS'])
                    self.assertEqual(len(checks[0]['epochs']), 2)
                    self.assertTrue(flow.owner.data['collection_completed'])
                    self.assertEqual(len(flow.calls), 6)

    def test_every_epoch_requires_its_independent_reply_and_fresh_original_editor(self):
        option = SENSITIVITY_OPTIONS[0]
        for number in range(3):
            for fault in ('baseline_reply', 'before_ui', 'final_reply'):
                with self.subTest(number=number, fault=fault):
                    previous = ('full', 'original', 'relaxed')[number]
                    target = ('original', 'relaxed', 'full')[number]
                    data = epoch(option, previous, target)
                    if fault == 'baseline_reply': data[0].pop(3)
                    elif fault == 'final_reply': data[0].pop()
                    else: data[1]['fields'][option.field] = target
                    result = grade_profile_save(*data[:4], original_model={**MODEL, 'userBytes': literal(option, previous)},
                        baseline_event_index=1, receipt_deadline_ns=300, workflow_deadline_ns=400,
                        observed_until_ns=300, save_target=SAVE_TARGET, option=option)
                    self.assertNotEqual(result['result'], 'PASS')

    def test_second_future_target_named_profile_collision_refuses_before_any_input(self):
        for option in SENSITIVITY_OPTIONS:
            original = 'original'; second = other_values(option, original)[1]
            with self.subTest(option=option.key), self.assertRaisesRegex(Incomplete, 'matcher tie'):
                choice_inventory(option, original, collision=second)
        owner = SimpleNamespace(option=SENSITIVITY_OPTIONS[0], change=Mock())
        for value in (True, 0, None, 'Full', 'relaxed'):
            with self.subTest(value=value), self.assertRaises(Incomplete):
                change_and_restore_option(owner, {'model': deepcopy(MODEL)}, {'fields': {owner.option.field: value}})
        owner.change.assert_not_called()

    def test_failed_middle_epoch_original_only_once_recovery_cannot_promote_qualification(self):
        for option in SENSITIVITY_OPTIONS:
            with self.subTest(option=option.key), TemporaryDirectory() as directory:
                flow = ChoiceFlow(directory, option, 'original', lost_epoch=2)
                with patch('jbv1_profiles.time.monotonic_ns', side_effect=lambda: flow.now):
                    with self.assertRaisesRegex(Incomplete, 'middle choice'): change_and_restore_option(flow.owner, flow.initial, flow.logical)
                    flow.owner.restore(); flow.owner.restore()
                self.assertEqual([row['enabled'] for row in flow.owner.data['intents']], flow.schedule)
                self.assertEqual([row['restoring'] for row in flow.owner.data['intents']], [False, False, True])
                self.assertEqual(flow.owner.current(), flow.original)
                self.assertEqual(flow.owner.data['restoration'], 'verified')
                self.assertEqual(len(flow.calls), 6)
                self.assertEqual(flow.owner.data['intents'][1]['status'], 'not_verified')
                with self.assertRaises(Incomplete): flow.seal()
                self.assertFalse(flow.owner.data['collection_completed'])

    def test_finalizer_requires_third_original_epoch_and_exact_declared_order(self):
        for fault in ('missing_original', 'missing_middle', 'restoring_flag', 'value_order'):
            with self.subTest(fault=fault), TemporaryDirectory() as directory:
                flow = ChoiceFlow(directory, SENSITIVITY_OPTIONS[0]); flow.run()
                if fault == 'missing_original': flow.owner.data['intents'].pop()
                elif fault == 'missing_middle': flow.owner.data['intents'].pop(1)
                elif fault == 'restoring_flag': flow.owner.data['intents'][1]['restoring'] = True
                else: flow.owner.data['intents'][1]['enabled'] = flow.owner.data['intents'][0]['enabled']
                with self.assertRaises(Incomplete): flow.seal()
                self.assertFalse(flow.owner.data['collection_completed'])

    def test_foreign_model_reserved_start_or_wrong_native_save_context_cannot_qualify(self):
        for option in SENSITIVITY_OPTIONS:
            reserved = deepcopy(MODEL['userBytes']); reserved[option.choice.byte_index] &= ~option.choice.mask
            with self.subTest(option=option.key), self.assertRaises(ValueError): option.value(reserved)
            with TemporaryDirectory() as directory:
                flow = ChoiceFlow(directory, option)
                flow.runner.replay.events.append(command(0x11, (), {**flow.original, 'mainVolume': 3}, 150, 2))
                with self.assertRaises(Incomplete): flow.change(flow.initial, flow.logical, flow.schedule[0])
                self.assertEqual(flow.calls, [])
            for fault in ('checked', 'class', 'caption', 'foreign_radio', 'missing'):
                data = epoch(option, 'original', 'relaxed'); receipt = data[2]['control_receipt']
                payload = json.loads(base64.b64decode(receipt['request_target_base64']))
                selector = payload['context'][1]['selector']
                if fault == 'checked': selector['checked'] = False
                elif fault == 'class': selector['class_name'] = 'android.widget.CheckBox'
                elif fault == 'caption': selector['text'] = ''
                elif fault == 'foreign_radio': selector['resource_id'] = PACKAGE+':id/rbMvLever'
                else: payload['context'].pop()
                receipt['request_target_base64'] = base64.b64encode(json.dumps(payload).encode()).decode()
                self.assertFalse(_save_context(data[2], 'relaxed', 3, option=option))

    def test_actual_driver_sdk_radio_target_and_five_positive_save_guards(self):
        for option in SENSITIVITY_OPTIONS:
            for route in ('radio', 'save', 'hidden_radio', 'hidden_save_anchor'):
                with self.subTest(option=option.key, route=route), TemporaryDirectory() as directory:
                    value = 'original' if 'radio' in route else 'relaxed'
                    tree = sdk_choice_editor(option, value)
                    if route == 'hidden_radio': find(tree, CONTROLS[option.key]['relaxed']).set('visible-to-user', 'false')
                    if route == 'hidden_save_anchor': find(tree, 'rbUSA').set('visible-to-user', 'false')
                    fake = FakeAdb(); fake.xml = ET.tostring(tree, encoding='unicode')
                    fake.foregrounds = ['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                    fake.uptimes = ['20.00 0', '20.25 0', '20.25 0', '20.50 0']
                    device = AndroidDevice('test-device', runner=fake, observation_backend='observer', observer_apk_sha256='a'*64)
                    driver = Jbv1Driver(device, Path(directory)/'android', session_id='choice', package=PACKAGE,
                        read_fields=lambda s: read_profile_editor(s, option=option))
                    nav = ProfileNavigation(driver, option=option)
                    def dispatch():
                        return nav.stage_option('original', target_value='relaxed') if 'radio' in route else nav.save(
                            read_profile_editor(SimpleNamespace(raw_xml=fake.xml, foreground_activity=PACKAGE+'/.V1SettingsActivity'), option=option))
                    if route.startswith('hidden'):
                        with self.assertRaises(AndroidError): dispatch()
                    else:
                        record = dispatch()
                        self.assertTrue(record['control_receipt']['accepted'])
                        self.assertIn('raw_control_response', record)
                        payload = json.loads(base64.b64decode(record['control_receipt']['request_target_base64']))
                        if route == 'radio':
                            self.assertEqual(payload['selector']['resource_id'], PACKAGE+':id/'+CONTROLS[option.key]['relaxed'])
                            self.assertIs(payload['expected_checked'], False); self.assertTrue(payload['checkable_target'])
                        else:
                            self.assertTrue(_save_context(record, 'relaxed', 3, option=option))
                            self.assertEqual(len(payload['context']), 5)
                            self.assertIs(payload['context'][1]['selector']['checked'], True)
                    self.assertEqual(len([row for row in fake.calls if row[0][-1:] == [CONTROL_COMPONENT]]), 0 if route.startswith('hidden') else 1)

    def test_actual_nonblank_radio_reveal_preserves_all45_and_blocks_value_after_changed_body(self):
        for option in SENSITIVITY_OPTIONS:
            for changed in (False, True):
                with self.subTest(option=option.key, changed=changed), TemporaryDirectory() as directory:
                    fake = ShowFake(checked=False, cls='android.widget.RadioButton')
                    fake.xml = ET.tostring(sdk_choice_editor(option, 'original', reveal=True), encoding='unicode')
                    after = sdk_choice_editor(option, 'original', reveal=True, after=True)
                    if changed: find(after, 'etName').set('text', 'Other')
                    fake.after_xml = ET.tostring(after, encoding='unicode')
                    fake.foregrounds = ['mResumedActivity: ActivityRecord{abc u0 '+PACKAGE+'/.V1SettingsActivity t10}']
                    device = AndroidDevice('test-device', runner=fake, observation_backend='observer', observer_apk_sha256='a'*64)
                    driver = Jbv1Driver(device, Path(directory)/'android', session_id='choice-reveal', package=PACKAGE,
                        read_fields=lambda ui: read_profile_editor(ui, option=option))
                    nav = ProfileNavigation(driver, option=option)
                    fields = read_profile_editor(SimpleNamespace(raw_xml=fake.xml, foreground_activity=PACKAGE+'/.V1SettingsActivity'), option=option)
                    if changed:
                        with self.assertRaises(AndroidError):
                            nav.ensure_visible(fields, 'original', target_value='relaxed')
                            nav.stage_option('original', target_value='relaxed')
                        record = driver.actions[0]
                        self.assertNotEqual(record['control_receipt'].get('show_readback_verified'), True)
                        self.assertEqual((driver.directory/record['raw_show_after_xml']['path']).read_text(), fake.after_xml)
                    else:
                        record = nav.ensure_visible(fields, 'original', target_value='relaxed')
                        self.assertTrue(record['control_receipt']['show_readback_verified'])
                        self.assertEqual(record['control_receipt']['show_checked_count'], 45)
                        raw = (driver.directory/record['after_source']['path']).read_bytes()
                        actual = read_profile_editor(SimpleNamespace(raw_xml=raw,
                            foreground_activity=PACKAGE+'/.V1SettingsActivity'), option=option)
                        self.assertEqual(actual['checked'], fields['checked'])
                    payload = json.loads(base64.b64decode(record['control_receipt']['request_target_base64']))
                    self.assertEqual(payload['selector']['text'], 'Relaxed')
                    self.assertEqual(payload['selector']['class_name'], 'android.widget.RadioButton')
                    self.assertIs(payload['expected_checked'], False)
                    self.assertTrue(record['control_receipt']['response_admitted'])
                    self.assertEqual(record['control_receipt']['action_id'], '16908342')
                    self.assertEqual(len(controls(fake)), 1)
                    self.assertEqual(len(driver.actions), 1)
                    self.assertEqual(driver.device.snapshot.__func__, AndroidDevice.snapshot)


if __name__ == '__main__': unittest.main()
