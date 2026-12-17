from copy import deepcopy
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import time

import jbv1_quiet as q


ORIGINAL = {"schemaVersion": 1, "v1Version": "4.1038", "mode": 56,
    "mainVolume": 4, "mutedVolume": 0, "savedMainVolume": 4, "savedMutedVolume": 0,
    "userBytes": [127, 255, 255, 255, 255, 255],
    "sweepDefinitions": [{"index": 0, "lowerMHz": 24050, "upperMHz": 24150},
                         {"index": 1, "lowerMHz": 34100, "upperMHz": 34200}]}


def command(seq, when, model, ident=1, payload=b"", generation=0):
    raw = bytes([0xAA, 0xDA, 0xE6, ident, len(payload)+1])+payload
    raw += bytes([sum(raw) % 256, 0xAB])
    return {"state": "detector_command", "commandSequence": seq, "hostMonotonicNs": when,
        "transportGeneration": generation, "commandID": ident, "payloadHex": payload.hex().upper(),
        "commandHex": raw.hex().upper(), "accepted": True, "modelState": deepcopy(model)}


def display(when, main):
    raw = bytes([0xAA, 0xD8, 0xEA, 0x31, 9, 0, 0, 0, 0, 0, 0x0C, 0, main << 4])
    raw += bytes([sum(raw) % 256, 0xAB])
    return {"state": "notification_accepted", "characteristic": "B2CE",
            "hostMonotonicNs": when, "payloadHex": raw.hex().upper()}


def history():
    model = deepcopy(ORIGINAL)
    rows = [command(1, 10, model)]
    for seq, main in enumerate((1, 6, 1, 6, 1, 6, 4), 2):
        model["mainVolume"] = main
        rows.append(command(seq, seq*10, model, 0x39, bytes([main, 0, 0xF2])))
        rows.append(display(seq*10+1, main))
    rows += [{"state": "stopping", "sessionTransportActive": True},
             {"state": "session_transport", "active": False, "transportGeneration": 0},
             {"state": "stopped"}]
    return rows


INTENTS = [{"kind": "phone_choice", "target": 6, "dispatch_before_ns": 29, "deadline_ns": 35},
           {"kind": "restore_original", "target": 4, "dispatch_before_ns": 79, "deadline_ns": 90}]


class SourceTests(unittest.TestCase):
    def test_attached_six_one_six_cannot_be_hidden_by_a_later_point_witness(self):
        rows=[command(1,100,ORIGINAL)]
        for seq,when,main in ((2,150,1),(3,200,6),(4,220,1),(5,240,6)):
            rows.append(command(seq,when,{**ORIGINAL,'mainVolume':main},0x39,bytes([main,0,0xF2])))
        intents=[{'kind':'phone_choice','target':6,'dispatch_before_ns':190,'deadline_ns':300}]
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(rows,ORIGINAL,intents)
        self.assertEqual(q.source_history(rows,ORIGINAL,intents,detach_before_ns=210)['model']['mainVolume'],6)
        self.assertEqual(q.source_history(rows,ORIGINAL,intents,recovery_only=True)['model']['mainVolume'],6)
        for value in (None,250):
            with self.subTest(detach=value),self.assertRaises(q.BehaviorFailure):
                q.source_history(rows,ORIGINAL,intents,detach_before_ns=value)

    def test_attached_contradictory_feedback_cannot_be_hidden_by_later_six(self):
        rows=[command(1,100,ORIGINAL),command(2,200,{**ORIGINAL,'mainVolume':6},0x39,bytes([6,0,0xF2])),
              display(201,6),display(220,1),display(240,6)]
        intents=[{'kind':'phone_choice','target':6,'dispatch_before_ns':190,'deadline_ns':300}]
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(rows,ORIGINAL,intents)
        self.assertEqual(q.source_history(rows,ORIGINAL,intents,detach_before_ns=210)['model']['mainVolume'],6)

    def test_preconfirmation_queued_old_feedback_does_not_impose_zero_latency(self):
        rows=[command(1,100,ORIGINAL),command(2,200,{**ORIGINAL,'mainVolume':6},0x39,bytes([6,0,0xF2])),
              display(201,1),display(220,6)]
        intents=[{'kind':'phone_choice','target':6,'dispatch_before_ns':190,'deadline_ns':300}]
        self.assertEqual(q.source_history(rows,ORIGINAL,intents)['model']['mainVolume'],6)
        rows.extend([display(230,1),display(240,6)])
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(rows,ORIGINAL,intents)

    def test_full_handoff_and_native_closed_source_are_admitted(self):
        got = q.source_history(history(), ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)
        self.assertEqual([w["main"] for w in got["writes"]], [1, 6, 1, 6, 1, 6, 4])
        self.assertEqual(got["model"], ORIGINAL)

    def test_changed_then_restored_unrelated_model_and_generation_are_refused(self):
        for key, value in (("mode", 119), ("savedMainVolume", 6), ("userBytes", [126,255,255,255,255,255])):
            with self.subTest(key=key):
                rows = history()
                rows[3]["modelState"][key] = value
                with self.assertRaises(q.BehaviorFailure):
                    q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)
        rows = history()
        rows[3]["transportGeneration"] = 1
        with self.assertRaises(q.Incomplete):
            q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)

    def test_stale_four_write_even_when_later_restored_to_six_is_failure(self):
        rows = history()
        rows[5]["payloadHex"] = "0400F2"
        rows[5] = command(4, 40, {**ORIGINAL, "mainVolume": 4}, 0x39, bytes.fromhex("0400F2"))
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)

    def test_stale_returned_four_after_confirmed_six_is_failure(self):
        rows = history()
        rows.insert(5, display(39, 4))
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)

    def test_no_phone_intent_or_unowned_muted_save_controls_refuse(self):
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(history(), ORIGINAL, [], final=True, restored=True)
        for payload in (bytes([6,1,0xF2]), bytes([6,0,0xF6])):
            rows = history()
            rows[3] = command(3,30,{**ORIGINAL,"mainVolume":6},0x39,payload)
            with self.assertRaises(q.BehaviorFailure):
                q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)
        for ident in (0x13,0x15,0x32,0x34,0x35,0x36):
            rows = history()
            rows[0] = command(1,10,ORIGINAL,ident,b"")
            with self.assertRaises(q.BehaviorFailure):
                q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)

    def test_late_retirement_before_native_stop_is_not_hidden_by_live_poll_boundary(self):
        for event in ({"state":"session_transport","active":False},
                      {"state":"session_transport","active":False,"observerHostMonotonicNs":999999}):
            rows = history()
            rows.insert(-3,event)
            with self.assertRaises(q.Incomplete):
                q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)
        for change in ("missing", "false", "duplicate"):
            rows = history()
            if change == "missing": rows.pop(-3)
            if change == "false": rows[-3]["sessionTransportActive"] = False
            if change == "duplicate": rows.insert(-3,deepcopy(rows[-3]))
            with self.assertRaises(q.Incomplete):
                q.source_history(rows, ORIGINAL, INTENTS, final=True, restored=True, detach_before_ns=36)

    def test_restore_intent_cannot_authorize_stale_four_before_dispatch(self):
        intents = deepcopy(INTENTS)
        intents[-1]["dispatch_before_ns"] = 81
        with self.assertRaises(q.BehaviorFailure):
            q.source_history(history(), ORIGINAL, intents, final=True, restored=True)


class InputTests(unittest.TestCase):
    def test_lost_slider_reply_is_durably_owned_and_never_retried(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root/"jbv1").mkdir()
            record = {"fields":{"screen":"volume","app_muted":False,"main_volume":1,"mute_volume":0},"ui_xml_path":"ui.xml"}
            (root/"ui.xml").write_text('<hierarchy><node package="com.johnboysoftware.jbv1" resource-id="com.johnboysoftware.jbv1:id/sbAlertV1" class="android.widget.SeekBar" visible-to-user="true" enabled="true" bounds="[0,0][100,20]" actions="16908349" range-type="0" range-min="0.0" range-max="9.0" range-current="1.0"/></hierarchy>')
            fake = SimpleNamespace(actions=[],session_id="s",boot_id="b",directory=root,observe=lambda *a:record)
            calls = []
            def set_progress(*args):
                self.assertEqual(json.loads((root/q.OWNER).read_text())["intents"][0]["state"], "intent")
                calls.append(args)
                fake.actions.append({"outcome":"error","error_code":"uncertain_dispatch"})
                raise q.Incomplete("lost actual command reply")
            fake.semantic_set_progress = set_progress
            runner = SimpleNamespace(directory=root,expected={"git":"e720346","image":"c9134a2c7"})
            owner = q.Handoff(runner,fake,{},ORIGINAL)
            owner.current = lambda **_:{"model":{**ORIGINAL,"mainVolume":1}}
            with self.assertRaises(q.Incomplete):
                owner.set_main(6,"phone_choice")
            self.assertEqual(len(calls),1)
            intent=json.loads((root/q.OWNER).read_text())["intents"][0]
            self.assertEqual(intent["state"],"uncertain")
            self.assertEqual(intent["input_attempts"],1)
            self.assertEqual(intent["retained_actions"],fake.actions)
            with self.assertRaises(q.Incomplete):
                owner.set_main(6,"phone_choice")
            self.assertEqual(len(calls),1)

    def test_pair_requires_feedback_after_the_local_fade_command(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);(root/"jbv1").mkdir()
            fake=SimpleNamespace(session_id="s",boot_id="b")
            runner=SimpleNamespace(directory=root,expected={},replay=SimpleNamespace(events=[display(105,1)]),wait=lambda _:None)
            owner=q.Handoff(runner,fake,{},ORIGINAL)
            owner.current=lambda **_:{"model":{**ORIGINAL,"mainVolume":1},"writes":[{"main":1,"event":{"hostMonotonicNs":110}}]}
            with patch.object(q.time,"monotonic_ns",side_effect=[101,115,116]):
                with self.assertRaises(q.Incomplete):
                    owner.pair(1,after_ns=100,label="not_yet_echoed",seconds=0.000000015)

    def test_capture_still_requires_checksum_valid_feedback_after_the_hold(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);(root/"jbv1").mkdir()
            corrupt=display(122,6)
            raw_packet=bytearray.fromhex(corrupt["payloadHex"])
            raw_packet[-2]^=1
            corrupt["payloadHex"]=raw_packet.hex().upper()
            runner=SimpleNamespace(directory=root,expected={},args=SimpleNamespace(evidence_only=True),
                replay=SimpleNamespace(events=[display(110,1),corrupt]),wait=lambda _:None)
            owner=q.Handoff(runner,SimpleNamespace(session_id="s",boot_id="b"),{},ORIGINAL)
            owner.current=lambda **_:{"model":ORIGINAL,"writes":[]}
            with patch.object(q.time,"monotonic_ns",side_effect=[120,123,126]):
                with self.assertRaises(q.Incomplete):
                    owner.pair(1,after_ns=100,label="missing_feedback",seconds=.000000025)


class VolumeOpenTests(unittest.TestCase):
    def open_volume(self, fault=None):
        from android import ActionResult, AndroidControlError, AndroidError, UiSnapshot

        device = SimpleNamespace(observation_backend="observer", observer_apk_sha256="a"*64)
        def snapshot(n):
            top = n*10
            button = (f'<node package="{q.j.PACKAGE}" resource-id="{q.j.PACKAGE}:id/audioButton" '
                      f'enabled="true" visible-to-user="true" clickable="true" actions="16" '
                      f'bounds="[0,{top}][20,{top+10}]"/>')
            if n == 2 and fault == "duplicate":
                button *= 2
            panel = (f'<node package="{q.j.PACKAGE}" resource-id="{q.j.PACKAGE}:id/sbAlertV1" '
                     'class="android.widget.SeekBar" visible-to-user="true" enabled="true" bounds="[0,0][100,20]"/>')
            xml = "<hierarchy>" + (button if n < 3 else panel) + "</hierarchy>"
            activity = "/.MainActivity" if (n, fault) in ((2, "activity"), (3, "readback_activity")) else "/.V1Screen"
            start = 100 if n == 2 and fault == "stale" else n*100
            return UiSnapshot(q.parse_ui(xml), xml, start, start+5, .1, .2, q.j.PACKAGE+activity,
                              "other" if n == 2 and fault == "reboot" else "b", observation_backend="observer",
                              observer_apk_sha256="c"*64 if n == 2 and fault == "helper" else device.observer_apk_sha256)

        def fields(ui):
            if ui.host_start_ns == 300:
                return dict(screen="volume", app_muted=False, main_volume=4 if fault == "wrong_volume" else 1, mute_volume=0)
            return dict(screen="v1", connected=not (fault == "disconnected" and ui.host_start_ns == 200))

        def click(selector, *, snapshot_ready, deadline_ns=None):
            n = len(driver.actions)+1
            self.assertLessEqual(n, 2)
            self.assertEqual(deadline_ns, None if n == 1 else 120+10_000_000_000)
            ui = snapshot(n)
            self.assertTrue(snapshot_ready(ui))
            node = ui.select_unique(selector)
            if n == 2 and fault != "second_refusal":
                return ActionResult(210, 220, ui, node, input_method="semantic_click",
                    control_receipt=dict(response_admitted=True, action_attempted=True, accepted=True))
            wire = dict(request="f"*32, control_protocol="4", control_version=q.j.OBSERVER_VERSION,
                control_action="click", action_id="16", target_role="anchor", target_actions="", target_base64="",
                control_error="target_not_unique", accepted="unknown", action_attempted="false", guard_checked="unknown",
                before_ns="0", action_start_ns="0", action_end_ns="0", device_start_ns="1", device_end_ns="2")
            for flag in "checkable checked clickable enabled long_clickable scrollable visible".split():
                wire["target_"+flag] = "unknown"
            if fault == "attempted": wire.update(action_attempted="true")
            if fault == "uncertain": wire.update(action_attempted="unknown")
            if fault == "contradiction": wire.update(action_start_ns="1")
            if fault == "other_error": wire.update(control_error="target_changed")
            if fault == "missing": wire.pop("before_ns")
            response = "".join(f"INSTRUMENTATION_RESULT: {key}={value}\n" for key, value in wire.items())
            if fault == "malformed": response += "INSTRUMENTATION_CODE: 1\n"
            receipt = dict(wire, response_admitted=fault != "unadmitted", observer_apk_sha256=device.observer_apk_sha256,
                           input_method="semantic_click", target_steps=0)
            raise AndroidControlError("controller_rejected_or_uncertain", receipt, snapshot=ui, node=node,
                host_start_ns=n*100+10, host_end_ns=n*100+20,
                raw_control_response=None if fault == "lost" else response+"INSTRUMENTATION_CODE: 0\n")

        device.semantic_click = click
        device.snapshot = lambda **_: snapshot(3)
        with tempfile.TemporaryDirectory() as raw, patch.object(q.time,"monotonic_ns",side_effect=[250,260,50*10**9,50*10**9]):
            driver = q.j.Jbv1Driver(device, Path(raw)/"android", session_id="s", package=q.j.PACKAGE, read_fields=fields)
            driver.boot_id = "b"
            owner = SimpleNamespace(driver=driver, runner=SimpleNamespace(pump=lambda: None, replay=None),
                                    current=lambda **_: {"model": {**ORIGINAL, "mainVolume": 1}})
            if fault:
                with self.assertRaises((AndroidError, q.Incomplete, q.BehaviorFailure)):
                    q.Handoff.open_volume(owner, "open_phone_volume")
                with self.assertRaises(q.Incomplete):
                    q.Handoff.open_volume(owner, "cleanup_open_volume", recovery_only=True)
            else:
                witness = q.Handoff.open_volume(owner, "open_phone_volume")
                self.assertEqual(witness["source_id"], "ui-00003")
            return driver.actions

    def test_one_fresh_source_and_one_accepted_click_after_zero_input_refusal(self):
        first, second = self.open_volume()
        self.assertEqual(first["control_receipt"]["action_attempted"], "false")
        self.assertIs(second["control_receipt"]["accepted"], True)
        self.assertNotEqual(first["source_id"], second["source_id"])
        self.assertNotEqual(first["target"]["bounds"], second["target"]["bounds"])

    def test_no_click_after_uncertainty_or_changed_context(self):
        for fault in ("lost", "unadmitted", "attempted", "uncertain", "missing", "contradiction", "malformed",
                      "other_error", "duplicate", "activity", "reboot", "helper", "stale", "disconnected"):
            with self.subTest(fault=fault):
                self.assertEqual(len(self.open_volume(fault)), 1)

    def test_no_third_call_when_rejected_again_or_dialog_unconfirmed(self):
        for fault in ("second_refusal", "wrong_volume", "readback_activity"):
            with self.subTest(fault=fault):
                self.assertEqual(len(self.open_volume(fault)), 2)


class RecipeTests(unittest.TestCase):
    def run_recipe(self, *, lost_open=False, lost_choice=False, final_unowned=False, lost_stop=False, stop_not_applied=False, reboot_stop=False, startup_launcher=False, unconfirmed_source_stop=False,
                   evidence_only=False, no_fade=False, stale_volume=False, missing_write=False, rejected_input=False):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw)
            state={"model":deepcopy(ORIGINAL),"panel":"launcher" if startup_launcher else "main","phone":False,"sequence":0,"phase":0,
                   "calls":[],"saved_owner_before_stop":None,"pid":100,"boot":"b","pid_counter":100}
            class Replay:
                def __init__(self, executable, out_dir, scenario, **kwargs):
                    self.out_dir=Path(out_dir);self.out_dir.mkdir()
                    self.events=[]
                    (self.out_dir/'replay_scenario.json').write_text('{}')
                    (self.out_dir/'launch-intent.json').write_text('{}')
                def record(self, ident=1, payload=b''):
                    state['sequence']+=1
                    self.events.append(command(state['sequence'],time.monotonic_ns(),state['model'],ident,payload))
                def echo(self):
                    self.events.append(display(time.monotonic_ns(),state['model']['mainVolume']))
                def start(self):
                    self.record()
                    self.echo()
                    self.events.append({'state':'advertising_state','hiddenAfterSubscribe':True,'advertising':False,
                        'hideAfterSubscribeConfigured':True,'displaySubscribed':True})
                def release_after_idle(self,*a,**k):return {}
                def health_problem(self):return ''
                def finish(self,completed):
                    if final_unowned:
                        state['model']['mode']=119;self.record()
                        state['model']['mode']=56;self.record()
                    state['saved_owner_before_stop']=json.loads((root/q.OWNER).read_text())
                    self.events += [{'state':'stopping','sessionTransportActive':True},
                        {'state':'session_transport','active':False},{'state':'stopped'}]
                    result={'lifecycle_completed':completed,'graceful_stop_confirmed':not unconfirmed_source_stop,'events':self.events}
                    (self.out_dir/'v1replay.log').write_text(''.join('V1REPLAY_EVENT '+json.dumps(e)+'\n' for e in self.events))
                    (self.out_dir/'behavior_replay_result.json').write_text(json.dumps(result))
                    (self.out_dir/'detector-state.json').write_text(json.dumps(state['model']))
                    return result
            class Device:
                observer_apk_sha256 = 'a' * 64
                def info(self):return SimpleNamespace(serial='fixture-device',boot_id='b')
                def package_info(self,*a):return SimpleNamespace(version_name='2026.11.04',version_code='2026110400')
                def snapshot(self):
                    state['calls'].append('snapshot')
                    nodes=q.parse_ui('<hierarchy><node package="com.johnboysoftware.jbv1" resource-id="com.johnboysoftware.jbv1:id/btConnect" text="Connect" visible-to-user="true" enabled="true" bounds="[0,0][10,10]"/></hierarchy>')
                    return SimpleNamespace(boot_id='b',nodes=nodes,observer_apk_sha256=self.observer_apk_sha256,
                        foreground_activity=q.j.PACKAGE+'/.MainActivity'
                        if state['panel']=='main' else 'com.zui.launcher/.drawer.DrawerLauncher')
                def process_state(self,*a):return {'boot_id':state['boot'],'returncode':0 if state['pid'] else 1,'pid':state['pid']}
                def force_stop(self,*a):
                    state['calls'].append('force_stop')
                    if not stop_not_applied:state.update(phone=False,panel='main',pid=None)
                    if reboot_stop:state['boot']='other_boot'
                    if lost_stop:raise q.Incomplete('lost stop reply')
                def launch(self,*a):
                    state['calls'].append('launch');state['pid_counter']+=1
                    state.update(panel='main',pid=state['pid_counter'])
            device=Device()
            class Driver:
                def __init__(self,device,directory,**kwargs):
                    self.device=device;self.directory=Path(directory);self.directory.mkdir(parents=True)
                    self.session_id=kwargs['session_id'];self.boot_id='b'
                    self.observations=[];self.actions=[];self.observation_errors=[]
                def _record(self,*args):return self.observe('initial')
                def observe(self,label,**kwargs):
                    if state['boot']!='b':raise q.Incomplete('Android reboot retired the admitted JBV1 session')
                    fields=({'connected':False,'screen':'main'} if state['panel']=='main' else
                        {'screen':'volume','app_muted':False,'main_volume':state['model']['mainVolume'],'mute_volume':0}
                        if state['panel']=='volume' else {'screen':'v1','connected':True,'has_alert':state['phase'] in (1,3,5)})
                    path='ui-'+str(len(self.observations))+'.xml'
                    (self.directory/path).write_text('<hierarchy><node package="com.johnboysoftware.jbv1" resource-id="com.johnboysoftware.jbv1:id/sbAlertV1" class="android.widget.SeekBar" visible-to-user="true" enabled="true" bounds="[0,0][100,20]" actions="16908349" range-type="0" range-min="0.0" range-max="9.0" range-current="'+str(float(state['model']['mainVolume']))+'"/></hierarchy>')
                    row={'fields':fields,'ui_xml_path':path,'observer_apk_sha256':self.device.observer_apk_sha256,
                         'foreground_activity':q.j.PACKAGE+('/.MainActivity' if state['panel']=='main' else '/.V1Screen')}
                    self.observations.append(row);return row
                def semantic_click(self,label,selector,**kwargs):
                    state['calls'].append(label)
                    if lost_open and label=='open_phone_volume':raise q.Incomplete('lost open reply')
                    if 'connect' in label:state.update(phone=True,panel='v1');runner.replay.record()
                    elif 'open' in label:state['panel']='volume'
                    elif 'close' in label:state['panel']='v1'
                    action={'host_bounds_ns':[time.monotonic_ns(),time.monotonic_ns()]};self.actions.append(action);return action
                def semantic_set_progress(self,label,selector,target):
                    state['calls'].append(label)
                    before=time.monotonic_ns()
                    owner=json.loads((root/q.OWNER).read_text())
                    assert owner['intents'][-1]['state']=='intent'
                    if not (missing_write and label=='phone_choice'):
                        state['model']['mainVolume']=target
                        runner.replay.record(0x39,bytes([target,0,0xF2]))
                    runner.replay.echo()
                    source=self.observations[-1]['ui_xml_path']
                    action={'host_bounds_ns':[before,time.monotonic_ns()],'kind':label,'value':target,
                            'input_method':'semantic_set_progress',
                            'control_receipt':{'control_action':'set_progress','response_admitted':True,
                                'action_attempted':True,'accepted':not rejected_input,
                                'target_resource_id':q.j.PACKAGE+':id/sbAlertV1'},
                            'raw_source':{'path':source,'sha256':q.sha(self.directory/source)}}
                    self.actions.append(action)
                    if lost_choice and label=='phone_choice':raise q.Incomplete('lost reply after actual six')
                    return action
            journal=SimpleNamespace(value={'baseline':{'device':{'proxy_ble':True},'obd':{'enabled':False},
                        'slots':{'enabled':False}}},audio_intent=lambda *a:None)
            audio={**q.PATCH,'voiceVolume':97}
            slots={'activeSlot':0,'slots':[{'alertPersist':0}]}
            http=SimpleNamespace(request=lambda endpoint:audio if endpoint=='/api/audio/settings' else slots)
            runner=SimpleNamespace(camera=None,journal=journal,directory=root,expected={'git':'e720346','image':'c9134a2c7'},
                args=SimpleNamespace(android_serial='fixture-device',adb='adb',android_observer_apk_sha256='a'*64,replay_executable='not-run',evidence_only=evidence_only),
                plan={},http=http,recovery_write=lambda *a:None,mode=lambda _: {'persist':0,'enabled':False},
                pump=lambda:None,checks=[],observe_replay_target=lambda:state['calls'].append('observe_target'))
            runner.wait=lambda _:runner.replay.echo()
            def phase(runner,index,advance=False):
                state['phase']=index
                stamp=time.monotonic_ns()
                runner.replay.events.append({'state':'stimulus_requested','expected':{'phase':'external_'+str(index)}})
                if index:
                    target=1 if index in (1,3,5) else 6 if any(i.get('target')==6 for i in json.loads((root/q.OWNER).read_text())['intents']) else 4
                    if no_fade:target=state['model']['mainVolume']
                    if stale_volume and index==2:target=4
                    if missing_write and index in (2,4,6):target=4
                    if state['model']['mainVolume']!=target:
                        state['model']['mainVolume']=target;runner.replay.record(0x39,bytes([target,0,0xF2]))
                runner.replay.echo()
                return {'accepted_ns':stamp}
            def navigation(runner,driver,action,expected,**kwargs):
                return {'result':'PASS','witness':driver.observe('navigation')}
            def transaction(runner,driver,action,judge,**kwargs):
                if evidence_only and action['kind']=='phone_choice':
                    raise AssertionError('collector attempted to grade phone response')
                return {'result':'PASS','action':action}
            with patch.object(q.AndroidDevice,'select',return_value=device),patch.object(q,'ReplaySession',Replay), \
                 patch.object(q.j,'_prepare_awake',side_effect=lambda *a,**k:state['calls'].append('awake')), \
                 patch.object(q.j,'Jbv1Driver',Driver),patch.object(q.j,'_wait_phase',phase), \
                 patch.object(q.j,'_wait_navigation',navigation),patch.object(q.j,'_wait_transaction',transaction):
                error=None
                try:q.run_handoff(runner,deepcopy(ORIGINAL))
                except q.Incomplete as exc:error=exc
            state['retained_replay_owner'] = runner.replay is not None
            proof=json.loads((root/'jbv1/quiet-handoff.json').read_text())
            owner=json.loads((root/q.OWNER).read_text())
            return deepcopy(state),proof,owner,error

    def test_complete_case_compensates_before_stop_without_camera(self):
        state,proof,owner,error=self.run_recipe()
        self.assertIsNone(error)
        self.assertTrue(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual(state['saved_owner_before_stop']['restoration'],'live_model_verified')
        self.assertEqual(state['calls'].count('phone_choice'),1)
        self.assertEqual(state['calls'].count('restore_original'),1)
        self.assertEqual(state['model'],ORIGINAL)

    def test_evidence_only_retains_actual_volumes_without_requiring_fade_or_hold(self):
        for fault,expected in (({'no_fade':True},[4,6,6,6,6,6,6]),({'stale_volume':True},[1,6,4,1,6,1,6]),
                               ({'missing_write':True},[1,1,4,1,4,1,4])):
            with self.subTest(fault=fault):
                state,proof,owner,error=self.run_recipe(evidence_only=True,**fault)
                self.assertIsNone(error)
                self.assertTrue(proof['collection_completed'])
                self.assertEqual([w['feedback']['main_volume'] for w in proof['witnesses']],expected)
                self.assertEqual(state['calls'].count('phone_choice'),1)
                self.assertEqual(state['calls'].count('restore_original'),0 if fault.get('missing_write') else 1)
                self.assertEqual(proof['phone_choice']['result'],'CAPTURED')
                self.assertEqual(proof['phone_choice']['witness']['fields']['main_volume'],expected[1])
                self.assertEqual(state['model'],ORIGINAL)
                self.assertEqual(owner['restoration'],'verified')
                self.assertFalse(any(row['check']==q.CHECK and row['result']=='PASS' for row in proof['checks']))

    def test_evidence_only_rejects_uncertain_slider_and_unowned_model_mutation(self):
        for fault in ({'lost_choice':True},{'final_unowned':True},{'rejected_input':True}):
            with self.subTest(fault=fault):
                state,proof,owner,error=self.run_recipe(evidence_only=True,**fault)
                self.assertIsNotNone(error)
                self.assertFalse(proof['collection_completed'])
                self.assertEqual(state['calls'].count('phone_choice'),1)
                if fault.get('final_unowned'):
                    self.assertEqual(owner['restoration'],'unverified')

    def test_unconfirmed_source_stop_retains_owner_for_independent_shared_cleanup(self):
        state, proof, owner, error = self.run_recipe(unconfirmed_source_stop=True)
        self.assertIsNotNone(error)
        self.assertTrue(state["retained_replay_owner"])
        self.assertFalse(proof["collection_completed"])
        self.assertEqual(owner["restoration"], "unverified")

    def test_original_launcher_is_awakened_launched_then_snapshotted_before_any_fixture_work(self):
        state,proof,owner,error=self.run_recipe(startup_launcher=True)
        self.assertIsNone(error)
        self.assertEqual(state['calls'][:3],['awake','launch','snapshot'])
        self.assertTrue(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')

    def test_lost_open_does_not_repeat_in_cleanup_after_alert_clear(self):
        state,proof,owner,error=self.run_recipe(lost_open=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(state['calls'].count('open_phone_volume'),1)
        self.assertNotIn('cleanup_open_volume',state['calls'])
        self.assertNotIn('phone_choice',state['calls'])
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual(state['model'],ORIGINAL)

    def test_lost_choice_keeps_incomplete_but_original_compensation_and_final_drain_are_verified(self):
        state,proof,owner,error=self.run_recipe(lost_choice=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual(state['calls'].count('phone_choice'),1)
        self.assertEqual(state['calls'].count('restore_original'),1)
        self.assertEqual(next(c for c in proof['checks'] if c['check']==q.CHECK)['result'],'INCOMPLETE')
        self.assertEqual(state['model'],ORIGINAL)

    def test_final_drain_cannot_hide_transient_unowned_model_even_after_live_original(self):
        state,proof,owner,error=self.run_recipe(final_unowned=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(owner['restoration'],'unverified')
        self.assertEqual(next(c for c in proof['checks'] if c['check']==q.CHECK)['result'],'FAIL')

    def test_lost_stop_reply_is_resolved_by_stopped_read_without_repeating_stop(self):
        state,proof,owner,error=self.run_recipe(lost_stop=True)
        self.assertIsNone(error)
        self.assertTrue(proof['collection_completed'])
        self.assertEqual(state['calls'].count('force_stop'),1)
        self.assertEqual(state['calls'].count('launch'),2)
        self.assertIn('stop_error',owner['detach_intent'])
        self.assertEqual(owner['detach_intent']['state'],'verified')

    def test_unapplied_stop_is_not_repeated_during_original_volume_compensation(self):
        state,proof,owner,error=self.run_recipe(lost_stop=True,stop_not_applied=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(state['calls'].count('force_stop'),1)
        self.assertEqual(state['calls'].count('launch'),1)
        self.assertEqual(state['calls'].count('restore_original'),1)
        self.assertEqual(owner['restoration'],'verified')
        self.assertEqual(state['model'],ORIGINAL)

    def test_boot_change_after_stop_refuses_launch_or_compensating_input(self):
        state,proof,owner,error=self.run_recipe(reboot_stop=True)
        self.assertIsNotNone(error)
        self.assertFalse(proof['collection_completed'])
        self.assertEqual(state['calls'].count('force_stop'),1)
        self.assertEqual(state['calls'].count('launch'),1)
        self.assertEqual(state['calls'].count('restore_original'),0)
        self.assertEqual(owner['restoration'],'unverified')


class IndependentRecoveryTests(unittest.TestCase):
    def test_unverified_model_refuses_app_stop_but_restores_awake_independently(self):
        for awake_error in (None, q.Incomplete("timeout changed externally")):
            with self.subTest(awake_error=awake_error), tempfile.TemporaryDirectory() as raw:
                root = Path(raw)
                runner = SimpleNamespace(directory=root, expected={"git": "fixture", "image": "image"})
                (root/q.OWNER).write_text(json.dumps({"schema": 1, "identity": q.j._identity(runner.expected), "restoration": "unverified"}))
                (root/q.j.AWAKE_FILE).write_text("{}")
                (root/q.j.RECOVERY_FILE).write_text(json.dumps({"schema": 1, "identity": q.j._identity(runner.expected),
                    "package": q.j.PACKAGE, "baseline": {"connected": False,
                    "foreground_activity": q.j.PACKAGE+"/.MainActivity"}, "settings_intents": []}))
                with patch.object(q.j, "_restore_awake", side_effect=awake_error) as awake, patch.object(q.AndroidDevice, "select") as select:
                    with self.assertRaises(q.Incomplete):
                        q.j.restore_android(runner)
                    awake.assert_called_once()
                    select.assert_not_called()


class NativeSuccessShapeTests(unittest.TestCase):
    def test_actual_action_result_success_has_structured_receipt_and_raw_source_without_stdout(self):
        entry = q
        from android import ActionResult, UiSnapshot, parse_ui
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw)
            xml='<hierarchy><node package="com.johnboysoftware.jbv1" resource-id="com.johnboysoftware.jbv1:id/sbAlertV1" class="android.widget.SeekBar" visible-to-user="true" enabled="true" bounds="[0,0][100,20]"/></hierarchy>'
            ui=UiSnapshot(parse_ui(xml),xml,100,200,.1,.2,q.j.PACKAGE+'/.V1Screen','b')
            receipt={'response_admitted':True,'action_attempted':True,'accepted':True,'control_action':'set_progress',
                     'target_resource_id':q.j.PACKAGE+':id/sbAlertV1'}
            result=ActionResult(300,400,ui,ui.nodes[0],input_method='semantic_set_progress',control_receipt=receipt)
            driver=q.j.Jbv1Driver(SimpleNamespace(),root/'android',session_id='s',package=q.j.PACKAGE,read_fields=lambda _: {})
            action=driver._record_action('phone_choice',result,6)
            self.assertNotIn('raw_control_response',action)
            entry.slider_receipt(action,driver.directory)
            bad=deepcopy(action);bad['control_receipt']['accepted']=False
            with self.assertRaises(q.Incomplete):entry.slider_receipt(bad,driver.directory)
            bad=deepcopy(action);bad.pop('raw_source')
            with self.assertRaises(q.Incomplete):entry.slider_receipt(bad,driver.directory)
            (driver.directory/action['raw_source']['path']).write_text(xml+' ')
            with self.assertRaises(q.Incomplete):entry.slider_receipt(action,driver.directory)


class ModelInputTests(unittest.TestCase):
    def test_explicit_model_envelope_and_canonical_input_have_no_default(self):
        for wrapped in (False, True):
            with self.subTest(wrapped=wrapped), tempfile.TemporaryDirectory() as raw:
                path = Path(raw) / "selected.json"
                path.write_text(json.dumps({"original_model": ORIGINAL} if wrapped else ORIGINAL))
                supplied = q.load_detector_model(path)
                self.assertEqual(supplied["model"], ORIGINAL)
                self.assertEqual(supplied["source"]["sha256"], q.sha(path))
                with self.assertRaises(ValueError):
                    q.load_detector_model(path, expected_sha256="0"*64)
        for key, value in (("mainVolume", 6), ("savedMainVolume", 6), ("mode", 119),
                           ("userBytes", [126,255,255,255,255,255])):
            with self.subTest(key=key), tempfile.TemporaryDirectory() as raw:
                path = Path(raw) / "selected.json"
                path.write_text(json.dumps({**ORIGINAL, key: value}))
                with self.assertRaises(ValueError):
                    q.load_detector_model(path)

    def test_copy_is_bound_before_runtime_and_offline_admission_needs_no_original_path(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            selected = root / "selected.json"
            selected.write_text(json.dumps({"original_model": ORIGINAL}))
            output = root / "run"
            output.mkdir()
            runner = SimpleNamespace(directory=output, plan={},
                args=SimpleNamespace(detector_model=str(selected), detector_model_sha256=q.sha(selected)))
            order = []
            def collect(actual, model):
                order.append("collect")
                self.assertIs(actual, runner)
                self.assertEqual(model, ORIGINAL)
                self.assertEqual(q.admit_model_copy(output, {"original_model": ORIGINAL}), ORIGINAL)
            with patch.object(q, "run_handoff", side_effect=collect), patch.object(q, "analyze_quiet", side_effect=lambda _: order.append("analyze")):
                self.assertEqual(q.run_quiet(runner), [])
            self.assertEqual(order, ["collect", "analyze"])
            selected.unlink()
            self.assertEqual(q.admit_model_copy(output, {"original_model": ORIGINAL}), ORIGINAL)
            for cause in ("raw", "canonical", "owner", "path"):
                plan = deepcopy(runner.plan)
                copied = output / plan["quiet_detector_model"]["copied_input_path"]
                canonical = output / plan["quiet_detector_model"]["selected_model_path"]
                old_raw, old_canonical = copied.read_bytes(), canonical.read_bytes()
                owner = {"original_model": deepcopy(ORIGINAL)}
                if cause == "raw":
                    copied.write_bytes(old_raw+b" ")
                elif cause == "canonical":
                    canonical.write_bytes(old_canonical+b" ")
                elif cause == "owner":
                    owner["original_model"]["mode"] = 119
                else:
                    plan["quiet_detector_model"]["copied_input_path"] = "../selected.json"
                (output / "observations.json").write_text(json.dumps(plan))
                with self.subTest(cause=cause), self.assertRaises(q.Incomplete):
                    q.admit_model_copy(output, owner)
                copied.write_bytes(old_raw)
                canonical.write_bytes(old_canonical)
                (output / "observations.json").write_text(json.dumps(runner.plan))

    def test_changed_input_refuses_before_any_fixture_or_android_work(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            selected = root / "selected.json"
            selected.write_text(json.dumps(ORIGINAL))
            runner = SimpleNamespace(directory=root, plan={}, args=SimpleNamespace(
                detector_model=str(selected), detector_model_sha256="0"*64))
            with patch.object(q, "run_handoff") as collect:
                with self.assertRaises(q.Incomplete):
                    q.run_quiet(runner)
                collect.assert_not_called()
            self.assertFalse((root / "jbv1-quiet-model-input.json").exists())


if __name__ == "__main__":
    unittest.main()
