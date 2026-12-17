"""Private live-alert interruption controls; no device calls."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import jbv1_live_interruption as c
from behavior_state import Incomplete
from test_jbv1_background import MODEL, callback

class RecipeTests(unittest.TestCase):
    def recipe(self,*,lost_stop=False,stop_applies=True,reboot_stop=False,graceful=True,stale_return=False,finish_error=False,lost_startup=False,startup_applies=True,startup_snapshot_failure=False,readiness_failure=False,evidence_only=False):
        from android import UiSnapshot,ActionResult,parse_ui
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw)
            state={'foreground':'com.zui.launcher/.drawer.DrawerLauncher','pid':100,'phase':0,'calls':[],'sequence':0,'boot':'b','clock':1_000_000_000}
            class Replay:
                def __init__(self,executable,out_dir,scenario,**kwargs):
                    state['calls'].append('source_create')
                    self.out_dir=Path(out_dir);self.out_dir.mkdir();self.events=[]
                    for name in ('replay_scenario.json','launch-intent.json'):(self.out_dir/name).write_text('{}')
                def record(self,ident=1):
                    state['sequence']+=1;self.events.append(callback(state['sequence'],time.monotonic_ns(),command=ident))
                def start(self):
                    state["owner_before_start"]=json.loads((root/c.OWNER).read_text())["source_started"]
                    self.record();self.events.append({'state':'advertising_state','hiddenAfterSubscribe':True,'advertising':False,
                        'hideAfterSubscribeConfigured':True,'displaySubscribed':True})
                def release_after_idle(self,*a,**k):
                    if readiness_failure:raise c.Incomplete("source readiness failed")
                    return {}
                def health_problem(self):return ''
                def finish(self,completed):
                    if finish_error:raise c.Incomplete('source transport failure')
                    self.events += [{'state':'stopping','sessionTransportActive':True},{'state':'session_transport','active':False},{'state':'stopped'}]
                    result={'events':self.events,'graceful_stop_confirmed':graceful,'lifecycle_completed':completed and graceful}
                    (self.out_dir/'v1replay.log').write_text(''.join('V1REPLAY_EVENT '+json.dumps(e)+'\n' for e in self.events))
                    (self.out_dir/'behavior_replay_result.json').write_text(json.dumps(result))
                    (self.out_dir/'detector-state.json').write_text(json.dumps(MODEL))
                    return result
            def node(resource,text='',clickable=False,package=c.PACKAGE):
                return '<node package="'+package+'" resource-id="'+package+':id/'+resource+'" class="android.widget.TextView" text="'+text+'" visible-to-user="true" enabled="true" clickable="'+str(clickable).lower()+'" bounds="[0,0][100,100]"/>'
            class Device:
                observation_backend='observer'
                def info(self):return SimpleNamespace(serial='fixture-device',boot_id='b')
                def package_info(self,*a):return SimpleNamespace(version_name='2026.11.04',version_code='2026110400')
                adb='adb'
                def screen_timeout_ms(self):return 2_147_483_647
                def launch(self,*a):
                    state['calls'].append('launch')
                    if state['pid'] is None:state['pid']=101
                    if not (lost_startup and not startup_applies and state['calls'].count('launch')==1):
                        state['foreground']=c.PACKAGE+'/.MainActivity'
                    if lost_startup and state['calls'].count('launch')==1:
                        assert json.loads((root/c.STARTUP).read_text())['state']=='launch_intent'
                        raise c.Incomplete('startup reply lost')
                def force_stop(self,*a):
                    saved=json.loads((root/c.OWNER).read_text())
                    assert saved['inputs'][-1]['kind']=='stop_live'
                    state['calls'].append('force_stop')
                    if stop_applies:state['pid']=None
                    if reboot_stop:state['boot']='other'
                    if lost_stop:raise c.Incomplete('lost force-stop reply')
                def snapshot(self,**kwargs):
                    if startup_snapshot_failure and state['calls'].count('launch')==1:raise c.Incomplete('startup snapshot failed')
                    start=time.monotonic_ns();foreground=state['foreground']
                    if foreground.startswith('com.zui.launcher/'):body=node('home',package='com.zui.launcher')
                    elif foreground.endswith('/.MainActivity'):body=node('btConnect','Connect',True)
                    else:
                        body=node('tvJBV1info','2026.11.04 411 v4.1038')+node('tvV1C','GN2')
                        if state['phase'] in (1,3,5):
                            fresh=state['phase']==3 and (not stale_return or state.get('returned_once'))
                            if state['phase']==3:state['returned_once']=True
                            body+=node('tvStatus','1')+node('tvStatus2','L')+node('tvPriorityFrequency','34.850' if fresh else '34.700')+node('tvPriorityBand','Ka band')
                        else:body+=node('tvStatus','L')+node('tvPriorityFrequency','')
                    xml='<hierarchy>'+body+'</hierarchy>'
                    return UiSnapshot(parse_ui(xml),xml,start,time.monotonic_ns(),start/1e9,time.monotonic_ns()/1e9,foreground,state['boot'],
                        observation_backend='observer',observer_apk_sha256='a'*64,observer_protocol='1',observer_version='1.12')
                def process_state(self,*a,**kwargs):
                    start=time.monotonic_ns()
                    return {'boot_id':state['boot'],'pid':state['pid'],'returncode':0 if state['pid'] else 1,'package':c.PACKAGE,'stdout':str(state['pid'])+'\n' if state['pid'] else '',
                            'stderr':'','host_start_ns':start,'host_end_ns':time.monotonic_ns()}
                def semantic_click(self,selector,**kwargs):
                    ui=self.snapshot();target=ui.select_unique(selector);start=time.monotonic_ns()
                    state['calls'].append('connect');state['foreground']=c.PACKAGE+'/.V1Screen';runner.replay.record(0x33)
                    return ActionResult(start,time.monotonic_ns(),ui,target,input_method='semantic_click',
                        control_receipt={'control_action':'click','response_admitted':True,'action_attempted':True,'accepted':True,'observer_apk_sha256':'a'*64,'target_resource_id':c.PACKAGE+':id/btConnect'})
            slots={'activeSlot':0,'slots':[{'alertPersist':4}]}
            audio={'alertVolumeFadeEnabled':False,'speedMuteEnabled':False,'stealthEnabled':False,'voiceVolume':97}
            def no_preference_input(*a,**k):raise AssertionError('background case wrote a preference')
            journal=SimpleNamespace(value={'baseline':{'device':{'proxy_ble':True},'obd':{'enabled':False},'slots':{'enabled':False}}},audio_intent=no_preference_input)
            display={'bleConnected':0x07E0,'hideBleIcon':False,'brightness':237}
            runner=SimpleNamespace(directory=root,camera=object(),capture_finished=False,journal=journal,replay=None,
                args=SimpleNamespace(android_serial='fixture-device',adb='adb',android_observer_apk_sha256='a'*64,replay_executable='not-run',evidence_only=evidence_only),
                expected={'git':'e720346','image':'c9134a2c7'},plan={},checks=[],pump=lambda:None,wait=lambda _:None,
                browser_open=no_preference_input,save_display=no_preference_input,recovery_write=no_preference_input,
                http=SimpleNamespace(display=lambda:deepcopy(display),request=lambda endpoint:deepcopy(audio if endpoint=='/api/audio/settings' else slots)),
                mode=lambda _: {'git':'e720346','image':'c9134a2c7','boot':42,'mode':'normal','slot':1,'persist':4,'enabled':False})
            def target():
                state['calls'].append('observe_target')

            runner.observe_replay_target=target
            runner.status=lambda:runner.mode('normal')
            def clock():
                state['clock']+=1_000_000
                return state['clock']
            runner.wait=lambda seconds:state.update(clock=state['clock']+int(seconds*1e9))
            def phase(runner,index,advance=False):
                if index in (2,3):self.assertIsNone(state['pid'])
                state['phase']=index;runner.replay.record()
                stamp=time.monotonic_ns();runner.replay.events.append({'state':'stimulus_requested','expected':{'phase':'external_'+str(index)}})
                return {'accepted_ns':stamp,'phase_index':index}
            def awake(*a,**k):
                state['calls'].append('awake');(root/c.j.AWAKE_FILE).write_text('{}')
            error=None
            with patch.object(c.AndroidDevice,'select',return_value=Device()),patch.object(c,'ReplaySession',Replay), \
                 patch.object(c.j,'_prepare_awake',side_effect=awake), \
                 patch.object(c.j,'_wait_phase',phase),patch.object(c.time,'monotonic_ns',side_effect=clock):
                try:c._run_interruption(runner,deepcopy(MODEL))
                except (c.Incomplete,c.BehaviorFailure) as exc:error=exc
            state['source_owner_retained']=runner.replay is not None
            if readiness_failure and not graceful:
                with patch.object(c.j,'_restore_awake') as timeout,patch.object(c.AndroidDevice,'select') as device_select:
                    with self.assertRaises(c.Incomplete):c.j.restore_android(runner)
                    timeout.assert_called_once();device_select.assert_not_called()
                state['unverified_source_stop_blocked']=True
            proof=json.loads((root/c.PROOF).read_text()) if (root/c.PROOF).exists() else {'collection_completed':False}
            owner=json.loads((root/c.OWNER).read_text()) if (root/c.OWNER).exists() else {}
            state['startup']=json.loads((root/c.STARTUP).read_text())
            return deepcopy(state),proof,owner,error

    def test_live_kill_clear_new_warning_and_one_reconnect_use_real_driver_reader(self):
        state, proof, owner, error = self.recipe()
        self.assertIsNone(error)
        self.assertEqual(state['calls'].count('force_stop'),1)
        self.assertEqual(state['calls'].count('connect'),2)
        self.assertEqual(state['calls'].count('launch'),2)
        self.assertTrue(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual([r['label'] for r in owner['process_reads']],list(c.PROCESS_STAGES))
        self.assertGreaterEqual(proof['stopped_warning_end_ns']-proof['stopped_warning_start_ns'],1_000_000_000)
        self.assertEqual(proof['fresh_warning']['witness']['fields']['frequency'],'34.850')
        self.assertNotEqual(owner['original_pid'],owner['new_pid'])

    def test_readiness_failure_and_uncertain_finish_still_have_durable_source_guard(self):
        state,proof,owner,error=self.recipe(readiness_failure=True,graceful=False)
        self.assertIsNotNone(error)
        self.assertTrue(state['owner_before_start'])
        self.assertTrue(state['source_owner_retained'])
        self.assertTrue(state['unverified_source_stop_blocked'])
        self.assertTrue(owner['source_started'])
        self.assertNotEqual(owner['restoration'],'verified')
        self.assertFalse(proof['collection_completed'])

    def test_applied_startup_reply_loss_is_resolved_by_fresh_Main_and_PID_once(self):
        state, proof, owner, error=self.recipe(lost_startup=True)
        self.assertIsNone(error)
        self.assertEqual(state['calls'].count('launch'),2)
        self.assertEqual(state['startup']['launch_attempts'],1)
        self.assertEqual(state['startup']['transport_outcome'],'uncertain')
        self.assertEqual(state['startup']['state'],'Main_and_process_verified')
        self.assertTrue(proof['collection_completed'])

    def test_unapplied_lost_startup_and_failed_first_snapshot_never_start_source(self):
        for cause in ('unapplied','snapshot'):
            with self.subTest(cause=cause):
                state, proof, owner, error=self.recipe(lost_startup=cause=='unapplied',startup_applies=False,
                    startup_snapshot_failure=cause=='snapshot')
                self.assertIsNotNone(error)
                self.assertEqual(state['calls'].count('launch'),1)
                self.assertEqual(state['calls'].count('force_stop'),0)
                self.assertEqual(state['calls'].count('connect'),0)
                self.assertNotIn('source_create',state['calls'])
                self.assertEqual(owner,{})
                self.assertFalse(proof['collection_completed'])
                self.assertEqual(state['startup']['state'],'unverified')

    def test_lost_stop_reply_resolves_only_by_absence_without_second_kill(self):
        state, proof, owner, error = self.recipe(lost_stop=True)
        self.assertIsNone(error)
        self.assertEqual(state['calls'].count('force_stop'),1)
        self.assertEqual(owner['inputs'][0]['transport_outcome'],'uncertain')
        self.assertTrue(owner['stop_verified'])
        self.assertTrue(proof['collection_completed'])

    def test_unapplied_or_rebooted_stop_refuses_relaunch_and_reconnect(self):
        for cause in ('not_applied','reboot'):
            with self.subTest(cause=cause):
                state, proof, owner, error=self.recipe(lost_stop=True,stop_applies=cause!='not_applied',reboot_stop=cause=='reboot')
                self.assertIsNotNone(error)
                self.assertEqual(state['calls'].count('force_stop'),1)
                self.assertEqual(state['calls'].count('connect'),1)
                self.assertEqual(state['calls'].count('launch'),1)
                self.assertFalse(proof['collection_completed'])

    def test_stale_return_is_failure_even_if_correct_source_model_is_unchanged(self):
        state, proof, owner, error=self.recipe(stale_return=True)
        self.assertIsInstance(error,c.BehaviorFailure)
        self.assertEqual(state['calls'].count('connect'),2)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')

    def test_evidence_only_keeps_stale_warning_and_completes_all_phases_after_reconnect(self):
        state,proof,owner,error=self.recipe(stale_return=True,evidence_only=True)
        self.assertIsNone(error)
        self.assertEqual(state['calls'].count('connect'),2)
        self.assertEqual(state['phase'],6)
        self.assertTrue(proof['collection_completed'])
        self.assertEqual(proof['fresh_warning']['result'],'CAPTURED')
        self.assertEqual(proof['fresh_warning']['witness']['fields']['frequency'],'34.700')
        self.assertEqual(proof['fresh_warning']['settled_witness']['fields']['frequency'],'34.850')
        self.assertEqual(owner['restoration'],'verified')

    def test_evidence_only_cannot_skip_process_or_source_restoration(self):
        for fault in ({'reboot_stop':True}, {'graceful':False}):
            with self.subTest(fault=fault):
                state,proof,owner,error=self.recipe(stale_return=True,evidence_only=True,**fault)
                self.assertIsNotNone(error)
                self.assertFalse(proof['collection_completed'])

    def test_primary_process_failure_survives_independent_source_finish_failure(self):
        state, proof, owner, error = self.recipe(stop_applies=False, finish_error=True)
        self.assertIsInstance(error, c.Incomplete)
        self.assertNotEqual(str(error), 'source transport failure')
        self.assertIn('source transport failure', proof['source_finish_error'])
        self.assertTrue(state['source_owner_retained'])
        self.assertFalse(proof['collection_completed'])

    def test_unconfirmed_source_stop_keeps_owner_for_shared_cleanup(self):
        state, proof, owner, error=self.recipe(graceful=False)
        self.assertIsNotNone(error)
        self.assertTrue(state['source_owner_retained'])
        self.assertFalse(proof['collection_completed'])
        self.assertNotEqual(owner['restoration'],'verified')


class JoinTests(unittest.TestCase):
    def fixture(self):
        from android import UiSnapshot
        from test_jbv1_bench import phase_events
        ms = 1_000_000
        def observed(label, when, fields):
            ui = UiSnapshot((), '<hierarchy/>', when*ms, (when+1)*ms, when/1000, (when+1)/1000,
                c.PACKAGE+'/.V1Screen' if fields.get('connected') else c.PACKAGE+'/.MainActivity', 'b',
                observer_apk_sha256='a'*64)
            row = c.j.observation_record(ui, session_id='s', source_id=label, fields=fields)
            return row
        old_fields = {'screen':'v1','connected':True,'has_alert':True,'band':'ka','frequency':'34.700','counter':'1'}
        old = observed('before_stop',90,old_fields)
        initial_main = observed('initial_main',1,{'screen':'main','connected':False})
        main = observed('new_main',1410,{'screen':'main','connected':False})
        source = observed('reconnect_source',1415,{'screen':'main','connected':False})
        returned = observed('fresh',1440,{**old_fields,'frequency':'34.850'})
        inputs = [{'kind':'stop_live','attempts':1,'request_before_ns':100*ms,'request_after_ns':101*ms},
            {'kind':'launch_after_new_warning','attempts':1,'request_before_ns':1390*ms,'request_after_ns':1391*ms}]
        starts=(92,110,1311,1320,1340,1350,1370,1380,1400,1450)
        processes=[]
        for label,start in zip(c.PROCESS_STAGES,starts):
            pid = 100 if label=='before_live_stop' else 101 if label in ('after_owned_relaunch','after_fresh_warning') else None
            processes.append({'label':label,'package':c.PACKAGE,'boot_id':'b','pid':pid,'returncode':0 if pid else 1,
                'stdout':str(pid)+'\n' if pid else '', 'stderr':'','host_start_ns':start*ms,'host_end_ns':(start+1)*ms})
        controls=[{'control_sequence':index,'expected_phase':'external_'+str(index),
            'request_before_ns':start*ms,'request_after_ns':(start+1)*ms}
            for index,start in enumerate((10,1325,1355,1470,1500,1530),1)]
        events=(phase_events(0,ms//2)+phase_events(1,12*ms)+phase_events(2,1330*ms)+phase_events(3,1360*ms)
            +phase_events(4,1480*ms)+phase_events(5,1510*ms)+phase_events(6,1540*ms))
        by_name={row['label']:row for row in processes}
        def action(label,when,src):
            return {'kind':label,'input_method':'semantic_click','session_id':'s','boot_id':'b',
                'source_id':src['source_id'],'host_bounds_ns':[when*ms,(when+1)*ms],
                'target':{'resource_id':c.PACKAGE+':id/btConnect','text':'Connect'},
                'raw_source':{'sha256':src['ui_xml_sha256']},
                'control_receipt':{'control_action':'click','response_admitted':True,'action_attempted':True,'accepted':True,
                    'target_resource_id':c.PACKAGE+':id/btConnect','observer_apk_sha256':'a'*64}}
        reconnect=action('reconnect_after_live_stop',1420,source)
        proof={'original_process':{'boot_id':'b','pid':100,'returncode':0,'stdout':'100\n','stderr':'','host_start_ns':2*ms,'host_end_ns':3*ms},
            'android_observations':[initial_main,old,main,source,returned],
            'android_actions':[action('initial_connect',3,initial_main),reconnect],
            'stopped_warning_start_ns':111*ms,'stopped_warning_end_ns':1311*ms,
            'stopped_phases':[{'index':index,'before':by_name['before_stopped_phase_'+str(index)],
                'phase':{**c.j.accepted_phase(events,index),'control':controls[index-1]},
                'after':by_name['after_stopped_phase_'+str(index)]} for index in (2,3)],
            'reconnect_action':reconnect,'fresh_warning':{'witness':returned},'qualification_closed_ns':1460*ms}
        owner={'session_id':'s','boot_id':'b','observer_apk_sha256':'a'*64,'original_pid':100,'new_pid':101,
            'before_stop_ui':old,'relaunch_main':main,'inputs':inputs,'process_reads':processes}
        return proof,owner,events,controls

    def test_complete_actual_phase_packet_and_process_boundaries_admit(self):
        proof,owner,events,controls=self.fixture()
        self.assertEqual(c.causal_joins(proof,owner,events,controls)['expected']['frequency'],'34.700')

    def test_missing_wrong_unbound_or_stale_stage_cannot_pass(self):
        for cause in ('no_process','running_while_stopped','wrong_boot','same_pid','no_phase','wrong_control',
                      'old_camera_window','unbound_main','unbound_return','bad_receipt','old_then_new','repeat_stop'):
            with self.subTest(cause=cause):
                proof,owner,events,controls=self.fixture()
                if cause=='no_process':owner['process_reads']=[]
                elif cause=='running_while_stopped':owner['process_reads'][5]['pid']=99
                elif cause=='wrong_boot':owner['process_reads'][4]['boot_id']='other'
                elif cause=='same_pid':owner['new_pid']=100
                elif cause=='no_phase':proof['stopped_phases']=[]
                elif cause=='wrong_control':controls[2]['request_before_ns']=100
                elif cause=='old_camera_window':proof['stopped_warning_start_ns']=10
                elif cause=='unbound_main':owner['relaunch_main']={'fields':{'screen':'main','connected':False}}
                elif cause=='unbound_return':proof['fresh_warning']['witness']={'source_id':'invented'}
                elif cause=='bad_receipt':proof['android_actions'][-1]['control_receipt']['accepted']=False
                elif cause=='repeat_stop':owner['inputs'][0]['attempts']=2
                else:
                    row=deepcopy(proof['android_observations'][-1]);row['host_bounds_ns']=[1430_000_000,1431_000_000]
                    row['source_id']='old';row['fields']['frequency']='34.700';proof['android_observations'].insert(-1,row)
                with self.assertRaises((c.Incomplete,c.BehaviorFailure)):
                    c.causal_joins(proof,owner,events,controls)


class PhysicalTests(unittest.TestCase):
    def fixture(self):
        expected={'frequency':'34.700','band':'ka','direction':'FRONT','counter':'1'}
        rows=[{**expected,'physical_muted':False,'guards':{'counter':120,'status':120},
            'frame_seq':index,'host_monotonic_ns':1_000_000_000+index*5_000_000} for index in range(241)]
        return rows,expected

    def test_every_original_exposure_of_stopped_window_must_remain_readable_warning(self):
        rows,expected=self.fixture()
        result=c.grade_physical(rows,1_000_000_000,2_200_000_000,expected)
        self.assertEqual(result['result'],'PASS')
        self.assertEqual(result['native_frames'],241)
        self.assertEqual(result['max_capture_gap_ns'],5_000_000)
        for cause,wanted in (('wrong','FAIL'),('blank','INCOMPLETE'),('missing','INCOMPLETE'),('edge','INCOMPLETE'),('outside','INCOMPLETE')):
            changed=deepcopy(rows)
            if cause=='wrong':changed[100]['frequency']='34.850'
            elif cause=='blank':changed[100]['frequency']=None
            elif cause=='missing':changed.pop(100)
            elif cause=='outside':changed[0]['host_monotonic_ns']=999_000_000
            else:changed=changed[4:]
            with self.subTest(cause=cause):
                self.assertEqual(c.grade_physical(changed,1_000_000_000,2_200_000_000,expected)['result'],wanted)


class AnalyzerTests(unittest.TestCase):
    def test_offline_entry_rejoins_model_raw_source_actual_ui_and_all_camera_exposures(self):
        from android import UiSnapshot, parse_ui
        for cause, expected in ((None,'PASS'),('wrong_pixel','FAIL'),('unknown_pixel','INCOMPLETE'),
                                ('missing_process',None),('source_hash',None),('model_hash',None),('no_capture',None)):
            with self.subTest(cause=cause),tempfile.TemporaryDirectory() as raw:
                directory=Path(raw)
                android=directory/'jbv1/android';android.mkdir(parents=True)
                replay_dir=directory/'jbv1/replay';replay_dir.mkdir()
                proof,owner,events,controls=JoinTests().fixture()
                for row in proof['android_observations']:
                    def node(identifier,text):
                        return '<node package="'+c.PACKAGE+'" resource-id="'+c.PACKAGE+':id/'+identifier+'" text="'+text+'" visible-to-user="true" enabled="true" bounds="[0,0][100,100]"/>'
                    if row['fields'].get('connected'):
                        body=(node('tvJBV1info','2026.11.04 411 v4.1038')+node('tvV1C','GN2')+node('tvStatus','1')
                            +node('tvStatus2','L')+node('tvPriorityFrequency',row['fields']['frequency'])+node('tvPriorityBand','Ka band'))
                    else:body=node('btConnect','Connect')
                    xml='<hierarchy>'+body+'</hierarchy>'
                    path=android/(row['source_id']+'.xml');path.write_text(xml)
                    ui=UiSnapshot(parse_ui(xml),xml,*row['host_bounds_ns'],0.0,0.0,row['foreground_activity'],'b')
                    row['fields']=c.j.read_v1_fields(ui)
                    row['ui_xml_path']=path.name;row['ui_xml_sha256']=c.sha(path)
                for action in proof['android_actions']:
                    src=next(row for row in proof['android_observations'] if row['source_id']==action['source_id'])
                    action['raw_source']['sha256']=src['ui_xml_sha256']
                events=[callback(1,100_000)]+events+[
                    {'state':'stopping','sessionTransportActive':True},
                    {'state':'session_transport','active':False},{'state':'stopped'}]
                result={'events':events,'control_requests':controls,'lifecycle_completed':True,'graceful_stop_confirmed':True}
                (replay_dir/'v1replay.log').write_text(''.join('V1REPLAY_EVENT '+json.dumps(row)+'\n' for row in events))
                (replay_dir/'behavior_replay_result.json').write_text(json.dumps(result))
                (replay_dir/'detector-state.json').write_text(json.dumps(MODEL))
                for name in ('replay_scenario.json','launch-intent.json'):(replay_dir/name).write_text('{}')
                proof['source_artifacts']={p.name:c.sha(p) for p in replay_dir.iterdir()}
                identity={'git':'fixture','image':'image'}
                proof.update(identity=identity,collection_completed=True,
                    fixture_before={'preference_inputs':0},fixture_after={'preference_inputs':0})
                owner.update(identity=identity,original_model=deepcopy(MODEL),restoration='verified',collection_completed=True)
                model=directory/'explicit-model.json';model.write_text(json.dumps(MODEL))
                plan={'identity':identity,'capture_completed':True,'jbv1_fixtures':{'jbv1-live-interruption':
                    {'sha256':c.sha(model),'copied_input_path':model.name,'copied_input_sha256':c.sha(model),
                     'selected_model_path':model.name,'selected_model_sha256':c.sha(model)}}}
                if cause=='missing_process':owner['process_reads']=[]
                elif cause=='source_hash':(replay_dir/'v1replay.log').write_text('changed')
                elif cause=='model_hash':model.write_text('{}')
                elif cause=='no_capture':plan['capture_completed']=False
                (directory/c.PROOF).write_text(json.dumps(proof));(directory/c.OWNER).write_text(json.dumps(owner))
                (directory/'observations.json').write_text(json.dumps(plan))
                called=[]
                class Frames:
                    def __init__(self,path):called.append(path)
                    def native_observations(self,start,end,reader):
                        if reader is not c.j.observe_jbv1_primary:raise AssertionError('different physical reader')
                        rows=[{'band':'ka','frequency':'34.700','direction':'FRONT','counter':'1','physical_muted':False,
                            'guards':{'counter':120,'status':120},'frame_seq':index,'host_monotonic_ns':start+index*5_000_000}
                            for index in range(241)]
                        if cause=='wrong_pixel':rows[100]['frequency']='34.850'
                        if cause=='unknown_pixel':rows[100]['frequency']=None
                        return rows
                if expected is None:
                    with self.assertRaises(c.Incomplete):c.analyze_interruption(directory,frames_factory=Frames)
                    self.assertEqual(called,[])
                else:
                    report=c.analyze_interruption(directory,frames_factory=Frames)
                    self.assertEqual(report[0]['result'],expected)
                    self.assertEqual(report[0]['native_frames'],241)
