"""One installed-version Home / fresh source / same-process return """
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import time
from types import SimpleNamespace

from android import AndroidDevice, parse_ui
from behavior_capture import ReplaySession, RecordedFrames, jbv1_scenario
from behavior_state import BehaviorFailure, Incomplete, atomic_json
import jbv1 as j
from jbv1_controls import _command_valid
from jbv1_programming_contract import MUTATIONS

PACKAGE=j.PACKAGE
V1_SCREEN=PACKAGE+'/.V1Screen'
LAUNCHER='com.zui.launcher/.drawer.DrawerLauncher'
OWNER='jbv1-background-recovery.json'
CHECK='jbv1_background_fresh_warning'
SOURCE='jbv1_background_source_lifecycle'
BADGE='jbv1_background_phone_indicator'
SUITE='jbv1-background'
CHECKS=(CHECK,SOURCE,BADGE,'jbv1_android_restoration')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def same_process(process,boot,pid):
    return (process.get('boot_id')==boot and type(process.get('pid')) is int
            and process.get('pid')==pid and type(process.get('returncode')) is int and process['returncode']==0)


def source_history(events,original,*,final=False):
    if any(e.get('state') in ('notification_dropped','notification_skipped') for e in events):
        raise Incomplete('background source dropped or skipped a required notification')
    commands=[(n,e) for n,e in enumerate(events) if e.get('state')=='detector_command']
    if not commands:
        raise Incomplete('background case has no actual complete source model')
    anchor,first=commands[0]
    generation,seq,stamp=first.get('transportGeneration'),0,0
    if type(generation) is not int or generation<0:
        raise Incomplete('background source lacks its actual transport generation')
    boundary=len(events)
    if final:
        stopping=[(n,e) for n,e in enumerate(events) if e.get('state')=='stopping']
        if (len(stopping)!=1 or stopping[0][1].get('sessionTransportActive') is not True
                or [n for n,e in enumerate(events) if e.get('state')=='stopped']!=[len(events)-1]):
            raise Incomplete('background source lacks its immutable active native stopping boundary')
        boundary=stopping[0][0]
    for index,event in enumerate(events[anchor:],anchor):
        if event.get('state')=='session_transport' and event.get('active') is not True and index<boundary:
            raise Incomplete('background upstream transport retired before native stop')
        if event.get('state')!='detector_command':
            continue
        when,number=event.get('hostMonotonicNs'),event.get('commandSequence')
        if (index>=boundary or type(when) is not int or when<stamp or type(number) is not int or number!=seq+1
                or type(event.get('transportGeneration')) is not int or event['transportGeneration']!=generation):
            raise Incomplete('background source callback sequence, time, session or stop boundary changed')
        seq,stamp=number,when
        command=event.get('commandID')
        if command==0x33:
            if not _command_valid(event,0x33,b''):
                raise Incomplete('background display-on initialization is not canonical')
        elif command in MUTATIONS or command==0x13:
            raise BehaviorFailure('background-only actions unexpectedly caused a detector mutation')
        if not j._same(event.get('modelState'),original):
            raise BehaviorFailure('background source changed a current, saved or unrelated detector field')
    return {'generation':generation,'callbacks':seq,'native_stop_index':boundary if final else None,
            'full_model_original':True,'generic_esp_origin_does_not_identify_phone':True}


class Navigation:
    def __init__(self,runner,driver,proof,original):
        self.runner,self.driver,self.device,self.proof=runner,driver,driver.device,proof
        self.original=deepcopy(original)
        self.path=Path(runner.directory)/OWNER
        self.data={'schema':1,'identity':j._identity(runner.expected),'boot_id':driver.boot_id,
            'session_id':driver.session_id,'observer_apk_sha256':runner.args.android_observer_apk_sha256,'original_model':original,'inputs':[], 'foreign_observations':[],
            'process_observations':[],'collection_completed':False,'source_started':False,'restoration':'required'}
        self.save()

    def save(self):
        atomic_json(self.path,self.data)
        atomic_json(Path(self.runner.directory)/'jbv1/background.json',self.proof)

    def source(self):
        j._pump(self.runner)
        return source_history(self.runner.replay.events,self.original)

    def process(self,label,*,initial=False,deadline_ns=None):
        value=self.device.process_state(PACKAGE,deadline_ns=deadline_ns)
        if initial:
            if (value.get('boot_id')!=self.driver.boot_id or type(value.get('pid')) is not int
                    or value['pid']<=0 or type(value.get('returncode')) is not int or value['returncode']!=0):
                raise Incomplete('background case has no same-boot original running process')
            self.data['pid']=value['pid']
        if not same_process(value,self.driver.boot_id,self.data['pid']):
            raise Incomplete('background/foreground replaced or retired the original app process')
        self.data['process_observations'].append({'label':label,**value})
        self.save()
        return value

    def command_once(self,kind,argv,*,deadline_ns=None):
        allowed={'home':['shell','input','keyevent','3'],
                 'foreground':['shell','am','start','-W','-n',V1_SCREEN,'-f','0x10000000']}
        if kind not in allowed or argv!=allowed[kind]:
            raise Incomplete('unsupported foreground-state input; no command dispatched')
        if any(i['kind']==kind for i in self.data['inputs']):
            raise Incomplete('foreground-state input was already attempted; it is not repeated')
        record={'kind':kind,'argv':argv,'request_before_ns':time.monotonic_ns(),'attempts':1,
                'transport_outcome':'uncertain','event_count':len(self.runner.replay.events),
                'scope':'ADB command completion is not input-delivery acceptance'}
        self.data['inputs'].append(record)
        self.save()
        try:
            output=self.device._run(argv,deadline_ns=deadline_ns)
            name='foreground-command-'+str(len(self.data['inputs']))+'.stdout'
            path=self.driver.directory/name
            with path.open('xb') as stream:stream.write(output)
            record.update(transport_outcome='command_completed',stdout={'path':name,'sha256':sha(path)})
            if kind=='foreground' and re.search(rb'^Status:\s*ok\s*$',output,re.MULTILINE) is None:
                record['transport_outcome']='unconfirmed_activity_status'
        except BaseException as exc:
            record['error']=type(exc).__name__+': '+str(exc)
            if not isinstance(exc,Exception):
                raise
        finally:
            record['request_after_ns']=time.monotonic_ns()
            self.save()
        return record

    def launcher(self,label,*,deadline_ns=None):
        self.process(label+'_before',deadline_ns=deadline_ns)
        ui=self.device.snapshot(deadline_ns=deadline_ns)
        raw=ui.raw_xml.encode()
        name='launcher-'+str(len(self.data['foreign_observations'])+1)+'.xml'
        path=self.driver.directory/name
        with path.open('xb') as stream:stream.write(raw)
        record={'label':label,'path':name,'sha256':sha(path),'boot_id':ui.boot_id,
            'foreground_activity':ui.foreground_activity,'host_bounds_ns':[ui.host_start_ns,ui.host_end_ns],
            'observer_apk_sha256':ui.observer_apk_sha256,'observer_protocol':ui.observer_protocol,
            'observer_version':ui.observer_version,'ui_admitted':False}
        self.data['foreign_observations'].append(record)
        self.save()
        if (ui.boot_id!=self.driver.boot_id or ui.foreground_activity!=LAUNCHER or not ui.nodes
                or ui.nodes[0].package!='com.zui.launcher'
                or ui.observer_apk_sha256!=self.runner.args.android_observer_apk_sha256):
            raise Incomplete('Home did not independently expose the selected Launcher/root and same helper/boot')
        self.process(label+'_after',deadline_ns=deadline_ns)
        self.source()
        record['ui_admitted']=True
        self.save()
        return record

    def home(self):
        before=self.driver.observe('before_home')
        fields=before['fields']
        if (fields.get('connected') is not True or fields.get('has_alert') is not True
                or fields.get('frequency')!='34.700' or fields.get('band')!='ka'):
            raise Incomplete('Home requires its fresh original live Ka warning')
        self.process('before_home',initial=True)
        self.source()
        record=self.command_once('home',['shell','input','keyevent','3'])
        self.proof['badge_window_start_ns']=record['request_before_ns']
        launcher=self.launcher('after_home')
        if launcher['host_bounds_ns'][0]<record['request_after_ns']:
            raise Incomplete('Launcher observation overlaps its Home input')
        self.data['home_before_ui']=before
        self.data['home_observed']=launcher
        self.save()

    def foreground(self,new_phase):
        self.launcher('before_foreground')
        before=self.process('before_foreground_input')
        self.source()
        action=self.command_once('foreground',['shell','am','start','-W','-n',V1_SCREEN,'-f','0x10000000'])
        result=j._wait_app(self.runner,self.driver,{'screen':'v1','connected':True,'has_alert':True,
            'band':'ka','frequency':'34.850','counter':'1'},
            start_ns=max(action['request_after_ns'],new_phase['accepted_ns']),label='fresh_foreground_warning',
            deadline_ns=action['request_after_ns']+45_000_000_000)
        self.process('after_foreground_warning')
        self.source()
        self.proof['foreground_warning']=result
        self.proof['badge_window_end_ns']=result['witness']['host_bounds_ns'][1]
        self.data['foreground_before_process']=before
        self.save()
        return result


def _run_background(runner,original):
    if runner.camera is None or runner.capture_finished or runner.journal is None:
        raise Incomplete('background indicator qualification requires the existing admitted camera/Runner recovery')
    baseline=runner.journal.value['baseline']
    if (baseline['device'].get('proxy_ble') is not True or baseline['obd'].get('enabled') is not False
            or baseline['slots'].get('enabled') is not False):
        raise Incomplete('background case requires original proxy on, OBD and AutoPush off')
    device=AndroidDevice.select(runner.args.android_serial,adb=runner.args.adb,observation_backend='observer',
                               observer_apk_sha256=runner.args.android_observer_apk_sha256)
    info,package=device.info(),device.package_info(PACKAGE)
    if info.serial!=runner.args.android_serial or (package.version_name,package.version_code)!=('2026.11.04','2026110400'):
        raise Incomplete('background case is selected only for the source-inspected tablet/app pair')
    timeout=device.screen_timeout_ms()
    if type(timeout) is not int or timeout<1_800_000:
        raise Incomplete('background case requires an existing awake timeout of at least thirty minutes without writing it')
    j._prepare_awake(runner,device,info,backend='observer',observer_sha256=runner.args.android_observer_apk_sha256)
    directory=Path(runner.directory)/"jbv1";directory.mkdir(mode=0o700)
    app_return={'schema':1,'identity':j._identity(runner.expected),
        'package':PACKAGE,'serial':info.serial,'adb':device.adb,'version_name':package.version_name,
        'version_code':package.version_code,'boot_id':info.boot_id,'observation_backend':'observer',
        'observer_apk_sha256':runner.args.android_observer_apk_sha256,
        'baseline':{'connected':False,'foreground_activity':PACKAGE+'/.MainActivity'},
        'baseline_kind':'explicit_disconnected_Main_return','settings_intents':[],'app_mute_intents':[],
        'app_mute_baseline':False,'app_mute_restoration':'not_needed','restoration':'required'}
    atomic_json(Path(runner.directory)/j.RECOVERY_FILE,app_return)
    device.launch(PACKAGE)
    initial=device.snapshot()
    if initial.boot_id!=info.boot_id or not j._disconnected_main(initial):
        raise Incomplete('background startup did not establish same-boot disconnected Main')
    driver=j.Jbv1Driver(device,directory/'android',session_id='background-'+str(time.monotonic_ns()),
                        package=PACKAGE,read_fields=j.read_v1_fields)
    driver._record(initial,'disconnected_main')
    proof={'schema':1,'identity':j._identity(runner.expected),'checks':[],'collection_completed':False,
        'scope':'same-process Home/Launcher and fresh warning on explicit V1Screen return; no preference inputs or full app-database claim',
        'radio_scope':'continuous observed physical proxy indicator at retained camera cadence; not HCI'}
    runner.plan['jbv1_background']={'proof_file':'jbv1/background.json'}
    nav,error=None,None
    try:
        display=runner.http.display()
        audio=runner.http.request('/api/audio/settings')
        if (display.get('bleConnected')!=0x07E0 or display.get('hideBleIcon') is not False
                or display.get('brightness')!=237 or any(audio.get(k) is not False for k in
                    ('alertVolumeFadeEnabled','speedMuteEnabled','stealthEnabled'))):
            raise Incomplete('background case requires the observed original green/visible/brightness237 indicator and quiet policies off')
        slots=runner.http.request('/api/autopush/slots');slot=slots['activeSlot']
        proof['fixture_admission']={'display':display,'audio':audio,'slots':slots,'screen_timeout_ms':timeout,
                                    'preference_inputs':0}
        normal=runner.mode('normal')
        if normal['persist']!=slots['slots'][slot]['alertPersist'] or normal['enabled'] is not False:
            raise Incomplete('background fixture changed its admitted original persistence or AutoPush-off state')
        proof['normal_before']=normal
        runner.replay=ReplaySession(Path(runner.args.replay_executable),directory/'replay','jbv1',
                                    authored=jbv1_scenario(live_seconds=600))
        atomic_json(runner.replay.out_dir/'detector-state.json',original)
        nav=Navigation(runner,driver,proof,original)
        nav.data['source_started']=True
        nav.save()
        runner.replay.start()
        proof['initial_idle']=runner.replay.release_after_idle(3,pump=runner.pump)
        j._wait_phase(runner,0)
        advertisements=[e for e in runner.replay.events if e.get('state')=='advertising_state']
        hidden=advertisements[-1] if advertisements else {}
        if not (hidden.get('hiddenAfterSubscribe') is True and hidden.get('advertising') is False
                and hidden.get('hideAfterSubscribeConfigured') is True and hidden.get('displaySubscribed') is True):
            raise Incomplete('upstream fixture was not hidden before actual app connection')
        nav.source()
        connect=driver.semantic_click('connect',j._selector('btConnect',text='Connect',clickable=True))
        j._wait_navigation(runner,driver,connect,{'connected':True,'has_alert':False},label='connected_idle',seconds=60)
        phase=j._wait_phase(runner,1,advance=True)
        proof['original_warning']=j._wait_app(runner,driver,{'connected':True,'has_alert':True,'band':'ka',
            'frequency':'34.700','counter':'1'},start_ns=phase['accepted_ns'],label='original_warning')
        runner.wait(1.2)
        nav.home()
        proof['background_phases']=[]
        for index in (2,3):
            nav.launcher('before_background_phase_'+str(index))
            phase=j._wait_phase(runner,index,advance=True)
            nav.source();runner.wait(1.2)
            observed=nav.launcher('after_background_phase_'+str(index))
            proof['background_phases'].append({'phase':phase,'launcher':observed})
        nav.foreground(phase)
        proof['qualification_closed_ns']=time.monotonic_ns()
        proof['qualification_end_event_count']=len(runner.replay.events)
        for index in (4,5,6):
            phase=j._wait_phase(runner,index,advance=True)
            nav.source()
            expected={'connected':True,'has_alert':index==5}
            if index==5:expected.update(band='ka',frequency='34.700',counter='1')
            j._wait_app(runner,driver,expected,start_ns=phase['accepted_ns'],label='tail_'+str(index))
        after=runner.status()
        if any(after[k]!=normal[k] for k in ('git','image','boot','mode','slot','persist','enabled')):
            raise Incomplete('DUT identity/configuration changed during Home and foreground')
        proof['normal_after']=after;proof['collection_completed']=True
    except BaseException as exc:
        error=exc;proof['collection_error']=type(exc).__name__+': '+str(exc)
    finally:
        if runner.replay is not None:
            replay=runner.replay
            result=replay.finish(proof['collection_completed'])
            if result.get('graceful_stop_confirmed') is True:runner.replay=None
            proof['source_artifacts']={name:sha(replay.out_dir/name) for name in
                ('v1replay.log','behavior_replay_result.json','detector-state.json','replay_scenario.json','launch-intent.json')}
            try:
                proof['source_history']=source_history(replay.events,original,final=True)
                if (result.get('graceful_stop_confirmed') is not True
                        or not j._same(json.loads((replay.out_dir/'detector-state.json').read_text()),original)):
                    raise Incomplete('background source did not persist original model and stop gracefully')
                if nav is not None:nav.data['restoration']='verified';nav.save()
                if result.get('lifecycle_completed') is not True:
                    raise Incomplete('background seven-phase source lifecycle is incomplete')
                proof['checks'].append({'check':SOURCE,'result':'PASS'})
            except BaseException as exc:
                proof['checks'].append({'check':SOURCE,'result':'FAIL' if isinstance(exc,BehaviorFailure) else 'INCOMPLETE',
                                        'reason':type(exc).__name__+': '+str(exc)})
                proof['collection_completed']=False
        proof.update(android_observations=driver.observations,android_actions=driver.actions,
                     android_observation_errors=driver.observation_errors)
        proof['checks'].append({'check':CHECK,'result':'PASS' if proof['collection_completed'] else
            'FAIL' if isinstance(error,BehaviorFailure) or any(c['result']=='FAIL' for c in proof['checks']) else 'INCOMPLETE',
            'reason':proof.get('collection_error','same-PID Home and fresh current warning on foreground return')})
        if nav is not None:
            nav.data['collection_completed']=proof['collection_completed'];nav.save()
        atomic_json(directory/'background.json',proof)
        runner.checks.extend(proof['checks'])
    if error is not None:raise error
    if not proof['collection_completed']:raise Incomplete('background collection/source lifecycle is incomplete')
    runner.observe_replay_target()
    after={'display':runner.http.display(),'audio':runner.http.request('/api/audio/settings'),
           'slots':runner.http.request('/api/autopush/slots'),'screen_timeout_ms':device.screen_timeout_ms(),
           'preference_inputs':0}
    proof['fixture_after']=after
    if not j._same(after,proof['fixture_admission']):
        proof['collection_completed']=False
        for result in proof['checks']:
            if result['check']==CHECK:result.update(result='FAIL',reason='background-only workflow changed an admitted fixture preference')
        atomic_json(directory/'background.json',proof)
        raise BehaviorFailure('background-only workflow changed an admitted fixture preference')
    atomic_json(directory/'background.json',proof)
    return []


def grade_badges(rows,start,end):
    base={'check':BADGE,'result':'INCOMPLETE','window_ns':[start,end],'native_frames':len(rows),
          'scope':'all retained physical phone-proxy indicator exposures; not HCI or a zero-duration radio-event guarantee'}
    if (len(rows)<3 or rows[0]['host_monotonic_ns']-start>10_000_000
            or end-rows[-1]['host_monotonic_ns']>10_000_000
            or any(type(r.get('frame_seq')) is not int or type(r.get('host_monotonic_ns')) is not int for r in rows)):
        return {**base,'reason':'physical indicator lacks complete bounded source-frame coverage'}
    gaps=[b['host_monotonic_ns']-a['host_monotonic_ns'] for a,b in zip(rows,rows[1:])]
    if any(b['frame_seq']!=a['frame_seq']+1 or not 0<gap<=10_000_000 for a,b,gap in zip(rows,rows[1:],gaps)):
        return {**base,'reason':'physical indicator has a missing exposure or source timing gap'}
    base.update(max_capture_gap_ns=max(gaps),first_frame=rows[0]['frame_seq'],last_frame=rows[-1]['frame_seq'])
    wrong=[r for r in rows if r.get('state')=='readable' and r.get('color')!='green']
    unknown=[r for r in rows if r.get('state')!='readable']
    return {**base,'result':'FAIL' if wrong else 'INCOMPLETE' if unknown else 'PASS',
            'wrong_frames':wrong[:3],'unreadable_frames':unknown[:3],
            'reason':'readable indicator changed from connected green' if wrong else
                     'at least one original exposure has no complete readable indicator' if unknown else
                     'complete observed indicator remained green across Home through fresh foreground warning'}


def badge_frames(frames,start,end):
    if (type(start) is not int or type(end) is not int or not 0<start<end or end-start>60_000_000_000):
        raise Incomplete('Background native indicator span exceeds the selected sixty-second observation bound')
    rows=[]
    while start<end:
        stop=min(end,start+10_000_000_000)
        chunk=frames.native_observations(start,stop,j.observe_ble_badge)
        if rows and chunk and rows[-1]['frame_seq']==chunk[0]['frame_seq']:
            if not j._same(rows[-1],chunk[0]):raise Incomplete('Background chunk changed an original exposure')
            chunk=chunk[1:]
        rows.extend(chunk);start=stop
    return rows


LAUNCHER_STAGES=('after_home','before_background_phase_2','after_background_phase_2',
                 'before_background_phase_3','after_background_phase_3','before_foreground')


def background_joins(proof,owner,events,controls):
    foreign=owner.get('foreign_observations',[])
    if [row.get('label') for row in foreign]!=list(LAUNCHER_STAGES):
        raise Incomplete('Background proof lacks its complete declared independent Launcher stage set')
    named={row['label']:row for row in foreign}
    inputs=owner.get('inputs',[])
    if [row.get('kind') for row in inputs]!=['home','foreground']:
        raise Incomplete('Background proof lacks its Home/foreground command order')
    home,front=inputs
    for row in inputs:
        if (type(row.get('attempts')) is not int or row['attempts']!=1
                or not j._bounds([row.get('request_before_ns'),row.get('request_after_ns')])):
            raise Incomplete('Background command lacks an actual once-only host bracket')
    if home['request_after_ns']>front['request_before_ns']:
        raise Incomplete('Home/foreground host request order changed')
    for row in foreign:
        bounds=row.get('host_bounds_ns')
        if (not j._bounds(bounds) or bounds[0]<home['request_after_ns'] or bounds[1]>front['request_before_ns']):
            raise Incomplete('Launcher observation does not lie wholly between Home and foreground input')
    if any(b['host_bounds_ns'][0]<a['host_bounds_ns'][1] for a,b in zip(foreign,foreign[1:])):
        raise Incomplete('Background Launcher observations overlap or regress')
    original=owner.get('home_before_ui')
    records=proof.get('android_observations',[])
    original_phase=j.accepted_phase(events,1)
    if (not isinstance(original,dict) or not any(j._same(original,row) for row in records)
            or not j._bounds(original.get('host_bounds_ns')) or original['host_bounds_ns'][1]>home['request_before_ns']
            or original_phase is None or original['host_bounds_ns'][0]<original_phase['accepted_ns']
            or any(original.get('fields',{}).get(k)!=v for k,v in
                   {'screen':'v1','connected':True,'has_alert':True,'band':'ka','frequency':'34.700','counter':'1'}.items())):
        raise Incomplete('Home is not bound to the actual preceding original Ka app observation')
    old=j.grade_state(records,{'screen':'v1','connected':True,'has_alert':True,'band':'ka','frequency':'34.700','counter':'1'},
        session_id=owner['session_id'],boot_id=owner['boot_id'],package=PACKAGE,
        start_ns=original_phase['accepted_ns'],deadline_ns=home['request_before_ns'],check='original_warning')
    j._require_pass(old)
    if not j._same(old.get('witness'),proof.get('original_warning',{}).get('witness')):
        raise Incomplete('Original warning proof does not rejoin its raw app observation and delivered source phase')
    if not j._same(owner.get('home_observed'),named['after_home']):
        raise Incomplete('Home readback does not rejoin the independent Launcher capture')
    phases=proof.get('background_phases',[])
    if len(phases)!=2 or len(controls)!=6:
        raise Incomplete('Background source lacks its declared two transitions or full seven-phase controls')
    for recorded,index in zip(phases,(2,3)):
        phase=j.accepted_phase(events,index)
        control=controls[index-1]
        before=named['before_background_phase_'+str(index)]
        after=named['after_background_phase_'+str(index)]
        if (phase is None or control.get('expected_phase')!='external_'+str(index)
                or control.get('control_sequence')!=index
                or not j._bounds([control.get('request_before_ns'),control.get('request_after_ns')])
                or not before['host_bounds_ns'][1]<=control['request_before_ns']<=control['request_after_ns']<=after['host_bounds_ns'][0]
                or not control['request_before_ns']<=phase['request']['requestedHostMonotonicNs']<=phase['accepted_ns']<=after['host_bounds_ns'][0]
                or not j._same(recorded.get('phase'),{**phase,'control':control})
                or not j._same(recorded.get('launcher'),after)):
            raise Incomplete('Background clear/fresh phase does not rejoin native delivery and its positive Launcher brackets')
    expected=['before_home']
    for label in LAUNCHER_STAGES:expected.extend((label+'_before',label+'_after'))
    expected.extend(('before_foreground_input','after_foreground_warning'))
    processes=owner.get('process_observations',[])
    if [row.get('label') for row in processes]!=expected:
        raise Incomplete('Background process observation stage set is incomplete')
    for row in processes:
        if (not same_process(row,owner['boot_id'],owner['pid']) or row.get('package')!=PACKAGE
                or row.get('stdout','').strip()!=str(owner['pid']) or row.get('stderr')!=''
                or not j._bounds([row.get('host_start_ns'),row.get('host_end_ns')])):
            raise Incomplete('Background process result does not preserve its canonical public API source')
    if any(b['host_start_ns']<a['host_end_ns'] for a,b in zip(processes,processes[1:])):
        raise Incomplete('Background process observations overlap or regress')
    process_by_name={row['label']:row for row in processes}
    for row in foreign:
        before=process_by_name[row['label']+'_before'];after=process_by_name[row['label']+'_after']
        if not before['host_end_ns']<=row['host_bounds_ns'][0]<=row['host_bounds_ns'][1]<=after['host_start_ns']:
            raise Incomplete('Launcher capture lacks wholly bracketing same-process reads')
    home_process=process_by_name['before_home'];front_process=process_by_name['before_foreground_input']
    after_process=process_by_name['after_foreground_warning']
    warning=proof.get('foreground_warning',{}).get('witness')
    if (not original['host_bounds_ns'][1]<=home_process['host_start_ns']<=home_process['host_end_ns']<=home['request_before_ns']
            or front_process['host_end_ns']>front['request_before_ns']
            or not isinstance(warning,dict) or not any(j._same(warning,row) for row in records)
            or not j._bounds(warning.get('host_bounds_ns')) or warning['host_bounds_ns'][0]<front['request_after_ns']
            or warning['host_bounds_ns'][1]>after_process['host_start_ns']):
        raise Incomplete('Background input or returned warning lacks its actual fresh same-process boundary')
    return named


def analyze_background(directory,*,frames_factory=RecordedFrames):
    directory=Path(directory)
    proof=json.loads((directory/'jbv1/background.json').read_text())
    owner=json.loads((directory/OWNER).read_text())
    plan=json.loads((directory/'observations.json').read_text())
    from jbv1_fixture import admit_model_copy
    admit_model_copy(directory,SUITE,owner['original_model'])
    if (proof.get('collection_completed') is not True or owner.get('restoration')!='verified'
            or plan.get('capture_completed') is not True or proof.get('identity')!=plan.get('identity')):
        raise Incomplete('Background analysis needs completed identity-bound source/UI and admitted camera capture')
    if not j._same(proof.get('fixture_admission'),proof.get('fixture_after')) or proof.get('fixture_admission',{}).get('preference_inputs')!=0:
        raise Incomplete('Background case did not preserve its complete admitted fixture preferences')
    replay_dir=directory/'jbv1/replay'
    for name,digest in proof['source_artifacts'].items():
        if Path(name).name!=name or sha(replay_dir/name)!=digest:raise Incomplete('Background source artifact changed')
    replay=json.loads((replay_dir/'behavior_replay_result.json').read_text());events=replay['events']
    raw=[json.loads(line.split('V1REPLAY_EVENT ',1)[1]) for line in (replay_dir/'v1replay.log').read_text().splitlines()
         if 'V1REPLAY_EVENT ' in line]
    if not j._same(raw,[{k:v for k,v in e.items() if k!='observerHostMonotonicNs'} for e in events]):
        raise Incomplete('Background source result does not rejoin the complete immutable native log')
    source_history(events,owner['original_model'],final=True)
    if (replay.get('lifecycle_completed') is not True or replay.get('graceful_stop_confirmed') is not True
            or not j._same(json.loads((replay_dir/'detector-state.json').read_text()),owner['original_model'])):
        raise Incomplete('Background source lacks graceful lifecycle and persisted full original model')
    inputs=owner.get('inputs',[])
    if [i.get('kind') for i in inputs]!=['home','foreground'] or any(i.get('attempts')!=1 for i in inputs):
        raise Incomplete('Background case lacks its exact once-only Home and explicit foreground inputs')
    if (inputs[0].get('argv')!=['shell','input','keyevent','3'] or inputs[1].get('argv')!=[
            'shell','am','start','-W','-n',V1_SCREEN,'-f','0x10000000']):
        raise Incomplete('Background case has an unsupported foreground-state command')
    background_joins(proof,owner,events,replay.get('control_requests',[]))
    android=directory/'jbv1/android'
    for row in owner['foreign_observations']:
        name=row['path'];path=android/name
        if Path(name).name!=name or sha(path)!=row['sha256']:raise Incomplete('Background Launcher source changed')
        nodes=parse_ui(path.read_text())
        if (row.get('ui_admitted') is not True or row.get('boot_id')!=owner['boot_id'] or row.get('foreground_activity')!=LAUNCHER
                or row.get('observer_apk_sha256')!=owner.get('observer_apk_sha256') or not nodes or nodes[0].package!='com.zui.launcher'):
            raise Incomplete('Background Launcher does not rejoin its independent positive native source')
    for row in proof['android_observations']:
        path=android/row['ui_xml_path']
        if Path(row['ui_xml_path']).name!=row['ui_xml_path'] or sha(path)!=row['ui_xml_sha256']:
            raise Incomplete('Background app source changed')
        ui=SimpleNamespace(nodes=parse_ui(path.read_text()),foreground_activity=row['foreground_activity'])
        if not j._same(j.read_v1_fields(ui),row['fields']):raise Incomplete('Background app fields do not reproject from native XML')
    phase=j.accepted_phase(events,3)
    action=inputs[1]
    if phase is None:raise Incomplete('Background fresh source phase is missing')
    returned=j.grade_state(proof['android_observations'],{'screen':'v1','connected':True,'has_alert':True,
        'band':'ka','frequency':'34.850','counter':'1'},session_id=owner['session_id'],boot_id=owner['boot_id'],package=PACKAGE,
        start_ns=max(action['request_after_ns'],phase['accepted_ns']),deadline_ns=action['request_after_ns']+45_000_000_000,
        check='fresh_foreground_warning')
    j._require_pass(returned)
    if not j._same(returned.get('witness'),proof.get('foreground_warning',{}).get('witness')):
        raise Incomplete('Foreground current-warning proof does not rejoin its actual native app observation')
    start,end=proof['badge_window_start_ns'],proof['badge_window_end_ns']
    if start!=inputs[0]['request_before_ns'] or end!=returned['witness']['host_bounds_ns'][1]:
        raise Incomplete('Background physical interval does not bind Home through actual fresh foreground readback')
    rows=badge_frames(frames_factory(directory/'camera'),start,end)
    atomic_json(directory/'jbv1/background-badges.json',{'window_ns':[start,end],'observations':rows})
    result=grade_badges(rows,start,end)
    atomic_json(directory/'jbv1/background-indicator-result.json',result)
    return [result]



def load_background_model(value, *, expected_sha256=None):
    from jbv1_fixture import load_standard_model
    return load_standard_model(value,expected_sha256=expected_sha256)


def run_background(runner):
    from jbv1_fixture import copy_model
    supplied=copy_model(runner,SUITE,loader=load_background_model)
    return _run_background(runner,supplied['model'])


def assert_restored(runner):
    path=Path(runner.directory)/OWNER
    if not path.exists():return 'not_needed'
    owner=json.loads(path.read_bytes())
    if owner.get('source_started') is False and owner.get('identity')==j._identity(runner.expected):return 'not_needed'
    if (owner.get('schema')!=1 or owner.get('identity')!=j._identity(runner.expected)
            or owner.get('source_started') is not True or owner.get('restoration')!='verified'):
        raise Incomplete('background source model remains unverified before app stop')
    return 'verified'
