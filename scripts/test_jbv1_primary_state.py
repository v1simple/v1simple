"""Current primary widgets and retained table history are different observations."""
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from xml.sax.saxutils import quoteattr

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from android import parse_ui
import jbv1


def snapshot(values):
    values = [("tvJBV1info", "2026.11.30 synthetic v4.1038"), ("tvV1C", "GN2"), *values]
    xml = "<hierarchy>" + "".join(
        '<node package=' + quoteattr(jbv1.PACKAGE) + ' resource-id='
        + quoteattr(jbv1.PACKAGE + ":id/" + key) + ' text=' + quoteattr(value)
        + ' visible-to-user="true" bounds="[0,0][20,20]"/>' for key, value in values
    ) + "</hierarchy>"
    return SimpleNamespace(nodes=parse_ui(xml), raw_xml=xml, host_start_ns=1_000_000_000,
        host_end_ns=1_000_000_001, boot_id="synthetic-boot", device_uptime_before_s=1.,
        device_uptime_after_s=1.1, foreground_activity=jbv1.PACKAGE + "/.V1Screen")


def fields(values):
    return jbv1._read_v1_nodes(snapshot(values).nodes, app_version="2026.11.30")


class PrimaryStateTests(unittest.TestCase):
    def test_positive_idle_remains_idle_while_table_history_is_retained(self):
        result = fields([("tvStatus", "L"), ("tvPriorityFrequency", ""),
                         ("tvFreq", "34.850"), ("tvFreq", "34.700")])
        self.assertEqual(result["primary_state"], "idle")
        self.assertIs(result["has_alert"], False)
        self.assertIs(result["primary_idle_observed"], True)
        self.assertEqual(result["table_frequencies"], ["34.850", "34.700"])
        self.assertNotIn("frequency", result)

    def test_missing_priority_widget_does_not_prove_clear(self):
        result = fields([("tvStatus", "L"), ("tvFreq", "34.700")])
        self.assertEqual(result["primary_state"], "unknown")
        self.assertNotIn("has_alert", result)

    def test_counter_can_prove_activity_without_inventing_a_primary_frequency(self):
        result = fields([("tvStatus", "2"), ("tvStatus2", "L"), ("tvFreq", "34.700")])
        self.assertEqual(result["primary_state"], "active")
        self.assertIs(result["has_alert"], True)
        self.assertEqual(result["counter"], "2")
        self.assertNotIn("frequency", result)

    def test_current_priority_does_not_borrow_a_historical_frequency(self):
        result = fields([("tvStatus", "1"), ("tvStatus2", "L"),
                         ("tvPriorityFrequency", "34.850"), ("tvPriorityBand", "Ka band"),
                         ("tvFreq", "34.700")])
        self.assertEqual(result["primary_state"], "active")
        self.assertEqual(result["frequency"], "34.850")
        self.assertEqual(result["table_frequencies"], ["34.700"])

    def test_duplicate_empty_primary_cannot_establish_idle(self):
        with self.assertRaises(jbv1.Incomplete):
            fields([("tvStatus", "L"), ("tvPriorityFrequency", ""), ("tvPriorityFrequency", "")])

    def test_live_driver_and_state_grader_require_positive_primary_for_clear(self):
        for primary, expected in (([], "INCOMPLETE"), ([("tvPriorityFrequency", "")], "PASS")):
            with self.subTest(primary=primary), tempfile.TemporaryDirectory() as directory:
                driver = jbv1.Jbv1Driver(None, Path(directory) / "android", session_id="primary", package=jbv1.PACKAGE,
                    read_fields=lambda ui: jbv1.read_v1_fields(ui, app_version="2026.11.30"))
                row = driver._record(snapshot([("tvStatus", "L"), ("tvFreq", "34.700"), *primary]), "clear")
                result = jbv1.grade_state([row], {"connected": True, "has_alert": False},
                    session_id="primary", boot_id="synthetic-boot", package=jbv1.PACKAGE,
                    start_ns=999_999_999, deadline_ns=1_000_000_002, observed_until_ns=1_000_000_002)
                self.assertEqual(result["result"], expected)
                self.assertEqual(row["fields"]["table_frequencies"], ["34.700"])
        with tempfile.TemporaryDirectory() as directory:
            driver = jbv1.Jbv1Driver(None, Path(directory) / "android", session_id="primary", package=jbv1.PACKAGE,
                read_fields=lambda ui: jbv1.read_v1_fields(ui, app_version="2026.11.30"))
            with self.assertRaises(jbv1.Incomplete):
                driver._record(snapshot([("tvStatus", "L"), ("tvFreq", "34.700"),
                    ("tvPriorityFrequency", ""), ("tvPriorityFrequency", "")]), "clear")
            self.assertEqual(driver.observations, [])
            self.assertEqual(len(driver.observation_errors), 1)


if __name__ == "__main__":
    unittest.main()
