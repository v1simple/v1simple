"""One authenticated zero-input SET_TEXT refusal, with the real durable Driver."""

import base64
from copy import deepcopy
from dataclasses import replace
import hashlib
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET

REPO = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(REPO / 'scripts/bench'), str(REPO / 'scripts')]
import android
import jbv1
import jbv1_sweep_editor as editor
import jbv1_sweep_writes as subject
from behavior_state import Incomplete
from test_jbv1_sweep_writes import MODEL, xml_editor, node


class Device:
    observation_backend = 'observer'
    observer_apk_sha256 = 'a' * 64
    timeout_s = 5

    def __init__(self):
        self.now = 1_000_000_000
        self.root = xml_editor()
        self.calls = 0
        self.errors = []
        self.on_error = lambda error: None
        self.on_refresh = lambda snapshot: snapshot
        self.failures = 1

    def snapshot(self, **_):
        self.now += 10_000_000
        raw = ET.tostring(self.root, encoding='unicode')
        return self.on_refresh(android.UiSnapshot(
            android.parse_ui(raw), raw, self.now, self.now + 1,
            1, 1.001, editor.EDITOR_ACTIVITY, 'boot', observation_backend='observer',
            observer_apk_sha256=self.observer_apk_sha256,
            observer_protocol='1', observer_version=android.OBSERVER_VERSION))

    @staticmethod
    def describe(n):
        return {k: n.attributes.get(k, '') for k in
                ('package', 'resource-id', 'text', 'content-desc', 'class', 'bounds')}

    def semantic_set_text(self, selector, *, text, context):
        self.calls += 1
        snapshot = self.snapshot()
        anchor = snapshot.select_unique(selector)
        payload = dict(path=[self.describe(anchor)], selector={k:v for k,v in vars(selector).items() if v is not None},
            target_steps=0, clickable_ancestor=False, expected_checked=None, guard_steps=None,
            guard=None, value=None, range=None, checkable_target=False, choice_parent=None,
            replacement_text=text, context=[dict(
                selector={k:v for k,v in vars(s).items() if v is not None},
                description=self.describe(snapshot.select_unique(s)), checkable=False, checked=False) for s in context])
        fields = dict(accepted='unknown', action_attempted='false', action_end_ns='0', action_id='2097152',
            action_start_ns='0', before_ns='0', context_count='3', context_mode='positive_context',
            context_validated='false', control_action='set_text', control_error='target_not_unique',
            control_protocol='4', control_version=android.OBSERVER_VERSION, device_start_ns='100',device_end_ns='200',
            request=f'{self.calls:032x}', requested_text_base64=base64.b64encode(text.encode()).decode(),
            set_text_cache_clear_count='1', target_base64='')
        receipt = dict(fields, response_admitted=True, input_method='semantic_set_text',
            observer_apk_sha256=self.observer_apk_sha256, request_target_base64=base64.b64encode(json.dumps(payload).encode()).decode(),
            target_steps=0, target_role='anchor', requested_text=text)
        self.now += 10_000_000
        if self.calls <= self.failures:
            raw = ''.join(f'INSTRUMENTATION_RESULT: {k}={v}\n' for k,v in fields.items()) + 'INSTRUMENTATION_CODE: 0\n'
            error = android.AndroidControlError('controller_rejected_or_uncertain', receipt,
                host_start_ns=self.now, host_end_ns=self.now + 1, snapshot=snapshot, node=anchor, raw_control_response=raw)
            self.on_error(error)
            self.errors.append(error)
            raise error
        node(self.root, 'etUpper2').set('text', text)
        return android.ActionResult(self.now,self.now+1,snapshot,anchor,input_method='semantic_set_text',
            control_receipt=dict(response_admitted=True,action_attempted=True,accepted=True))


class ReadmissionTests(unittest.TestCase):
    def setup_owner(self, root):
        device = Device()
        driver = jbv1.Jbv1Driver(device, root / 'android', session_id='session',package=subject.PACKAGE,read_fields=editor.read_fields)
        before = driver.observe('before_editor')
        owner = subject.Owner.__new__(subject.Owner)
        model = deepcopy(MODEL)
        model['userBytes'][1] &= ~8
        owner.original = deepcopy(MODEL)
        owner.runner = SimpleNamespace(replay=SimpleNamespace(events=[]))
        owner.driver = driver
        owner.data = dict(intents=[], original_catalog=[])
        owner.current = Mock(return_value=model)
        owner.save = Mock()
        intent = owner._intent('write',model,deadline_ns=device.now+90_000_000_000)
        target = deepcopy(model['sweepDefinitions'])
        target[1]['upperMHz'] = 34300
        return owner,device,before,intent,target

    def call(self, owner, before, intent, target):
        with patch.object(subject.time,'monotonic_ns', side_effect=lambda:owner.driver.device.now):
            return owner._set_upper(intent,before,before['fields']['sweep_editor'],target)

    def test_refused_call_is_durable_then_one_fresh_admission_and_actual_new_text(self):
        with TemporaryDirectory() as directory:
            owner,device,before,intent,target=self.setup_owner(Path(directory))
            action=self.call(owner,before,intent,target)
            self.assertEqual(device.calls,2)
            self.assertEqual(len(owner.driver.actions),2)
            self.assertEqual(intent['text_input_admission']['attempts'][0]['action']['outcome'],'error')
            self.assertTrue(intent['text_input_admission']['refresh_used'])
            self.assertEqual(intent['text_input_admission']['original_deadline_ns'],intent['deadline_ns'])
            self.assertGreater(intent['text_input_admission']['refresh']['host_bounds_ns'][0],owner.driver.actions[0]['host_bounds_ns'][1])
            self.assertEqual(action['value'],'34.300')
            self.assertEqual(owner.driver.observe('actual_after')['fields']['sweep_ranges'],target)
            self.assertGreaterEqual(owner.save.call_count,6)

    def test_attempted_uncertain_incomplete_foreign_or_changed_native_result_is_terminal(self):
        for cause in ('attempted','accepted','timestamp','unadmitted','uncertain','wrong_error','helper','request',
                      'wrong_text','raw_reply','duplicate_reply','missing_reply','changed_body','generation'):
            with self.subTest(cause=cause),TemporaryDirectory() as directory:
                owner,device,before,intent,target=self.setup_owner(Path(directory))
                def corrupt(error):
                    receipt=dict(error.control_receipt)
                    if cause=='attempted': receipt['action_attempted']='true'
                    elif cause=='accepted': receipt['accepted']='false'
                    elif cause=='timestamp': receipt['action_start_ns']='101'
                    elif cause=='unadmitted': receipt['response_admitted']=False
                    elif cause=='uncertain': error.code='uncertain_dispatch'
                    elif cause=='wrong_error': receipt['control_error']='target_changed'
                    elif cause=='helper': receipt['observer_apk_sha256']='b'*64
                    elif cause=='request': receipt['request']='c'*32
                    elif cause=='wrong_text': receipt['requested_text']='34.400'
                    elif cause=='raw_reply': error.raw_control_response='INSTRUMENTATION_CODE: 0\n'
                    elif cause=='raw_source': error.snapshot=replace(error.snapshot,raw_xml=error.snapshot.raw_xml+' ')
                    elif cause=='duplicate_reply': error.raw_control_response+='INSTRUMENTATION_RESULT: accepted=unknown\n'
                    elif cause=='missing_reply': error.raw_control_response=None
                    elif cause=='changed_body':
                        changed=ET.fromstring(error.snapshot.raw_xml);node(changed,'etUpper6').set('text','1.000')
                        error.snapshot=replace(error.snapshot,raw_xml=ET.tostring(changed,encoding='unicode'))
                    elif cause=='generation': error.snapshot=replace(error.snapshot,boot_id='other')
                    error.control_receipt=receipt
                device.on_error=corrupt
                with self.assertRaises((android.AndroidError,Incomplete)):
                    self.call(owner,before,intent,target)
                self.assertEqual(device.calls,1)
                self.assertEqual(len(intent['text_input_admission']['attempts']),1)

    def test_second_refusal_never_starts_a_third_call(self):
        with TemporaryDirectory() as directory:
            owner,device,before,intent,target=self.setup_owner(Path(directory))
            device.failures=3
            with self.assertRaises(android.AndroidControlError):self.call(owner,before,intent,target)
            self.assertEqual(device.calls,2)
            self.assertEqual(len(intent['text_input_admission']['attempts']),2)

    def test_changed_stale_foreign_hash_or_late_refresh_refuses_before_second_input(self):
        for cause in ('body','name','stale','boot','helper','deadline','no_timeout_budget','xml_hash','source_write','model'):
            with self.subTest(cause=cause),TemporaryDirectory() as directory:
                owner,device,before,intent,target=self.setup_owner(Path(directory))
                original=owner.driver.observe
                def refresh(label,**kw):
                    if cause=='body':node(device.root,'etUpper1').set('text','24.160')
                    elif cause=='name':node(device.root,'etName').set('text','Other')
                    row=original(label,**kw)
                    if cause=='stale':row['host_bounds_ns']=[1,2]
                    elif cause=='boot':row['boot_id']='other'
                    elif cause=='helper':row['observer_apk_sha256']='b'*64
                    elif cause=='deadline':row['host_bounds_ns']=[intent['deadline_ns']+1,intent['deadline_ns']+2]
                    elif cause=='no_timeout_budget':device.now=intent['deadline_ns']-1
                    elif cause=='xml_hash':row['ui_xml_sha256']='b'*64
                    elif cause=='source_write':owner.runner.replay.events.append({'state':'detector_command','commandID':0x15})
                    elif cause=='model':owner.current.return_value=deepcopy(MODEL)
                    return row
                owner.driver.observe=refresh
                with self.assertRaises(Incomplete):self.call(owner,before,intent,target)
                self.assertEqual(device.calls,1)

    def test_no_readmission_or_first_input_when_original_sdk_budget_cannot_fit(self):
        with TemporaryDirectory() as directory:
            owner,device,before,intent,target=self.setup_owner(Path(directory))
            intent['deadline_ns']=device.now+int(device.timeout_s*1e9)
            with self.assertRaises(Incomplete):self.call(owner,before,intent,target)
            self.assertEqual(device.calls,0)

    def test_recorded_source_or_receipt_hash_drift_and_consumed_intent_refuse(self):
        for cause in ('source_hash','response_hash','nonmember','duplicate_member','consumed'):
            with self.subTest(cause=cause),TemporaryDirectory() as directory:
                owner,device,before,intent,target=self.setup_owner(Path(directory))
                record=owner.driver._record_action
                def changed(*a,**kw):
                    action=record(*a,**kw)
                    if cause=='source_hash':action['raw_source']['sha256']='b'*64
                    elif cause=='response_hash':action['raw_control_response']['sha256']='b'*64
                    elif cause=='nonmember':owner.driver.observations.pop()
                    elif cause=='duplicate_member':owner.driver.observations.append(deepcopy(owner.driver.observations[-1]))
                    return action
                owner.driver._record_action=changed
                if cause=='consumed':intent['text_input_admission']={'attempts':[{}]}
                with self.assertRaises((android.AndroidError,Incomplete)):self.call(owner,before,intent,target)
                self.assertEqual(device.calls,0 if cause=='consumed' else 1)

    def test_owner_write_success_continues_through_one_save_commit_and_fresh_readback(self):
        from test_jbv1_programming_contract import accepted_reply
        from test_jbv1_sweep_contract import response
        with TemporaryDirectory() as directory:
            owner,device,before,_,target=self.setup_owner(Path(directory))
            owner.data['intents']=[]
            owner.batch_positions={}
            owner.pending_uncommitted=False
            original=deepcopy(owner.current.return_value)
            main={'witness':{},'wire':{'baseline_event_index':0}}
            current_table={'fields':{'screen':'current_sweeps','current_sweeps':target}}
            owner.navigation=SimpleNamespace(reconnect=Mock(return_value=main),sweep_baseline=Mock(return_value=main),
                catalog=Mock(return_value={'fields':{'screen':'sweeps_catalog','catalog':[]}}),
                editor_open=Mock(return_value=before),leave_catalog=Mock(),show_current=Mock(return_value=current_table))
            def wait(expected,label,**kw):
                if label=='sweep_text_readback':
                    row=owner.driver.observe(label,deadline_ns=kw['deadline_ns'])
                    self.assertEqual(row['fields']['sweep_ranges'],target)
                    return row
                self.assertEqual(label,'owned_sweep_saved')
                return {'fields':{'screen':'sweeps_catalog','catalog':[]}}
            owner.navigation.wait=wait
            def click(selector,**kw):
                snapshot=device.snapshot();anchor=snapshot.select_unique(selector)
                self.assertEqual(device.calls,2)
                self.assertEqual(editor.read_fields(snapshot)['sweep_ranges'],target)
                current=deepcopy(original);current['sweepDefinitions']=deepcopy(target)
                owner.current.return_value=current
                owner.batch_positions[owner.data['intents'][-1]['id']]=6
                reply=response(0x21,[0],device.now+1,1)
                owner.runner.replay.events.extend([reply,accepted_reply(reply,device.now+2)])
                return android.ActionResult(device.now+1,device.now+2,snapshot,anchor,input_method='semantic_click',
                    control_receipt=dict(response_admitted=True,action_attempted=True,accepted=True))
            device.semantic_click=Mock(side_effect=click)
            original_start=device.now
            with patch.object(subject.time,'monotonic_ns',side_effect=lambda:device.now),patch.object(subject,'_pump'),\
                    patch.object(subject,'grade_sweep_write',return_value={'result':'PASS'}) as grade:
                self.assertEqual(owner.write(target),main)
            device.semantic_click.assert_called_once()
            owner.navigation.show_current.assert_called_once_with(deadline_ns=original_start+90_000_000_000)
            self.assertEqual(owner.navigation.reconnect.call_count,2)
            self.assertEqual(grade.call_args.kwargs['deadline_ns'],original_start+90_000_000_000)
            self.assertEqual(grade.call_args.kwargs['original_model'],original)
            self.assertEqual(owner.data['intents'][0]['status'],'verified')

    def test_owner_write_reaches_save_only_after_fresh_staged_body_and_keeps_original_deadline(self):
        class SaveReached(Exception):pass
        for refused in (False,True):
            with self.subTest(second_refused=refused),TemporaryDirectory() as directory:
                owner,device,before,_,target=self.setup_owner(Path(directory))
                owner.data['intents']=[]
                owner.batch_positions={}
                owner.pending_uncommitted=False
                device.failures=2 if refused else 1
                model=owner.current.return_value
                main={'witness':{},'wire':{'baseline_event_index':0}}
                owner.navigation=SimpleNamespace(reconnect=Mock(return_value=main),sweep_baseline=Mock(return_value=main),
                    catalog=Mock(return_value={'fields':{'screen':'sweeps_catalog','catalog':[]}}),editor_open=Mock(return_value=before))
                def wait(expected,label,**kw):
                    self.assertEqual(label,'sweep_text_readback')
                    row=owner.driver.observe(label,deadline_ns=kw['deadline_ns'])
                    self.assertEqual(row['fields']['sweep_ranges'],target)
                    return row
                owner.navigation.wait=wait
                owner._capture_action=Mock(side_effect=SaveReached)
                original=device.now
                with patch.object(subject.time,'monotonic_ns',side_effect=lambda:device.now):
                    with self.assertRaises(android.AndroidControlError if refused else SaveReached):owner.write(target)
                if refused:owner._capture_action.assert_not_called()
                else:owner._capture_action.assert_called_once()
                self.assertEqual(owner.data['intents'][0]['deadline_ns'],original+90_000_000_000)
                self.assertEqual(owner.current.return_value,model)


if __name__=='__main__':unittest.main()
