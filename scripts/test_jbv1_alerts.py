"""Source/native/physical controls for the broader-alert recipe."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))

import jbv1_alerts as subject  # noqa: E402
from android import parse_ui  # noqa: E402
from jbv1 import observation_record  # noqa: E402

P = subject.PACKAGE
NS = subject.NS
MODEL = {"schemaVersion":1,"v1Version":"4.1038","mode":56,"mainVolume":4,"mutedVolume":0,
         "savedMainVolume":4,"savedMutedVolume":0,"userBytes":[127,255,255,255,255,255],
         "sweepDefinitions":[{"index":0,"lowerMHz":24050,"upperMHz":24150},
                             {"index":1,"lowerMHz":34100,"upperMHz":34200}]}


def xml_node(name,text="",*,visible=True):
    import html
    return f'<node package="{P}" resource-id="{P}:id/{name}" class="android.widget.TextView" text="{html.escape(text,quote=True)}" visible-to-user="{str(visible).lower()}" enabled="true" bounds="[1,1][20,20]"/>'


def ui(*,frequency=None,band=None,status="L",secondary=None,extra="",blank=True,info=True):
    nodes = [xml_node("tvStatus",status),xml_node("tvProfileSweeps","Unknown")]
    if info:nodes += [xml_node("tvV1C","GN2"),xml_node("tvJBV1info","2026.11.04 711 v4.1038")]
    if frequency is not None:nodes.append(xml_node("tvPriorityFrequency",frequency))
    elif blank:nodes.append(xml_node("tvPriorityFrequency","",visible=False))
    if band is not None:nodes.append(xml_node("tvPriorityBand",band))
    if secondary is not None:nodes.append(xml_node("tvStatus2",secondary))
    raw = '<hierarchy>'+''.join(nodes)+extra+'</hierarchy>'
    return SimpleNamespace(nodes=parse_ui(raw),raw_xml=raw,foreground_activity=P+"/.V1Screen",
        host_start_ns=20*NS,host_end_ns=20*NS+10,boot_id="boot",device_uptime_before_s=20.,device_uptime_after_s=20.1,
        observation_backend="observer",observer_apk_sha256="a"*64,observer_protocol="1",observer_version="1.12")


def record(snapshot,source="ui-00001"):
    return observation_record(snapshot,session_id="case",source_id=source,fields=subject.read_alert_fields(snapshot))


def command(pid=1,*,when=5*NS,seq=1,model=None,generation=0,payload=b""):
    raw = bytes((0xAA,0xDA,0xE6,pid,len(payload)+1))+payload
    raw += bytes((sum(raw)%256,0xAB))
    return {"state":"detector_command","hostMonotonicNs":when,"commandSequence":seq,
        "transportGeneration":generation,"commandID":pid,"commandHex":raw.hex().upper(),"payloadHex":payload.hex().upper(),
        "accepted":True,"modelState":deepcopy(MODEL if model is None else model),"completingCharacteristic":"B6D4"}


def bundle(index, *,sequence=1,when=10*NS,global_start=1):
    source = {"state":"stimulus_requested","sourceIndex":index*360,"stimulusSequence":sequence,
              "requestedHostMonotonicNs":when,"replayOffsetSeconds":index*120,
              "expected":{"phase":f"external_{index}","alerts":[],"muted":False,"displayOn":True,
                          "modeChar":"L","mainVolume":4,"muteVolume":0,"arrowBlink":False,
                          "bandBlink":False,"bogeyCounterBlink":False},"notifications":[]}
    if index in (1,3,5):
        band,freq,bars,mask,_ = subject.CASES[(index-1)//2]
        source["expected"]["alerts"] = [{"band":band,"bandMask":mask,"frequencyMHz":freq,"bars":bars,
                                         "direction":"FRONT","priority":True,"junk":False}]
    events=[source]
    for ordinal,packet in enumerate(subject.phase_packets(index)):
        source["notifications"].append({"ordinal":ordinal,"channel":"display_short",
            "kind":"alert_row" if ordinal == 0 else "display_frame","bytesHex":packet.hex().upper(),
            **({"alertRowIndex":1 if index in (1,3,5) else 0,"alertRowCount":1 if index in (1,3,5) else 0} if ordinal == 0 else {})})
        common = {"globalTxSequence":global_start+ordinal,"stimulusSequence":sequence,"emissionOrdinal":ordinal,
                  "characteristic":"B2CE","payloadHex":packet.hex().upper(),"payloadSha256":hashlib.sha256(packet).hexdigest()}
        events += [{**common,"state":"notification_requested","hostMonotonicNs":when+1+ordinal*2},
                   {**common,"state":"notification_accepted","hostMonotonicNs":when+2+ordinal*2}]
    return events


class NativeAlertTests(unittest.TestCase):
    def grade(self,snapshot,index=0):
        return subject.grade_android_phase([record(snapshot)],index,start_ns=19*NS,deadline_ns=21*NS,observed_until_ns=21*NS)

    def test_x_k_and_positive_uppercase_laser_are_independent_actual_values(self):
        for index,frequency,band in ((1,"10.525","X band"),(3,"24.199","K band"),(5,"LASER","LASER")):
            with self.subTest(index=index):
                snap=ui(frequency=frequency,band=band,status="1",secondary="L")
                result=self.grade(snap,index)
                self.assertEqual(result["result"],"PASS")
                fields=result["witness"]["fields"]
                self.assertEqual(fields["frequency"],None if index == 5 else frequency)
                self.assertEqual(fields["primary_label"],frequency)
        self.assertEqual(subject.phase_packets(5)[0][5:-2],bytes.fromhex("110000FF002180"))

    def test_clear_requires_positive_idle_and_actual_unique_empty_widget(self):
        base=ui(extra=xml_node("tvFreq","24.199")+xml_node("tvMuted","LO"))
        fields=subject.read_alert_fields(base)
        self.assertIs(fields["has_alert"],False)
        self.assertEqual(fields["table_frequencies"],["24.199"])
        self.assertIs(fields["primary_idle_observed"],True)
        self.assertEqual(self.grade(base)["result"],"PASS")
        for snapshot in (ui(blank=False),ui(extra=xml_node("tvPriorityFrequency","",visible=False)),
                         ui(status="1",secondary="L"),ui(status="",secondary="L"),
                         ui(frequency="24.199",band="K band"),ui(band="LASER"),ui(secondary="L"),ui(info=False)):
            with self.subTest(xml=snapshot.raw_xml):self.assertNotEqual(self.grade(snapshot)["result"],"PASS")

    def test_missing_laser_label_or_conflicting_positive_alert_never_becomes_clear(self):
        for snapshot in (ui(frequency="LASER",band="Laser",status="1",secondary="L"),
                         ui(frequency="10.525",band="LASER",status="1",secondary="L"),
                         ui(frequency="LASER",status="1",secondary="L"),ui(band="LASER",status="1",secondary="L")):
            self.assertEqual(self.grade(snapshot,5)["result"],"INCOMPLETE")
            self.assertNotEqual(self.grade(snapshot)["result"],"PASS")
        snapshot=ui(frequency="LASER",band="LASER",status="1",secondary="L")
        self.assertNotEqual(self.grade(snapshot)["result"],"PASS")

    def test_policy_suppression_is_configuration_incomplete_not_automatic_product_failure(self):
        snapshot=ui(status="1",secondary="L",extra=xml_node("tvFreq","24.199")+xml_node("tvMuted","LO"))
        result=self.grade(snapshot,3)
        self.assertEqual(result["result"],"INCOMPLETE")
        self.assertEqual(result["finding_kind"],"configuration_or_unqualified_UI")
        self.assertEqual(result["policy_or_history_sources"],["ui-00001"])

    def test_stale_or_overlapping_native_read_cannot_establish_phase(self):
        row=record(ui(frequency="LASER",band="LASER",status="1",secondary="L"))
        for bounds in ([18*NS,20*NS],[20*NS,22*NS]):
            changed=deepcopy(row);changed["host_bounds_ns"]=bounds
            self.assertEqual(subject.grade_android_phase([changed],5,start_ns=19*NS,deadline_ns=21*NS)["result"],"INCOMPLETE")

    def test_final_native_regrade_cannot_use_a_capture_after_the_original_close(self):
        row=record(ui(frequency="LASER",band="LASER",status="1",secondary="L"))
        self.assertEqual(subject.grade_android_phase([row],5,start_ns=19*NS,deadline_ns=21*NS,
            observed_until_ns=19*NS+1)["result"],"INCOMPLETE")
        self.assertEqual(subject.grade_android_phase([row],5,start_ns=19*NS,deadline_ns=21*NS,
            observed_until_ns=row["host_bounds_ns"][1])["result"],"PASS")


class AcceptedBundleTests(unittest.TestCase):
    def test_all_selected_bands_and_clears_have_exact_packet_pairs(self):
        for index in range(7):
            with self.subTest(index=index):
                result=subject.accepted_alert_phase(bundle(index),index)
                self.assertIsNotNone(result)
                self.assertFalse(result["notification_acceptance_is_dut_ack"])
                self.assertEqual(len(result["accepted_bundle"]),2)

    def test_laser_zero_is_an_active_band_count_not_an_empty_table(self):
        events=bundle(5);events[0]["expected"]["alerts"]=[]
        with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,5)
        self.assertEqual(subject.phase_expected(5)["frequency"],None)
        self.assertIs(subject.phase_expected(5)["has_alert"],True)

    def test_filtered_band_and_unknown_policy_changes_are_incomplete(self):
        for key,value in (("muted",True),("modeChar","A"),("mainVolume",0),("displayOn",False)):
            events=bundle(1);events[0]["expected"][key]=value
            with self.subTest(key=key),self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,1)
        events=bundle(1);events[0]["expected"]["alerts"][0]["band"]="ka"
        with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,1)

    def test_wrong_canonical_bytes_hash_count_or_missing_actual_queue_never_pass(self):
        mutations=[lambda e:e[2].update(payloadSha256="0"*64),lambda e:e.pop(1),
                   lambda e:e[0]["notifications"][0].update(alertRowCount=0),
                   lambda e:e[0].update(sourceIndex=0),lambda e:e[0].update(replayOffsetSeconds=0),
                   lambda e:e[0]["notifications"][0].update(bytesHex=subject.phase_packets(3)[0].hex().upper())]
        for mutate in mutations:
            events=bundle(1);mutate(events)
            with self.subTest(events=events),self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,1)
        self.assertIsNone(subject.accepted_alert_phase(bundle(1)[:-1],1))

    def test_table_before_display_and_actual_global_order_are_required(self):
        events=bundle(3)
        events=[events[0],events[1],events[3],events[4],events[2]]
        events[-1]["hostMonotonicNs"]=events[-2]["hostMonotonicNs"]+1
        with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,3)
        events=bundle(3);events[4]["globalTxSequence"]=1
        with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(events,3)

    def test_async_bundle_queue_precedes_first_acceptance_but_each_cohort_is_ordered(self):
        events=bundle(1)
        events[1]["hostMonotonicNs"]=10*NS+1
        events[3]["hostMonotonicNs"]=10*NS+2
        events[2]["hostMonotonicNs"]=10*NS+3
        events[4]["hostMonotonicNs"]=10*NS+4
        self.assertEqual(subject.accepted_alert_phase(events,1)["accepted_ns"],10*NS+4)
        for mutate in (lambda e:e[3].update(hostMonotonicNs=10*NS),
                       lambda e:e[4].update(hostMonotonicNs=10*NS+2),
                       lambda e:e[1].update(hostMonotonicNs=10*NS-1),
                       lambda e:e[2].update(hostMonotonicNs=10*NS),
                       lambda e:e[4].update(payloadSha256="0"*64)):
            changed=deepcopy(events);mutate(changed)
            with self.assertRaises(subject.Incomplete):subject.accepted_alert_phase(changed,1)



class OriginalModelTests(unittest.TestCase):
    def history(self):
        display={"state":"notification_accepted","payloadHex":subject.phase_packets(0)[1].hex().upper()}
        return [display,command(),command(0x41,when=6*NS,seq=2),
                {"state":"stopping","sessionTransportActive":True}, {"state":"session_transport","active":False},
                {"state":"stopped"}]

    def test_original_model_and_graceful_stop_are_independent_of_app_qualification(self):
        result=subject.audit_model(self.history(),MODEL,1,closed=True)
        self.assertIs(result["all_model_fields_original"],True)

    def test_stopped_model_return_can_explain_volatile_mute_without_passing_alerts(self):
        rows = self.history()
        rows[2] = command(0x34, when=6*NS, seq=2)
        with self.assertRaises(subject.Incomplete):
            subject.audit_model(rows, MODEL, 1, closed=True)
        result = subject.audit_model(rows, MODEL, 1, closed=True, stopped_model_return=True)
        self.assertEqual(result["stopped_session_mutes"], [rows[2]])
        for bad in (command(0x34, when=6*NS, seq=2, payload=b"x"),
                    command(0x13, when=6*NS, seq=2),
                    command(0x34, when=6*NS, seq=2, model={**MODEL, "mode": 8})):
            with self.subTest(bad=bad), self.assertRaises(subject.Incomplete):
                subject.audit_model([rows[0], rows[1], bad, *rows[3:]], MODEL, 1,
                                    closed=True, stopped_model_return=True)
        with self.assertRaises(subject.Incomplete):
            subject.audit_model(rows[:-1], MODEL, 1, closed=True, stopped_model_return=True)

    def test_exact_non_detector_version_rejection_is_recorded_without_response_claim(self):
        rejected=command(1,when=6*NS,seq=2)
        rejected.update(commandHex="AAD0E6010162AB",accepted=False,rejectionReason="invalidRequestHeader")
        rows=self.history();rows[2]=rejected
        result=subject.audit_model(rows,MODEL,1,closed=True)
        self.assertEqual(result["non_target_rejections"],[rejected])
        self.assertIn("no successful reply claim",result["non_target_scope"])
        for update in ({"accepted":True},{"accepted":0},{"rejectionReason":"unsupportedRequest"},
                       {"commandHex":"AADAE601016CAB"},{"commandHex":"AAD8E601016AAB"},
                       {"commandHex":"AAD0E4010160AB"},{"commandHex":"AAD0E639019AAB","commandID":0x39},
                       {"commandHex":"AAD0E6010163AB"},{"commandHex":"AAD0E601020063AB","payloadHex":"00"},
                       {"commandID":True},{"modelState":{**MODEL,"mainVolume":6}},{"transportGeneration":1}):
            changed=deepcopy(rows);changed[2].update(update)
            with self.subTest(update=update),self.assertRaises(subject.Incomplete):
                subject.audit_model(changed,MODEL,1,closed=True)


    def test_all_defined_non_detector_destinations_and_all_exclusions_are_systematic(self):
        def probe(destination,*,origin=0xE6,ident=1,payload=b""):
            row=command(ident,when=6*NS,seq=2)
            raw=bytes((0xAA,destination,origin,ident,len(payload)+1))+payload
            raw+=bytes((sum(raw)%256,0xAB))
            row.update(commandHex=raw.hex().upper(),payloadHex=payload.hex().upper(),accepted=False,rejectionReason="invalidRequestHeader")
            return row
        for device_id in range(8):
            with self.subTest(device_id=device_id):
                rows=self.history();rows[2]=probe(0xD0+device_id)
                result=subject.audit_model(rows,MODEL,1,closed=True)
                self.assertEqual(result["non_target_device_ids"],[device_id])
                self.assertEqual(len(result["non_target_rejections"]),1)
        for device_id in range(8):
            original=probe(0xD0+device_id)
            invalid=[probe(0xD0+device_id,origin=0xE4),probe(0xD0+device_id,payload=b"\x00")]
            invalid += [probe(0xD0+device_id,ident=ident) for ident in (0x13,0x15,0x34,0x35,0x36,0x39)]
            for change in ({"accepted":True},{"accepted":0},{"rejectionReason":"unsupportedRequest"},
                           {"commandID":True},{"payloadHex":"00"},{"modelState":{**MODEL,"mode":119}},
                           {"transportGeneration":1},{"commandHex":original["commandHex"][:-4]+"00AB"}):
                invalid.append({**original,**change})
            for row in invalid:
                rows=self.history();rows[2]=row
                with self.assertRaises(subject.Incomplete):subject.audit_model(rows,MODEL,1,closed=True)
        for destination in (0xCF,0xD8,0xD9,0xDA,0xDB,0xDF):
            rows=self.history();rows[2]=probe(destination)
            with self.assertRaises(subject.Incomplete):subject.audit_model(rows,MODEL,1,closed=True)


    def test_whole_history_catches_transient_state_and_untimed_retirement(self):
        for inserted in (command(0x36,when=6*NS,seq=2,model={**MODEL,"mode":119},payload=b"\x01"),
                         {"state":"session_transport","active":False},
                         command(0x13,when=6*NS,seq=2,payload=bytes(MODEL["userBytes"]))):
            events=self.history();events.insert(2,inserted)
            with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)
        events=self.history();events[2]["modelState"]["userBytes"][1]=True
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)

    def test_late_same_value_write_and_unowned_stop_cannot_hide_in_final_drain(self):
        events=self.history();events.append(command(0x13,when=8*NS,seq=3,payload=bytes(MODEL["userBytes"])))
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)
        for value in (False,None):
            events=self.history();events[3]["sessionTransportActive"]=value
            with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)

    def test_only_already_on_canonical_display_command_is_admitted_separately(self):
        events=self.history();events[2]=command(0x33,when=6*NS,seq=2)
        result=subject.audit_model(events,MODEL,1,closed=True)
        self.assertEqual(len(result["display_on_noop_commands"]),1)
        events[0]["payloadHex"]=""
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)

    def test_header_field_disagreement_and_nonterminal_or_late_notifications_refuse(self):
        events=self.history();events[2]["commandID"]=1
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)
        events=self.history();events.pop()
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)
        events=self.history();events.insert(-1,{"state":"notification_accepted","hostMonotonicNs":8*NS})
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)
        events=self.history();events.insert(-1,{"state":"stopped"})
        with self.assertRaises(subject.Incomplete):subject.audit_model(events,MODEL,1,closed=True)


class PhysicalAndSourceTests(unittest.TestCase):
    def pixels(self,**changes):
        return {"guards":{"counter":200,"status":200},"band":"x","frequency":"10.525","direction":"FRONT",
                "counter":"1","physical_muted":False,"ble_badge":{"state":"readable","color":"green"},**changes}

    def test_correct_primary_cannot_mask_red_or_incomplete_proxy_rune(self):
        expected={"band":"x","frequency":"10.525","direction":"FRONT","counter":"1","physical_muted":False}
        for badge,status in (({"state":"readable","color":"green"},"PASS"),
                             ({"state":"readable","color":"red"},"FAIL"),({"state":"unreadable","color":"green"},"INCOMPLETE")):
            visual,rune=subject.grade_physical_rows([self.pixels(ble_badge=badge)],expected=expected)
            self.assertEqual(visual["result"],"PASS");self.assertEqual(rune["result"],status)

    def test_unreadable_or_wrong_physical_content_and_laser_scope_remain_distinct(self):
        expected={"band":"k","frequency":"24.199","direction":"FRONT","counter":"1","physical_muted":False}
        self.assertEqual(subject.grade_physical_rows([self.pixels()],expected=expected)[0]["result"],"FAIL")
        self.assertEqual(subject.grade_physical_rows([self.pixels(band=None)],expected=expected)[0]["result"],"INCOMPLETE")
        result=subject.grade_physical_rows([self.pixels(band=None,frequency=None)],laser=True)[0]
        self.assertEqual(result["result"],"NOT_QUALIFIED")

    def test_actual_xml_reprojection_prevents_stored_laser_bit_or_frequency_fill(self):
        with tempfile.TemporaryDirectory() as value:
            directory=Path(value);(directory/"jbv1/android").mkdir(parents=True)
            snap=ui(frequency="LASER",band="LASER",status="1",secondary="L")
            row=record(snap);row["ui_xml_path"]="ui-00001.xml"
            (directory/"jbv1/android/ui-00001.xml").write_text(snap.raw_xml)
            self.assertEqual(subject._raw_observations(directory,{"android_observations":[row]}),[row])
            changed=deepcopy(row);changed["fields"]["frequency"]=0
            with self.assertRaises(subject.Incomplete):subject._raw_observations(directory,{"android_observations":[changed]})
            (directory/"jbv1/android/ui-00001.xml").write_text(snap.raw_xml.replace('text="LASER"','text="K band"'))
            with self.assertRaises(subject.Incomplete):subject._raw_observations(directory,{"android_observations":[row]})

    def test_selected_preset_has_zero_laser_source_and_no_preference_checkpoints(self):
        scenario=subject.alert_scenario()
        self.assertEqual(scenario["frequencyMHz"],0)
        self.assertEqual(len(scenario["samples"]),2520)
        laser=scenario["samples"][5*360]
        self.assertEqual(laser["band"],"laser");self.assertNotIn("frequencyGHz",laser)
        self.assertEqual(laser["strength"],8)
        self.assertEqual(scenario["samples"][360]["frequencyGHz"],10.525)
        self.assertEqual(scenario["samples"][3*360]["frequencyGHz"],24.199)


class ScenarioPresetTests(unittest.TestCase):
    def resolved(self):
        rows=[]
        for index,item in enumerate(subject.alert_scenario()["samples"]):
            alerts=[]
            if item["active"]:
                band,freq,bars,mask,_=subject.CASES[(item["phaseIndex"]-1)//2]
                alerts=[{"band":band,"bandMask":mask,"frequencyMHz":freq,"strength":bars,
                         "direction":"FRONT","directionMask":32,"priority":True,"junk":False}]
            rows.append({"sourceIndex":index,"offsetSeconds":item["offsetSeconds"],
                "phase":f"external_{item['phaseIndex']}","muted":False,"scenarioArrowBlink":False,"alerts":alerts})
        return {"schemaVersion":2,"origin":"external","samples":rows}

    def write(self,directory,document):
        path=directory/"resolved.json";raw=json.dumps(document).encode();path.write_bytes(raw)
        digest=hashlib.sha256(raw).hexdigest()
        events=[{"state":"scenario_resolved","sha256":digest,"byteCount":len(raw),"sampleCount":len(document["samples"]),"origin":"external"},
                {"state":"configured","scenarioSha256":digest,"totalSamples":len(document["samples"]),"scenarioOrigin":"external","blinkProfile":"steady"}]
        return path,events

    def test_full_selected_resolved_projection_is_required_even_when_hashes_self_consist(self):
        with tempfile.TemporaryDirectory() as value:
            directory=Path(value);document=self.resolved()
            path,events=self.write(directory,document)
            self.assertEqual(subject._scenario(path,events),hashlib.sha256(path.read_bytes()).hexdigest())
            for mutate in (lambda d:d["samples"].pop(),lambda d:d["samples"][360]["alerts"][0].update(frequencyMHz=10499),
                           lambda d:d["samples"][5*360]["alerts"][0].update(frequencyMHz=34700),
                           lambda d:d["samples"][360].update(offsetSeconds=0),
                           lambda d:d["samples"][360]["alerts"][0].update(priority=1)):
                changed=deepcopy(document);mutate(changed);path,events=self.write(directory,changed)
                with self.assertRaises(subject.Incomplete):subject._scenario(path,events)

    def test_model_admission_rejects_a_different_volume_before_device_selection(self):
        with tempfile.TemporaryDirectory() as value:
            path=Path(value)/"fixture.json";path.write_text(json.dumps(MODEL))
            self.assertEqual(subject.load_alert_model(path)["model"],MODEL)
            for key in ("mainVolume","mutedVolume","savedMainVolume","savedMutedVolume"):
                changed=deepcopy(MODEL);changed[key]=9;path.write_text(json.dumps(changed))
                with self.assertRaises(subject.Incomplete):subject.load_alert_model(path)


class RuntimePreservationTests(unittest.TestCase):
    def exercise(self,directory,*,finish_error=False,prestage_error=False):
        import time
        calls=[]
        fixture=directory/"independent.json";fixture.write_text(json.dumps(MODEL))
        main=ui();main.foreground_activity=P+"/.MainActivity"
        main.raw_xml='<hierarchy>'+xml_node("btConnect","Connect")+'</hierarchy>'
        main.nodes=parse_ui(main.raw_xml)
        main.host_start_ns=time.monotonic_ns();main.host_end_ns=main.host_start_ns+1
        class Device:
            adb="adb";observation_backend="observer";inputs=0
            def info(self):return SimpleNamespace(serial="synthetic",boot_id="boot")
            def package_info(self,_):return SimpleNamespace(version_name="2026.11.04",version_code="2026110400")
            def launch(self,_):calls.append("launch")
            def snapshot(self):return main
            def semantic_click(self,selector):
                self.inputs+=1
                return SimpleNamespace(snapshot=main,node=main.nodes[0],host_start_ns=main.host_end_ns+1,
                    host_end_ns=main.host_end_ns+2,input_method="semantic_click",observation_retries=(),
                    control_receipt={"accepted":True,"action_attempted":True,"response_admitted":True})
        device=Device()
        class Replay:
            def __init__(self,*args,**kwargs):
                self.out_dir=Path(args[1]);self.out_dir.mkdir()
                self.events=[{"state":"notification_accepted","payloadHex":subject.phase_packets(0)[1].hex().upper()},
                    command(),{"state":"advertising_state","hiddenAfterSubscribe":True,"hideAfterSubscribeConfigured":True,
                               "displaySubscribed":True,"advertising":False},{"state":"session_transport","active":True}]
            def start(self):
                self.seed_before_start=json.loads((self.out_dir/"detector-state.json").read_text())
                calls.append("source_start")
            def release_after_idle(self,*args,**kwargs):return {"released":True}
            def finish(self,completed):
                calls.append("source_finish")
                if finish_error:raise subject.Incomplete("source cleanup uncertain")
                self.events += [{"state":"stopping","sessionTransportActive":True},{"state":"stopped"}]
                result={"events":self.events,"graceful_stop_confirmed":True,"lifecycle_completed":False,"returncode":0}
                (self.out_dir/"behavior_replay_result.json").write_text(json.dumps(result))
                return result
        normal={"git":"g","image":"i","boot":"dut","mode":"normal","slot":0,"persist":0,"enabled":False}
        runner=SimpleNamespace(directory=directory,camera=SimpleNamespace(),capture_finished=False,
            journal=SimpleNamespace(value={"baseline":{"device":{"proxy_ble":True},"obd":{"enabled":False},"slots":{"enabled":False}}}),
            args=SimpleNamespace(detector_model=str(fixture),android_observation="observer",android_observer_apk_sha256="a"*64,
                                 android_serial="synthetic",adb="adb",replay_executable="unused"),
            expected={"git":"g","image":"i"},plan={"identity":{"git":"g","image":"i"}},checks=[],replay=None,
            browser_open=lambda:None,save_display=lambda *a:None,
            http=SimpleNamespace(request=lambda _: {"activeSlot":0,"slots":[{"alertPersist":0}]}),
            mode=lambda _:normal,status=lambda:normal,pump=lambda:None,
            observe_replay_target=lambda:calls.append("target_admission"))
        with patch.object(subject.AndroidDevice,"select",return_value=device),patch.object(subject,"_prepare_awake"),\
             patch("behavior_capture.ReplaySession",Replay),\
             patch.object(subject,"_wait_source",**({"side_effect":subject.Incomplete("configuration remained unqualified")} if prestage_error else {"return_value":{"phase_index":0,"accepted_ns":10*NS}})),\
             patch.object(subject,"_hold"),patch.object(subject,"_scenario",return_value="s"),\
             patch.object(subject,"_wait_native",side_effect=subject.Incomplete("configuration remained unqualified")):
            with self.assertRaisesRegex(subject.Incomplete,"configuration remained unqualified"):
                subject.run_alert_matrix(runner)
        proof=json.loads((directory/"jbv1/alerts.json").read_text())
        return runner,proof,calls,device

    def test_failed_native_case_retains_failure_but_stops_original_source_before_target_read(self):
        with tempfile.TemporaryDirectory() as value:
            runner,proof,calls,device=self.exercise(Path(value))
            self.assertFalse(proof["collection_completed"])
            self.assertEqual(proof["reason"],"configuration remained unqualified")
            self.assertEqual(device.inputs,1)
            self.assertLess(calls.index("source_finish"),calls.index("target_admission"))
            self.assertIsNone(runner.replay)
            self.assertEqual(proof["checks"][0]["check"],subject.CHECKS[4])
            self.assertEqual(proof["checks"][0]["result"],"PASS")

    def test_uncertain_source_stop_retains_owner_and_never_enters_target_maintenance(self):
        with tempfile.TemporaryDirectory() as value:
            runner,proof,calls,device=self.exercise(Path(value),finish_error=True)
            self.assertFalse(proof["collection_completed"])
            self.assertIsNotNone(runner.replay)
            self.assertNotIn("target_admission",calls)
            self.assertEqual(calls.count("source_finish"),1)
            self.assertEqual(device.inputs,1)
            self.assertEqual(proof["checks"][0]["result"],"INCOMPLETE")

    def test_pre_stage_failure_keeps_independent_first_callback_equipment_return(self):
        with tempfile.TemporaryDirectory() as value:
            runner,proof,calls,device=self.exercise(Path(value),prestage_error=True)
            self.assertFalse(proof["collection_completed"])
            self.assertEqual(proof["reason"],"configuration remained unqualified")
            self.assertNotIn("upstream_anchor_index",proof)
            self.assertEqual(proof["cleanup_model_anchor"]["index"],1)
            self.assertTrue(proof["source_audit"]["all_model_fields_original"])
            self.assertEqual(proof["checks"][0]["result"],"PASS")
            self.assertNotIn("upstream_anchor_index",proof["final_error"])
            self.assertIsNone(runner.replay)
            self.assertEqual(device.inputs,0)
            self.assertLess(calls.index("source_finish"),calls.index("target_admission"))


class FinalAnalyzerTests(unittest.TestCase):
    resolved = ScenarioPresetTests.resolved
    def fixture(self,directory):
        import base64
        (directory/"jbv1/android").mkdir(parents=True)
        (directory/"jbv1/replay").mkdir()
        seed_path=directory/"jbv1/fixture-original.json";seed_path.write_text(json.dumps(MODEL))
        (directory/"jbv1/replay/detector-state.json").write_text(json.dumps(MODEL))
        doc=self.resolved();scenario=directory/"jbv1/replay/replay_scenario.json";scenario.write_text(json.dumps(doc))
        digest=hashlib.sha256(scenario.read_bytes()).hexdigest()
        warm=subject.phase_packets(0)[1]
        common={"globalTxSequence":1,"characteristic":"B2CE","payloadHex":warm.hex().upper(),"payloadSha256":hashlib.sha256(warm).hexdigest()}
        events=[{"state":"configured","scenarioSha256":digest,"totalSamples":2520,"scenarioOrigin":"external","blinkProfile":"steady"},
                {"state":"scenario_resolved","sha256":digest,"sampleCount":2520,"byteCount":scenario.stat().st_size,"origin":"external"},
                {"state":"session_transport","active":True},
                {**common,"state":"notification_requested","hostMonotonicNs":NS//10},
                {**common,"state":"notification_accepted","hostMonotonicNs":NS//10+1},command(when=NS//5)]
        anchor=len(events)-1
        hidden={"state":"advertising_state","advertising":False,"displaySubscribed":True,
                "hiddenAfterSubscribe":True,"hideAfterSubscribeConfigured":True}
        events.append(hidden)
        events+=bundle(0,when=NS,global_start=2)
        rows=[]
        def capture(snap,when):
            snap.host_start_ns=when;snap.host_end_ns=when+10
            row=record(snap,f"ui-{len(rows)+1:05d}");row["ui_xml_path"]=row["source_id"]+".xml"
            (directory/"jbv1/android"/row["ui_xml_path"]).write_text(snap.raw_xml)
            rows.append(row);return row
        def main_capture(when):
            snap=ui();snap.foreground_activity=P+"/.MainActivity"
            snap.raw_xml=f'<hierarchy><node package="{P}" resource-id="{P}:id/btConnect" class="android.widget.Button" text="Connect" content-desc="" clickable="true" visible-to-user="true" enabled="true" bounds="[1,1][20,20]"/></hierarchy>'
            snap.nodes=parse_ui(snap.raw_xml);return capture(snap,when)
        selector={key:value for key,value in vars(subject._selector("btConnect",text="Connect",clickable=True)).items() if value is not None}
        def connect(source,when,kind):
            desc={"package":P,"resource-id":P+":id/btConnect","text":"Connect","content-desc":"",
                  "class":"android.widget.Button","bounds":"[1,1][20,20]"}
            payload=base64.b64encode(json.dumps({"path":[desc],"target_steps":0,"selector":selector}).encode()).decode()
            receipt={"control_action":"click","action_id":"16","boot_id":"boot","observer_apk_sha256":"a"*64,
                     "accepted":True,"action_attempted":True,"response_admitted":True,"request_target_base64":payload}
            for prefix in ("anchor_","target_"):
                receipt.update({prefix+key.replace('-','_'):value for key,value in desc.items()})
            return {"kind":kind,"input_method":"semantic_click","control_receipt":receipt,"session_id":"case","boot_id":"boot",
                    "source_id":source["source_id"],"host_bounds_ns":[when,when+10],
                    "target":{"resource_id":P+":id/btConnect","text":"Connect","content_desc":"","bounds":[1,1,20,20]},
                    "raw_source":{"sha256":source["ui_xml_sha256"],"host_bounds_ns":source["host_bounds_ns"],"boot_id":"boot",
                                  "foreground_activity":source["foreground_activity"]}}
        actions=[connect(main_capture(5*NS//2),3*NS,"connect")]
        first_query=command(0x11,when=32*NS//10,seq=2);events.append(first_query)
        initial=capture(ui(),4*NS)
        wire1={"baseline_event_index":len(events)-1,"query":first_query,"readback_ns":first_query["hostMonotonicNs"]+1,"original_model":MODEL}
        stages=[{"name":"before_phone","phase_index":0,"window_ns":[11*NS//10,21*NS//10],"accepted_ns":NS+4,"app_source_id":None},
                {"name":"connected_clear","phase_index":0,"window_ns":[45*NS//10,55*NS//10],"accepted_ns":NS+4,"app_source_id":initial["source_id"]}]
        controls=[];phase_rows=[]
        for index in range(1,7):
            pending=(2+4*index)*NS
            controls.append({"control":"next_change","control_sequence":index,"from_phase":f"external_{index-1}",
                "expected_phase":f"external_{index}","request_before_ns":pending,"request_after_ns":pending+10,
                "after_event_index":len(events),"after_stimulus_sequence":index})
            events+=bundle(index,sequence=index+1,when=pending+NS//10,global_start=2+index*2)
            phase=subject.accepted_alert_phase(events,index);phase["control"]=controls[-1]
            if index in (1,3,5):
                band,freq,*_=subject.CASES[(index-1)//2]
                snap=ui(frequency=f"{freq/1000:.3f}" if freq else "LASER",band={"x":"X band","k":"K band","laser":"LASER"}[band],status="1",secondary="L")
            else:snap=ui()
            first=capture(snap,pending+NS)
            end=pending+25*NS//10
            stages.append({"name":subject.STAGES[index+1][0],"phase_index":index,"window_ns":[end-NS,end],
                           "accepted_ns":phase["accepted_ns"],"app_source_id":first["source_id"]})
            settled=capture(SimpleNamespace(**vars(snap)),pending+3*NS)
            closed=pending+31*NS//10
            initial_result=subject.grade_android_phase(rows,index,start_ns=phase["accepted_ns"],deadline_ns=pending+45*NS,observed_until_ns=closed)
            settled_result=subject.grade_android_phase(rows,index,start_ns=end,deadline_ns=pending+45*NS,observed_until_ns=closed)
            self.assertEqual(initial_result["witness"],first);self.assertEqual(settled_result["witness"],settled)
            phase_rows.append({"phase":phase,"native":initial_result,"settled_native":settled_result,
                "pending_ns":pending,"deadline_ns":pending+45*NS,"closed_ns":closed})
        action=connect(main_capture(30*NS),31*NS,"final_read_connect");actions.append(action)
        final_start=len(events);last_query=command(0x11,when=32*NS,seq=3);events.append(last_query)
        final_witness=capture(ui(),33*NS)
        wire2={"baseline_event_index":final_start,"query":last_query,"readback_ns":32*NS+1,"original_model":MODEL}
        events += [{"state":"stopping","sessionTransportActive":True},{"state":"session_transport","active":False},{"state":"stopped"}]
        replay={"lifecycle_completed":True,"graceful_stop_confirmed":True,"controlled_phases_completed":True,
                "completion_kind":"controlled_phases","errors":[],"returncode":0,"events":events,"control_requests":controls}
        replay_path=directory/"jbv1/replay/behavior_replay_result.json";replay_path.write_text(json.dumps(replay))
        proof={"identity":{"git":"g","image":"i"},"collection_completed":True,"replay_sha256":hashlib.sha256(replay_path.read_bytes()).hexdigest(),
            "scenario_sha256":digest,"fixture":{"model":MODEL,"source":{"selected_model_sha256":hashlib.sha256(seed_path.read_bytes()).hexdigest()}},
            "detector_before_phone":MODEL,"upstream_anchor_index":anchor,"upstream_anchor":events[anchor],"hidden_upstream":hidden,
            "android_observations":rows,"android_actions":actions,"stages":stages,"phases":phase_rows,
            "connections":[{"action":actions[0],"deadline_ns":63*NS,"after_event_index":12},
                           {"action":actions[1],"deadline_ns":91*NS,"after_event_index":final_start}],
            "original_wire":{**wire1,"witness":initial},"final_wire":{**wire2,"witness":final_witness}}
        copied=directory/"alert-input.json";copied.write_text(json.dumps(MODEL))
        canonical=directory/"alert-model.json";canonical.write_text(json.dumps(MODEL))
        copied_sha=hashlib.sha256(copied.read_bytes()).hexdigest()
        fixture_source={"sha256":copied_sha,"copied_input_path":copied.name,"copied_input_sha256":copied_sha,
            "selected_model_path":canonical.name,"selected_model_sha256":hashlib.sha256(canonical.read_bytes()).hexdigest()}
        proof["fixture"]["source"]=fixture_source
        def write_proof():
            (directory/"jbv1/alerts.json").write_text(json.dumps(proof))
            (directory/"observations.json").write_text(json.dumps({"identity":proof["identity"],"capture_completed":True,
                "jbv1_fixtures":{"jbv1-alerts":fixture_source}}))
        write_proof()
        class Frames:
            def __init__(self,*args):pass
            def native_observations(self,start,end,observer):
                assert observer is subject.observe_jbv1_primary
                stage=next(row for row in stages if row["window_ns"] == [start,end]);index=stage["phase_index"]
                color="red" if stage["name"] == "before_phone" else "green"
                extra={}
                if index in (1,3):
                    band,freq,*_=subject.CASES[(index-1)//2]
                    extra={"band":band,"frequency":f"{freq/1000:.3f}","direction":"FRONT","counter":"1","physical_muted":False}
                return [{"host_monotonic_ns":start+n*NS//3,"guards":{"counter":200,"status":200},
                    "activity":{key:0 for key in ("frequency_vertical","main_bars","card0","card1","arrows")},
                    "primary_frequency":None,"frequency_grid":[[1]],"ble_badge":{"state":"readable","color":color},**extra} for n in range(3)]
        return proof,write_proof,Frames,[wire1,wire2]

    def test_complete_analyzer_uses_raw_ui_final_source_and_explicit_laser_exclusion(self):
        with tempfile.TemporaryDirectory() as value:
            directory=Path(value);proof,_,frames,wire=self.fixture(directory)
            # The already-tested protocol reply helper is delegated here; this
            # fixture exercises the surrounding raw UI/clock/source joins.
            with patch.object(subject,"find_user_bytes_baseline",side_effect=wire):
                result=subject.analyze_alert_matrix(directory,frames_factory=frames)
            self.assertEqual([row["result"] for row in result],["PASS"]*4)
            self.assertFalse(result[2]["physical_laser_primary_qualified"])
            laser=next(row for row in result[2]["states"] if row["name"] == "laser_live")
            self.assertEqual(laser["result"],"NOT_QUALIFIED")
            self.assertEqual(proof["fixture"]["model"],MODEL)

    def test_final_analyzer_rejects_missing_phase_or_after_close_witness(self):
        for mode in ("missing","late"):
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as value:
                directory=Path(value);proof,write,frames,wire=self.fixture(directory)
                if mode == "missing":proof["phases"].pop()
                else:
                    row=proof["phases"][0]["native"]["witness"]
                    row["host_bounds_ns"]=[45*NS,45*NS+10]
                write()
                with patch.object(subject,"find_user_bytes_baseline",side_effect=wire),self.assertRaises(subject.Incomplete):
                    subject.analyze_alert_matrix(directory,frames_factory=frames)


if __name__ == "__main__":
    unittest.main()
