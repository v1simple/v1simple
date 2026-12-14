"""Explicit core-app version admission using synthetic UI and no device access."""
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from xml.sax.saxutils import quoteattr

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from android import parse_ui
import jbv1 as subject


CORE_PACKAGES = (("2026.11.04", "2026110400"), ("2026.11.30", "2026113000"))


def snapshot(version, *, generation="GN2", extra=(), disconnected=False):
    values = (("btConnect", "Connect"),) if disconnected else (
        ("tvJBV1info", version + " synthetic v4.1038"), ("tvV1C", generation),
        ("tvStatus", "1"), ("tvStatus2", "L"),
        ("tvPriorityFrequency", "34.700"), ("tvPriorityBand", "Ka band"))
    raw = "<hierarchy>" + "".join(
        "<node package=" + quoteattr(subject.PACKAGE) + " resource-id="
        + quoteattr(subject.PACKAGE + ":id/" + resource) + " text=" + quoteattr(text)
        + ' visible-to-user="true" bounds="[0,0][40,40]"/>' for resource, text in (*values, *extra)) + "</hierarchy>"
    return SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw), boot_id="synthetic-boot", observer_apk_sha256=None,
        foreground_activity=subject.PACKAGE + ("/.MainActivity" if disconnected else "/.V1Screen"))


class CoreVersionTests(unittest.TestCase):
    def test_aircraft_and_radar_use_the_same_table_text_id(self):
        def widget(resource, text="", children="", kind="android.widget.TextView"):
            return (f'<node package="{subject.PACKAGE}" resource-id="{subject.PACKAGE}:id/{resource}" '
                    f'class="{kind}" text="{text}" visible-to-user="true" bounds="[0,0][40,40]">'
                    + children + "</node>")
        def row(contents):
            return widget("", children=contents, kind="android.widget.TableRow")
        aircraft = row(widget("tvFreq", "AIR123") + widget("pbRange") + widget("ivHeading") + widget("tvGroupSize"))
        for extra, expected in (("", []), (row(widget("tvFreq", "34.700")), ["34.700"]),
                                (row(widget("tvFreq", "Unknown")), ["Unknown"])):
            nodes = parse_ui("<hierarchy>" + widget("alertTable", children=aircraft + extra) + "</hierarchy>")
            self.assertEqual(subject._visible_table_frequencies(nodes, "2026.11.30"), expected)
            self.assertIn("AIR123", subject._visible_table_frequencies(nodes, "2026.11.04"))

    def test_police_road_report_is_versioned_and_scoped_to_its_own_table_row(self):
        def node(resource, text="", *, visible=True, children="", kind="android.widget.TextView"):
            return (f'<node package="{subject.PACKAGE}" resource-id="{subject.PACKAGE}:id/{resource}" '
                    f'class="{kind}" text="{text}" visible-to-user="{str(visible).lower()}" '
                    f'bounds="[0,0][40,40]">{children}</node>')

        def row(children):
            return node("", children=children, kind="android.widget.TableRow")

        def read(rows, version="2026.11.30"):
            nodes = parse_ui("<hierarchy>" + node("alertTable", children=rows) + "</hierarchy>")
            return subject._visible_table_frequencies(nodes, version)

        markers = ("ivThumbsUp", "tvThumbsUp", "tvDist", "tvDescriptionRight")
        report_controls = "".join(node(name) for name in markers)
        label = node("tvFreq", "POLICE")
        report = row(label + report_controls)
        self.assertEqual(read(report), [])
        self.assertEqual(read(report, "2026.11.04"), ["POLICE"])
        for value in ("34.700", "LASER", "Unknown"):
            with self.subTest(value=value):
                self.assertEqual(read(report + row(node("tvFreq", value))), [value])
                self.assertEqual(read(row(node("tvFreq", value) + report_controls)), [value])
        self.assertEqual(read(row(label) + row(report_controls)), ["POLICE"])
        for missing in markers:
            controls = "".join(node(name, visible=name != missing) for name in markers)
            self.assertEqual(read(row(label + controls)), ["POLICE"])

    def test_both_explicit_versions_read_the_same_actual_selected_core_fields(self):
        for version, _ in CORE_PACKAGES:
            with self.subTest(version=version):
                fields = subject.read_v1_fields(snapshot(version), app_version=version)
                self.assertEqual({key: fields[key] for key in (
                    "connected", "device_generation", "app_info", "has_alert", "mode", "band", "frequency", "counter")},
                    {"connected": True, "device_generation": "GN2", "app_info": version + " synthetic v4.1038",
                     "has_alert": True, "mode": "L", "band": "ka", "frequency": "34.700", "counter": "1"})
                self.assertNotIn("direction", fields)
                self.assertNotIn("muted", fields)

    def test_fresh_metadata_must_match_the_admitted_version_even_if_both_are_supported(self):
        for observed, expected in ((CORE_PACKAGES[0][0], CORE_PACKAGES[1][0]),
                                   (CORE_PACKAGES[1][0], CORE_PACKAGES[0][0])):
            with self.subTest(observed=observed, expected=expected):
                fields = subject.read_v1_fields(snapshot(observed), app_version=expected)
                self.assertNotIn("connected", fields)
                self.assertNotIn("app_info", fields)

    def test_existing_unbound_readers_remain_on_the_original_adapter(self):
        self.assertEqual(subject.SUPPORTED_VERSION, "2026.11.04")
        self.assertTrue(subject.read_v1_fields(snapshot("2026.11.04"))["connected"])
        self.assertNotIn("connected", subject.read_v1_fields(snapshot("2026.11.30")))
        self.assertNotIn("connected", subject._read_v1_nodes(snapshot("2026.11.30").nodes))

    def test_unknown_versions_prefix_aliases_and_wrong_generation_are_not_connected(self):
        for observed, expected, generation in (("2026.12.01", "2026.12.01", "GN2"),
                ("2026.11.30-extra", "2026.11.30", "GN2"), ("2026.11.30", "2026.11.30", "GN1")):
            with self.subTest(observed=observed, expected=expected, generation=generation):
                self.assertNotIn("connected", subject.read_v1_fields(
                    snapshot(observed, generation=generation), app_version=expected))

    def test_duplicate_new_version_metadata_is_ambiguous(self):
        with self.assertRaises(subject.Incomplete):
            subject.read_v1_fields(snapshot("2026.11.30", extra=(("tvJBV1info", "2026.11.30 other"),)),
                                   app_version="2026.11.30")

    def run_gate(self, version, code, *, admitted, suite="jbv1"):
        class StoppedAtDriver(Exception):
            pass
        device = SimpleNamespace(
            info=lambda: SimpleNamespace(serial="synthetic-device", boot_id="synthetic-boot", android_release="12", sdk=31),
            package_info=lambda package: SimpleNamespace(version_name=version, version_code=code),
            launch=lambda package: None, snapshot=lambda: snapshot(version, disconnected=True))
        with tempfile.TemporaryDirectory() as temporary:
            runner = SimpleNamespace(directory=Path(temporary), expected={"git": "synthetic", "image": "synthetic"},
                camera=object(), capture_finished=False, journal=SimpleNamespace(value={"baseline": {
                    "device": {"proxy_ble": True}, "obd": {"enabled": False}, "slots": {"enabled": False}}}),
                args=SimpleNamespace(android_serial="synthetic-device", adb="adb", suite=suite))
            def stop_at_driver(*args, **kwargs):
                read = kwargs["read_fields"]
                self.assertTrue(read(snapshot(version))["connected"])
                other = "2026.11.30" if version == "2026.11.04" else "2026.11.04"
                self.assertNotIn("connected", read(snapshot(other)))
                raise StoppedAtDriver
            with patch("android.AndroidDevice.select", return_value=device), \
                 patch.object(subject, "_prepare_awake") as awake, \
                 patch.object(subject, "Jbv1Driver", side_effect=stop_at_driver) as driver:
                with self.assertRaises(StoppedAtDriver if admitted else subject.Incomplete):
                    subject.run_round_trip(runner)
                if admitted:
                    awake.assert_called_once()
                    driver.assert_called_once()
                    saved = subject._load(Path(temporary) / subject.RECOVERY_FILE)
                    self.assertEqual((saved["version_name"], saved["version_code"]), (version, code))
                else:
                    awake.assert_not_called()
                    driver.assert_not_called()
                    self.assertFalse((Path(temporary) / subject.RECOVERY_FILE).exists())

    def test_core_admits_only_both_exact_name_code_pairs_and_binds_its_reader(self):
        for version, code in CORE_PACKAGES:
            with self.subTest(version=version, code=code):
                self.run_gate(version, code, admitted=True)

    def test_new_app_uses_version_bound_reader_for_controls(self):
        self.run_gate("2026.11.30", "2026113000", admitted=False, suite="jbv1-controls")
        self.run_gate("2026.11.30", "2026113000", admitted=False, suite="jbv1-soft-mute")
        token = subject.SELECTED_APP_BUILD.set(CORE_PACKAGES[1])
        try:
            self.run_gate("2026.11.30", "2026113000", admitted=True, suite="jbv1-controls")
        finally:
            subject.SELECTED_APP_BUILD.reset(token)

    def test_wrong_code_cross_version_unknown_and_untyped_code_stop_before_wake_or_journal(self):
        for version, code in (("2026.11.30", "2026110400"), ("2026.11.04", "2026113000"),
                              ("2026.11.30", "2026113001"), ("2026.12.01", "2026120100"),
                              ("2026.11.30", 2026113000)):
            with self.subTest(version=version, code=code):
                self.run_gate(version, code, admitted=False)


if __name__ == "__main__":
    unittest.main()
