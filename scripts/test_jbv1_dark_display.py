"""Portable controls for selected display power and preserving failure paths."""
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
from unittest.mock import Mock,patch
import xml.etree.ElementTree as ET

ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/'scripts/bench'),str(ROOT/'scripts')]
import jbv1_dark_display as case
import android
import jbv1 as j
from behavior_state import Incomplete,BehaviorFailure
from test_jbv1_controls import command,MODEL as M
from test_jbv1_programming_contract import accepted_reply

MODEL=deepcopy(M)
MODEL.update(mode=0x38,mainVolume=4,mutedVolume=0,savedMainVolume=4,savedMutedVolume=0)
BINDING={'session_id':'dark-session','boot_id':'boot','observer_apk_sha256':'b'*64}


def xml(popup=True,*,close=False):
    root=ET.Element('hierarchy')
    def add(suffix,text='',cls='android.widget.TextView',parent=root,**attrs):
        return ET.SubElement(parent,'node',dict(package=j.PACKAGE,**{'resource-id':j.PACKAGE+':id/'+suffix,
            'text':text,'content-desc':'','class':cls,'bounds':'[10,10][100,100]','visible-to-user':'true',
            'enabled':'true','clickable':'true','checkable':'false','checked':'false','actions':'16',**attrs}))
    if popup:
        add('ivDisplay',cls='android.widget.ImageView')
        for suffix,text in zip(case.POPUP_IDS,('AUTO','AUTO\nINVERSE','SENSOR')):add(suffix,text)
        if close:add('tvClose','CLOSE')
    else:
        toolbar=add('toolbar');add('title','V1 display panel',parent=toolbar)
        recycler=add('recycler_view');row=add('row',parent=recycler)
        title=add('title','V1 display mode',parent=row);title.set('resource-id','android:id/title')
        summary=add('summary','NO ACTION',parent=row);summary.set('resource-id','android:id/summary')
        row=add('row2',parent=recycler)
        title=add('title','Bluetooth LED always on',parent=row);title.set('resource-id','android:id/title')
        add('switch',parent=row,**{'checkable':'true','checked':'true'})
    return ET.tostring(root,encoding='unicode')


def observation(source,when,popup=True):
    raw=xml(popup)
    snap=android.UiSnapshot(android.parse_ui(raw),raw,when,when+10,1,1.1,j.PACKAGE+'/.V1Screen' if popup else j.PACKAGE+'/.SettingsActivity',
        BINDING['boot_id'],observation_backend='observer',observer_apk_sha256=BINDING['observer_apk_sha256'])
    record=j.observation_record(snap,session_id=BINDING['session_id'],source_id=source,fields=case.read_fields(snap))
    return record


def main_snapshot(when=130):
    root=ET.fromstring(xml())
    for node in list(root):
        if not node.get('resource-id','').endswith('/ivDisplay'):root.remove(node)
        else:node.set('bounds','[1,1][20,20]')
    for suffix,text in (('tvJBV1info','2026.11.04 synthetic v4.1038'),('tvV1C','GN2'),('tvStatus','1'),
        ('tvStatus2','L'),('tvPriorityFrequency','34.700'),('tvPriorityBand','Ka band')):
        ET.SubElement(root,'node',{'package':j.PACKAGE,'resource-id':j.PACKAGE+':id/'+suffix,'text':text,
            'bounds':'[30,30][100,60]','visible-to-user':'true'})
    raw=ET.tostring(root,encoding='unicode')
    snap=android.UiSnapshot(android.parse_ui(raw),raw,when,when+10,1,1.1,j.PACKAGE+'/.V1Screen',
        BINDING['boot_id'],observation_backend='observer',observer_apk_sha256=BINDING['observer_apk_sha256'])
    return snap


def main_observation(when=130):
    snap=main_snapshot(when)
    return j.observation_record(snap,session_id=BINDING['session_id'],source_id='main',fields=case.read_fields(snap))


def action(source,when):
    fields=source['fields'];attrs=fields['display_icon']['attributes'];desc=lambda a:{k:a.get(k,'') for k in ('package','resource-id','text','content-desc','class','bounds')}
    receipt={'control_action':'click','action_id':'16','boot_id':BINDING['boot_id'],'observer_apk_sha256':BINDING['observer_apk_sha256'],
        'accepted':True,'action_attempted':True,'response_admitted':True}
    for prefix in ('anchor_','target_'):
        receipt.update({prefix+k.replace('-','_'):v for k,v in desc(attrs).items()})
    payload={'path':[desc(attrs)],'selector':{k:v for k,v in vars(case.ICON).items() if v is not None},
        'target_steps':0,'clickable_ancestor':False,'checkable_target':False,
        'context':[]}
    receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
    return {**{k:BINDING[k] for k in ('session_id','boot_id')},'input_method':'semantic_click','control_receipt':receipt,
        'host_bounds_ns':[when,when+10],'source_id':source['source_id'],'target':{'resource_id':case.ICON.resource_id,
        'text':'','content_desc':'','bounds':[10,10,100,100]},'raw_source':{'sha256':source['ui_xml_sha256'],
            'host_bounds_ns':source['host_bounds_ns'],'boot_id':source['boot_id'],'foreground_activity':source['foreground_activity']}}


def display(on,when,sequence):
    # Independent literal shipping Ka6/L/current4/0 frame; toggle only aux0 08.
    raw=bytearray.fromhex('AAD8EA310906063F22220C0C40')
    if not on:raw[10]&=~8
    raw.extend((sum(raw)%256,0xAB))
    row={'state':'notification_requested','characteristic':'B2CE','hostMonotonicNs':when,'globalTxSequence':sequence,
        'payloadHex':raw.hex().upper(),'payloadSha256':hashlib.sha256(raw).hexdigest(),'payloadFnv1a32':case._fnv(raw)}
    return [row,accepted_reply(row,when+5)]


def cmd(ident,data,when,seq):
    row=command(ident,data,MODEL,when,seq);row.update(completingCharacteristic='B6D4',transportGeneration=0);return row


def fixture():
    before=observation('before',150);after=observation('after',260)
    control=action(before,200)
    events=[{'state':'session_transport','active':True},cmd(1,[],100,1),*display(True,120,1),
            cmd(0x32,[1],205,2),*display(False,230,2)]
    baseline=case.feedback(events,after_ns=1,before_ns=199,on=True)[-1]
    intent={'on':False,'command_id':0x32,'before':before,'action':control,'baseline':case.evidence_pair(baseline),
        'start_ns':190,'deadline_ns':400,'closed_ns':280,'ui_source_id':'after'}
    main=main_observation()
    intent.update(main_source=main,popup_guard={'kind':'ordinary_semantic_click_with_host_popup_guard',
        'snapshot_calls':1,'fields':before['fields'],'raw_source':{'sha256':before['ui_xml_sha256'],'host_bounds_ns':before['host_bounds_ns']}})
    return events,intent,[main,before,after]


class DarkContractTests(unittest.TestCase):
    def test_actual_off_frame_uses_aux08_and_never_supplies_app_ui_value(self):
        events,intent,records=fixture()
        report=case.grade_control(events,intent,records,BINDING,MODEL,end_index=len(events),closed_ns=280)
        self.assertEqual(report['result'],'PASS')
        self.assertEqual(report['app_ui_result'],'INCOMPLETE')
        self.assertIsNone(records[-1]['fields']['display_ui_on'])
        json.dumps(report)
        self.assertEqual(case.source_history(events,MODEL,[intent],records,BINDING)['callbacks'],2)

    def test_actual_on_and_bad_source_command_controls(self):
        events,intent,records=fixture()
        events[2:4]=display(False,120,1)
        events[4]=cmd(0x33,[],205,2)
        events[5:]=display(True,230,2)
        intent.update(on=True,command_id=0x33,baseline=case.evidence_pair(case.feedback(events,after_ns=1,before_ns=199,on=False)[-1]))
        self.assertEqual(case.grade_control(events,intent,records,BINDING,MODEL,end_index=len(events),closed_ns=280)['result'],'PASS')
        for cause in ('rejected','payload','predates'):
            bad=deepcopy(events)
            if cause=='rejected':bad[4]['accepted']=False
            elif cause=='payload':bad[4]=cmd(0x33,[0],205,2)
            else:bad[4]['hostMonotonicNs']=195
            with self.subTest(cause=cause),self.assertRaises(Incomplete):
                case.grade_control(bad,intent,records,BINDING,MODEL,end_index=len(bad),closed_ns=280)

    def test_missing_wrong_late_or_reordered_feedback_refuses(self):
        for cause in ('missing','wrong_power','initialized_only_wrong','mode','volume','strength','muted','bad_checksum','unpaired','hash','late','cached_ui','closed_tail','later_wrong_power'):
            with self.subTest(cause=cause):
                events,intent,records=fixture()
                if cause=='missing':events=events[:5]
                elif cause=='unpaired':events.pop(5)
                elif cause=='late':events[-1]['hostMonotonicNs']=281
                elif cause=='cached_ui':records[-1]['host_bounds_ns']=[210,220]
                elif cause=='closed_tail':events.append(cmd(1,[],270,3))
                elif cause=='later_wrong_power':events.extend(display(True,270,3))
                elif cause=='hash':events[-1]['payloadSha256']='a'*64
                else:
                    raw=bytearray.fromhex(events[-1]['payloadHex'])
                    if cause=='wrong_power':raw[10]|=8
                    elif cause=='initialized_only_wrong':raw[10]=8
                    elif cause=='mode':raw[11]=4
                    elif cause=='volume':raw[12]=0x50
                    elif cause=='strength':raw[8]=0x02
                    elif cause=='muted':raw[10]|=1
                    if cause=='bad_checksum':raw[-2]^=1
                    else:raw[-2]=sum(raw[:-2])%256
                    for row in events[-2:]:row.update(payloadHex=raw.hex().upper(),payloadSha256=hashlib.sha256(raw).hexdigest(),payloadFnv1a32=case._fnv(raw))
                with self.assertRaises(Incomplete):case.grade_control(events,intent,records,BINDING,MODEL,end_index=7 if cause=='closed_tail' else len(events),closed_ns=280)

    def test_native_popup_source_context_request_or_identity_cannot_be_reused(self):
        for cause in ('session','boot','helper','raw_hash','accepted','missing_source','duplicate_source','context','bounds','outside_epoch'):
            with self.subTest(cause=cause):
                events,intent,records=fixture();action=intent['action'];receipt=action['control_receipt']
                if cause=='session':action['session_id']='other'
                elif cause=='boot':action['boot_id']='other'
                elif cause=='helper':receipt['observer_apk_sha256']='c'*64
                elif cause=='raw_hash':action['raw_source']['sha256']='c'*64
                elif cause=='accepted':receipt['accepted']=False
                elif cause=='missing_source':records.pop(1)
                elif cause=='duplicate_source':records.insert(1,deepcopy(records[1]))
                elif cause in ('context','bounds'):
                    payload=json.loads(base64.b64decode(receipt['request_target_base64']))
                    if cause=='context':payload['context']=[{'selector':{'text':'OTHER'}}]
                    else:payload['path'][0]['bounds']='[1,1][2,2]'
                    receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
                else:intent['start_ns']=201
                with self.assertRaises(Incomplete):case.action_bound(intent,records,BINDING)

    def test_only_exact_owned32_and33_can_change_transient_power(self):
        for cause in ('volume','model','generation','retirement','duplicate_sequence','unowned_off','accessory_mutation','late_callback'):
            with self.subTest(cause=cause):
                events,intent,records=fixture()
                if cause=='volume':events[4]=cmd(0x39,[0xF1,5],205,2)
                elif cause=='model':events[4]['modelState']['savedMainVolume']=5
                elif cause=='generation':events[4]['transportGeneration']=2
                elif cause=='retirement':events.insert(4,{'state':'session_transport','active':False})
                elif cause=='duplicate_sequence':events[4]['commandSequence']=1
                elif cause=='unowned_off':events[4]['hostMonotonicNs']=401
                elif cause=='accessory_mutation':events[4]['commandHex']='AAD0E632010092AB'
                else:
                    events.extend([{'state':'stopping','sessionTransportActive':True},cmd(1,[],300,3),{'state':'stopped'}])
                with self.assertRaises((Incomplete,BehaviorFailure)):
                    case.source_history(events,MODEL,[intent],records,BINDING,final=cause=='late_callback')

    def test_final_boundary_and_unaccepted_queue_are_not_a_completed_source(self):
        events,intent,records=fixture()
        final=events+[{'state':'stopping','sessionTransportActive':True},{'state':'session_transport','active':False},{'state':'stopped'}]
        self.assertTrue(case.source_history(final,MODEL,[intent],records,BINDING,final=True)['full_model_original'])
        for bad in (final[:-1],final+[{'state':'stopped'}],events[:-1]+final[-3:]):
            with self.assertRaises(Incomplete):case.source_history(bad,MODEL,[intent],records,BINDING,final=True)

    def test_lost_native_reply_can_own_cleanup_effect_but_cannot_qualify_input(self):
        events,intent,records=fixture();action=intent['action']
        action.update(outcome='error',error_code='uncertain_dispatch')
        receipt=action['control_receipt'];receipt['response_admitted']=False
        receipt.pop('accepted');receipt.pop('action_attempted')
        self.assertIs(case.action_bound(intent,records,BINDING,cleanup_only=True),action)
        self.assertTrue(case.source_history(events,MODEL,[intent],records,BINDING)['full_model_original'])
        with self.assertRaises(Incomplete):case.grade_control(events,intent,records,BINDING,MODEL,end_index=len(events),closed_ns=280)

    def test_policy_is_fresh_no_action_and_preserves_actual_other_checked_values(self):
        raw=xml(False);ui=SimpleNamespace(raw_xml=raw,foreground_activity=j.PACKAGE+'/.SettingsActivity')
        actual=case.read_policy(ui)
        self.assertIs(actual['rows']['Bluetooth LED always on']['checked'],True)
        for changed in (raw.replace('NO ACTION','INIT OFF'),raw.replace('V1 display panel','Other')):
            with self.assertRaises(Incomplete):case.read_policy(SimpleNamespace(raw_xml=changed,foreground_activity=ui.foreground_activity))
        unknown=case.read_policy(SimpleNamespace(raw_xml=raw.replace('checked="true"','checked="unknown"'),foreground_activity=ui.foreground_activity))
        self.assertNotIn('Bluetooth LED always on',unknown['rows'])
        self.assertTrue(any(r['title']=='Bluetooth LED always on' for r in unknown['unobserved_rows']))


class PortraitLayoutTests(unittest.TestCase):
    def test_actual_policy_captions_do_not_require_optional_legacy_close(self):
        for close in (False,True):
            raw=xml(close=close)
            ui=SimpleNamespace(raw_xml=raw,foreground_activity=j.PACKAGE+'/.V1Screen')
            fields=case.read_fields(ui)
            self.assertEqual(fields['screen'],'display_popup')
            self.assertEqual(fields['display_popup'],{'tvDisplayAuto':'AUTO','tvDisplayAutoInverse':'AUTO\nINVERSE','tvSensorDark':'SENSOR'})
            self.assertNotIn('tvClose',fields['display_popup'])
            self.assertIsNone(fields['display_ui_on'])
            # Close, when available, supplies no power-state or admission oracle.
            if close:
                changed=raw.replace('text="CLOSE"','text="OTHER"')
                self.assertEqual(case.read_fields(SimpleNamespace(raw_xml=changed,foreground_activity=ui.foreground_activity)),fields)

    def test_portrait_and_landscape_geometry_keep_the_same_three_required_captions(self):
        for bounds in ('[10,10][100,100]','[10,10][150,80]'):
            root=ET.fromstring(xml())
            next(n for n in root if n.get('resource-id','').endswith('/ivDisplay')).set('bounds',bounds)
            fields=case.read_fields(SimpleNamespace(raw_xml=ET.tostring(root,encoding='unicode'),foreground_activity=j.PACKAGE+'/.V1Screen'))
            self.assertEqual(fields['screen'],'display_popup')
            self.assertEqual(set(fields['display_popup']),set(case.POPUP_IDS))
            self.assertNotIn('tvClose',fields['display_popup'])

    def test_close_cannot_replace_any_missing_or_duplicated_policy_caption(self):
        for suffix in case.POPUP_IDS:
            for duplicate in (False,True):
                root=ET.fromstring(xml(close=True))
                node=next(n for n in root if n.get('resource-id')==j.PACKAGE+':id/'+suffix)
                if duplicate:root.append(deepcopy(node))
                else:root.remove(node)
                fields=case.read_fields(SimpleNamespace(raw_xml=ET.tostring(root,encoding='unicode'),foreground_activity=j.PACKAGE+'/.V1Screen'))
                self.assertNotEqual(fields.get('screen'),'display_popup')




class ResolvedScenarioTests(unittest.TestCase):
    def test_native_projection_has3960_resolved_samples_and_rejects_authored_shape(self):
        samples=case.resolved_samples()
        self.assertEqual(len(samples),3960)
        self.assertEqual(samples[0],{'sourceIndex':0,'offsetSeconds':0.0,'phase':'external_0','muted':False,'alerts':[],'scenarioArrowBlink':False})
        self.assertEqual(samples[360]['alerts'],[{'band':'ka','bandMask':2,'frequencyMHz':34700,'strength':6,
            'direction':'FRONT','directionMask':32,'priority':True,'junk':False}])
        document={'schemaVersion':2,'origin':'external','samples':samples}
        self.assertEqual(case.admit_resolved(document),samples)
        with self.assertRaises(Incomplete):case.admit_resolved(case.jbv1_scenario(live_seconds=600))
        for cause in ('index','frequency','late_offset','extra_field','wrong_type'):
            bad=deepcopy(document)
            if cause=='index':bad['samples'][2]['sourceIndex']=1
            elif cause=='frequency':bad['samples'][360]['alerts'][0]['frequencyMHz']=34850
            elif cause=='late_offset':bad['samples'][-1]['offsetSeconds']+=.1
            elif cause=='extra_field':bad['samples'][360]['detectorMode']='L'
            else:bad['samples'][0]['sourceIndex']=False
            with self.subTest(cause=cause),self.assertRaises(Incomplete):case.admit_resolved(bad)


class RecoveryTests(unittest.TestCase):
    def owner(self,root):
        owner=case.Owner.__new__(case.Owner)
        owner.path=root/case.OWNER
        owner.data={**BINDING,'stop_verified':True,'process_reads':[{'pid':None}],'inputs':[]}
        replay=SimpleNamespace(out_dir=root/'replay',scenario='jbv1',_released=True,master_fd=123,result=None,
            events=[{'state':'session_transport','active':True}])
        replay.out_dir.mkdir()
        owner.runner=SimpleNamespace(replay=replay)
        owner.save=Mock();owner.process=Mock();owner.source=Mock(return_value={'generation':0,'full_model_original':True,
            'display_commands':[{'commandID':0x32,'hostMonotonicNs':1}]})
        return owner

    def fresh_off(self,owner,now):
        pair=display(False,now-10,2)
        pair[1]['hostMonotonicNs']=now-5;pair[1]['attemptedHostMonotonicNs']=now-6
        for row in pair:row.update(stimulusSequence=1,emissionOrdinal=1)
        owner.runner.replay.events.extend([{'state':'stimulus_requested','stimulusSequence':1,
            'expected':{'displayOn':False,'phase':'external_1'}},*pair])
        return case.queue_pairs(owner.runner.replay.events)[2]

    def test_p_is_one_durable_recovery_only_toggle_after_owned_positive_stop(self):
        with TemporaryDirectory() as directory:
            owner=self.owner(Path(directory));now=10*case.NS
            off=self.fresh_off(owner,now)
            def write(fd,raw):
                self.assertTrue((owner.runner.replay.out_dir/'fixture-display-recovery-intent.json').exists())
                self.assertEqual((fd,raw),(123,b'p'));return 1
            with patch.object(case.time,'monotonic_ns',return_value=now),patch.object(case.os,'write',side_effect=write) as dispatch:
                record=owner.recover_display_once(off)
                with self.assertRaises(Incomplete):owner.recover_display_once(off)
            dispatch.assert_called_once()
            self.assertIs(record['app_command_emitted'],False)
            self.assertEqual(record['scope'],'recovery_only_not_app_command')

    def test_no_p_if_running_unowned_stale_on_or_uncertain_prior_toggle(self):
        for cause in ('not_stopped','running','no_owned32','stale','on','prior','new_on_feedback','new_on_stimulus','new_on_command'):
            with self.subTest(cause=cause),TemporaryDirectory() as directory:
                owner=self.owner(Path(directory));now=10*case.NS
                off=self.fresh_off(owner,now)
                if cause=='not_stopped':owner.data['stop_verified']=False
                elif cause=='running':owner.process.side_effect=Incomplete('running')
                elif cause=='no_owned32':owner.source.return_value={'display_commands':[]}
                elif cause=='stale':off['accepted']['hostMonotonicNs']=now-3*case.NS
                elif cause=='on':off['raw']=bytes.fromhex('AAD8EA310906063F22220C0C40BEAB')
                elif cause=='new_on_feedback':owner.runner.replay.events.extend(display(True,now-3,3))
                elif cause=='new_on_stimulus':owner.runner.replay.events.append({'state':'stimulus_requested','expected':{'displayOn':True}})
                elif cause=='new_on_command':owner.source.return_value={'display_commands':[{'commandID':0x32},{'commandID':0x33,'hostMonotonicNs':now-4}]}
                else:owner.data['fixture_recovery']={'transport_outcome':'uncertain'}
                with patch.object(case.time,'monotonic_ns',return_value=now),patch.object(case.os,'write') as dispatch:
                    with self.assertRaises(Incomplete):owner.recover_display_once(off)
                dispatch.assert_not_called()

    def test_uncertain_p_write_has_no_retry_and_preserves_terminal_receipt(self):
        with TemporaryDirectory() as directory:
            owner=self.owner(Path(directory));now=10*case.NS
            off=self.fresh_off(owner,now)
            with patch.object(case.time,'monotonic_ns',return_value=now),patch.object(case.os,'write',side_effect=OSError('lost')) as dispatch:
                record=owner.recover_display_once(off)
                with self.assertRaises(Incomplete):owner.recover_display_once(off)
            dispatch.assert_called_once();self.assertEqual(record['transport_outcome'],'uncertain')
            self.assertIn('OSError',record['error'])

    def test_unverified_owner_blocks_default_app_stop_but_timeout_is_independent(self):
        with TemporaryDirectory() as directory:
            root=Path(directory);(root/j.AWAKE_FILE).write_text('{}')
            runner=SimpleNamespace(directory=root)
            with patch.object(case,'assert_restored',side_effect=Incomplete('unverified')),patch.object(j,'_restore_awake') as awake:
                default=Mock()
                with self.assertRaises(Incomplete):case.restore_android(runner,default)
                default.assert_not_called();awake.assert_called_once()






class RuntimeTests(unittest.TestCase):
    def test_actual_control_collects_native_request_feedback_unknown_ui_and_window_without_bytes_in_journal(self):
        events,old,records=fixture()
        owner=case.Owner.__new__(case.Owner)
        owner.data={**BINDING,'original_model':MODEL,'intents':[],'display_main':records[0]}
        owner.proof={'windows':[]}
        owner.driver=SimpleNamespace(observations=records,actions=[])
        owner.runner=SimpleNamespace(replay=SimpleNamespace(events=events))
        owner.save=Mock();owner.process=Mock();owner.popup=Mock(return_value=old['before']);owner.device=SimpleNamespace(timeout_s=15)
        owner.wait_feedback=Mock(side_effect=[case.feedback(events,after_ns=1,before_ns=199,on=True)[-1],
            case.feedback(events,after_ns=210,before_ns=260,on=False)[-1]])
        def click(label,before,*,power_intent):
            power_intent.update(main_source=old['main_source'],popup_guard=old['popup_guard'])
            return old['action']
        owner.icon_click=Mock(side_effect=click)
        owner.observe_icon=Mock(return_value=records[-1])
        owner.hold=Mock(return_value={'name':'display_off','start_ns':270,'end_ns':1_200_000_270})
        with patch.object(case.time,'monotonic_ns',side_effect=[180,181,190,195,196,280]):
            actual=owner.control(False)
        self.assertEqual(actual['closed_ns'],280)
        self.assertEqual(actual['ui_source_id'],'after')
        self.assertIsNone(records[-1]['fields']['display_ui_on'])
        json.dumps(owner.data)
        self.assertEqual(case.grade_control(events,actual,records,BINDING,MODEL,end_index=len(events),closed_ns=280)['result'],'PASS')
        with self.assertRaises(Incomplete):owner.control(False)

    def test_empty_label_uses_real_ordinary_API_and_durable_popup_guard_before_dispatch(self):
        class ReachedClock(Exception):pass
        # Real adapter validation: contextual empty-text clicks refuse, while
        # the selected ordinary path reaches its normal preflight clock.
        device=android.AndroidDevice.__new__(android.AndroidDevice)
        device.observation_backend='observer';device._no_stream=lambda:None
        device._clock_ns=Mock(side_effect=ReachedClock)
        with self.assertRaises(ValueError):device.semantic_click(case.ICON,context=tuple(j._selector(s,text=s) for s in case.POPUP_IDS))
        with self.assertRaises(ReachedClock):device.semantic_click(case.ICON)
        with TemporaryDirectory() as directory:
            root=Path(directory);events,intent,records=fixture()
            before=intent['before'];raw=xml()
            snapshot=android.UiSnapshot(android.parse_ui(raw),raw,*before['host_bounds_ns'],1,1.1,j.PACKAGE+'/.V1Screen',
                BINDING['boot_id'],observer_apk_sha256=BINDING['observer_apk_sha256'])
            owner=case.Owner.__new__(case.Owner)
            owner.data={**BINDING,'display_main':records[0]};owner.save=Mock()
            original_snapshot=Mock(return_value=snapshot)
            owner.device=SimpleNamespace(snapshot=original_snapshot)
            def click(label,selector):
                current=owner.device.snapshot(deadline_ns=intent['deadline_ns'])
                self.assertIs(current,snapshot)
                self.assertTrue((root/(label+'-sdk-guard.xml')).exists())
                return intent['action']
            owner.driver=SimpleNamespace(directory=root,boot_id=BINDING['boot_id'],semantic_click=click)
            with patch.object(case.time,'monotonic_ns',return_value=180):
                self.assertIs(owner.icon_click('power',before,power_intent=intent),intent['action'])
            self.assertIs(owner.device.snapshot,original_snapshot)
            self.assertEqual(intent['popup_guard']['snapshot_calls'],1)
            self.assertIs(intent['popup_guard']['native_context_acknowledgement'],False)
            self.assertIs(case.action_bound(intent,records,BINDING),intent['action'])
            # A timeout that returns Main instead of the popup stops before the
            # mocked controller can ever return an action.
            main_root=ET.fromstring(raw)
            for node in list(main_root):
                if node.get('resource-id','').endswith('/ivDisplay'):node.set('bounds','[1,1][20,20]')
            attrs=android.UiSnapshot(android.parse_ui(ET.tostring(main_root,encoding='unicode')),ET.tostring(main_root,encoding='unicode'),
                150,160,1,1.1,j.PACKAGE+'/.V1Screen',BINDING['boot_id'],observer_apk_sha256=BINDING['observer_apk_sha256'])
            owner.device.snapshot=Mock(return_value=attrs)
            with patch.object(case.time,'monotonic_ns',return_value=180),self.assertRaises(Incomplete):owner.icon_click('changed',before,power_intent=intent)

    def test_Main_read_admission_waits_for_context_before_one_native_click(self):
        for transient_count in (0,1,2,3):
            with self.subTest(transient_count=transient_count),TemporaryDirectory() as directory:
                root=Path(directory);before=main_observation();settled=main_snapshot()
                changed=ET.fromstring(settled.raw_xml)
                for node in changed:
                    if node.get('resource-id','').endswith('/tvPriorityFrequency'):node.set('text','')
                raw=ET.tostring(changed,encoding='unicode')
                transient=android.UiSnapshot(android.parse_ui(raw),raw,150,160,1,1.1,
                    j.PACKAGE+'/.V1Screen',BINDING['boot_id'],observer_apk_sha256=BINDING['observer_apk_sha256'])
                owner=case.Owner.__new__(case.Owner)
                owner.data=deepcopy(BINDING);owner.save=Mock()
                original=Mock(side_effect=[transient]*transient_count+[settled])
                owner.device=SimpleNamespace(snapshot=original)
                dispatched=[]
                def click(label,selector,**kwargs):
                    snapshot=owner.device.snapshot(deadline_ns=kwargs['deadline_ns'])
                    dispatched.append(snapshot)
                    return {'snapshot':snapshot}
                owner.driver=SimpleNamespace(directory=root,boot_id=BINDING['boot_id'],semantic_click=click)
                with patch.object(case.time,'monotonic_ns',return_value=180):
                    if transient_count==3:
                        with self.assertRaises(Incomplete):owner.icon_click('navigate',before,deadline_ns=1000)
                    else:owner.icon_click('navigate',before,deadline_ns=1000)
                self.assertEqual(len(dispatched),0 if transient_count==3 else 1)
                self.assertEqual(original.call_count,min(transient_count+1,3))
                guard=owner.data['icon_inputs'][0]['popup_guard']
                self.assertEqual(len(guard['read_attempts']),original.call_count)
                for attempt in guard['read_attempts']:
                    path=root/attempt['raw_source']['path']
                    self.assertEqual(case.sha(path),attempt['raw_source']['sha256'])
                self.assertIs(owner.device.snapshot,original)

    def test_Main_read_admission_rejects_wrong_identity_without_an_input(self):
        with TemporaryDirectory() as directory:
            snap=replace(main_snapshot(),boot_id='other-boot')
            owner=case.Owner.__new__(case.Owner)
            owner.data=deepcopy(BINDING);owner.save=Mock()
            original=Mock(return_value=snap);owner.device=SimpleNamespace(snapshot=original)
            def click(label,selector,**kwargs):
                owner.device.snapshot(deadline_ns=kwargs['deadline_ns'])
                self.fail('input must not be reached')
            owner.driver=SimpleNamespace(directory=Path(directory),boot_id=BINDING['boot_id'],semantic_click=click)
            with patch.object(case.time,'monotonic_ns',return_value=180),self.assertRaisesRegex(Incomplete,'identity'):
                owner.icon_click('navigate',main_observation(),deadline_ns=1000)
            self.assertEqual(original.call_count,1)
            self.assertEqual(len(list(Path(directory).glob('*-sdk-read-*.xml'))),1)

    def test_source_is_owned_before_start_and_finish_is_independent_of_failed_transient_restore(self):
        for uncertain_finish in (False,True):
            with self.subTest(uncertain_finish=uncertain_finish),TemporaryDirectory() as directory:
                root=Path(directory);sub=root/'jbv1';sub.mkdir()
                driver=SimpleNamespace(observations=[],actions=[],observation_errors=[],
                    device=SimpleNamespace(package_info=lambda _:None))
                proof={'original_process':{'pid':11},'identity':{'git':'g','image':'i'}}
                normal={'git':'g','image':'i'}
                runner=SimpleNamespace(directory=root,args=SimpleNamespace(replay_executable='fake'),expected=normal,plan={},
                    mode=Mock(return_value=normal),pump=Mock(),checks=[],replay=None,http=SimpleNamespace(
                        request=lambda endpoint:{'alertVolumeFadeEnabled':False,'speedMuteEnabled':False,'stealthEnabled':False},
                        display=lambda:{}))
                data={'source_started':False,'intents':[],'restoration':'required'}
                owner=SimpleNamespace(data=data,save=Mock(),policy=Mock(),restore_live=Mock(side_effect=Incomplete('transient not observed')),
                    source=Mock())
                class Replay:
                    def __init__(self,*args,**kw):self.out_dir=sub/'replay';self.out_dir.mkdir();self.events=[];self.finish_calls=0
                    def start(self):
                        self.started_owned=data['source_started']
                        raise Incomplete('readiness failure')
                    def finish(self,completed):
                        self.finish_calls+=1
                        self.completed=completed
                        return {'graceful_stop_confirmed':not uncertain_finish,'lifecycle_completed':False}
                with patch.object(case,'collect_references',return_value={}),patch.object(case,'grade_icon_evidence',side_effect=Incomplete('reference changed')),\
                patch.object(case,'copy_model',return_value={'model':MODEL}),patch.object(case.app,'prepare',return_value=(sub,driver,proof,1800000)),\
                        patch.object(case,'Owner',return_value=owner),patch.object(case,'ReplaySession',Replay):
                    with self.assertRaisesRegex(Incomplete,'readiness failure'):case.run_dark(runner)
                replay=runner.replay if uncertain_finish else None
                if uncertain_finish:
                    self.assertTrue(replay.started_owned);self.assertEqual(replay.finish_calls,1)
                else:self.assertIsNone(runner.replay)
                owner.restore_live.assert_called_once()
                self.assertNotEqual(data.get('restoration'),'verified')

    def test_complete_collector_uses_existing_wait_apis_all_phases_and_distinct_checks(self):
        self.collect_dark(evidence_only=False)

    def test_capture_requires_attached_gen2_during_the_accepted_ka_input(self):
        self.collect_dark(evidence_only=True)

    def collect_dark(self, *, evidence_only):
        with TemporaryDirectory() as directory:
            root=Path(directory);sub=root/'jbv1';sub.mkdir()
            normal={'git':'g','image':'i'}
            proof={'original_process':{'pid':11},'identity':normal}
            driver=SimpleNamespace(observations=[],actions=[],observation_errors=[],device=SimpleNamespace(
                screen_timeout_ms=lambda:1800000,package_info=lambda _:None),semantic_click=Mock(return_value={'host_bounds_ns':[100,110]}))
            state={'maintenance':True}
            def mode(*args):state['maintenance']=False;return normal
            def request(endpoint):
                if not state['maintenance']:raise Incomplete('normal mode has no HTTP surface')
                return {'alertVolumeFadeEnabled':False,'speedMuteEnabled':False,'stealthEnabled':False}
            runner=SimpleNamespace(directory=root,args=SimpleNamespace(replay_executable='fake',evidence_only=evidence_only),expected=normal,plan={},
                mode=Mock(side_effect=mode),pump=Mock(),checks=[],replay=None,
                observe_replay_target=Mock(side_effect=lambda:state.update(maintenance=True)),
                http=SimpleNamespace(request=request,display=lambda:{}))
            class Owned:
                def __init__(self,*args):
                    self.data={'source_started':False,'intents':[]};self.policy_count=0
                def save(self):pass
                def policy(self,label,**kwargs):
                    self.policy_count+=1;self.data[label]={'policy':{'mode':'NO ACTION'}}
                def hold(self,label):return {'name':label}
                def wait_feedback(self,*args,**kwargs):return {}
                def control(self,on):self.data['intents'].append({'on':on,'closed_ns':500,'deadline_ns':1000})
                def restore_live(self):self.data['transient_display_restoration']='verified'
                def source(self,**kwargs):return {'callbacks':1}
            owned=Owned()
            original_save=owned.save
            def save():
                original_save()
                if 'policy_after' in owned.data:owned.data['restoration']='verified'
            owned.save=save
            class Replay:
                def __init__(self,*args,**kwargs):
                    self.out_dir=sub/'replay';self.out_dir.mkdir();self.events=[]
                    for name in ('v1replay.log','launch-intent.json','replay_scenario.json'):(self.out_dir/name).write_text('{}')
                def start(self):
                    if owned.data['source_started'] is not True:raise AssertionError('late source owner')
                    self.events.append({'state':'advertising_state','hiddenAfterSubscribe':True,'advertising':False,
                        'displaySubscribed':True,'hideAfterSubscribeConfigured':True})
                def release_after_idle(self,*args,**kwargs):return {}
                def finish(self,completed):
                    self.events.extend([{'state':'stopping','sessionTransportActive':True},{'state':'stopped'}])
                    result={'events':self.events,'graceful_stop_confirmed':True,'lifecycle_completed':completed}
                    (self.out_dir/'behavior_replay_result.json').write_text(json.dumps(result));return result
            def phase(runner,index,**kwargs):return {'phase_index':index,'accepted_ns':100,'control':None}
            with patch.object(case,'collect_references',return_value={}),patch.object(case,'grade_icon_evidence',side_effect=Incomplete('reference changed')),\
                patch.object(case,'copy_model',return_value={'model':MODEL}),patch.object(case.app,'prepare',return_value=(sub,driver,proof,1800000)),\
                patch.object(case,'Owner',return_value=owned),patch.object(case,'ReplaySession',Replay),\
                patch.object(j,'_wait_phase',autospec=True,side_effect=phase) as phases,\
                patch.object(j,'_wait_navigation',autospec=True,return_value={}) as navigation,\
                patch.object(j,'_wait_app',autospec=True,return_value={}) as live,\
                patch.object(case,'grade_control',return_value={'result':'PASS','app_ui_result':'INCOMPLETE'}):
                self.assertEqual(case.run_dark(runner),[])
            self.assertEqual([call.args[1] for call in phases.call_args_list],list(range(7)))
            self.assertEqual(runner.plan['dark_display']['proof_file'],case.PROOF)
            self.assertNotIn('live_interruption',runner.plan)
            self.assertEqual([i['on'] for i in owned.data['intents']],[False,True])
            self.assertEqual(owned.policy_count,2)
            navigation.assert_called_once()
            self.assertEqual(navigation.call_args.args[3],{'connected':True,'screen':'v1','device_generation':'GN2'}
                             if evidence_only else {'connected':True,'has_alert':False})
            self.assertEqual(live.call_args.args[2],{'screen':'v1','connected':True,'device_generation':'GN2'}
                             if evidence_only else {'screen':'v1','connected':True,'has_alert':True,
                             'band':'ka','frequency':'34.700','counter':'1'})
            self.assertEqual(live.call_args.kwargs['start_ns'],proof['phase1']['accepted_ns'])
            self.assertIsNone(runner.replay)
            runner.observe_replay_target.assert_called_once()
            if evidence_only:
                self.assertEqual([row['check'] for row in runner.checks],[case.SOURCE])
                return
            self.assertEqual(len({row['check'] for row in runner.checks}),3)
            self.assertEqual(len(runner.checks),3)
            self.assertEqual(next(r['result'] for r in runner.checks if r['check']==case.WIRE),'PASS')
            self.assertEqual(next(r['result'] for r in runner.checks if r['check']==case.UI),'INCOMPLETE')

    def test_unknown_startup_never_selects_device_or_invokes_default_restore(self):
        with TemporaryDirectory() as directory:
            root=Path(directory)
            (root/case.STARTUP).write_text(json.dumps({'state':'unverified'}))
            runner=SimpleNamespace(directory=root,expected={'git':'g','image':'i'})
            with patch.object(case.AndroidDevice,'select') as select:
                with self.assertRaises(Incomplete):case.assert_restored(runner)
            select.assert_not_called()




class ControllerBudgetTests(unittest.TestCase):
    def test_actual_adapter_shared_deadline_or_durable_guard_expiry_prevents_native_dispatch(self):
        for cause in ('sdk_deadline','guard_save'):
            with self.subTest(cause=cause),TemporaryDirectory() as raw:
                root=Path(raw);events,intent,records=fixture()
                clock=SimpleNamespace(value=10*case.NS)
                intent['deadline_ns']=(11 if cause=='sdk_deadline' else 100)*case.NS
                source=intent['before'];text=xml()
                snapshot=android.UiSnapshot(android.parse_ui(text),text,10*case.NS,10*case.NS+100,1,1.1,
                    j.PACKAGE+'/.V1Screen',BINDING['boot_id'],observation_backend='observer',
                    observer_apk_sha256=BINDING['observer_apk_sha256'])
                device=android.AndroidDevice.__new__(android.AndroidDevice)
                device.observation_backend='observer';device.timeout_s=15;device._no_stream=lambda:None
                device._clock_ns=lambda:clock.value;device.snapshot=Mock(return_value=snapshot)
                device._run=Mock(side_effect=AssertionError('no native controller may dispatch'))
                owner=case.Owner.__new__(case.Owner);owner.device=device
                owner.data={**BINDING,'display_main':records[0]}
                owner.driver=j.Jbv1Driver(device,root/'android',session_id=BINDING['session_id'],package=j.PACKAGE,read_fields=case.read_fields)
                owner.driver.boot_id=BINDING['boot_id']
                def save():
                    if cause=='guard_save' and (root/'android/power-sdk-guard.xml').exists():clock.value=101*case.NS
                owner.save=save
                with patch.object(case.time,'monotonic_ns',side_effect=lambda:clock.value),self.assertRaises(Incomplete):
                    owner.icon_click('power',source,power_intent=intent)
                device._run.assert_not_called()
                self.assertEqual(device.snapshot.call_count,0 if cause=='sdk_deadline' else 1)



class PhysicalIndicatorTests(unittest.TestCase):
    def test_same_complete_warning_requires_every_green_indicator_and_existing_edge_coverage(self):
        expected={'band':'ka','frequency':'34.700','direction':'FRONT','counter':'1'}
        start,end=case.NS,case.NS+10_000_000
        rows=[dict(expected,guards={'counter':120,'status':120},physical_muted=False,
            frame_seq=i,host_monotonic_ns=start+i*5_000_000,ble_badge={'state':'readable','color':'green'}) for i in range(3)]
        complete=case.grade_dark_physical(rows,start,end,expected)
        self.assertEqual(complete['result'],'PASS')
        self.assertEqual(complete['warning']['result'],'PASS');self.assertEqual(complete['phone_indicator']['result'],'PASS')
        for bad,result in (({'state':'readable','color':'red'},'FAIL'),({'state':'unknown'},'INCOMPLETE')):
            altered=deepcopy(rows);altered[1]['ble_badge']=bad
            observed=case.grade_dark_physical(altered,start,end,expected)
            self.assertEqual(observed['warning']['result'],'PASS')
            self.assertEqual(observed['result'],result)
        missing=case.grade_dark_physical(rows,start-11_000_000,end,expected)
        self.assertEqual(missing['result'],'INCOMPLETE')
        self.assertEqual(missing['warning']['result'],'INCOMPLETE')
        self.assertEqual(missing['phone_indicator']['result'],'INCOMPLETE')




class VisiblePolicyTests(unittest.TestCase):
    def read(self,raw):
        return case.read_policy(SimpleNamespace(raw_xml=raw,foreground_activity=j.PACKAGE+'/.PrefsActivity'))

    def test_partial_hidden_preference_is_explicitly_unknown_while_complete_no_action_is_required(self):
        root=ET.fromstring(xml(False))
        recycler=next(n for n in root if n.get('resource-id','').endswith('/recycler_view'))
        row=deepcopy(list(recycler)[1]);row.set('resource-id',j.PACKAGE+':id/partial')
        for node in row.iter('node'):
            if node.get('resource-id')=='android:id/title':node.set('text','Pocket detection')
            if node.get('checkable')=='true':
                node.set('visible-to-user','false');node.set('bounds','[10,110][50,100]')
        recycler.append(row)
        value=self.read(ET.tostring(root))
        self.assertEqual(value['mode'],'NO ACTION')
        self.assertNotIn('Pocket detection',value['rows'])
        self.assertEqual(value['unobserved_rows'][0]['title'],'Pocket detection')
        before=deepcopy(value)
        next(n for n in row if n.get('checkable')=='true').set('checked','false')
        self.assertEqual(self.read(ET.tostring(root)),before)
        for cause in ('missing','duplicate','hidden','truncated','opposite','switch'):
            bad=deepcopy(root)
            target=next(n for n in bad.iter('node') if n.get('resource-id')=='android:id/title' and n.get('text')=='V1 display mode')
            parent=next(n for n in bad.iter('node') if target in list(n))
            summary=next(n for n in parent if n.get('resource-id')=='android:id/summary')
            if cause=='missing':parent.remove(target)
            elif cause=='duplicate':parent.append(deepcopy(target))
            elif cause=='hidden':summary.set('visible-to-user','false')
            elif cause=='truncated':summary.set('bounds','[10,10][110,100]')
            elif cause=='opposite':summary.set('text','INIT OFF')
            else:parent.append(deepcopy(next(n for n in recycler.iter('node') if n.get('checkable')=='true')))
            with self.subTest(cause=cause),self.assertRaises(Incomplete):self.read(ET.tostring(bad))


class ExactPartitionTests(unittest.TestCase):
    class Frames:
        defect=None
        def __init__(self):
            self.rows=[{'frame_seq':i,'host_capture_ns':case.NS+i*5_000_000} for i in range(2401)]
            self.calls=[]
        def native_observations(self,start,end,observer):
            chosen=[r for r in self.rows if start<=r['host_capture_ns']<=end]
            self.calls.append((start,end,len(chosen)))
            result=[{**observer(None,None),'frame_seq':r['frame_seq'],'host_monotonic_ns':r['host_capture_ns']} for r in chosen]
            if self.defect=='omit':result.pop(len(result)//2)
            elif self.defect=='duplicate':result.insert(1,result[1])
            elif self.defect=='retime':result[1]['host_monotonic_ns']+=1
            elif self.defect=='reverse':result.reverse()
            elif self.defect=='no_observer':result=[{'frame_seq':r['frame_seq'],'host_monotonic_ns':r['host_capture_ns']} for r in chosen]
            return result

    def test_all_original_exposures_preserved_once_across_outer_boundary_and_bounded_jobs(self):
        frames=self.Frames()
        with TemporaryDirectory() as raw,patch.object(j,'observe_jbv1_primary',return_value={'unqualified_test_pixels':True}),patch('builtins.print'):
            rows=case.continuation_frames(frames,case.NS,13*case.NS,chunk_directory=Path(raw)/'chunks')
            chunks=list((Path(raw)/'chunks').glob('*.json'))
            self.assertGreater(len(chunks),2)
            self.assertTrue(all(json.loads(p.read_text())['selected_exposures']<=300 for p in chunks))
        self.assertEqual([(r['frame_seq'],r['host_monotonic_ns']) for r in rows],
            [(r['frame_seq'],r['host_capture_ns']) for r in frames.rows])
        self.assertEqual(len(rows),len({r['frame_seq'] for r in rows}))
        self.assertTrue(all(size<=300 for _,_,size in frames.calls))

    def test_missing_duplicate_retimed_or_reordered_exposure_cannot_pass(self):
        for cause in ('omit','duplicate','retime','reverse'):
            frames=self.Frames();frames.defect=cause
            with self.subTest(cause=cause),patch.object(j,'observe_jbv1_primary',return_value={}),patch('builtins.print'),self.assertRaises(Incomplete):
                case.continuation_frames(frames,case.NS,3*case.NS)
        frames=self.Frames();frames.rows.insert(2,deepcopy(frames.rows[1]))
        with self.assertRaises(Incomplete):case.continuation_frames(frames,case.NS,3*case.NS)


class IndependentAssetJoinTests(unittest.TestCase):
    def evidence(self,root):
        import numpy as np
        from PIL import Image
        folder=root/'jbv1/android';folder.mkdir(parents=True)
        proof={'app_assets':{'serial':'fixture','boot_id':BINDING['boot_id'],'apk_sha256':'c'*64,'host_bounds_ns':[10,20]},
               'android_observations':[],'icon_evidence':[]}
        owner={**BINDING,'serial':'fixture','intents':[]}
        for index,on in enumerate((False,True)):
            start=100+index*200;label='display_on' if on else 'display_off'
            before=observation(label+'_before',start);after=observation(label+'_after',start+40)
            for row in (before,after):
                name=row['source_id']+'.xml';(folder/name).write_text(xml())
                row['ui_xml_path']=name
            path=folder/(label+'.png');Image.fromarray(np.zeros((128,128,3),dtype=np.uint8)).save(path)
            proof['android_observations'].extend((before,after))
            proof['icon_evidence'].append({'label':label,'before_source_id':before['source_id'],'after_source_id':after['source_id'],
                'png':{'path':path.name,'sha256':case.sha(path),'host_bounds_ns':[start+20,start+30]}})
            owner['intents'].append({'on':on,'closed_ns':start+70,'deadline_ns':start+100,
                'feedback':{'accepted':{'hostMonotonicNs':start-1}}})
        return proof,owner

    def grade(self,root,proof,owner,states=(False,True)):
        decoded=[{'result':'OBSERVED','display_ui_on':v,'asset_identity':'synthetic'} for v in states]
        with patch.object(case,'load_collected_references',return_value={'synthetic':'reference'}) as load,\
                patch.object(case,'observe_icon',side_effect=decoded) as observe:
            value=case.grade_icon_evidence(root,proof,owner)
        self.assertEqual(load.call_count,1)
        self.assertTrue(all(len(call.args)==3 and not call.kwargs for call in observe.call_args_list))
        return value

    def test_image_observer_receives_no_wire_or_expected_state_and_opposite_drawable_fails(self):
        with TemporaryDirectory() as raw:
            root=Path(raw);proof,owner=self.evidence(root)
            self.assertEqual(self.grade(root,proof,owner)['result'],'PASS')
            self.assertEqual(self.grade(root,proof,owner,states=(True,False))['result'],'FAIL')
            self.assertIsNone(proof['android_observations'][0]['fields']['display_ui_on'])
            with patch.object(case,'load_collected_references',return_value={}),patch.object(case,'observe_icon',return_value={'result':'UNKNOWN'}):
                self.assertEqual(case.grade_icon_evidence(root,proof,owner)['result'],'INCOMPLETE')

    def test_cached_foreign_or_changed_raw_image_context_refuses(self):
        for cause in ('serial','boot','future_reference','stale_feedback','png_hash','xml_hash','png_clock','deadline','duplicate_source','wrong_activity','wrong_geometry'):
            with self.subTest(cause=cause),TemporaryDirectory() as raw:
                root=Path(raw);proof,owner=self.evidence(root)
                if cause=='serial':proof['app_assets']['serial']='other'
                elif cause=='boot':proof['app_assets']['boot_id']='other'
                elif cause=='future_reference':proof['app_assets']['host_bounds_ns']=[10,120]
                elif cause=='stale_feedback':owner['intents'][0]['feedback']['accepted']['hostMonotonicNs']=101
                elif cause=='png_hash':proof['icon_evidence'][0]['png']['sha256']='0'*64
                elif cause=='xml_hash':proof['android_observations'][0]['ui_xml_sha256']='0'*64
                elif cause=='png_clock':proof['icon_evidence'][0]['png']['host_bounds_ns']=[90,91]
                elif cause=='deadline':owner['intents'][0]['deadline_ns']=160
                elif cause=='duplicate_source':proof['android_observations'].append(deepcopy(proof['android_observations'][0]))
                elif cause=='wrong_activity':proof['android_observations'][1]['foreground_activity']=j.PACKAGE+'/.MainActivity'
                else:proof['android_observations'][1]['fields']['display_icon']['bounds']=[1,1,20,20]
                with patch.object(case,'load_collected_references',return_value={}),self.assertRaises(Incomplete):
                    case.grade_icon_evidence(root,proof,owner)


def navigation_xml(state):
    if state=='panel':
        root=ET.fromstring(xml(False))
    else:root=ET.Element('hierarchy')
    def add(resource,text='',desc=''):
        return ET.SubElement(root,'node',{'package':j.PACKAGE,'resource-id':resource,'text':text,
            'content-desc':desc,'class':'android.widget.TextView','bounds':'[10,10][100,100]',
            'visible-to-user':'true','enabled':'true','clickable':'true','actions':'16'})
    if state=='main':
        add(j.PACKAGE+':id/btConnect','Connect');add(j.PACKAGE+':id/btOptions','Menu')
    elif state=='menu':add(j.PACKAGE+':id/tvSettings','Settings')
    elif state=='settings':add('android:id/title','Display')
    elif state=='display':add('android:id/title','V1 display panel')
    if state=='panel':add(j.PACKAGE+':id/miHome',desc='Home')
    return ET.tostring(root,encoding='unicode')


class MainReturnTests(unittest.TestCase):
    """Actual retained screens through real prepare/Owner/Navigation/Driver."""
    class Clock:
        def __init__(self):self.value=10_000_000_000
        def __call__(self):self.value+=100_000_000;return self.value

    class Device:
        adb='adb';observation_backend='observer'
        def __init__(self,clock,*,effect='main'):
            self.clock,self.effect=clock,effect
            self.state='launcher';self.pid=1234;self.launches=0;self.stops=0;self.home_count=0
            self.home_reads=0;self.actions=[]
            self.raw={name:navigation_xml(name) for name in ('main','menu','settings','display','panel')}
        def info(self):return android.AndroidInfo('fixture','tablet','15',35,BINDING['boot_id'])
        def package_info(self,package):return android.PackageInfo(package,'2026.11.04','2026110400')
        def screen_timeout_ms(self):return 1_800_000
        def process_state(self,package):
            start=self.clock();end=self.clock()
            return dict(boot_id=BINDING['boot_id'],pid=self.pid,returncode=0,stdout=str(self.pid),stderr='',
                host_start_ns=start,host_end_ns=end)
        def launch(self,package):
            self.launches+=1
            # Native02: starting the launcher component while Prefs is in front
            # completes without navigating it. Only the startup launch is Main.
            if self.state=='launcher':self.state='main'
        def force_stop(self,package):self.stops+=1;raise AssertionError('no process input during preference return')
        def snapshot(self,**kwargs):
            if self.home_count and self.state=='panel':
                self.home_reads+=1
                if self.home_reads>2:raise android.AndroidObservationDeadline('expired_first_read')
            raw=self.raw[self.state]
            activity='/.MainActivity' if self.state in ('main','menu') else '/.PrefsActivity'
            start=self.clock();end=self.clock()
            if self.home_count and self.effect=='stale':start,end=1,2
            helper=('c'*64 if self.home_count and self.effect=='helper' else BINDING['observer_apk_sha256'])
            boot=('other' if self.home_count and self.effect=='boot' else BINDING['boot_id'])
            return android.UiSnapshot(android.parse_ui(raw),raw,start,end,1,1.1,j.PACKAGE+activity,boot,
                observation_backend='observer',observer_apk_sha256=helper)
        def semantic_click(self,selector,**kwargs):
            snap=self.snapshot();node=snap.select_unique(selector)
            suffix=selector.resource_id.rsplit('/',1)[-1]
            self.actions.append(suffix)
            if suffix=='btOptions':self.state='menu'
            elif suffix=='tvSettings':self.state='settings'
            elif selector.text=='Display':self.state='display'
            elif selector.text=='V1 display panel':self.state='panel'
            elif suffix=='miHome':
                self.home_count+=1
                if self.effect not in ('stay','lost_stay'):self.state='main'
                if self.effect=='pid':self.pid+=1
            else:raise AssertionError('unexpected input '+str(selector))
            start=self.clock();end=self.clock()
            receipt={'response_admitted':True,'action_attempted':True,'accepted':True,'control_action':'click',
                'action_id':'16','boot_id':BINDING['boot_id'],'observer_apk_sha256':BINDING['observer_apk_sha256']}
            if suffix=='miHome' and self.effect.startswith('lost'):
                error=android.AndroidControlError('uncertain_dispatch')
                error.snapshot=snap;error.node=node;error.host_start_ns=start;error.host_end_ns=end
                error.control_receipt=receipt;error.input_method='semantic_click'
                raise error
            return android.ActionResult(start,end,snap,node,input_method='semantic_click',control_receipt=receipt)

    def setup_flow(self,directory,effect='main'):
        clock=self.Clock();device=self.Device(clock,effect=effect)
        runner=SimpleNamespace(directory=Path(directory),expected={'git':'g','image':'i'},camera=object(),
            capture_finished=False,journal=SimpleNamespace(value={'baseline':{'device':{'proxy_ble':True},
                'obd':{'enabled':False},'slots':{'enabled':False}}}),
            args=SimpleNamespace(android_serial='fixture',adb='adb',android_observer_apk_sha256=BINDING['observer_apk_sha256']),
            plan={},pump=lambda:None)
        return clock,device,runner

    def prepare(self,runner,device,clock):
        with patch.object(case.AndroidDevice,'select',return_value=device),patch.object(j,'_prepare_awake'),                patch.object(case.time,'monotonic_ns',side_effect=clock):
            _,driver,proof,_=case.app.prepare(runner,MODEL,startup_file=case.STARTUP)
            driver.read_fields=case.read_fields
            owner=case.Owner(runner,driver,proof,MODEL)
        return owner

    def test_native_shape_main_prefs_home_main_with_real_prepare_capture_and_owner_flow(self):
        with TemporaryDirectory() as directory:
            clock,device,runner=self.setup_flow(directory)
            owner=self.prepare(runner,device,clock)
            with patch.object(case.time,'monotonic_ns',side_effect=clock):value=owner.policy('policy_before')
            self.assertEqual(value['mode'],'NO ACTION')
            self.assertEqual(device.actions,['btOptions','tvSettings','title','title','miHome'])
            self.assertEqual((device.launches,device.stops,device.home_count),(1,0,1))
            self.assertEqual(owner.data['pid'],1234)
            self.assertIs(owner.data['source_started'],False)
            self.assertEqual(owner.data['intents'],[])
            home=owner.data['inputs'][0]
            self.assertEqual(home['kind'],'policy_before_return_Main')
            self.assertEqual(home['return_observed'],'verified')
            self.assertEqual(home['main']['fields'],{'screen':'main','connected':False})
            self.assertGreaterEqual(home['main']['host_bounds_ns'][0],home['request_after_ns'])
            self.assertGreaterEqual(home['process']['host_start_ns'],home['main']['host_bounds_ns'][1])
            action=home['action'];source=next(r for r in owner.driver.observations if r['source_id']==action['source_id'])
            self.assertEqual(source['fields']['display_policy'],value)
            self.assertEqual(source['foreground_activity'],j.PACKAGE+'/.PrefsActivity')
            self.assertTrue((owner.driver.directory/action['raw_source']['path']).is_file())
            with patch.object(case.time,'monotonic_ns',side_effect=clock),self.assertRaisesRegex(Incomplete,'once-only'):
                owner.return_main('policy_before_return_Main',None)
            self.assertEqual(device.home_count,1)

    def test_old_launcher_return_reproduces_recorded_pref_screen_failure(self):
        with TemporaryDirectory() as directory:
            clock,device,runner=self.setup_flow(directory)
            owner=self.prepare(runner,device,clock);device.state='panel'
            with patch.object(case.time,'monotonic_ns',side_effect=clock),self.assertRaisesRegex(Incomplete,'Main return'):
                owner.lifecycle('old_launcher_return')
            self.assertEqual((device.launches,device.home_count),(2,0))
            self.assertEqual(owner.driver.observations[-1]['fields']['screen'],'display_preferences')

    def test_home_wrong_destination_pid_boot_or_helper_never_authorizes_source_or_another_input(self):
        for effect in ('stay','pid','boot','helper','stale','lost_main','lost_stay'):
            with self.subTest(effect=effect),TemporaryDirectory() as directory:
                clock,device,runner=self.setup_flow(directory,effect)
                owner=self.prepare(runner,device,clock)
                expected=android.AndroidControlError if effect=='lost_main' else Incomplete
                with patch.object(case.time,'monotonic_ns',side_effect=clock),self.assertRaises(expected):
                    owner.policy('policy_before')
                if effect.startswith('lost'):
                    self.assertEqual(owner.driver.actions[-1]['error_code'],'uncertain_dispatch')
                    self.assertEqual(owner.driver.actions[-1]['outcome'],'error')
                    self.assertIs(owner.driver.actions[-1]['control_receipt']['action_attempted'],True)
                self.assertFalse(owner.data['source_started']);self.assertEqual(owner.data['intents'],[])
                self.assertEqual((device.launches,device.stops,device.home_count),(1,0,1))
                with patch.object(case.time,'monotonic_ns',side_effect=clock),self.assertRaisesRegex(Incomplete,'once-only'):
                    owner.return_main('policy_before_return_Main',None)
                self.assertEqual(device.home_count,1)




def native_zero_refusal(admitted):
    receipt=deepcopy(admitted)
    receipt.update(response_admitted=True,control_error='target_not_unique',action_attempted='false',
        accepted='unknown',control_action='click',input_method='semantic_click',control_protocol='4',
        control_version=case.OBSERVER_VERSION,action_id='16',target_role='anchor',target_steps=0,
        before_ns='0',action_start_ns='0',action_end_ns='0',target_base64='',target_actions='',
        device_start_ns='100',device_end_ns='110',request='a'*32)
    native={k:v for k,v in receipt.items() if k not in ('response_admitted','input_method','target_steps')}
    raw='\n'.join('INSTRUMENTATION_RESULT: '+k+'='+str(v) for k,v in native.items())+'\nINSTRUMENTATION_CODE: 0\n'
    return receipt,raw


class ZeroInputAuthenticationTests(unittest.TestCase):
    def refusal(self):
        source=observation('before',150);value=action(source,200)
        receipt,response=native_zero_refusal(value['control_receipt'])
        value.update(kind='display_on',outcome='error',error_code='controller_rejected_or_uncertain',
            control_receipt=receipt,raw_control_response={'sha256':hashlib.sha256(response.encode()).hexdigest()})
        return value,[source],xml(),response

    def test_exact_native_response_and_source_prove_zero_input_without_controller_acceptance(self):
        a,rows,text,response=self.refusal()
        self.assertTrue(case.zero_input_icon_refusal(a,rows,BINDING,text,response))
        for cause in ('attempted','accepted','unadmitted','action_time','helper','session','hash','native_request','exit','duplicate','selector','activity','kind'):
            value,rows,text,response=self.refusal()
            if cause=='attempted':value['control_receipt']['action_attempted']='true'
            elif cause=='accepted':value['control_receipt']['accepted']=True
            elif cause=='unadmitted':value['control_receipt']['response_admitted']=False
            elif cause=='action_time':value['control_receipt']['action_start_ns']='1'
            elif cause=='helper':value['control_receipt']['observer_apk_sha256']='0'*64
            elif cause=='session':value['session_id']='other'
            elif cause=='hash':text+=' '
            elif cause=='native_request':response=response.replace('request='+32*'a','request='+32*'b')
            elif cause=='exit':response=response.replace('INSTRUMENTATION_CODE: 0','INSTRUMENTATION_CODE: 1')
            elif cause=='duplicate':response+='INSTRUMENTATION_RESULT: action_attempted=false\n'
            elif cause=='selector':value['control_receipt']['request_target_base64']=base64.b64encode(b'{}').decode()
            elif cause=='activity':rows[0]['foreground_activity']=j.PACKAGE+'/.MainActivity'
            else:value['kind']='display_off'
            with self.subTest(cause=cause):self.assertFalse(case.zero_input_icon_refusal(value,rows,BINDING,text,response))


class TimerAwareOnTests(unittest.TestCase):
    def setup_route(self,root,*,change=None):
        events,off,records=fixture()
        for row in events[2:4]:row.update(stimulusSequence=1,emissionOrdinal=1)
        for row in events[5:7]:row.update(stimulusSequence=2,emissionOrdinal=1)
        expected={'phase':'external_1','displayOn':True}
        events.insert(1,{'state':'stimulus_requested','stimulusSequence':1,'expected':expected})
        events.insert(6,{'state':'stimulus_requested','stimulusSequence':2,'expected':{**expected,'displayOn':False}})
        off['feedback']=case.evidence_pair(case.feedback(events,after_ns=210,before_ns=260,on=False)[-1])
        data={**BINDING,'pid':100,'serial':'fixture','adb':'adb','original_model':deepcopy(MODEL),
            'intents':[off],'inputs':[],'process_reads':[],'stop_verified':False}
        proof={'android_observations':records,'android_actions':[off['action']],'windows':[]}
        close=off['closed_ns']
        popup=xml();main_root=ET.fromstring(xml())
        for node in list(main_root):
            if node.get('resource-id','').endswith('/ivDisplay'):node.set('bounds','[1,1][20,20]')
            else:main_root.remove(node)
        for suffix,text in (('tvJBV1info','2026.11.04 synthetic v4.1038'),('tvV1C','GN2'),('tvStatus','1'),
            ('tvStatus2','L'),('tvPriorityFrequency','34.700'),('tvPriorityBand','Ka band'),('tvPriorityMute','')):
            ET.SubElement(main_root,'node',{'package':j.PACKAGE,'resource-id':j.PACKAGE+':id/'+suffix,'text':text,
                'bounds':'[30,30][100,60]','visible-to-user':'false' if suffix=='tvPriorityMute' else 'true'})
        main=ET.tostring(main_root,encoding='unicode')
        clock=SimpleNamespace(value=close+10_000_000)
        def tick():clock.value+=100_000_000;return clock.value
        state={'new_popup':False,'on':False,'nav':0,'power':0,'clock':clock,
            'expiry':clock.value+4_500_000_000,'original_deadline':clock.value+45*case.NS,'change':change}
        def emit():
            if change in ('model','generation'):
                last=next(e for e in reversed(events) if e.get('state')=='detector_command')
                if change=='model':last['modelState']['savedMainVolume']=9
                else:last['transportGeneration']=1
            if change=='new_on':state['on']=True
            expected=deepcopy(next(e['expected'] for e in reversed(events) if e.get('state')=='stimulus_requested'))
            expected['displayOn']=state['on'];stamp=clock.value
            sequence=max(e.get('stimulusSequence',0) for e in events)+1
            events.append({'state':'stimulus_requested','stimulusSequence':sequence,'requestedHostMonotonicNs':stamp,
                'expected':expected,'sourceIndex':sequence,'notifications':[]})
            number=max(e.get('globalTxSequence',0) for e in events)+1
            table=bytes.fromhex('AAD8EA430811878CAF0022802CAB')
            request={'state':'notification_requested','characteristic':'B2CE','hostMonotonicNs':stamp+1,
                'globalTxSequence':number,'stimulusSequence':sequence,'emissionOrdinal':0,'payloadHex':table.hex().upper(),
                'payloadSha256':hashlib.sha256(table).hexdigest(),'payloadFnv1a32':case._fnv(table)}
            events.extend((request,accepted_reply(request,stamp+5)))
            returned=display(state['on'],stamp+6,number+1)
            for e in returned:e.update(stimulusSequence=sequence,emissionOrdinal=1)
            events.extend(returned)
        class Native:
            observation_backend='observer';observer_apk_sha256=data['observer_apk_sha256'];timeout_s=15
            def snapshot(self,*,deadline_ns=None):
                if deadline_ns is not None and clock.value+600_000_000>=deadline_ns:
                    raise android.AndroidObservationDeadline('insufficient_observer_budget')
                started=tick();ended=tick()+400_000_000;clock.value=ended
                is_main=(not state['new_popup'] and change!='never_Main' and started>=state['expiry'])
                raw=main if is_main else popup
                if is_main and change=='wrong_Main':raw=raw.replace('text="GN2"','text="GN1"')
                if is_main and change=='wrong_warning':
                    # Wrong K at popup opening, then idle at the SDK preflight.
                    if state.get('first_warning'):
                        tree=ET.fromstring(raw)
                        for node in list(tree):
                            if node.get('resource-id').endswith('/tvStatus2'):tree.remove(node)
                        raw=ET.tostring(tree,encoding='unicode').replace('text="1"','text="L"')
                        raw=raw.replace('text="34.700"','text=""').replace('text="Ka band"','text=""')
                    else:
                        raw=raw.replace('text="34.700"','text="24.150"').replace('text="Ka band"','text="K band"')
                        state['first_warning']=True
                if is_main and change=='duplicate_icon':
                    tree=ET.fromstring(raw);tree.append(deepcopy(tree[0]))
                    raw=ET.tostring(tree,encoding='unicode')
                if is_main and change=='wrong_mode':raw=raw.replace('text="L"','text="A"')
                if is_main and change=='deadline':
                    clock.value=state['original_deadline']-10*case.NS
                    started,ended=clock.value-600_000_000,clock.value
                return android.UiSnapshot(android.parse_ui(raw),raw,started,ended,1,1.1,j.PACKAGE+'/.V1Screen',data['boot_id'],
                    observation_backend='observer',observer_apk_sha256=self.observer_apk_sha256)
            def process_state(self,package):
                pid=data['pid']+(1 if change=='pid' else 0)
                return dict(boot_id=data['boot_id'],pid=pid,returncode=0,stdout=str(pid),stderr='',
                    host_start_ns=tick(),host_end_ns=tick())
            def semantic_click(self,selector,**kwargs):
                snapshot=self.snapshot(deadline_ns=tick()+15*case.NS);node=snapshot.select_unique(selector)
                start,finish=tick(),tick()
                receipt=deepcopy(data['intents'][0]['action']['control_receipt'])
                attrs={k:node.attributes.get(k,'') for k in ('package','resource-id','text','content-desc','class','bounds')}
                for prefix in ('target_','anchor_'):
                    receipt.update({prefix+k.replace('-','_'):v for k,v in attrs.items()})
                payload=json.loads(base64.b64decode(receipt['request_target_base64']))
                payload['path']=[attrs];receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
                if case.read_fields(snapshot).get('screen')=='v1':
                    state['nav']+=1;state['new_popup']=True
                    if change=='uncertain_open':
                        for key in ('accepted','action_attempted'):receipt.pop(key,None)
                        receipt['response_admitted']=False
                        raise android.AndroidControlError('uncertain_dispatch',receipt,host_start_ns=start,host_end_ns=finish,
                            snapshot=snapshot,node=node)
                elif case.read_fields(snapshot).get('screen')=='display_popup':
                    if change in ('zero_refusal','zero_twice','zero_attempted','zero_uncertain') and (not state.get('refusals') or change=='zero_twice'):
                        state['refusals']=state.get('refusals',0)+1
                        receipt,response=native_zero_refusal(receipt)
                        if change=='zero_attempted':receipt['action_attempted']='true'
                        code='uncertain_dispatch' if change=='zero_uncertain' else 'controller_rejected_or_uncertain'
                        raise android.AndroidControlError(code,receipt,host_start_ns=start,host_end_ns=finish,
                            snapshot=snapshot,node=node,raw_control_response=response)
                    state['power']+=1;state['on']=True
                    command=cmd(0x33,[],finish+1,max(e.get('commandSequence',0) for e in events)+1)
                    command.update(transportGeneration=0,modelState=deepcopy(data['original_model']));events.append(command)
                    emit()
                else:raise AssertionError('not an actual admitted Main or popup target')
                return android.ActionResult(start,finish,snapshot,node,input_method='semantic_click',control_receipt=receipt)
        owner=case.Owner.__new__(case.Owner);owner.data=data;owner.proof=deepcopy(proof);owner.path=root/case.OWNER
        (root/'jbv1').mkdir();out=root/'jbv1/replay';out.mkdir()
        owner.runner=SimpleNamespace(directory=root,pump=emit,wait=lambda _:None,replay=SimpleNamespace(events=events,
            out_dir=out,health_problem=lambda:''))
        owner.device=Native();owner.driver=j.Jbv1Driver(owner.device,root/'jbv1/android',session_id=data['session_id'],package=j.PACKAGE,read_fields=case.read_fields)
        owner.driver.boot_id=data['boot_id'];owner.driver.observations=deepcopy(proof['android_observations'])
        owner.driver.actions=deepcopy(proof['android_actions'][:8]);owner.driver.actions=owner.driver.actions[:8]
        owner.proof['windows']=owner.proof['windows'][:2]
        # PNG and physical decoders have separate literal/native controls. Keep
        # this test on the actual expiry/Main/native SDK/wire transaction path.
        owner.observe_icon=lambda label,deadline:owner.driver.observe(label+'_independent_ui',deadline_ns=deadline)
        owner.hold=lambda label:{'name':label,'start_ns':tick(),'end_ns':tick()+case.NS}
        return owner,state,tick

    def test_capture_uses_the_unique_display_icon_when_the_warning_is_wrong_or_missing(self):
        for on in (False,True):
            with self.subTest(on=on),TemporaryDirectory() as directory:
                owner,state,tick=self.setup_route(Path(directory),change='wrong_warning')
                owner.evidence_only=True
                with patch.object(case.time,'monotonic_ns',side_effect=tick):
                    if on:
                        intent=owner.control(True)
                        self.assertEqual(intent['command_id'],0x33)
                        owner.source()
                    else:
                        state['expiry']=0
                        owner.popup('display_off',state['original_deadline'])
                self.assertEqual((state['nav'],state['power']),(1,int(on)))
                prior=owner.data['icon_inputs'][-1]['before']
                current=owner.data['display_main']
                self.assertEqual(prior['fields']['frequency'],'24.150')
                self.assertIs(current['fields']['has_alert'],False)
                for row in (prior,current):
                    raw=(owner.driver.directory/row['ui_xml_path']).read_bytes()
                    self.assertEqual(hashlib.sha256(raw).hexdigest(),row['ui_xml_sha256'])

    def test_capture_still_refuses_unknown_main_or_changed_source_before_display_input(self):
        for change in ('wrong_Main','duplicate_icon','wrong_mode','pid','generation','new_on'):
            with self.subTest(change=change),TemporaryDirectory() as directory:
                owner,state,tick=self.setup_route(Path(directory),change=change)
                owner.evidence_only=True
                with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaises(Incomplete):
                    owner.control(True)
                self.assertEqual((state['nav'],state['power']),(0,0))

    def test_popup_expiry_Main_one_fresh_open_then_On_with_real_capture_and_wire_grade(self):
        with TemporaryDirectory() as directory:
            owner,state,tick=self.setup_route(Path(directory))
            with patch.object(case.time,'monotonic_ns',side_effect=tick):intent=owner.control(True)
            self.assertEqual((state['nav'],state['power']),(1,1))
            route=owner.data['on_popup_navigation']
            self.assertEqual(route['state'],'fresh_popup_observed')
            self.assertEqual(route['initial']['fields']['screen'],'display_popup')
            self.assertEqual(route['main']['fields']['display_icon']['bounds'],[1,1,20,20])
            self.assertEqual(route['popup']['fields']['display_icon']['bounds'],[10,10,100,100])
            self.assertEqual(route['opening_attempts'],1)
            self.assertFalse(intent['power_input_admission']['refresh_used'])
            grade=case.grade_control(owner.runner.replay.events,intent,owner.driver.observations,owner.data,
                owner.data['original_model'],end_index=len(owner.runner.replay.events),closed_ns=intent['closed_ns'])
            self.assertEqual(grade['result'],'PASS');self.assertEqual(grade['app_ui_result'],'INCOMPLETE')
            self.assertEqual(grade['write']['commandID'],0x33)
            for field in ('main','action','popup'):
                changed=deepcopy(owner.data);changed['on_popup_navigation'].pop(field)
                with self.assertRaises((Incomplete,KeyError)):case.grade_control(owner.runner.replay.events,intent,owner.driver.observations,changed,
                    owner.data['original_model'],end_index=len(owner.runner.replay.events),closed_ns=intent['closed_ns'])

    def test_Main_reflow_and_voltage_update_bind_the_native_click_to_the_fresh_icon(self):
        with TemporaryDirectory() as directory:
            owner,state,tick=self.setup_route(Path(directory))
            original=owner.device.snapshot
            main_states=iter((('', '[9,1074][86,1151]'), ('13.8V', '[9,1045][86,1122]')))
            def snapshot(**kwargs):
                ui=original(**kwargs)
                if case.read_fields(ui).get('screen')!='v1':return ui
                tree=ET.fromstring(ui.raw_xml)
                voltage,bounds=next(main_states)
                icon=next(node for node in tree.iter('node') if node.get('resource-id')==case.ICON.resource_id)
                icon.set('bounds',bounds)
                ET.SubElement(tree,'node',{'package':j.PACKAGE,'resource-id':j.PACKAGE+':id/tvBattery',
                    'text':voltage,'bounds':'[30,30][100,60]','visible-to-user':'true'})
                raw=ET.tostring(tree,encoding='unicode')
                return replace(ui,nodes=android.parse_ui(raw),raw_xml=raw)
            owner.device.snapshot=snapshot
            with patch.object(case.time,'monotonic_ns',side_effect=tick):intent=owner.control(True)
            self.assertEqual((state['nav'],state['power']),(1,1))
            route=owner.data['on_popup_navigation']
            source=next(row for row in owner.driver.observations if row['source_id']==route['action']['source_id'])
            self.assertIsNone(route['main']['fields']['v1_voltage'])
            self.assertEqual(source['fields']['v1_voltage'],'13.8')
            self.assertEqual(route['main']['fields']['display_icon']['bounds'],[9,1074,86,1151])
            self.assertEqual(route['action']['target']['bounds'],[9,1045,86,1122])
            self.assertEqual(intent['main_source'],source)
            def grade():
                return case.grade_control(owner.runner.replay.events,intent,owner.driver.observations,owner.data,
                    owner.data['original_model'],end_index=len(owner.runner.replay.events),closed_ns=intent['closed_ns'])
            self.assertEqual(grade()['result'],'PASS')
            target=route['action']['target']
            target['bounds']=[9,1074,86,1151]
            with self.assertRaises(Incomplete):grade()
            target['bounds']=[9,1045,86,1122]
            source['fields']['frequency']='24.150'
            with self.assertRaises(Incomplete):grade()

    def test_real_driver_retains_zero_refusal_then_one_fresh_ON_action_and_final_source_grade(self):
        with TemporaryDirectory() as directory:
            owner,state,tick=self.setup_route(Path(directory),change='zero_refusal')
            with patch.object(case.time,'monotonic_ns',side_effect=tick):intent=owner.control(True)
            self.assertEqual((state['nav'],state['power'],state['refusals']),(1,1,1))
            admission=intent['power_input_admission']
            self.assertTrue(admission['refresh_used']);self.assertEqual(len(admission['attempts']),2)
            self.assertEqual(admission['original_deadline_ns'],intent['deadline_ns'])
            self.assertEqual([a['kind'] for a in owner.driver.actions[-2:]],['display_on','display_on_fresh_admission'])
            grade=case.grade_control(owner.runner.replay.events,intent,owner.driver.observations,owner.data,
                owner.data['original_model'],end_index=len(owner.runner.replay.events),closed_ns=intent['closed_ns'])
            self.assertEqual(grade['result'],'PASS')
            with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaisesRegex(Incomplete,'already consumed'):
                owner.power_input('display_on',intent['before'],intent)
            self.assertEqual(state['power'],1)

    def test_second_or_attempted_or_uncertain_refusal_never_dispatches_power_or_third_controller(self):
        for cause in ('zero_twice','zero_attempted','zero_uncertain'):
            with self.subTest(cause=cause),TemporaryDirectory() as directory:
                owner,state,tick=self.setup_route(Path(directory),change=cause)
                with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaises(android.AndroidControlError):owner.control(True)
                self.assertEqual(state['power'],0)
                self.assertEqual(state['refusals'],2 if cause=='zero_twice' else 1)
                intent=owner.data['intents'][-1]
                with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaises(Incomplete):
                    owner.power_input('display_on',intent['before'],intent)
                self.assertEqual(state['refusals'],2 if cause=='zero_twice' else 1)

    def test_no_input_without_actual_Main_context_or_budget_and_uncertain_open_never_repeats(self):
        for change in ('never_Main','wrong_Main','pid','model','generation','new_on','deadline','uncertain_open'):
            with self.subTest(change=change),TemporaryDirectory() as directory:
                owner,state,tick=self.setup_route(Path(directory),change=change)
                with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaises((Incomplete,android.AndroidError)):
                    owner.control(True)
                self.assertEqual(state['power'],0)
                self.assertEqual(state['nav'],1 if change=='uncertain_open' else 0)
                route=owner.data['on_popup_navigation']
                with patch.object(case.time,'monotonic_ns',side_effect=tick),self.assertRaisesRegex(Incomplete,'already consumed'):
                    owner.timer_on_popup('display_on',route['original_deadline_ns'],route['initial'])
                self.assertEqual(state['nav'],1 if change=='uncertain_open' else 0)




if __name__=='__main__':unittest.main()
