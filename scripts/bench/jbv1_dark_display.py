"""Selected detector-display OFF/ON through existing Runner; no DUT blanking."""
from copy import deepcopy
import base64
import hashlib
import json
import math
import os
import re
from pathlib import Path
import time
from types import SimpleNamespace

import numpy as np
from PIL import Image

from android import AndroidDevice, AndroidControlError, OBSERVER_VERSION, Selector, parse_ui
from behavior_capture import ReplaySession, RecordedFrames, jbv1_scenario
from behavior_state import BehaviorFailure, Incomplete, atomic_json
import jbv1 as j
import jbv1_live_interruption as app
from jbv1_alerts import _non_target_version_rejection
from jbv1_background import grade_badges
from jbv1_controls import _command_valid, _packet
from jbv1_fixture import copy_model, admit_model_copy, load_standard_model
from jbv1_dark_assets import collect_references, load_collected_references, observe_icon
from jbv1_programming_contract import MUTATIONS, _native_input, _fnv
from jbv1_preferences import _Navigation as PreferenceNavigation, _title
from jbv1_settings import _descendants

OWNER='jbv1-dark-display-recovery.json'
STARTUP='jbv1-dark-display-startup.json'
PROOF='jbv1/dark-display.json'
SUITE='jbv1-dark-display'
WIRE='jbv1_dark_display_wire'
UI='jbv1_dark_display_app_ui'
SOURCE='jbv1_dark_display_source_return'
PHYSICAL='jbv1_dark_display_dut_warning'
CHECKS={WIRE,UI,SOURCE,PHYSICAL,'jbv1_android_restoration'}
load_dark_model=load_standard_model
ICON=Selector(package=j.PACKAGE,resource_id=j.PACKAGE+':id/ivDisplay',class_name='android.widget.ImageView',visible=True,clickable=True)
# Both installed layouts omit Close; the handler has a nullable legacy Close branch.
POPUP_IDS=('tvDisplayAuto','tvDisplayAutoInverse','tvSensorDark')
NS=1_000_000_000


def require(value,reason):
    if not value:raise Incomplete(reason)


def sha(path):return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def evidence_pair(pair):return {k:deepcopy(v) for k,v in pair.items() if k!='raw'}


def read_policy(ui):
    nodes=parse_ui(ui.raw_xml)
    require(ui.foreground_activity.startswith(j.PACKAGE+'/') and not any(n.attributes.get('observation-role') for n in nodes),
            'display policy requires the original full JBV1 hierarchy')
    def unique(suffix):
        matches=[i for i,n in enumerate(nodes) if j._selector(suffix).matches(n)]
        require(len(matches)==1,'display policy toolbar/recycler is missing or ambiguous')
        return matches[0]
    toolbar,recycler=unique('toolbar'),unique('recycler_view')
    labels=[nodes[i].text for i in _descendants(nodes,toolbar) if nodes[i].visible and nodes[i].text]
    require(labels==['V1 display panel'],'display policy is not the native V1 display-panel page')
    area=nodes[recycler].bounds
    def complete(node):
        box=node.bounds
        return (node.visible and len(box)==4 and area[0]<=box[0]<box[2]<=area[2]
                and area[1]<=box[1]<box[3]<=area[3])
    title_nodes=[nodes[i] for i in _descendants(nodes,recycler) if nodes[i].package==j.PACKAGE
        and nodes[i].resource_id=='android:id/title']
    require(sum(n.text=='V1 display mode' for n in title_nodes)==1,
        'mandatory V1 display mode title is missing or duplicated')
    title_counts={n.text:sum(other.text==n.text for other in title_nodes) for n in title_nodes}
    rows={};unobserved=[]
    for index,node in enumerate(nodes):
        if node.parent_index!=recycler:continue
        members=[nodes[k] for k in _descendants(nodes,index)]
        titles=[n for n in members if n.package==j.PACKAGE and n.resource_id=='android:id/title']
        if not titles:continue  # Instruction-only prose has no preference value.
        title=titles[0].text
        summaries=[n for n in members if n.package==j.PACKAGE and n.resource_id=='android:id/summary']
        switches=[n for n in members if n.attributes.get('checkable')=='true']
        good=(len(titles)==1 and bool(title) and title_counts.get(title)==1 and complete(titles[0])
            and len(summaries)<=1 and all(complete(n) for n in summaries)
            and len(switches)<=1 and all(n.package==j.PACKAGE and complete(n)
                and n.attributes.get('checked') in ('true','false') for n in switches)
            and bool(summaries or switches))
        if title=='V1 display mode':good=good and len(summaries)==1 and not switches
        if not good:
            unobserved.append({'title':title or None,'reason':'partial, hidden, duplicate or no complete captured setting value'})
            continue
        value={'summary':summaries[0].text if summaries else None}
        if switches:value['checked']=switches[0].checked
        rows[title]=value
    require(rows.get('V1 display mode',{}).get('summary')=='NO ACTION',
            'selected display case requires freshly observed NO ACTION policy')
    return {'scope':'complete visible native V1 display-panel values only; partial and unseen preferences are not qualified',
        'rows':rows,'mode':'NO ACTION','unobserved_rows':unobserved}


def read_fields(ui):
    nodes=parse_ui(ui.raw_xml)
    base=j.read_v1_fields(SimpleNamespace(nodes=nodes,foreground_activity=ui.foreground_activity))
    try:return {'screen':'display_preferences','display_policy':read_policy(ui)}
    except Incomplete:pass
    icons=[n for n in nodes if ICON.matches(n)]
    context={};context_nodes={}
    for suffix in POPUP_IDS:
        matches=[n for n in nodes if j._selector(suffix).matches(n)]
        if len(matches)==1 and matches[0].text:
            context[suffix]=matches[0].text;context_nodes[suffix]=dict(matches[0].attributes)
    popup=len(icons)==1 and len(context)==len(POPUP_IDS)
    if len(icons)==1:
        # The installed code changes a drawable; it supplies no qualified
        # accessibility Boolean. Raw attributes and PNGs remain independent
        # observations. They cannot acquire a value from wire/expected state.
        base.update(display_ui_on=None,display_ui_qualified=False,
            display_icon={'attributes':dict(icons[0].attributes),'bounds':list(icons[0].bounds)},
            display_ui_reason='drawable state is independently graded from bracketed PNG pixels and owned APK assets')
    if popup:base.update(screen='display_popup',display_popup=context,display_popup_nodes=context_nodes)
    return base


def resolved_samples(*,live_seconds=600):
    """Selected scalar input projected into ReplayEvidence.swift's schema2."""
    rows=[]
    for index,sample in enumerate(jbv1_scenario(live_seconds=live_seconds)['samples']):
        alerts=[]
        if sample['active']:
            alerts=[{'band':'ka','bandMask':2,'frequencyMHz':round(sample['frequencyGHz']*1000),
                'strength':6,'direction':'FRONT','directionMask':32,'priority':True,'junk':False}]
        rows.append({'sourceIndex':index,'offsetSeconds':float(sample['offsetSeconds']),
            'phase':f"external_{sample['phaseIndex']}",'muted':False,'alerts':alerts,'scenarioArrowBlink':False})
    return rows


def admit_resolved(document,*,live_seconds=600):
    from jbv1_programming_contract import _exact
    require(type(document.get('schemaVersion')) is int and document['schemaVersion']==2
        and document.get('origin')=='external' and set(document)=={'schemaVersion','origin','samples'},
        'dark resolved scenario is not the native external schema2')
    actual=deepcopy(document['samples'])
    require(isinstance(actual,list),'dark resolved samples are missing')
    for sample in actual:
        require(isinstance(sample,dict) and type(sample.get('offsetSeconds')) in (int,float),
            'dark resolved source offset is not numeric')
        sample['offsetSeconds']=float(sample['offsetSeconds'])
    require(_exact(actual,resolved_samples(live_seconds=live_seconds)),
        'dark resolved indices/offsets/alerts/flags/checkpoints differ from the selected authored source')
    return actual


def queue_pairs(events):
    pending,accepted={},{}
    previous={'notification_requested':(0,0),'notification_accepted':(0,0)}
    for index,row in enumerate(events):
        state=row.get('state')
        if state in {'notification_dropped','notification_skipped'}:raise Incomplete('dark source dropped/skipped notification')
        if state not in previous:continue
        seq,now=row.get('globalTxSequence'),row.get('hostMonotonicNs')
        require(type(seq) is int and seq>previous[state][0] and type(now) is int and now>=previous[state][1] and now>0,
                'dark source queue identities or clocks are missing/reordered')
        previous[state]=seq,now
        raw=_packet(row)
        require(raw is not None and row.get('characteristic')=='B2CE'
                and row.get('payloadSha256')==hashlib.sha256(raw).hexdigest() and row.get('payloadFnv1a32')==_fnv(raw),
                'dark source queued/accepted bytes lack canonical checksums/hashes')
        if state=='notification_requested':pending[seq]=(index,row)
        else:
            request=pending.get(seq)
            require(request is not None and seq not in accepted and type(row.get('attemptedHostMonotonicNs')) is int
                and request[1]['hostMonotonicNs']<=row['attemptedHostMonotonicNs']<=now
                and all(row.get(k)==request[1].get(k) for k in ('payloadHex','payloadSha256','payloadFnv1a32','characteristic','stimulusSequence','emissionOrdinal')),
                'dark source acceptance lacks unique same-byte queued identity')
            accepted[seq]={'request_index':request[0],'requested':request[1],'event_index':index,'accepted':row,'raw':raw}
    return accepted


def action_bound(intent,records,binding,*,cleanup_only=False):
    action=intent.get('action',{})
    require(sum(r.get('source_id')==action.get('source_id') for r in records)==1
        and intent['before'] in records,'display native source/baseline is not a unique retained observation')
    source=_native_input(intent['before'],action,records,{k:v for k,v in vars(ICON).items() if v is not None})
    if source is None and cleanup_only:
        # A request-only lost reply can own an actual matching source effect
        # for compensation. It never supplies successful control admission.
        receipt=action.get('control_receipt') or {}
        choices=[r for r in records if r.get('source_id')==action.get('source_id')]
        if (len(choices)==1 and action.get('outcome')=='error' and action.get('error_code')=='uncertain_dispatch'
                and action.get('input_method')=='semantic_click' and receipt.get('response_admitted') is False
                and 'accepted' not in receipt and 'action_attempted' not in receipt
                and action.get('session_id')==binding['session_id'] and action.get('boot_id')==binding['boot_id']
                and receipt.get('observer_apk_sha256')==binding['observer_apk_sha256']
                and receipt.get('control_action')=='click' and j._bounds(action.get('host_bounds_ns'))):
            candidate=choices[0];raw=action.get('raw_source') or {}
            payload=json.loads(base64.b64decode(receipt['request_target_base64'],validate=True))
            if (raw.get('sha256')==candidate.get('ui_xml_sha256') and raw.get('host_bounds_ns')==candidate.get('host_bounds_ns')
                    and raw.get('boot_id')==candidate.get('boot_id') and raw.get('foreground_activity')==candidate.get('foreground_activity')
                    and candidate['host_bounds_ns'][1]<=action['host_bounds_ns'][0]
                    and payload.get('selector')=={k:v for k,v in vars(ICON).items() if v is not None}
                    and payload.get('target_steps')==0 and len(payload.get('path',[]))==1
                    and payload['path'][0].get('resource-id')==ICON.resource_id
                    and payload['path'][0].get('class')==ICON.class_name and payload['path'][0].get('package')==j.PACKAGE):
                source=candidate
    require(source is not None and source.get('session_id')==binding['session_id']
            and source.get('boot_id')==binding['boot_id'] and source.get('observer_apk_sha256')==binding['observer_apk_sha256']
            and source.get('fields',{}).get('screen')=='display_popup','display power action lacks actual native popup ownership')
    require(j._bounds(action.get('host_bounds_ns')) and intent['start_ns']<=action['host_bounds_ns'][0]<=action['host_bounds_ns'][1]<=intent['deadline_ns'],
            'display action is outside its original input epoch')
    payload=json.loads(base64.b64decode(action['control_receipt']['request_target_base64'],validate=True))
    context=source['fields'].get('display_popup',{})
    require(set(context)==set(POPUP_IDS),'display action lacks complete native popup context')
    attrs=source['fields']['display_icon']['attributes']
    describe=lambda a:{k:a.get(k,'') for k in ('package','resource-id','text','content-desc','class','bounds')}
    require(payload.get('path')==[describe(attrs)] and type(payload.get('target_steps')) is int and payload['target_steps']==0
            and payload.get('clickable_ancestor') is False and payload.get('checkable_target') is False,
            'native display target differs from the actual original icon node')
    for suffix,guard in zip(POPUP_IDS,payload.get('context',[])):
        require(guard.get('description')==describe(source['fields']['display_popup_nodes'][suffix]),
                'native display context differs from original popup nodes')
    require(payload.get('context')==[],
        'ordinary ImageView semantic click cannot claim native contextual admission')
    guard=intent.get('popup_guard',{})
    main=intent.get('main_source')
    require(main in records and main.get('fields',{}).get('screen')=='v1'
        and main['fields'].get('connected') is True and main['fields'].get('device_generation')=='GN2'
        and guard.get('kind')=='ordinary_semantic_click_with_host_popup_guard' and guard.get('snapshot_calls')==1
        and guard.get('raw_source',{}).get('sha256')==source.get('ui_xml_sha256')
        and guard.get('raw_source',{}).get('host_bounds_ns')==source.get('host_bounds_ns')
        and j._same(guard.get('fields'),source.get('fields'))
        and source['fields']['display_icon']['bounds']!=main['fields']['display_icon']['bounds'],
        'ordinary icon click lacks its actual durable popup source and distinct retained Main geometry')
    return action


def zero_input_icon_refusal(action,records,binding,raw_xml,raw_response):
    """Authenticate the selected native ACTION16 refusal without input."""
    try:
        receipt=action.get('control_receipt') or {}
        expected={'response_admitted':True,'control_error':'target_not_unique','action_attempted':'false',
            'accepted':'unknown','control_action':'click','input_method':'semantic_click','control_protocol':'4',
            'control_version':OBSERVER_VERSION,'action_id':'16','target_role':'anchor','target_steps':0,
            'before_ns':'0','action_start_ns':'0','action_end_ns':'0','target_base64':'','target_actions':''}
        if any(not j._same(receipt.get(k),v) for k,v in expected.items()):return False
        if not isinstance(raw_response,str) or not isinstance(raw_xml,str):return False
        native={}
        for line in raw_response.splitlines():
            if line.startswith('INSTRUMENTATION_RESULT: ') and '=' in line:
                key,value=line[len('INSTRUMENTATION_RESULT: '):].split('=',1)
                if key in native:return False
                native[key]=value
        if (re.findall(r'^INSTRUMENTATION_CODE:.*$',raw_response,re.MULTILINE)!=['INSTRUMENTATION_CODE: 0']
            or any(not j._same(receipt.get(k),v) for k,v in native.items())
            or any(k not in native for k in expected if k not in ('response_admitted','input_method','target_steps'))
            or not 0<int(native['device_start_ns'])<=int(native['device_end_ns'])
            or not re.fullmatch(r'[0-9a-f]{32}',receipt.get('request',''))):return False
        sources=[r for r in records if r.get('source_id')==action.get('source_id')]
        if len(sources)!=1:return False
        source=sources[0];raw=action.get('raw_source') or {};digest=hashlib.sha256(raw_xml.encode()).hexdigest()
        if (action.get('outcome')!='error' or action.get('error_code')!='controller_rejected_or_uncertain'
            or action.get('kind')!='display_on' or action.get('input_method')!='semantic_click'
            or any(action.get(k)!=binding[k] or source.get(k)!=binding[k] for k in ('session_id','boot_id'))
            or source.get('foreground_activity')!=j.PACKAGE+'/.V1Screen'
            or receipt.get('observer_apk_sha256')!=binding['observer_apk_sha256']
            or source.get('observer_apk_sha256')!=binding['observer_apk_sha256']
            or not j._bounds(action.get('host_bounds_ns')) or not j._bounds(source.get('host_bounds_ns'))
            or source['host_bounds_ns'][1]>action['host_bounds_ns'][0]
            or raw.get('sha256')!=digest or source.get('ui_xml_sha256')!=digest
            or raw.get('host_bounds_ns')!=source['host_bounds_ns'] or raw.get('boot_id')!=binding['boot_id']
            or raw.get('foreground_activity')!=source['foreground_activity']
            or action.get('raw_control_response',{}).get('sha256')!=hashlib.sha256(raw_response.encode()).hexdigest()):return False
        fields=read_fields(SimpleNamespace(raw_xml=raw_xml,foreground_activity=source['foreground_activity']))
        if not j._same(fields,source.get('fields')) or fields.get('screen')!='display_popup':return False
        payload=json.loads(base64.b64decode(receipt['request_target_base64'],validate=True))
        attrs=fields['display_icon']['attributes'];describe=lambda a:{k:a.get(k,'') for k in ('package','resource-id','text','content-desc','class','bounds')}
        target=action.get('target') or {}
        return (j._same(payload.get('selector'),{k:v for k,v in vars(ICON).items() if v is not None})
            and payload.get('path')==[describe(attrs)] and type(payload.get('target_steps')) is int and payload['target_steps']==0
            and payload.get('clickable_ancestor') is False and payload.get('checkable_target') is False
            and payload.get('context')==[] and all(payload.get(k) is None for k in ('expected_checked','guard_steps','guard','value','range','choice_parent'))
            and target.get('resource_id')==ICON.resource_id and target.get('text')==attrs.get('text','')
            and target.get('content_desc')==attrs.get('content-desc','') and target.get('bounds')==fields['display_icon']['bounds'])
    except (ValueError,TypeError,KeyError,IndexError):return False


def verify_power_admission(events,intent,records,binding,original):
    admission=intent.get('power_input_admission')
    if admission is None:return  # Historical single-dispatch controls.
    attempts=admission.get('attempts',[])
    require(admission.get('original_deadline_ns')==intent['deadline_ns'] and len(attempts) in (1,2)
        and j._same(attempts[-1].get('action'),intent.get('action')),'display control admission/actual final action changed')
    if admission.get('refresh_used') is False:
        require(len(attempts)==1,'display controller was repeated without an owned zero-input admission');return
    require(admission.get('refresh_used') is True and intent.get('on') is True and len(attempts)==2,
        'display fresh admission is ON-only and once-only')
    first=admission['first_refusal'];action=first['action']
    require(j._same(attempts[0].get('action'),action)
        and zero_input_icon_refusal(action,records,binding,first['raw_xml'],first['raw_response'])
        and intent['start_ns']<=action['host_bounds_ns'][0]<=action['host_bounds_ns'][1]<=intent['deadline_ns']
        and j._same(next(r for r in records if r['source_id']==action['source_id'])['fields'],intent['before']['fields']),
        'display first refusal is not authenticated zero-input ACTION16')
    row=admission['refresh'];closed=admission['closed_ns']
    require(row in records and j._same(row['fields'],intent['before']['fields'])
        and row['host_bounds_ns'][0]>=action['host_bounds_ns'][1] and row['host_bounds_ns'][1]<=closed
        and closed<=intent['action']['host_bounds_ns'][0]<=intent['deadline_ns']
        and all(row.get(k)==binding[k] for k in ('session_id','boot_id','observer_apk_sha256')),
        'display readmission source is stale, changed or outside its original input window')
    def clock(event):return event.get('hostMonotonicNs',event.get('requestedHostMonotonicNs'))
    relevant={'detector_command','notification_requested','notification_accepted','stimulus_requested'}
    end=max([i+1 for i,e in enumerate(events) if e.get('state') in relevant
        and (type(clock(e)) is not int or clock(e)<=closed)],default=0)
    prefix=events[:end];history=source_history(prefix,original,binding.get('intents',[intent]),records,binding)
    latest,continuity=continued_off(prefix,intent['baseline'],history,now_ns=closed)
    require(history['generation']==admission['source_generation']
        and latest['requested']['hostMonotonicNs']>=action['host_bounds_ns'][1]
        and all(j._same(continuity[k],admission['off_continuity'][k])
            for k in ('generation','phase','anchor_global_tx_sequence','last_owned_power_command'))
        and continuity['latest_global_tx_sequence']>=admission['off_continuity']['latest_global_tx_sequence']
        and j._same(continuity['source_stimulus']['expected'],admission['off_continuity']['source_stimulus']['expected'])
        and j._same(evidence_pair(queue_pairs(prefix).get(admission['live_off']['accepted']['globalTxSequence'],{})),admission['live_off']),
        'display fresh admission lost its actual same-generation OFF continuity')


def source_history(events,original,intents,records,binding,*,final=False):
    commands=[(i,e) for i,e in enumerate(events) if e.get('state')=='detector_command']
    require(commands,'dark source has no actual detector callback')
    anchor,first=commands[0];generation=first.get('transportGeneration');boundary=len(events)
    require(type(generation) is int and generation>=0,'dark source has no native generation')
    transports=[e for e in events[:anchor] if e.get('state')=='session_transport']
    require(transports and transports[-1].get('active') is True,'dark first callback lacks a live original upstream owner')
    if final:
        stop=[i for i,e in enumerate(events) if e.get('state')=='stopping']
        require(len(stop)==1 and events[stop[0]].get('sessionTransportActive') is True
            and [i for i,e in enumerate(events) if e.get('state')=='stopped']==[len(events)-1],
            'dark source lacks unique active native stopping boundary')
        boundary=stop[0]
        require(not any(e.get('state') in {'detector_command','notification_requested','notification_accepted','stimulus_requested'}
                for e in events[boundary+1:]),'dark source has callbacks after native stop')
    pairs=queue_pairs(events)
    if final:
        require({e['globalTxSequence'] for e in events if e.get('state')=='notification_requested'}==set(pairs),
                'final source has an unaccepted queued notification')
    seq,stamp=0,0;writes=[]
    for index,row in enumerate(events):
        if row.get('state')=='session_transport' and anchor<=index<boundary:
            require(row.get('active') is True,'dark source upstream retired before native stop')
        if row.get('state')!='detector_command':continue
        now,number=row.get('hostMonotonicNs'),row.get('commandSequence');pid=row.get('commandID')
        require(index<boundary and type(now) is int and now>=stamp and type(number) is int and number==seq+1
            and type(row.get('transportGeneration')) is int and row['transportGeneration']==generation
            and j._same(row.get('modelState'),original) and row.get('completingCharacteristic')=='B6D4',
            'dark source model/command sequence/generation/clock changed')
        raw=_packet(row,command=True)
        require(_non_target_version_rejection(row) is not None or (type(pid) is int and raw is not None
            and _command_valid(row,pid,raw[5:-2]) and not row.get('rejectionReason')),'dark source command is not canonical accepted detector traffic or explicit accessory rejection')
        if pid in MUTATIONS or pid==0x13:
            if pid not in (0x32,0x33):raise BehaviorFailure('dark case observed an unrelated detector mutation')
            require(_command_valid(row,pid,raw[5:-2]) and (raw[5:-2] in (b'',b'\0',b'\1') if pid==0x32 else raw[5:-2]==b''),
                    'display command has malformed payload')
            owned=[]
            for intent in intents:
                if intent['command_id']==pid and intent.get('action'):
                    action=action_bound(intent,records,binding,cleanup_only=True)
                    if action['host_bounds_ns'][0]<=now<=intent['deadline_ns']:owned.append(intent)
            # Startup may issue already-on33, only before the first selected OFF.
            if pid==0x33 and not owned and (not intents or now<intents[0]['start_ns']):
                prior=[p for p in pairs.values() if p['accepted']['hostMonotonicNs']<=now and len(p['raw'])==15 and p['raw'][3]==0x31]
                require(prior and prior[-1]['raw'][10]&0x0C==0x0C,'startup33 lacks independently returned already-on state')
            else:require(len(owned)==1,'display command is outside its sole owned input epoch')
            writes.append(row)
        seq,stamp=number,now
    return {'generation':generation,'callbacks':seq,'display_commands':writes,'full_model_original':True,
            'native_stop_index':boundary if final else None}


def continued_off(events,off,history,*,now_ns):
    """Admit equivalent OFF heartbeats, never an intervening power/state edge."""
    pairs=queue_pairs(events)
    number=off.get('accepted',{}).get('globalTxSequence')
    require(type(number) is int and number in pairs
        and j._same(evidence_pair(off),evidence_pair(pairs[number]))
        and ('raw' not in off or off['raw']==pairs[number]['raw']),
        'fixture OFF anchor is not a member of the actual same-byte queue history')
    off=pairs[number]  # Reconstruct bytes only from the authenticated actual queue member.
    require(type(history.get('generation')) is int and history['generation']>=0
        and history.get('full_model_original') is True,'fixture OFF continuity lacks its original model/generation audit')
    writes=history.get('display_commands',[])
    require(writes and writes[-1]['commandID']==0x32
        and writes[-1]['hostMonotonicNs']<=off['requested']['hostMonotonicNs'],
        'fixture OFF anchor was superseded by a later power control')
    raw=off['raw']
    require(len(raw)==15 and raw[:5]==bytes.fromhex('AAD8EA3109')
        and raw[10]&0x0C==4 and not raw[10]&1 and not raw[8]&0x10 and not raw[9]&0x10,
        'fixture OFF anchor is uninitialized, ON or muted')
    latest=[p for p in pairs.values() if len(p['raw'])==15 and p['raw'][3]==0x31][-1]
    require(latest['accepted']['globalTxSequence']>=number and latest['raw']==raw,
        'fixture latest returned display is not the same known OFF state')
    for index,row in enumerate(events):
        if index<off['request_index'] or row.get('state') not in ('notification_requested','notification_accepted'):continue
        packet=_packet(row)
        if packet is not None and len(packet)==15 and packet[3]==0x31:
            require(packet==raw,'fixture OFF continuity contains a different or pending display state')
    sequence=off['requested'].get('stimulusSequence')
    stimuli=[(index,e) for index,e in enumerate(events) if e.get('state')=='stimulus_requested']
    anchors=[(index,e) for index,e in stimuli if e.get('stimulusSequence')==sequence]
    require(type(sequence) is int and len(anchors)==1 and anchors[0][0]<off['request_index'],
        'fixture OFF anchor lacks its unique actual source stimulus')
    index,anchor=anchors[0];expected=anchor.get('expected',{})
    require(expected.get('phase')=='external_1' and expected.get('displayOn') is False
        and all(j._same(e.get('expected'),expected) for i,e in stimuli if i>=index),
        'fixture OFF phase or current source state changed')
    source=latest['accepted']
    require(type(now_ns) is int and 0<source['hostMonotonicNs']<=now_ns
        and now_ns-source['hostMonotonicNs']<2*NS,'fixture latest OFF witness is not fresh')
    return latest,{'generation':history['generation'],'phase':expected['phase'],
        'anchor_global_tx_sequence':number,'latest_global_tx_sequence':source['globalTxSequence'],
        'last_owned_power_command':deepcopy(writes[-1]),'source_stimulus':deepcopy(stimuli[-1][1])}


def feedback(events,*,after_ns,before_ns,on):
    pairs=queue_pairs(events)
    rows=[]
    for pair in pairs.values():
        raw=pair['raw'];request=pair['requested'];accepted=pair['accepted']
        if not (len(raw)==15 and raw[:5]==bytes.fromhex('AAD8EA3109') and after_ns<=request['hostMonotonicNs']<=accepted['hostMonotonicNs']<=before_ns):continue
        require(raw[10]&4 and not raw[10]&1 and not raw[8]&0x10 and not raw[9]&0x10,
            'display power feedback is uninitialized or muted')
        if bool(raw[10]&8) is on:rows.append(pair)
    return rows


def main_requirements(evidence_only, *, after_off=False):
    # The source supplies the Ka stimulus. The Main click targets ivDisplay.
    required = {'screen':'v1', 'connected':True}
    if evidence_only or after_off:
        required['device_generation'] = 'GN2'
    if after_off:
        required.update(mode='L', user_muted=False)
    if not evidence_only:
        required.update(has_alert=True, band='ka', frequency='34.700', counter='1')
    return required


def same_main_control(before, current, *, evidence_only=False):
    """Main may reflow between snapshots while its unique ivDisplay control remains eligible."""
    if before.get('screen') != 'v1' or current.get('screen') != 'v1':
        return False
    ignored = {'display_icon','v1_voltage','v1_voltage_text','v1_voltage_visible'}
    if evidence_only:
        # Preserve the changing warning in both XML reads and compare the control context independently.
        if not all(j._same(fields.get(k), v) for k,v in main_requirements(True).items() for fields in (before,current)):
            return False
        ignored.update(('has_alert','band','frequency','counter','table_frequencies',
                        'primary_state','primary_idle_observed','primary_idle_label'))
    def control_fields(fields):
        # Connector voltage updates independently. The native click validates its own current bounds.
        return {k:v for k,v in fields.items() if k not in ignored}
    def icon_identity(fields):
        icon = fields.get('display_icon', {})
        attributes = icon.get('attributes', {})
        bounds = icon.get('bounds')
        if (not isinstance(bounds, list) or len(bounds) != 4 or not all(type(v) is int for v in bounds)
                or not (0 <= bounds[0] < bounds[2] and 0 <= bounds[1] < bounds[3])
                or attributes.get('resource-id') != ICON.resource_id or attributes.get('enabled') != 'true'):
            return None
        return {k:v for k,v in attributes.items() if k != 'bounds'}
    fresh = icon_identity(current)
    return fresh is not None and fresh == icon_identity(before) and j._same(control_fields(before), control_fields(current))


def main_input_source(before, action, observations, *, evidence_only=False):
    source = _native_input(before,action,observations,{k:v for k,v in vars(ICON).items() if v is not None})
    require(source is not None and same_main_control(before['fields'], source['fields'], evidence_only=evidence_only)
            and action['target']['bounds'] == source['fields']['display_icon']['bounds']
            and all(source.get(k) == before.get(k) for k in ('session_id','boot_id','observer_apk_sha256','foreground_activity')),
            'Main navigation does not bind the current semantic display icon and context to the native click')
    return source


def verify_timer_on_route(events,intent,records,binding,original):
    if intent.get('timer_popup_route') is not True:return
    route=binding.get('on_popup_navigation',{})
    main,popup,action=route.get('main',{}),route.get('popup',{}),route.get('action',{})
    expected=main_requirements(False,after_off=True)
    require(intent['on'] is True and route.get('original_deadline_ns')==intent['deadline_ns']
        and route.get('opening_attempts')==1 and route.get('state')=='fresh_popup_observed'
        and main in records and popup in records and j._same(intent['before'],popup)
        and app.running(route.get('process',{}),binding['boot_id'])
        and j._bounds([route['process'].get('host_start_ns'),route['process'].get('host_end_ns')])
        and route['process']['pid']==route.get('owner_pid')
        and main['host_bounds_ns'][1]<=route['process']['host_start_ns']<=route['process']['host_end_ns']
        and all(main.get('fields',{}).get(k)==v for k,v in expected.items())
        and all(r.get(k)==binding[k] for r in (main,popup) for k in ('session_id','boot_id','observer_apk_sha256')),
        'ON timer navigation lacks its sole actual eligible Main and newly captured popup')
    source=main_input_source(main,action,records)
    require(action.get('kind')=='display_on_open_display' and j._bounds(action.get('host_bounds_ns'))
        and route['process']['host_end_ns']<=action['host_bounds_ns'][0]<=action['host_bounds_ns'][1]
        <=popup['host_bounds_ns'][0]<=popup['host_bounds_ns'][1]<=route['closed_ns']<=intent['start_ns']
        and source['fields']['display_icon']['bounds']!=popup['fields']['display_icon']['bounds'],
        'ON timer route does not bind the one existing Main navigation to a fresh popup before power input')
    entries=[r for r in binding.get('icon_inputs',[]) if r.get('kind')=='display_on_open_display']
    require(len(entries)==1 and j._same(entries[0]['before'],main)
        and entries[0].get('popup_guard',{}).get('kind')=='ordinary_semantic_click_with_host_Main_guard'
        and entries[0]['popup_guard'].get('snapshot_calls')==1
        and entries[0]['popup_guard'].get('raw_source',{}).get('sha256')==source['ui_xml_sha256'],
        'ON Main navigation lacks its original durable SDK preflight guard')
    closed=route['closed_ns']
    clock=lambda e:e.get('hostMonotonicNs',e.get('requestedHostMonotonicNs'))
    relevant={'detector_command','notification_requested','notification_accepted','stimulus_requested'}
    end=max([i+1 for i,e in enumerate(events) if e.get('state') in relevant
        and (type(clock(e)) is not int or clock(e)<=closed)],default=0)
    prefix=events[:end];history=source_history(prefix,original,binding['intents'],records,binding)
    latest,continuity=continued_off(prefix,binding['intents'][0]['feedback'],history,now_ns=closed)
    require(history['generation']==route['source_generation']
        and all(j._same(continuity[k],route['off_continuity'][k])
            for k in ('generation','phase','anchor_global_tx_sequence','last_owned_power_command'))
        and continuity['latest_global_tx_sequence']>=route['off_continuity']['latest_global_tx_sequence']
        and j._same(continuity['source_stimulus']['expected'],route['off_continuity']['source_stimulus']['expected'])
        and j._same(evidence_pair(queue_pairs(prefix).get(route['live_off']['accepted']['globalTxSequence'],{})),route['live_off']),
        'ON timer navigation changed original source/model/generation or known OFF continuity')


def grade_control(events,intent,records,binding,original,*,end_index,closed_ns):
    require(type(end_index) is int and 0<end_index<=len(events) and 0<closed_ns<=intent['deadline_ns'],
            'dark control lacks its original immutable time/index closure')
    require(not any(e.get('state') in {'detector_command','notification_requested','notification_accepted','session_transport'}
        and (type(e.get('hostMonotonicNs')) is not int or e['hostMonotonicNs']<=closed_ns) for e in events[end_index:]),
        'dark closed prefix omits an already observed callback')
    action=action_bound(intent,records,binding)
    verify_power_admission(events[:end_index],intent,records,binding,original)
    verify_timer_on_route(events[:end_index],intent,records,binding,original)
    writes=[e for e in events[:end_index] if e.get('state')=='detector_command' and e.get('commandID')==intent['command_id']
            and intent['start_ns']<=e.get('hostMonotonicNs',0)<=min(closed_ns,intent['deadline_ns'])]
    require(len(writes)==1,'display input lacks exactly one actual source command')
    raw_write=_packet(writes[0],command=True)
    require(raw_write is not None and _command_valid(writes[0],intent['command_id'],raw_write[5:-2])
        and (raw_write[5:-2] in (b'',b'\0',b'\1') if intent['command_id']==0x32 else raw_write[5:-2]==b'')
        and writes[0]['hostMonotonicNs']>=action['host_bounds_ns'][0],
        'display source command is malformed, rejected or predates its actual controller dispatch')
    rows=feedback(events[:end_index],after_ns=max(action['host_bounds_ns'][1],writes[0]['hostMonotonicNs']),before_ns=closed_ns,on=intent['on'])
    require(rows,'display command has no fresh queued-and-accepted opposite-state feedback')
    baseline=feedback(events[:end_index],after_ns=1,before_ns=action['host_bounds_ns'][0]-1,on=not intent['on'])
    require(baseline,'display input lacks returned opposite-state baseline')
    require(intent.get('baseline') in [evidence_pair(p) for p in baseline],
        'display input baseline does not rejoin its actual returned packet')
    all_displays=[p for p in queue_pairs(events[:end_index]).values() if len(p['raw'])==15 and p['raw'][3]==0x31]
    latest_before=[p for p in all_displays if p['accepted']['hostMonotonicNs']<action['host_bounds_ns'][0]]
    require(latest_before and bool(latest_before[-1]['raw'][10]&8) is (not intent['on']),
        'display opposite-state baseline was superseded before input')
    wanted=bytes((6,6,0x3F,0x22,0x22,0x0C if intent['on'] else 0x04,0x0C,
                  original['mainVolume']<<4|original['mutedVolume']))
    require(rows[0]['raw'][5:-2]==wanted and baseline[-1]['raw'][5:-2]==wanted[:5]+bytes((wanted[5]^8,))+wanted[6:]
        and all(p['raw'][5:-2]==wanted for p in all_displays
            if rows[0]['accepted']['hostMonotonicNs']<=p['accepted']['hostMonotonicNs']<=closed_ns),
        'display power feedback changed Ka/front/counter/strength/mode/volumes or another transient flag')
    require(all(j._same(e.get('modelState'),original) for e in events[:end_index] if e.get('state')=='detector_command'),
            'display input changed a persistent full-model field')
    witnesses=[r for r in records if r.get('source_id')==intent.get('ui_source_id')]
    require(len(witnesses)==1 and rows[0]['accepted']['hostMonotonicNs']<=witnesses[0]['host_bounds_ns'][0]
        <=witnesses[0]['host_bounds_ns'][1]<=closed_ns,'display app witness is stale or not bound after returned feedback')
    ui=witnesses[0]['fields'].get('display_ui_on')
    return {'result':'PASS','write':writes[0],'feedback':evidence_pair(rows[0]),'ui_source_id':witnesses[0]['source_id'],
        'app_ui_result':'PASS' if type(ui) is bool and ui is intent['on'] and witnesses[0]['fields'].get('display_ui_qualified') is True else 'INCOMPLETE',
        'scope':'actual app input→modeled detector command→locally accepted feedback; no notification-as-DUT-ACK claim'}


class Owner:
    evidence_only=False

    def __init__(self,runner,driver,proof,original):
        self.runner,self.driver,self.device,self.proof=runner,driver,driver.device,proof
        self.evidence_only=getattr(runner.args,'evidence_only',False)
        self.path=Path(runner.directory)/OWNER
        require(not self.path.exists(),'dark owner already exists; no input replay')
        self.data={'schema':1,'identity':j._identity(runner.expected),'session_id':driver.session_id,
            'boot_id':driver.boot_id,'serial':runner.args.android_serial,'adb':runner.args.adb,
            'observer_apk_sha256':runner.args.android_observer_apk_sha256,'original_model':deepcopy(original),
            'pid':proof['original_process']['pid'],'inputs':[],'intents':[],'process_reads':[],
            'source_started':False,'restoration':'required','qualification':'not_collected'}
        self.save()

    def save(self):
        self.proof.update(android_observations=self.driver.observations,android_actions=self.driver.actions,
                          android_observation_errors=self.driver.observation_errors)
        atomic_json(self.path,self.data)
        atomic_json(Path(self.runner.directory)/PROOF,self.proof)

    def process(self,label,*,absent=False):
        row={'label':label,**self.device.process_state(j.PACKAGE)}
        self.data['process_reads'].append(row);self.save()
        require(j._bounds([row.get('host_start_ns'),row.get('host_end_ns')]) and
            (app.stopped(row,self.data['boot_id']) if absent else app.running(row,self.data['boot_id']) and row['pid']==self.data['pid']),
            'dark app process/boot is outside the latest owned PID')
        return row

    def lifecycle(self,kind,*,new_pid=False):
        require(not any(r['kind']==kind for r in self.data['inputs']),'dark process input is once-only')
        if kind=='stop_for_source_return':self.process('before_'+kind)
        elif new_pid:self.process('before_'+kind,absent=True)
        else:self.process('before_'+kind)
        record={'kind':kind,'attempts':1,'request_before_ns':time.monotonic_ns(),'transport_outcome':'uncertain'}
        self.data['inputs'].append(record);self.save()
        try:
            (self.device.force_stop if kind=='stop_for_source_return' else self.device.launch)(j.PACKAGE)
            record['transport_outcome']='command_completed'
        except Exception as exc:record['error']=type(exc).__name__+': '+str(exc)
        finally:record['request_after_ns']=time.monotonic_ns();self.save()
        if kind=='stop_for_source_return':
            row=self.process('after_'+kind,absent=True)
            require(row['host_start_ns']>=record['request_after_ns'],'stopped read overlaps app stop')
            self.data['stop_verified']=True;self.save();return row
        ui=self.driver.observe(kind+'_Main')
        actual=self.device.process_state(j.PACKAGE)
        self.data['process_reads'].append({'label':'after_'+kind,**actual});self.save()
        require(ui['fields']=={'screen':'main','connected':False}
            and ui['host_bounds_ns'][0]>=record['request_after_ns'] and app.running(actual,self.data['boot_id'])
            and actual['host_start_ns']>=ui['host_bounds_ns'][1]
            and (actual['pid']!=self.data['pid'] if new_pid else actual['pid']==self.data['pid']),
            'Main return has no fresh owned process/readback')
        self.data['pid']=actual['pid'];self.save();return ui

    def return_main(self,label,nav):
        """One actual settings Home input, followed only by bounded reads."""
        require(not any(r['kind']==label for r in self.data['inputs']),
                'dark settings Home return is once-only')
        self.process('before_'+label)
        record={'kind':label,'attempts':1,'input_method':'semantic_click',
            'request_before_ns':time.monotonic_ns(),'transport_outcome':'uncertain'}
        self.data['inputs'].append(record);self.save()
        deadline=record['request_before_ns']+30*NS
        error=None
        try:
            record['action']=nav.click(label+'_home',
                j._selector('miHome',content_desc='Home',clickable=True))
            record['transport_outcome']='controller_receipt_retained'
        except Exception as exc:
            error=exc;record['error']=type(exc).__name__+': '+str(exc)
        finally:record['request_after_ns']=time.monotonic_ns();self.save()
        remaining=(deadline-time.monotonic_ns())/NS
        require(remaining>0,'settings Home return exhausted its original read deadline')
        # Neither a completed launch nor an acknowledged Home action is Main.
        # Preserve every read and require the actual destination, without an
        # alternate launch, toolbar input, or repeating an uncertain action.
        nav.wait(label+'_Main',j._disconnected_main,timeout_s=remaining)
        ui=self.driver.observations[-1]
        actual=self.process('after_'+label)
        require(ui['fields']=={'screen':'main','connected':False}
            and ui['host_bounds_ns'][0]>=record['request_after_ns']
            and ui['boot_id']==self.data['boot_id']
            and ui['observer_apk_sha256']==self.data['observer_apk_sha256']
            and actual['host_start_ns']>=ui['host_bounds_ns'][1],
            'settings Home return has no fresh owned Main/process readback')
        record['main']=deepcopy(ui);record['process']=deepcopy(actual)
        record['return_observed']='verified';self.save()
        if error is not None:raise error
        return ui

    def policy(self,label,*,after_source=False):
        if after_source:self.lifecycle('launch_after_source',new_pid=True)
        outer=self
        class Navigation(PreferenceNavigation):
            def click(self,label,selector,**kwargs):
                outer.process('before_'+label)
                return super().click(label,selector,**kwargs)
        nav=Navigation(self.runner,self.device,self.driver,self.proof,Path(self.runner.directory)/PROOF)
        nav.wait(label+'_Main',j._disconnected_main)
        nav.click(label+'_menu',j._selector('btOptions',text='Menu',clickable=True))
        nav.click(label+'_settings',j._selector('tvSettings',text='Settings',clickable=True))
        for title in ('Display','V1 display panel'):
            nav.click(label+'_'+title,_title(title),clickable_ancestor=True)
        _,ui=nav.wait(label+'_policy',lambda ui: self.driver.read_fields(ui).get('screen')=='display_preferences')
        row=self.driver.observations[-1]
        value=read_policy(ui)
        self.data[label]={'witness':deepcopy(row),'policy':value};self.save()
        self.return_main(label+'_return_Main',nav)
        return value

    def source(self,*,final=False,events=None):
        if events is None:j._pump(self.runner);events=self.runner.replay.events
        return source_history(events,self.data['original_model'],self.data['intents'],
            self.driver.observations,self.data,final=final)

    def wait_feedback(self,on,*,after_ns,deadline_ns):
        while time.monotonic_ns()<deadline_ns:
            self.source()
            rows=feedback(self.runner.replay.events,after_ns=after_ns,before_ns=time.monotonic_ns(),on=on)
            if rows:return rows[0]
            self.runner.wait(.05)
        raise Incomplete('fresh returned detector display-power state was not observed in its original deadline')

    def observe_icon(self,label,deadline_ns):
        before=self.driver.observe(label+'_before_png',deadline_ns=deadline_ns)
        path=self.driver.directory/(label+'.png')
        require(not path.exists(),'dark PNG evidence already exists')
        shot=self.device.screenshot(path,deadline_ns=deadline_ns)
        after=self.driver.observe(label+'_after_png',deadline_ns=deadline_ns)
        bounds=[shot['host_start_ns'],shot['host_end_ns']]
        keys=('screen','display_icon','display_popup')
        stable=(all(j._same(before['fields'].get(k),after['fields'].get(k)) for k in keys)
            and all(before.get(k)==after.get(k) for k in ('session_id','boot_id','observer_apk_sha256','foreground_activity')))
        require(j._bounds(bounds) and before['host_bounds_ns'][1]<=bounds[0]<=bounds[1]<=after['host_bounds_ns'][0]
            and after['host_bounds_ns'][1]<=deadline_ns,'dark PNG is outside its original UI/deadline bracket')
        record={'label':label,'before_source_id':before['source_id'],'after_source_id':after['source_id'],
            'png':{'path':path.name,'sha256':sha(path),'host_bounds_ns':bounds},'stable_native_context':stable,
            'display_ui_on':after['fields'].get('display_ui_on') if stable else None,
            'scope':'independent PNG/XML only; no expected/wire-derived UI value'}
        self.proof.setdefault('icon_evidence',[]).append(record);self.save()
        return after

    def icon_click(self,label,before,*,power_intent=None,deadline_ns=None):
        popup=power_intent is not None
        cap=power_intent['deadline_ns'] if popup else deadline_ns
        if popup:
            main=self.data.get('display_main')
            require(main is not None and before['fields']['display_icon']['bounds']!=main['fields']['display_icon']['bounds'],
                'popup icon geometry is not distinguishable from the actual Main navigation icon')
            record=power_intent
            record['main_source']=deepcopy(main)
        else:
            record={'kind':label,'before':deepcopy(before),'attempts':1}
            require(not any(r['kind']==label for r in self.data.setdefault('icon_inputs',[])), 'Main icon navigation is once-only')
            self.data['icon_inputs'].append(record)
        guard={'kind':'ordinary_semantic_click_with_host_popup_guard' if popup else 'ordinary_semantic_click_with_host_Main_guard',
            'snapshot_calls':0,'native_context_acknowledgement':False}
        record['popup_guard']=guard;self.save()
        original_snapshot=self.device.snapshot
        def guarded_snapshot(*args,**kwargs):
            sdk_deadline=kwargs.get('deadline_ns')
            if cap is not None:
                require(type(sdk_deadline) is int and time.monotonic_ns()<sdk_deadline<=cap,
                        'actual SDK snapshot deadline exceeds the original power input window')
            guard['snapshot_calls']+=1
            require(guard['snapshot_calls']==1,'display input requested another SDK preflight')
            # Main may be observed between UI updates. Reacquire only snapshots,
            # under the original controller deadline, before dispatching once.
            # A popup power toggle remains once-only with exact admission.
            for read_index in range(1 if popup else 3):
                if read_index:
                    require(type(sdk_deadline) is int and time.monotonic_ns()<sdk_deadline,
                            'Main did not settle inside its original input deadline')
                snapshot=original_snapshot(*args,**kwargs)
                fields=read_fields(snapshot)
                raw=snapshot.raw_xml.encode() if isinstance(snapshot.raw_xml,str) else snapshot.raw_xml
                path=self.driver.directory/(label+f'-sdk-read-{read_index+1:02d}.xml')
                with path.open('xb') as handle:handle.write(raw)
                source={'path':path.name,'sha256':sha(path),
                    'host_bounds_ns':[snapshot.host_start_ns,snapshot.host_end_ns]}
                if popup:
                    same_control = (all(j._same(fields.get(k),before['fields'].get(k)) for k in ('screen','display_popup'))
                        and fields.get('display_icon',{}).get('bounds') == before['fields']['display_icon']['bounds'])
                else:
                    same_control = same_main_control(before['fields'], fields, evidence_only=self.evidence_only)
                matched=(snapshot.boot_id==self.driver.boot_id
                    and snapshot.observer_apk_sha256==self.data['observer_apk_sha256']
                    and snapshot.foreground_activity==j.PACKAGE+'/.V1Screen'
                    and same_control)
                guard.setdefault('read_attempts',[]).append({'raw_source':source,'fields':deepcopy(fields),
                    'matched':matched,'boot_id':snapshot.boot_id,'observer_apk_sha256':snapshot.observer_apk_sha256,
                    'foreground_activity':snapshot.foreground_activity})
                self.save()
                require(snapshot.boot_id==self.driver.boot_id
                    and snapshot.observer_apk_sha256==self.data['observer_apk_sha256']
                    and snapshot.foreground_activity==j.PACKAGE+'/.V1Screen',
                    'actual SDK pre-input snapshot changed Android identity or activity')
                if matched:break
                sdk_deadline=kwargs.get('deadline_ns')
            require(matched,'actual SDK pre-input snapshot no longer has its exact Main/popup context and icon')
            path=self.driver.directory/(label+'-sdk-guard.xml')
            with path.open('xb') as handle:handle.write(raw)
            guard.update(fields=fields,raw_source={'path':path.name,'sha256':sha(path),
                'host_bounds_ns':[snapshot.host_start_ns,snapshot.host_end_ns]})
            self.save()  # Durable before native ACTION_CLICK dispatch.
            if cap is not None:
                require(time.monotonic_ns()<sdk_deadline<=cap
                    and snapshot.host_end_ns<=sdk_deadline,
                    'SDK shared deadline expired during durable popup guard; no controller dispatch')
            return snapshot
        self.device.snapshot=guarded_snapshot
        try:
            parameters={'deadline_ns':cap} if not popup and cap is not None else {}
            return self.driver.semantic_click(label,ICON,**parameters)
        finally:self.device.snapshot=original_snapshot

    def open_main_popup(self,label,row,deadline_ns):
        action = self.icon_click(label+'_open_display',row,deadline_ns=deadline_ns)
        self.data['display_main'] = deepcopy(main_input_source(row,action,self.driver.observations,
                                                             evidence_only=self.evidence_only))
        self.save()
        return action

    def timer_on_popup(self,label,deadline_ns,row):
        require('on_popup_navigation' not in self.data,'ON popup expiry/navigation admission was already consumed')
        route={'original_deadline_ns':deadline_ns,'start_ns':time.monotonic_ns(),
            'initial':deepcopy(row),'owner_pid':self.data['pid'],'state':'waiting_actual_Main','opening_attempts':0}
        self.data['on_popup_navigation']=route;self.save()
        initial_popup=self.data['intents'][0]['before']['fields']
        # The installed Dialog owns a ten-second dismissal timer. A timer alone
        # never authorizes input: retain reads until the actual Main is present.
        while time.monotonic_ns()<deadline_ns:
            self.source()
            require(all(row.get(k)==self.data[k] for k in ('session_id','boot_id','observer_apk_sha256'))
                and row.get('foreground_activity')==j.PACKAGE+'/.V1Screen',
                'ON expiry read belongs to another Android identity')
            fields=row['fields']
            if fields.get('screen')=='v1':break
            require(j._same(fields,initial_popup),'ON expiry wait observed another popup/context')
            row=self.driver.observe(label+'_wait_actual_expiry_Main',deadline_ns=deadline_ns)
        expected=main_requirements(self.evidence_only,after_off=True)
        require(time.monotonic_ns()<deadline_ns and all(j._same(row['fields'].get(k),v) for k,v in expected.items()),
                'ON dialog expiry did not produce the actual eligible Main inside its original deadline')
        process=self.process(label+'_actual_expiry_Main')
        require(process['host_start_ns']>=row['host_bounds_ns'][1],'ON expiry process read overlaps its actual Main')
        history=self.source();latest,continuity=continued_off(self.runner.replay.events,
            self.data['intents'][0]['feedback'],history,now_ns=time.monotonic_ns())
        route.update(main=deepcopy(row),process=deepcopy(process),before_open_off=evidence_pair(latest),
            source_generation=history['generation'],before_open_continuity=continuity,opening_attempts=1,state='opening_intent')
        self.save()
        count=len(self.driver.actions)
        try:
            route['action']=self.open_main_popup(label,row,deadline_ns)
            route['state']='opening_receipt_retained'
        except BaseException as exc:
            if len(self.driver.actions)>count:route['action']=deepcopy(self.driver.actions[count])
            route.update(state='opening_unverified',error=type(exc).__name__+': '+str(exc));self.save();raise
        self.save()
        while time.monotonic_ns()<deadline_ns:
            popup=self.driver.observe(label+'_new_popup',deadline_ns=deadline_ns)
            require(all(popup.get(k)==self.data[k] for k in ('session_id','boot_id','observer_apk_sha256'))
                and popup.get('foreground_activity')==j.PACKAGE+'/.V1Screen','new ON popup changed Android identity')
            if popup['fields'].get('screen')=='display_popup':
                require(j._same(popup['fields'],initial_popup) and popup['host_bounds_ns'][0]>=route['action']['host_bounds_ns'][1],
                        'new ON popup differs from its original captured controls or precedes its opening')
                history=self.source();closed=time.monotonic_ns()
                latest,continuity=continued_off(self.runner.replay.events,self.data['intents'][0]['feedback'],history,now_ns=closed)
                route.update(popup=deepcopy(popup),closed_ns=closed,state='fresh_popup_observed',
                    live_off=evidence_pair(latest),off_continuity=continuity)
                self.save();return popup
            require(popup['fields'].get('screen')=='v1','ON navigation exposed another UI')
        raise Incomplete('one owned ON popup opening did not produce a fresh popup inside its original deadline')

    def popup(self,label,deadline_ns):
        row=self.driver.observe(label+'_before_popup',deadline_ns=deadline_ns)
        if label=='display_on':return self.timer_on_popup(label,deadline_ns,row)
        if row['fields'].get('screen')!='display_popup':
            required=main_requirements(self.evidence_only)
            require(all(j._same(row['fields'].get(k),v) for k,v in required.items()),
                    'display popup lacks an eligible connected Main context')
            self.process(label+'_before_open')
            self.open_main_popup(label,row,deadline_ns)
        while time.monotonic_ns()<deadline_ns:
            row=self.driver.observe(label+'_popup',deadline_ns=deadline_ns)
            if row['fields'].get('screen')=='display_popup':return row
            self.runner.pump()
        raise Incomplete('actual display quick-change popup was not observed')

    def power_input(self,name,before,intent):
        require('power_input_admission' not in intent,'display input admission was already consumed')
        admission={'original_deadline_ns':intent['deadline_ns'],'refresh_used':False,'attempts':[]}
        intent['power_input_admission']=admission;self.save()
        for attempt in range(2):
            require(time.monotonic_ns()+int(getattr(self.device,'timeout_s',15)*NS)<intent['deadline_ns'],
                    'display controller cannot fit the original power deadline')
            count=len(self.driver.actions)
            admission['attempts'].append({'source_id':before['source_id'],'action_index':count});self.save()
            require(time.monotonic_ns()+int(getattr(self.device,'timeout_s',15)*NS)<intent['deadline_ns'],
                    'durable display intent exhausted the original full controller budget')
            try:
                action=self.icon_click(name if not attempt else name+'_fresh_admission',before,power_intent=intent)
            except BaseException as exc:
                actions=self.driver.actions[count:]
                if actions:
                    intent['action']=deepcopy(actions[0]);admission['attempts'][-1]['action']=deepcopy(actions[0])
                self.save()
                raw_xml=getattr(getattr(exc,'snapshot',None),'raw_xml',None)
                raw_response=getattr(exc,'raw_control_response',None)
                if (attempt or not intent['on'] or not isinstance(exc,AndroidControlError) or len(actions)!=1
                    or not zero_input_icon_refusal(actions[0],self.driver.observations,self.data,raw_xml,raw_response)
                    or actions[0]['host_bounds_ns'][1]>intent['deadline_ns']):raise
                admission.update(refresh_used=True,first_refusal={'action':deepcopy(actions[0]),
                    'raw_xml':raw_xml,'raw_response':raw_response,'popup_guard':deepcopy(intent['popup_guard'])})
                self.save()  # Consumed zero-input exception precedes all fresh reads and any new dispatch.
                row=self.driver.observe(name+'_zero_input_refresh',deadline_ns=intent['deadline_ns'])
                require(row['source_id']!=actions[0]['source_id'] and j._bounds(row.get('host_bounds_ns'))
                    and actions[0]['host_bounds_ns'][1]<=row['host_bounds_ns'][0]<=row['host_bounds_ns'][1]<=intent['deadline_ns']
                    and all(row.get(k)==self.data[k] for k in ('session_id','boot_id','observer_apk_sha256'))
                    and row.get('foreground_activity')==j.PACKAGE+'/.V1Screen'
                    and j._same(row['fields'],intent['before']['fields']),
                    'fresh display popup changed, is stale or belongs to another Android identity')
                path=self.driver.directory/row['ui_xml_path']
                require(path.is_file() and not path.is_symlink() and sha(path)==row['ui_xml_sha256']
                    and j._same(read_fields(SimpleNamespace(raw_xml=path.read_bytes(),foreground_activity=row['foreground_activity'])),row['fields']),
                    'fresh display popup does not rejoin its retained raw XML')
                self.process(name+'_before_readmission')
                self.wait_feedback(False,after_ns=actions[0]['host_bounds_ns'][1],deadline_ns=intent['deadline_ns'])
                history=self.source();closed=time.monotonic_ns()
                latest,continuity=continued_off(self.runner.replay.events,intent['baseline'],history,now_ns=closed)
                require(latest['requested']['hostMonotonicNs']>=actions[0]['host_bounds_ns'][1],
                    'display readmission lacks fresh actual OFF feedback after its refused input')
                admission.update(refresh=deepcopy(row),closed_ns=closed,source_generation=history['generation'],
                    off_continuity=continuity,live_off=evidence_pair(latest),live_event_end_index=len(self.runner.replay.events));self.save()
                before=row;continue
            intent['action']=deepcopy(action);admission['attempts'][-1]['action']=deepcopy(action);self.save()
            require(action['host_bounds_ns'][1]<=intent['deadline_ns'],'display action exceeded its original deadline')
            return action
        raise Incomplete('display fresh admission was exhausted')

    def control(self,on):
        name='display_on' if on else 'display_off'
        require([i['on'] for i in self.data['intents']]==([False] if on else []),'display OFF/ON inputs cannot repeat or reorder')
        deadline=time.monotonic_ns()+45*NS
        before=self.popup(name,deadline)
        baseline=self.wait_feedback(not on,after_ns=time.monotonic_ns(),deadline_ns=deadline)
        self.process(name+'_before_input')
        intent={'on':on,'command_id':0x33 if on else 0x32,'before':deepcopy(before),
            'baseline':evidence_pair(baseline),'start_ns':time.monotonic_ns(),'deadline_ns':deadline,'status':'intent_recorded'}
        if on:intent['timer_popup_route']=True
        self.data['intents'].append(intent);self.save()
        intent['action']=self.power_input(name,before,intent)
        self.save()
        fresh=self.wait_feedback(on,after_ns=intent['action']['host_bounds_ns'][1],deadline_ns=deadline)
        ui=self.observe_icon(name,deadline)
        intent.update(feedback=evidence_pair(fresh),ui_source_id=ui['source_id'])
        self.proof.setdefault('windows',[]).append(self.hold(name))
        intent.update(closed_ns=time.monotonic_ns(),live_event_end_index=len(self.runner.replay.events),status='collected')
        require(intent['closed_ns']<=deadline,'display settled physical window exhausted its original response deadline')
        self.save()
        return intent

    def hold(self,label):
        start=time.monotonic_ns();self.process(label+'_hold_start')
        start=time.monotonic_ns();self.runner.wait(1.2);end=time.monotonic_ns()
        self.process(label+'_hold_end');self.source()
        return {'name':label,'start_ns':start,'end_ns':end,'expected':{'band':'ka','frequency':'34.700','counter':'1','direction':'FRONT'}}

    def recover_display_once(self,off):
        replay=self.runner.replay
        require(self.data.get('stop_verified') is True and replay is not None and replay.scenario=='jbv1'
            and replay._released and replay.master_fd is not None and replay.result is None,'p recovery lacks positively stopped app and owned released source')
        self.process('before_fixture_p',absent=True)
        require(not self.data.get('fixture_recovery'),'fixture display toggle was already attempted')
        history=self.source()
        when=time.monotonic_ns()
        latest,continuity=continued_off(replay.events,off,history,now_ns=when)
        transports=[e for e in replay.events if e.get('state')=='session_transport']
        require(transports and transports[-1].get('active') is True,'fixture recovery source is not live')
        path=replay.out_dir/'fixture-display-recovery-intent.json'
        record={'control':'toggle_fixture_display_power','scope':'recovery_only_not_app_command',
            'app_command_emitted':False,'request_before_ns':when,'write_attempts':1,'transport_outcome':'uncertain',
            'source_off':evidence_pair(latest),'off_anchor':evidence_pair(off),'off_continuity':continuity,
            'stopped_process':deepcopy(self.data['process_reads'][-1])}
        self.data['fixture_recovery']=record;self.save()
        # Exclusive fsynced intent precedes the single existing PTY p command.
        with path.open('x') as handle:
            json.dump(record,handle,indent=2);handle.write('\n');handle.flush();os.fsync(handle.fileno())
        fd=os.open(replay.out_dir,os.O_RDONLY)
        try:os.fsync(fd)
        finally:os.close(fd)
        try:
            record['bytes_written']=os.write(replay.master_fd,b'p')
            require(record['bytes_written']==1,'fixture display toggle write is short/uncertain')
            record['transport_outcome']='command_written'
        except BaseException as exc:record['error']=type(exc).__name__+': '+str(exc)
        finally:record['request_after_ns']=time.monotonic_ns();self.save()
        return record

    def restore_live(self):
        self.data['qualification_closed_ns']=self.data.get('qualification_closed_ns',time.monotonic_ns());self.save()
        self.source()
        self.lifecycle('stop_for_source_return')
        now=time.monotonic_ns();deadline=now+15*NS
        while time.monotonic_ns()<deadline:
            self.source()
            pairs=queue_pairs(self.runner.replay.events)
            rows=[p for p in pairs.values() if len(p['raw'])==15 and p['raw'][3]==0x31 and p['requested']['hostMonotonicNs']>=now]
            if rows:
                last=rows[-1]
                if not last['raw'][10]&8:
                    record=self.recover_display_once(last)
                    self.wait_feedback(True,after_ns=record['request_after_ns'],deadline_ns=deadline)
                else:require(last['raw'][10]&0x0C==0x0C and not last['raw'][10]&1,'source return is uninitialized/muted')
                self.process('after_fixture_return',absent=True)
                self.data['transient_display_restoration']='verified';self.save();return
            self.runner.wait(.05)
        raise Incomplete('fresh display ON return was not independently observed')


def grade_icon_evidence(directory,proof,owner):
    """Decode all installed competitors before comparing either authored state."""
    directory=Path(directory)
    assets=proof['app_assets']
    require(assets.get('serial')==owner['serial'] and assets.get('boot_id')==owner['boot_id']
        and j._bounds(assets.get('host_bounds_ns')),
        'dark APK assets belong to another owned Android identity')
    references=load_collected_references(directory/'jbv1/display-assets',assets)
    named={r['source_id']:r for r in proof['android_observations']}
    require(len(named)==len(proof['android_observations']),'dark app evidence has duplicate source identities')
    require([e['label'] for e in proof.get('icon_evidence',[])]==['display_off','display_on']
        and [i['on'] for i in owner.get('intents',[])]==[False,True],
        'dark app qualification requires both original OFF/ON PNG brackets')
    values=[]
    for evidence,intent in zip(proof['icon_evidence'],owner['intents']):
        require(evidence['before_source_id'] in named and evidence['after_source_id'] in named,
            'dark icon bracket is not a member of the actual observation history')
        before,after=(named[evidence[k]] for k in ('before_source_id','after_source_id'))
        folder=directory/'jbv1/android'
        for row in (before,after):
            name=row['ui_xml_path'];path=folder/name
            require(Path(name).name==name and path.is_file() and not path.is_symlink() and sha(path)==row['ui_xml_sha256'],
                'dark icon bracket XML changed')
            actual=read_fields(SimpleNamespace(raw_xml=path.read_bytes(),foreground_activity=row['foreground_activity']))
            require(j._same(actual,row['fields']),'dark icon bracket fields do not reproject')
        png=evidence['png'];name=png['path'];path=folder/name
        require(Path(name).name==name and path.is_file() and not path.is_symlink() and sha(path)==png['sha256']
            and j._bounds(png['host_bounds_ns'])
            and assets['host_bounds_ns'][1]<=before['host_bounds_ns'][0]
            and intent['feedback']['accepted']['hostMonotonicNs']<=before['host_bounds_ns'][0]
            and before['host_bounds_ns'][1]<=png['host_bounds_ns'][0]
            <=png['host_bounds_ns'][1]<=after['host_bounds_ns'][0]<=after['host_bounds_ns'][1]<=intent['closed_ns']
            <=intent['deadline_ns'],'dark native PNG lost its original hash/clock/deadline brackets')
        require(all(before[k]==after[k]==owner[k] for k in ('session_id','boot_id','observer_apk_sha256'))
            and before['foreground_activity']==after['foreground_activity']==j.PACKAGE+'/.V1Screen'
            and before['fields'].get('screen')==after['fields'].get('screen')=='display_popup'
            and j._same(before['fields'].get('display_popup'),after['fields'].get('display_popup'))
            and j._same(before['fields'].get('display_icon'),after['fields'].get('display_icon')),
            'dark icon brackets do not preserve their actual native popup/identity/geometry')
        observed=observe_icon(np.array(Image.open(path).convert('RGB')),before['fields']['display_icon']['bounds'],references)
        result='INCOMPLETE' if observed['result']!='OBSERVED' else 'PASS' if observed['display_ui_on'] is intent['on'] else 'FAIL'
        values.append({'label':evidence['label'],'result':result,'asset':observed,
            'native_bracket':deepcopy(evidence),'before_source_id':before['source_id'],'after_source_id':after['source_id'],
            'scope':'current bracketed rendered installed asset; independent of command/model/31 state'})
    results=[r['result'] for r in values]
    return {'result':'FAIL' if 'FAIL' in results else 'PASS' if results==['PASS','PASS'] else 'INCOMPLETE',
        'observations':values,'reference_apk_sha256':proof['app_assets']['apk_sha256'],
        'scope':'both actual NO ACTION OFF/ON popup drawables; competing installed assets decoded without expected-state input'}


def run_dark(runner):
    evidence_only=getattr(runner.args,'evidence_only',False)
    fixture=copy_model(runner,SUITE)
    original=fixture['model']
    require(original['mode']==0x38 and original['mainVolume']==4 and original['mutedVolume']==0,
        'dark selected source requires original L/current4/0 for the fixed continuous Ka plan')
    directory,driver,proof,timeout=app.prepare(runner,original,startup_file=STARTUP)
    driver.read_fields=read_fields
    runner.plan.pop('live_interruption',None)
    runner.plan['dark_display']={'proof_file':PROOF}
    proof.update(scope='detector-display power OFF/ON; V1Simple warning remains visible',checks=[],collection_completed=False)
    owner=Owner(runner,driver,proof,original);error=None;replay=None
    try:
        proof['app_assets']=collect_references(driver.device,directory/'display-assets',
            app_info=driver.device.package_info(j.PACKAGE))
        owner.save()
        owner.policy('policy_before')
        proof['fixture_before']={'audio':runner.http.request('/api/audio/settings'),'display':runner.http.display(),
            'slots':runner.http.request('/api/autopush/slots'),'screen_timeout_ms':timeout}
        require(all(proof['fixture_before']['audio'].get(k) is False for k in ('alertVolumeFadeEnabled','speedMuteEnabled','stealthEnabled')),
                'dark fixture needs existing quiet policies off')
        proof['normal_before']=runner.mode('normal')
        if getattr(runner.args, 'shared_session', None) is not None:
            runner.admit_idle_camera(proof['normal_before'])
        replay=ReplaySession(Path(runner.args.replay_executable),directory/'replay','jbv1',authored=jbv1_scenario(live_seconds=600))
        atomic_json(replay.out_dir/'detector-state.json',original);runner.replay=replay
        owner.data['source_started']=True;owner.save();replay.start()
        proof['initial_idle']=replay.release_after_idle(3,pump=runner.pump);proof['phases']=[j._wait_phase(runner,0)]
        hidden=[e for e in replay.events if e.get('state')=='advertising_state'][-1]
        require(hidden.get('hiddenAfterSubscribe') is True and hidden.get('advertising') is False
            and hidden.get('displaySubscribed') is True and hidden.get('hideAfterSubscribeConfigured') is True,
            'upstream fixture must be actually hidden before app Connect')
        connect=driver.semantic_click('dark_connect',j._selector('btConnect',text='Connect',clickable=True))
        proof['connect_action']=connect
        connected=main_requirements(True) if evidence_only else {'connected':True,'has_alert':False}
        j._wait_navigation(runner,driver,connect,connected,label='dark_connected')
        proof['phase1']=j._wait_phase(runner,1,advance=True);proof['phases'].append(proof['phase1'])
        j._wait_app(runner,driver,main_requirements(evidence_only),
                    start_ns=proof['phase1']['accepted_ns'],label='dark_initial_Ka')
        owner.wait_feedback(True,after_ns=time.monotonic_ns(),deadline_ns=time.monotonic_ns()+15*NS)
        proof['windows']=[owner.hold('before_off')]
        owner.control(False);owner.control(True)
        owner.data['qualification_closed_ns']=time.monotonic_ns();owner.data['qualification']='collected';owner.save()
        # Existing seven-phase source completion only; the selected power test
        # and its physical windows all belong to phase1's continuous Ka.
        for index in range(2,7):proof['phases'].append(j._wait_phase(runner,index,advance=True))
        proof['collection_completed']=True
    except BaseException as exc:
        error=exc;proof['collection_error']=type(exc).__name__+': '+str(exc)
    finally:
        if owner.data['source_started']:
            try:owner.restore_live()
            except BaseException as exc:
                proof['transient_return_error']=type(exc).__name__+': '+str(exc);error=error or exc;owner.save()
            # Source closure is independent of a failed app/transient return.
            # Its owner remains attached unless native graceful stop is proven.
            try:
                result=replay.finish(proof['collection_completed'] and error is None)
                if result.get('graceful_stop_confirmed') is True:runner.replay=None
                require(result.get('graceful_stop_confirmed') is True,'source terminal stop is unverified')
                proof['source_artifacts']={n:sha(replay.out_dir/n) for n in ('v1replay.log','behavior_replay_result.json','detector-state.json','replay_scenario.json','launch-intent.json')}
                owner.source(final=True,events=replay.events)
                require(j._same(json.loads((replay.out_dir/'detector-state.json').read_bytes()),original),'persistent source model did not return')
                require(result.get('lifecycle_completed') is True or not proof['collection_completed'],'completed dark case lacks complete authored source lifecycle')
                owner.data['source_return']='verified';owner.save()
            except BaseException as exc:
                proof['source_return_error']=type(exc).__name__+': '+str(exc);error=error or exc;owner.save()
            try:
                require(owner.data.get('transient_display_restoration')=='verified' and owner.data.get('source_return')=='verified'
                    and runner.replay is None,'source and transient return must both precede app restart')
                owner.policy('policy_after',after_source=True)
                require(j._same(owner.data['policy_before']['policy'],owner.data['policy_after']['policy']),'captured display preferences changed')
                runner.observe_replay_target()
                proof['fixture_after']={'audio':runner.http.request('/api/audio/settings'),'display':runner.http.display(),
                    'slots':runner.http.request('/api/autopush/slots'),'screen_timeout_ms':driver.device.screen_timeout_ms()}
                require(j._same(proof['fixture_before'],proof['fixture_after']),'admitted fixture preferences changed')
                owner.data['restoration']='verified';owner.save()
            except BaseException as exc:
                proof['return_error']=type(exc).__name__+': '+str(exc);error=error or exc;owner.save()
        if error is not None:proof['collection_completed']=False
        checks=[]
        if not evidence_only:
            try:
                require(replay is not None and runner.replay is None and owner.data.get('restoration')=='verified','source/model/preferences return is unverified')
                require(owner.data.get('fixture_recovery') is None,'fixture p recovery cannot qualify app OFF/ON')
                stop=next(i for i,e in enumerate(replay.events) if e.get('state')=='stopping')
                for intent in owner.data['intents']:
                    close=intent['closed_ns'];relevant={'detector_command','notification_requested','notification_accepted','session_transport'}
                    end=max([i+1 for i,e in enumerate(replay.events[:stop]) if e.get('state') in relevant and
                        (type(e.get('hostMonotonicNs')) is not int or e['hostMonotonicNs']<=close)],default=0)
                    intent['sealed_result']=grade_control(replay.events[:stop],intent,driver.observations,owner.data,original,end_index=end,closed_ns=close)
                require([i['on'] for i in owner.data['intents']]==[False,True],'dark qualification lacks both exact OFF/ON inputs')
                checks.append({'check':WIRE,'result':'PASS'})
                try:
                    proof['app_ui_grade']=grade_icon_evidence(Path(runner.directory),proof,owner.data)
                    checks.append({'check':UI,**proof['app_ui_grade']})
                except BaseException as exc:
                    checks.append({'check':UI,'result':'INCOMPLETE','reason':str(exc)})
            except BaseException as exc:checks.extend({'check':name,'result':'INCOMPLETE','reason':str(exc)} for name in (WIRE,UI))
        checks.append({'check':SOURCE,'result':'PASS' if owner.data.get('restoration')=='verified' else 'INCOMPLETE',
            'scope':'full persistent model + transient display ON + captured preferences + graceful immutable source return'})
        proof['checks']=checks;runner.checks.extend(checks);owner.save()
    if error is not None:raise error
    return []


def assert_restored(runner):
    owner_path=Path(runner.directory)/OWNER
    startup_path=Path(runner.directory)/STARTUP
    if not owner_path.exists() and not startup_path.exists():return 'not_needed'
    startup=json.loads(startup_path.read_bytes()) if startup_path.exists() else {}
    require(startup.get('state')=='Main_and_process_verified','dark startup launch remains unresolved; no default app stop')
    data=json.loads(owner_path.read_bytes()) if owner_path.exists() else startup
    require(data.get('identity')==j._identity(runner.expected),'dark return identity changed')
    if owner_path.exists():
        require(data.get('source_started') is False or (data.get('source_started') is True
            and data.get('restoration')=='verified' and data.get('source_return')=='verified'
            and data.get('transient_display_restoration')=='verified' and runner.replay is None),
            'dark source/model/transient display/preferences remain unresolved before app stop')
        stops=[r for r in data['inputs'] if r['kind']=='stop_for_source_return']
        require(not stops or data.get('stop_verified') is True,'dark app stop is uncertain and cannot repeat')
        expected=data['pid']
    else:expected=startup.get('pid')
    device=AndroidDevice.select(data['serial'],adb=data['adb'],observation_backend='observer',observer_apk_sha256=data['observer_apk_sha256'])
    actual=device.process_state(j.PACKAGE)
    require(app.stopped(actual,data['boot_id']) or app.running(actual,data['boot_id']) and actual['pid']==expected,
            'dark latest app PID/boot is outside owned return')
    return 'verified'


def restore_android(runner,default):
    try:assert_restored(runner)
    except BaseException:
        awake=Path(runner.directory)/j.AWAKE_FILE
        if awake.exists():j._restore_awake(runner,awake)
        raise
    return default(runner)


def continuation_frames(frames,start,end,*,max_frames=300,chunk_directory=None):
    """Bound decoder work, preserving every selected original frame and clock."""
    require(j._bounds([start,end]) and start<end,'dark physical continuation lacks increasing original bounds')
    require(type(max_frames) is int and 3<=max_frames<=300,'dark decoder jobs require3..300 original exposures')
    expected=[r for r in frames.rows if start<=r['host_capture_ns']<=end]
    wanted=[(r['frame_seq'],r['host_capture_ns']) for r in expected]
    require(len(wanted)>=3 and len(wanted)==len(set(wanted)), 'dark selected original exposure set is missing or duplicated')
    rows=[];cursor=start;chunk_index=0
    while cursor<end:
        stop=min(end,cursor+10*NS)
        outer=[r for r in expected if cursor<=r['host_capture_ns']<=stop]
        require(len(outer)>=3,'dark original interval has fewer than three exposures in a decoder window')
        groups=math.ceil(len(outer)/max_frames)
        chunk=[]
        for part in range(groups):
            chosen=outer[part*len(outer)//groups:(part+1)*len(outer)//groups]
            low,high=chosen[0]['host_capture_ns'],chosen[-1]['host_capture_ns']
            processed=0
            def unchanged_observer(rgb,registration):
                nonlocal processed
                value=j.observe_jbv1_primary(rgb,registration);processed+=1
                return value
            values=frames.native_observations(low,high,unchanged_observer)
            actual=[(r.get('frame_seq'),r.get('host_monotonic_ns')) for r in values]
            require(processed==len(values) and actual==[(r['frame_seq'],r['host_capture_ns']) for r in chosen],
                'dark bounded decoder omitted, duplicated, reordered or retimed an original exposure')
            chunk_index+=1
            report={'chunk':chunk_index,'outer_window_ns':[cursor,stop],'decode_window_ns':[low,high],
                'selected_exposures':len(chosen),'first_frame':actual[0][0],'last_frame':actual[-1][0],
                'frame_keys_sha256':hashlib.sha256(json.dumps(actual,separators=(',',':')).encode()).hexdigest(),
                'observations_sha256':hashlib.sha256(json.dumps(values,sort_keys=True,separators=(',',':')).encode()).hexdigest(),
                'coverage':'exact original source-frame identity/time set; unchanged observer and thresholds'}
            if chunk_directory is not None:
                output=Path(chunk_directory);output.mkdir(exist_ok=True)
                atomic_json(output/f'chunk-{chunk_index:03d}.json',report)
            print(f"[behavior-bench] dark decoder chunk {chunk_index}: {len(values)} original exposures verified",flush=True)
            chunk.extend(values)
        if rows and chunk and rows[-1]['frame_seq']==chunk[0]['frame_seq']:
            require(j._same(rows[-1],chunk[0]),'dark chunk changed the same original exposure')
            chunk=chunk[1:]
        rows.extend(chunk);cursor=stop
    require([(r.get('frame_seq'),r.get('host_monotonic_ns')) for r in rows]==wanted,
        'dark partition changed the complete selected exposure identity/time set')
    return rows


def grade_dark_physical(rows,start,end,expected):
    warning=app.grade_physical(rows,start,end,expected)
    warning['scope']='every retained original exposure in the selected detector-display control interval'
    badges=grade_badges([{**r.get('ble_badge',{}),'frame_seq':r.get('frame_seq'),
        'host_monotonic_ns':r.get('host_monotonic_ns')} for r in rows],start,end)
    badges['scope']='the same selected detector-display interval; complete green phone indicator in every original exposure'
    results=(warning['result'],badges['result'])
    return {**warning,'check':PHYSICAL,'result':'FAIL' if 'FAIL' in results else
        'PASS' if results==('PASS','PASS') else 'INCOMPLETE','warning':warning,'phone_indicator':badges,
        'scope':'same all-frame native window: continued Ka/front/count1/unmuted warning and complete green phone indicator; no DUT blanking or RF/audio/latency claim'}


def analyze(directory,*,frames_factory=RecordedFrames):
    directory=Path(directory)
    proof=json.loads((directory/PROOF).read_bytes());owner=json.loads((directory/OWNER).read_bytes())
    plan=json.loads((directory/'observations.json').read_bytes())
    require(proof.get('collection_completed') is True and plan.get('capture_completed') is True
        and owner.get('restoration')=='verified' and owner.get('source_return')=='verified'
        and owner.get('transient_display_restoration')=='verified'
        and proof.get('identity')==plan.get('identity')==owner.get('identity'),
        'dark camera/source/app return admission is incomplete')
    admit_model_copy(directory,SUITE,owner['original_model'])
    require(j._same(grade_icon_evidence(directory,proof,owner),proof.get('app_ui_grade')),
        'dark independent drawable grade does not rejoin the retained assets and PNG/XML brackets')
    replay_dir=directory/'jbv1/replay'
    for name,digest in proof['source_artifacts'].items():
        require(Path(name).name==name and not (replay_dir/name).is_symlink() and sha(replay_dir/name)==digest,'dark immutable source bytes changed')
    replay=json.loads((replay_dir/'behavior_replay_result.json').read_bytes());events=replay['events']
    raw=[json.loads(line.split('V1REPLAY_EVENT ',1)[1]) for line in (replay_dir/'v1replay.log').read_text().splitlines() if 'V1REPLAY_EVENT ' in line]
    require(j._same(raw,[{k:v for k,v in e.items() if k!='observerHostMonotonicNs'} for e in events]),'source result does not rejoin all native log rows')
    source_history(events,owner['original_model'],owner['intents'],proof['android_observations'],owner,final=True)
    require(replay.get('graceful_stop_confirmed') is True and replay.get('lifecycle_completed') is True
        and j._same(json.loads((replay_dir/'detector-state.json').read_bytes()),owner['original_model']),
        'dark source lifecycle/persistent full model is incomplete')
    admit_resolved(json.loads((replay_dir/'replay_scenario.json').read_bytes()))
    require(j._admit(proof['android_observations'],session_id=owner['session_id'],boot_id=owner['boot_id'],package=j.PACKAGE) is None,
        'dark raw app observation/session history is invalid')
    for row in proof['android_observations']:
        path=directory/'jbv1/android'/row['ui_xml_path']
        require(Path(row['ui_xml_path']).name==row['ui_xml_path'] and not path.is_symlink() and sha(path)==row['ui_xml_sha256'],
                'dark original XML changed')
        require(j._same(read_fields(SimpleNamespace(raw_xml=path.read_bytes(),foreground_activity=row['foreground_activity'])),row['fields']),
            'dark UI fields do not reproject from original XML')
    for action in proof['android_actions']:
        for key in ('raw_source','raw_control_response'):
            if key not in action:continue
            raw=action[key];path=directory/'jbv1/android'/raw['path']
            require(Path(raw['path']).name==raw['path'] and not path.is_symlink() and sha(path)==raw['sha256'],'dark native action raw bytes changed')
    for intent in owner['intents']:
        guards=[intent.get('popup_guard',{})]
        admission=intent.get('power_input_admission',{})
        for attempt in admission.get('attempts',[]):
            require(sum(j._same(attempt.get('action'),action) for action in proof['android_actions'])==1,
                    'display input admission action is not its unique retained native receipt')
        if admission.get('refresh_used') is True:guards.append(admission['first_refusal']['popup_guard'])
        for item in guards:
            guard=item.get('raw_source',{});path=directory/'jbv1/android'/guard.get('path','')
            require(Path(guard.get('path','')).name==guard.get('path') and path.is_file() and not path.is_symlink()
                and sha(path)==guard.get('sha256'),'dark actual pre-input popup guard XML changed')
    for entry in owner.get('icon_inputs',[]):
        guard=entry.get('popup_guard',{}).get('raw_source',{});path=directory/'jbv1/android'/guard.get('path','')
        require(Path(guard.get('path','')).name==guard.get('path') and path.is_file() and not path.is_symlink()
            and sha(path)==guard.get('sha256'),'dark Main navigation SDK preflight guard XML changed')
        actions=[action for action in proof['android_actions'] if action.get('kind')==entry['kind']]
        require(len(actions)==1, 'Main navigation lacks its unique native click')
        source=main_input_source(entry['before'],actions[0],proof['android_observations'])
        require(source['ui_xml_sha256']==guard.get('sha256'),'Main click used another SDK guard')
        reads=entry.get('popup_guard',{}).get('read_attempts')
        if reads is not None:
            require(1<=len(reads)<=3 and [r.get('matched') for r in reads]==[False]*(len(reads)-1)+[True],
                'Main navigation read admission is unbounded or has repeated matched input contexts')
            for read in reads:
                raw=read.get('raw_source',{});path=directory/'jbv1/android'/raw.get('path','')
                require(Path(raw.get('path','')).name==raw.get('path') and path.is_file() and not path.is_symlink()
                    and sha(path)==raw.get('sha256') and all(read.get(k)==owner.get(k) for k in ('boot_id','observer_apk_sha256'))
                    and read.get('foreground_activity')==j.PACKAGE+'/.V1Screen',
                    'Main navigation admission snapshot changed or belongs to another identity')
                require(j._same(read_fields(SimpleNamespace(raw_xml=path.read_bytes(),
                    foreground_activity=read['foreground_activity'])),read.get('fields')),
                    'Main navigation admission fields differ from their original XML')
            require(same_main_control(entry['before']['fields'],reads[-1]['fields'])
                    and reads[-1]['raw_source']['sha256']==guard['sha256'],
                    'Main input guard differs from its final admitted read')
    route=owner.get('on_popup_navigation')
    if route is not None:
        require(route.get('owner_pid')==proof['original_process']['pid']
            and sum(j._same(route.get('action'),a) for a in proof['android_actions'])==1,
                'ON timer Main opening is not its unique retained native action')
    named={r['source_id']:r for r in proof['android_observations']}
    for evidence in proof.get('icon_evidence',[]):
        png=evidence['png'];path=directory/'jbv1/android'/png['path']
        require(Path(png['path']).name==png['path'] and not path.is_symlink() and sha(path)==png['sha256'],'dark original PNG changed')
        before,after=named[evidence['before_source_id']],named[evidence['after_source_id']]
        require(j._bounds(png['host_bounds_ns']) and before['host_bounds_ns'][1]<=png['host_bounds_ns'][0]
            <=png['host_bounds_ns'][1]<=after['host_bounds_ns'][0], 'dark PNG lacks original XML brackets')
    require(j._same(owner['policy_before']['policy'],owner['policy_after']['policy'])
        and j._same(proof['fixture_before'],proof['fixture_after']),'dark captured preferences changed')
    stop=next(i for i,e in enumerate(events) if e.get('state')=='stopping')
    require([i['on'] for i in owner['intents']]==[False,True] and owner.get('fixture_recovery') is None,
            'compensated or partial dark inputs cannot qualify OFF/ON')
    for intent in owner['intents']:
        end=max([i+1 for i,e in enumerate(events[:stop]) if e.get('state') in {'detector_command','notification_requested','notification_accepted','session_transport'}
            and (type(e.get('hostMonotonicNs')) is not int or e['hostMonotonicNs']<=intent['closed_ns'])],default=0)
        actual=grade_control(events[:stop],intent,proof['android_observations'],owner,owner['original_model'],end_index=end,closed_ns=intent['closed_ns'])
        require(j._same(actual,intent['sealed_result']),'dark final source regrade differs from retained control result')
    require([p.get('phase_index') for p in proof.get('phases',[])]==list(range(7))
        and len(replay.get('control_requests',[]))==6,'dark authored completion lacks all seven actual phases/six inputs')
    for index,recorded in enumerate(proof['phases']):
        actual=j.accepted_phase(events,index)
        control=None if index==0 else replay['control_requests'][index-1]
        require(actual is not None and j._same(recorded,{**actual,'control':control}),
                'dark phase delivery does not rejoin its final native bundle/control')
        if control is not None:
            require(control.get('expected_phase')==f'external_{index}' and control.get('control_sequence')==index
                and j._bounds([control.get('request_before_ns'),control.get('request_after_ns')])
                and control['request_before_ns']<=actual['request']['requestedHostMonotonicNs']<=actual['accepted_ns'],
                'dark phase progression is outside its actual PTY request boundary')
    require([w['name'] for w in proof.get('windows',[])]==['before_off','display_off','display_on'],'dark physical settled windows are partial/reordered')
    phase=j.accepted_phase(events,1)
    require(phase is not None,'dark continuous Ka source bundle is missing')
    windows=proof['windows']
    for window in windows:
        require(j._bounds([window['start_ns'],window['end_ns']]) and NS<=window['end_ns']-window['start_ns']<=2*NS
            and window['start_ns']>=phase['accepted_ns'],'dark settled causal window has invalid bounds')
    off,on=owner['intents']
    require(windows[0]['end_ns']<=off['start_ns']
        and off['sealed_result']['feedback']['accepted']['hostMonotonicNs']<=windows[1]['start_ns']<=windows[1]['end_ns']<=off['closed_ns']
        and off['closed_ns']<=on['start_ns']
        and on['sealed_result']['feedback']['accepted']['hostMonotonicNs']<=windows[2]['start_ns']<=windows[2]['end_ns']<=on['closed_ns']
        and windows[2]['end_ns']<=proof['phases'][2]['request']['requestedHostMonotonicNs'],
        'dark physical continuation is not inside continuous Ka and the actual OFF/ON feedback epochs')
    start,end=windows[0]['start_ns'],windows[2]['end_ns']
    rows=continuation_frames(frames_factory(directory/'camera'),start,end,
        chunk_directory=directory/'jbv1/dark-decoder-chunks')
    atomic_json(directory/'jbv1/dark-continuous-pixels.json',{'window_ns':[start,end],'observations':rows})
    result=grade_dark_physical(rows,start,end,phase['expected'])
    result.update(check=PHYSICAL,causal_windows=windows,
        scope='every retained camera exposure from settled pre-OFF through settled post-ON, including both controls; continued Ka/front/count1/unmuted warning and green phone indicator; no DUT blanking')
    atomic_json(directory/'jbv1/dark-physical-result.json',result)
    return [result]
