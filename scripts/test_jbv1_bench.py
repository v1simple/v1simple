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


class AndroidRestorationTests(unittest.TestCase):
    def saved(self):
        return {"schema": 1, "identity": {"git": "fixture", "image": "fixture"},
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
                        ("tvV1C", "GN2"), ("tvStatus", "L")])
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
        self.assertFalse(subject.read_v1_fields(ui)["has_alert"])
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
        for key, value in (("savedMainVolume", 0), ("mainVolume", 4)):
            evidence = list(self.evidence())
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
        """Exercise orchestration admission, actual grader, persistence and stop."""
        initial_device = AndroidRestorationTests().device()
        original_snapshot = initial_device.snapshot()
        initial_device.info = lambda: SimpleNamespace(serial="fixture-tablet", boot_id="boot-one",
                                                       android_release="15", sdk=35)
        initial_device.screen_timeout_ms = lambda: 2_147_483_647
        initial_device.wake = lambda: None

        class Replay:
            latest = None
            def __init__(self, executable, directory, scenario, authored):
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
                record = observation(str(len(self.observations)+1), now,
                                     connected=True, has_alert=live, mode=self.mode)
                if live:
                    record["fields"].update(counter="1", frequency="34.700", band="ka")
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
                args=SimpleNamespace(android_serial="fixture-tablet", adb="adb"), plan={}, replay=None,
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
            self.assertFalse(Replay.latest.finished)
            proof = subject._load(directory/"jbv1"/"round-trip.json")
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

    def test_one_wrong_badge_letter_cannot_be_replaced_by_four_correct_letters(self):
        for text in ("MUTER", "MUTEO", "MOTED", "NUTED", "MUTCD"):
            with self.subTest(text=text):
                result = subject.observe_muted_primary(self.image(text=text))
                self.assertNotEqual(result["badge"]["state"], "readable")
                self.assertEqual(result["state"], "unreadable")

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


if __name__ == "__main__":
    unittest.main()
