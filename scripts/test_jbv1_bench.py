"""Negative controls for real-app/action/detector evidence joins.

These do not open Android or a radio. They prevent a successful tap, stale UI,
modeled intent, or incorrect returned packet from qualifying an app round trip.
"""
from copy import deepcopy
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import jbv1 as subject

NS = 1_000_000_000


def snapshot(start=NS, end=None, *, boot="boot-one", xml="<hierarchy/>"):
    return SimpleNamespace(host_start_ns=start, host_end_ns=end or start + 10_000_000,
        boot_id=boot, foreground_activity="example.jbv1/.V1Screen",
        device_uptime_before_s=start / NS, device_uptime_after_s=(end or start + 10_000_000) / NS,
        raw_xml=xml)


def observation(source, when, **fields):
    return subject.observation_record(snapshot(when), session_id="run-one", source_id=source, fields=fields)


def action(kind="mute", value=True):
    return {"session_id": "run-one", "boot_id": "boot-one", "kind": kind, "value": value,
            "host_bounds_ns": [2*NS, 2*NS+10_000_000]}


def returned_display(when, muted):
    # Canonical ESP ID31 payload, independent of the observed app projection.
    packet = bytearray.fromhex("AA D8 EA 31 09 06 06 10 08 08 0C 04 40")
    packet[10] |= int(muted)
    packet.extend((sum(packet) % 256, 0xAB))
    return {"state": "notification_accepted", "characteristic": "B2CE",
            "hostMonotonicNs": when, "payloadHex": packet.hex().upper()}


class MuteRoundTripTests(unittest.TestCase):
    def evidence(self, muted=True):
        before = observation("before", NS, muted=not muted)
        request = action(value=muted)
        events = [{"state": "dut_mute_command", "hostMonotonicNs": 2*NS+5_000_000, "muted": muted},
                  returned_display(2*NS+20_000_000, muted)]
        after = [observation("after", 2*NS+30_000_000, muted=muted)]
        return before, request, events, after

    def grade(self, evidence, muted=True):
        return subject.grade_mute_round_trip(*evidence, muted=muted,
            deadline_ns=3*NS, observed_until_ns=3*NS)

    def test_actual_command_returned_packet_and_fresh_app_readback_are_all_required(self):
        for muted in (True, False):
            with self.subTest(muted=muted):
                report = self.grade(self.evidence(muted), muted)
                self.assertEqual(report["result"], "PASS")
                self.assertEqual(report["received_commands"][0]["muted"], muted)
                self.assertEqual(report["returned_display_feedback"][0]["muted"], muted)
                self.assertEqual(report["app_readback"]["witness"]["source_id"], "after")
                self.assertTrue(report["no_physical_ble_receipt_claim"])

    def test_tap_and_local_ui_success_without_detector_callback_cannot_pass(self):
        evidence = list(self.evidence())
        evidence[2] = evidence[2][1:]
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_authored_checkpoint_is_not_a_received_command(self):
        evidence = list(self.evidence())
        evidence[2][0]["state"] = "detector_mute"
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_contradictory_actual_command_fails(self):
        evidence = list(self.evidence())
        evidence[2][0]["muted"] = False
        self.assertEqual(self.grade(evidence)["result"], "FAIL")

    def test_stale_command_or_feedback_never_proves_current_action(self):
        for index in (0, 1):
            with self.subTest(index=index):
                evidence = list(self.evidence())
                evidence[2][index]["hostMonotonicNs"] = NS
                self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_wrong_feedback_and_corrupt_packet_cannot_prove_mute(self):
        evidence = list(self.evidence())
        evidence[2][1] = returned_display(2*NS+20_000_000, False)
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")
        evidence = list(self.evidence())
        raw = bytearray.fromhex(evidence[2][1]["payloadHex"])
        raw[-2] ^= 1
        evidence[2][1]["payloadHex"] = raw.hex()
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_old_or_wrong_session_ui_cannot_confirm_returned_feedback(self):
        for field, value in (("session_id", "old-run"), ("boot_id", "old-boot"), ("package", "another.app"),
                             ("host_bounds_ns", [NS, NS+10_000_000])):
            with self.subTest(field=field):
                evidence = list(self.evidence())
                evidence[3][0][field] = value
                self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_disconnected_transport_retires_the_command_round_trip(self):
        evidence = list(self.evidence())
        evidence[2].append({"state": "session_transport", "active": False,
                            "hostMonotonicNs": 2*NS+25_000_000})
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_wrong_complete_ui_fails_but_missing_field_is_incomplete(self):
        evidence = list(self.evidence())
        evidence[3][0]["fields"]["muted"] = False
        self.assertEqual(self.grade(evidence)["result"], "FAIL")
        evidence[3][0]["fields"] = {}
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_noop_starting_muted_is_not_an_observed_mute_transition(self):
        evidence = list(self.evidence())
        evidence[0]["fields"]["muted"] = True
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")


class SettingReadbackTests(unittest.TestCase):
    def grade(self, before, after, request=None):
        return subject.grade_setting_readback(before, request or action("setting", 7), after,
            {"main_volume": 7, "mute_volume": 0}, deadline_ns=3*NS, observed_until_ns=3*NS)

    def test_ignored_write_cannot_pass_from_successful_action(self):
        before = observation("before", NS, main_volume=4, mute_volume=0)
        ignored = observation("ignored", 2*NS+30_000_000, main_volume=4, mute_volume=0)
        self.assertEqual(self.grade(before, [ignored])["result"], "FAIL")
        correct = observation("correct", 2*NS+50_000_000, main_volume=7, mute_volume=0)
        self.assertEqual(self.grade(before, [ignored, correct])["result"], "PASS")

    def test_partial_or_unchanged_baseline_cannot_qualify_settings(self):
        after = [observation("after", 2*NS+30_000_000, main_volume=7, mute_volume=0)]
        for fields in ({"main_volume": 4}, {"main_volume": 7, "mute_volume": 0}):
            self.assertEqual(self.grade(observation("before", NS, **fields), after)["result"], "INCOMPLETE")

    def test_wrong_unedited_field_fails_complete_readback(self):
        before = observation("before", NS, main_volume=4, mute_volume=0)
        after = [observation("after", 2*NS+30_000_000, main_volume=7, mute_volume=9)]
        self.assertEqual(self.grade(before, after)["result"], "FAIL")

    def test_reused_source_and_wrong_type_cannot_pass(self):
        before = observation("before", NS, main_volume=4, mute_volume=0)
        after = observation("after", 2*NS+30_000_000, main_volume=7, mute_volume=0)
        duplicate = deepcopy(after)
        duplicate["host_bounds_ns"] = [2*NS+50_000_000, 2*NS+60_000_000]
        self.assertEqual(self.grade(before, [after, duplicate])["result"], "INCOMPLETE")
        after["fields"]["main_volume"] = "7"
        self.assertEqual(self.grade(before, [after])["result"], "FAIL")

    def test_capture_straddling_deadline_cannot_claim_response_before_deadline(self):
        before = observation("before", NS, main_volume=4, mute_volume=0)
        after = observation("after", 3*NS-1, main_volume=7, mute_volume=0)
        self.assertEqual(self.grade(before, [after])["result"], "INCOMPLETE")


class DriverTests(unittest.TestCase):
    def test_mode_restore_rechecks_only_a_proven_pre_input_hierarchy_refusal(self):
        from android import ActionResult, AndroidControlError
        selector = subject._selector("tvStatus", text="1", clickable=True)
        for variant in ("recover", "ambiguous", "attempted", "partial", "different_mode", "reboot", "repeat"):
            with self.subTest(variant=variant), tempfile.TemporaryDirectory() as tmp:
                calls = []
                fields = dict(mode="A", connected=True, counter="1", band="ka", frequency="34.700")
                def control(selector, *, snapshot_ready=None):
                    calls.append(selector)
                    ui = snapshot(len(calls)*NS)
                    ui.foreground_activity = subject.PACKAGE + "/.V1Screen"
                    ui.observer_apk_sha256 = "a"*64
                    ui.fields = fields.copy()
                    if snapshot_ready:
                        if variant == "different_mode":
                            ui.fields["mode"] = "l"
                        if variant == "reboot":
                            ui.boot_id = "other"
                        snapshot_ready(ui)
                    start = ui.host_end_ns + 1
                    if len(calls) == 1 or variant == "repeat":
                        receipt = dict(response_admitted=True, control_action="long_click",
                            control_error="hierarchy_changed", accepted="unknown", action_attempted="false",
                            before_ns="0", action_start_ns="0", action_end_ns="0", request="r",
                            observer_apk_sha256=ui.observer_apk_sha256)
                        if variant == "attempted":
                            receipt["action_attempted"] = "true"
                        if variant == "partial":
                            receipt.pop("action_start_ns")
                        code = "uncertain_dispatch" if variant == "ambiguous" else "controller_rejected_or_uncertain"
                        raise AndroidControlError(code, receipt, host_start_ns=start, host_end_ns=start+1,
                                                  snapshot=ui, raw_control_response="refused")
                    return ActionResult(start, start+1, ui, None, input_method="semantic_long_click",
                        control_receipt=dict(response_admitted=True, action_attempted=True, accepted=True),
                        raw_control_response="accepted")
                driver = subject.Jbv1Driver(SimpleNamespace(observation_backend="observer", semantic_long_click=control),
                    Path(tmp)/"android", session_id="run", package=subject.PACKAGE, read_fields=lambda ui:ui.fields)
                if variant == "recover":
                    action = driver.semantic_long_click("mode_restore", selector, value="l")
                    self.assertEqual(action["source_id"], "ui-00002")
                    self.assertEqual(len(driver.actions), 2)
                else:
                    with self.assertRaises((AndroidControlError, subject.Incomplete)):
                        driver.semantic_long_click("mode_restore", selector, value="l")
                self.assertEqual(len(calls), 1 if variant in ("ambiguous","attempted","partial") else 2)
                self.assertEqual(driver.actions[0]["outcome"], "error")
                self.assertEqual((driver.directory/"action-00001-response.txt").read_text(), "refused")

    def test_projection_error_retains_synced_raw_identity_without_admitting_or_consuming_a_ui_row(self):
        import hashlib
        import os
        raw = b'<hierarchy><node text="captured &amp; ambiguous"/></hierarchy>'
        ui = snapshot(NS, xml=raw)
        ui.observation_backend, ui.observer_apk_sha256 = "observer", "a"*64
        ui.observer_protocol, ui.observer_version = "1", subject.OBSERVER_VERSION
        ui.device_observation_start_ns, ui.device_observation_end_ns = 5*NS, 5*NS+1_000_000
        ui.observation_retries = ({"code":"root_unavailable", "host_start_ns":NS-2_000_000,
                                   "host_end_ns":NS-1_000_000},)
        error = RuntimeError("ambiguous captured projection")
        reads = []
        def read_fields(actual):
            reads.append(actual)
            if len(reads) == 1:
                raise error
            return {"screen":"synthetic"}
        class Device:
            captures, inputs = 0, 0
            def snapshot(self):
                self.captures += 1
                return ui
            def tap(self, *_args, **_kwargs):
                self.inputs += 1
                raise AssertionError("observation dispatched an input")
            semantic_click = tap
            semantic_long_click = tap
        with tempfile.TemporaryDirectory() as temporary:
            device = Device()
            driver = subject.Jbv1Driver(device, Path(temporary)/"app", session_id="run-one",
                package="example.jbv1", read_fields=read_fields)
            raw_path = driver.directory/"observation-error-00001.xml"
            metadata_path = driver.directory/"observation-error-00001.json"
            synced_raw = []
            fsync = os.fsync
            def sync(fd):
                fsync(fd)
                if raw_path.exists() and os.fstat(fd).st_ino == raw_path.stat().st_ino:
                    synced_raw.append(raw_path.read_bytes())
            with patch.object(subject.os, "fsync", side_effect=sync):
                with self.assertRaises(RuntimeError) as caught:
                    driver.observe("projection_failure")
            self.assertIs(caught.exception, error)
            self.assertEqual(synced_raw, [raw])
            self.assertEqual(raw_path.read_bytes(), raw)
            self.assertEqual(raw_path.stat().st_mode & 0o777, 0o600)
            saved = subject._load(metadata_path)
            digest = hashlib.sha256(raw).hexdigest()
            expected = {"session_id":"run-one", "source_id":"observation-error-00001",
                "boot_id":"boot-one", "foreground_activity":"example.jbv1/.V1Screen", "package":"example.jbv1",
                "host_bounds_ns":[NS, NS+10_000_000], "device_uptime_bounds_s":[1.0, 1.01],
                "device_observation_bounds_ns":[5*NS, 5*NS+1_000_000], "observation_backend":"observer",
                "observer_apk_sha256":"a"*64, "observer_protocol":"1", "observer_version":subject.OBSERVER_VERSION,
                "observation_retries":list(ui.observation_retries), "label":"projection_failure",
                "error":"RuntimeError", "reason":str(error), "phase":"field_projection",
                "ui_xml_sha256":digest, "fields":{}, "field_errors":{},
                "raw_xml":{"path":raw_path.name, "sha256":digest}}
            for key, value in expected.items():
                self.assertEqual(saved[key], value, key)
            self.assertIs(saved["ui_admitted"], False)
            self.assertEqual(driver.observation_errors, [saved])
            self.assertEqual(driver.observations, [])
            self.assertEqual(driver.actions, [])
            self.assertEqual(list(driver.directory.glob("ui-*")), [])
            self.assertEqual(list(driver.directory.glob("action-*")), [])
            self.assertEqual(device.captures, 1)
            self.assertEqual(device.inputs, 0)
            self.assertEqual(len(reads), 1)
            self.assertIs(reads[0], ui)
            admitted = driver.observe("next_independent_read")
            self.assertEqual(admitted["source_id"], "ui-00001")
            self.assertEqual(driver.observations, [admitted])
            self.assertEqual(driver.observation_errors, [saved])
            self.assertEqual(raw_path.read_bytes(), raw)
            self.assertEqual(subject._load(metadata_path), saved)
            self.assertEqual((device.captures, device.inputs, len(reads)), (2, 0, 2))

    def test_real_adapter_calls_retain_original_ui_and_one_action_without_retry(self):
        before = snapshot(NS, xml='<hierarchy><node text="Unmuted"/></hierarchy>')
        retries = ({"code": "root_unavailable", "host_start_ns": NS-200_000_000,
                    "host_end_ns": NS-100_000_000},)
        before.observation_retries = retries
        node = SimpleNamespace(resource_id="example.jbv1:id/mute", text="Mute", content_desc="", bounds=(0,0,40,40))
        result = SimpleNamespace(snapshot=before, node=node, host_start_ns=2*NS, host_end_ns=2*NS+10_000_000,
                                 observation_retries=retries)

        class Device:
            taps = 0
            def tap(self, selector):
                self.taps += 1
                return result
            def snapshot(self):
                return snapshot(2*NS+30_000_000, xml='<hierarchy><node text="Muted"/></hierarchy>')

        with tempfile.TemporaryDirectory() as temporary:
            device = Device()
            driver = subject.Jbv1Driver(device, Path(temporary)/"app", session_id="run-one",
                package="example.jbv1", read_fields=lambda ui: {"muted": 'text="Muted"' in ui.raw_xml})
            sent = driver.tap("mute", SimpleNamespace(package="example.jbv1"), value=True)
            readback = driver.observe("muted")
            self.assertEqual(device.taps, 1)
            self.assertEqual(sent["source_id"], "ui-00001")
            self.assertFalse(driver.observations[0]["fields"]["muted"])
            self.assertEqual(driver.observations[0]["observation_retries"], list(retries))
            self.assertEqual(sent["pre_input_observation_retries"], list(retries))
            self.assertNotIn("observation_retries", driver.observations[0]["fields"])
            self.assertTrue(readback["fields"]["muted"])
            self.assertEqual((driver.directory/"ui-00001.xml").read_text(), before.raw_xml)
            self.assertEqual(len(list(driver.directory.glob("action-*.json"))), 1)

    def test_unqualified_target_is_rejected_before_any_android_action(self):
        class Device:
            def tap(self, selector):
                raise AssertionError("an unqualified selector reached Android")
        with tempfile.TemporaryDirectory() as temporary:
            driver = subject.Jbv1Driver(Device(), Path(temporary)/"app", session_id="run-one",
                package="example.jbv1", read_fields=lambda ui: {})
            with self.assertRaises(subject.Incomplete):
                driver.tap("mute", object(), value=True)

    def test_reboot_retires_existing_session(self):
        class Device:
            captures = 0
            def snapshot(self):
                self.captures += 1
                return snapshot(self.captures*NS, boot="first" if self.captures == 1 else "second")
        with tempfile.TemporaryDirectory() as temporary:
            driver = subject.Jbv1Driver(Device(), Path(temporary)/"app", session_id="run-one",
                package="example.jbv1", read_fields=lambda ui: {})
            driver.observe("baseline")
            with self.assertRaises(subject.Incomplete):
                driver.observe("after_reboot")


class UpstreamSettingTests(unittest.TestCase):
    baseline = {"mainVolume": 4, "mutedVolume": 0, "savedMainVolume": 4, "savedMutedVolume": 0}
    expected = {"mainVolume": 7, "mutedVolume": 0, "savedMainVolume": 4, "savedMutedVolume": 0}

    def events(self):
        packet = bytearray.fromhex("AA D6 EA 3D 05 07 00 04 00")
        packet.extend((sum(packet) % 256, 0xAB))
        return [{"state": "detector_command", "commandID": 0x39, "accepted": True,
                 "commandSequence": 9, "transportGeneration": 1, "hostMonotonicNs": 2*NS+20_000_000,
                 "modelState": deepcopy(self.expected)},
                {"state": "detector_command", "commandID": 0x3C, "accepted": True,
                 "commandSequence": 10, "transportGeneration": 1, "hostMonotonicNs": 2*NS+30_000_000,
                 "modelState": deepcopy(self.expected)},
                {"state": "notification_accepted", "characteristic": "B2CE",
                 "hostMonotonicNs": 2*NS+40_000_000, "payloadHex": packet.hex().upper()}]

    def grade(self, events):
        return subject.grade_detector_volume(events, action("volume", 7), self.baseline, self.expected,
                                              deadline_ns=3*NS)

    def test_setting_requires_actual_write_model_request_and_independent_response(self):
        self.assertEqual(self.grade(self.events())["result"], "PASS")
        for index in range(3):
            with self.subTest(missing=index):
                events = self.events()
                events.pop(index)
                self.assertEqual(self.grade(events)["result"], "INCOMPLETE")

    def test_unintended_saved_volume_change_or_rejection_fails(self):
        events = self.events()
        events[0]["modelState"]["savedMainVolume"] = 7
        self.assertEqual(self.grade(events)["result"], "FAIL")
        events = self.events()
        events[0]["accepted"] = False
        self.assertEqual(self.grade(events)["result"], "FAIL")

    def test_wrong_independent_readback_fails_even_with_correct_model(self):
        events = self.events()
        packet = bytearray.fromhex(events[2]["payloadHex"])
        packet[5] = 4
        packet[-2] = sum(packet[:-2]) % 256
        events[2]["payloadHex"] = packet.hex().upper()
        self.assertEqual(self.grade(events)["result"], "FAIL")

    def test_stale_or_cross_session_read_request_cannot_qualify_write(self):
        for key, value in (("commandSequence", 8), ("transportGeneration", 2)):
            events = self.events()
            events[1][key] = value
            self.assertEqual(self.grade(events)["result"], "INCOMPLETE")


def phase_events(index, start=NS):
    active = index in (1, 3, 5)
    band, frequency = "ka", 34850 if index == 3 else 34700
    row = (bytes((0x11, frequency >> 8, frequency & 255, 0xAE, 0, 0x22, 0x80))
           if active else bytes(7))
    table = bytearray.fromhex("AA D8 EA 43 08") + row
    table.extend((sum(table) % 256, 0xAB))
    display = bytearray.fromhex("AA D8 EA 31 09")
    display += bytes.fromhex("06 06 10 08 08 0C 04 40") if active else bytes.fromhex("77 77 00 00 00 0C 04 40")
    display.extend((sum(display) % 256, 0xAB))
    expected = {"phase": f"external_{index}", "alerts": [{"band": band, "frequencyMHz": frequency,
        "direction": "FRONT"}] if active else []}
    notifications = [{"ordinal": ordinal, "bytesHex": packet.hex().upper()}
                     for ordinal, packet in enumerate((table, display))]
    return [{"state": "stimulus_requested", "stimulusSequence": index+1,
             "requestedHostMonotonicNs": start, "expected": expected, "notifications": notifications},
            *[{"state": "notification_accepted", "stimulusSequence": index+1, "emissionOrdinal": ordinal,
               "characteristic": "B2CE", "hostMonotonicNs": start+1_000_000+ordinal*1_000_000,
               "payloadHex": packet.hex().upper()} for ordinal, packet in enumerate((table, display))]]


class AcceptedPhaseTests(unittest.TestCase):
    def test_passive_phase_retains_wrong_warning_and_disconnect_without_claiming_a_clear(self):
        runner = SimpleNamespace(args=SimpleNamespace(evidence_only=True), pump=lambda: None,
                                 replay=None, wait=lambda seconds: None)
        first = observation("first", 2*NS, connected=True, has_alert=True, frequency="34.700")
        last = observation("last", 4*NS, connected=False, screen="main")
        for row in (first, last):
            row.update(package=subject.PACKAGE, foreground_activity=subject.PACKAGE+"/.V1Screen")
        last["foreground_activity"] = subject.PACKAGE+"/.MainActivity"
        def capture(rows):
            reads = iter(rows)
            driver = SimpleNamespace(session_id="run-one", boot_id="boot-one",
                                     observe=lambda label, deadline_ns: next(reads))
            return subject._observe_passive_phase(runner, driver, {"connected": True, "has_alert": False},
                                                  start_ns=NS, deadline_ns=5*NS, label="first_clear")
        result = capture([first, last])
        self.assertEqual(result["result"], "CAPTURED")
        self.assertEqual(result["witness"], first)
        self.assertEqual(result["settled_witness"], last)
        for bad in ({"source_id": "first"}, {"boot_id": "other"}, {"host_bounds_ns": [4*NS, 6*NS]}):
            with self.subTest(bad=bad), self.assertRaises(subject.Incomplete):
                capture([first, {**last, **bad}])
        with self.assertRaises(subject.Incomplete):
            capture([{**first, "host_bounds_ns": [1, 2]}, last])

    def test_all_controlled_phases_bind_actual_complete_table_and_display(self):
        for index in range(7):
            phase = subject.accepted_phase(phase_events(index), index)
            self.assertEqual(phase["phase_index"], index)
            self.assertEqual(len(phase["accepted_bundle"]), 2)
            self.assertEqual(phase["expected"] is not None, index in (1, 3, 5))

    def test_missing_or_duplicate_acceptance_cannot_supply_phase_anchor(self):
        events = phase_events(1)
        self.assertIsNone(subject.accepted_phase(events[:-1], 1))
        self.assertIsNone(subject.accepted_phase([*events, events[-1]], 1))

    def test_wrong_wire_frequency_is_rejected_even_if_expected_description_is_correct(self):
        events = phase_events(1)
        packet = bytearray.fromhex(events[1]["payloadHex"])
        packet[7] ^= 1
        packet[-2] = sum(packet[:-2]) % 256
        events[1]["payloadHex"] = packet.hex().upper()
        events[0]["notifications"][0]["bytesHex"] = packet.hex().upper()
        with self.assertRaises(subject.Incomplete):
            subject.accepted_phase(events, 1)

    def test_misreported_clear_does_not_hide_live_display_packet(self):
        events = phase_events(0)
        packet = bytearray.fromhex(events[2]["payloadHex"])
        packet[8] = 0x08
        packet[-2] = sum(packet[:-2]) % 256
        events[2]["payloadHex"] = packet.hex().upper()
        events[0]["notifications"][1]["bytesHex"] = packet.hex().upper()
        with self.assertRaises(subject.Incomplete):
            subject.accepted_phase(events, 0)


class TimingDeliveryTests(unittest.TestCase):
    def evidence(self, directory):
        import hashlib
        from behavior_capture import jbv1_timing_scenario
        source = jbv1_timing_scenario()["samples"]
        samples = [{"sourceIndex":index,"offsetSeconds":row["offsetSeconds"],
            "phase":f"external_{row['phaseIndex']}","muted":False,"scenarioArrowBlink":False,
            "alerts":[{"band":"Ka","frequencyMHz":round(row["frequencyGHz"]*1000),"strength":6,
                       "direction":"FRONT","priority":True,"junk":False,"bandMask":2,"directionMask":32}] if row["active"] else []}
                   for index,row in enumerate(source)]
        path = directory/"replay_scenario.json"
        subject.atomic_json(path,{"schemaVersion":2,"samples":samples})
        raw = path.read_bytes()
        digest = hashlib.sha256(raw).hexdigest()
        events = [{"state":"scenario_resolved","sha256":digest,"sampleCount":len(samples),"byteCount":len(raw)},
                  {"state":"configured","scenarioSha256":digest,"totalSamples":len(samples),"blinkProfile":"steady"},
                  {"state":"detector_command","transportGeneration":1,"hostMonotonicNs":NS//2},
                  {"state":"advertising_state","hiddenAfterSubscribe":True,"hideAfterSubscribeConfigured":True,
                   "displaySubscribed":True,"advertising":False}]
        indices = [*range(7),*range(1800,1819)]
        global_sequence = 0
        for sequence,index in enumerate(indices,1):
            sample = samples[index]
            phase = source[index]["phaseIndex"]
            when = round((1+sample["offsetSeconds"] if phase == 0 else 5+sample["offsetSeconds"]-600)*NS)
            bundle = phase_events(phase,when)
            if phase == 5:
                packet = bytearray.fromhex(bundle[1]["payloadHex"])
                packet[6:8] = (34800).to_bytes(2,"big")
                packet[-2] = sum(packet[:-2]) % 256
                bundle[1]["payloadHex"] = packet.hex().upper()
                bundle[0]["notifications"][0]["bytesHex"] = packet.hex().upper()
            if phase == 3:
                packet = bytearray.fromhex(bundle[1]["payloadHex"])
                packet[6:8] = (34750).to_bytes(2,"big")
                packet[-2] = sum(packet[:-2]) % 256
                bundle[1]["payloadHex"] = packet.hex().upper()
                bundle[0]["notifications"][0]["bytesHex"] = packet.hex().upper()
            bundle[0].update(stimulusSequence=sequence,sourceIndex=index,replayOffsetSeconds=sample["offsetSeconds"],
                             intendedHostMonotonicNs=when)
            bundle[0]["expected"].update(alerts=[{**row,"bars":row["strength"]} for row in sample["alerts"]],
                                         muted=False,displayOn=True,arrowBlink=False,bandBlink=False)
            for event in bundle[1:]:
                global_sequence += 1
                event.update(stimulusSequence=sequence,globalTxSequence=global_sequence,
                             payloadSha256=hashlib.sha256(bytes.fromhex(event["payloadHex"])).hexdigest())
            events.extend(bundle)
        result = {"lifecycle_completed":True,"completion_kind":"fixed_train","fixed_train_completed":True,
                  "control_requests":[{"from_phase":"external_0","expected_phase":"external_1",
                                       "request_before_ns":5*NS-1000,"request_after_ns":5*NS}],"events":events}
        return result,path

    def test_exact_fixed_train_joins_all_actual_requests_and_accepted_packets(self):
        with tempfile.TemporaryDirectory() as temporary:
            result,path = self.evidence(Path(temporary))
            report = subject.timing_delivery(result,path)
            self.assertEqual(report["result"],"PASS")
            self.assertEqual([pulse["actual_requested_hold_ns"] for pulse in report["pulses"]],[NS//2]*3)
            self.assertEqual(report["accepted_packets"],52)
            self.assertFalse(report["latency_limit_applied"])

    def test_native_initial_transport_epoch_zero_is_valid_with_unchanged_isolation_guards(self):
        # Peripheral.State.transportGeneration is UInt64 initialized to zero;
        # reset/unsubscribe advances it. Zero identifies the first live epoch.
        with tempfile.TemporaryDirectory() as temporary:
            result,path = self.evidence(Path(temporary))
            command = next(row for row in result["events"] if row.get("state") == "detector_command")
            command["transportGeneration"] = 0
            self.assertEqual(subject.timing_delivery(result,path)["result"],"PASS")
            for field in ("hiddenAfterSubscribe","hideAfterSubscribeConfigured","displaySubscribed","advertising"):
                bad = deepcopy(result)
                advertisement = next(row for row in bad["events"] if row.get("state") == "advertising_state")
                advertisement[field] = field == "advertising"
                with self.subTest(field=field),self.assertRaises(subject.Incomplete):
                    subject.timing_delivery(bad,path)

    def test_invalid_missing_and_mixed_transport_epochs_cannot_hide_behind_zero_equality(self):
        cases = ([-1],[False],[True],[0.0],["0"],[None],[[]],[0,1],[0,False],[0,0.0],[])
        with tempfile.TemporaryDirectory() as temporary:
            original,path = self.evidence(Path(temporary))
            template = next(row for row in original["events"] if row.get("state") == "detector_command")
            for values in cases:
                result = deepcopy(original)
                result["events"] = [row for row in result["events"] if row.get("state") != "detector_command"]
                result["events"] += [{**template,"transportGeneration":value} for value in values]
                with self.subTest(values=values),self.assertRaises(subject.Incomplete):
                    subject.timing_delivery(result,path)
            missing = deepcopy(original)
            next(row for row in missing["events"] if row.get("state") == "detector_command").pop("transportGeneration")
            with self.assertRaises(subject.Incomplete):
                subject.timing_delivery(missing,path)

    def test_missing_wrong_duplicate_skipped_and_cross_session_evidence_cannot_pass(self):
        with tempfile.TemporaryDirectory() as temporary:
            original,path = self.evidence(Path(temporary))
            for change in ("missing","duplicate","wrong_bytes","skipped","retired","extra_control","wrong_source"):
                with self.subTest(change=change):
                    result = deepcopy(original)
                    event = next(row for row in result["events"] if row.get("state") == "notification_accepted")
                    if change == "missing":
                        result["events"].remove(event)
                    elif change == "duplicate":
                        result["events"].append(deepcopy(event))
                    elif change == "wrong_bytes":
                        event["payloadHex"] = "AAD8EA430800000000000001B8AB"
                    elif change == "skipped":
                        result["events"].append({"state":"notification_skipped"})
                    elif change == "retired":
                        result["events"].append({"state":"session_transport","active":False,"hostMonotonicNs":6*NS})
                    elif change == "extra_control":
                        result["control_requests"].append(deepcopy(result["control_requests"][0]))
                    else:
                        next(row for row in result["events"] if row.get("sourceIndex") == 1801)["sourceIndex"] = 1803
                    with self.assertRaises(subject.Incomplete):
                        subject.timing_delivery(result,path)

    def test_reordered_actual_callbacks_and_late_polled_retirement_cannot_pass(self):
        with tempfile.TemporaryDirectory() as temporary:
            original,path = self.evidence(Path(temporary))
            reversed_result = deepcopy(original)
            tagged = [row for row in reversed_result["events"] if row.get("state") == "notification_accepted"]
            others = [row for row in reversed_result["events"] if row.get("state") != "notification_accepted"]
            tagged.reverse()
            for index,row in enumerate(tagged,1):
                row.update(hostMonotonicNs=20*NS+index*1_000_000,globalTxSequence=index)
            reversed_result["events"] = others+tagged
            with self.assertRaises(subject.Incomplete):
                subject.timing_delivery(reversed_result,path)
            retired = deepcopy(original)
            retired["events"].insert(12,{"state":"session_transport","active":False,"observerHostMonotonicNs":1000*NS})
            with self.assertRaises(subject.Incomplete):
                subject.timing_delivery(retired,path)

    def test_self_consistent_sparse_scenario_cannot_replace_the_full_selected_preset(self):
        import json
        import hashlib
        with tempfile.TemporaryDirectory() as temporary:
            result,path = self.evidence(Path(temporary))
            document = json.loads(path.read_text())
            selected = (0,1800,1802,1805,1807,1810,1812,1818)
            samples,events = [],result["events"][:4]
            global_sequence = 0
            for new_index,old_index in enumerate(selected):
                sample = deepcopy(document["samples"][old_index])
                sample["sourceIndex"] = new_index
                samples.append(sample)
                request = deepcopy(next(row for row in result["events"] if row.get("sourceIndex") == old_index))
                previous_seq = request["stimulusSequence"]
                request.update(sourceIndex=new_index,stimulusSequence=new_index+1)
                events.append(request)
                for row in result["events"]:
                    if row.get("state") == "notification_accepted" and row.get("stimulusSequence") == previous_seq:
                        global_sequence += 1
                        events.append({**row,"stimulusSequence":new_index+1,"globalTxSequence":global_sequence})
            subject.atomic_json(path,{"schemaVersion":2,"samples":samples})
            events[0].update(sha256=hashlib.sha256(path.read_bytes()).hexdigest(),sampleCount=len(samples),byteCount=path.stat().st_size)
            events[1].update(scenarioSha256=events[0]["sha256"],totalSamples=len(samples))
            result["events"] = events
            with self.assertRaises(subject.Incomplete):
                subject.timing_delivery(result,path)


class TimingTraceTests(unittest.TestCase):
    def trace(self, *, camera=False):
        period = 5_000_000 if camera else 50_000_000
        starts = [12*NS+500_000_000,13*NS,14*NS,14*NS+500_000_000,15*NS+500_000_000,16*NS]
        rows = []
        for index in range(int(8.5*NS/period)):
            when = 10*NS+index*period
            active = next((i for i in (0,2,4) if starts[i]+50_000_000 <= when < starts[i+1]+50_000_000),None)
            fields = {"connected":True,"has_alert":active is not None}
            if active is None:
                fields.update(primary_idle_observed=True,primary_idle_label="L")
            if active is not None:
                fields.update(frequency=f"{subject.TIMING_FREQUENCIES[active//2]/1000:.3f}",band="ka",counter="1",
                              direction="FRONT",physical_muted=False)
            rows.append({"seq":index+1,"device_bounds_ns":[when,when+(0 if camera else 10_000_000)],
                         "host_bounds_ns":[when-1_000_000,when+(0 if camera else 11_000_000)],"fields":fields})
        delivery = {"phases":[{"phase_index":index,"request":{"requestedHostMonotonicNs":when},
                               "accepted_ns":when+2_000_000} for index,when in enumerate([NS,*starts])]}
        return rows,delivery

    def test_all_identities_and_clear_edges_have_conservative_intervals_without_performance_deadlines(self):
        for camera in (False,True):
            rows,delivery = self.trace(camera=camera)
            report = subject.grade_timing_trace(rows,delivery,camera=camera)
            self.assertEqual(report["result"],"PASS")
            self.assertEqual(len(report["transitions"]),6)
            self.assertEqual(report["samples"],len(rows))
            self.assertFalse(report["not_observed_is_on_air_loss"])
            self.assertFalse(report["percentile_estimated"])
            self.assertTrue(all(edge["host_onset_bounds_ns"][0] <= edge["host_onset_bounds_ns"][1]
                                for edge in report["transitions"]))

    def test_unexpected_frequency_fails_but_unobserved_identity_is_incomplete(self):
        for replacement,wanted in (("34.751","FAIL"),(None,"INCOMPLETE")):
            rows,delivery = self.trace()
            for row in rows:
                if row["fields"].get("frequency") == "34.750":
                    row["fields"] = ({**row["fields"],"frequency":replacement} if replacement else {})
            self.assertEqual(subject.grade_timing_trace(rows,delivery)["result"],wanted)

    def test_complete_but_stale_trace_and_short_clear_tail_cannot_pass(self):
        rows,delivery = self.trace()
        stale = deepcopy(delivery)
        for phase in stale["phases"]:
            phase["request"]["requestedHostMonotonicNs"] += 20*NS
        self.assertEqual(subject.grade_timing_trace(rows,stale)["result"],"INCOMPLETE")
        short = [row for row in rows if row["device_bounds_ns"][0] < 16*NS+100_000_000]
        self.assertEqual(subject.grade_timing_trace(short,delivery)["result"],"INCOMPLETE")

    def test_android_clear_uses_only_explicit_primary_idle_flag_without_changing_table_state(self):
        rows,delivery = self.trace()
        for row in rows:
            if row['fields'].get('primary_idle_observed') is True:
                row['fields'].update(has_alert=True,table_frequencies=['34.700'])
        self.assertEqual(subject.grade_timing_trace(rows,delivery)['result'],'PASS')
        for row in rows:
            if row['fields'].get('primary_idle_observed') is True:
                row['fields'].pop('primary_idle_observed')
                row['fields']['has_alert'] = False
        self.assertEqual(subject.grade_timing_trace(rows,delivery)['result'],'INCOMPLETE')

    def test_single_camera_read_is_retained_but_cannot_establish_a_missing_pulse(self):
        rows,delivery = self.trace(camera=True)
        pulse = [row for row in rows if row["fields"].get("frequency") == "34.750"]
        for row in pulse[1:]:
            row["fields"] = {}
        report = subject.grade_timing_trace(rows,delivery,camera=True)
        self.assertEqual(report["result"],"INCOMPLETE")
        self.assertIn("34.750",report["raw_observed_sequence"])
        self.assertTrue(any(group["identity"] == "34.750" for group in report["unconfirmed_groups"]))

    def test_isolated_contradictory_camera_read_is_retained_as_uncertainty_not_silently_dropped(self):
        rows,delivery = self.trace(camera=True)
        row = next(row for row in rows if row["fields"].get("frequency") == "34.750")
        row["fields"]["frequency"] = "34.751"
        report = subject.grade_timing_trace(rows,delivery,camera=True)
        self.assertEqual(report["result"],"INCOMPLETE")
        self.assertTrue(any(group["identity"] == "34.751" for group in report["unconfirmed_groups"]))


class TimingStreamSourceTests(unittest.TestCase):
    def projected(self, fields, *, hidden_empty_priority=False):
        from android import parse_ui
        from xml.sax.saxutils import quoteattr
        ui = SemanticAppTests().ui(fields) if fields else SimpleNamespace(nodes=())
        queries = [{"resource_id":resource,"match_count":sum(node.resource_id == resource for node in ui.nodes)}
                   for resource in subject.TIMING_RESOURCE_IDS]
        xml = ('<hierarchy scope="resource_ids"><node observation-role="active_root" package="'+subject.PACKAGE
               +'" window-id="3" bounds="[0,0][80,80]"/>')
        for node in ui.nodes:
            attrs = {**node.attributes,"observation-role":"resource_match","query-resource-id":node.resource_id,"window-id":"3"}
            if hidden_empty_priority and node.resource_id.endswith('/tvPriorityFrequency') and node.text == '':
                attrs['visible-to-user'] = 'false'
            xml += '<node '+" ".join(key+"="+quoteattr(value) for key,value in attrs.items())+'/>'
        xml += '</hierarchy>'
        return SimpleNamespace(state="complete",root_package=subject.PACKAGE,window_id=3,nodes=parse_ui(xml),raw_xml=xml,
                               observation_scope="resource_ids",resource_queries=tuple(queries))

    def test_versioned_scope_covers_every_resource_consumed_by_shared_parser(self):
        resources = set()
        original = subject._selector
        def tracked(name,**kwargs):
            resources.add(subject.PACKAGE+":id/"+name)
            return original(name,**kwargs)
        from android import UiNode
        from types import MappingProxyType
        volume = SemanticAppTests().ui([('tvAlertV1','4'),('tvAlertV1Muted','0'),('ivSound',''),('ivClose','')])
        volume.nodes = tuple(UiNode(MappingProxyType({**node.attributes,'clickable':'true','enabled':'true'}),node.bounds,None)
                             if node.resource_id.rsplit('/',1)[-1] in ('ivSound','ivClose') else node for node in volume.nodes)
        cases = (SemanticAppTests().ui([('tvStatus','L')]),volume,
                 SemanticAppTests().ui([('tvStatus','1'),('tvPriorityFrequency','34.700'),('tvPriorityBand','Ka band')]))
        with patch.object(subject,"_selector",side_effect=tracked):
            for ui in cases:
                subject._read_v1_nodes(ui.nodes)
        # The versioned capture still queries tvMuted for retained table rows.
        self.assertEqual(resources, set(subject.TIMING_RESOURCE_IDS) - {subject.PACKAGE + ":id/tvMuted"})
        self.assertEqual(len(subject.TIMING_RESOURCE_IDS),13)

    def test_clear_requires_positive_primary_idle_metadata_and_every_query_receipt(self):
        fields = [('tvJBV1info',subject.SUPPORTED_VERSION+' fixture'),('tvV1C','GN2'),('tvStatus','L'),('tvPriorityFrequency','')]
        sample = self.projected(fields,hidden_empty_priority=True)
        result = subject.read_stream_fields(sample)
        self.assertIs(result['has_alert'],False)
        self.assertEqual(result['clear_semantics'],subject.TIMING_CLEAR_SEMANTICS)
        for resource in subject.TIMING_RESOURCE_IDS:
            missing = self.projected(fields,hidden_empty_priority=True)
            missing.resource_queries = tuple(query for query in missing.resource_queries if query['resource_id'] != resource)
            with self.subTest(resource=resource),self.assertRaises(subject.Incomplete):
                subject.read_stream_fields(missing)
        self.assertEqual(subject.read_stream_fields(self.projected([])),{})
        for missing in ('tvJBV1info','tvV1C','tvStatus'):
            result = subject.read_stream_fields(self.projected([row for row in fields if row[0] != missing],hidden_empty_priority=True))
            self.assertIsNot(result.get('primary_idle_observed'),True)
        alert = subject.read_stream_fields(self.projected([*fields,('tvFreq','24.125'),('tvMuted','LO')]))
        self.assertIs(alert['has_alert'],False)
        self.assertEqual(alert['table_frequencies'],['24.125'])

    def test_primary_idle_is_independent_of_retained_table_entries_and_preserves_history(self):
        fields = [('tvJBV1info',subject.SUPPORTED_VERSION+' fixture'),('tvV1C','GN2'),('tvStatus','L'),
                  ('tvPriorityFrequency',''),('tvFreq','34.700'),('tvFreq','34.750'),('tvMuted','')]
        result = subject.read_stream_fields(self.projected(fields,hidden_empty_priority=True))
        self.assertIs(result['primary_idle_observed'],True)
        self.assertEqual(result['primary_idle_label'],'L')
        self.assertIs(result['has_alert'],False)
        self.assertEqual(result['primary_state'],'idle')
        self.assertEqual(result['table_frequencies'],['34.700','34.750'])

    def test_primary_idle_needs_captured_unique_empty_priority_not_zero_or_cached_value(self):
        baseline = [('tvJBV1info',subject.SUPPORTED_VERSION+' fixture'),('tvV1C','GN2'),('tvStatus','L')]
        for priority in ([],[('tvPriorityFrequency',''),('tvPriorityFrequency','')],[('tvPriorityFrequency','34.700')]):
            sample = self.projected([*baseline,*priority],hidden_empty_priority=True)
            if priority and priority[0][1]:
                from android import UiNode
                from types import MappingProxyType
                sample.nodes = tuple(UiNode(MappingProxyType({**node.attributes,'visible-to-user':'false'}),node.bounds,None)
                                     if node.resource_id.endswith('/tvPriorityFrequency') else node for node in sample.nodes)
            with self.subTest(priority=priority):
                self.assertIsNot(subject.read_stream_fields(sample).get('primary_idle_observed'),True)
        sample = self.projected([*baseline,('tvPriorityFrequency','')],hidden_empty_priority=True)
        sample.resource_queries = tuple({**query,'match_count':0} if query['resource_id'].endswith('/tvPriorityFrequency')
                                        else query for query in sample.resource_queries)
        with self.assertRaises(subject.Incomplete):
            subject.read_stream_fields(sample)

    def test_secondary_mode_counter_and_mixed_priority_states_cannot_establish_primary_idle(self):
        metadata = [('tvJBV1info',subject.SUPPORTED_VERSION+' fixture'),('tvV1C','GN2')]
        cases = ([('tvStatus2','L'),('tvPriorityFrequency','')],
                 [('tvStatus','1'),('tvStatus2','L'),('tvPriorityFrequency','34.750'),('tvFreq','34.700')],
                 [('tvStatus','L'),('tvStatus2','L'),('tvPriorityFrequency','34.800'),('tvPriorityBand','Ka band')],
                 [('tvStatus','L'),('tvPriorityFrequency',''),('tvPriorityBand','Ka band')],
                 [('tvStatus','L'),('tvStatus2','L'),('tvPriorityFrequency','')])
        for fields in cases:
            with self.subTest(fields=fields):
                result = subject.read_stream_fields(self.projected([*metadata,*fields],hidden_empty_priority=True))
                self.assertIsNot(result.get('primary_idle_observed'),True)

    def test_foreign_or_wrong_window_resource_match_cannot_be_ignored_as_absence(self):
        from android import UiNode
        from types import MappingProxyType
        for field,value in (('package','other.app'),('window-id','4')):
            changed = self.projected([('tvJBV1info',subject.SUPPORTED_VERSION+' fixture'),('tvV1C','GN2'),('tvStatus','L')])
            node = changed.nodes[-1]
            changed.nodes = (*changed.nodes[:-1],UiNode(MappingProxyType({**node.attributes,field:value}),node.bounds,None))
            with self.subTest(field=field),self.assertRaises(subject.Incomplete):
                subject.read_stream_fields(changed)

    def evidence(self, directory):
        import base64
        import hashlib
        from android import ClockProbe,ClockBridge
        stream = directory/"jbv1/android-stream"
        stream.mkdir(parents=True)
        before = (ClockProbe("boot-one",9*NS+5_000_000,9*NS+7_000_000,8*NS,8*NS+10_000_000,"8.00 100.00"),)
        after = (ClockProbe("boot-one",31*NS+5_000_000,31*NS+7_000_000,30*NS,30*NS+10_000_000,"30.00 100.00"),)
        identity = {"request":"fixture-request","stream_protocol":1,"helper_version":subject.OBSERVER_VERSION,"helper_apk_sha256":"a"*64}
        header = {**identity,"kind":"header","device_start_ns":10*NS,"duration_ms":15000,"interval_ms":50,
                  "clock":"elapsedRealtimeNanos","cache_mode":"clearCache_before_each_attempt",
                  "child_prefetching_strategy":"not_applicable","child_prefetching_flags":0,
                  "observation_scope":"resource_ids","resource_ids":list(subject.TIMING_RESOURCE_IDS),
                  "query_completion_semantics":"public_api_returned_list"}
        events = [{"host_receipt_bounds_ns":[10*NS,10*NS+1],"event":header}]
        records = []
        for seq,when in enumerate((10*NS,12*NS+100_000_000,13*NS),1):
            ui = self.projected([("tvJBV1info",subject.SUPPORTED_VERSION+" fixture"),("tvV1C","GN2"),
                                 ("tvStatus","L"),("tvPriorityFrequency","")],hidden_empty_priority=True)
            queries = list(ui.resource_queries)
            xml = ui.raw_xml.encode()
            path = stream/f"sample-{seq:05d}.xml"
            path.write_bytes(xml)
            host = when+NS+50_000_000
            sample = SimpleNamespace(seq=seq,state="complete",device_start_ns=when,device_end_ns=when+10_000_000,
                root_package=subject.PACKAGE,window_id=3,nodes=ui.nodes,raw_xml=ui.raw_xml,
                host_received_ns=host,host_receipt_bounds_ns=(host-1_000_000,host),boot_id="boot-one",observer_apk_sha256="a"*64,
                request="fixture-request",error=None,xml_path=str(path),xml_sha256=hashlib.sha256(xml).hexdigest(),
                observation_scope="resource_ids",resource_queries=tuple(queries))
            records.append(subject._timing_sample_record(sample))
            event = {**identity,"kind":"sample","seq":seq,"state":"complete","root_package":subject.PACKAGE,
                "window_id":3,"device_start_ns":when,"device_end_ns":when+10_000_000,
                "root_observed_ns":when+1_000_000,"xml_base64":base64.b64encode(xml).decode(),"node_count":len(ui.nodes),
                "resource_queries":queries}
            events.append({"host_receipt_bounds_ns":[host-1_000_000,host],"event":event})
        final = {**identity,"kind":"final","completed":True,"sample_count":3,"device_start_ns":10*NS,
                 "device_end_ns":25*NS,"reason":"duration_elapsed","complete_count":3,"error_count":0}
        events.append({"host_receipt_bounds_ns":[26*NS,26*NS+1],"event":final})
        event_path = stream/"events.ndjson"
        event_path.write_text("".join(__import__('json').dumps(row)+"\n" for row in events))
        raw = stream/"adb-output.txt"
        raw.write_text("retained original instrumentation transport\n")
        def digest(path):
            return {"path":str(path.resolve()),"sha256":hashlib.sha256(path.read_bytes()).hexdigest(),"size_bytes":path.stat().st_size}
        receipt = {"collection_complete":True,"identity_verified":True,"sample_count":3,"header":header,"final":final,
                   "complete_count":3,"error_count":0,"boot_id":"boot-one","observer_apk_sha256":"a"*64,
                   "events":digest(event_path),"raw_output":digest(raw),"host_process_returncode":0,
                   "instrumentation_code":-1,"errors":[],"cleanup":{"host_process_exited":True,"reader_joined":True,
                    "normal_instrumentation_finish":True,"helper_force_stop":False}}
        receipt_path = stream/"stream-receipt.json"
        subject.atomic_json(receipt_path,receipt)
        return {"samples":records,"stream_receipt":receipt,"stream_receipt_sha256":hashlib.sha256(receipt_path.read_bytes()).hexdigest(),
                "clock_before":[probe.to_dict() for probe in before],"clock_after":[probe.to_dict() for probe in after],
                "clock_bridge":ClockBridge.from_probes(before,after).to_dict(),"android_boot_id":"boot-one","observer_apk_sha256":"a"*64,
                "stream_duration_ms":15000,"stream_interval_ms":50,
                "resource_scope":{"version":subject.TIMING_RESOURCE_SCOPE_VERSION,"resource_ids":list(subject.TIMING_RESOURCE_IDS),
                                  "clear_semantics":subject.TIMING_CLEAR_SEMANTICS},
                "warmup":{"sample_seq":[1,2]},"control":{"request_before_ns":13*NS+200_000_000}},stream

    def test_offline_stream_reparses_every_original_xml_and_maps_actual_clock_bounds(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            proof,stream = self.evidence(directory)
            rows,receipt,clock = subject._timing_stream_sources(directory,proof)
            self.assertEqual(len(rows),3)
            self.assertTrue(all(row["fields"]["has_alert"] is False for row in rows))
            self.assertTrue(all(row["fields"]["clear_semantics"] == subject.TIMING_CLEAR_SEMANTICS for row in rows))
            self.assertTrue(all("foreground_activity" not in row for row in rows))
            self.assertGreater(clock["offset_uncertainty_ns"],0)

    def test_modified_missing_wrong_root_clock_and_xml_evidence_cannot_pass(self):
        from android import AndroidError
        for change in ("timestamp","missing","root","request","xml","boot","projection"):
            with self.subTest(change=change),tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                proof,stream = self.evidence(directory)
                if change == "timestamp":
                    proof["samples"][0]["device_bounds_ns"][1] += 1
                elif change == "missing":
                    proof["samples"].pop()
                elif change == "root":
                    proof["samples"][0]["root_package"] = "other.app"
                elif change == "request":
                    proof["samples"][0]["request"] = "retired-request"
                elif change == "xml":
                    (stream/proof["samples"][0]["xml_path"]).write_text("<hierarchy/>")
                elif change == "boot":
                    proof["clock_after"][0]["boot_id"] = "another-boot"
                else:
                    proof["samples"][0]["fields"]["has_alert"] = True
                with self.assertRaises((subject.Incomplete,AndroidError)):
                    subject._timing_stream_sources(directory,proof)

    def test_visible_root_and_real_ids_are_required_without_inventing_foreground(self):
        ui = SemanticAppTests().ui([("tvStatus","L")])
        sample = SimpleNamespace(state="complete",root_package=subject.PACKAGE,nodes=ui.nodes)
        with self.assertRaises(subject.Incomplete):
            subject.read_stream_fields(sample)
        ui = SemanticAppTests().ui([("tvJBV1info",subject.SUPPORTED_VERSION+" fixture"),("tvV1C","GN2"),("tvStatus","L")])
        sample.nodes = ui.nodes
        sample.root_package = "other.app"
        self.assertEqual(subject.read_stream_fields(sample),{})

    def test_native_error_sample_is_retained_without_reusing_earlier_widget_values(self):
        import json
        import hashlib
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            proof,stream = self.evidence(directory)
            stored = proof["samples"][-1]
            stored.update(state="error",root_package=None,window_id=None,error="root_unavailable",
                          xml_path=None,xml_sha256=None,fields={},resource_queries=[])
            path = stream/"events.ndjson"
            events = [json.loads(line) for line in path.read_text().splitlines()]
            event = next(row["event"] for row in events if row["event"].get("seq") == 3)
            for key in ("xml_base64","node_count","root_observed_ns"):
                event.pop(key)
            event.update(state="error",root_package="",window_id=-1,error="root_unavailable",resource_queries=[])
            events[-1]["event"].update(complete_count=2,error_count=1)
            path.write_text("".join(json.dumps(row)+"\n" for row in events))
            receipt = proof["stream_receipt"]
            receipt.update(complete_count=2,error_count=1,final=events[-1]["event"])
            receipt["events"].update(sha256=hashlib.sha256(path.read_bytes()).hexdigest(),size_bytes=path.stat().st_size)
            subject.atomic_json(stream/"stream-receipt.json",receipt)
            proof["stream_receipt_sha256"] = hashlib.sha256((stream/"stream-receipt.json").read_bytes()).hexdigest()
            rows,actual,clock = subject._timing_stream_sources(directory,proof)
            self.assertEqual(len(rows),3)
            self.assertEqual(rows[-1]["state"],"error")
            self.assertEqual(rows[-1]["fields"],{})
            self.assertEqual(actual["error_count"],1)

    def test_old_helper_or_changed_scope_cannot_satisfy_current_stream_admission(self):
        import json
        import hashlib
        for key,value in (("helper_version","1.2"),("child_prefetching_flags",40),
                          ("child_prefetching_strategy","depth_first"),("resource_ids",list(subject.TIMING_RESOURCE_IDS[:-1])),
                          ("observation_scope","full_hierarchy")):
            with self.subTest(key=key),tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                proof,stream = self.evidence(directory)
                path = stream/"events.ndjson"
                events = [json.loads(line) for line in path.read_text().splitlines()]
                for row in events:
                    if key == "helper_version" or row["event"]["kind"] == "header":
                        row["event"][key] = value
                path.write_text("".join(json.dumps(row)+"\n" for row in events))
                receipt = proof["stream_receipt"]
                receipt.update(header=events[0]["event"],final=events[-1]["event"])
                receipt["events"].update(sha256=hashlib.sha256(path.read_bytes()).hexdigest(),size_bytes=path.stat().st_size)
                subject.atomic_json(stream/"stream-receipt.json",receipt)
                proof["stream_receipt_sha256"] = hashlib.sha256((stream/"stream-receipt.json").read_bytes()).hexdigest()
                with self.assertRaises(subject.Incomplete):
                    subject._timing_stream_sources(directory,proof)


class TimingCollectionTests(unittest.TestCase):
    def test_native_camera_watch_is_decoded_in_bounded_chunks_without_duplicate_or_lost_exposures(self):
        class Frames:
            def __init__(self):
                self.calls = []
            def native_observations(self,start,end,observe,allow_missing):
                self.calls.append((start,end))
                return [{"frame_seq":index,"host_monotonic_ns":100*NS+index*5_000_000}
                        for index in range(3001) if start <= 100*NS+index*5_000_000 <= end]
        frames = Frames()
        rows = subject._timing_native_frames(frames,100*NS,115*NS)
        self.assertEqual([row["frame_seq"] for row in rows],list(range(3001)))
        self.assertTrue(all(end-start <= 4*NS for start,end in frames.calls))

    def test_failed_native_stream_is_finished_before_replay_and_original_failure_is_retained(self):
        device = AndroidRestorationTests().device()
        device.package_info = lambda pkg: SimpleNamespace(version_name=subject.SUPPORTED_VERSION, version_code="2026110400")
        initial = device.snapshot()
        device.info = lambda: SimpleNamespace(serial="fixture-tablet",boot_id="boot-one",android_release="15",sdk=35)
        device.screen_timeout_ms = lambda: 2_147_483_647
        device.wake = lambda: None
        device.clock_probes = lambda count: (SimpleNamespace(to_dict=lambda: {"fixture":True}),)
        calls = []
        class Stream:
            done = False
            samples = []
            def poll(self,timeout_s):
                calls.append("stream_poll")
                raise RuntimeError("fixture stream failed")
            def finish(self):
                calls.append("stream_finish")
                return {"collection_complete":False}
        def start_stream(*,duration_ms,interval_ms,output_directory,resource_ids):
            self.assertEqual(resource_ids,subject.TIMING_RESOURCE_IDS)
            output_directory.mkdir()
            subject.atomic_json(output_directory/"stream-receipt.json",{"collection_complete":False})
            return Stream()
        device.start_observations = start_stream
        class Replay:
            latest = None
            def __init__(self,executable,directory,scenario,authored):
                self.executable = executable
                self.directory = Path(directory)
                self.directory.mkdir()
                self.events = [*phase_events(0),{"state":"advertising_state","hiddenAfterSubscribe":True,
                    "hideAfterSubscribeConfigured":True,"displaySubscribed":True,"advertising":False}]
                self.controls = 0
                Replay.latest = self
            def start(self):
                pass
            def release_after_idle(self,seconds,pump):
                return {}
            def health_problem(self):
                return ""
            def next_change(self):
                self.controls += 1
                raise AssertionError("failed stream cannot authorize a train release")
            def finish(self,completed):
                calls.append("replay_finish")
                result = {"lifecycle_completed":False,"events":self.events}
                subject.atomic_json(self.directory/"behavior_replay_result.json",result)
                return result
        class Driver:
            def __init__(self,*args,**kwargs):
                self.observations,self.actions = [],[]
            def _record(self,ui,label):
                self.observations.append({"label":label})
            def semantic_click(self,label,selector):
                self.actions.append({"kind":label})
                return action("connect",None)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            slots = {"activeSlot":0,"enabled":False,"slots":[{"alertPersist":0}]}
            normal = {"git":"fixture","image":"fixture","mode":"normal","boot":1,"slot":0,"persist":0,"enabled":False}
            runner = SimpleNamespace(directory=directory,expected=subject._identity(normal),checks=[],
                camera=SimpleNamespace(mark=lambda *args,**kwargs: None),capture_finished=False,
                journal=SimpleNamespace(value={"baseline":{"device":{"proxy_ble":True},"obd":{"enabled":False},"slots":slots}}),
                args=SimpleNamespace(android_serial="fixture-tablet",adb="adb",android_observation="observer",
                                     android_observer_apk_sha256="a"*64, replay_executable="fixture-replay"),plan={},replay=None,
                http=SimpleNamespace(request=lambda endpoint: slots),mode=lambda target:normal,pump=lambda:None,
                browser_open=lambda:None,save_display=lambda patch,label:dict(patch))
            device.snapshot = lambda: initial
            with patch("android.AndroidDevice.select",return_value=device), \
                 patch("behavior_capture.ReplaySession",Replay),patch.object(subject,"Jbv1Driver",Driver), \
                 patch.object(subject,"_wait_navigation",return_value={"result":"PASS"}):
                with self.assertRaisesRegex(RuntimeError,"fixture stream failed"):
                    subject.run_timing_train(runner)
            self.assertEqual(calls,["stream_poll","stream_finish","replay_finish"])
            self.assertEqual(Replay.latest.executable, Path("fixture-replay"))
            self.assertEqual(Replay.latest.controls,0)
            proof = subject._load(directory/"jbv1/timing.json")
            self.assertFalse(proof["collection_completed"])
            self.assertEqual(proof["stream_receipt"],{"collection_complete":False})
            saved = subject._load(directory/subject.RECOVERY_FILE)
            self.assertEqual(saved["baseline"]["foreground_activity"],subject.PACKAGE+"/.MainActivity")
            self.assertEqual(saved["settings_intents"],[])

    def test_timing_analyzer_rejects_red_or_partial_proxy_rune_despite_correct_alert_and_android_trace(self):
        import hashlib
        for kind,wanted in (("green","PASS"),("red","FAIL"),("partial","INCOMPLETE")):
            with self.subTest(kind=kind),tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                replay_dir = directory/"jbv1/replay"
                replay_dir.mkdir(parents=True)
                result,path = TimingDeliveryTests().evidence(replay_dir)
                shift = 7*NS+500_000_000
                for event in result["events"]:
                    for key in ("hostMonotonicNs","requestedHostMonotonicNs","intendedHostMonotonicNs"):
                        if key in event:
                            event[key] += shift
                for control in result["control_requests"]:
                    control["request_before_ns"] += shift
                    control["request_after_ns"] += shift
                replay_path = replay_dir/"behavior_replay_result.json"
                subject.atomic_json(replay_path,result)
                proof = {"identity":{"git":"fixture","image":"fixture"},"collection_completed":True,
                    "replay_sha256":hashlib.sha256(replay_path.read_bytes()).hexdigest(),"stream_interval_ms":50,
                    "topology_settings":{"bleConnected":0x07E0,"bleDisconnected":0xF800,"hideBleIcon":False,"brightness":200}}
                subject.atomic_json(directory/"jbv1/timing.json",proof)
                subject.atomic_json(directory/"observations.json",{"identity":proof["identity"],"capture_completed":True})
                badges = BluetoothGlyphTests()
                color = (240,20,10) if kind == "red" else (10,235,10)
                badge = subject.observe_ble_badge(badges.image(color,partial=kind == "partial"),badges.registration())
                rows,delivery = TimingTraceTests().trace(camera=True)
                pixels = []
                for row in rows:
                    fields,when = row["fields"],row["device_bounds_ns"][0]
                    frequency = fields.get("frequency")
                    pixels.append({"host_monotonic_ns":when,"frame_seq":row["seq"],"source_frame":{"frame_seq":row["seq"]},
                        "frequency":frequency,"primary_frequency":frequency,"band":fields.get("band"),
                        "direction":fields.get("direction"),"counter":fields.get("counter"),
                        "physical_muted":fields.get("physical_muted"),"guards":{"counter":200,"status":200},
                        "activity":{name:0 for name in ("frequency_vertical","main_bars","card0","card1","arrows")},
                        "frequency_grid":[1.]*120,"ble_badge":badge})
                class Frames:
                    def __init__(self,path):
                        pass
                    def native_observations(self,start,end,observe,allow_missing):
                        return [row for row in pixels if start <= row["host_monotonic_ns"] <= end]
                semantic,_ = TimingTraceTests().trace()
                with patch("behavior_capture.RecordedFrames",Frames), \
                     patch.object(subject,"_timing_stream_sources",return_value=(semantic,{"error_count":0},{})):
                    checks = subject.analyze_timing_train(directory)
                visual = next(check for check in checks if check["check"] == "jbv1_timing_visual")
                self.assertEqual(visual["result"],wanted)
                if kind != "green":
                    key = "wrong_color_frames" if kind == "red" else "unreadable_frames"
                    self.assertEqual(visual["proxy_connection"][key],visual["native_frames"])


class AndroidRestorationTests(unittest.TestCase):
    def saved(self):
        return {"schema": 1, "identity": {"git": "fixture", "image": "fixture"},
                "boot_id": "boot-one",
                "package": subject.PACKAGE, "serial": "fixture-tablet", "adb": "adb",
                "version_name": subject.SUPPORTED_VERSION, "version_code": "fixture",
                "baseline": {"connected": False, "foreground_activity": subject.PACKAGE + "/.MainActivity"},
                "settings_intents": [], "restoration": "required"}

    def runner(self, directory):
        return SimpleNamespace(directory=directory, expected={"git": "fixture", "image": "fixture"}, checks=[])

    def device(self, *, connect=True, version=None):
        from android import parse_ui
        xml = ('<hierarchy><node text="' + ("Connect" if connect else "Disconnect") + '" resource-id="'
               + subject.PACKAGE + ':id/btConnect" package="' + subject.PACKAGE
               + '" enabled="true" clickable="true" bounds="[0,0][40,40]"/></hierarchy>')
        ui = snapshot(NS, xml=xml)
        ui.observer_apk_sha256 = None
        ui.nodes = parse_ui(xml)
        ui.foreground_activity = subject.PACKAGE + "/.MainActivity"
        class Device:
            stops = launches = 0
            def package_info(self, package):
                return SimpleNamespace(version_name=version or subject.SUPPORTED_VERSION, version_code="fixture")
            def force_stop(self, package):
                self.stops += 1
            def launch(self, package):
                self.launches += 1
            def snapshot(self):
                return ui
        return Device()

    def test_interrupted_connect_is_stopped_and_independently_restored_without_data_clear(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/"jbv1").mkdir()
            subject.atomic_json(directory/subject.RECOVERY_FILE, self.saved())
            runner, device = self.runner(directory), self.device()
            with patch("android.AndroidDevice.select", return_value=device):
                self.assertEqual(subject.restore_android(runner), "verified")
                self.assertEqual(subject.restore_android(runner), "verified")
            self.assertEqual(device.stops, 2)
            self.assertEqual(device.launches, 2)
            self.assertEqual(len(runner.checks), 1)
            self.assertEqual(len(list((directory/"jbv1").glob("android-restored-*.xml"))), 2)

    def test_recovery_reload_uses_saved_android_and_stable_firmware_identity_projection(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/"jbv1").mkdir()
            subject.atomic_json(directory/subject.RECOVERY_FILE, self.saved())
            runner = self.runner(directory)
            runner.expected.update(mode="normal", boot=123, slot=0, persist=0, enabled=False)
            runner.args = SimpleNamespace(suite="all", android_serial=None, adb=None)
            with patch("android.AndroidDevice.select", return_value=self.device()) as select:
                self.assertEqual(subject.restore_android(runner), "verified")
            select.assert_called_once_with("fixture-tablet", adb="adb")

    def test_main_screen_alone_cannot_hide_unverified_owned_volume_restoration(self):
        for filename,schema in (("jbv1-controls-recovery.json",1),("jbv1-app-volume-recovery.json",1),
                                ("jbv1-soft-mute-recovery.json",2)):
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                (directory/"jbv1").mkdir()
                subject.atomic_json(directory/subject.RECOVERY_FILE,self.saved())
                runner,device = self.runner(directory),self.device()
                control = {"schema":schema,"binding":{"identity":deepcopy(runner.expected)},"restoration":"unverified"}
                subject.atomic_json(directory/filename,control)
                with patch("android.AndroidDevice.select",return_value=device):
                    with self.assertRaisesRegex(subject.Incomplete,"audio controls"):
                        subject.restore_android(runner)
                    self.assertFalse(runner.checks)
                    self.assertEqual(device.stops,1)
                    subject.atomic_json(directory/filename,{**control,"intents":[]})
                    self.assertEqual(subject.restore_android(runner),"verified")
                    subject.atomic_json(directory/filename,{**control,"restoration":"verified"})
                    self.assertEqual(subject.restore_android(runner),"verified")
                self.assertEqual(len(runner.checks),1)

    def test_owned_audio_journal_schema_must_match_its_specific_owner(self):
        for filename,schema in (("jbv1-controls-recovery.json",2),("jbv1-app-volume-recovery.json",2),
                                ("jbv1-soft-mute-recovery.json",1)):
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as temporary:
                directory=Path(temporary)
                (directory/"jbv1").mkdir()
                subject.atomic_json(directory/subject.RECOVERY_FILE,self.saved())
                runner=self.runner(directory)
                subject.atomic_json(directory/filename,{"schema":schema,"identity":deepcopy(runner.expected),
                                                        "restoration":"verified","intents":[]})
                with patch("android.AndroidDevice.select",return_value=self.device()):
                    with self.assertRaisesRegex(subject.Incomplete,"audio controls"):
                        subject.restore_android(runner)
                self.assertFalse(runner.checks)

    def test_unrestored_programming_refuses_app_shutdown_before_any_android_action(self):
        for filename in ("jbv1-programming-recovery.json","jbv1-sweeps-recovery.json","jbv1-profiles-recovery.json"):
            with self.subTest(filename=filename),tempfile.TemporaryDirectory() as temporary:
                directory=Path(temporary)
                (directory/"jbv1").mkdir()
                subject.atomic_json(directory/subject.RECOVERY_FILE,self.saved())
                runner=self.runner(directory)
                control={"schema":1,"binding":{"identity":deepcopy(runner.expected)},
                         "restoration":"unverified","intents":[{"field":"x_enabled"}]}
                subject.atomic_json(directory/filename,control)
                with patch("android.AndroidDevice.select",side_effect=AssertionError("programming owner was stopped")):
                    with self.assertRaisesRegex(subject.Incomplete,"programming must be restored"):
                        subject.restore_android(runner)
                with patch("android.AndroidDevice.select",return_value=self.device()):
                    subject.atomic_json(directory/filename,{**control,"restoration":"verified"})
                    self.assertEqual(subject.restore_android(runner),"verified")
                self.assertEqual(len(runner.checks),1)

    def test_missing_boot_refuses_cleanup_before_any_control(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            saved = self.saved()
            saved.pop("boot_id")
            subject.atomic_json(directory/subject.RECOVERY_FILE, saved)
            with patch("android.AndroidDevice.select", side_effect=AssertionError("unexpected device action")):
                with self.assertRaisesRegex(subject.Incomplete, "disconnected baseline"):
                    subject.restore_android(self.runner(directory))

    def test_version_drift_or_unowned_preference_change_blocks_cleanup_before_actions(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/"jbv1").mkdir()
            subject.atomic_json(directory/subject.RECOVERY_FILE, self.saved())
            device = self.device(version="new-version")
            with patch("android.AndroidDevice.select", return_value=device):
                with self.assertRaises(subject.Incomplete):
                    subject.restore_android(self.runner(directory))
            self.assertEqual(device.stops, 0)
            subject.atomic_json(directory/subject.RECOVERY_FILE, {**self.saved(), "settings_intents": [{}]})
            with patch("android.AndroidDevice.select", side_effect=AssertionError("unexpected device action")):
                with self.assertRaises(subject.Incomplete):
                    subject.restore_android(self.runner(directory))

    def test_missing_explicit_disconnected_control_cannot_report_verified_restoration(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/"jbv1").mkdir()
            subject.atomic_json(directory/subject.RECOVERY_FILE, self.saved())
            runner = self.runner(directory)
            with patch("android.AndroidDevice.select", return_value=self.device(connect=False)):
                with self.assertRaises(subject.Incomplete):
                    subject.restore_android(runner)
            self.assertFalse(runner.checks)
            self.assertEqual(subject._load(directory/subject.RECOVERY_FILE)["restoration"], "unverified")


class SemanticAppTests(unittest.TestCase):
    def ui(self, fields):
        from android import parse_ui
        from xml.sax.saxutils import quoteattr
        xml = "<hierarchy>" + "".join('<node resource-id=' + quoteattr(subject.PACKAGE+":id/"+key)
            + ' package=' + quoteattr(subject.PACKAGE) + ' text=' + quoteattr(value)
            + ' bounds="[0,0][40,40]"/>' for key, value in fields) + "</hierarchy>"
        ui = snapshot(NS, xml=xml)
        ui.nodes = parse_ui(xml)
        ui.foreground_activity = subject.PACKAGE + "/.V1Screen"
        return ui

    def test_real_semantic_field_projection_has_no_stimulus_input(self):
        fields = [("tvJBV1info", subject.SUPPORTED_VERSION+" 711 v4.1038"), ("tvV1C", "GN2"),
                  ("tvStatus", "1"), ("tvStatus2", "L"),
                  ("tvPriorityFrequency", "34.700"), ("tvPriorityBand", "Ka band")]
        result = subject.read_v1_fields(self.ui(fields))
        self.assertEqual({key: result[key] for key in ("has_alert", "frequency", "band", "counter", "mode")},
                         {"has_alert": True, "frequency": "34.700", "band": "ka", "counter": "1", "mode": "L"})
        self.assertNotIn("direction", result)
        self.assertNotIn("muted", result)

    def test_clear_needs_explicit_connected_controls_and_idle_mode_not_merely_absence(self):
        idle = self.ui([("tvJBV1info", subject.SUPPORTED_VERSION+" 711 v4.1038"),
                        ("tvV1C", "GN2"), ("tvStatus", "L"), ("tvPriorityFrequency", "")])
        self.assertFalse(subject.read_v1_fields(idle)["has_alert"])
        unknown = self.ui([("tvV1C", "GN2")])
        self.assertNotIn("has_alert", subject.read_v1_fields(unknown))
        partial = self.ui([("tvStatus", "1"), ("tvPriorityFrequency", "34.700")])
        self.assertTrue(subject.read_v1_fields(partial)["has_alert"])
        self.assertNotIn("frequency", subject.read_v1_fields(partial))

    def test_wrong_frequency_is_reported_and_duplicate_field_rejected(self):
        wrong = self.ui([("tvStatus", "1"), ("tvPriorityFrequency", "24.125"), ("tvPriorityBand", "K band")])
        self.assertEqual(subject.read_v1_fields(wrong)["frequency"], "24.125")
        duplicate = self.ui([("tvPriorityFrequency", "24.125"), ("tvPriorityFrequency", "34.700")])
        with self.assertRaises(subject.Incomplete):
            subject.read_v1_fields(duplicate)

    def test_observed_logic_accessibility_glyph_retains_raw_text_and_protocol_mode(self):
        result = subject.read_v1_fields(self.ui([("tvStatus", "&")]))
        self.assertEqual(result["mode"], "l")
        self.assertEqual(result["mode_text"], "&")

    def test_muted_table_row_without_priority_header_is_never_a_clear(self):
        result = subject.read_v1_fields(self.ui([("tvJBV1info", subject.SUPPORTED_VERSION+" 711 v4.1038"),
            ("tvV1C", "GN2"), ("tvStatus", "1"), ("tvStatus2", "L"),
            ("tvFreq", "24.125"), ("tvMuted", "LO")]))
        self.assertTrue(result["has_alert"])
        self.assertEqual(result["table_frequencies"], ["24.125"])
        stale_mode = subject.read_v1_fields(self.ui([("tvStatus", "L"), ("tvStatus2", "L")]))
        self.assertNotIn("has_alert", stale_mode)

    def test_hidden_priority_fields_do_not_override_visible_idle_or_mute_state(self):
        from android import UiNode
        from types import MappingProxyType
        ui = self.ui([("tvStatus", "L")])
        hidden = UiNode(MappingProxyType({"resource-id": subject.PACKAGE+":id/tvPriorityFrequency",
            "package": subject.PACKAGE, "text": "34.700", "visible-to-user": "false"}), (0,0,40,40))
        ui.nodes = (*ui.nodes, hidden)
        self.assertNotIn("has_alert", subject.read_v1_fields(ui))
        self.assertEqual(subject.read_v1_fields(ui)["primary_state"], "unknown")
        dialog = self.ui([("tvAlertV1", "4"), ("tvAlertV1Muted", "0")])
        controls = tuple(UiNode(MappingProxyType({"resource-id": subject.PACKAGE+":id/"+name,
            "package": subject.PACKAGE, "clickable": "true"}), (0,0,40,40)) for name in ("ivSound", "ivClose"))
        muted = UiNode(MappingProxyType({"resource-id": subject.PACKAGE+":id/tvAutoVolumeMode",
            "package": subject.PACKAGE, "text": "APP MUTED", "visible-to-user": "false"}), (0,0,40,40))
        dialog.nodes = (*dialog.nodes, *controls, muted)
        self.assertFalse(subject.read_v1_fields(dialog)["app_muted"])

    def test_hidden_connect_cannot_admit_disconnected_baseline(self):
        from android import UiNode
        from types import MappingProxyType
        ui = self.ui([("title", "JBV1")])
        ui.foreground_activity = subject.PACKAGE+"/.MainActivity"
        ui.nodes = (UiNode(MappingProxyType({"resource-id": subject.PACKAGE+":id/btConnect",
            "package": subject.PACKAGE, "text": "Connect", "visible-to-user": "false"}), (0,0,40,40)),)
        self.assertFalse(subject._disconnected_main(ui))


class ModeRoundTripTests(unittest.TestCase):
    def evidence(self):
        before = observation("before", NS, mode="L")
        sent = action("mode", "A")
        packet = returned_display(2*NS+20_000_000, False)
        events = [{"state": "detector_command", "commandID": 0x36, "payloadHex": "01",
                   "hostMonotonicNs": 2*NS+5_000_000, "accepted": True, "modelState": {"mode": 0x77}}, packet]
        after = [observation("after", 2*NS+30_000_000, mode="A")]
        return before, sent, events, after

    def grade(self, evidence):
        return subject.grade_detector_mode(*evidence, mode="A", deadline_ns=3*NS, observed_until_ns=3*NS)

    def test_mode_requires_actual_write_returned_display_bits_and_semantic_app_readback(self):
        self.assertEqual(self.grade(self.evidence())["result"], "PASS")
        for index in (0, 1):
            evidence = list(self.evidence())
            evidence[2].pop(index)
            self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_wrong_written_or_returned_mode_cannot_be_hidden_by_correct_local_app_value(self):
        evidence = list(self.evidence())
        evidence[2][0]["payloadHex"] = "03"
        self.assertEqual(self.grade(evidence)["result"], "FAIL")
        evidence = self.evidence()
        evidence[2][0]["modelState"]["mode"] = float(0x77)
        self.assertEqual(self.grade(evidence)["result"], "FAIL")
        evidence = list(self.evidence())
        raw = bytearray.fromhex(evidence[2][1]["payloadHex"])
        raw[11] = 0x0C
        raw[-2] = sum(raw[:-2]) % 256
        evidence[2][1]["payloadHex"] = raw.hex().upper()
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_wrong_app_mode_fails_and_stale_app_mode_remains_incomplete(self):
        evidence = list(self.evidence())
        evidence[3][0]["fields"]["mode"] = "L"
        self.assertEqual(self.grade(evidence)["result"], "FAIL")
        evidence = list(self.evidence())
        evidence[3][0]["host_bounds_ns"] = [NS, NS+10_000_000]
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_retired_then_reconnected_transport_cannot_join_old_command_to_new_readback(self):
        for timestamp_key in ("hostMonotonicNs", "observerHostMonotonicNs"):
            evidence = list(self.evidence())
            evidence[2].extend([{"state": "session_transport", "active": False, timestamp_key: 2*NS+10_000_000},
                                {"state": "session_transport", "active": True, timestamp_key: 2*NS+15_000_000}])
            self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")


class AppMuteRoundTripTests(unittest.TestCase):
    model = {"mainVolume": 4, "mutedVolume": 0, "savedMainVolume": 4, "savedMutedVolume": 0}

    def evidence(self, muted=True):
        before = observation("before", NS, screen="volume", app_muted=not muted,
                             main_volume=4 if muted else 0, mute_volume=0)
        sent = action("app_mute", muted)
        current = 0 if muted else 4
        feedback = returned_display(2*NS+20_000_000, False)
        packet = bytearray.fromhex(feedback["payloadHex"])
        packet[12] = current << 4
        packet[-2] = sum(packet[:-2]) % 256
        feedback["payloadHex"] = packet.hex().upper()
        events = [{"state": "detector_command", "commandID": 0x39, "accepted": True,
                   "hostMonotonicNs": 2*NS+5_000_000, "transportGeneration": 1,
                   "modelState": {**self.model, "mainVolume": current}}, feedback]
        after = [observation("after", 2*NS+30_000_000, screen="volume", app_muted=muted,
                             main_volume=current, mute_volume=0)]
        return before, sent, events, after

    def grade(self, evidence, muted=True):
        return subject.grade_app_mute(*evidence, muted=muted, original_model=self.model,
                                      deadline_ns=3*NS, observed_until_ns=3*NS)

    def test_actual_app_volume_mute_round_trip_does_not_require_softmute_command(self):
        for muted in (True, False):
            self.assertEqual(self.grade(self.evidence(muted), muted)["result"], "PASS")

    def test_wrong_saved_volume_or_current_volume_fails(self):
        for key, value in (("savedMainVolume", 0), ("mainVolume", 4),
                           ("mainVolume", False), ("mutedVolume", False),
                           ("savedMainVolume", 4.0), ("savedMutedVolume", False)):
            with self.subTest(key=key, value=value):
                evidence = self.evidence()
                evidence[2][0]["modelState"][key] = value
                self.assertEqual(self.grade(evidence)["result"], "FAIL")

    def test_missing_feedback_or_semantic_flag_cannot_pass(self):
        evidence = list(self.evidence())
        evidence[2].pop()
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")
        evidence = list(self.evidence())
        evidence[3][0]["fields"].pop("app_muted")
        self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_retired_transport_invalidates_app_mute_even_if_reconnected_readback_matches(self):
        for key in ("hostMonotonicNs", "observerHostMonotonicNs"):
            evidence = list(self.evidence())
            evidence[2].extend([{"state": "session_transport", "active": False, key: 2*NS+10_000_000},
                                {"state": "session_transport", "active": True, key: 2*NS+15_000_000}])
            self.assertEqual(self.grade(evidence)["result"], "INCOMPLETE")

    def test_failed_check_raises_the_shared_behavior_failure_class(self):
        evidence = list(self.evidence())
        evidence[2][0]["modelState"]["mainVolume"] = 4
        result = self.grade(evidence)
        with self.assertRaises(subject.BehaviorFailure):
            subject._require_pass(result)


class CollectorFailureTests(unittest.TestCase):
    def test_actual_mode_contradiction_survives_real_collection_finally_as_failed_check(self):
        self.mode_contradiction(evidence_only=False)

    def test_capture_keeps_wrong_warning_but_still_stops_on_unverified_mode_change(self):
        self.mode_contradiction(evidence_only=True)

    def mode_contradiction(self, *, evidence_only):
        """Exercise orchestration admission, actual grader, persistence and stop."""
        initial_device = AndroidRestorationTests().device()
        initial_device.package_info = lambda package: SimpleNamespace(
            version_name=subject.SUPPORTED_VERSION, version_code="2026110400")
        original_snapshot = initial_device.snapshot()
        initial_device.info = lambda: SimpleNamespace(serial="fixture-tablet", boot_id="boot-one",
                                                       android_release="15", sdk=35)
        initial_device.screen_timeout_ms = lambda: 2_147_483_647
        initial_device.wake = lambda: None

        class Replay:
            latest = None
            def __init__(self, executable, directory, scenario, authored):
                self.executable = executable
                self.directory = Path(directory)
                self.directory.mkdir()
                self.events = [{"state": "advertising_state", "hiddenAfterSubscribe": True,
                    "hideAfterSubscribeConfigured": True, "displaySubscribed": True, "advertising": False},
                    {"state": "detector_command", "commandID": 0x30, "transportGeneration": 1,
                     "hostMonotonicNs": time.monotonic_ns(), "modelState": {"mode": 0x38}}]
                self.finished = None
                self.phase_index = 0
                Replay.latest = self
            def start(self):
                pass
            def release_after_idle(self, seconds, pump):
                return {}
            def health_problem(self):
                return ""
            def finish(self, completed):
                self.finished = completed
                result = {"lifecycle_completed": False, "events": self.events}
                subject.atomic_json(self.directory/"behavior_replay_result.json", result)
                return result

        class Driver:
            def __init__(self, device, directory, *, session_id, package, read_fields):
                self.session_id, self.boot_id = session_id, "boot-one"
                self.observations, self.actions, self.observation_errors = [], [], []
                self.mode = "L"
            def _record(self, snapshot, label):
                now = time.monotonic_ns()
                live = Replay.latest is not None and Replay.latest.phase_index == 1
                record = observation(str(len(self.observations)+1), now, screen="v1",
                                     connected=True, has_alert=live or evidence_only, mode=self.mode)
                if live:
                    record["fields"].update(counter="1", frequency="34.700", band="ka")
                if evidence_only:
                    record["fields"].update(counter="1", frequency="24.150", band="k")
                record["session_id"] = self.session_id
                record["package"] = subject.PACKAGE
                record["foreground_activity"] = subject.PACKAGE+"/.V1Screen"
                self.observations.append(record)
                return record
            def observe(self, label):
                return self._record(None, label)
            def tap(self, label, selector, value=None):
                self.observe(label)
                now = time.monotonic_ns()
                sent = {"kind": label, "value": value, "session_id": self.session_id, "boot_id": self.boot_id,
                        "host_bounds_ns": [now, now+2]}
                self.actions.append(sent)
                return sent
            def semantic_click(self, label, selector, value=None):
                return self.tap(label, selector, value)
            def semantic_long_click(self, label, selector, value=None):
                if Replay.latest.phase_index != 1 or selector.text != "1":
                    raise AssertionError("mode gesture was sent without its demonstrated live counter")
                sent = self.tap(label, selector, value)
                self.mode = "A"  # App reports success; upstream did something else.
                Replay.latest.events.append({"state": "detector_command", "commandID": 0x36,
                    "payloadHex": "03", "accepted": True, "modelState": {"mode": 0x38},
                    "transportGeneration": 1, "hostMonotonicNs": sent["host_bounds_ns"][0]+1})
                return sent

        def wait_app(runner, driver, expected, **kwargs):
            witness = driver.observe(kwargs["label"])
            if kwargs.get("judge") is not None:
                return kwargs["judge"](deadline_ns=kwargs["deadline_ns"], observed_until_ns=time.monotonic_ns())
            self.assertEqual({k: witness["fields"].get(k) for k in expected}, expected)
            if evidence_only:
                self.assertIs(expected["connected"], True)
                self.assertEqual(expected["screen"], "v1")
                if kwargs["label"] == "ka_live":
                    self.assertEqual(expected["counter"], "1")
            return {"result": "PASS", "witness": witness}

        def wait_phase(runner, phase_index, **kwargs):
            Replay.latest.phase_index = phase_index
            return {"accepted_ns": time.monotonic_ns()}

        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            slots = {"activeSlot": 0, "enabled": False, "slots": [{"alertPersist": 0}]}
            normal = {"git": "fixture", "image": "fixture", "mode": "normal", "boot": 1,
                      "slot": 0, "persist": 0, "enabled": False}
            runner = SimpleNamespace(directory=directory, expected=subject._identity(normal), checks=[],
                camera=SimpleNamespace(mark=lambda *args, **kwargs: None), capture_finished=False,
                journal=SimpleNamespace(value={"baseline": {"device": {"proxy_ble": True},
                    "obd": {"enabled": False}, "slots": slots}}),
                args=SimpleNamespace(android_serial="fixture-tablet", adb="adb", evidence_only=evidence_only,
                                     replay_executable="fixture-replay"),
                plan={}, replay=None,
                http=SimpleNamespace(request=lambda endpoint: slots), browser_open=lambda: None,
                save_display=lambda *args: None, mode=lambda target: normal, pump=lambda: None)
            initial_device.snapshot = lambda: original_snapshot
            with patch("android.AndroidDevice.select", return_value=initial_device), \
                 patch("behavior_capture.ReplaySession", Replay), patch.object(subject, "Jbv1Driver", Driver), \
                 patch.object(subject, "_wait_app", wait_app), \
                 patch.object(subject, "_wait_phase", wait_phase), \
                 patch.object(subject, "_hold_stage", return_value=None):
                with self.assertRaises(subject.BehaviorFailure):
                    subject.run_round_trip(runner)
            self.assertEqual(Replay.latest.executable, Path("fixture-replay"))
            self.assertFalse(Replay.latest.finished)
            proof = subject._load(directory/"jbv1"/"round-trip.json")
            if evidence_only:
                self.assertEqual(proof["checks"][0]["result"], "CAPTURED")
                self.assertEqual(proof["checks"][0]["witness"]["fields"]["frequency"], "24.150")
            failed = [check for check in proof["checks"] if check.get("check") == "jbv1_setting_readback"]
            self.assertEqual(failed[0]["result"], "FAIL")
            self.assertIn(failed[0], runner.checks)
            self.assertFalse(proof["collection_completed"])


class AwakeRecoveryTests(unittest.TestCase):
    def owner(self, directory):
        return SimpleNamespace(directory=directory, expected={"git": "fixture", "image": "fixture"},
                               args=SimpleNamespace(adb="adb"), checks=[])

    def device(self, original):
        class Device:
            current = original
            writes = []
            wakes = 0
            def screen_timeout_ms(self):
                return self.current
            def set_screen_timeout_ms(self, value):
                self.writes.append(value)
                self.current = value
                return value
            def wake(self):
                self.wakes += 1
        return Device()

    def test_never_timeout_is_preserved_and_owned_before_wake_without_a_write(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            runner, device = self.owner(directory), self.device(2_147_483_647)
            subject._prepare_awake(runner, device, SimpleNamespace(serial="fixture", boot_id="boot"),
                                    backend="observer", observer_sha256="a"*64)
            saved = subject._load(directory/subject.AWAKE_FILE)
            self.assertEqual(saved["intended_timeout_ms"], 2_147_483_647)
            self.assertFalse(device.writes)
            self.assertEqual(device.wakes, 1)
            with patch("android.AndroidDevice.select", return_value=device):
                self.assertEqual(subject.restore_android(runner), "verified")
            self.assertFalse(device.writes)

    def test_short_timeout_has_write_intent_before_mutation_and_exact_restoration(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            runner, device = self.owner(directory), self.device(60_000)
            original_set = device.set_screen_timeout_ms
            def set_after_intent(value):
                saved = subject._load(directory/subject.AWAKE_FILE)
                self.assertEqual(saved["original_timeout_ms"], 60_000)
                self.assertEqual(saved["intended_timeout_ms"], 1_800_000)
                return original_set(value)
            device.set_screen_timeout_ms = set_after_intent
            subject._prepare_awake(runner, device, SimpleNamespace(serial="fixture", boot_id="boot"),
                                    backend="observer", observer_sha256="a"*64)
            with patch("android.AndroidDevice.select", return_value=device):
                subject.restore_android(runner)
            self.assertEqual(device.writes, [1_800_000, 60_000])
            self.assertEqual(device.current, 60_000)

    def test_unowned_timeout_is_not_overwritten(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            runner, device = self.owner(directory), self.device(60_000)
            subject._prepare_awake(runner, device, SimpleNamespace(serial="fixture", boot_id="boot"),
                                    backend="observer", observer_sha256="a"*64)
            device.current = 90_000
            with patch("android.AndroidDevice.select", return_value=device):
                with self.assertRaises(subject.Incomplete):
                    subject.restore_android(runner)
            self.assertEqual(device.writes, [1_800_000])

    def test_app_failure_does_not_prevent_independent_timeout_restoration(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory/subject.RECOVERY_FILE).write_text("{}")
            runner, device = self.owner(directory), self.device(60_000)
            subject._prepare_awake(runner, device, SimpleNamespace(serial="fixture", boot_id="boot"),
                                    backend="observer", observer_sha256="a"*64)
            with patch("android.AndroidDevice.select", return_value=device):
                with self.assertRaises(subject.Incomplete):
                    subject.restore_android(runner)
            self.assertEqual(device.current, 60_000)


class ReadRetryTests(unittest.TestCase):
    def test_transient_hierarchy_read_retries_only_reads_under_the_original_deadline(self):
        from android import AndroidObservationTransient
        with tempfile.TemporaryDirectory() as temporary:
            class Driver:
                directory = Path(temporary)
                session_id, boot_id = "run-one", "boot-one"
                observations, observation_errors, deadlines = [], [], []
                def observe(self, label, *, deadline_ns):
                    self.deadlines.append(deadline_ns)
                    if len(self.deadlines) == 1:
                        raise AndroidObservationTransient("root_unavailable")
                    row = observation("fresh", time.monotonic_ns(), connected=True)
                    row.update(package=subject.PACKAGE, foreground_activity=subject.PACKAGE+"/.V1Screen")
                    self.observations.append(row)
                    return row
            driver = Driver()
            runner = SimpleNamespace(pump=lambda: None, replay=None)
            result = subject._wait_app(runner, driver, {"connected": True},
                                      start_ns=time.monotonic_ns(), label="connection", seconds=.2)
            self.assertEqual(result["result"], "PASS")
            self.assertEqual(len(driver.observations), 1)
            self.assertEqual(driver.observation_errors[0]["code"], "root_unavailable")
            self.assertEqual(len(set(driver.deadlines)), 1)

    def test_nontransient_observer_failure_is_not_retried(self):
        from android import AndroidError
        class Driver:
            observations = []
            calls = 0
            def observe(self, label, *, deadline_ns):
                self.calls += 1
                raise AndroidError("observer identity changed")
        driver = Driver()
        with self.assertRaises(AndroidError):
            subject._wait_app(SimpleNamespace(pump=lambda: None, replay=None), driver,
                              {"connected": True}, start_ns=time.monotonic_ns(), label="connection")
        self.assertEqual(driver.calls, 1)

    def test_insufficient_final_read_budget_preserves_completed_reads_and_actual_coverage(self):
        from android import AndroidObservationDeadline
        for after_deadline, expected_status in ((False, "INCOMPLETE"), (True, "FAIL")):
            with self.subTest(after_deadline=after_deadline), tempfile.TemporaryDirectory() as temporary:
                class Clock:
                    now = NS
                clock = Clock()
                class Driver:
                    directory = Path(temporary)
                    session_id, boot_id = "run-one", "boot-one"
                    observations, observation_errors, deadlines = [], [], []
                    def observe(self, label, *, deadline_ns):
                        self.deadlines.append(deadline_ns)
                        if len(self.deadlines) == 2:
                            clock.now = NS+(110_000_000 if after_deadline else 80_000_000)
                            exhausted = AndroidObservationDeadline("insufficient_observer_budget")
                            exhausted.observation_retries = ({"code": "root_unavailable",
                                "host_start_ns": NS+21_000_000, "host_end_ns": NS+22_000_000},)
                            raise exhausted
                        row = observation("completed_wrong", NS+5_000_000, mode="L")
                        row.update(package=subject.PACKAGE, foreground_activity=subject.PACKAGE+"/.V1Screen")
                        self.observations.append(row)
                        clock.now = NS+20_000_000
                        return row
                driver = Driver()
                error = subject.BehaviorFailure if after_deadline else subject.Incomplete
                with patch.object(subject.time, "monotonic_ns", side_effect=lambda: clock.now):
                    with self.assertRaises(error):
                        subject._wait_app(SimpleNamespace(pump=lambda: None, replay=None), driver,
                                          {"mode": "A"}, start_ns=NS, label="mode_changed", seconds=.1)
                result = driver.wait_results[0]
                self.assertEqual(result["result"], expected_status)
                self.assertEqual(result["wrong_complete_observations"][0]["fields"]["mode"], "L")
                self.assertEqual(driver.observation_errors[0]["code"], "insufficient_observer_budget")
                self.assertFalse(driver.observation_errors[0]["retry"])
                self.assertEqual(driver.observation_errors[0]["observation_retries"][0]["code"], "root_unavailable")
                self.assertEqual(driver.deadlines, [NS+100_000_000, NS+100_000_000])
                self.assertEqual(len(driver.observations), 1)


class BluetoothGlyphTests(unittest.TestCase):
    def image(self, color=(240, 20, 10), *, square=False, partial=False):
        import numpy as np
        from PIL import Image, ImageDraw
        # Independent vector drawing at the existing camera reference pose.
        glyph = Image.new("RGB", (22, 34))
        draw = ImageDraw.Draw(glyph)
        if square:
            draw.rectangle((1,1,20,32), fill=color)
        else:
            draw.line(((11,1),(19,9),(11,17),(19,25),(11,32)), fill=color, width=4)
            draw.line(((11,1),(11,32)), fill=color, width=3)
            draw.line(((3,9),(11,17),(3,25)), fill=color, width=4)
        if partial:
            draw.rectangle((0,21,22,34), fill=(0,0,0))
        image = np.zeros((720,1280,3), dtype=np.uint8)
        image[411:445,273:295] = np.asarray(glyph)
        return image

    def registration(self):
        from read_replay_fields import READER_REFERENCE_CROP
        return {"result": "PASS", "transform": {"kind": "dynamic_similarity",
                "crop_fractions": list(READER_REFERENCE_CROP)}}

    def test_complete_bind_rune_reads_actual_hue_without_expected_state(self):
        for color, expected in (((240,20,10), "red"), ((10,235,10), "green"), ((20,30,235), "blue")):
            with self.subTest(expected=expected):
                result = subject.observe_ble_badge(self.image(color), self.registration())
                self.assertEqual(result["state"], "readable")
                self.assertEqual(result["color"], expected)

    def test_solid_patch_or_partial_icon_cannot_replace_complete_glyph(self):
        for image in (self.image(square=True), self.image(partial=True)):
            result = subject.observe_ble_badge(image, self.registration())
            self.assertEqual(result["state"], "unreadable")

    def test_black_frame_or_gray_unknown_hue_cannot_prove_connection(self):
        import numpy as np
        for image in (np.zeros((720,1280,3), dtype=np.uint8), self.image((140,140,140))):
            self.assertEqual(subject.observe_ble_badge(image, self.registration())["state"], "unreadable")

    def test_existing_camera_registration_applies_to_glyph_reading(self):
        from test_read_replay_fields import ReadReplayFieldsTest
        moved, registration = ReadReplayFieldsTest.camera_pose(self.image(), dx=60, dy=40)
        self.assertEqual(subject.observe_ble_badge(moved, registration)["color"], "red")
        self.assertEqual(subject.observe_ble_badge(moved, registration)["state"], "readable")


class MutedPixelTests(unittest.TestCase):
    def image(self, *, band="Ka", direction="FRONT", text="MUTED", badge=True, color=(110,110,110)):
        import numpy as np
        from PIL import Image, ImageDraw
        # Test inputs use public shipping glyph data, independently placed at
        # the registered pose; no captured image is a test asset.
        canvas = Image.new("RGB", (1280,720))
        draw = ImageDraw.Draw(canvas)
        if badge:
            draw.rounded_rectangle((556,189,729,229), radius=8, fill=(110,110,110))
            mask = Image.fromarray(subject._muted_source_mask("badge:"+text).astype(np.uint8)*255)
            canvas.paste((0,0,0), (595,197), mask.resize((94,22), Image.Resampling.BILINEAR))
        positions = {"Ka": (332,259,86,54), "K": (332,329,47,54), "X": (332,397,47,54)}
        x,y,w,h = positions[band]
        mask = Image.fromarray(subject._muted_source_mask(band).astype(np.uint8)*255)
        canvas.paste(color, (x,y), mask.resize((w,h), Image.Resampling.BILINEAR))
        positions = {"FRONT": (998,188,178,114), "SIDE": (998,307,178,60), "REAR": (998,365,178,52)}
        x,y,w,h = positions[direction]
        mask = Image.fromarray(subject._muted_source_mask(direction).astype(np.uint8)*255)
        canvas.paste(color, (x,y), mask.resize((w,h), Image.Resampling.BILINEAR))
        return np.asarray(canvas)

    def test_whole_badge_band_and_arrow_decode_actual_muted_identity(self):
        for band in ("Ka", "K", "X"):
            for direction in ("FRONT", "SIDE", "REAR"):
                with self.subTest(band=band, direction=direction):
                    result = subject.observe_muted_primary(self.image(band=band, direction=direction))
                    self.assertEqual(result["state"], "readable")
                    self.assertEqual(result["badge"]["text"], "MUTED")
                    self.assertEqual(result["band"], band.lower())
                    self.assertEqual(result["direction"], direction)

    def test_badge_glyphs_share_the_observed_word_scale(self):
        import numpy as np
        from PIL import Image

        width, height = 93, 22
        left, right, names, bank, _ = subject._badge_character_bank(width, height)[-1]
        for word in ("MUTED", "MUTEO"):
            with self.subTest(word=word):
                glyphs = subject._muted_source_mask("badge:" + word).astype(np.uint8) * 255
                canvas = Image.fromarray(glyphs).resize((width, height), Image.Resampling.BILINEAR)
                expected = np.asarray(canvas)[:, left:right] >= 100
                np.testing.assert_array_equal(bank[names.index(word[-1])], expected)

    def test_one_wrong_badge_letter_cannot_be_replaced_by_four_correct_letters(self):
        for text in ("MUTER", "MUTEO", "MOTED", "NUTED", "MUTCD"):
            with self.subTest(text=text):
                result = subject.observe_muted_primary(self.image(text=text))
                self.assertNotEqual(result["badge"]["state"], "readable")
                self.assertEqual(result["state"], "unreadable")

    def font_pair(self, text, width=86, height=54):
        import numpy as np
        from PIL import Image

        image = self.image().copy()
        image[247:323,315:430] = 0
        source = (subject._muted_source_mask("lattice:0:"+text[0])
                  | subject._muted_source_mask("lattice:1:"+text[1]))
        ink = np.asarray(Image.fromarray(source.astype(np.uint8)*255).resize(
            (width,height),Image.Resampling.BILINEAR))
        image[259:259+height,332:332+width] = (ink[:,:,None].astype(float)*110/255).astype(np.uint8)
        return image

    def test_two_letter_band_keeps_source_baseline_and_cells_across_ink_fringe_changes(self):
        for width in range(84,88):
            for fringe in (False,True):
                with self.subTest(width=width,fringe=fringe):
                    image = self.font_pair("Ka",width)
                    if fringe:
                        # Remove a sparse antialiased outer column, retaining
                        # the fixed ROI and all interior strokes of both glyphs.
                        image[259:313,332+width-1] = 0
                    result = subject.observe_muted_primary(image)
                    candidate = next(row for row in result["band_candidates"] if row["kind"] == "Ka")
                    self.assertEqual(result["band"],"ka")
                    self.assertEqual(candidate["decoded_text"],"Ka")
                    self.assertGreaterEqual(candidate["score"],.87)
                    self.assertGreaterEqual(min(candidate["component_scores"]),.87)

    def test_two_letter_band_rejects_wrong_missing_partial_blank_or_solid_glyphs(self):
        for width in range(84,88):
            for text in ("Ko","Ku","Kx","Ke","Xa","Na"):
                with self.subTest(width=width,text=text):
                    self.assertEqual(subject.observe_muted_primary(self.font_pair(text,width))["state"],"unreadable")
        for rectangle in ((382,259,420,315),(332,259,379,315),(382,259,420,286),
                          (382,286,420,315),(332,259,420,315)):
            image = self.font_pair("Ka")
            x0,y0,x1,y1 = rectangle
            image[y0:y1,x0:x1] = 0
            self.assertEqual(subject.observe_muted_primary(image)["state"],"unreadable")
        image = self.font_pair("Ka")
        image[259:314,332:419] = 110
        self.assertEqual(subject.observe_muted_primary(image)["state"],"unreadable")

    def test_badge_envelope_keeps_character_pitch_when_ink_fringe_changes(self):
        bounds = []
        for right_edge, bottom_edge in ((False,False), (True,False), (False,True), (True,True)):
            with self.subTest(right_edge=right_edge, bottom_edge=bottom_edge):
                image = self.image().copy()
                if right_edge:
                    image[207,689] = 0
                if bottom_edge:
                    image[219,600] = 0
                badge = subject.observe_muted_primary(image)["badge"]
                self.assertEqual(badge["state"], "readable")
                bounds.append(badge["text_bounds"])
        self.assertTrue(all(value == bounds[0] for value in bounds))

    def test_unrelated_dark_content_outside_the_font_field_cannot_hide_in_badge(self):
        image = self.image().copy()
        image[200:217,695:706] = 0
        badge = subject.observe_muted_primary(image)["badge"]
        self.assertEqual(badge["state"], "unreadable")
        self.assertGreater(badge["extra_dark_pixels"], 20)

    def test_blank_partial_solid_and_missing_components_cannot_prove_muted_content(self):
        import numpy as np
        controls = [np.zeros((720,1280,3), dtype=np.uint8), self.image(badge=False)]
        for region in ((315,247,430,323), (990,178,1195,309), (545,180,745,240)):
            x0,y0,x1,y1 = region
            for fill, partial in (((110,110,110), False), ((0,0,0), True)):
                image = self.image().copy()
                image[y0:(y0+y1)//2 if partial else y1,x0:x1] = fill
                controls.append(image)
        # A complete K cannot establish Ka, and a complete rear arrow cannot
        # establish front: their independently decoded values stay distinct.
        for image in controls:
            self.assertEqual(subject.observe_muted_primary(image)["state"], "unreadable")

    def test_muted_state_is_unknown_without_complete_badge_and_false_for_readable_unmuted_fields(self):
        registration = BluetoothGlyphTests().registration()
        gray = subject.observe_jbv1_primary(self.image(badge=False), registration)
        self.assertIsNone(gray["physical_muted"])
        normal = subject.observe_jbv1_primary(self.image(badge=False, color=(240,100,10)), registration)
        self.assertIs(normal["physical_muted"], False)
        muted = subject.observe_jbv1_primary(self.image(), registration)
        self.assertIs(muted["physical_muted"], True)


    def test_primary_observer_uses_one_identical_registration_without_mutating_pixels(self):
        import numpy as np
        import read_replay_fields as fields
        from behavior_encounter import observe_primary
        registration = BluetoothGlyphTests().registration()
        for rgb in (self.image(), self.image(badge=False, color=(240,100,10))):
            original = rgb.copy()
            pixels = fields.registered_pixels(rgb, registration)
            registered_original = pixels.copy()
            primary = observe_primary(rgb, registration)
            muted = subject.observe_muted_primary(pixels)
            physical = None
            if muted["state"] == "readable":
                primary.update(band=muted["band"], direction=muted["direction"])
                physical = True
            elif muted["badge"]["state"] == "absent" and primary["band"] is not None and primary["direction"] is not None:
                physical = False
            expected = {**primary, "physical_muted": physical, "muted_primary": muted,
                        "ble_badge": subject.observe_ble_badge(rgb, registration)}
            with patch.object(fields, "registered_pixels", wraps=fields.registered_pixels) as normalize:
                observed = subject.observe_jbv1_primary(rgb, registration)
            normalize.assert_called_once()
            self.assertEqual(observed, expected)
            self.assertEqual(subject.observe_registered_jbv1_primary(pixels), expected)
            np.testing.assert_array_equal(rgb, original)
            np.testing.assert_array_equal(pixels, registered_original)


class TransactionObservationTests(unittest.TestCase):
    def run_case(self, kind, *, muted=True, fresh=True, cleanup=False):
        from android import AndroidObservationDeadline
        if kind == "mode":
            before, sent, source_events, _ = ModeRoundTripTests().evidence()
            fields = {"mode": "A"}
        else:
            before, sent, source_events, _ = AppMuteRoundTripTests().evidence(muted)
            fields = {"screen": "volume", "app_muted": muted,
                      "main_volume": 0 if muted else 4, "mute_volume": 0}
        optimistic = observation("optimistic", 2*NS+11_000_000, **fields)
        optimistic["host_bounds_ns"][1] = 2*NS+25_000_000  # Returned packet occurs inside this capture.
        causal = observation("causal", 2*NS+30_000_000, **fields)

        class Clock:
            now = 2*NS+10_000_000
        clock = Clock()
        class Driver:
            session_id, boot_id = "run-one", "boot-one"
            def __init__(self, directory):
                self.directory = directory
                self.observations, self.observation_errors, self.deadlines = [], [], []
                self.post_input_reads = 0
                self.inputs = 0
            def observe(self, label, *, deadline_ns=None):
                if cleanup and self.inputs == 0:
                    self.observations.append(deepcopy(before))
                    return self.observations[-1]
                self.deadlines.append(deadline_ns)
                self.post_input_reads += 1
                if self.post_input_reads == 1:
                    row = deepcopy(optimistic)
                    clock.now = 2*NS+26_000_000
                elif fresh:
                    row = deepcopy(causal)
                    clock.now = 2*NS+41_000_000
                else:
                    clock.now = 2*NS+111_000_000
                    raise AndroidObservationDeadline("insufficient_observer_budget")
                self.observations.append(row)
                return row
            def semantic_click(self, label, selector, value=None):
                if not cleanup or self.inputs:
                    raise AssertionError("transaction repeated an input")
                self.inputs += 1
                row = deepcopy(before)
                row["source_id"] = "pre_input"
                row["host_bounds_ns"] = [NS+20_000_000, NS+30_000_000]
                self.observations.append(row)
                return sent

        class Replay:
            def __init__(self, driver):
                self.driver = driver
                self.events = [deepcopy(source_events[0])]
            def health_problem(self):
                if self.driver.post_input_reads and len(self.events) == 1:
                    self.events.append(deepcopy(source_events[1]))
                return ""

        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            driver = Driver(directory)
            replay = Replay(driver)
            runner = SimpleNamespace(pump=lambda: None, replay=replay)
            if kind == "mode":
                judge = lambda **window: subject.grade_detector_mode(before, sent, replay.events,
                    driver.observations, mode="A", **window)
            else:
                judge = lambda **window: subject.grade_app_mute(before, sent, replay.events,
                    driver.observations, muted=muted, original_model=AppMuteRoundTripTests.model, **window)
            with patch.object(subject.time, "monotonic_ns", side_effect=lambda: clock.now):
                if cleanup:
                    recovery = directory/subject.RECOVERY_FILE
                    subject.atomic_json(recovery, {"app_mute_intents": [True], "app_mute_restoration": "required"})
                    subject._restore_live_app_mute(runner, driver, recovery, AppMuteRoundTripTests.model)
                    result = subject._load(recovery)["app_mute_restored_evidence"]["round_trip"]
                    self.assertEqual(subject._load(recovery)["app_mute_restoration"], "verified")
                else:
                    result = subject._wait_transaction(runner, driver, sent, judge, label=kind, seconds=.1)
            return result, driver, replay

    def test_optimistic_ui_requires_another_wholly_post_feedback_capture(self):
        for kind, muted in (("mode", True), ("app_mute", True), ("app_mute", False)):
            with self.subTest(kind=kind, muted=muted):
                result, driver, replay = self.run_case(kind, muted=muted)
                self.assertEqual(result["result"], "PASS")
                self.assertEqual(driver.post_input_reads, 2)
                self.assertEqual(driver.deadlines, [2*NS+110_000_000]*2)
                self.assertEqual([row["source_id"] for row in driver.observations], ["optimistic", "causal"])
                self.assertEqual(len([event for event in replay.events if event["state"] == "detector_command"]), 1)
                self.assertEqual(driver.inputs, 0)

    def test_optimistic_ui_alone_never_passes_even_with_correct_returned_packet(self):
        for kind in ("mode", "app_mute"):
            result, driver, _ = self.run_case(kind, fresh=False)
            self.assertEqual(result["result"], "INCOMPLETE")
            self.assertEqual(len(driver.observations), 1)
            self.assertEqual(driver.deadlines, [2*NS+110_000_000]*2)

    def test_live_cleanup_off_uses_same_causal_loop_and_sends_only_one_input(self):
        result, driver, _ = self.run_case("app_mute", muted=False, cleanup=True)
        self.assertEqual(result["result"], "PASS")
        self.assertEqual(driver.inputs, 1)
        self.assertEqual(driver.post_input_reads, 2)
        self.assertEqual(driver.deadlines, [47*NS+10_000_000]*2)


class NavigationObservationTests(unittest.TestCase):
    def run_case(self, *, cleanup=False, arrives=True):
        from android import AndroidObservationDeadline
        class Clock:
            now = 2*NS+10_000_000
        clock = Clock()
        def captured(start, fields):
            ui = snapshot(start)
            ui.foreground_activity = subject.PACKAGE+"/.V1Screen"
            ui.fields = fields
            return ui
        resting = {"screen": "v1", "connected": True}
        volume = {"screen": "volume", "app_muted": False, "main_volume": 4, "mute_volume": 0}
        class Device:
            observation_backend = "observer"
            inputs = 0
            reads = 0
            deadlines = []
            def semantic_click(self, selector):
                self.inputs += 1
                if self.inputs != 1:
                    raise AssertionError("navigation repeated input")
                return SimpleNamespace(snapshot=captured(NS+20_000_000, resting),
                    node=SimpleNamespace(resource_id=subject.PACKAGE+":id/audioButton", text="",
                                         content_desc="", bounds=(0,0,40,40)),
                    host_start_ns=2*NS, host_end_ns=2*NS+10_000_000, input_method="semantic_click",
                    control_receipt={"response_admitted": True, "action_attempted": True, "accepted": True})
            def snapshot(self, *, deadline_ns=None):
                if cleanup and not self.inputs:
                    return captured(NS, resting)
                self.deadlines.append(deadline_ns)
                self.reads += 1
                if self.reads == 1:
                    clock.now = 2*NS+30_000_000
                    return captured(2*NS+20_000_000, resting)
                if arrives:
                    clock.now = 2*NS+50_000_000
                    return captured(2*NS+40_000_000, volume)
                clock.now = deadline_ns-100_000_000
                raise AndroidObservationDeadline("insufficient_observer_budget")
            def tap(self, selector):
                raise AssertionError("navigation fell back to a gesture")
        device = Device()
        runner = SimpleNamespace(pump=lambda: None, replay=None)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            driver = subject.Jbv1Driver(device, directory/"android", session_id="run-one",
                package=subject.PACKAGE, read_fields=lambda ui: ui.fields)
            with patch.object(subject.time, "monotonic_ns", side_effect=lambda: clock.now):
                if cleanup:
                    recovery = directory/subject.RECOVERY_FILE
                    subject.atomic_json(recovery, {"app_mute_intents": [True], "app_mute_restoration": "required"})
                    subject._restore_live_app_mute(runner, driver, recovery, AppMuteRoundTripTests.model)
                    self.assertEqual(subject._load(recovery)["app_mute_restoration"], "verified")
                else:
                    sent = driver.semantic_click("open_volume", subject._selector("audioButton", clickable=True))
                    try:
                        subject._wait_navigation(runner, driver, sent,
                            {"screen": "volume", "app_muted": False}, label="original_volume_dialog")
                    except subject.Incomplete:
                        if arrives:
                            raise
            return driver.wait_results[-1], device

    def test_volume_panel_transition_is_observed_after_one_semantic_click(self):
        for cleanup in (False, True):
            with self.subTest(cleanup=cleanup):
                result, device = self.run_case(cleanup=cleanup)
                self.assertEqual(result["result"], "PASS")
                self.assertEqual(result["witness"]["fields"]["screen"], "volume")
                self.assertEqual(device.inputs, 1)
                self.assertEqual(device.reads, 2)
                self.assertEqual(device.deadlines, [47*NS+10_000_000]*2)

    def test_missing_volume_panel_does_not_repeat_click_or_extend_deadline(self):
        result, device = self.run_case(arrives=False)
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(device.inputs, 1)
        self.assertEqual(device.reads, 2)
        self.assertEqual(device.deadlines, [47*NS+10_000_000]*2)


class PhysicalStageContractTests(unittest.TestCase):
    def evidence(self):
        events = [event for index in range(7) for event in phase_events(index, (index*100+1)*NS)]
        windows = ((2,3), (4,5), (102,103), (105,106), (108,109), (202,203),
                   (302,303), (402,403), (404,405), (406,407), (502,503), (602,603))
        stages = [{"name": name, "phase_index": phase, "window_ns": [start*NS,end*NS]}
                  for (name, phase), (start, end) in zip(subject.STAGE_PHASES, windows)]
        checks, observations = [], []
        for muted, when in ((True, 104*NS), (False, 107*NS)):
            sent = {**action("app_mute", muted), "host_bounds_ns": [when,when+10_000_000]}
            feedback = returned_display(when+20_000_000, False)
            packet = bytearray.fromhex(feedback["payloadHex"])
            packet[12] = 0 if muted else 0x40
            packet[-2] = sum(packet[:-2]) % 256
            feedback["payloadHex"] = packet.hex().upper()
            witness = observation("muted" if muted else "unmuted", when+30_000_000,
                                  app_muted=muted, main_volume=0 if muted else 4, mute_volume=0)
            observations.append(witness)
            events.append(feedback)
            checks.append({"check": "jbv1_mute_on" if muted else "jbv1_mute_off", "result": "PASS",
                "action": sent, "returned_volume_feedback": {"event": feedback},
                "app_readback": {"result": "PASS", "witness": witness}})
        return {"stages": stages, "checks": checks, "android_observations": observations}, events

    def test_prescribed_phases_and_post_feedback_camera_windows_are_admitted(self):
        proof, events = self.evidence()
        phases = subject._validate_stage_contract(proof, events)
        self.assertEqual(phases[3]["expected"]["frequency"], "34.850")
        self.assertEqual(len(phases), 7)

    def test_live_stage_cannot_be_relabelled_as_an_idle_or_repeated_ka_phase(self):
        for stage_index, wrong_phase in ((2, 0), (6, 1)):
            proof, events = self.evidence()
            proof["stages"][stage_index]["phase_index"] = wrong_phase
            with self.assertRaises(subject.Incomplete):
                subject._validate_stage_contract(proof, events)

    def test_camera_window_cannot_cross_the_next_actual_phase_request(self):
        proof, events = self.evidence()
        proof["stages"][4]["window_ns"] = [200*NS+500_000_000,201*NS+500_000_000]
        with self.assertRaises(subject.Incomplete):
            subject._validate_stage_contract(proof, events)

    def test_muted_camera_window_must_follow_causal_ui_and_precede_unmute_input(self):
        for window in ([103*NS,104*NS], [106*NS+500_000_000,107*NS+500_000_000]):
            proof, events = self.evidence()
            proof["stages"][3]["window_ns"] = window
            with self.assertRaises(subject.Incomplete):
                subject._validate_stage_contract(proof, events)

    def test_unretained_feedback_or_optimistic_ui_cannot_authorize_camera_scope(self):
        proof, events = self.evidence()
        events.remove(proof["checks"][0]["returned_volume_feedback"]["event"])
        with self.assertRaises(subject.Incomplete):
            subject._validate_stage_contract(proof, events)
        proof, events = self.evidence()
        proof["checks"][0]["app_readback"]["witness"]["host_bounds_ns"] = [104*NS,104*NS+30_000_000]
        with self.assertRaises(subject.Incomplete):
            subject._validate_stage_contract(proof, events)

    def test_analyzer_requires_independently_read_physical_mute_state(self):
        import hashlib
        fixture = MutedPixelTests()
        registration = BluetoothGlyphTests().registration()
        for variant, wanted in (("muted", "PASS"), ("unmuted", "FAIL"), ("missing_badge", "INCOMPLETE")):
            with self.subTest(variant=variant), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                (directory/"jbv1/replay").mkdir(parents=True)
                proof, events = self.evidence()
                proof.update(identity={"git": "fixture", "image": "fixture"}, collection_completed=True)
                replay_path = directory/"jbv1/replay/behavior_replay_result.json"
                subject.atomic_json(replay_path, {"lifecycle_completed": True, "events": events})
                proof["replay_sha256"] = hashlib.sha256(replay_path.read_bytes()).hexdigest()
                subject.atomic_json(directory/"jbv1/round-trip.json", proof)
                subject.atomic_json(directory/"observations.json", {"identity": proof["identity"], "capture_completed": True})
                stages = {tuple(stage["window_ns"]): stage for stage in proof["stages"]}
                class Frames:
                    def __init__(self, camera):
                        pass
                    def native_observations(self, start, end, observe):
                        stage = stages[(start,end)]
                        active = stage["phase_index"] in (1,3,5)
                        image = fixture.image(badge=False, color=(240,100,10))
                        if stage["name"] == "ka_muted":
                            image = (fixture.image() if variant == "muted" else
                                     fixture.image(badge=False) if variant == "missing_badge" else image)
                        decoded = observe(image, registration)
                        frequency = "34.850" if stage["phase_index"] == 3 else "34.700"
                        decoded.update(frequency=frequency if active else None,
                            primary_frequency=frequency if active else None, counter="1" if active else None,
                            guards={"counter": 200, "status": 200},
                            activity={name: 0 for name in ("frequency_vertical", "main_bars", "card0", "card1", "arrows")},
                            frequency_grid=[1.]*120,
                            ble_badge={"state": "readable", "color": "red" if stage["name"] in
                                       ("before_phone", "disconnected_idle") else "green"})
                        return [{**decoded, "host_monotonic_ns": start+index*5_000_000,
                                 "frame_seq": index} for index in range(3)]
                report = subject.analyze_round_trip(directory, frames_factory=Frames)[0]
                muted_state = next(state for state in report["states"] if state["name"] == "ka_muted")
                self.assertEqual(muted_state["result"], wanted)


class SemanticControlReceiptTests(unittest.TestCase):
    def device(self, receipt=None, *, error=None, backend="observer"):
        before = snapshot(NS)
        node = SimpleNamespace(resource_id="example.jbv1:id/tvStatus", text="1", content_desc="", bounds=(0,0,40,40))
        class Device:
            observation_backend = backend
            inputs = 0
            def control(self, selector, input_method):
                self.inputs += 1
                if error is not None:
                    error.snapshot, error.node = before, node
                    raise error
                return SimpleNamespace(snapshot=before, node=node, host_start_ns=2*NS, host_end_ns=2*NS+10_000_000,
                    input_method=input_method, control_receipt=receipt, observation_retries=())
            def semantic_long_click(self, selector):
                return self.control(selector, "semantic_long_click")
            def semantic_click(self, selector):
                return self.control(selector, "semantic_click")
            def tap(self, *args, **kwargs):
                raise AssertionError("semantic action fell back to a gesture")
            def long_press(self, *args, **kwargs):
                raise AssertionError("semantic action fell back to a gesture")
        return Device()

    def driver(self, device, directory, *, bad_reader=False):
        def read(ui):
            if bad_reader:
                raise subject.Incomplete("ambiguous synthetic UI")
            return {"mode": "L", "counter": "1"}
        return subject.Jbv1Driver(device, directory/"android", session_id="run-one",
                                   package="example.jbv1", read_fields=read)

    def test_explicit_semantic_method_and_accepted_controller_receipt_are_retained(self):
        receipt = {"response_admitted": True, "action_attempted": True, "accepted": True, "request": "fixture"}
        for method in ("semantic_long_click", "semantic_click"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                device = self.device(receipt)
                driver = self.driver(device, directory)
                action = getattr(driver, method)("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertEqual(device.inputs, 1)
                self.assertEqual(action["input_method"], method)
                self.assertEqual(action["control_receipt"], receipt)
                self.assertEqual(subject._load(driver.directory/"action-00001.json")["control_receipt"], receipt)

    def test_settings_slider_and_scroll_arguments_are_delivered_once_and_recorded(self):
        receipt = {"response_admitted":True,"action_attempted":True,"accepted":True}
        for method,arguments,expected in (
            ("semantic_click",{"clickable_ancestor":True,"expected_checked":False},
             {"clickable_ancestor":True,"expected_checked":False}),
            ("semantic_click",{"checkable_target":True,"expected_checked":False},
             {"checkable_target":True,"expected_checked":False}),
            ("semantic_long_click",{"clickable_ancestor":True},{"clickable_ancestor":True}),
            ("semantic_click",{"context":("prompt","ok","cancel")},
             {"context":("prompt","ok","cancel")}),
            ("validated_touch",{"expected_checked":False,"context":("title","first","second")},
             {"expected_checked":False,"context":("title","first","second")}),
            ("validated_window_touch",{"context":("focused_app","frequency")},
             {"context":("focused_app","frequency")}),
            ("validated_area_double_tap",{"context":("version","generation")},
             {"context":("version","generation")}),
            ("semantic_set_progress",{"value":9},{"value":9}),
            ("semantic_scroll",{"direction":"forward"},{"direction":"forward"}),
        ):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as temporary:
                device = self.device(receipt)
                calls = []
                receipt_method = "semantic_scroll_forward" if method == "semantic_scroll" else method
                def invoke(selector,**parameters):
                    calls.append(parameters)
                    return device.control(selector,receipt_method)
                setattr(device,method,invoke)
                driver = self.driver(device,Path(temporary))
                result = getattr(driver,method)("setting",SimpleNamespace(package="example.jbv1"),**arguments)
                self.assertEqual(calls,[expected])
                self.assertEqual(device.inputs,1)
                self.assertEqual(result["input_method"],receipt_method)
                self.assertEqual(subject._load(driver.directory/"action-00001.json")["control_receipt"],receipt)

    def test_invalid_observer_ui_is_retained_without_becoming_a_semantic_observation(self):
        import json
        with tempfile.TemporaryDirectory() as temporary:
            error = RuntimeError("invalid hierarchy")
            error.raw_xml = '<hierarchy><node bounds="[1,4][2,3]"/></hierarchy>'
            error.raw_observer_response = "original instrumentation response"
            error.observation_receipt = {"request":"fresh","ui_admitted":False}
            device = self.device()
            def reject(): raise error
            device.snapshot = reject
            driver = self.driver(device,Path(temporary))
            with self.assertRaises(RuntimeError) as caught:
                driver.observe("settings")
            self.assertIs(caught.exception,error)
            record = json.loads((driver.directory/"observation-error-00001.json").read_text())
            self.assertFalse(record["ui_admitted"])
            self.assertEqual((driver.directory/record["raw_xml"]["path"]).read_text(),error.raw_xml)
            self.assertEqual(driver.observations,[])

    def test_popup_observation_error_before_dispatch_is_retained_without_an_action(self):
        with tempfile.TemporaryDirectory() as temporary:
            error=RuntimeError("popup changed before input")
            error.raw_xml='<hierarchy/>'
            error.raw_popup_xml='<popup state="incomplete"/>'
            error.raw_popup_observer_response='actual failed popup observation'
            error.observation_receipt={"request":"original","input_sent":False}
            device=self.device()
            def reject(*args,**kwargs):raise error
            device.validated_window_touch=reject
            driver=self.driver(device,Path(temporary))
            with self.assertRaises(RuntimeError) as caught:
                driver.validated_window_touch("soft_mute",SimpleNamespace(package="example.jbv1"),context=())
            self.assertIs(caught.exception,error)
            self.assertEqual(driver.actions,[])
            self.assertEqual(driver.observations,[])
            saved=subject._load(driver.directory/'popup-observation-error-00001.json')
            self.assertFalse(saved['input_attempted'])
            self.assertFalse(saved['ui_admitted'])
            self.assertEqual((driver.directory/saved['raw_popup_xml']['path']).read_text(),error.raw_popup_xml)
            self.assertEqual((driver.directory/saved['raw_popup_observer_response']['path']).read_text(),
                             error.raw_popup_observer_response)
            self.assertEqual(device.inputs,0)

    def test_rejected_unattempted_or_unadmitted_result_is_retained_and_never_retried(self):
        for method, field in ((method, field) for method in ("semantic_click", "semantic_long_click")
                              for field in ("accepted", "action_attempted", "response_admitted")):
            with self.subTest(method=method, field=field), tempfile.TemporaryDirectory() as temporary:
                receipt = {"response_admitted": True, "action_attempted": True, "accepted": True}
                receipt[field] = False
                device = self.device(receipt)
                driver = self.driver(device, Path(temporary))
                with self.assertRaises(subject.Incomplete):
                    getattr(driver, method)("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertEqual(device.inputs, 1)
                self.assertEqual(subject._load(driver.directory/"action-00001.json")["control_receipt"], receipt)

    def test_uiautomator_backend_cannot_silently_use_gesture_input(self):
        for method in ("semantic_click", "semantic_long_click"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as temporary:
                device = self.device(backend="uiautomator")
                driver = self.driver(device, Path(temporary))
                with self.assertRaises(subject.Incomplete):
                    getattr(driver, method)("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertEqual(device.inputs, 0)

    def test_accepted_input_receipt_survives_baseline_projection_failure(self):
        receipt = {"response_admitted": True, "action_attempted": True, "accepted": True, "request": "fixture"}
        for method in ("semantic_click", "semantic_long_click"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as temporary:
                device = self.device(receipt)
                driver = self.driver(device, Path(temporary), bad_reader=True)
                with self.assertRaisesRegex(subject.Incomplete, "ambiguous synthetic UI"):
                    getattr(driver, method)("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertEqual(device.inputs, 1)
                self.assertEqual(len(driver.actions), 1)
                self.assertEqual(driver.observations, [])
                record = subject._load(driver.directory/"action-00001.json")
                self.assertEqual(record["control_receipt"], receipt)
                self.assertEqual(record["input_method"], method)
                self.assertEqual(record["source_capture_error"], "Incomplete")
                self.assertIsNone(record["source_id"])
                raw = driver.directory/record["raw_source"]["path"]
                self.assertEqual(raw.read_text(), snapshot().raw_xml)
                import hashlib
                self.assertEqual(hashlib.sha256(raw.read_bytes()).hexdigest(),
                                 record["raw_source"]["sha256"])

    def test_uncertain_controller_response_is_durable_before_original_error_propagates(self):
        for bad_reader in (False, True):
            with self.subTest(bad_reader=bad_reader), tempfile.TemporaryDirectory() as temporary:
                error = RuntimeError("controller reply not admitted")
                error.code = "response_invalid"
                error.control_receipt = {"request": "host-request", "observer_apk_sha256": "a"*64,
                                         "response_admitted": False}
                error.host_start_ns, error.host_end_ns = 2*NS, 2*NS+10_000_000
                error.raw_control_response = "untrusted accepted=true with wrong request token"
                device = self.device(error=error)
                driver = self.driver(device, Path(temporary), bad_reader=bad_reader)
                with self.assertRaises(RuntimeError) as caught:
                    driver.semantic_long_click("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertIs(caught.exception, error)
                self.assertEqual(device.inputs, 1)
                record = subject._load(driver.directory/"action-00001.json")
                self.assertEqual(record["outcome"], "error")
                self.assertEqual(record["control_receipt"], error.control_receipt)
                self.assertNotIn("accepted", record["control_receipt"])
                raw = driver.directory/record["raw_control_response"]["path"]
                self.assertEqual(raw.read_text(), error.raw_control_response)
                if bad_reader:
                    self.assertEqual(record["source_capture_error"], "Incomplete")

    def test_error_attempt_and_original_baseline_are_durable_before_projection_runs(self):
        for method in ("semantic_click", "semantic_long_click"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as temporary:
                error = RuntimeError("controller reply not admitted")
                error.code = "response_invalid"
                error.control_receipt = {"request": "host-request", "response_admitted": False}
                error.host_start_ns, error.host_end_ns = 2*NS, 2*NS+10_000_000
                device = self.device(error=error)
                directory = Path(temporary)/"android"
                def read(ui):
                    durable = subject._load(directory/"action-00001.json")
                    self.assertEqual(durable["control_receipt"], error.control_receipt)
                    self.assertEqual((directory/durable["raw_source"]["path"]).read_text(), ui.raw_xml)
                    raise subject.Incomplete("ambiguous synthetic UI")
                driver = subject.Jbv1Driver(device, directory, session_id="run-one", package="example.jbv1",
                                           read_fields=read)
                with self.assertRaises(RuntimeError) as caught:
                    getattr(driver, method)("mode", SimpleNamespace(package="example.jbv1"), value="A")
                self.assertIs(caught.exception, error)
                self.assertEqual(device.inputs, 1)
                self.assertEqual(driver.actions[0]["source_capture_error"], "Incomplete")

    def test_uncertain_physical_holds_are_recorded_once_without_delivery_claim(self):
        for method,input_method in (("long_press","adb_long_press"),("area_long_press","adb_area_long_press")):
            with self.subTest(method=method),tempfile.TemporaryDirectory() as temporary:
                error=RuntimeError("ADB reply lost after dispatch")
                error.code="uncertain_"+input_method
                error.control_receipt={"receipt_kind":"adb_command","action_attempted":True,
                                       "command_completed":False,"transport_outcome":"uncertain","hold_ms":900}
                error.host_start_ns,error.host_end_ns=2*NS,2*NS+10_000_000
                error.raw_control_response="actual uncertain ADB outcome"
                device=self.device(error=error)
                calls=[]
                def hold(selector,*,duration_ms,context=()):
                    calls.append((duration_ms,context))
                    return device.control(selector,input_method)
                setattr(device,method,hold)
                driver=self.driver(device,Path(temporary))
                context=("generation","version") if method=="area_long_press" else ()
                with self.assertRaises(RuntimeError) as caught:
                    getattr(driver,method)("selected_hold",SimpleNamespace(package="example.jbv1"),value=False,
                                           **({"context":context} if context else {}))
                self.assertIs(caught.exception,error)
                self.assertEqual(calls,[(900,context)])
                self.assertEqual(device.inputs,1)
                record=subject._load(driver.directory/'action-00001.json')
                self.assertEqual(record['input_method'],input_method)
                self.assertEqual(record['control_receipt'],error.control_receipt)
                self.assertNotIn('accepted',record['control_receipt'])
                self.assertIs(record['value'],False)
                self.assertTrue((driver.directory/record['raw_source']['path']).is_file())



if __name__ == "__main__":
    unittest.main()
