from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import jbv1_background as c


MODEL={'schemaVersion':1,'v1Version':'4.1038','mode':56,'mainVolume':4,'mutedVolume':0,
       'savedMainVolume':4,'savedMutedVolume':0,'userBytes':[127,255,255,255,255,255],
       'sweepDefinitions':[{'index':0,'lowerMHz':24050,'upperMHz':24150},{'index':1,'lowerMHz':34100,'upperMHz':34200}]}


def callback(seq,when,model=MODEL,command=1):
    raw=bytes([0xAA,0xDA,0xE6,command,1]);raw+=bytes([sum(raw)%256,0xAB])
    return {'state':'detector_command','commandID':command,'commandSequence':seq,'hostMonotonicNs':when,
            'transportGeneration':0,'modelState':deepcopy(model),'accepted':True,'payloadHex':'','commandHex':raw.hex().upper()}


def source():
    return [callback(1,100),callback(2,200),callback(3,300,command=0x33),
            {'state':'stopping','sessionTransportActive':True},{'state':'session_transport','active':False},{'state':'stopped'}]


class SourceTests(unittest.TestCase):
    def test_complete_unchanged_model_native_source_and_final_drain(self):
        self.assertTrue(c.source_history(source(),MODEL,final=True)['full_model_original'])

    def test_model_history_requires_exact_types_even_when_numbers_compare_equal(self):
        for key, value in (("mutedVolume", False), ("mainVolume", 4.0),
                           ("sweepDefinitions", [dict(MODEL["sweepDefinitions"][0], index=False),
                                                 MODEL["sweepDefinitions"][1]])):
            rows = source()
            rows[1]["modelState"][key] = value
            with self.subTest(key=key), self.assertRaises(c.BehaviorFailure):
                c.source_history(rows, MODEL, final=True)

    def test_transient_model_generation_and_mutation_are_not_hidden_by_original_return(self):
        for key,value in (('mode',119),('mainVolume',6),('savedMutedVolume',1),('userBytes',[126,255,255,255,255,255])):
            rows=source();rows[1]['modelState'][key]=value
            with self.subTest(key=key),self.assertRaises(c.BehaviorFailure):c.source_history(rows,MODEL,final=True)
        for ident in (0x13,0x15,0x34,0x35,0x36,0x39):
            rows=source();rows[1]=callback(2,200,command=ident)
            with self.subTest(command=ident),self.assertRaises(c.BehaviorFailure):c.source_history(rows,MODEL,final=True)
        rows=source();rows[1]['transportGeneration']=1
        with self.assertRaises(c.Incomplete):c.source_history(rows,MODEL,final=True)

    def test_late_untimed_retirement_or_missing_stop_or_dropped_frame_refuses(self):
        for extra in ({'state':'session_transport','active':False},{'state':'notification_dropped'},
                      {'state':'notification_skipped'}):
            rows=source();rows.insert(-3,extra)
            with self.subTest(extra=extra),self.assertRaises(c.Incomplete):c.source_history(rows,MODEL,final=True)
        for change in ('missing','duplicate','inactive'):
            rows=source()
            if change=='missing':rows.pop(-3)
            elif change=='duplicate':rows.insert(-3,deepcopy(rows[-3]))
            else:rows[-3]['sessionTransportActive']=False
            with self.subTest(change=change),self.assertRaises(c.Incomplete):c.source_history(rows,MODEL,final=True)


class NavigationTests(unittest.TestCase):
    def fixture(self,root,*,lost=False,pid=100,foreground=c.LAUNCHER):
        directory=root/'jbv1/android';directory.mkdir(parents=True)
        calls=[]
        class Device:
            def _run(self,argv,**kwargs):
                state=json.loads((root/c.OWNER).read_text())
                assert state['inputs'][-1]['argv']==argv and state['inputs'][-1]['attempts']==1
                calls.append(argv)
                if lost:raise c.Incomplete('lost command response')
                return b'Status: ok\n'
            def process_state(self,*a,**kwargs):return {'boot_id':'b','pid':pid,'returncode':0}
            def snapshot(self,**kwargs):
                xml='<hierarchy><node package="com.zui.launcher" visible-to-user="true" enabled="true" bounds="[0,0][100,100]"/></hierarchy>'
                from android import UiSnapshot,parse_ui
                return UiSnapshot(parse_ui(xml),xml,100,200,.1,.2,foreground,'b',
                    observation_backend='observer',observer_apk_sha256='a'*64,observer_protocol='1',observer_version='1.12')
        driver=SimpleNamespace(device=Device(),directory=directory,boot_id='b',session_id='s')
        runner=SimpleNamespace(directory=root,expected={'git':'e720346','image':'c9134a2c7'},replay=SimpleNamespace(events=[]),
                               args=SimpleNamespace(android_observer_apk_sha256='a'*64))
        nav=c.Navigation(runner,driver,{},MODEL);nav.source=lambda:None
        return nav,calls

    def test_home_and_foreground_each_dispatch_once_with_durable_intent_and_no_delivery_claim(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);nav,calls=self.fixture(root)
            home=nav.command_once('home',['shell','input','keyevent','3'])
            front=nav.command_once('foreground',['shell','am','start','-W','-n',c.V1_SCREEN,'-f','0x10000000'])
            self.assertEqual(len(calls),2)
            for r in (home,front):
                self.assertEqual(r['transport_outcome'],'command_completed')
                self.assertNotIn('accepted',r)
                self.assertNotIn('response_admitted',r)
            with self.assertRaises(c.Incomplete):nav.command_once('home',['shell','input','keyevent','3'])
            self.assertEqual(len(calls),2)

    def test_lost_reply_retains_uncertain_once_only_command_without_fallback(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);nav,calls=self.fixture(root,lost=True)
            r=nav.command_once('home',['shell','input','keyevent','3'])
            self.assertEqual(r['transport_outcome'],'uncertain')
            with self.assertRaises(c.Incomplete):nav.command_once('home',['shell','input','keyevent','3'])
            self.assertEqual(len(calls),1)
            self.assertIn('error',json.loads((root/c.OWNER).read_text())['inputs'][0])

    def test_unsupported_command_refuses_before_any_input(self):
        with tempfile.TemporaryDirectory() as raw:
            nav,calls=self.fixture(Path(raw))
            for kind,argv in (('home',['shell','input','keyevent','26']),('foreground',['shell','am','start','-n',c.PACKAGE+'/.MainActivity'])):
                with self.subTest(kind=kind),self.assertRaises(c.Incomplete):nav.command_once(kind,argv)
            self.assertEqual(calls,[])

    def test_launcher_capture_is_independent_and_wrong_process_or_foreground_refuses(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);nav,_=self.fixture(root)
            nav.process('original',initial=True)
            observed=nav.launcher('actual_home')
            self.assertTrue(observed['ui_admitted'])
            self.assertEqual(observed['foreground_activity'],c.LAUNCHER)
            self.assertTrue((nav.driver.directory/observed['path']).is_file())
            nav.device.process_state=lambda *a,**k:{'boot_id':'b','pid':101,'returncode':0}
            with self.assertRaises(c.Incomplete):nav.launcher('restarted')
        with tempfile.TemporaryDirectory() as raw:
            nav,_=self.fixture(Path(raw),foreground='com.android.settings/.Settings')
            nav.process('original',initial=True)
            with self.assertRaises(c.Incomplete):nav.launcher('foreign')

    def test_reused_pid_on_changed_boot_and_boolean_pid_are_refused(self):
        for process in ({'boot_id':'other','pid':100,'returncode':0},{'boot_id':'b','pid':True,'returncode':0},
                        {'boot_id':'b','pid':100,'returncode':False},{'boot_id':'b','pid':None,'returncode':1}):
            with self.subTest(process=process):self.assertFalse(c.same_process(process,'b',100))


class BadgeTests(unittest.TestCase):
    def rows(self):
        return [{'frame_seq':n,'host_monotonic_ns':100_000_000+n*5_000_000,'state':'readable','color':'green'} for n in range(10)]

    def test_every_exposure_green_and_actual_gap_count_are_recorded(self):
        entry = c
        result=entry.grade_badges(self.rows(),100_000_000,145_000_000)
        self.assertEqual(result['result'],'PASS');self.assertEqual(result['native_frames'],10)
        self.assertEqual(result['max_capture_gap_ns'],5_000_000)

    def test_one_red_exposure_cannot_be_hidden_by_later_green_and_unknown_is_not_pass(self):
        entry = c
        rows=self.rows();rows[5]['color']='red'
        self.assertEqual(entry.grade_badges(rows,100_000_000,145_000_000)['result'],'FAIL')
        rows=self.rows();rows[5]['state']='unreadable'
        self.assertEqual(entry.grade_badges(rows,100_000_000,145_000_000)['result'],'INCOMPLETE')

    def test_source_gap_or_missing_boundary_withdraws_indicator_continuity(self):
        entry = c
        rows=self.rows();rows.pop(5)
        self.assertEqual(entry.grade_badges(rows,100_000_000,145_000_000)['result'],'INCOMPLETE')
        self.assertEqual(entry.grade_badges(self.rows(),80_000_000,145_000_000)['result'],'INCOMPLETE')


class RecipeTests(unittest.TestCase):
    def recipe(self,*,restart_on_return=False,graceful=True,preference_drift=False,readiness_failure=False):
        from android import UiSnapshot,ActionResult,parse_ui
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw)
            state={'foreground':c.LAUNCHER,'pid':100,'phase':0,'calls':[],'sequence':0}
            class Replay:
                def __init__(self,executable,out_dir,scenario,**kwargs):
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
                adb='adb'
                def info(self):return SimpleNamespace(serial='fixture-device',boot_id='b')
                def package_info(self,*a):return SimpleNamespace(version_name='2026.11.04',version_code='2026110400')
                def screen_timeout_ms(self):return 2_147_483_647
                def launch(self,*a):state['calls'].append('launch');state.update(foreground=c.PACKAGE+'/.MainActivity')
                def snapshot(self,**kwargs):
                    start=time.monotonic_ns();foreground=state['foreground']
                    if foreground==c.LAUNCHER:body=node('home',package='com.zui.launcher')
                    elif foreground.endswith('/.MainActivity'):body=node('btConnect','Connect',True)
                    else:
                        body=node('tvJBV1info','2026.11.04 411 v4.1038')+node('tvV1C','GN2')
                        if state['phase'] in (1,3,5):
                            body+=node('tvStatus','1')+node('tvStatus2','L')+node('tvPriorityFrequency','34.850' if state['phase']==3 else '34.700')+node('tvPriorityBand','Ka band')
                        else:body+=node('tvStatus','L')+node('tvPriorityFrequency','')
                    xml='<hierarchy>'+body+'</hierarchy>'
                    return UiSnapshot(parse_ui(xml),xml,start,time.monotonic_ns(),start/1e9,time.monotonic_ns()/1e9,foreground,'b',
                        observation_backend='observer',observer_apk_sha256='a'*64,observer_protocol='1',observer_version='1.12')
                def process_state(self,*a,**kwargs):
                    start=time.monotonic_ns()
                    return {'boot_id':'b','pid':state['pid'],'returncode':0,'package':c.PACKAGE,'stdout':str(state['pid'])+'\n',
                            'stderr':'','host_start_ns':start,'host_end_ns':time.monotonic_ns()}
                def semantic_click(self,selector,**kwargs):
                    ui=self.snapshot();target=ui.select_unique(selector);start=time.monotonic_ns()
                    state['calls'].append('connect');state['foreground']=c.V1_SCREEN;runner.replay.record(0x33)
                    return ActionResult(start,time.monotonic_ns(),ui,target,input_method='semantic_click',
                        control_receipt={'control_action':'click','response_admitted':True,'action_attempted':True,'accepted':True})
                def _run(self,argv,**kwargs):
                    state['calls'].append(argv)
                    saved=json.loads((root/c.OWNER).read_text())
                    assert saved['inputs'][-1]['argv']==argv
                    if argv==['shell','input','keyevent','3']:state['foreground']=c.LAUNCHER;return b''
                    assert argv==['shell','am','start','-W','-n',c.V1_SCREEN,'-f','0x10000000']
                    state['foreground']=c.V1_SCREEN
                    if restart_on_return:state['pid']+=1
                    return b'Status: ok\n'
            slots={'activeSlot':0,'slots':[{'alertPersist':4}]}
            audio={'alertVolumeFadeEnabled':False,'speedMuteEnabled':False,'stealthEnabled':False,'voiceVolume':97}
            def no_preference_input(*a,**k):raise AssertionError('background case wrote a preference')
            journal=SimpleNamespace(value={'baseline':{'device':{'proxy_ble':True},'obd':{'enabled':False},'slots':{'enabled':False}}},audio_intent=no_preference_input)
            display={'bleConnected':0x07E0,'hideBleIcon':False,'brightness':237}
            runner=SimpleNamespace(directory=root,camera=object(),capture_finished=False,journal=journal,
                args=SimpleNamespace(android_serial='fixture-device',adb='adb',android_observer_apk_sha256='a'*64,replay_executable='not-run'),
                expected={'git':'e720346','image':'c9134a2c7'},plan={},checks=[],pump=lambda:None,wait=lambda _:None,
                browser_open=no_preference_input,save_display=no_preference_input,recovery_write=no_preference_input,
                http=SimpleNamespace(display=lambda:deepcopy(display),request=lambda endpoint:deepcopy(audio if endpoint=='/api/audio/settings' else slots)),
                mode=lambda _: {'git':'e720346','image':'c9134a2c7','boot':42,'mode':'normal','slot':1,'persist':4,'enabled':False})
            def target():
                state['calls'].append('observe_target')
                if preference_drift:audio['voiceVolume']=96
            runner.observe_replay_target=target
            runner.status=lambda:runner.mode('normal')
            def phase(runner,index,advance=False):
                if index in (2,3):self.assertEqual(state['foreground'],c.LAUNCHER)
                state['phase']=index;runner.replay.record()
                stamp=time.monotonic_ns();runner.replay.events.append({'state':'stimulus_requested','expected':{'phase':'external_'+str(index)}})
                return {'accepted_ns':stamp,'phase_index':index}
            def awake(*a,**k):
                state['calls'].append('awake');(root/c.j.AWAKE_FILE).write_text('{}')
            error=None
            with patch.object(c.AndroidDevice,'select',return_value=Device()),patch.object(c,'ReplaySession',Replay), \
                 patch.object(c.j,'_prepare_awake',side_effect=awake), \
                 patch.object(c.j,'_wait_phase',phase):
                try:c._run_background(runner,deepcopy(MODEL))
                except (c.Incomplete,c.BehaviorFailure) as exc:error=exc
            state['source_owner_retained']=runner.replay is not None
            if readiness_failure and not graceful:
                with patch.object(c.j,'_restore_awake') as timeout,patch.object(c.AndroidDevice,'select') as device_select:
                    with self.assertRaises(c.Incomplete):c.j.restore_android(runner)
                    timeout.assert_called_once();device_select.assert_not_called()
                state['unverified_source_stop_blocked']=True
            proof=json.loads((root/'jbv1/background.json').read_text())
            owner=json.loads((root/c.OWNER).read_text())
            return deepcopy(state),proof,owner,error

    def test_readiness_failure_and_uncertain_finish_still_have_durable_source_guard(self):
        state,proof,owner,error=self.recipe(readiness_failure=True,graceful=False)
        self.assertIsNotNone(error)
        self.assertTrue(state['owner_before_start'])
        self.assertTrue(state['source_owner_retained'])
        self.assertTrue(state['unverified_source_stop_blocked'])
        self.assertTrue(owner['source_started'])
        self.assertNotEqual(owner['restoration'],'verified')
        self.assertFalse(proof['collection_completed'])

    def test_real_driver_and_reader_cover_launcher_start_home_two_source_changes_and_current_return(self):
        state,proof,owner,error=self.recipe()
        self.assertIsNone(error)
        self.assertEqual(state['calls'][:2],['awake','launch'])
        self.assertTrue(proof['collection_completed']);self.assertEqual(owner['restoration'],'verified')
        self.assertEqual([i['kind'] for i in owner['inputs']],['home','foreground'])
        self.assertEqual(proof['foreground_warning']['witness']['fields']['frequency'],'34.850')
        self.assertEqual(sum(call==['shell','input','keyevent','3'] for call in state['calls']),1)
        self.assertEqual([r['fields'].get('screen') for r in proof['android_observations'] if r['fields'].get('screen')=='other'],[])
        self.assertEqual(len(owner['foreign_observations']),6)
        self.assertEqual(proof['fixture_admission'],proof['fixture_after'])
        self.assertEqual(proof['normal_before']['persist'],4)

    def test_fresh_warning_in_restarted_process_cannot_rescue_same_process_case(self):
        state,proof,owner,error=self.recipe(restart_on_return=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual(sum(isinstance(call,list) and 'am' in call for call in state['calls']),1)
        self.assertEqual(next(row for row in proof['checks'] if row['check']==c.CHECK)['result'],'INCOMPLETE')

    def test_uncertain_native_source_stop_retains_its_owner_for_independent_runner_cleanup(self):
        state,proof,owner,error=self.recipe(graceful=False)
        self.assertIsNotNone(error)
        self.assertTrue(state['source_owner_retained'])
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'required')

    def test_preference_drift_at_final_read_retains_failure_without_a_recovery_overwrite(self):
        state,proof,owner,error=self.recipe(preference_drift=True)
        self.assertIsInstance(error,c.BehaviorFailure)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(next(row for row in proof['checks'] if row['check']==c.CHECK)['result'],'FAIL')


class BackgroundJoinTests(unittest.TestCase):
    def fixture(self):
        entry = c
        from test_jbv1_bench import phase_events
        from android import UiSnapshot
        ms=1_000_000
        def observation(source,start,frequency):
            ui=UiSnapshot((),'<hierarchy/>',start*ms,(start+1)*ms,start/1000,(start+1)/1000,c.V1_SCREEN,'b')
            return c.j.observation_record(ui,session_id='s',source_id=source,fields={'screen':'v1','connected':True,
                'has_alert':True,'band':'ka','frequency':frequency,'counter':'1'})
        initial=observation('initial',30,'34.700');home_ui=observation('before_home',90,'34.700')
        returned=observation('returned',200,'34.850')
        foreign=[{'label':label,'host_bounds_ns':[start*ms,(start+1)*ms]} for label,start in zip(entry.LAUNCHER_STAGES,(110,120,140,150,170,180))]
        controls=[{'control_sequence':index,'expected_phase':'external_'+str(index),'request_before_ns':start*ms,
                   'request_after_ns':(start+1)*ms} for index,start in enumerate((10,125,155,220,250,280),1)]
        events=phase_events(1,12*ms)+phase_events(2,130*ms)+phase_events(3,160*ms)
        processes=[]
        def process(label,start,end):
            return {'label':label,'boot_id':'b','pid':100,'package':c.PACKAGE,'returncode':0,'stdout':'100\n','stderr':'',
                    'host_start_ns':start,'host_end_ns':end}
        processes.append(process('before_home',92*ms,93*ms))
        for row in foreign:
            start,end=row['host_bounds_ns'];processes.extend((process(row['label']+'_before',start-2*ms,start-ms),
                process(row['label']+'_after',end+ms,end+2*ms)))
        processes.extend((process('before_foreground_input',184*ms,185*ms),process('after_foreground_warning',202*ms,203*ms)))
        proof={'android_observations':[initial,home_ui,returned],'original_warning':{'witness':initial},
            'foreground_warning':{'witness':returned},'background_phases':[
            {'phase':{**c.j.accepted_phase(events,index),'control':controls[index-1]},'launcher':foreign[after]}
            for index,after in ((2,2),(3,4))]}
        owner={'boot_id':'b','session_id':'s','pid':100,'inputs':[
            {'kind':'home','attempts':1,'request_before_ns':100*ms,'request_after_ns':101*ms},
            {'kind':'foreground','attempts':1,'request_before_ns':190*ms,'request_after_ns':191*ms}],
            'home_before_ui':home_ui,'home_observed':foreign[0],'foreign_observations':foreign,'process_observations':processes}
        return proof,owner,events,controls

    def test_actual_phase_packets_launcher_brackets_and_complete_process_stages_rejoin(self):
        entry = c
        proof,owner,events,controls=self.fixture()
        self.assertEqual(len(entry.background_joins(proof,owner,events,controls)),6)

    def test_no_launcher_or_missing_background_phase_cannot_vacuously_pass(self):
        entry = c
        for key in ('foreign_observations','process_observations'):
            proof,owner,events,controls=self.fixture();owner[key]=[]
            with self.subTest(key=key),self.assertRaises(c.Incomplete):entry.background_joins(proof,owner,events,controls)
        proof,owner,events,controls=self.fixture();proof['background_phases']=[]
        with self.assertRaises(c.Incomplete):entry.background_joins(proof,owner,events,controls)

    def test_phase_before_home_or_outside_launcher_brackets_or_unbound_control_is_refused(self):
        entry = c
        for change in ('home_late','control_early','native_missing','wrong_stored_launcher','wrong_old_warning','changed_pid',
                       'partial_process','stale_final_pid','fabricated_returned_ui'):
            proof,owner,events,controls=self.fixture()
            if change=='home_late':owner['inputs'][0]['request_after_ns']=135_000_000
            elif change=='control_early':controls[1]['request_before_ns']=100_000_000
            elif change=='native_missing':events=[e for e in events if e.get('stimulusSequence')!=3]
            elif change=='wrong_stored_launcher':proof['background_phases'][0]['launcher']={'label':'fabricated'}
            elif change=='wrong_old_warning':proof['original_warning']['witness']={'source_id':'fabricated'}
            elif change=='changed_pid':owner['process_observations'][5]['pid']=101
            elif change=='partial_process':owner['process_observations'][5].pop('stdout')
            elif change=='stale_final_pid':owner['process_observations'][-1]['host_start_ns']=199_000_000
            elif change=='fabricated_returned_ui':proof['foreground_warning']['witness']={'source_id':'fabricated'}
            with self.subTest(change=change),self.assertRaises(c.Incomplete):entry.background_joins(proof,owner,events,controls)


if __name__=='__main__':unittest.main()
