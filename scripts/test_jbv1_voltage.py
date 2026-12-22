#!/usr/bin/env python3
"""Connector-voltage proof controls; no ADB or hardware calls."""
from copy import deepcopy
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from jbv1_voltage import PACKAGE, grade_voltage_round_trip, read_voltage_field
from behavior_state import Incomplete


def row(source, start, end, **fields):
    return {"session_id": "fixture-session", "boot_id": "fixture-boot", "package": PACKAGE,
            "foreground_activity": PACKAGE + "/.V1Screen", "source_id": source,
            "host_bounds_ns": [start, end], "ui_xml_sha256": "a" * 64,
            "fields": {"screen": "v1", **fields}, "field_errors": {}}


class VoltageTests(unittest.TestCase):
    def setUp(self):
        model = {"mainVolume": 4, "mutedVolume": 0, "savedMainVolume": 4, "savedMutedVolume": 0,
                 "mode": 56, "userBytes": [127, 255, 255, 255, 255, 255], "sweeps": [0, 1]}
        self.events = [{"state": "detector_command", "commandID": 1, "hostMonotonicNs": 100,
                        "commandSequence": 1, "transportGeneration": 0, "modelState": deepcopy(model)},
                       {"state": "detector_command", "commandID": 0x62, "hostMonotonicNs": 200,
                        "commandSequence": 2, "transportGeneration": 0, "modelState": deepcopy(model),
                        "accepted": True, "payloadHex": "", "commandHex": "AADAE66201CDAB"},
                       {"state": "notification_accepted", "characteristic": "B2CE",
                        "hostMonotonicNs": 300, "payloadHex": "AAD6EA63030D08E5AB"}]
        self.rows = [row("empty", 110, 150, v1_voltage_visible=False, v1_voltage=None, v1_voltage_text=""),
                     row("value", 400, 450, connected=True, v1_voltage_visible=True,
                         v1_voltage="13.8", v1_voltage_text="13.8V")]

    def grade(self):
        return grade_voltage_round_trip(self.events, self.rows)

    def test_actual_query_readonly_model_packet_and_changed_widget_pass(self):
        self.assertEqual(self.grade()["result"], "PASS")

    def repeated_query(self):
        second = deepcopy(self.events[1]); second.update(commandSequence=3, hostMonotonicNs=350)
        response = deepcopy(self.events[2]); response["hostMonotonicNs"] = 360
        self.events.extend((second, response))

    def test_fixed_value_readback_can_follow_a_later_poll_without_hiding_bad_packets(self):
        self.repeated_query()
        self.assertEqual(self.grade()["result"], "PASS")
        self.events[-1]["payloadHex"] = "AAD6EA63030D09E6AB"
        self.assertEqual(self.grade()["result"], "FAIL")

    def test_first_success_cannot_hide_later_state_mutation_or_missing_reply(self):
        self.repeated_query(); self.events[-2]["modelState"]["savedMainVolume"] = 5
        self.assertEqual(self.grade()["result"], "FAIL")
        self.setUp(); self.repeated_query(); self.events.pop(2)
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_every_supplied_query_is_checked_even_after_the_latest_widget_capture(self):
        self.repeated_query()
        self.events[-2]["hostMonotonicNs"] = 500
        self.events[-1]["hostMonotonicNs"] = 510
        self.assertEqual(self.grade()["result"], "PASS")
        self.events[-1]["payloadHex"] = "AAD6EA63030D09E6AB"
        self.assertEqual(self.grade()["result"], "FAIL")
        self.events.pop()
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_extra_later_malformed_wrong_channel_or_untimed_reply_cannot_hide_behind_success(self):
        for patch, wanted in (({"payloadHex": "AAD6EA63ZZ"}, "FAIL"),
                              ({"characteristic": "B4E0"}, "FAIL"),
                              ({"hostMonotonicNs": None}, "INCOMPLETE")):
            with self.subTest(patch=patch):
                self.setUp()
                extra = {**self.events[-1], "hostMonotonicNs": 350, **patch}
                self.events.append(extra)
                self.assertEqual(self.grade()["result"], wanted)

    def test_retirement_after_reply_and_generation_change_before_readback_cannot_pass(self):
        self.events.append({"state": "session_transport", "active": False, "observerHostMonotonicNs": 5000})
        self.assertEqual(self.grade()["result"], "INCOMPLETE")
        self.setUp()
        changed = deepcopy(self.events[0])
        changed.update(hostMonotonicNs=340, transportGeneration=1, commandSequence=3)
        self.events.append(changed)
        self.assertEqual(self.grade()["result"], "INCOMPLETE")
        query = deepcopy(self.events[1])
        query.update(hostMonotonicNs=350, transportGeneration=1, commandSequence=4)
        self.events.extend((query, {**self.events[2], "hostMonotonicNs": 360}))
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_timestamped_retirement_after_the_entire_cohort_does_not_rewrite_earlier_evidence(self):
        self.events.append({"state": "session_transport", "active": False, "hostMonotonicNs": 600})
        self.assertEqual(self.grade()["result"], "PASS")

    def test_hidden_cached_nonempty_or_missing_widget_is_not_an_empty_baseline(self):
        for text in ("13.8V", "13.9V", "--.-V", None):
            with self.subTest(text=text):
                self.setUp()
                self.rows[0]["fields"]["v1_voltage_text"] = text
                self.assertEqual(self.grade()["result"], "INCOMPLETE")
        self.setUp()
        self.rows[0]["fields"]["v1_voltage_visible"] = True
        self.assertEqual(self.grade()["result"], "PASS")

    def test_cached_value_or_main_screen_absence_cannot_confirm_response(self):
        for fields in ({"v1_voltage_visible": True, "v1_voltage": "13.8"},
                       {"screen": "main", "v1_voltage_visible": False}):
            with self.subTest(fields=fields):
                self.setUp(); self.rows[0]["fields"].update(fields)
                self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_absent_actual_query_or_response_is_incomplete(self):
        for index in (1, 2):
            with self.subTest(index=index):
                self.setUp(); self.events.pop(index)
                self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_wrong_or_corrupt_response_fails(self):
        for wire in ("AAD6EA63030D09E6AB", "AAD6EA63030D08E4AB"):
            with self.subTest(wire=wire):
                self.setUp(); self.events[-1]["payloadHex"] = wire
                self.assertEqual(self.grade()["result"], "FAIL")

    def test_rejected_foreign_or_extra_payload_query_fails(self):
        for patch in ({"accepted": False}, {"commandHex": "AAD0E66201C3AB"}, {"payloadHex": "01"}):
            with self.subTest(patch=patch):
                self.setUp(); self.events[1].update(patch)
                self.assertEqual(self.grade()["result"], "FAIL")

    def test_unrelated_current_saved_mode_or_user_state_change_fails(self):
        for key in ("mainVolume", "savedMainVolume", "mode", "userBytes", "sweeps"):
            with self.subTest(key=key):
                self.setUp(); self.events[1]["modelState"][key] = "changed"
                self.assertEqual(self.grade()["result"], "FAIL")

    def test_read_only_query_must_preserve_detector_field_types(self):
        for key, value in (("mainVolume", 4.0), ("mutedVolume", False), ("sweeps", [False, True])):
            with self.subTest(key=key):
                self.setUp()
                self.events[1]["modelState"][key] = value
                self.assertEqual(self.grade()["result"], "FAIL")

    def test_missing_baseline_model_or_changed_generation_is_incomplete(self):
        for patch in ({"modelState": {}}, {"transportGeneration": 1}):
            with self.subTest(patch=patch):
                self.setUp(); self.events[1].update(patch)
                self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_invalid_query_identity_order_or_unreadable_baseline_is_incomplete(self):
        for patch in ({"commandSequence": 0}, {"transportGeneration": -1}, {"commandSequence": 1}):
            with self.subTest(patch=patch):
                self.setUp(); self.events[1].update(patch)
                self.assertEqual(self.grade()["result"], "INCOMPLETE")
        self.setUp(); self.rows[0]["field_errors"]["v1_voltage"] = "unreadable"
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_wrong_fresh_widget_fails_and_partial_or_straddling_read_cannot_pass(self):
        self.rows[-1]["fields"]["v1_voltage"] = "13.9"
        self.assertEqual(self.grade()["result"], "FAIL")
        self.setUp(); self.rows[-1]["fields"]["v1_voltage"] = None
        self.assertEqual(self.grade()["result"], "INCOMPLETE")
        self.setUp(); self.rows[-1]["host_bounds_ns"] = [250, 350]
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_cross_session_ui_and_late_observed_retirement_cannot_pass(self):
        self.rows[-1]["session_id"] = "different"
        self.assertEqual(self.grade()["result"], "INCOMPLETE")
        self.setUp(); self.events.insert(2, {"state": "session_transport", "active": False,
                                          "observerHostMonotonicNs": 5000})
        self.assertEqual(self.grade()["result"], "INCOMPLETE")

    def test_only_v1_widget_is_read_with_original_text_and_visibility(self):
        def node(resource, text, visible=True):
            return SimpleNamespace(package=PACKAGE, resource_id=PACKAGE + ":id/" + resource,
                                   text=text, visible=visible)
        snapshot = SimpleNamespace(nodes=[node("tvDeviceBatteryInfo", "13.9V"), node("tvBattery", "13.8V")])
        self.assertEqual(read_voltage_field(snapshot), {"v1_voltage_visible": True, "v1_voltage": "13.8",
                                                       "v1_voltage_text": "13.8V"})
        snapshot.nodes[-1].visible = False
        self.assertEqual(read_voltage_field(snapshot), {"v1_voltage_visible": False, "v1_voltage": None,
                                                       "v1_voltage_text": "13.8V"})
        snapshot.nodes[-1].text = ""
        self.assertEqual(read_voltage_field(snapshot)["v1_voltage_text"], "")
        snapshot.nodes.append(node("tvBattery", "--.-V"))
        with self.assertRaisesRegex(Incomplete, "ambiguous"):
            read_voltage_field(snapshot)
        snapshot.nodes.pop(1)
        self.assertIsNone(read_voltage_field(snapshot)["v1_voltage"])
        snapshot.nodes.pop()
        self.assertIsNone(read_voltage_field(snapshot)["v1_voltage_text"])


if __name__ == "__main__":
    unittest.main()
