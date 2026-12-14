"""Shared idle-camera admission retains fresh SCAN on the product replay boot."""
from copy import deepcopy
import unittest
from unittest.mock import Mock, patch

import behavior_bench as bench
from test_behavior_shared_session import DeferredFiles, SharedSessionFixture


class IdleCameraTests(SharedSessionFixture, unittest.TestCase):
    def test_first_shared_warning_registers_only_on_the_recipe_normal_boot(self):
        with self.session() as session:
            fixture = self.fixture("first-warning")
            fixture.suite = "warning"
            result = fixture.execute(shared_session=session, evidence_only=True)
            self.return_status = deepcopy(fixture.status_value)
            self.assertEqual(result["result"], "CAPTURED", result)
            plan = fixture.runner.plan
            self.assertEqual(plan["shared_session"]["admission"], "fresh")
            self.assertEqual(plan["camera_admission"]["normal_status"], plan["fixture_normal_before"])
            self.assertEqual(fixture.camera_started_status, plan["fixture_normal_before"])
            self.assertEqual(fixture.events.count("camera_start"), 1)
            self.assertLess(fixture.events.index("snapshot"), fixture.events.index("camera_start"))
            self.assertLess(fixture.events.index("camera_start"), fixture.events.index("controlled_source_start"))

    def test_shared_acceptance_registers_at_profile_reboot_before_any_preview(self):
        from test_behavior_bench import Fixture
        with self.session() as session:
            first = self.fixture("preceding")
            first.config["backup"]["profiles"] = []
            first.initial = deepcopy(first.config)
            self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
            folder = self.root / "acceptance"
            folder.mkdir()
            fixture = Fixture(folder, suite="acceptance")
            fixture.status_value = deepcopy(first.status_value)
            def audio(runner, *, palette_trials):
                self.assertEqual(palette_trials, runner.colors)
                fixture.events.append("first_preview")
                return []
            with (patch.object(bench.Runner, "clearance"),
                  patch("behavior_audio_runner.run_audio_cases", side_effect=audio)):
                result = fixture.execute(shared_session=session, evidence_only=True)
            self.return_status = deepcopy(fixture.status_value)
            self.assertEqual(result["result"], "CAPTURED", result)
            self.assertEqual(fixture.events.count("camera_start"), 1)
            for earlier, later in (("profile_collision", "mode:normal"), ("mode:normal", "camera_start"),
                                   ("camera_start", "profile_reload"), ("profile_reload", "first_preview")):
                self.assertLess(fixture.events.index(earlier), fixture.events.index(later))
            proof = fixture.runner.plan["camera_admission"]
            self.assertEqual(proof["policy"], bench.PROFILE_CAMERA_POLICY)
            self.assertEqual(proof["normal_status"], fixture.camera_started_status)
            self.assertEqual(proof["normal_status"]["boot"], first.status_value["boot"] + 1)

    def test_camera_finalization_reports_measured_failure_after_verified_return(self):
        detail = "camera video frame rate is below the requested profile (187.195 < 199.0)"
        for deferred in (False, True):
            with self.subTest(deferred=deferred):
                session = bench.SharedDutSession(self.root / f"session-{deferred}", held_lease=self.lease, serial="fixture")
                with session:
                    fixture = self.fixture(f"warning-{deferred}")
                    fixture.suite = "warning"
                    queue = DeferredFiles() if deferred else None
                    with patch.object(fixture.Camera, "finalize", return_value={"result": "CAPTURE_FAILED", "errors": [detail]}):
                        result = fixture.execute(shared_session=session, evidence_only=True, finalizer=queue)
                        if queue:
                            queue.finish()
                            result = result.result()
                    self.return_status = deepcopy(fixture.status_value)
                    self.assertEqual(result["result"], "INCOMPLETE", result)
                    self.assertEqual(result["restoration"], "verified")
                    self.assertEqual(result["cleanup_errors"], [])
                    self.assertEqual(result["error"], detail)

    def test_eligible_cases_register_on_natural_boot_before_controlled_source(self):
        for suite in ("warning", "jbv1", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
            with self.subTest(suite=suite):
                session = bench.SharedDutSession(self.root / ("session-" + suite), held_lease=self.lease, serial="fixture")
                with session:
                    first = self.fixture("before-" + suite)
                    self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
                    incoming = first.status_value["boot"]
                    fixture = self.fixture(suite, prior=first)
                    fixture.suite = suite
                    result = fixture.execute(shared_session=session)
                    self.assertEqual(result["result"], "PASS", result)
                    proof = fixture.runner.plan["camera_admission"]
                    self.assertEqual(proof["policy"], "on_recipe_normal_boot_v1")
                    self.assertEqual(proof["normal_status"]["boot"], incoming + 1)
                    self.assertEqual(proof["normal_status"], fixture.runner.plan["fixture_normal_before"])
                    self.assertEqual(fixture.camera_started_status["boot"], incoming + 1)
                    self.assertEqual(fixture.events.count("camera_start"), 1)
                    self.assertLess(fixture.events.index("camera_start"), fixture.events.index("controlled_source_start"))
                    self.return_status = deepcopy(fixture.status_value)

    def test_deferred_registration_removes_only_the_redundant_boot_pair(self):
        counts = {}
        for defer in (False, True):
            with self.subTest(defer=defer):
                session = bench.SharedDutSession(self.root / str(defer), held_lease=self.lease, serial="fixture")
                with session:
                    first = self.fixture("first-" + str(defer))
                    self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
                    fixture = self.fixture("next-" + str(defer), prior=first)
                    fixture.suite = "jbv1"
                    selected = bench.IDLE_CAMERA_RECIPE_SUITES if defer else frozenset()
                    with patch.object(bench, "IDLE_CAMERA_RECIPE_SUITES", selected):
                        result = fixture.execute(shared_session=session)
                    self.assertEqual(result["result"], "PASS", result)
                    counts[defer] = fixture.status_value["boot"] - first.status_value["boot"]
                    self.return_status = deepcopy(fixture.status_value)
        self.assertEqual(counts[False] - counts[True], 2)

    def test_registration_failure_never_releases_controlled_source(self):
        with self.session() as session:
            first = self.fixture("first")
            self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
            fixture = self.fixture("failed", prior=first, failures=("camera_start",))
            fixture.suite = "jbv1"
            result = fixture.execute(shared_session=session)
            self.assertEqual(result["result"], "INCOMPLETE")
            self.assertEqual(result["restoration"], "verified")
            self.assertNotIn("controlled_source_start", fixture.events)
            self.assertNotIn("camera_admission", fixture.runner.plan)
            self.return_status = deepcopy(fixture.status_value)

    def test_unadmitted_camera_cannot_supply_health_or_optical_evidence(self):
        pending = bench.IdleCameraAdmission(self.root / "not-opened")
        with self.assertRaisesRegex(bench.Incomplete, "before idle registration"):
            pending.mark("controlled_source")
        with self.assertRaisesRegex(bench.Incomplete, "before idle registration"):
            pending.health_problem()
        with self.assertRaisesRegex(bench.Incomplete, "lacks its idle registration"):
            pending.finish(True)
        callback = Mock()
        result = pending.finish(False, after_recording=callback)
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertFalse(pending.directory.exists())
        callback.assert_called_once()

    def test_wrong_boot_or_already_started_source_cannot_admit_pending_camera(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.camera = bench.IdleCameraAdmission(self.root / "unopened-camera")
        normal = {"mode": "normal", "driveReady": True, "boot": 2, "git": "123abcd",
                  "image": "abcdef123", "slot": 0, "persist": 0, "enabled": False}
        runner.replay = None
        runner.capture_finished = False
        runner.status = Mock(return_value={**normal, "boot": 3})
        with patch.object(bench, "CaptureSession") as camera:
            with self.assertRaisesRegex(bench.Incomplete, "observed NORMAL boot"):
                runner.admit_idle_camera(normal)
            camera.assert_not_called()
        runner.replay = object()
        with self.assertRaisesRegex(bench.Incomplete, "precede controlled replay"):
            runner.admit_idle_camera(normal)

    def test_a_complete_checklist_without_camera_admission_remains_incomplete(self):
        with self.session() as session:
            first = self.fixture("first")
            self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
            fixture = self.fixture("forgotten-hook", prior=first)
            fixture.suite = "jbv1"
            def collect_without_camera(runner):
                return [{"check": name, "result": "PASS"} for name in bench.required_checks("jbv1")]
            result = fixture.execute(shared_session=session, collector_override=collect_without_camera)
            self.assertEqual(result["result"], "INCOMPLETE")
            self.assertIn("did not perform its idle registration", result["error"])
            self.assertNotIn("camera_start", fixture.events)
            self.assertEqual(result["restoration"], "verified")
            self.return_status = deepcopy(fixture.status_value)

    def test_a_proven_failure_during_admission_is_preserved_as_failure(self):
        with self.session() as session:
            first = self.fixture("first")
            self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
            fixture = self.fixture("proved-failure", prior=first)
            fixture.suite = "jbv1"
            original = fixture.Camera
            class FailedCamera(original):
                def start(self):
                    super().start()
                    raise bench.BehaviorFailure("proved device contradiction")
            fixture.Camera = FailedCamera
            result = fixture.execute(shared_session=session)
            self.assertEqual(result["result"], "FAIL")
            self.assertEqual(result["restoration"], "verified")
            self.assertNotIn("controlled_source_start", fixture.events)
            self.return_status = deepcopy(fixture.status_value)



class OwnerCameraHookTests(unittest.TestCase):
    """Execute each real owner up to a failed camera admission, before replay."""

    def setUp(self):
        from pathlib import Path
        from tempfile import TemporaryDirectory
        from types import SimpleNamespace
        import jbv1
        self.temp = TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name).resolve()
        self.normal = {"git": "123abcd", "image": "abcdef123", "boot": 12, "mode": "normal",
                       "slot": 0, "persist": 0, "enabled": False, "busy": False, "driveReady": True}
        self.slots = {"enabled": False, "activeSlot": 0, "slots": [{"alertPersist": 0}]}
        self.audio = {"voiceVolume": 0, "speedMuteEnabled": False, "stealthEnabled": False,
                      "alertVolumeFadeEnabled": False}
        self.runner = SimpleNamespace(directory=self.directory, expected=self.normal,
            args=SimpleNamespace(shared_session=object(), real_v1_off=True, suite="jbv1",
                android_serial="fixture", android_observation="observer", adb="not-used",
                android_observer_apk_sha256="a"*64, replay_executable="not-used"),
            camera=bench.IdleCameraAdmission(self.directory / "camera"), capture_finished=False,
            journal=Mock(value={"baseline": {"device": {"proxy_ble": True},
                "obd": {"enabled": False}, "slots": self.slots}}), plan={}, checks=[], replay=None,
            mode=Mock(return_value=self.normal), status=Mock(return_value=self.normal), pump=Mock(),
            browser_open=Mock(), save_display=Mock(), set_persistence=Mock(), recovery_write=Mock(),
            admit_idle_camera=Mock(side_effect=bench.Incomplete("registration sentinel")))
        self.runner.http = SimpleNamespace(request=lambda endpoint, *args, **kwargs:
            deepcopy(self.audio if endpoint == "/api/audio/settings" else self.slots), display=Mock(return_value={}))
        self.driver = SimpleNamespace(observations=[], actions=[], observation_errors=[], wait_results=[],
                                      _record=Mock(), session_id="session", boot_id="boot")
        package = SimpleNamespace(version_name=jbv1.SELECTED_APP_BUILD.get()[0],
                                  version_code=jbv1.SELECTED_APP_BUILD.get()[1])
        from android import parse_ui
        nodes = parse_ui(f'<hierarchy><node package="{jbv1.PACKAGE}" resource-id="{jbv1.PACKAGE}:id/btConnect" '
                         'text="Connect" visible-to-user="true" bounds="[0,0][40,40]"/></hierarchy>')
        self.device = SimpleNamespace(adb="not-used", launch=Mock(), observer_apk_sha256="a"*64,
            info=Mock(return_value=SimpleNamespace(serial="fixture", boot_id="boot", android_release="14", sdk="34")),
            package_info=Mock(return_value=package),
            snapshot=Mock(return_value=SimpleNamespace(boot_id="boot", nodes=nodes, observer_apk_sha256="a"*64,
                                                      foreground_activity=jbv1.PACKAGE + "/.MainActivity")))
        self.driver.device = self.device

    def test_warning_admits_before_replay_construction(self):
        self.runner.args.suite = "warning"
        with patch.object(bench, "ReplaySession") as replay, self.assertRaisesRegex(bench.Incomplete, "registration sentinel"):
            bench.Runner.warning(self.runner)
        self.runner.admit_idle_camera.assert_called_once_with(self.normal)
        replay.assert_not_called()

    def test_base_jbv1_admits_before_replay_construction(self):
        import jbv1 as case
        import behavior_capture
        with patch("android.AndroidDevice.select", return_value=self.device), \
             patch.object(case, "_prepare_awake"), \
             patch.object(case, "Jbv1Driver", return_value=self.driver), \
             patch.object(behavior_capture, "ReplaySession") as replay, \
             self.assertRaisesRegex(bench.Incomplete, "registration sentinel"):
            case.run_round_trip(self.runner)
        self.runner.admit_idle_camera.assert_called_once_with(self.normal)
        replay.assert_not_called()

    def test_multiple_alerts_admits_before_replay_construction(self):
        import jbv1_multiple_alerts as case
        import jbv1_alerts as collector
        import behavior_capture
        from test_jbv1_alerts import MODEL
        self.runner.args.suite = "jbv1-multiple-alerts"
        with patch.object(collector.AndroidDevice, "select", return_value=self.device), \
             patch.object(collector, "_prepare_awake"), \
             patch.object(collector, "Jbv1Driver", return_value=self.driver), \
             patch("jbv1_fixture.copy_model", return_value={"model": MODEL}), \
             patch.object(behavior_capture, "ReplaySession") as replay, \
             self.assertRaisesRegex(bench.Incomplete, "registration sentinel"):
            case.run_multiple_alerts(self.runner)
        self.runner.admit_idle_camera.assert_called_once_with(self.normal)
        replay.assert_not_called()

    def test_reset_admits_before_replay_construction(self):
        import jbv1_dut_reset as case
        from test_jbv1_alerts import MODEL
        self.runner.args.suite = "jbv1-dut-reset"
        body = self.directory / "jbv1"
        body.mkdir()
        proof = {"identity": self.normal, "collection_completed": False}
        with patch.object(case.app, "prepare", return_value=(body, self.driver, proof, 1_800_000)), \
             patch.object(case, "ReplaySession") as replay, \
             self.assertRaisesRegex(bench.Incomplete, "registration sentinel"):
            case._run_reset(self.runner, MODEL)
        self.runner.admit_idle_camera.assert_called_once_with(self.normal)
        replay.assert_not_called()

    def test_dark_admits_before_replay_construction(self):
        import jbv1_dark_display as case
        from test_jbv1_alerts import MODEL
        from types import SimpleNamespace
        self.runner.args.suite = "jbv1-dark-display"
        body = self.directory / "jbv1"
        body.mkdir()
        proof = {"identity": self.normal, "original_process": {"pid": 1}}
        owner = SimpleNamespace(data={"source_started": False, "restoration": "required"}, save=Mock(), policy=Mock())
        with patch.object(case, "copy_model", return_value={"model": MODEL}), \
             patch.object(case.app, "prepare", return_value=(body, self.driver, proof, 1_800_000)), \
             patch.object(case, "Owner", return_value=owner), patch.object(case, "collect_references", return_value={}), \
             patch.object(case, "ReplaySession") as replay, \
             self.assertRaisesRegex(bench.Incomplete, "registration sentinel"):
            case.run_dark(self.runner)
        self.runner.admit_idle_camera.assert_called_once_with(self.normal)
        replay.assert_not_called()


if __name__ == "__main__":
    unittest.main()
