"""Detector programming proof failures use only synthetic app and ESP data."""
import base64
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import jbv1_programming_contract as subject
from test_jbv1_controls import command, packet

MODEL = {"schemaVersion": 1, "v1Version": "4.1038", "mode": 56,
         "mainVolume": 4, "mutedVolume": 0, "savedMainVolume": 7, "savedMutedVolume": 2,
         "userBytes": [127, 255, 255, 255, 255, 255],
         "sweepDefinitions": [{"index": 0, "lowerMHz": 24050, "upperMHz": 24150},
                              {"index": 1, "lowerMHz": 34100, "upperMHz": 34200}]}
TARGET = {"package": subject.PACKAGE, "resource_id": subject.PACKAGE+":id/tvX", "visible": True}


def observation(source, when, enabled=None, *, screen="v1"):
    fields = {"screen": screen, "connected": True, "device_generation": "GN2", "app_info": "fixture app"}
    if enabled is not None:
        fields["x_enabled"] = enabled
    return {"session_id": "fixture-session", "boot_id": "fixture-boot", "package": subject.PACKAGE,
            "foreground_activity": subject.PACKAGE+"/.V1Screen", "source_id": source,
            "host_bounds_ns": [when, when+10], "ui_xml_sha256": "a"*64, "field_errors": {},
            "observation_backend": "observer", "observer_apk_sha256": "b"*64, "fields": fields}


def queued_reply(values, when, sequence):
    wire = packet(0x12, values)
    raw = bytes.fromhex(wire)
    value = 2_166_136_261
    for byte in raw:
        value = ((value ^ byte)*16_777_619) & 0xFFFFFFFF
    return {"state": "notification_requested", "characteristic": "B2CE", "hostMonotonicNs": when,
            "globalTxSequence": sequence, "payloadHex": wire, "payloadSha256": hashlib.sha256(raw).hexdigest(),
            "payloadFnv1a32": f"{value:08X}"}


def accepted_reply(requested, when):
    return {**requested, "state": "notification_accepted", "hostMonotonicNs": when,
            "attemptedHostMonotonicNs": when-1}


def action(source, enabled):
    target = {"package": subject.PACKAGE, "resource-id": subject.PACKAGE+":id/tvX", "text": "X",
              "content-desc": "", "class": "android.widget.TextView", "bounds": "[10,20][110,80]"}
    payload = {"path": [target], "selector": TARGET, "target_steps": 0, "checkable_target": False}
    receipt = {"control_action": "click", "action_id": "16", "accepted": True,
               "action_attempted": True, "response_admitted": True, "boot_id": source["boot_id"],
               "observer_apk_sha256": source["observer_apk_sha256"],
               "request_target_base64": base64.b64encode(json.dumps(payload).encode()).decode()}
    for prefix in ("target_", "anchor_"):
        receipt.update({prefix+key.replace("-", "_"): value for key, value in target.items()})
    return {"session_id": source["session_id"], "boot_id": source["boot_id"], "kind": "program_band",
            "value": enabled, "host_bounds_ns": [200, 210], "source_id": source["source_id"],
            "input_method": "semantic_click", "control_receipt": receipt,
            "target": {"resource_id": target["resource-id"], "text": "X", "content_desc": "", "bounds": [10,20,110,80]},
            "raw_source": {"sha256": source["ui_xml_sha256"], "host_bounds_ns": source["host_bounds_ns"],
                           "boot_id": source["boot_id"], "foreground_activity": source["foreground_activity"]}}


def case(before_model=MODEL, enabled=False):
    target = subject.user_bytes_target(before_model, owned_bit=(0,0), enabled=enabled)
    expected = {**deepcopy(before_model), "userBytes": target}
    baseline = queued_reply(before_model["userBytes"], 120, 1)
    reply = queued_reply(target, 245, 2)
    events = [{"state":"session_transport", "active":True}, command(0x11, (), before_model, 100, 1),
              baseline, accepted_reply(baseline, 130), command(0x13, target, expected, 205, 2),
              command(0x11, (), expected, 240, 3), reply, accepted_reply(reply, 250)]
    before = observation("original", 160, not enabled)
    source = observation("popup", 180, screen="quick_change")
    after = [before, source, observation("readback", 280, enabled)]
    return events, before, action(source, enabled), after, expected


class ProgrammingContractTests(unittest.TestCase):
    def grade(self, data=None, *, model=MODEL, **kwargs):
        events, before, control, after, expected = case(model) if data is None else data
        parameters = {"original_model": model, "expected_user_bytes": expected["userBytes"], "owned_bit": (0,0),
                      "baseline_event_index": 1, "deadline_ns": 400, "save_target": TARGET,
                      "save_route": "immediate_toggle"}
        parameters.update(kwargs)
        return subject.grade_user_bytes_programming(events, before, control, after, **parameters)

    def test_literal_full_bytes_off_and_restore_use_the_same_contract(self):
        data = case()
        self.assertEqual(data[0][1]["commandHex"], "AADAE611017CAB")
        self.assertEqual(data[0][4]["commandHex"], "AADAE613077EFFFFFFFFFFFDAB")
        self.assertEqual(data[0][-1]["payloadHex"], "AAD6EA12077EFFFFFFFFFFFCAB")
        report = self.grade(data)
        self.assertEqual(report["result"], "PASS")
        self.assertFalse(report["physical_qualification"])
        self.assertFalse(report["notification_acceptance_is_app_ack"])
        self.assertFalse(report["app_reopen_qualified"])
        restored = case(data[-1], True)
        self.assertEqual(self.grade(restored, model=data[-1])["result"], "PASS")
        self.assertEqual(restored[-1], MODEL)

    def test_all_four_documented_band_bits_preserve_every_other_byte(self):
        for owned_bit in subject.BAND_FIELDS:
            for enabled in (False, True):
                with self.subTest(bit=owned_bit, enabled=enabled):
                    target = subject.user_bytes_target(MODEL, owned_bit=owned_bit, enabled=enabled)
                    self.assertEqual(target[1:], MODEL["userBytes"][1:])
                    self.assertEqual(bool(target[0] & (1 << owned_bit[1])), enabled)
        for model in ({**MODEL, "v1Version":"4.1039"}, {**MODEL,"userBytes":[255]*5},
                      {**MODEL,"userBytes":[255]*4+[0,255]}, {**MODEL,"mainVolume":True}):
            with self.assertRaises(ValueError):
                subject.user_bytes_target(model, owned_bit=(0,0), enabled=False)
        for bit in ((1,0), (0,7), (True,0)):
            with self.assertRaises(ValueError):
                subject.user_bytes_target(MODEL, owned_bit=bit, enabled=False)
        with self.assertRaises(ValueError):
            self.grade(expected_user_bytes=MODEL["userBytes"])
        with self.assertRaises(ValueError):
            self.grade(expected_user_bytes=[126,254,255,255,255,255])

    def test_prewrite_authorization_helper_requires_actual_fresh_baseline(self):
        events = case()[0][:4]
        result = subject.find_user_bytes_baseline(events, MODEL, before_ns=160)
        self.assertEqual(result["baseline_event_index"], 1)
        self.assertEqual(result["readback_ns"], 130)
        for removed in (1,2,3):
            source = deepcopy(events); source.pop(removed)
            with self.assertRaises(subject.Incomplete):
                subject.find_user_bytes_baseline(source, MODEL, before_ns=160)
        for patch in ({"transportGeneration": 2}, {"modelState": {**MODEL,"savedMutedVolume":1}}):
            source = deepcopy(events); source.append(command(1, (), MODEL, 140, 2)); source[-1].update(patch)
            with self.assertRaises(subject.Incomplete):
                subject.find_user_bytes_baseline(source, MODEL, before_ns=160)
        events.append({"state":"session_transport","active":False})
        with self.assertRaises(subject.Incomplete):
            subject.find_user_bytes_baseline(events, MODEL, before_ns=160)

    def test_missing_request_write_or_returned_acceptance_never_passes(self):
        for index in range(1,8):
            with self.subTest(index=index):
                data=case(); data[0].pop(index)
                self.assertNotEqual(self.grade(data)["result"],"PASS")
        data=case();data[0][-1]["state"]="notification_requested"
        self.assertNotEqual(self.grade(data)["result"],"PASS")

    def test_duplicate_rejected_wrong_header_and_malformed_writes_fail(self):
        patches = ({"accepted":False}, {"payloadHex":"7EFFFFFFFF"}, {"commandHex":"AADAE613077EFFFFFFFFFF00AB"},
                   {"commandHex":packet(0x13,[125,255,255,255,255,255],command=True)})
        for patch in patches:
            with self.subTest(patch=patch):
                data=case();data[0][4].update(patch)
                self.assertEqual(self.grade(data)["result"],"FAIL")
        data=case(); extra=deepcopy(data[0][4]);extra.update(commandSequence=3,hostMonotonicNs=220)
        data[0].insert(5,extra);data[0][6]["commandSequence"]=4
        self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_good_first_reply_cannot_hide_later_bad_missing_or_wrong_reply(self):
        for patch in ({"payloadHex":"AAD6EA12ZZ"}, {"characteristic":"B4E0"},
                      {"payloadHex":packet(0x12,MODEL["userBytes"])}, {"payloadHex":"AAD6EA12077EFFFFFFFFFF00AB"}):
            with self.subTest(patch=patch):
                data=case();row=deepcopy(data[0][-1]);row.update(hostMonotonicNs=270,globalTxSequence=3,**patch)
                data[0].append(row)
                self.assertEqual(self.grade(data)["result"],"FAIL")
        for patch in ({"globalTxSequence":True}, {"payloadSha256":"c"*64}, {"stimulusSequence":1},
                      {"attemptedHostMonotonicNs":200}, {"hostMonotonicNs":None}):
            data=case();data[0][-1].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case();data[0].append(queued_reply(data[-1]["userBytes"],270,3))
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_baseline_readback_is_fresh_and_all_prewrite_replies_are_validated(self):
        data=case();data[0][2]["hostMonotonicNs"]=171
        data[0][3].update(hostMonotonicNs=175,attemptedHostMonotonicNs=174)
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case(); bad=accepted_reply(queued_reply(data[-1]["userBytes"],175,9),190)
        data[0].insert(4,bad)
        self.assertEqual(self.grade(data)["result"],"FAIL")
        data=case();data[0][-2]["globalTxSequence"]=1;data[0][-1]["globalTxSequence"]=1
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_identical_fixed_poll_cohort_does_not_invent_per_next_query_delivery_deadline(self):
        data=case();data[0].insert(6,command(0x11,(),data[-1],242,4))
        self.assertEqual(self.grade(data)["result"],"PASS")
        data[0][6]["accepted"]=False
        self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_nonowned_state_changed_then_restored_still_fails(self):
        for key,value in (("mode",119),("savedMainVolume",4),("mutedVolume",9),
                          ("sweepDefinitions",[]),("schemaVersion",True)):
            with self.subTest(key=key):
                data=case();data[0].insert(5,command(1,(),{**data[-1],key:value},220,3))
                data[0][6]["commandSequence"]=4
                self.assertEqual(self.grade(data)["result"],"FAIL")
        for command_id in (0x14,0x15,0x18,0x34,0x35,0x39):
            data=case();data[0].insert(5,command(command_id,(),data[-1],220,3));data[0][6]["commandSequence"]=4
            self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_input_must_be_real_native_dispatch_bound_to_actual_source_and_selector(self):
        for patch in ({"input_method":"adb_gesture"},{"value":True},{"source_id":"absent"},
                      {"boot_id":"other"},{"outcome":"error"}):
            data=case();data[2].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        for patch in ({"accepted":False},{"accepted":"true"},{"action_attempted":False},
                      {"observer_apk_sha256":"c"*64},{"request_target_base64":"bad"},
                      {"target_resource_id":"other"},{"anchor_package":"foreign.app"}):
            data=case();data[2]["control_receipt"].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case();data[2]["raw_source"]["sha256"]="c"*64
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_staged_save_requires_actual_target_checked_projection(self):
        data=case()
        self.assertEqual(self.grade(data,save_route="staged_save")["result"],"INCOMPLETE")
        data[3][1]["fields"]["x_enabled"]=False
        self.assertEqual(self.grade(data,save_route="staged_save")["result"],"PASS")
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_app_cold_read_stream_stop_start_is_not_a_persistent_programming_change(self):
        # The app's actual connection query sequence includes 11 followed by
        # 42; the subsequent cold read does the same without changing the
        # detector's persistent settings or retiring its upstream transport.
        data=case()
        data[0].insert(4,command(0x42,(),MODEL,140,2))
        data[0][5]["commandSequence"]=3
        data[0][6]["commandSequence"]=4
        data[0].append(command(0x42,(),data[-1],260,5))
        data[0].append(command(0x41,(),data[-1],270,6))
        self.assertEqual(self.grade(data)["result"],"PASS")
        baseline = subject.find_user_bytes_baseline(data[0][:5],MODEL,before_ns=160)
        self.assertEqual(baseline["baseline_event_index"],1)
        for patch in ({"accepted":False}, {"payloadHex":"00"}):
            source=deepcopy(data);source[0][-1].update(patch)
            self.assertEqual(self.grade(source)["result"],"FAIL")
        source=deepcopy(data[0][:5]);source[-1]["accepted"]=False
        with self.assertRaises(subject.Incomplete):
            subject.find_user_bytes_baseline(source,MODEL,before_ns=160)

    def test_fresh_app_after_reply_is_required_not_optimistic_cached_or_other_session(self):
        for patch in ({"host_bounds_ns":[230,240]}, {"boot_id":"other"},
                      {"observer_apk_sha256":"c"*64}, {"observation_backend":"uiautomator"},
                      {"fields":{"screen":"v1","connected":True}},
                      {"field_errors":{"x_enabled":"unknown"}}):
            data=case();data[3][-1].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case();data[3][-1]["fields"]["x_enabled"]=True
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        self.assertEqual(self.grade(data,observed_until_ns=400)["result"],"FAIL")
        data=case();data[3].append(observation("laterwrong",310,True))
        self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_epoch_order_original_deadline_and_exclusive_prefix_are_strict(self):
        for patch in ({"transportGeneration":2},{"commandSequence":4},{"hostMonotonicNs":None},
                      {"hostMonotonicNs":204}):
            data=case();data[0][5].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        for patch in ({}, {"hostMonotonicNs":290}, {"observerHostMonotonicNs":999}):
            data=case();data[0].append({"state":"session_transport","active":False,**patch})
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case();data[0][-1]["hostMonotonicNs"]=401
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=case(); self.assertEqual(self.grade(data,event_end_index=7)["result"],"INCOMPLETE")
        data=case(); end=len(data[0]); data[0].append(command(1,(),data[-1],500,4))
        self.assertEqual(self.grade(data,event_end_index=end,observed_until_ns=300)["result"],"PASS")
        data[0][-1]["hostMonotonicNs"]=290
        self.assertEqual(self.grade(data,event_end_index=end,observed_until_ns=300)["result"],"INCOMPLETE")


if __name__ == "__main__":
    unittest.main()
