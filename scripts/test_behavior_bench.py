"""Run the real host coordinator against modeled transports, never a DUT.

These checks exercise admission, durable intent, and recovery after independent
camera/browser/replay failures. Pixel and firmware behavior need their own tests.
"""
from contextlib import ExitStack, nullcontext, redirect_stderr, redirect_stdout
from copy import deepcopy
import json
import io
import hashlib
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
from types import MethodType, SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import behavior_bench as bench
from test_behavior_state import snapshot, profiles, USB_IDENTITY
from test_usb_profiles import Clock, StartingWireDevice, WireDevice


IDENTITY = {"git": "123abcd", "image": "abcdef123", "mode": "normal", "boot": 1,
            "slot": 0, "persist": 0, "enabled": True, "busy": False}


class Fixture:
    def __init__(self, directory, failures=(), suite="colors"):
        self.directory = directory
        self.suite = suite
        self.failures = set(failures)
        self.events = []
        self.config = snapshot()
        self.documents = {}
        self.usb_console = bytearray()
        if suite in ("profiles", "acceptance"):
            self.config["backup"]["profiles"] = []
        self.initial = deepcopy(self.config)
        self.status_value = deepcopy(IDENTITY)
        self.runner = None
        owner = self

        class Http(bench.HttpDevice):
            def request(self, endpoint, fields=None, *, timeout_s=None):
                if fields is None and endpoint.startswith("/api/bench-peer-"):
                    owner.usb_console.extend(f"[HTTP] REJECT unlisted static path {endpoint}\n".encode())
                    raise bench.DeviceHttpError(endpoint, 404, {})
                if fields is not None:
                    if endpoint == "/api/display/settings":
                        owner.events.append("restore_write")
                        if "restore" in owner.failures:
                            raise OSError("fixture restore response lost")
                        owner.config["display"].update(fields)
                    elif endpoint == "/api/v1/profile/delete":
                        owner.events.append("recovery_delete")
                        owner.documents.pop(fields["name"])
                    elif endpoint != "/api/display/preview/clear":
                        raise AssertionError("Unplanned fixture write: " + endpoint)
                    return {"success": True}
                from behavior_state import ENDPOINTS
                key = next(key for key, value in ENDPOINTS.items() if value == endpoint)
                return deepcopy(owner.config[key])

            def wait_profile_readable(self, name, **kwargs):
                if name not in owner.documents:
                    raise bench.DeviceHttpError("/api/v1/profile", 404, {"error": "not found"})
                return deepcopy(owner.documents[name])

            def snapshot(self):
                owner.events.append("snapshot")
                if "snapshot" in owner.failures:
                    raise bench.Incomplete("fixture partial baseline")
                if owner.suite in ("profiles", "acceptance"):
                    owner.config["backup"]["profiles"] = [{"name": name} for name in owner.documents]
                return super().snapshot()

        class Link:
            def __init__(self, port, output, identity=None):
                self.identity = deepcopy(USB_IDENTITY)

            def read(self, count):
                data = bytes(owner.usb_console[:count])
                del owner.usb_console[:count]
                return data

            def finish(self):
                owner.events.append("usb_close")
                if "usb_close" in owner.failures:
                    raise OSError("fixture USB close")

        class Device:
            def __init__(self, client):
                self.client = client
                self.mode_timeout = 45
                if "startup_unavailable" in owner.failures:
                    self.client.clock = Clock()
                    self.client.sleep = self.client.clock.sleep

            def status(self, **kwargs):
                if "startup_unavailable" in owner.failures:
                    owner.events.append("status_probe")
                    self.client.sleep(kwargs["timeout"])
                    raise bench.usb.TransportError("fixture startup unavailable")
                return deepcopy(owner.status_value)

            def mode(self, target, original):
                owner.events.append("mode:" + target)
                if owner.status_value["mode"] != target:
                    owner.status_value["mode"] = target
                    owner.status_value["boot"] += 1
                return self.status()

            def backup(self):
                owner.events.append("profiles_backup")
                if "profiles_backup" in owner.failures:
                    raise bench.Incomplete("fixture partial USB backup")
                bundle = profiles()
                bundle["profiles"] = [{**{key: doc[key] for key in ("schemaVersion", "name", "description", "detector", "inTheBox")},
                                        "rawBytes": doc["settings"]["bytes"]} for doc in owner.documents.values()]
                raw = json.dumps(bundle).encode()
                if "usb_representation_drift" in owner.failures and owner.events.count("profiles_backup") > 1:
                    raw += b"\n"
                return raw, bundle

        class Camera:
            def __init__(self, directory):
                owner.events.append("camera_create")

            def start(self):
                owner.events.append("camera_start")
                owner.camera_started_status = deepcopy(owner.status_value)
                if "camera_start" in owner.failures:
                    raise bench.Incomplete("fixture camera unavailable")

            def release(self, completed, *, after_recording=None):
                owner.events.append("camera_close")
                if "camera_close" in owner.failures:
                    raise KeyboardInterrupt("fixture camera cleanup interrupt")
                if after_recording:
                    after_recording()

            def finalize(self):
                owner.events.append("camera_verify")
                if "camera_verify" in owner.failures:
                    raise OSError("fixture slow video verification failed")
                return {"result": "CAPTURED"}

            def finish(self, completed, *, after_recording=None):
                self.release(completed, after_recording=after_recording)
                return self.finalize()

        class Browser:
            def __init__(self, *args, **kwargs):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *args):
                owner.events.append("browser_close")
                if "browser_close" in owner.failures:
                    raise RuntimeError("fixture browser cleanup")

            def save_display(self, change, expected_before):
                # This is the actual point at which an external setting write
                # would occur. Reopen the on-disk record before changing state.
                journal = bench.RecoveryJournal.load(owner.directory)
                assert journal.value["baseline"] == owner.initial
                assert journal.value["display_intents"][-1] == change
                assert journal.value["stage"] == "display_write_pending"
                assert owner.config["display"] == expected_before
                owner.events.append("browser_write")
                if "browser_false_success" not in owner.failures:
                    owner.config["display"].update(change)
                if "browser_uncertain" in owner.failures:
                    return {"result": "INCOMPLETE"}
                return {"result": "PASS"}

            def prepare_profile_collision(self, document, catalog_names):
                owner.events.append("collision_prepare")
                assert set(catalog_names) == set(owner.documents)
                return deepcopy(document)

            def profile_create(self, document, catalog_names):
                saved = bench.RecoveryJournal.load(owner.directory)
                assert saved.value["profile_intents"][-1] == {"action": "create", "before": None, "after": document}
                assert document["name"] not in owner.documents
                owner.events.append("profile_create")
                owner.documents[document["name"]] = deepcopy(document)
                return {"result": "PASS", "browser_closed": True}

            def profile_edit(self, before, after):
                saved = bench.RecoveryJournal.load(owner.directory)
                assert saved.value["profile_intents"][-1] == {"action": "edit", "before": before, "after": after}
                assert owner.documents[before["name"]] == before
                owner.events.append("profile_edit")
                owner.documents[after["name"]] = deepcopy(after)
                if "profile_foreign_edit" in owner.failures:
                    owner.documents[after["name"]]["description"] = "external edit"
                return {"result": "INCOMPLETE" if "profile_edit_lost" in owner.failures else "PASS", "browser_closed": True}

            def profile_collision(self, token):
                owner.events.append("profile_collision")
                assert owner.documents[token["name"]]["description"] != token["description"]
                return {"result": "PASS", "browser_closed": True}

            def discard_profile_collision(self, token):
                owner.events.append("collision_close")
                if "collision_close" in owner.failures:
                    raise RuntimeError("fixture stale page did not close")

            def profile_reload(self, expected):
                assert owner.documents[expected["name"]] == expected
                owner.events.append("profile_reload")
                return {"result": "PASS", "browser_closed": True}

            def profile_delete(self, expected):
                saved = bench.RecoveryJournal.load(owner.directory)
                assert saved.value["profile_intents"][-1] == {"action": "delete", "before": expected, "after": None}
                owner.events.append("profile_delete")
                if "profile_delete_failed" not in owner.failures:
                    del owner.documents[expected["name"]]
                return {"result": "INCOMPLETE" if "profile_delete_failed" in owner.failures else "PASS", "browser_closed": True}

        self.Http, self.Link, self.Device, self.Camera, self.Browser = Http, Link, Device, Camera, Browser

    def colors(self, runner):
        if "prewrite_drift" in self.failures:
            self.config["display"]["freq"] = 0x001F
        runner.save_display({"freq": 0xF800}, "fixture-save")
        if "replay_close" in self.failures:
            def finish(completed):
                self.events.append("replay_close")
                raise RuntimeError("fixture replay cleanup")
            runner.replay = SimpleNamespace(finish=finish)
        if "unowned_display" in self.failures:
            self.config["display"]["bogey"] = 0x07E0
        if "unowned_owned_field" in self.failures:
            self.config["display"]["freq"] = 0x001F
        if "proven_failure" in self.failures:
            raise bench.BehaviorFailure("fixture proved contradiction")

    def execute(self, *, command="run", analysis=None, base_url="http://localhost:18765", ssid="Fixture",
                shared_session=None, finalizer=None, collector_override=None, evidence_only=False):
        args = SimpleNamespace(command=command, base_url=base_url, port=None,
                               git=IDENTITY["git"], image=IDENTITY["image"], suite=self.suite,
                               tolerance=.35, ssid=ssid, headed=False, shared_session=shared_session,
                               finalizer=finalizer, evidence_only=evidence_only)
        real_atomic = bench.atomic_json
        real_save = bench.RecoveryJournal.save

        def atomic(path, value):
            if "capture_record" in self.failures and path.name == "observations.json":
                raise OSError("fixture capture record disk failure")
            return real_atomic(path, value)

        def save(journal, **updates):
            if "recovery_record" in self.failures and updates.get("restoration") == "unverified":
                raise OSError("fixture failed recovery record")
            return real_save(journal, **updates)

        def analyze(_directory, *, tolerance, checks=None):
            if self.suite in ("audio", "k-volume", "warning"):
                self.events.append("display_analysis")
                raise AssertionError("audio-only run used the display-suite analyzer")
            if checks is None:
                checks = []
            checks.extend([{"result": "PASS", "check": name} for name in sorted(bench.required_checks(args.suite))]
                          if analysis is None else analysis)
            if "analysis_late_failure" in self.failures:
                raise bench.Incomplete("fixture later capture decode unavailable")
            return checks

        def collect_audio(runner):
            self.events.append("audio_collect")
            runner.save_display({"freq": 0xF800}, "audio_fixture")
            if self.suite == "warning" and shared_session is not None:
                normal = runner.mode("normal")
                runner.admit_idle_camera(normal)
                owner_normal = deepcopy(normal)
                runner.plan["fixture_normal_before"] = owner_normal
                self.events.append("controlled_source_start")
            if "audio_collection" in self.failures:
                raise bench.Incomplete("fixture microphone unavailable after setup")
            return []

        def collect_jbv1(runner):
            self.events.append(self.suite + "_collect")
            bench.atomic_json(self.directory / "jbv1-android-awake.json", {"fixture": True})
            if "jbv1_before_app_snapshot" in self.failures:
                raise bench.Incomplete("fixture unavailable initial app snapshot")
            current = runner.http.display()
            runner.journal.validate_display_change(current, {"freq": 0xF800})
            runner.journal.display_intent({"freq": 0xF800})
            runner.http.request("/api/display/settings", {"freq": 0xF800})
            bench.atomic_json(self.directory / "jbv1-android-recovery.json", {"fixture": True})
            if "jbv1_collection" in self.failures:
                raise bench.Incomplete("fixture app unavailable after setup")
            if shared_session is not None and self.suite in ("jbv1", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
                normal = runner.mode("normal")
                runner.admit_idle_camera(normal)
                runner.plan["fixture_normal_before"] = deepcopy(normal)
                self.events.append("controlled_source_start")
            return [{"check": name, "result": "PASS"}
                    for name in sorted(bench.required_checks(self.suite) - {
                        "jbv1_visual", "jbv1_topology", "jbv1_timing_android",
                        "jbv1_timing_visual", "jbv1_android_restoration", "jbv1_settings_restoration",
                        "jbv1_soft_mute_visual", "jbv1_background_phone_indicator", "jbv1_alert_source", "jbv1_alert_android",
                        "jbv1_alert_visual", "jbv1_alert_topology", "jbv1_live_interruption_dut_warning", "jbv1_dut_reset_physical_warning",
                        "jbv1_multiple_source", "jbv1_multiple_android", "jbv1_multiple_visual", "jbv1_multiple_topology",
                        "jbv1_dark_display_dut_warning"})]

        def restore_jbv1(runner):
            self.events.append("jbv1_restore")
            if "jbv1_restoration" in self.failures:
                raise bench.Incomplete("fixture app readback unavailable")
            runner.checks.append({"check": "jbv1_android_restoration", "result": "PASS"})
            if self.suite == "jbv1-settings":
                runner.checks.append({"check": "jbv1_settings_restoration", "result": "PASS"})

        def analyze_jbv1(_directory):
            self.events.append(self.suite + "_analysis")
            return [{"check": name, "result": "PASS"}
                    for name in sorted(bench.required_checks(self.suite) & {
                        "jbv1_visual", "jbv1_topology", "jbv1_timing_android", "jbv1_timing_visual"})]

        if collector_override is not None:
            collect_jbv1 = collector_override

        with ExitStack() as stack:
            for name, value in (("HttpDevice", self.Http), ("LoggedLink", self.Link),
                                ("CaptureSession", self.Camera), ("BrowserDriver", self.Browser),
                                ("atomic_json", atomic), ("progress", lambda _: None)):
                stack.enter_context(patch.object(bench, name, value))
            stack.enter_context(patch.object(bench.usb, "Device", self.Device))
            stack.enter_context(patch.object(bench, "MaintenanceAssociation"))
            stack.enter_context(patch.object(bench.RecoveryJournal, "save", save))
            stack.enter_context(patch.object(bench.Runner, "wait", lambda *_: None))
            stack.enter_context(patch.object(bench, "analyze", side_effect=analyze))
            if self.suite in ("audio", "k-volume"):
                stack.enter_context(patch("behavior_audio_runner.run_audio_cases", side_effect=collect_audio))
            if self.suite == "warning":
                stack.enter_context(patch.object(bench, "analyze_warning", side_effect=lambda *a, **kw:
                    [{"check": name, "result": "PASS"} for name in bench.WARNING_CHECKS]))
            if self.suite in bench.JBV1_SUITES:
                collector = "run_round_trip" if self.suite in ("jbv1", "jbv1-controls", "jbv1-soft-mute") else "run_timing_train"
                analyzer = "analyze_round_trip" if self.suite in ("jbv1", "jbv1-controls", "jbv1-soft-mute") else "analyze_timing_train"
                collection_path = ("jbv1_preferences.run_preferences" if self.suite == "jbv1-settings" else
                                   "jbv1_programming.run_programming" if self.suite == "jbv1-programming" else
                                   "jbv1_profiles.run_profiles" if self.suite == "jbv1-profiles" else
                                   "jbv1_sweep_write_recipe.run_sweep_writes" if self.suite == "jbv1-sweep-writes" else
                                   "jbv1_sweeps.run_sweeps" if self.suite == "jbv1-sweeps" else
                                   "jbv1_quiet.run_quiet" if self.suite == "jbv1-quiet-handoff" else
                                   "jbv1_background.run_background" if self.suite == "jbv1-background" else
                                   "jbv1_alerts.run_alert_matrix" if self.suite == "jbv1-alerts" else
                                   "jbv1_live_interruption.run_interruption" if self.suite == "jbv1-live-interruption" else
                                   "jbv1_dut_reset.run_reset" if self.suite == "jbv1-dut-reset" else
                                   "jbv1_multiple_alerts.run_multiple_alerts" if self.suite == "jbv1-multiple-alerts" else
                                   "jbv1_dark_display.run_dark" if self.suite == "jbv1-dark-display" else
                                   "jbv1." + collector)
                stack.enter_context(patch(collection_path, side_effect=collect_jbv1, create=True))
                stack.enter_context(patch("jbv1.restore_android", side_effect=restore_jbv1, create=True))
                stack.enter_context(patch("jbv1." + analyzer, side_effect=analyze_jbv1, create=True))
                for selected, target in (("jbv1-background", "jbv1_background.analyze_background"),
                        ("jbv1-alerts", "jbv1_alerts.analyze_alert_matrix"),
                        ("jbv1-live-interruption", "jbv1_live_interruption.analyze_interruption"),
                        ("jbv1-dut-reset", "jbv1_dut_reset.analyze_reset"),
                        ("jbv1-multiple-alerts", "jbv1_multiple_alerts.analyze_multiple_alerts"),
                        ("jbv1-dark-display", "jbv1_dark_display.analyze")):
                    if self.suite == selected:
                        stack.enter_context(patch(target, side_effect=lambda directory:
                            [{"check": name,"result":"PASS"} for name in sorted(bench.required_checks(self.suite))
                             if name in {"jbv1_background_phone_indicator", "jbv1_alert_source", "jbv1_alert_android",
                                 "jbv1_alert_visual", "jbv1_alert_topology", "jbv1_live_interruption_dut_warning",
                                 "jbv1_dut_reset_physical_warning", "jbv1_multiple_source", "jbv1_multiple_android",
                                 "jbv1_multiple_visual", "jbv1_multiple_topology", "jbv1_dark_display_dut_warning"}]))
                if self.suite in ("jbv1-controls","jbv1-soft-mute"):
                    stack.enter_context(patch("jbv1_soft_mute.analyze_soft_mute",return_value={
                        "check":"jbv1_soft_mute_visual","result":"PASS"}))
            self.runner = bench.Runner(args, self.directory)
            self.runner.colors = MethodType(lambda runner: self.colors(runner), self.runner)
            if self.suite in ("audio", "k-volume"):
                for name in ("colors", "clearance", "profiles"):
                    setattr(self.runner, name, Mock(side_effect=AssertionError("unselected suite ran")))
            if self.suite == "warning":
                self.runner.warning = MethodType(collect_audio, self.runner)
            return self.runner.execute()


class InitialReadinessTests(unittest.TestCase):
    def runner(self, peer, clock):
        runner = bench.Runner.__new__(bench.Runner)
        runner.device = bench.usb.Device(bench.usb.Client(peer, clock=clock, sleep=clock.sleep))
        runner.expected = {"git": "1234567", "image": "abcdef123"}
        return runner

    def test_slow_storage_boot_is_admitted_without_changing_mutation_limits(self):
        clock = Clock()
        peer = StartingWireDevice(clock, ready_at=23.595)
        runner = self.runner(peer, clock)
        self.assertEqual(runner.initial_status()["mode"], "normal")
        self.assertGreaterEqual(clock(), peer.ready_at)
        self.assertLess(clock(), 27)
        self.assertTrue(all(b" status\n" in raw for _, raw in peer.startup_requests))
        self.assertEqual([verb for _, verb, _ in peer.history], ["status"])
        self.assertEqual(peer.closes, 0)
        self.assertEqual((runner.device.client.timeout, runner.device.client.attempts), (2., 3))
        peer.drop_always.add("maintenance")
        started = clock()
        with self.assertRaises(bench.usb.TransportError):
            runner.device.client.command("maintenance")
        self.assertGreaterEqual(clock() - started, 6.)
        self.assertLess(clock() - started, 6.1)

    def test_shared_deadline_bounds_absence_and_rejects_a_late_complete_reply(self):
        class LateReply(WireDevice):
            def read(self, count):
                self.clock.now = 45.001
                result = bytes(self.output[:count])
                del self.output[:count]
                return result

        for make_peer in (lambda clock: StartingWireDevice(clock, ready_at=100), LateReply):
            with self.subTest(peer=make_peer):
                clock = Clock()
                peer = make_peer(clock)
                runner = self.runner(peer, clock)
                with self.assertRaisesRegex(bench.usb.TransportError, "startup deadline"):
                    runner.initial_status()
                self.assertGreaterEqual(clock(), 45.)
                self.assertLess(clock(), 45.02)
                self.assertTrue(all(verb == "status" for _, verb, _ in peer.history))

    def test_malformed_rejected_and_foreign_status_are_not_retried(self):
        for changed in ({"mode": "invalid"}, {"git": "7654321"}, {"image": "fedcba987"},
                        {"ok": False, "error": "busy"}):
            with self.subTest(changed=changed):
                clock = Clock()
                peer = WireDevice(clock)
                runner = self.runner(peer, clock)
                reply = {**peer.dispatch("status", []), **changed}
                with patch.object(peer, "dispatch", return_value=reply):
                    with self.assertRaises((bench.usb.ProfileError, bench.Incomplete)):
                        runner.initial_status()
                self.assertEqual(len(peer.history), 1)
                self.assertLess(clock(), 1.)

    def test_immediate_transport_absence_has_bounded_backoff(self):
        clock = Clock()
        runner = self.runner(WireDevice(clock), clock)
        with patch.object(runner.device, "status", side_effect=bench.usb.TransportError("absent")) as probe:
            with self.assertRaises(bench.usb.TransportError):
                runner.initial_status()
        self.assertAlmostEqual(clock(), 45.)
        self.assertLessEqual(probe.call_count, 451)
        for call in probe.call_args_list:
            self.assertEqual(call.kwargs["deadline"], 45.)
            self.assertEqual(call.kwargs["attempts"], 1)
            self.assertLessEqual(call.kwargs["timeout"], 2.)


class MaintenanceReadinessTests(unittest.TestCase):
    def runner(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.status = Mock(return_value=deepcopy(IDENTITY))
        runner.expected = {key: IDENTITY[key] for key in ("git", "image")}
        runner.device = SimpleNamespace(mode=Mock(return_value={**IDENTITY, "mode": "maintenance", "boot": 2}))
        runner.link = Mock()
        runner.connection = {"ssid": "Fixture"}
        runner.http = bench.HttpDevice("http://localhost:18765")
        return runner

    def test_both_wifi_credentials_fit_and_http_proves_join_when_ssid_is_hidden(self):
        clock, runner = Clock(), self.runner()
        state = {"connected": False, "attempts": []}
        join = bench.try_join_maintenance_wifi

        def execute(command, **kwargs):
            action = command[1]
            credential = action == "-setairportnetwork" and len(command) == 5
            duration = (4.8 if credential else 5.7) if action == "-setairportnetwork" else .025
            if action == "-setairportnetwork":
                state["attempts"].append((credential, kwargs["timeout"]))
            if duration > kwargs["timeout"]:
                clock.sleep(kwargs["timeout"])
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])
            clock.sleep(duration)
            if action == "-listallhardwareports":
                output = "Hardware Port: Wi-Fi\nDevice: en0\n"
            elif action == "-getairportnetwork":
                output = "You are not associated with an AirPort network.\n"
            else:
                state["connected"] = credential
                output = "" if credential else "Failed to join network"
            return SimpleNamespace(returncode=0, stdout=output)

        def request(endpoint, *, timeout_s):
            if endpoint.startswith("/api/bench-peer-"):
                self.assertTrue(state["connected"])
                runner.link.read.side_effect = [b"partial previous line\n[HTTP] REJECT unlisted static path ",
                                              endpoint.encode() + b"\n"]
                raise bench.DeviceHttpError(endpoint, 404, {})
            self.assertEqual(endpoint, "/api/display/settings")
            if not state["connected"]:
                self.assertEqual(timeout_s, bench.MAINTENANCE_FAST_PROBE_SECONDS)
                clock.sleep(min(8., timeout_s))
                raise OSError("fixture host is on another network")
            return snapshot()["display"]

        def recover(**kwargs):
            result = join(**kwargs, run=execute, monotonic=clock)
            self.assertFalse(result)  # The host masks SSID even after joining.
            return result

        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(runner.http, "request", side_effect=request), \
                patch.object(bench, "try_join_maintenance_wifi", side_effect=recover) as rejoin:
            self.assertEqual(runner.mode("maintenance")["mode"], "maintenance")
        self.assertEqual([credential for credential, _ in state["attempts"]], [False, True])
        self.assertGreaterEqual(state["attempts"][1][1], 4.8)
        rejoin.assert_called_once_with(ssid="Fixture", timeout_s=30)
        self.assertLess(clock(), 60.)
        runner.device.mode.assert_called_once()

    def test_http_404_from_another_peer_cannot_authorize_the_selected_usb_device(self):
        clock, runner = Clock(), self.runner()
        paths = []

        def request(endpoint, *, timeout_s):
            if endpoint == "/api/display/settings":
                return snapshot()["display"]
            paths.append(endpoint)
            raise bench.DeviceHttpError(endpoint, 404, {})

        def uncorrelated_read(count):
            # Even a logged probe from the preceding attempt has no authority.
            clock.sleep(.1)
            old = paths[-2] if len(paths) > 1 else "/api/bench-peer-old"
            return f"[HTTP] REJECT unlisted static path {old}\n".encode()

        runner.link.read.side_effect = uncorrelated_read
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(runner.http, "request", side_effect=request), \
                patch.object(bench, "try_join_maintenance_wifi", side_effect=lambda **kw: clock.sleep(10)):
            with self.assertRaisesRegex(bench.Incomplete, "Maintenance website"):
                runner.mode("maintenance")
        self.assertGreater(len(paths), 1)
        self.assertEqual(len(paths), len(set(paths)))

    def test_http_identity_requires_rejected_route(self):
        runner = self.runner()
        with patch.object(runner.http, "request", return_value={"success": True}):
            with self.assertRaisesRegex(bench.Incomplete, "Unexpected HTTP response"):
                runner.verify_http_peer(bench.time.monotonic() + 5)
        runner.link.read.assert_not_called()

    def test_http_and_rejoin_share_one_total_deadline(self):
        clock, runner = Clock(), self.runner()
        budgets = []
        def request(endpoint, *, timeout_s):
            budgets.append(timeout_s)
            clock.sleep(min(8., timeout_s))
            raise OSError("fixture website unavailable")
        def recover(*, ssid, timeout_s):
            clock.sleep(timeout_s)
            return False
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(runner.http, "request", side_effect=request), \
                patch.object(bench, "try_join_maintenance_wifi", side_effect=recover) as rejoin:
            with self.assertRaisesRegex(bench.Incomplete, "Maintenance website"):
                runner.mode("maintenance")
        self.assertEqual(clock(), bench.MAINTENANCE_JOIN_SECONDS)
        self.assertEqual(budgets[0], bench.MAINTENANCE_FAST_PROBE_SECONDS)
        self.assertTrue(all(b < a for a, b in zip(budgets[1:], budgets[2:])))
        self.assertTrue(all(0 < call.kwargs["timeout_s"] <= 30 for call in rejoin.call_args_list))
        runner.device.mode.assert_called_once()

    def test_late_valid_http_response_cannot_admit_maintenance(self):
        clock, runner = Clock(), self.runner()
        def late(endpoint, *, timeout_s):
            self.assertLessEqual(timeout_s, bench.MAINTENANCE_JOIN_SECONDS)
            clock.sleep(bench.MAINTENANCE_JOIN_SECONDS + .1)
            return snapshot()["display"]
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(runner.http, "request", side_effect=late), \
                patch.object(bench, "try_join_maintenance_wifi") as rejoin:
            with self.assertRaisesRegex(bench.Incomplete, "Maintenance website"):
                runner.mode("maintenance")
        rejoin.assert_not_called()
        runner.device.mode.assert_called_once()

    def test_optional_display_timeout_keeps_complete_canonical_validation(self):
        http = bench.HttpDevice("http://localhost:18765")
        with patch.object(http, "request", return_value=snapshot()["display"]) as request:
            self.assertEqual(http.display(timeout_s=.5), bench.canonical_display(snapshot()["display"]))
            request.assert_called_once_with("/api/display/settings", timeout_s=.5)
            request.return_value = {}
            with self.assertRaises(ValueError):
                http.display()


class CoordinatorTests(unittest.TestCase):
    def test_colors_save_each_palette_even_when_a_custom_palette_is_already_saved(self):
        for matches_a in (False, True):
            with self.subTest(matches_a=matches_a), tempfile.TemporaryDirectory() as temporary:
                runner = bench.Runner.__new__(bench.Runner)
                runner.directory = Path(temporary)
                runner.journal, runner.browser, runner.http = Mock(), Mock(), Mock()
                runner.mode, runner.preview = Mock(), Mock()
                saved = snapshot()["display"]
                if matches_a:
                    saved.update(bench.trial_patch("magenta", bench.BARS_A))
                runner.http.display.side_effect = lambda: dict(saved)

                def save(change, current):
                    self.assertEqual(saved, current)
                    self.assertTrue(any(saved[key] != value for key, value in change.items()))
                    saved.update(change)
                    return {"result": "PASS", "post_count": 1}

                runner.browser.save_display.side_effect = save
                runner.colors()
                labels = (["custom_b", "band_colors", "custom_a"] if matches_a
                          else ["custom_a", "custom_b", "band_colors"])
                self.assertEqual(3, runner.journal.display_intent.call_count)
                self.assertEqual(3, runner.browser.save_display.call_count)
                self.assertEqual(6, runner.mode.call_count)
                self.assertEqual([label + suffix for label in labels for suffix in ("_saved", "_rebooted")],
                                 [call.args[0] for call in runner.preview.call_args_list])
                for label in labels:
                    receipt = json.loads((runner.directory / f"{label}-browser.json").read_text())
                    self.assertEqual({"result": "PASS", "post_count": 1}, receipt)

    def test_shared_acceptance_keeps_six_previews_five_boot_witnesses_and_matched_ka(self):
        import behavior_audio_runner as audio
        for drift in (False, True):
            with self.subTest(drift=drift), tempfile.TemporaryDirectory() as temporary:
                runner = bench.Runner.__new__(bench.Runner)
                runner.directory = Path(temporary)
                runner.journal, runner.browser, runner.http = Mock(), Mock(), Mock()
                runner.journal.value = {"baseline": {"backup": {"voiceVolume": 50}}}
                runner.args = SimpleNamespace(suite="acceptance", microphone="fixture", real_v1_off=True)
                runner.camera, runner.capture_finished, runner.plan = Mock(), False, {}
                display = snapshot()["display"]
                runner.http.display.side_effect = lambda: dict(display)
                events, observed = [], {}

                def save(change, current):
                    self.assertEqual(display, current)
                    display.update(change)
                    return {"result": "PASS"}

                def collect(owner, case, mic, previous):
                    self.assertEqual(previous, len(observed) or None)
                    events.append(case["label"])
                    observed[case["label"]] = dict(display)
                    if drift:
                        display["freq"] ^= 1
                    return len(observed)

                runner.browser.save_display.side_effect = save
                runner.preview = lambda label, *args: events.append(label)
                with patch.object(audio, "collect_audio_phase", side_effect=collect):
                    if drift:
                        with self.assertRaisesRegex(bench.BehaviorFailure, "did not survive"):
                            audio.run_audio_cases(runner, palette_trials=runner.colors)
                        self.assertEqual(events, ["custom_a_saved", "ka"])
                        continue
                    audio.run_audio_cases(runner, palette_trials=runner.colors)
                self.assertEqual(events, ["custom_a_saved", "ka", "custom_a_rebooted",
                    "custom_b_saved", "detector_zero", "custom_b_rebooted",
                    "band_colors_saved", "x", "band_colors_rebooted", "speaker_zero", "recovery"])
                self.assertEqual(observed["ka"], observed["speaker_zero"])
                self.assertEqual(observed["ka"], observed["recovery"])
                self.assertEqual(runner.journal.display_intent.call_count, 4)

    def test_required_color_save_does_not_admit_concurrent_noop(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.journal, runner.browser, runner.http = Mock(), Mock(), Mock()
        runner.http.display.return_value = snapshot()["display"]
        patch = {"freq": runner.http.display.return_value["freq"]}
        with self.assertRaisesRegex(bench.Incomplete, "requires a settings change"):
            runner.save_display(patch, "fixture", require_change=True)
        runner.journal.display_intent.assert_not_called()
        runner.browser.save_display.assert_not_called()

    def test_ignored_palette_save_is_observed_but_cannot_establish_a_required_control(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.directory, runner.plan = self.directory, {"previews": []}
        runner.args = SimpleNamespace(suite="acceptance", evidence_only=True)
        runner.journal = bench.RecoveryJournal.create(self.directory, IDENTITY, snapshot(), profiles(), USB_IDENTITY)
        runner.browser, runner.http, runner.wait, runner.mode = Mock(), Mock(), Mock(), Mock()
        runner.status = Mock(return_value={**IDENTITY, "mode": "maintenance"})
        runner.http.preview_start.return_value = (10, 15)
        actual = snapshot()["display"]
        runner.http.display.return_value = actual
        runner.browser.save_display.return_value = {"result": "CAPTURED", "post_count": 1,
            "post_status": 200, "blocked_requests": [], "readback": actual}
        runner.colors()
        self.assertEqual([r["display_readback"] for r in runner.plan["previews"]], [actual] * 6)
        receipt = json.loads((self.directory / "custom_a-browser.json").read_bytes())
        self.assertNotEqual(receipt["submitted"], receipt["independent_readback"])
        with self.assertRaisesRegex(bench.Incomplete, "Required display setup"):
            runner.save_display(bench.trial_patch("magenta", bench.BARS_A), "control")

    def test_acceptance_keeps_rebooted_preview_with_actual_readback_and_guards_later_writes(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.directory, runner.plan = self.directory, {"previews": []}
        runner.args = SimpleNamespace(suite="acceptance", evidence_only=True)
        runner.journal = bench.RecoveryJournal.create(self.directory, IDENTITY, snapshot(), profiles(), USB_IDENTITY)
        runner.browser, runner.http, runner.wait = Mock(), Mock(), Mock()
        runner.status = Mock(return_value={**IDENTITY, "mode": "maintenance"})
        runner.http.preview_start.return_value = (10, 15)
        saved = snapshot()["display"]
        runner.http.display.side_effect = lambda: dict(saved)

        def save(patch, current):
            self.assertEqual(current, saved)
            saved.update(patch)
            return {"result": "CAPTURED", "post_count": 1, "post_status": 200,
                    "mutation_outcome": "confirmed", "blocked_requests": [], "readback": dict(saved)}

        runner.browser.save_display.side_effect = save
        with self.assertRaisesRegex(bench.Incomplete, "unowned value"):
            runner.colors(exercise_boot=lambda: saved.update(freq=0x001F))
        previews = json.loads((self.directory / "observations.json").read_bytes())["previews"]
        self.assertEqual([row["label"] for row in previews], ["custom_a_saved", "custom_a_rebooted"])
        self.assertEqual(previews[0]["display_readback"]["freq"], bench.SENTINELS["magenta"])
        self.assertEqual(previews[1]["display_readback"]["freq"], 0x001F)
        self.assertEqual(previews[1]["expected_frequency_colors"]["24.150"], "magenta")
        self.assertEqual(runner.browser.save_display.call_count, 1)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name).resolve()

    def fixture(self, *failures):
        return Fixture(self.directory, failures)

    def test_real_coordinator_journals_before_save_then_restores_original_state(self):
        fixture = self.fixture()
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual(fixture.status_value["mode"], "normal")
        self.assertEqual(fixture.events.count("browser_write"), 1)
        self.assertEqual(fixture.events.count("restore_write"), 1)
        self.assertLess(fixture.events.index("profiles_backup"), fixture.events.index("browser_write"))
        self.assertEqual(fixture.events[-1], "usb_close")

    def test_restoration_rejects_changed_usb_bytes_with_equal_content(self):
        fixture = self.fixture("usb_representation_drift")
        result = fixture.execute()
        self.assertEqual(result["restoration"], "unverified")
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertIn("usb_profile_bytes", result["error"])

    def test_each_independent_cleanup_failure_still_reaches_restoration_and_usb_close(self):
        for failure in ("camera_close", "camera_verify", "browser_close", "replay_close", "capture_record"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), [failure])
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(result["restoration"], "verified")
                self.assertEqual(fixture.config, fixture.initial)
                self.assertTrue(result["cleanup_errors"])
                self.assertEqual(fixture.events[-1], "usb_close")

    def test_multiple_cleanup_failures_do_not_mask_restoration(self):
        fixture = self.fixture("camera_close", "browser_close", "replay_close", "capture_record", "usb_close")
        result = fixture.execute()
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(len(result["cleanup_errors"]), 5)
        self.assertEqual(fixture.config, fixture.initial)

    def test_restoration_finishes_between_recording_stop_and_video_verification(self):
        for failures in ((), ("camera_verify",), ("restore",)):
            with self.subTest(failures=failures), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory).resolve(), failures)
                result = fixture.execute()
                self.assertLess(fixture.events.index("camera_close"), fixture.events.index("restore_write"))
                self.assertLess(fixture.events.index("restore_write"), fixture.events.index("camera_verify"))
                self.assertEqual(fixture.events.count("restore_write"), 1)
                if "restore" not in failures:
                    self.assertEqual(result["restoration"], "verified")
                    self.assertEqual(fixture.config, fixture.initial)
                    # The complete post-reboot comparison also precedes media work.
                    self.assertLess(max(index for index, value in enumerate(fixture.events)
                                        if value == "profiles_backup"), fixture.events.index("camera_verify"))
                else:
                    self.assertEqual(result["restoration"], "unverified")
                    journal = bench.RecoveryJournal.load(fixture.directory)
                    self.assertEqual(journal.value["restoration_error"],
                                     "Original display fields could not be restored")
                    self.assertEqual(result["cleanup_errors"], [])

    def test_partial_baseline_or_camera_start_cannot_send_a_setting_write(self):
        for failure in ("snapshot", "profiles_backup", "camera_start"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), [failure])
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertNotIn("browser_write", fixture.events)
                self.assertNotIn("restore_write", fixture.events)
                self.assertEqual(fixture.status_value["mode"], "normal")
                self.assertEqual(fixture.events[-1], "usb_close")

    def test_initial_unavailable_or_wrong_identity_cannot_start_admission_writes(self):
        for unavailable in (False, True):
            with self.subTest(unavailable=unavailable), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), ["startup_unavailable"] if unavailable else [])
                if not unavailable:
                    fixture.status_value["git"] = "7654321"
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(result["restoration"], "not_needed")
                self.assertIsNone(fixture.runner.journal)
                self.assertFalse((Path(directory) / "recovery.json").exists())
                self.assertTrue(all(event in ("status_probe", "usb_close") for event in fixture.events))
                self.assertEqual(fixture.events[-1], "usb_close")

    def test_uncertain_browser_commit_is_not_retried_and_is_restored(self):
        fixture = self.fixture("browser_uncertain")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(fixture.events.count("browser_write"), 1)
        self.assertEqual(fixture.events.count("restore_write"), 1)
        self.assertEqual(fixture.config, fixture.initial)

    def test_independent_readback_catches_false_browser_success(self):
        fixture = self.fixture("browser_false_success")
        result = fixture.execute()
        self.assertEqual(result["result"], "FAIL")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)

    def test_newer_setting_after_backup_is_never_adopted_as_owned(self):
        fixture = self.fixture("prewrite_drift")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertNotIn("browser_write", fixture.events)
        self.assertNotIn("restore_write", fixture.events)
        self.assertEqual(fixture.config["display"]["freq"], 0x001F)

    def test_recovery_record_failure_does_not_skip_usb_close(self):
        fixture = self.fixture("restore", "recovery_record")
        result = fixture.execute()
        self.assertEqual(result["restoration"], "unverified")
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertTrue(any(row.startswith("recovery record:") for row in result["cleanup_errors"]))
        self.assertEqual(fixture.events[-1], "usb_close")

    def test_wrong_firmware_identity_prevents_even_read_only_admission(self):
        fixture = self.fixture()
        fixture.status_value["image"] = "123456789"
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(fixture.events, ["usb_close"])

    def test_unowned_change_is_preserved_and_prevents_success(self):
        fixture = self.fixture("unowned_display")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "unverified")
        self.assertEqual(fixture.config["display"]["bogey"], 0x07E0)
        self.assertEqual(fixture.config["display"]["freq"], fixture.initial["display"]["freq"])
        self.assertIn("display.bogey", result["error"])

    def test_third_value_in_owned_field_refuses_restore_write(self):
        fixture = self.fixture("unowned_owned_field")
        result = fixture.execute()
        self.assertEqual(result["restoration"], "unverified")
        self.assertNotIn("restore_write", fixture.events)
        self.assertEqual(fixture.config["display"]["freq"], 0x001F)

    def test_failed_restore_command_is_attempted_once_and_link_closes(self):
        first = self.fixture("restore")
        first.execute()
        # A new host invocation resumes the saved journal. The failure below
        # must not trigger an automatic second restore in execute.finally.
        recovered = self.fixture("restore")
        recovered.config["display"]["freq"] = 0xF800
        result = recovered.execute(command="restore")
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "unverified")
        self.assertEqual(recovered.events.count("restore_write"), 1)
        self.assertEqual(recovered.events[-1], "usb_close")

    def test_proven_failure_remains_failure_after_successful_recovery(self):
        fixture = self.fixture("proven_failure")
        result = fixture.execute()
        self.assertEqual(result["result"], "FAIL")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)

    def test_later_restore_never_replaces_the_qualification_verdict(self):
        for failure, expected in (("proven_failure", "FAIL"), ("browser_uncertain", "INCOMPLETE")):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory).resolve(), [failure])
                first = fixture.execute()
                original = (fixture.directory / "result.json").read_bytes()
                self.assertEqual(first["result"], expected)
                recovered = fixture.execute(command="restore")
                self.assertEqual(recovered["result"], "PASS")
                self.assertEqual(recovered["operation"], "restore")
                self.assertEqual((fixture.directory / "result.json").read_bytes(), original)
                self.assertEqual(json.loads((fixture.directory / "restoration-result.json").read_text()), recovered)

    def test_restore_reuses_saved_custom_connection_when_not_overridden(self):
        fixture = self.fixture()
        custom = {"base_url": "http://fixture-dut.local:8080", "ssid": "Fixture Bench"}
        self.assertEqual(fixture.execute(**custom)["result"], "PASS")
        journal = bench.RecoveryJournal.load(self.directory)
        self.assertEqual(journal.value["connection"], custom)
        self.assertEqual(fixture.execute(command="restore", base_url=None, ssid=None)["result"], "PASS")
        self.assertEqual(fixture.runner.connection, custom)
        self.assertEqual(fixture.runner.http.base_url, custom["base_url"])

    def test_preview_ignores_transient_busy_but_rejects_an_unexpected_boot(self):
        before = {**IDENTITY, "mode": "maintenance", "busy": False}
        runner = bench.Runner.__new__(bench.Runner)
        runner.directory, runner.plan = self.directory, {"previews": []}
        runner.http = SimpleNamespace(preview_start=lambda: (1, 2), request=lambda *_: {})
        runner.wait = lambda *_: None
        runner.status = Mock(side_effect=[before, {**before, "busy": True}])
        runner.preview("fixture", {"freq": bench.SENTINELS["magenta"]}, bench.BARS_A, False)
        self.assertEqual(len(runner.plan["previews"]), 1)
        runner.status = Mock(side_effect=[before, {**before, "boot": before["boot"] + 1}])
        with self.assertRaises(bench.BehaviorFailure):
            runner.preview("fixture", {"freq": bench.SENTINELS["magenta"]}, bench.BARS_A, False)

    def test_zero_visual_checks_cannot_publish_or_exit_successfully(self):
        result = self.fixture().execute(analysis=[])
        self.assertEqual(result["result"], "INCOMPLETE")
        with patch.object(bench, "analyze", return_value=[]):
            self.assertEqual(bench.main(["analyze", "--out-dir", str(self.directory)]), 2)

    def test_missing_or_duplicate_required_check_cannot_pass(self):
        names = sorted(bench.required_checks("colors"))
        for selected in (names[:-1], names + names[:1], ["invented"]):
            with self.subTest(selected=selected), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory))
                result = fixture.execute(analysis=[{"result": "PASS", "check": name} for name in selected])
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(result["restoration"], "verified")

    def test_profile_campaign_uses_journal_before_each_mutation_and_reboots_before_reload(self):
        fixture = Fixture(self.directory, suite="profiles")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("profiles"))
        self.assertEqual(fixture.documents, {})
        self.assertNotIn("camera_start", fixture.events)
        self.assertLess(fixture.events.index("collision_close"), fixture.events.index("mode:normal"))
        self.assertLess(fixture.events.index("mode:normal"), fixture.events.index("profile_reload"))
        self.assertEqual(fixture.events.count("profile_delete"), 1)
        self.assertNotIn("recovery_delete", fixture.events)

    def test_profile_name_reuse_cannot_authorize_a_later_runs_document(self):
        journals = []
        for suffix in ("first", "second"):
            folder = self.directory / suffix
            folder.mkdir()
            fixture = Fixture(folder, suite="profiles")
            self.assertEqual(fixture.execute()["result"], "PASS")
            journals.append(bench.RecoveryJournal.load(folder))
        first, second = [j.value["profile_intents"][0]["after"] for j in journals]
        self.assertEqual(first["name"], second["name"])
        self.assertNotEqual(first["description"], second["description"])
        with self.assertRaisesRegex(bench.Incomplete, "unowned content"):
            journals[0].owned_profile({second["name"]: second}, fixture.config["slots"])

    def test_profile_name_aliases_or_slot_references_never_admit_create(self):
        from behavior_browser import profile_storage_document
        for source in ("catalog", "slot"):
            with self.subTest(source=source):
                folder = self.directory / source
                folder.mkdir()
                fixture = Fixture(folder, suite="profiles")
                alias = bench.TEMPORARY_PROFILE.upper()
                if source == "catalog":
                    fixture.documents[alias] = profile_storage_document(alias, "Original")
                else:
                    fixture.config["slots"]["slots"][0]["profile"] = alias
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertIn("already occupied", result["error"])
                self.assertNotIn("profile_create", fixture.events)
                self.assertNotIn("recovery_delete", fixture.events)

    def test_profile_uncertain_edit_recovers_once_after_pages_close(self):
        fixture = Fixture(self.directory, ("profile_edit_lost",), suite="profiles")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.documents, {})
        self.assertEqual(fixture.events.count("profile_edit"), 1)
        self.assertEqual(fixture.events.count("recovery_delete"), 1)
        self.assertLess(fixture.events.index("browser_close"), fixture.events.index("recovery_delete"))

    def test_unguarded_or_uncertain_profile_input_cannot_authorize_later_actions(self):
        for change in ({}, {"result": "INCOMPLETE"}, {"blocked_requests": ["duplicate_write"]},
                       {"post_count": 0}, {"browser_closed": False}, {"post_status": None}):
            with self.subTest(change=change), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), suite="profiles")
                receipt = dict(result="CAPTURED", post_status=409, post_count=1, mutation_outcome="rejected",
                               browser_closed=True, blocked_requests=[], response={"error": "busy"})
                receipt.update(change)
                with patch.object(fixture.Browser, "profile_collision", return_value=receipt):
                    result = fixture.execute(evidence_only=True)
                self.assertEqual(result["result"], "INCOMPLETE" if change else "CAPTURED", result)
                self.assertEqual(result["checks"], [])
                self.assertEqual(result["restoration"], "verified")
                self.assertEqual(fixture.events.count("profile_delete"), int(not change))
                self.assertEqual(json.loads((Path(directory) / "profiles_collision-browser.json").read_bytes()), receipt)

    def test_profile_external_edit_and_unresolved_delete_are_preserved_without_retry(self):
        for failure in ("profile_foreign_edit", "profile_delete_failed", "collision_close"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), [failure], suite="profiles")
                result = fixture.execute()
                self.assertNotEqual(result["result"], "PASS")
                if failure == "collision_close":
                    self.assertEqual(result["restoration"], "verified")
                    self.assertLess(fixture.events.index("browser_close"), fixture.events.index("recovery_delete"))
                else:
                    self.assertEqual(result["restoration"], "unverified")
                    self.assertEqual(len(fixture.documents), 1)
                    self.assertNotIn("recovery_delete", fixture.events)

    def test_unconfirmed_profile_browser_shutdown_blocks_device_recovery_writes(self):
        fixture = Fixture(self.directory, ("profile_edit_lost", "browser_close"), suite="profiles")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "unverified")
        self.assertNotIn("recovery_delete", fixture.events)
        self.assertEqual(len(fixture.documents), 1)
        self.assertEqual(fixture.events[-1], "usb_close")

    def test_recovery_receipts_distinguish_rejection_from_unknown_without_retry(self):
        for fault, outcome in ((bench.DeviceHttpError("/api/v1/profile/delete", 400, {"error": "Invalid JSON"}), "rejected"),
                               (TimeoutError("response lost"), "unknown"), (None, "responded")):
            with self.subTest(outcome=outcome), tempfile.TemporaryDirectory() as directory:
                runner = bench.Runner.__new__(bench.Runner)
                runner.directory = Path(directory)
                runner.http = SimpleNamespace(request=Mock(side_effect=fault, return_value={"success": True}))
                runner.recovery_write("profile-delete", "/api/v1/profile/delete", {"name": "Temporary"})
                runner.http.request.assert_called_once_with("/api/v1/profile/delete", {"name": "Temporary"})
                files = list(runner.directory.glob("recovery-profile-delete-*.json"))
                self.assertEqual(len(files), 1)
                receipt = json.loads(files[0].read_text())
                self.assertEqual(receipt["outcome"], outcome)
                if outcome == "rejected":
                    self.assertEqual(receipt["status"], 400)
                    self.assertEqual(receipt["response"], {"error": "Invalid JSON"})
                elif outcome == "unknown":
                    self.assertEqual(receipt["exception_type"], "TimeoutError")
                    self.assertNotIn("response", receipt)

    def test_warning_scope_preserves_defaults_and_restores_after_collection_failure(self):
        self.assertEqual(bench.required_checks("warning"), set(bench.WARNING_CHECKS))
        self.assertFalse(set(bench.WARNING_CHECKS) & bench.required_checks("all"))
        fixture = Fixture(self.directory, suite="warning")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(fixture.config, fixture.initial)
        self.assertIn("camera_start", fixture.events)
        with tempfile.TemporaryDirectory() as temporary:
            fixture = Fixture(Path(temporary), ("audio_collection",), suite="warning")
            result = fixture.execute()
            self.assertEqual(result["result"], "INCOMPLETE")
            self.assertEqual(result["restoration"], "verified")
            self.assertEqual(fixture.config, fixture.initial)

    def test_jbv1_uses_existing_camera_and_restores_before_independent_analysis(self):
        fixture = Fixture(self.directory, suite="jbv1")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1"))
        self.assertLess(fixture.events.index("camera_start"), fixture.events.index("jbv1_collect"))
        self.assertLess(fixture.events.index("jbv1_restore"),
                        max(index for index, event in enumerate(fixture.events) if event == "restore_write"))
        self.assertLess(fixture.events.index("usb_close"), fixture.events.index("jbv1_analysis"))

    def test_jbv1_timing_reuses_camera_and_restores_before_android_and_pixel_analysis(self):
        fixture = Fixture(self.directory, suite="jbv1-timing")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1-timing"))
        self.assertLess(fixture.events.index("camera_start"), fixture.events.index("jbv1-timing_collect"))
        self.assertLess(fixture.events.index("jbv1_restore"), fixture.events.index("usb_close"))
        self.assertLess(fixture.events.index("usb_close"), fixture.events.index("jbv1-timing_analysis"))

    def test_jbv1_settings_restores_without_starting_camera_or_replay(self):
        fixture = Fixture(self.directory, suite="jbv1-settings")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1-settings"))
        self.assertNotIn("camera_start", fixture.events)
        self.assertLess(fixture.events.index("jbv1_restore"), fixture.events.index("usb_close"))

    def test_programming_suite_requires_wire_and_live_restoration_without_camera_analysis(self):
        fixture=Fixture(self.directory,suite="jbv1-programming")
        result=fixture.execute()
        self.assertEqual(result["result"],"PASS",result)
        self.assertEqual(result["restoration"],"verified")
        self.assertEqual(fixture.config,fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]},bench.required_checks("jbv1-programming"))
        self.assertNotIn("camera_start",fixture.events)
        self.assertNotIn("jbv1-programming_analysis",fixture.events)
        self.assertLess(fixture.events.index("jbv1-programming_collect"),fixture.events.index("jbv1_restore"))
        self.assertLess(fixture.events.index("jbv1_restore"),fixture.events.index("usb_close"))

    def test_profile_editor_suite_reuses_recovery_without_camera(self):
        fixture=Fixture(self.directory,suite="jbv1-profiles")
        result=fixture.execute()
        self.assertEqual(result["result"],"PASS",result)
        self.assertEqual(result["restoration"],"verified")
        self.assertEqual(fixture.config,fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]},bench.required_checks("jbv1-profiles"))
        self.assertNotIn("camera_start",fixture.events)
        self.assertNotIn("jbv1-profiles_analysis",fixture.events)
        self.assertLess(fixture.events.index("jbv1-profiles_collect"),fixture.events.index("jbv1_restore"))

    def test_profile_editor_failure_retains_dut_and_app_recovery(self):
        with tempfile.TemporaryDirectory() as temporary:
            fixture=Fixture(Path(temporary),("jbv1_collection",),suite="jbv1-profiles")
            result=fixture.execute()
            self.assertEqual(result["result"],"INCOMPLETE")
            self.assertEqual(result["restoration"],"verified")
            self.assertEqual(fixture.config,fixture.initial)
            self.assertIn("jbv1_restore",fixture.events)

    def test_programming_failure_keeps_independent_dut_and_android_recovery(self):
        for failure in ("jbv1_collection","jbv1_restoration"):
            with self.subTest(failure=failure),tempfile.TemporaryDirectory() as temporary:
                fixture=Fixture(Path(temporary),(failure,),suite="jbv1-programming")
                result=fixture.execute()
                self.assertEqual(result["result"],"INCOMPLETE")
                self.assertEqual(result["restoration"],"unverified" if failure=="jbv1_restoration" else "verified")
                self.assertEqual(fixture.config,fixture.initial)
                self.assertIn("jbv1_restore",fixture.events)
                self.assertIn("usb_close",fixture.events)

    def test_sweep_suite_requires_cache_cleanup_and_live_restoration_without_camera(self):
        fixture=Fixture(self.directory,suite="jbv1-sweeps")
        result=fixture.execute()
        self.assertEqual(result["result"],"PASS",result)
        self.assertEqual(result["restoration"],"verified")
        self.assertEqual(fixture.config,fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]},bench.required_checks("jbv1-sweeps"))
        self.assertIn("jbv1_sweep_cache_cleanup",bench.required_checks("jbv1-sweeps"))
        self.assertNotIn("camera_start",fixture.events)
        self.assertNotIn("jbv1-sweeps_analysis",fixture.events)
        self.assertLess(fixture.events.index("jbv1-sweeps_collect"),fixture.events.index("jbv1_restore"))
        self.assertLess(fixture.events.index("jbv1_restore"),fixture.events.index("usb_close"))

    def test_quiet_handoff_uses_shared_recovery_without_camera(self):
        fixture = Fixture(self.directory, suite="jbv1-quiet-handoff")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1-quiet-handoff"))
        self.assertNotIn("camera_start", fixture.events)
        self.assertNotIn("jbv1-quiet-handoff_analysis", fixture.events)
        self.assertLess(fixture.events.index("jbv1-quiet-handoff_collect"), fixture.events.index("jbv1_restore"))
        self.assertLess(fixture.events.index("jbv1_restore"), fixture.events.index("usb_close"))

    def test_quiet_failure_keeps_independent_android_and_dut_recovery(self):
        for failure in ("jbv1_collection", "jbv1_restoration"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                fixture = Fixture(Path(temporary), (failure,), suite="jbv1-quiet-handoff")
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(result["restoration"], "unverified" if failure == "jbv1_restoration" else "verified")
                self.assertEqual(fixture.config, fixture.initial)
                self.assertIn("jbv1_restore", fixture.events)
                self.assertIn("usb_close", fixture.events)

    def test_new_observation_suites_keep_camera_and_independent_source_app_dut_recovery(self):
        for suite in ("jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
            for failures in ((), ("jbv1_collection",), ("jbv1_restoration",)):
                with self.subTest(suite=suite,failures=failures), tempfile.TemporaryDirectory() as temporary:
                    fixture=Fixture(Path(temporary),failures,suite=suite)
                    result=fixture.execute()
                    self.assertEqual(result["result"],"INCOMPLETE" if failures else "PASS",result)
                    self.assertEqual(result["restoration"],"unverified" if failures==("jbv1_restoration",) else "verified")
                    self.assertEqual(fixture.config,fixture.initial)
                    self.assertIn("camera_start",fixture.events)
                    self.assertIn("jbv1_restore",fixture.events)
                    self.assertIn("usb_close",fixture.events)
                    if not failures:
                        self.assertEqual({r["check"] for r in result["checks"]},bench.required_checks(suite))

    def test_new_model_suites_refuse_missing_input_before_output_or_device_lease(self):
        for suite in ("jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
            target=self.directory/suite
            with self.subTest(suite=suite),patch.object(bench,"Runner") as runner,patch.object(bench,"DutLease") as lease,redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    bench.main(["run","--suite",suite,"--git",IDENTITY["git"],"--image",IDENTITY["image"],
                        "--android-serial","fixture","--android-observer-apk-sha256","a"*64,"--out-dir",str(target)])
                runner.assert_not_called();lease.assert_not_called();self.assertFalse(target.exists())

    def test_quiet_cli_requires_explicit_model_before_output_or_lease(self):
        target = self.directory / "quiet"
        with patch.object(bench, "Runner") as runner, patch.object(bench, "DutLease") as lease, redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                bench.main(["run", "--suite", "jbv1-quiet-handoff", "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                    "--android-serial", "fixture", "--android-observer-apk-sha256", "a"*64, "--out-dir", str(target)])
        runner.assert_not_called()
        lease.assert_not_called()
        self.assertFalse(target.exists())

    def test_profile_cli_model_is_required_before_creating_output_or_lease(self):
        target=self.directory/"profiles"
        with patch.object(bench,"Runner") as runner,patch.object(bench,"DutLease") as lease,redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                bench.main(["run","--suite","jbv1-profiles","--git",IDENTITY["git"],"--image",IDENTITY["image"],
                    "--android-serial","fixture","--android-observer-apk-sha256","a"*64,"--out-dir",str(target)])
        runner.assert_not_called();lease.assert_not_called();self.assertFalse(target.exists())

    def test_sweep_write_suite_requires_eight_distinct_checks_and_shared_camera_free_recovery(self):
        fixture = Fixture(self.directory, suite="jbv1-sweep-writes")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual(len(bench.required_checks("jbv1-sweep-writes")), 8)
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1-sweep-writes"))
        self.assertNotIn("camera_start", fixture.events)
        self.assertNotIn("jbv1-sweep-writes_analysis", fixture.events)
        self.assertLess(fixture.events.index("jbv1-sweep-writes_collect"), fixture.events.index("jbv1_restore"))
        self.assertLess(fixture.events.index("jbv1_restore"), fixture.events.index("usb_close"))

    def test_sweep_write_failure_keeps_independent_android_and_dut_return(self):
        for failure in ("jbv1_collection", "jbv1_restoration"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                fixture = Fixture(Path(temporary), (failure,), suite="jbv1-sweep-writes")
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(result["restoration"], "unverified" if failure == "jbv1_restoration" else "verified")
                self.assertEqual(fixture.config, fixture.initial)
                self.assertIn("jbv1_restore", fixture.events)
                self.assertIn("usb_close", fixture.events)

    def test_sweep_write_cli_requires_explicit_six_slots_before_output_or_lease(self):
        from test_jbv1_sweep_write_contract import MODEL
        for selected in (None, {**MODEL, "sweepDefinitions": MODEL["sweepDefinitions"][:2]}):
            with self.subTest(selected=selected), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                args = ["run", "--suite", "jbv1-sweep-writes", "--git", IDENTITY["git"],
                    "--image", IDENTITY["image"], "--android-serial", "fixture",
                    "--android-observer-apk-sha256", "a" * 64, "--out-dir", str(root / "output")]
                if selected is not None:
                    source = root / "two-slots.json"
                    source.write_text(json.dumps(selected))
                    args.extend(["--detector-model", str(source)])
                with patch.object(bench, "Runner") as runner, patch.object(bench, "DutLease") as lease, redirect_stderr(io.StringIO()):
                    with self.assertRaises(SystemExit):
                        bench.main(args)
                runner.assert_not_called()
                lease.assert_not_called()
                self.assertFalse((root / "output").exists())

    def test_sweep_write_cli_admits_model_hash_and_default_space_while_profiles_stay_two_slot(self):
        from test_jbv1_sweep_write_contract import MODEL
        root = self.directory / "repo"
        replay = root / "tools/v1replay/.build/v1replay"
        replay.parent.mkdir(parents=True)
        replay.write_bytes(b"fixture executable")
        source = self.directory / "six-slots.json"
        source.write_text(json.dumps(MODEL))
        with patch.object(bench, "ROOT", root), patch.object(bench, "require_space") as space, \
                patch.object(bench, "Runner") as runner, patch.object(bench, "DutLease", return_value=nullcontext()), \
                patch.object(bench.signal, "signal"), redirect_stdout(io.StringIO()):
            runner.return_value.execute.return_value = {"result": "PASS", "restoration": "verified"}
            result = bench.main(["run", "--suite", "jbv1-sweep-writes", "--git", IDENTITY["git"],
                "--image", IDENTITY["image"], "--android-serial", "fixture",
                "--android-observer-apk-sha256", "a" * 64, "--detector-model", str(source),
                "--out-dir", str(self.directory / "write-run")])
        self.assertEqual(result, 0)
        self.assertEqual(space.call_args.args[1], 1_000_000_000)
        self.assertEqual(runner.call_args.args[0].detector_model_sha256, hashlib.sha256(source.read_bytes()).hexdigest())
        from jbv1_profiles import load_detector_model
        with self.assertRaises(ValueError):
            load_detector_model(source)

    def test_real_cli_keeps_two_and_six_slot_admission_separate_before_creating_output(self):
        from test_jbv1_sweep_write_contract import MODEL
        six = deepcopy(MODEL)
        six.update(mainVolume=4, mutedVolume=0, savedMainVolume=4, savedMutedVolume=0)
        two = {**six, "sweepDefinitions": six["sweepDefinitions"][:2]}
        cases = [("jbv1-sweep-writes", two), *[(suite, six) for suite in
            ("jbv1-profiles", "jbv1-quiet-handoff", "jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display")]]
        for index, (suite, model) in enumerate(cases):
            with self.subTest(suite=suite), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                source, output = root / "explicit-model.json", root / "output"
                source.write_text(json.dumps(model))
                result = subprocess.run([sys.executable, str(Path(bench.__file__).resolve()), "run",
                    "--suite", suite, "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                    "--android-serial", "fixture-serial", "--android-observer-apk-sha256", "a"*64,
                    "--detector-model", str(source), "--out-dir", str(output)],
                    capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 2, (suite, result.stdout, result.stderr))
                self.assertIn("detector-model", result.stderr)
                self.assertFalse(output.exists(), suite)
        help_result = subprocess.run([sys.executable, str(Path(bench.__file__).resolve()), "--help"],
            capture_output=True, text=True, timeout=15, check=True)
        for suite, _ in cases:
            self.assertIn(suite, help_result.stdout)
        self.assertIn("jbv1-multiple-alerts", help_result.stdout)
        self.assertIn("jbv1-dut-reset", help_result.stdout)

    def test_model_cli_binds_replay_and_explicit_model_before_collection(self):
        from test_jbv1_alerts import MODEL
        root=self.directory/"repo"
        replay=root/"tools/v1replay/.build/v1replay"
        replay.parent.mkdir(parents=True)
        replay.write_bytes(b"fixture executable")
        source=self.directory/"two-slots.json";source.write_text(json.dumps(MODEL))
        for suite in ("jbv1-quiet-handoff", "jbv1-background", "jbv1-live-interruption",
                      "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
            with self.subTest(suite=suite), patch.object(bench,"ROOT",root), patch.object(bench,"require_space") as space, \
                    patch.object(bench,"Runner") as runner, patch.object(bench,"DutLease",return_value=nullcontext()), \
                    patch.object(bench.signal,"signal"), redirect_stdout(io.StringIO()):
                runner.return_value.execute.return_value={"result":"PASS","restoration":"verified"}
                result=bench.main(["run","--suite",suite,"--git",IDENTITY["git"],"--image",IDENTITY["image"],
                    "--android-serial","fixture","--android-observer-apk-sha256","a"*64,
                    "--detector-model",str(source),"--out-dir",str(self.directory/suite)])
                self.assertEqual(result,0)
                self.assertEqual(space.call_args.args[1],(1 if suite == "jbv1-quiet-handoff" else 12)*1_000_000_000)
                self.assertEqual(runner.call_args.args[0].suite,suite)
                self.assertEqual(Path(runner.call_args.args[0].replay_executable),replay)
                self.assertEqual(Path(runner.call_args.args[0].replay_executable).read_bytes(),b"fixture executable")
                self.assertEqual(runner.call_args.args[0].detector_model_sha256,hashlib.sha256(source.read_bytes()).hexdigest())
                if suite in ("jbv1-dut-reset", "jbv1-multiple-alerts"):
                    self.assertEqual(len(bench.required_checks(suite)),6)
                elif suite == "jbv1-dark-display":
                    self.assertEqual(len(bench.required_checks(suite)),5)

    def test_sweep_cli_admits_default_space_before_runner(self):
        root=self.directory/"repo"
        replay=root/"tools/v1replay/.build/v1replay"
        replay.parent.mkdir(parents=True)
        replay.write_bytes(b"fixture executable")
        with patch.object(bench,"ROOT",root),patch.object(bench,"require_space") as space, \
                patch.object(bench,"Runner") as runner,patch.object(bench,"DutLease",return_value=nullcontext()), \
                patch.object(bench.signal,"signal"),redirect_stdout(io.StringIO()):
            runner.return_value.execute.return_value={"result":"PASS","restoration":"verified"}
            result=bench.main(["run","--suite","jbv1-sweeps","--git",IDENTITY["git"],"--image",IDENTITY["image"],
                "--android-serial","fixture","--android-observer-apk-sha256","a"*64,
                "--out-dir",str(self.directory/"sweeps")])
        self.assertEqual(result,0)
        self.assertEqual(space.call_args.args[1],1_000_000_000)

    def test_jbv1_controls_extends_core_camera_checks_and_restores_before_analysis(self):
        fixture = Fixture(self.directory, suite="jbv1-controls")
        result = fixture.execute()
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertEqual({row["check"] for row in result["checks"]}, bench.required_checks("jbv1-controls"))
        self.assertLess(fixture.events.index("camera_start"), fixture.events.index("jbv1-controls_collect"))
        self.assertLess(fixture.events.index("jbv1_restore"), fixture.events.index("usb_close"))
        self.assertLess(fixture.events.index("usb_close"), fixture.events.index("jbv1-controls_analysis"))

    def test_focused_soft_mute_suite_reuses_core_and_requires_its_separate_physical_check(self):
        fixture = Fixture(self.directory, suite="jbv1-soft-mute")
        result = fixture.execute()
        self.assertEqual(result["result"],"PASS",result)
        self.assertEqual(result["restoration"],"verified")
        self.assertEqual({row["check"] for row in result["checks"]},bench.required_checks("jbv1-soft-mute"))
        self.assertNotIn("jbv1_detector_volume_range",bench.required_checks("jbv1-soft-mute"))
        self.assertLess(fixture.events.index("usb_close"),fixture.events.index("jbv1-soft-mute_analysis"))

    def test_jbv1_settings_failure_still_restores_device_and_keeps_original_failure(self):
        fixture = Fixture(self.directory, ("jbv1_collection",), suite="jbv1-settings")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)
        self.assertIn("jbv1_restore", fixture.events)
        self.assertIn("usb_close", fixture.events)

    def test_jbv1_timing_failure_keeps_independent_android_and_dut_recovery(self):
        for failure in ("jbv1_before_app_snapshot", "jbv1_collection", "jbv1_restoration"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                fixture = Fixture(Path(temporary), (failure,), suite="jbv1-timing")
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertIn("jbv1_restore", fixture.events)
                self.assertIn("usb_close", fixture.events)
                self.assertEqual(result["restoration"],
                                 "unverified" if failure == "jbv1_restoration" else "verified")

    def test_jbv1_app_failure_never_skips_dut_recovery_or_becomes_a_pass(self):
        for failure in ("jbv1_before_app_snapshot", "jbv1_collection", "jbv1_restoration"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                fixture = Fixture(Path(temporary), (failure,), suite="jbv1")
                result = fixture.execute()
                self.assertEqual(result["result"], "INCOMPLETE", result)
                self.assertEqual(fixture.config, fixture.initial)
                self.assertIn("jbv1_restore", fixture.events)
                if failure != "jbv1_before_app_snapshot":
                    self.assertIn("restore_write", fixture.events)
                self.assertEqual(result["restoration"],
                                 "unverified" if failure == "jbv1_restoration" else "verified")

    def test_jbv1_recovery_import_failure_still_restores_owned_dut_fields(self):
        fixture = Fixture(self.directory, suite="jbv1")
        self.assertEqual(fixture.execute()["result"], "PASS")
        fixture.config["display"]["freq"] = 0xF800
        original_import = __import__

        def failed_import(name, *args, **kwargs):
            if name == "jbv1":
                raise ImportError("fixture unavailable Android adapter")
            return original_import(name, *args, **kwargs)

        with patch("builtins.__import__", side_effect=failed_import):
            with self.assertRaisesRegex(bench.Incomplete, "Android restoration"):
                fixture.runner.restore()
        self.assertEqual(fixture.config, fixture.initial)

    def test_audio_suites_capture_and_restore_without_issuing_a_product_verdict(self):
        for suite in ("audio", "k-volume"):
            with self.subTest(suite=suite), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), suite=suite)
                result = fixture.execute()
                self.assertEqual(result["result"], "CAPTURED", result)
                self.assertEqual(result["product_review"], "PENDING")
                self.assertEqual(result["scope"], suite)
                self.assertEqual(result["checks"], [])
                self.assertEqual(fixture.config, fixture.initial)
                self.assertEqual(result["restoration"], "verified")
                self.assertNotIn("display_analysis", fixture.events)
                self.assertLess(fixture.events.index("camera_start"), fixture.events.index("audio_collect"))
                self.assertLess(fixture.events.index("audio_collect"), fixture.events.index("restore_write"))
                self.assertIn("usb_close", fixture.events)

    def test_single_run_api_distinguishes_capture_from_product_review_without_camera(self):
        args = ["run", "--suite", "profiles", "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                "--out-dir", str(self.directory)]
        def finish(runner):
            self.assertTrue(runner.args.evidence_only)
            runner.checks.append({"check": "diagnostic", "result": "FAIL"})
            return runner.finish_files(True, None, "verified", [])
        with (patch.object(bench, "require_space"), patch.object(bench, "private_output", return_value=self.directory),
              patch.object(bench, "LoggedLink"), patch.object(bench.Runner, "execute", finish),
              patch.object(bench, "progress")):
            code = bench.main(args, evidence_only=True, held_lease=SimpleNamespace(fd=12))
        self.assertEqual(code, 0)
        report = json.loads((self.directory / "result.json").read_text())
        self.assertEqual(report["result"], "CAPTURED")
        self.assertEqual(report["product_review"], "PENDING")
        self.assertEqual(report["checks"][0]["result"], "FAIL")

    def test_evidence_only_closes_files_and_restores_without_a_product_verdict(self):
        for failures in ((), ("audio_collection",), ("camera_verify",), ("restore",), ("usb_close",)):
            with self.subTest(failures=failures), tempfile.TemporaryDirectory() as directory:
                fixture = Fixture(Path(directory), failures, suite="audio")
                with patch.object(bench, "result_status", side_effect=AssertionError("graded evidence")):
                    result = fixture.execute(evidence_only=True)
                self.assertEqual(result["result"], "INCOMPLETE" if failures else "CAPTURED", result)
                self.assertEqual(result["product_review"], "PENDING")
                self.assertNotIn("required_checks", result)
                self.assertIn("restore_write", fixture.events)
                self.assertNotIn("audio_analysis", fixture.events)
                self.assertEqual(result, json.loads((Path(directory) / "result.json").read_text()))

    def test_audio_incomplete_collection_restores_without_passing(self):
        fixture = Fixture(self.directory, ("audio_collection",), suite="audio")
        result = fixture.execute()
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["restoration"], "verified")
        self.assertEqual(fixture.config, fixture.initial)

    def test_earlier_optical_failure_survives_later_analysis_exception(self):
        result = self.fixture("analysis_late_failure").execute(analysis=[{"result": "FAIL", "check": "early_pixels"}])
        self.assertEqual(result["result"], "FAIL")
        self.assertEqual(result["checks"], [{"result": "FAIL", "check": "early_pixels"}])
        self.assertIn("Visual analysis incomplete", result["error"])


def observation_plan(suite="all"):
    previews = [{"label": name + suffix, "request_before_ns": 1_000_000_000,
                 "request_after_ns": 1_100_000_000, "ended_ns": 40_100_000_000,
                 "expected_frequency_colors": {}, "expected_bars": []}
                for name in ("custom_a", "custom_b", "band_colors")
                for suffix in ("_saved", "_rebooted")] if suite != "clearance" else []
    replays = [{"name": f"{scenario}-{persist}", "scenario": scenario, "persistence_s": persist,
                "result_file": f"{scenario}-{persist}/behavior_replay_result.json",
                "tails": [{}] * (2 if scenario == "clearance" else 1)}
               for persist in (0, 3) for scenario in ("persistence", "clearance")] if suite != "colors" else []
    return {"schema": 1, "suite": suite, "previews": previews, "replays": replays,
            "capture_completed": True, "timing_tolerance_s": .35}


class AcceptanceAdmissionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name).resolve()

    def test_selected_replay_requires_shared_ownership_and_matching_address(self):
        selected_device, other = snapshot()["devices"]["devices"]
        peer = SimpleNamespace(address=selected_device["address"], executable=self.directory / "selected-replay")
        peer.executable.write_bytes(b"fixture")
        lease = SimpleNamespace(fd=12)
        owner = dict(held_lease=lease, shared_session=SimpleNamespace(lease=lease),
                     replay_peer=peer, evidence_only=True)
        output = self.directory / "run"
        args = ["run", "--out-dir", str(output), "--suite", "jbv1", "--android-serial", "fixture",
                "--android-observer-apk-sha256", "a" * 64, "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                "--release-package", str(self.directory), "--replay-address", peer.address, "--real-v1-off"]
        with patch.object(bench, "Runner") as runner, patch.object(bench, "require_space"), \
                patch.object(bench, "qualify_candidate") as candidate, patch.object(bench.signal, "signal"), \
                redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            for argv, options in ((args, dict(owner, shared_session=None)), (args, dict(owner, evidence_only=False)),
                                  (args[:-1], owner), (args[:-2] + [other["address"], "--real-v1-off"], owner)):
                with self.assertRaises(SystemExit):
                    bench.main(argv, **options)
            self.assertFalse(output.exists())
            runner.assert_not_called()
            candidate.assert_not_called()
            runner.return_value.execute.return_value = {"result": "CAPTURED", "restoration": "verified"}
            self.assertEqual(bench.main(args, **owner), 0)
            selected = runner.call_args.args[0]
            self.assertIs(selected.replay_peer, peer)
            self.assertEqual(Path(selected.replay_executable), peer.executable)
            self.assertIs(candidate.call_args.args[0], selected)

    def test_display_replay_uses_selected_executable_and_rejects_another_detector(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.directory = self.directory
        selected_device, other = snapshot()["devices"]["devices"]
        runner.args = SimpleNamespace(replay_executable="fixture-replay",
                                      replay_peer=SimpleNamespace(address=selected_device["address"]))
        runner.status = Mock(return_value=dict(IDENTITY))
        runner.mode, runner.http, runner.journal = Mock(), Mock(), Mock()
        runner.plan = {"replays": []}
        with patch.object(bench, "ReplaySession") as replay:
            replay.return_value.finish.return_value = {"lifecycle_completed": True}
            replay.return_value.hold_quiet.return_value = {}
            runner.run_replay("clearance-0", "clearance", 0)
            self.assertEqual(replay.call_args.args[0], Path("fixture-replay"))
        runner.http.request.return_value = {"address": other["address"]}
        with self.assertRaisesRegex(bench.Incomplete, "selected replay peer"):
            runner.observe_replay_target()
        runner.journal.admit_replay_target.assert_not_called()

    def candidate(self):
        root = self.directory / "repo"
        (root / ".artifacts").mkdir(parents=True)
        (root / "scripts").mkdir()
        (root / "scripts/behavior_bench.py").write_text("fixture runner")
        (root / "scripts/usb_profiles.py").write_text("fixture USB")
        (root / "scripts/fatfs_names.py").write_text("fixture filename rules")
        (root / ".artifacts/ci-gate-passed.sha").write_text("a" * 40)
        retained = self.directory / "retained"
        retained.mkdir()
        elf = b"fixture exact ELF"
        image = hashlib.sha256(elf).hexdigest()
        binary = bytearray(208)
        binary[0] = 0xE9
        binary[176:208] = bytes.fromhex(image)
        (retained / "firmware.bin").write_bytes(binary)
        (retained / "firmware.elf").write_bytes(elf)
        identity = {"head": "a" * 40, "image": image, "ci_result": "PASS", "ci_exit": 0,
                    "files": {name: hashlib.sha256((retained / name).read_bytes()).hexdigest()
                              for name in ("firmware.bin", "firmware.elf")}}
        (retained / "identity.json").write_text(json.dumps(identity))
        args = SimpleNamespace(candidate_manifest=None, firmware=str(retained / "firmware.bin"),
                               git="a" * 7, image=image[:9])
        return root, retained, identity, args

    def test_jbv1_rejects_observation_only_backend_before_creating_run_or_starting_hardware(self):
        for suite in bench.JBV1_SUITES:
            with self.subTest(suite=suite):
                base = ["run", "--suite", suite, "--android-serial", "fixture-tablet",
                        "--android-observation", "uiautomator", "--git", IDENTITY["git"],
                        "--image", IDENTITY["image"], "--out-dir", str(self.directory / "new-jbv1")]
                with patch.object(bench, "Runner") as runner, patch.object(bench, "DutLease") as lease, \
                        redirect_stderr(io.StringIO()) as error:
                    with self.assertRaises(SystemExit) as caught:
                        bench.main(base)
                self.assertEqual(caught.exception.code, 2)
                self.assertIn("explicit semantic app control", error.getvalue())
                runner.assert_not_called()
                lease.assert_not_called()
                self.assertFalse((self.directory / "new-jbv1").exists())

    def test_audio_cli_requires_same_candidate_microphone_and_fixture_admission(self):
        base = ["run", "--suite", "audio", "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                "--out-dir", str(self.directory / "new-audio")]
        incomplete = ([], ["--firmware", "/fixture/firmware.bin"],
                      ["--firmware", "/fixture/firmware.bin", "--microphone", "Fixture"],
                      ["--firmware", "/fixture/firmware.bin", "--real-v1-off"])
        for extra in incomplete:
            with self.subTest(extra=extra), patch.object(bench, "Runner") as runner, \
                    patch.object(bench, "qualify_candidate") as qualify, redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    bench.main(base + extra)
                self.assertEqual(caught.exception.code, 2)
                runner.assert_not_called()
                qualify.assert_not_called()
        self.assertFalse((self.directory / "new-audio").exists())

    def test_audio_cli_admits_candidate_and_twelve_gb_before_starting_runner(self):
        root = self.directory / "repo"
        replay = root / "tools/v1replay/.build/v1replay"
        replay.parent.mkdir(parents=True)
        replay.write_bytes(b"fixture executable")
        order = []
        def qualify(*_):
            order.append("candidate")
        def start(args, directory):
            order.append("runner")
            self.assertEqual(args.suite, "audio")
            self.assertEqual(args.microphone, "Fixture")
            self.assertTrue(args.real_v1_off)
            return SimpleNamespace(execute=lambda: {"result": "PASS", "restoration": "verified"})
        with patch.object(bench, "ROOT", root), patch.object(bench, "qualify_candidate", side_effect=qualify), \
                patch.object(bench, "require_space") as space, patch.object(bench, "Runner", side_effect=start), \
                patch("behavior_audio.prepare_microphone_recorder", side_effect=lambda: order.append("recorder")), \
                patch.object(bench, "DutLease", return_value=nullcontext()), patch.object(bench.signal, "signal"), \
                redirect_stdout(io.StringIO()):
            result = bench.main(["run", "--suite", "audio", "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                                 "--out-dir", str(self.directory / "audio"), "--firmware", "/fixture/firmware.bin",
                                 "--microphone", "Fixture", "--real-v1-off"])
        self.assertEqual(result, 0)
        self.assertEqual(order, ["candidate", "recorder", "runner"])
        self.assertEqual(space.call_args.args[1], 12_000_000_000)

    def test_warning_cli_requires_candidate_and_fixture_but_never_microphone_preflight(self):
        root = self.directory / "repo"
        replay = root / "tools/v1replay/.build/v1replay"
        replay.parent.mkdir(parents=True)
        replay.write_bytes(b"fixture executable")
        base = ["run", "--suite", "warning", "--git", IDENTITY["git"], "--image", IDENTITY["image"],
                "--out-dir", str(self.directory / "warning")]
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            bench.main(base)
        with patch.object(bench, "ROOT", root), patch.object(bench, "qualify_candidate") as candidate, \
                patch.object(bench, "require_space") as space, patch.object(bench, "Runner") as runner, \
                patch("behavior_audio.prepare_microphone_recorder") as microphone, \
                patch.object(bench, "DutLease", return_value=nullcontext()), patch.object(bench.signal, "signal"), \
                redirect_stdout(io.StringIO()):
            runner.return_value.execute.return_value = {"result": "PASS", "restoration": "verified"}
            self.assertEqual(bench.main(base + ["--firmware", "/fixture/firmware.bin", "--real-v1-off"]), 0)
            candidate.assert_called_once()
            microphone.assert_not_called()
            self.assertEqual(space.call_args.args[1], 5_000_000_000)

    def test_exact_candidate_is_separate_from_dirty_host_tool_identity(self):
        root, _, identity, args = self.candidate()
        font = root / "include/FreeSansBold24pt7b.h"
        font.parent.mkdir()
        font.write_bytes(b"fixture camera reader font")
        with patch.object(bench, "ROOT", root), patch.object(bench.subprocess, "check_output", side_effect=["b" * 40, b" M scripts/behavior_bench.py"]):
            receipt = bench.qualify_candidate(args, self.directory)
        self.assertEqual(receipt["candidate"], identity)
        self.assertEqual(receipt["host_head"], "b" * 40)
        self.assertTrue(receipt["host_worktree_dirty"])
        self.assertIn("scripts/usb_profiles.py", receipt["host_files"])
        self.assertEqual(receipt["host_files"]["scripts/fatfs_names.py"],
                         hashlib.sha256(b"fixture filename rules").hexdigest())
        self.assertEqual(receipt["host_files"]["include/FreeSansBold24pt7b.h"],
                         hashlib.sha256(b"fixture camera reader font").hexdigest())

    def test_wrong_ci_artifact_or_embedded_image_is_rejected_before_device(self):
        for failure in ("ci", "artifact", "descriptor", "git", "image"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as subdirectory:
                self.directory = Path(subdirectory)
                root, retained, identity, args = self.candidate()
                if failure == "ci":
                    (root / ".artifacts/ci-gate-passed.sha").write_text("b" * 40)
                elif failure == "artifact":
                    (retained / "firmware.bin").write_bytes(b"corrupt")
                elif failure == "descriptor":
                    binary = bytearray((retained / "firmware.bin").read_bytes())
                    binary[176] ^= 1
                    (retained / "firmware.bin").write_bytes(binary)
                    identity["files"]["firmware.bin"] = hashlib.sha256(binary).hexdigest()
                    (retained / "identity.json").write_text(json.dumps(identity))
                elif failure == "git":
                    args.git = "b" * 7
                else:
                    args.image = "b" * 9
                with patch.object(bench, "ROOT", root), patch.object(bench, "LoggedLink") as link:
                    with self.assertRaises(bench.Incomplete):
                        bench.qualify_candidate(args, self.directory)
                    link.assert_not_called()

    def test_shared_dut_lease_excludes_other_runs_and_does_not_inherit_radio_fd(self):
        from run_window import V1_RADIO_LEASE_FD_ENV
        path = self.directory / "dut.lock"
        with patch.dict(os.environ, {V1_RADIO_LEASE_FD_ENV: "invalid-radio-descriptor"}):
            with bench.DutLease(path):
                with self.assertRaises(bench.Incomplete):
                    with bench.DutLease(path):
                        self.fail("second independent run acquired the DUT")
            self.assertEqual(os.environ[V1_RADIO_LEASE_FD_ENV], "invalid-radio-descriptor")
            with bench.DutLease(path):
                pass

    def test_cycle_completion_requires_full_unique_checks_and_verified_restore(self):
        for failure in (None, "missing", "restore", "fail", "interrupt"):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                path = Path(directory).resolve()
                calls = []
                def factory(args, child):
                    calls.append((child.name, args.campaign_baseline))
                    number = len(calls)
                    def execute():
                        if number == 2 and failure == "interrupt":
                            raise KeyboardInterrupt("fixture host stopped")
                        checks = [{"check": name, "result": "PASS"} for name in bench.required_checks("profiles")]
                        if number == 2 and failure == "missing":
                            checks.pop()
                        return {"result": "FAIL" if number == 2 and failure == "fail" else "PASS", "scope": "profiles",
                                "restoration": "unverified" if number == 2 and failure == "restore" else "verified", "checks": checks}
                    return SimpleNamespace(execute=execute)
                args = SimpleNamespace(suite="profiles", cycles=3)
                result = bench.run_cycles(args, path, factory)
                self.assertEqual(result["result"], "PASS" if failure is None else "FAIL" if failure == "fail" else "INCOMPLETE")
                self.assertEqual(len(calls), 3 if failure is None else 2)
                self.assertIsNone(calls[0][1])
                self.assertEqual(calls[1][1], str(path / "cycle-0001"))
                manifest = json.loads((path / "campaign.json").read_text())
                self.assertEqual(manifest["active_cycle"], None if failure is None else "cycle-0002")
                self.assertFalse(result["full_hardware_coverage"])

    def test_campaign_recovery_only_targets_interrupted_cycle_and_preserves_original_verdict(self):
        (self.directory / "cycle-0002").mkdir()
        original = {"schema": 1, "requested_cycles": 3, "active_cycle": "cycle-0002", "result": "INCOMPLETE"}
        bench.atomic_json(self.directory / "campaign.json", original)
        bench.atomic_json(self.directory / "result.json", original)
        factory = Mock(return_value=SimpleNamespace(execute=lambda: {"result": "PASS", "restoration": "verified"}))
        bench.restore_campaign(SimpleNamespace(command="restore"), self.directory, factory)
        self.assertEqual(factory.call_args.args[1], self.directory / "cycle-0002")
        self.assertEqual(json.loads((self.directory / "result.json").read_text()), original)
        self.assertEqual(json.loads((self.directory / "campaign.json").read_text()), original)


class WarningNativeFrameTests(unittest.TestCase):
    def frames(self):
        pts = [1. + index * .005 for index in range(11)]
        host = [1_000_000_000 + index * 5_000_000 for index in range(11)]
        return SimpleNamespace(host=host, pts=pts, video=Path("fixture.mov"),
                               rows=[{"frame_seq": index + 100, "source_pts_value": index * 150}
                                     for index in range(11)],
                               decoder=Mock(side_effect=lambda _path, when: (when, "original pixels")))

    def test_every_original_native_frame_is_retained_once_with_exact_identity(self):
        frames = self.frames()
        result = bench._warning_native_frames(frames, 1_025_000_000)
        self.assertEqual([row["frame_seq"] for row in result], list(range(100, 111)))
        self.assertEqual([row["host_capture_ns"] for row in result], frames.host)
        self.assertEqual([row["video_pts_seconds"] for row in result], frames.pts)
        self.assertEqual([row["source_frame"] for row in result], frames.rows)
        self.assertEqual(frames.decoder.call_count, 11)

    def test_missing_duplicate_out_of_order_or_wrong_decoded_frame_is_rejected(self):
        for change in (lambda frames: frames.rows[5].update(frame_seq=106),
                       lambda frames: frames.rows[5].update(frame_seq=104),
                       lambda frames: frames.host.__setitem__(5, frames.host[4]),
                       lambda frames: frames.host.__setitem__(6, frames.host[4]),
                       lambda frames: frames.decoder.configure_mock(
                           side_effect=lambda _path, when: (when + .005, "wrong frame")),
                       lambda frames: frames.decoder.configure_mock(
                           side_effect=lambda _path, when: (float("nan"), "invalid timestamp"))):
            with self.subTest(change=change):
                frames = self.frames()
                change(frames)
                with self.assertRaises(bench.CaptureError):
                    bench._warning_native_frames(frames, 1_025_000_000)
        with self.assertRaises(bench.CaptureError):
            bench._warning_native_frames(self.frames(), 1_025_000_001)


class WarningEvidenceTests(unittest.TestCase):
    def setUp(self):
        from test_behavior_audio_runner import fixture
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        case = {"label": "warning", "phrase": "k", "band": "K", "frequency": 24150, "speaker": 0, "detector": 0}
        base, proof, _, identity = fixture(self.directory, case)
        destination = self.directory / "warning"
        destination.mkdir()
        for name in ("replay_scenario.json", "behavior_replay_result.json", "launch-intent.json"):
            (destination / name).write_bytes((base / "replay" / name).read_bytes())
        replay_path = destination / "behavior_replay_result.json"
        replay = json.loads(replay_path.read_text())
        for row in replay["events"]:
            for key in ("hostMonotonicNs", "requestedHostMonotonicNs"):
                if row.get(key, 0) >= 107_000_000_000:
                    row[key] += 4_000_000_000
        bench.atomic_json(replay_path, replay)
        bench.atomic_json(destination / "warning-input.json", bench.warning_scenario())
        command = json.loads((destination / "launch-intent.json").read_text())
        command["command"].append("--quiet-after-complete")
        bench.atomic_json(destination / "launch-intent.json", command)
        target = f"replay-target-{proof['normal_before']['boot']}.json"
        bench.atomic_json(self.directory / target, proof["target_capture"])
        self.proof = {key: deepcopy(proof[key]) for key in ("normal_before", "normal_after", "idle", "tail", "admitted_target")}
        self.proof.update(proof["configured"], target_file=target)
        for key in ("release_before_ns", "release_after_ns"):
            self.proof["idle"][key] += 4_000_000_000
        for key in ("clear_accepted_ns", "idle_accepted_ns"):
            self.proof["tail"][key] += 4_000_000_000
        self.proof["tail"]["observed_until_ns"] = self.proof["tail"]["idle_accepted_ns"] + 30_100_000_000
        self.plan = {"suite": "warning", "capture_completed": True, "identity": identity, "warning": self.proof}
        self.resolved_band("k")

    def resolved_band(self, band):
        # Authored input uses "K"; the shipping Swift resolved evidence uses
        # AlertBand.name ("k") in both samples and expected delivery rows.
        path = self.directory / "warning/replay_scenario.json"
        resolved = json.loads(path.read_text())
        for row in resolved["samples"]:
            row["alerts"][0]["band"] = band
        bench.atomic_json(path, resolved)
        raw = path.read_bytes()
        sha = hashlib.sha256(raw).hexdigest()
        replay_path = self.directory / "warning/behavior_replay_result.json"
        replay = json.loads(replay_path.read_text())
        for row in replay["events"]:
            if row["state"] == "scenario_resolved":
                row.update(sha256=sha, byteCount=len(raw))
            elif row["state"] == "configured":
                row["scenarioSha256"] = sha
            elif row["state"] == "stimulus_requested":
                row["expected"]["alerts"][0]["band"] = band
        bench.atomic_json(replay_path, replay)
        self.seal()

    def seal(self):
        names = ["warning/warning-input.json", "warning/replay_scenario.json", "warning/behavior_replay_result.json",
                 "warning/launch-intent.json", self.proof["target_file"]]
        self.proof["artifacts"] = {name: hashlib.sha256((self.directory / name).read_bytes()).hexdigest() for name in names}

    def test_complete_warning_evidence_pins_first_zero_delay_and_quiet_tail(self):
        proof = bench.warning_evidence(self.directory, self.plan)
        self.assertEqual(proof["expected_onset_ns"], 120_100_000_000)
        self.assertGreater(proof["tail"]["observed_until_ns"], proof["expected_onset_ns"] + 12_500_000_000)

    def test_authored_uppercase_band_is_not_the_shipping_resolved_schema(self):
        self.resolved_band("K")
        with self.assertRaisesRegex(bench.Incomplete, "Warning resolved stimulus differs"):
            bench.warning_evidence(self.directory, self.plan)

    def test_incomplete_wrong_boot_hash_and_short_silence_are_rejected(self):
        original = deepcopy(self.plan)
        for mutation in (lambda: self.plan.update(capture_completed=False),
                         lambda: self.proof["normal_after"].update(boot=99),
                         lambda: self.proof["admitted_target"].update(session_generation=99),
                         lambda: self.proof["idle"].update(release_before_ns=130_000_000_000),
                         lambda: self.proof["tail"].update(observed_until_ns=120_000_000_000),
                         lambda: self.proof["artifacts"].update({"warning/warning-input.json": "wrong"})):
            self.plan = deepcopy(original)
            self.proof = self.plan["warning"]
            mutation()
            with self.assertRaises(bench.Incomplete):
                bench.warning_evidence(self.directory, self.plan)

    def test_accepted_packet_or_disconnect_during_warning_silence_is_rejected(self):
        path = self.directory / "warning/behavior_replay_result.json"
        original = json.loads(path.read_text())
        for row in ({"state": "notification_accepted", "characteristic": "B2CE", "payloadHex": "", "hostMonotonicNs": 125_000_000_000},
                    {"state": "session_transport", "active": False, "observerHostMonotonicNs": 125_000_000_000}):
            replay = deepcopy(original)
            replay["events"].append(row)
            bench.atomic_json(path, replay)
            self.seal()
            with self.assertRaises((bench.Incomplete, bench.CaptureError)):
                bench.warning_evidence(self.directory, self.plan)


class AnalysisTests(unittest.TestCase):
    def test_cli_refuses_partial_acceptance_and_campaign_reanalysis(self):
        for kind in ("acceptance", "profiles", "audio", "jbv1", "jbv1-timing", "campaign"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as directory:
                path = Path(directory).resolve()
                filename = "campaign.json" if kind == "campaign" else "observations.json"
                (path / filename).write_text(json.dumps({"suite": kind}))
                with patch.object(bench, "analyze") as analyze:
                    with self.assertRaises(bench.Incomplete):
                        bench.main(["analyze", "--out-dir", str(path)])
                    analyze.assert_not_called()

    def test_cli_camera_evidence_error_exits_incomplete_without_masking_other_errors(self):
        import behavior_capture
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory).resolve()
            (path / "observations.json").write_text(json.dumps(observation_plan()))
            argv = ["behavior_bench.py", "analyze", "--out-dir", str(path)]
            for error in (behavior_capture.CaptureError("fixture camera evidence missing"),
                          RuntimeError("fixture unrelated programming error")):
                output = io.StringIO()
                with self.subTest(error=type(error).__name__), patch.object(sys, "argv", argv), \
                        patch.object(behavior_capture, "RecordedFrames", side_effect=error), redirect_stdout(output):
                    if isinstance(error, behavior_capture.CaptureError):
                        with self.assertRaises(SystemExit) as caught:
                            runpy.run_path(str(bench.ROOT / "scripts/behavior_bench.py"), run_name="__main__")
                        self.assertEqual(caught.exception.code, 2)
                        self.assertIn("INCOMPLETE", output.getvalue())
                    else:
                        with self.assertRaisesRegex(RuntimeError, "unrelated programming error"):
                            runpy.run_path(str(bench.ROOT / "scripts/behavior_bench.py"), run_name="__main__")

    def test_declared_suite_requires_all_unique_observations_and_timing(self):
        for suite in ("all", "colors", "clearance"):
            bench.validate_plan(observation_plan(suite))
        mutations = (
            lambda p: p["previews"].pop(),
            lambda p: p["previews"].append(p["previews"][0]),
            lambda p: p["previews"].__setitem__(1, p["previews"][0]),
            lambda p: p["previews"][0].update(ended_ns=2_000_000_000),
            lambda p: p["previews"][0].update(request_after_ns=1_600_000_001),
            lambda p: p["replays"].pop(),
            lambda p: p["replays"].append(p["replays"][0]),
            lambda p: p["replays"][1].update(tails=[{}]),
            lambda p: p["replays"][0].update(result_file="../other.json"),
        )
        for mutation in mutations:
            plan = observation_plan()
            mutation(plan)
            with self.assertRaises(bench.Incomplete):
                bench.validate_plan(plan)

    def test_actual_analysis_retains_first_failure_when_later_decoding_stops(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "observations.json").write_text(json.dumps(observation_plan("colors")))

            class Frames:
                registration = {}

                def __init__(self, _path):
                    self.calls = 0

                def decoded_samples(self, *args, **kwargs):
                    self.calls += 1
                    if self.calls > 4:
                        raise bench.Incomplete("fixture later decode stopped")
                    return []

            checks = []
            with patch.object(bench, "RecordedFrames", Frames), patch.object(bench, "progress", lambda _: None), \
                    patch.object(bench, "evaluate_palette", return_value={"result": "FAIL", "reason": "fixture wrong color"}):
                with self.assertRaises(bench.Incomplete):
                    bench.analyze(path, checks=checks)
            self.assertEqual(len(checks), 1)
            self.assertEqual(checks[0]["result"], "FAIL")
            saved = json.loads((path / "visual-result.json").read_text())
            self.assertEqual(saved["result"], "FAIL")
            self.assertFalse(saved["analysis_completed"])


if __name__ == "__main__":
    unittest.main()
