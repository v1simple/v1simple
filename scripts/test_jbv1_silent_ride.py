"""Stationary alert policy, switch restoration and source feedback regressions."""
from contextlib import ExitStack
from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent/"bench"))
from android import parse_ui
from behavior_state import Incomplete, atomic_json
import jbv1_alerts as alerts
import jbv1_silent_ride as policy
from test_jbv1_settings import node

P = alerts.PACKAGE


def snapshot(raw):
    raw = "<hierarchy>"+raw+"</hierarchy>"
    return SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw), foreground_activity=P+"/.V1Screen")


class SilentRideTests(unittest.TestCase):
    def test_fixed_zero_speed_uses_the_actual_stationary_switch(self):
        token = alerts.FIXED_STATIONARY.set(True)
        self.addCleanup(alerts.FIXED_STATIONARY.reset, token)
        for enabled in (True, False):
            settings = {"switches": {"Mute while stationary": enabled}}
            self.assertIs(alerts.installed_mute_expected("installed", True, settings), enabled)
            self.assertFalse(alerts.installed_mute_expected("unmuted", True, settings))
            self.assertTrue(alerts.installed_mute_expected("installed", False, settings))
            mute_token = alerts.SILENT_RIDE.set(enabled)
            try:
                for index in (1, 3, 5):
                    expected = alerts.phase_expected(index)
                    self.assertEqual(expected["stationary_speed"], "0")
                    self.assertEqual("primary_label" in expected, not enabled)
            finally:
                alerts.SILENT_RIDE.reset(mute_token)
        with self.assertRaises(Incomplete):
            alerts.installed_mute_expected("installed", True, {"switches": {}})

    def test_label_and_frequency_must_share_an_alert_row(self):
        def row(*children):
            return node(children="".join(children), **{"class": "android.widget.TableRow"})
        x = node(P+":id/tvFreq", "10.525")
        memo = node(P+":id/tvMuted", "Silent Ride")
        for children, expected in ((row(x, memo), True), (row(x)+row(memo), False),
                                   (row(x, memo, memo), False)):
            ui = snapshot(node(P+":id/alertTable", children=children))
            self.assertIs(policy.muted_rows(ui)["silent_ride_x"], expected)

    def test_policy_k_frequency_matches_the_authored_packet_and_requires_the_silent_ride_reason(self):
        token = alerts.ALERT_CASES.set(alerts.POLICY_CASES)
        self.addCleanup(alerts.ALERT_CASES.reset, token)
        self.assertEqual(alerts.alert_scenario()["samples"][3*360]["frequencyGHz"], 24.075)
        self.assertEqual(alerts.phase_expected(3)["frequency"], "24.075")
        table, _ = alerts.phase_packets(3)
        self.assertEqual(int.from_bytes(table[6:8], "big"), 24075)
        for frequency, memo, expected in (("24.075", "Silent Ride", True),
                                          ("24.075", "LO", False), ("24.199", "Silent Ride", False)):
            row = node(children=node(P+":id/tvFreq", frequency)+node(P+":id/tvMuted", memo),
                       **{"class":"android.widget.TableRow"})
            ui = snapshot(node(P+":id/alertTable", children=row))
            self.assertIs(policy.muted_rows(ui, k_mhz=24075)["silent_ride_k"], expected)

    def test_learning_needs_the_visible_numeric_priority_field_and_single_count(self):
        from test_jbv1_alerts import ui, xml_node
        from jbv1 import SELECTED_APP_BUILD
        self.addCleanup(SELECTED_APP_BUILD.reset, SELECTED_APP_BUILD.set(policy.BUILD))
        self.addCleanup(alerts.ALERT_CASES.reset, alerts.ALERT_CASES.set(alerts.POLICY_CASES))
        for frequency, count, expected in (("10.525", "1", "x"), ("24.075", "1", "k"),
                                           ("10.525", "2", None), ("34.700", "1", None), (None, "1", None)):
            native = ui(frequency=frequency, band="Learning", status=count, secondary="L", info=False,
                        extra=xml_node("tvV1C", "GN2")+xml_node("tvJBV1info", "2026.11.30 711 v4.1038")
                        +xml_node("tvFreq", "10.525"))
            fields = alerts.read_alert_fields(native)
            self.assertEqual(fields.get("band"), expected)
            self.assertEqual(fields["priority_band_text"], "Learning")
            self.assertEqual(fields.get("primary_label"), frequency if expected else None)

    def test_recovery_restores_only_intended_switches_after_an_interrupted_change(self):
        original = {"threshold": "30", "switches": {"X band": True, "K band": True, "Laser": True, "Ka band": False}}
        for unrelated in (False, True):
            with self.subTest(unrelated=unrelated), tempfile.TemporaryDirectory() as tmp, ExitStack() as mocks:
                root = Path(tmp)
                saved = dict(schema=1, binding={"serial":"tablet"}, original=original,
                             intents=["X band", "K band"], adb="adb", observer_sha256="a"*64)
                atomic_json(root/policy.JOURNAL, saved)
                current = deepcopy(original)
                current["switches"].update({"X band":False, "Ka band":unrelated})
                mocks.enter_context(patch.object(policy.AndroidDevice, "select"))
                mocks.enter_context(patch.object(policy, "_binding", return_value=saved["binding"]))
                mocks.enter_context(patch.object(policy, "_navigation"))
                mocks.enter_context(patch.object(policy, "_witness", return_value={"xml": "fixture.xml"}))
                cold = mocks.enter_context(patch.object(policy, "_cold_main"))
                mocks.enter_context(patch.object(policy, "_open", side_effect=[current, deepcopy(original)]))
                change = mocks.enter_context(patch.object(policy, "_set_band", return_value=deepcopy(original)))
                if unrelated:
                    with self.assertRaises(Incomplete):
                        policy.restore(SimpleNamespace(directory=root))
                    change.assert_not_called()
                else:
                    policy.restore(SimpleNamespace(directory=root))
                    self.assertEqual(change.call_args.args[2:], ("X band", True))
                    self.assertEqual(cold.call_count, 3)
                    self.assertEqual(json.loads((root/policy.JOURNAL).read_bytes())["restored"], original)

    def test_active_silent_ride_requires_its_own_muted_feedback(self):
        import test_jbv1_alerts as fixtures
        token = alerts.SILENT_RIDE.set(True)
        self.addCleanup(alerts.SILENT_RIDE.reset, token)
        source = fixtures.bundle(1)
        self.assertIsNone(alerts.accepted_alert_phase(source, 1))
        expected = alerts.phase_expected(1)
        self.assertIs(expected["silent_ride_x"], True)
        self.assertEqual(expected["stationary_speed"], "0")
        for index in (1, 3, 5):
            table, display = alerts.phase_packets(index, muted=True)
            self.assertEqual(table, alerts.phase_packets(index)[0])
            self.assertEqual((display[8]&16, display[9]&16, display[10]&1), (16,16,1))
        _, clear = alerts.phase_packets(2, muted=True)
        self.assertEqual((clear[8],clear[9],clear[10]&1), (0,0,1))

if __name__ == "__main__":
    unittest.main()
