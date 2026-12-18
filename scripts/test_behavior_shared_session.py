"""No hardware. Shared admission cannot outrun rollback or publish early PASS."""
from concurrent.futures import Future
from contextvars import ContextVar
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace
import json
import hashlib
import tempfile
import unittest
from unittest.mock import patch

import behavior_bench as bench
from test_behavior_bench import Fixture, IDENTITY
from test_behavior_state import profiles


class DeferredFiles:
    def __init__(self):
        self.jobs = []

    def submit(self, action, *args):
        future = Future()
        self.jobs.append((future, action, args))
        return future

    def finish(self):
        for future, action, args in self.jobs:
            try:
                future.set_result(action(*args))
            except BaseException as error:
                future.set_exception(error)


class SharedSessionFixture:
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.lease = SimpleNamespace(fd=12)
        self.return_status = {**IDENTITY, "driveReady": True}
        self.return_events = []
        owner = self

        class ReturnLink:
            def __init__(self, port, output, identity):
                self.identity = tuple(identity)
                output.write_bytes(b"fixture return log")

            def finish(self):
                owner.return_events.append("usb_closed")

        class ReturnDevice:
            def __init__(self, client):
                pass

            def status(self):
                return deepcopy(owner.return_status)

            def mode(self, target, original):
                owner.return_events.append(target)
                if owner.return_status["mode"] != target:
                    owner.return_status["mode"] = target
                    owner.return_status["boot"] += 1
                return deepcopy(owner.return_status)

        self.enterContext(patch.object(bench, "LoggedLink", ReturnLink))
        self.enterContext(patch.object(bench.usb, "Device", ReturnDevice))

    def session(self):
        return bench.SharedDutSession(self.root / "session", held_lease=self.lease, serial="fixture")

    def fixture(self, name, *, prior=None, failures=()):
        directory = self.root / name
        directory.mkdir()
        fixture = Fixture(directory, failures=failures)
        fixture.status_value["driveReady"] = True
        if prior is not None:
            fixture.status_value = deepcopy(prior.status_value)
        return fixture


class SharedSessionTests(SharedSessionFixture, unittest.TestCase):
    def test_contiguous_cases_reuse_verified_same_boot_baseline_and_return_normal(self):
        with self.session() as session:
            first = self.fixture("first")
            result = first.execute(shared_session=session)
            self.assertEqual(result["result"], "PASS", result)
            self.assertEqual(first.status_value["mode"], "maintenance")
            self.assertLess(first.events.index("camera_start"), first.events.index("snapshot"))
            self.assertEqual(first.events.count("snapshot"), 2)
            proof = first.runner.plan["durable_return"]
            self.assertEqual(proof, first.runner.journal.value["durable_return"])
            self.assertEqual(proof["policy"], "post_restore_reboot_v1")
            self.assertEqual(proof["baseline_maintenance"]["mode"], "maintenance")
            self.assertEqual(proof["normal_observed"]["mode"], "normal")
            self.assertNotEqual(proof["baseline_maintenance"]["boot"], proof["normal_observed"]["boot"])
            self.assertEqual(proof["final_status"], first.runner.journal.value["final_status"])
            self.assertEqual(proof["usb_profiles_sha256"], hashlib.sha256(session.cache["raw"]).hexdigest())
            self.assertTrue(session.matches_boundary(first.status_value, first.runner.expected))
            second = self.fixture("second", prior=first)
            result = second.execute(shared_session=session)
            self.assertEqual(result["result"], "PASS", result)
            # The second case reuses admission only. Its final durable HTTP
            # snapshot and USB backup remain independently acquired.
            self.assertEqual(second.events.count("snapshot"), 2)
            self.assertEqual(second.events.count("profiles_backup"), 2)
            self.assertEqual(second.runner.plan["shared_session"]["admission"], "cached")
            self.assertEqual(second.runner.plan["shared_session"]["source_child"], str(first.directory))
            self.return_status = deepcopy(second.status_value)
        receipt = json.loads(session.pending_path.read_text())
        self.assertEqual(receipt["restoration"], "verified")
        self.assertEqual(receipt["final_status"]["mode"], "normal")
        self.assertEqual(self.return_events, ["normal", "usb_closed"])

    def test_wrong_boundary_never_authorizes_cached_admission(self):
        with self.session() as session:
            fixture = self.fixture("first")
            self.assertEqual(fixture.execute(shared_session=session)["result"], "PASS")
            status = deepcopy(fixture.status_value)
            for patch_value in ({"boot": status["boot"] + 1}, {"mode": "normal"},
                                {"busy": True}, {"git": "fffffff"}, {"slot": 2}):
                with self.subTest(patch_value=patch_value):
                    self.assertFalse(session.matches_boundary({**status, **patch_value}, fixture.runner.expected))
            self.lease.fd = None
            self.assertFalse(session.matches_boundary(status, fixture.runner.expected))
            self.lease.fd = 12
            self.return_status = status

    def test_initial_boundary_requires_normal_ready_selected_candidate(self):
        with self.session() as session:
            for changed in ({"mode": "maintenance"}, {"driveReady": False}, {"busy": True}, {"image": "fffffffff"}):
                self.assertFalse(session.matches_boundary({**IDENTITY, **changed}, IDENTITY))
            self.assertFalse(session.matches_boundary(IDENTITY, IDENTITY))
            self.assertTrue(session.matches_boundary({**IDENTITY, "driveReady": True}, IDENTITY))

    def test_changed_source_journal_cannot_supply_a_baseline(self):
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                first = self.fixture("first")
                self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
                first.runner.journal.path.write_text("{}")
                second = self.fixture("second", prior=first)
                result = second.execute(shared_session=session)
                self.assertEqual(result["result"], "INCOMPLETE", result)
                self.assertIn("source journal changed", result["error"])
                self.assertEqual(second.events.count("browser_write"), 0)
                self.return_status = deepcopy(second.status_value)
        receipt = json.loads(session.pending_path.read_text())
        self.assertEqual(receipt["pending_child"], str(second.directory))
        self.assertEqual(receipt["final_status"]["mode"], "normal")

    def test_failed_child_cleanup_is_not_reusable_and_outer_still_returns_normal(self):
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                fixture = self.fixture("failed", failures=("restore",))
                result = fixture.execute(shared_session=session)
                self.assertEqual(result["restoration"], "unverified")
                self.assertFalse(session.matches_boundary(fixture.status_value, fixture.runner.expected))
                self.return_status = deepcopy(fixture.status_value)
        receipt = json.loads(session.pending_path.read_text())
        self.assertEqual(receipt["pending_child"], str(fixture.directory))
        self.assertEqual(receipt["restoration"], "required")
        self.assertEqual(receipt["final_status"]["mode"], "normal")

    def test_separate_return_releases_only_the_failed_owner_for_shutdown(self):
        with self.session() as session:
            fixture = self.fixture("failed", failures=("audio_collection", "restore"))
            fixture.suite = "audio"
            directory = fixture.directory
            result = fixture.execute(shared_session=session, evidence_only=True)
            self.assertEqual((result["result"], result["restoration"]), ("INCOMPLETE", "unverified"))
            fixture.failures.clear()
            self.assertEqual(fixture.execute(command="restore")["restoration"], "verified")
            final = deepcopy(fixture.status_value)
            self.return_status = final
            wire = directory / "usb-2.ndjson"
            wire.write_bytes(b"fixture restore log")
            proof = dict(operation="standalone_restore", acquisition="INCOMPLETE", final_status=final,
                         evidence={name: hashlib.sha256((directory / name).read_bytes()).hexdigest()
                                   for name in ("result.json", "restoration-result.json", "recovery.json",
                                                "http-mutations.json", wire.name)})
            receipt = directory / "standalone-return.json"
            pending = json.loads(session.pending_path.read_bytes())

            def refused(child=directory):
                with self.assertRaises(bench.Incomplete):
                    session.accept_verified_standalone_return(child, proof)
                self.assertEqual(session.pending_child, directory)
                self.assertEqual(session.fault, result["error"])

            refused()  # No durable receipt.
            receipt.write_bytes(b"")
            refused()
            bench.atomic_json(receipt, {**proof, "evidence": {}})
            refused()
            bench.atomic_json(receipt, proof)
            refused(self.root / "another")
            with patch.object(self.lease, "fd", None):
                refused()
            with patch.object(session, "pending_readback", object()):
                refused()
            bench.atomic_json(session.pending_path, {**pending, "fault": "different failure"})
            refused()
            bench.atomic_json(session.pending_path, pending)
            for change in ({"acquisition": "CAPTURED"}, {"evidence": {}},
                           {"final_status": {**final, "mode": "maintenance"}},
                           {"final_status": {**final, "driveReady": False}}):
                with self.subTest(change=change), patch.dict(proof, change):
                    bench.atomic_json(receipt, proof)
                    refused()
            refused()  # The last receipt no longer agrees with the verified proof.
            outside = self.root / wire.name
            outside.write_bytes(wire.read_bytes())
            for name in ("../" + wire.name, str(outside)):
                with self.subTest(name=name), patch.dict(proof["evidence"], {name: proof["evidence"][wire.name]}):
                    bench.atomic_json(receipt, proof)
                    refused()
            bench.atomic_json(receipt, proof)
            wire.unlink()
            refused()  # Missing extra evidence.
            wire.symlink_to(outside)
            refused()  # A link with identical bytes cannot stand in for the verified file.
            wire.unlink()
            wire.write_bytes(b"changed")
            refused()
            outside.replace(wire)
            session.accept_verified_standalone_return(directory, proof)
            self.assertFalse(session.matches_boundary(final, session.expected))
            self.assertIsNone(session.pending_child)
            self.assertIsNone(session.fault)
            self.assertEqual(json.loads((directory / "result.json").read_bytes()), result)
        self.assertEqual(json.loads(session.pending_path.read_text())["restoration"], "verified")
        self.assertEqual(self.return_events, ["normal", "usb_closed"])

    def test_deferred_worker_runs_only_files_after_hardware_restoration(self):
        queue = DeferredFiles()
        with self.session() as session:
            fixture = self.fixture("queued")
            context = ContextVar("selected_test_context", default="outside")
            token = context.set("acquisition")
            pending = fixture.execute(shared_session=session, finalizer=queue)
            context.reset(token)
            self.assertIsInstance(pending, Future)
            self.assertFalse(pending.done())
            self.assertFalse((fixture.directory / "result.json").exists())
            self.assertEqual(fixture.runner.journal.value["restoration"], "verified")
            self.assertEqual(fixture.events[-1], "usb_close")
            self.assertNotIn("camera_verify", fixture.events)
            self.return_status = deepcopy(fixture.status_value)
        def analyze(directory, *, tolerance, checks):
            self.assertEqual(context.get(), "acquisition")
            checks.extend({"check": name, "result": "PASS"} for name in bench.required_checks("colors"))
        with patch.object(fixture.runner, "status", side_effect=AssertionError("worker used USB")), \
             patch.object(fixture.runner, "restore", side_effect=AssertionError("worker restored hardware")), \
             patch.object(fixture.runner.http, "request", side_effect=AssertionError("worker used HTTP")), \
             patch.object(bench, "analyze", side_effect=analyze):
            queue.finish()
        self.assertEqual(pending.result()["result"], "PASS")
        self.assertIn("camera_verify", fixture.events)

    def test_unchanged_programming_reuses_its_observed_test_boot(self):
        with self.session() as session:
            fixture = self.fixture("programming")
            fixture.suite = "jbv1-programming"
            def collect(runner):
                runner.mode("normal")
                runner.mode("maintenance")
                return [{"check": name, "result": "PASS"} for name in bench.required_checks(fixture.suite)]
            result = fixture.execute(shared_session=session, collector_override=collect)
            self.assertEqual(result["result"], "PASS", result)
            self.assertEqual(fixture.events.count("mode:normal"), 1)
            self.assertEqual(fixture.events.count("snapshot"), 2)
            proof = fixture.runner.plan["durable_return"]
            self.assertNotEqual(proof["normal_observed"]["boot"], proof["baseline_maintenance"]["boot"])
            self.assertEqual(json.loads((fixture.directory / "http-mutations.json").read_text()), [])
            self.return_status = deepcopy(fixture.status_value)

    def test_persistent_attempt_or_stale_test_boot_keeps_explicit_durable_reboot(self):
        for fault in ("persistent_attempt", "stale_boot", "not_ready", "busy"):
            with self.subTest(fault=fault):
                # Each scenario has its own session directory and outer proof.
                session = bench.SharedDutSession(self.root / ("session-" + fault), held_lease=self.lease, serial="fixture")
                with session:
                    fixture = self.fixture(fault)
                    fixture.suite = "jbv1-programming"
                    def collect(runner):
                        runner.mode("normal")
                        runner.mode("maintenance")
                        if fault == "persistent_attempt":
                            runner.http.request("/api/display/settings", {"freq": fixture.config["display"]["freq"]})
                        elif fault == "stale_boot":
                            runner._last_normal_status["boot"] = runner.plan["baseline_status"]["boot"]
                        elif fault == "not_ready":
                            runner._last_normal_status["driveReady"] = False
                        else:
                            runner._last_normal_status["busy"] = True
                        return [{"check": name, "result": "PASS"} for name in bench.required_checks(fixture.suite)]
                    result = fixture.execute(shared_session=session, collector_override=collect)
                    self.assertEqual(result["result"], "PASS", result)
                    self.assertEqual(fixture.events.count("mode:normal"), 2)
                    self.assertEqual(fixture.runner.plan["durable_return"]["policy"], "post_restore_reboot_v1")
                    self.assertEqual(fixture.runner.plan["durable_return"], fixture.runner.journal.value["durable_return"])
                    self.return_status = deepcopy(fixture.status_value)

    def test_external_same_boot_edit_is_detected_before_next_child_mutation(self):
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                first = self.fixture("first")
                self.assertEqual(first.execute(shared_session=session)["result"], "PASS")
                second = self.fixture("second", prior=first)
                second.config["display"]["freq"] = 123
                result = second.execute(shared_session=session)
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertIn("Settings changed between", result["error"])
                self.assertNotIn("browser_write", second.events)
                self.return_status = deepcopy(second.status_value)

    def test_snapshot_admission_failure_retains_child_path_and_proves_outer_normal(self):
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                fixture = self.fixture("unadmitted", failures=("snapshot",))
                result = fixture.execute(shared_session=session)
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertFalse((fixture.directory / "recovery.json").exists())
                self.return_status = deepcopy(fixture.status_value)
        receipt = json.loads(session.pending_path.read_text())
        self.assertEqual(receipt["pending_child"], str(fixture.directory))
        self.assertEqual(receipt["final_status"]["mode"], "normal")

    def interrupted_read(self, name, suite, *, bad_read, failing_call):
        fixture = self.fixture(name)
        fixture.suite = suite
        snapshot = fixture.Http.snapshot
        calls = 0

        def fail_once(http):
            nonlocal calls
            calls += 1
            if calls == failing_call:
                raise bad_read
            return snapshot(http)

        fixture.Http.snapshot = fail_once

        class ProductionIdentityLink(fixture.Link):
            def __init__(self, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self.identity = tuple(self.identity)

        fixture.Link = ProductionIdentityLink
        return fixture

    def recheck(self, session, fixture, *, admission_baseline=None):
        with (patch.object(bench, "LoggedLink", fixture.Link), patch.object(bench.usb, "Device", fixture.Device),
              patch.object(bench, "MaintenanceAssociation")):
            return session.recheck_return(fixture.directory, admission_baseline=admission_baseline)

    def test_warning_readback_recheck_preserves_original_and_next_case(self):
        with self.session() as session:
            fixture = self.interrupted_read("warning", "warning", failing_call=2,
                bad_read=json.JSONDecodeError("Unterminated string", '"', 0))
            result = fixture.execute(shared_session=session, evidence_only=True)
            original = (fixture.directory / "result.json").read_bytes()
            observed = (fixture.directory / "observations.json").read_bytes()
            writes = (fixture.directory / "http-mutations.json").read_bytes()
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertTrue(result["collection_completed"])
            self.assertIn("Unterminated string", session.fault)
            self.assertIsInstance(fixture.runner.journal.value["usb_identity"], tuple)
            self.assertIsInstance(bench.RecoveryJournal.load(fixture.directory).value["usb_identity"], list)
            proof = self.recheck(session, fixture)
            self.assertEqual(proof["kind"], "post_restore")
            self.assertEqual(proof["original_result_sha256"], hashlib.sha256(original).hexdigest())
            self.assertEqual(original, (fixture.directory / "result.json").read_bytes())
            self.assertEqual(observed, (fixture.directory / "observations.json").read_bytes())
            self.assertEqual(writes, (fixture.directory / "http-mutations.json").read_bytes())
            self.assertEqual(fixture.events.count("restore_write"), 1)
            self.assertIsNone(session.recheck_return(fixture.directory))
            next_case = self.fixture("next", prior=fixture)
            self.assertEqual(next_case.execute(shared_session=session)["result"], "PASS")
            self.assertEqual(next_case.runner.plan["shared_session"]["source_child"], str(fixture.directory))
            self.return_status = deepcopy(next_case.status_value)
        self.assertEqual(json.loads(session.pending_path.read_text())["restoration"], "verified")

    def test_audio_admission_timeout_rechecks_without_mutation_and_next_case_starts_fresh(self):
        with self.session() as session:
            fixture = self.interrupted_read("audio", "audio", failing_call=1,
                                            bad_read=TimeoutError("snapshot timed out"))
            result = fixture.execute(shared_session=session, evidence_only=True)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertFalse(result["collection_completed"])
            self.assertIs(session.pending_readback, fixture.runner)
            proof = self.recheck(session, fixture,
                                 admission_baseline=lambda: (fixture.initial, json.dumps(profiles()).encode()))
            self.assertEqual(proof["kind"], "pre_admission")
            self.assertEqual(proof["final_status"]["mode"], "normal")
            self.assertFalse((fixture.directory / "recovery.json").exists())
            self.assertNotIn("audio_collect", fixture.events)
            self.assertNotIn("restore_write", fixture.events)
            next_case = self.fixture("next", prior=fixture)
            self.assertEqual(next_case.execute(shared_session=session)["result"], "PASS")
            self.assertEqual(next_case.runner.plan["shared_session"]["admission"], "fresh")
            self.return_status = deepcopy(next_case.status_value)
        self.assertEqual(json.loads(session.pending_path.read_text())["restoration"], "verified")

    def failed_audio_camera(self, session, name):
        fixture = self.fixture(name)
        fixture.suite = "audio"

        class FailedCamera(fixture.Camera):
            def start(self):
                super().start()
                self.result = dict(result="CAPTURE_FAILED", collection_completed=False,
                                   recorder_returncode=None if name == "uncertain" else 130)
                camera = fixture.directory / "camera"
                camera.mkdir()
                if name in ("prelaunch", "contradictory"):
                    native = dict(result="CAPTURE_FAILED", recorder_launch_attempted=False,
                                  recorder_returncode=None, recorder_session={}, first_frame_event={})
                    self.result = dict(native, collection_completed=False)
                    (camera / "behavior_markers.ndjson").touch()
                    if name == "contradictory":
                        (camera / ".camera_session_ready.json").touch()
                if name != "missing-native":
                    native = {k: v for k, v in self.result.items() if k != "collection_completed"}
                    bench.atomic_json(camera / "camera_result.json", native)
                bench.atomic_json(camera / "behavior_capture_result.json", self.result)
                if name == "reboot":
                    fixture.status_value["boot"] += 1
                if name == "write":
                    fixture.runner.http_mutations.append({"outcome": "unknown"})
                raise bench.CaptureError("camera profile failed")

            def finalize(self):
                return self.result

        fixture.Camera = FailedCamera
        result = fixture.execute(shared_session=session, evidence_only=True, finalizer=DeferredFiles())
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertEqual(result["error"], "CaptureError: camera profile failed")
        self.assertEqual(result["restoration"], "unverified")
        self.assertNotIn("snapshot", fixture.events)
        self.assertNotIn("audio_collect", fixture.events)
        self.assertNotIn("restore_write", fixture.events)
        return fixture

    def test_closed_camera_before_audio_admission_allows_only_a_separate_return(self):
        self.check_camera_return("closed")

    def test_explicit_camera_prelaunch_failure_allows_only_a_separate_return(self):
        self.check_camera_return("prelaunch")

    def test_start_failure_produces_matching_native_and_behavior_receipts(self):
        directory = self.root / "camera"
        capture = bench.CaptureSession(directory)
        with patch.object(capture.camera, "_require_tools", side_effect=RuntimeError("fixture unavailable")):
            with self.assertRaisesRegex(bench.CaptureError, "fixture unavailable"):
                capture.start()
        receipt = json.loads((directory / "behavior_capture_result.json").read_bytes())
        self.assertIs(receipt["recorder_launch_attempted"], False)
        self.assertTrue(bench.failed_camera_released(directory, receipt))
        (directory / "camera_result.json").unlink()
        self.assertFalse(bench.failed_camera_released(directory, receipt))

    def check_camera_return(self, name):
        with self.session() as session:
            fixture = self.failed_audio_camera(session, name)
            self.assertIs(session.pending_readback, fixture.runner)
            original = (fixture.directory / "result.json").read_bytes()
            proof = self.recheck(session, fixture,
                                 admission_baseline=lambda: (fixture.initial, json.dumps(profiles()).encode()))
            self.assertEqual(proof["kind"], "pre_admission")
            self.assertIn("camera_failure_sha256", proof)
            self.assertEqual(proof["readback_start"], session.original)
            self.assertEqual(proof["final_status"]["mode"], "normal")
            self.assertEqual(fixture.events.count("snapshot"), 1)
            self.assertEqual(fixture.events.count("profiles_backup"), 1)
            self.assertEqual((fixture.directory / "result.json").read_bytes(), original)
            self.assertFalse((fixture.directory / "recovery.json").exists())
            self.assertNotIn("restore_write", fixture.events)
            self.return_status = deepcopy(fixture.status_value)
        self.assertEqual(json.loads(session.pending_path.read_text())["restoration"], "verified")

    def test_uncertain_camera_changed_boot_or_prior_write_keeps_audio_pending(self):
        for name in ("uncertain", "contradictory", "reboot", "write", "missing-native"):
            session = bench.SharedDutSession(self.root / ("session-" + name), held_lease=self.lease, serial="fixture")
            with self.subTest(name=name), self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"), session:
                fixture = self.failed_audio_camera(session, name)
                self.return_status = deepcopy(fixture.status_value)
            self.assertIsNone(session.pending_readback)
            self.assertEqual(session.pending_child, fixture.directory)

    def test_pre_admission_recheck_rejects_unavailable_baseline_and_same_boot_settings_or_profile_drift(self):
        for fault in ("missing baseline", "changed unrelated setting", "changed raw profiles"):
            with self.subTest(fault=fault):
                name = fault.replace(" ", "-")
                session = bench.SharedDutSession(self.root / ("session-" + name), held_lease=self.lease, serial="fixture")
                checked = False
                with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"), session:
                    fixture = self.interrupted_read(name, "audio", failing_call=1,
                                                    bad_read=TimeoutError("snapshot timed out"))
                    fixture.execute(shared_session=session, evidence_only=True)
                    expected = fixture.runner.return_checkpoint[1]
                    self.assertEqual(fixture.status_value, expected)
                    baseline = (fixture.initial, json.dumps(profiles()).encode())
                    if fault == "changed unrelated setting":
                        fixture.config["display"]["bogey"] = 0x001F
                    if fault == "changed raw profiles":
                        backup = fixture.Device.backup

                        def changed(device):
                            raw, parsed = backup(device)
                            return raw + b"\n", parsed

                        fixture.Device.backup = changed
                    with self.assertRaisesRegex(bench.Incomplete, "owned baseline|campaign's settings"):
                        self.recheck(session, fixture, admission_baseline=None if fault == "missing baseline" else lambda: baseline)
                    self.assertFalse((fixture.directory / "restoration-result.json").exists())
                    self.assertNotIn("restore_write", fixture.events)
                    self.return_status = deepcopy(fixture.status_value)
                    checked = True
                self.assertTrue(checked, "outer cleanup masked the admission assertion")

    def test_return_recheck_rejects_unresolved_writes_other_child_and_lost_usb_boundary(self):
        for fault in ("unresolved write", "other child", "wrong pending owner", "new boot", "stale receipt",
                      "changed journal", "drift"):
            with self.subTest(fault=fault):
                name = fault.replace(" ", "-")
                session = bench.SharedDutSession(self.root / ("session-" + name), held_lease=self.lease, serial="fixture")
                checked = False
                with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"), session:
                    fixture = self.interrupted_read(name, "warning", failing_call=2,
                        bad_read=json.JSONDecodeError("Unterminated string", '"', 0))
                    fixture.execute(shared_session=session, evidence_only=True)
                    if fault == "unresolved write":
                        fixture.runner.http_mutations[-1]["outcome"] = "unknown"
                        bench.atomic_json(fixture.directory / "http-mutations.json", fixture.runner.http_mutations)
                    elif fault == "new boot":
                        fixture.status_value["boot"] += 1
                    elif fault == "wrong pending owner":
                        pending = json.loads(session.pending_path.read_text())
                        pending["pending_child"] = str(self.root / "different")
                        bench.atomic_json(session.pending_path, pending)
                    elif fault == "stale receipt":
                        bench.atomic_json(fixture.directory / "restoration-result.json", {"result": "PASS"})
                    elif fault == "changed journal":
                        journal = fixture.runner.journal.path
                        disk = bench.RecoveryJournal.load(fixture.directory).value
                        bench.atomic_json(journal, {**disk, "restoration_error": "different recorded error"})
                    elif fault == "drift":
                        fixture.config["display"]["bogey"] = 0x001F
                    message = {"changed journal": "journal changed", "drift": "Final configuration differs",
                               "other child": "does not own"}.get(fault)
                    guard = self.assertRaisesRegex(bench.Incomplete, message) if message else self.assertRaises(bench.Incomplete)
                    with guard:
                        if fault == "other child":
                            session.recheck_return(self.root / "different")
                        else:
                            self.recheck(session, fixture)
                    if fault != "other child":
                        self.assertIsNone(session.recheck_return(fixture.directory))
                    self.assertEqual(fixture.events.count("restore_write"), 1)
                    self.assertIn("Unterminated string", session.fault)
                    self.return_status = deepcopy(fixture.status_value)
                    checked = True
                self.assertTrue(checked, "outer cleanup masked the recovery assertion")

    def test_wrong_usb_serial_cannot_admit_or_mutate_a_child(self):
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                fixture = self.fixture("wrong-board")
                original_link = fixture.Link
                class WrongLink(original_link):
                    def __init__(self, *args, **kwargs):
                        super().__init__(*args, **kwargs)
                        self.identity[1] = "other-board"
                fixture.Link = WrongLink
                result = fixture.execute(shared_session=session)
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertIn("different USB board", result["error"])
                self.assertFalse((fixture.directory / "recovery.json").exists())
                self.assertNotIn("browser_write", fixture.events)

    def test_busy_return_can_settle_but_a_new_boot_cannot_replace_its_witness(self):
        from unittest.mock import Mock
        with self.session() as session:
            fixture = self.fixture("first")
            self.assertEqual(fixture.execute(shared_session=session)["result"], "PASS")
            ready = deepcopy(fixture.status_value)
            device = SimpleNamespace(mode_timeout=1, status=Mock(return_value=ready))
            with patch.object(bench.time, "sleep"):
                self.assertEqual(session.wait_ready(device, {**ready, "busy": True}), ready)
            device.status.return_value = {**ready, "boot": ready["boot"] + 1}
            with patch.object(bench.time, "sleep"), self.assertRaisesRegex(bench.Incomplete, "changed its boot"):
                session.wait_ready(device, {**ready, "busy": True})
            self.return_status = deepcopy(fixture.status_value)

    def test_native_entrypoint_maps_deferred_report_to_exit_code_and_preserves_errors(self):
        from unittest.mock import Mock
        for status, expected in (("PASS", 0), ("FAIL", 1), ("INCOMPLETE", 2), ("error", None)):
            pending = Future()
            runner = SimpleNamespace(execute=Mock(return_value=pending))
            shared = SimpleNamespace(lease=self.lease)
            argv = ["run", "--out-dir", str(self.root / ("cli-" + status)), "--suite", "colors",
                    "--git", IDENTITY["git"], "--image", IDENTITY["image"]]
            with patch.object(bench, "Runner", return_value=runner), patch.object(bench, "require_space"),                  patch.object(bench.signal, "signal"), patch.object(bench, "progress"):
                outcome = bench.main(argv, held_lease=self.lease, shared_session=shared, finalizer=object())
                self.assertIsInstance(outcome, Future)
                self.assertFalse(outcome.done())
                if expected is None:
                    pending.set_exception(RuntimeError("file worker failed"))
                    with self.assertRaisesRegex(RuntimeError, "file worker failed"):
                        outcome.result()
                else:
                    pending.set_result({"result": status, "restoration": "verified"})
                    self.assertEqual(outcome.result(), expected)

    def test_native_entrypoint_restores_inherited_signal_handler_on_every_exit(self):
        from unittest.mock import Mock
        for mode in ("synchronous", "deferred", "exception", "lost_lease"):
            prior_handler = object()
            state = {"handler": prior_handler}
            def signal(_number, handler):
                previous = state["handler"]
                state["handler"] = handler
                return previous
            pending = Future()
            result = pending if mode == "deferred" else {"result": "PASS", "restoration": "verified"}
            runner = SimpleNamespace(execute=Mock(return_value=result))
            if mode == "exception":
                runner.execute.side_effect = RuntimeError("fixture hardware admission failed")
            argv = ["run", "--out-dir", str(self.root / ("signal-" + mode)), "--suite", "colors",
                    "--git", IDENTITY["git"], "--image", IDENTITY["image"]]
            lease = SimpleNamespace(fd=None if mode == "lost_lease" else 10)
            shared = SimpleNamespace(lease=lease) if mode == "deferred" else None
            with patch.object(bench, "Runner", return_value=runner), patch.object(bench, "require_space"),                  patch.object(bench.signal, "signal", side_effect=signal), patch.object(bench, "progress"):
                if mode in ("exception", "lost_lease"):
                    with self.assertRaises((RuntimeError, bench.Incomplete)):
                        bench.main(argv, held_lease=lease)
                else:
                    outcome = bench.main(argv, held_lease=lease, shared_session=shared,
                                         finalizer=object() if shared else None)
                    self.assertIs(state["handler"], prior_handler)
                    if mode == "deferred":
                        pending.set_result({"result": "PASS", "restoration": "verified"})
                        self.assertEqual(outcome.result(), 0)
                self.assertIs(state["handler"], prior_handler)

    def test_known_acquisition_incomplete_and_live_failure_do_not_queue_work(self):
        for failure, expected in (("browser_uncertain", "INCOMPLETE"), ("proven_failure", "FAIL")):
            with self.subTest(failure=failure):
                queue = DeferredFiles()
                session = bench.SharedDutSession(self.root / ("session-" + failure), held_lease=self.lease, serial="fixture")
                with session:
                    fixture = self.fixture(failure, failures=(failure,))
                    result = fixture.execute(shared_session=session, finalizer=queue)
                    self.assertIsInstance(result, dict)
                    self.assertEqual(result["result"], expected, result)
                    self.assertEqual(queue.jobs, [])
                    self.assertEqual(result["restoration"], "verified")
                    self.return_status = deepcopy(fixture.status_value)

    def test_failed_release_does_not_queue_background_work(self):
        queue = DeferredFiles()
        with self.assertRaisesRegex(bench.Incomplete, "cleanup needs inspection"):
            with self.session() as session:
                fixture = self.fixture("failed", failures=("camera_close",))
                result = fixture.execute(shared_session=session, finalizer=queue)
                self.assertIsInstance(result, dict)
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertEqual(queue.jobs, [])
                self.return_status = deepcopy(fixture.status_value)


if __name__ == "__main__":
    unittest.main()
